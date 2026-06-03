/**
 * Copyright (C) SambaNova Systems, 2025. ALL RIGHTS RESERVED.
 * See file LICENSE for terms.
 */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include "rdu_md.h"
#include <uct/base/uct_md.h>
#include <uct/base/uct_iface.h>
#include <ucs/debug/log.h>
#include <ucs/sys/sys.h>
#include <ucs/memory/memtype_cache.h>
#include <ucm/api/ucm.h>
#include <ucm/event/event.h>
#include <infiniband/verbs.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>

/* IB access flags for RDMA (read + write from remote) */
#define UCT_RDU_MR_ACCESS (IBV_ACCESS_LOCAL_WRITE  | \
                           IBV_ACCESS_REMOTE_READ   | \
                           IBV_ACCESS_REMOTE_WRITE)

/* Maximum IB devices we'll ever consider for striping. */
#define UCT_RDU_MAX_IB_DEVS 32

/* ---- MD configuration --------------------------------------------------- */

static ucs_config_field_t uct_rdu_md_config_table[] = {
    {"", "", NULL,
     ucs_offsetof(uct_rdu_md_config_t, super),
     UCS_CONFIG_TYPE_TABLE(uct_md_config_table)},
    {NULL}
};

/* ---- PCIe BDF parsing for sys_device resolution -------------------------- */

/*
 * Parse a sysfs PCIe path's BDF (basename "DDDD:bb:dd.f") into ucs_sys_bus_id_t.
 * rdu_get_pcie_path() returns paths of the form
 *   /sys/bus/pci/devices/0000:23:00.0
 * so we read the last path component and sscanf it.
 */
static ucs_status_t uct_rdu_parse_bdf(const char *path, ucs_sys_bus_id_t *bus_id)
{
    const char *bdf = strrchr(path, '/');
    unsigned    domain, bus, slot, function;

    if (bdf == NULL) {
        return UCS_ERR_INVALID_PARAM;
    }
    bdf++; /* skip '/' */
    if (sscanf(bdf, "%x:%x:%x.%x", &domain, &bus, &slot, &function) != 4) {
        return UCS_ERR_INVALID_PARAM;
    }
    bus_id->domain   = (uint16_t)domain;
    bus_id->bus      = (uint8_t)bus;
    bus_id->slot     = (uint8_t)slot;
    bus_id->function = (uint8_t)function;
    return UCS_OK;
}

/* ---- PCIe topology: pick closest IB device to a given RDU --------------- */

/*
 * Port of CCL's ccl_transport_utils_pcie_distance():
 * count the number of PCIe bridges between two sysfs paths by comparing their
 * realpath prefix and counting '/' separators in the differing tails.
 */
static int uct_rdu_pcie_distance(const char *hca_sysfs, const char *rdu_sysfs)
{
    char h[PATH_MAX], r[PATH_MAX];
    char *c1, *c2;
    int   distance = 0;

    if (!realpath(hca_sysfs, h) || !realpath(rdu_sysfs, r))
        return INT_MAX;

    c1 = h; c2 = r;
    while (*c1 && *c1 == *c2) { c1++; c2++; }
    for (; *c1; c1++) if (*c1 == '/') distance++;
    for (; *c2; c2++) if (*c2 == '/') distance++;
    return distance;
}

/*
 * Returns 1 if ibdev_name is backed by a snni* network interface.
 * snni* interfaces are SambaNova's RoCE NICs dedicated to RDU traffic;
 * filtering to them avoids accidentally selecting management or GPU NICs.
 */
static int uct_rdu_is_snni_dev(const char *ibdev_name)
{
    char path[PATH_MAX];
    struct stat st;
    DIR *net_dir = opendir("/sys/class/net");
    if (!net_dir)
        return 0;
    int found = 0;
    struct dirent *ent;
    while ((ent = readdir(net_dir)) != NULL && !found) {
        if (strncmp(ent->d_name, "snni", 4) != 0)
            continue;
        snprintf(path, sizeof(path),
                 "/sys/class/net/%s/device/infiniband/%s",
                 ent->d_name, ibdev_name);
        if (stat(path, &st) == 0)
            found = 1;
    }
    closedir(net_dir);
    return found;
}

/*
 * For rdu_id, get its PCIe sysfs path and select an IB device using:
 *   1. PCIe-distance filtering: only consider IB devs with minimum distance.
 *   2. snni* filtering: among those, prefer snni*-backed devices (RDU RoCE NICs).
 *   3. CCL-style striping: floor(rdu_id * N / UCT_RDU_MAX_RDUS) distributes
 *      contiguous RDU ID ranges to different NICs (matches CCL's algorithm).
 * Opens the chosen device, allocates a PD, stores in md->ctx/pd[rdu_id].
 * Returns UCS_OK on success, UCS_ERR_NO_DEVICE if no IB device is found.
 */
static ucs_status_t uct_rdu_open_pd_for_rdu(uct_rdu_md_t *md, uint32_t rdu_id)
{
    char rdu_path[PATH_MAX];
    char hca_sysfs[PATH_MAX];

    if (rdu_get_pcie_path(rdu_id, rdu_path, sizeof(rdu_path)) != 0) {
        ucs_debug("rdu_md: rdu_get_pcie_path(rdu_id=%u) failed; "
                  "using first available IB device", rdu_id);
        rdu_path[0] = '\0';
    }

    /* Resolve RDU's sys_dev once, here, while we have rdu_path. UCP's lane
     * scorer reads this back via mem_query so it can compute mem<->NIC
     * distance and pick the right rail per registered RDU buffer.  Without
     * this, mem_query returns UNKNOWN, all rails score equally, and UCP
     * funnels every endpoint onto the first NIC. */
    if (rdu_path[0] != '\0') {
        ucs_sys_bus_id_t bus_id;
        if (uct_rdu_parse_bdf(rdu_path, &bus_id) == UCS_OK) {
            ucs_status_t st = ucs_topo_find_device_by_bus_id(&bus_id,
                                                             &md->sys_dev[rdu_id]);
            if (st != UCS_OK) {
                md->sys_dev[rdu_id] = UCS_SYS_DEVICE_ID_UNKNOWN;
            }
        }
    }

    int                  num_devs;
    struct ibv_device  **devlist = ibv_get_device_list(&num_devs);
    if (!devlist || num_devs == 0) {
        ucs_error("rdu_md: no IB devices found");
        return UCS_ERR_NO_DEVICE;
    }

    /* Pass 1: compute distances, find minimum. */
    int dist_arr[UCT_RDU_MAX_IB_DEVS];
    int min_dist = INT_MAX;
    int n        = (num_devs < UCT_RDU_MAX_IB_DEVS) ? num_devs : UCT_RDU_MAX_IB_DEVS;

    for (int i = 0; i < n; i++) {
        snprintf(hca_sysfs, sizeof(hca_sysfs), "%s/device",
                 devlist[i]->ibdev_path);
        dist_arr[i] = (rdu_path[0] != '\0') ?
                      uct_rdu_pcie_distance(hca_sysfs, rdu_path) : 0;
        ucs_debug("rdu_md: rdu%u ↔ %s distance=%d",
                  rdu_id, ibv_get_device_name(devlist[i]), dist_arr[i]);
        if (dist_arr[i] < min_dist)
            min_dist = dist_arr[i];
    }

    /* Pass 2: collect nearest HCAs; prefer snni*-backed devices.
     * First attempt: snni-filtered nearest.  Fallback: all nearest. */
    struct ibv_device *nearest[UCT_RDU_MAX_IB_DEVS];
    int                num_nearest = 0;

    for (int pass = 0; pass < 2 && num_nearest == 0; pass++) {
        for (int i = 0; i < n; i++) {
            if (dist_arr[i] != min_dist)
                continue;
            if (pass == 0 && !uct_rdu_is_snni_dev(ibv_get_device_name(devlist[i])))
                continue;
            nearest[num_nearest++] = devlist[i];
        }
    }

    if (num_nearest == 0) {
        ucs_error("rdu_md: no suitable IB device found for rdu%u", rdu_id);
        ibv_free_device_list(devlist);
        return UCS_ERR_NO_DEVICE;
    }

    /* CCL-style stripe: floor(rdu_id * N / UCT_RDU_MAX_RDUS). */
    int idx    = (int)((uint32_t)rdu_id * (uint32_t)num_nearest / UCT_RDU_MAX_RDUS);
    struct ibv_device *chosen = nearest[idx];

    struct ibv_context *ctx = ibv_open_device(chosen);
    if (!ctx) {
        ucs_error("rdu_md: ibv_open_device(%s) failed",
                  ibv_get_device_name(chosen));
        ibv_free_device_list(devlist);
        return UCS_ERR_NO_DEVICE;
    }

    struct ibv_pd *pd = ibv_alloc_pd(ctx);
    if (!pd) {
        ucs_error("rdu_md: ibv_alloc_pd failed for %s",
                  ibv_get_device_name(chosen));
        ibv_close_device(ctx);
        ibv_free_device_list(devlist);
        return UCS_ERR_NO_RESOURCE;
    }

    ucs_info("rdu_md: rdu%u → HCA %s (dist %d, stripe %d/%d) sys_dev=%u",
             rdu_id, ibv_get_device_name(chosen), min_dist, idx, num_nearest,
             md->sys_dev[rdu_id]);

    md->ctx[rdu_id] = ctx;
    md->pd[rdu_id]  = pd;

    ibv_free_device_list(devlist);
    return UCS_OK;
}

/* ---- UCM event installer: populate memtype cache for existing RDU allocs - */

static void uct_rdu_fire_alloc_event(const void *bar2_va, size_t size,
                                      uint32_t rdu_id, void *arg)
{
    ucm_event_handler_t *handler = arg;
    ucm_event_t          event;

    (void)rdu_id;
    event.mem_type.address  = (void *)bar2_va;
    event.mem_type.size     = size;
    event.mem_type.mem_type = UCS_MEMORY_TYPE_RDU;

    handler->cb(UCM_EVENT_MEM_TYPE_ALLOC, &event, handler->arg);
}

static ucs_status_t uct_rdu_ucm_install(int events)
{
    (void)events;
    return UCS_OK;
}

static void uct_rdu_get_existing_alloc(ucm_event_handler_t *handler)
{
    if (handler->events & UCM_EVENT_MEM_TYPE_ALLOC) {
        rdu_foreach_alloc(uct_rdu_fire_alloc_event, handler);
    }
}

static ucm_event_installer_t uct_rdu_ucm_installer = {
    .install            = uct_rdu_ucm_install,
    .get_existing_alloc = uct_rdu_get_existing_alloc,
};

static UCS_F_CTOR void uct_rdu_installer_register(void)
{
    ucs_list_add_tail(&ucm_event_installer_list, &uct_rdu_ucm_installer.list);
}

/* ---- Memory domain ops -------------------------------------------------- */

static void uct_rdu_md_close(uct_md_h uct_md)
{
    uct_rdu_md_t *md = ucs_derived_of(uct_md, uct_rdu_md_t);
    for (int i = 0; i < UCT_RDU_MAX_RDUS; i++) {
        if (md->pd[i])  { ibv_dealloc_pd(md->pd[i]);  md->pd[i]  = NULL; }
        if (md->ctx[i]) { ibv_close_device(md->ctx[i]); md->ctx[i] = NULL; }
    }
    ucs_free(md);
}

static ucs_status_t uct_rdu_md_query(uct_md_h uct_md, uct_md_attr_v2_t *md_attr)
{
    uct_md_base_md_query(md_attr);
    md_attr->flags            = UCT_MD_FLAG_REG;
    md_attr->reg_mem_types    = UCS_BIT(UCS_MEMORY_TYPE_RDU);
    md_attr->detect_mem_types = UCS_BIT(UCS_MEMORY_TYPE_RDU);
    md_attr->access_mem_types = 0;
    md_attr->max_alloc        = 0;
    md_attr->max_reg          = ULONG_MAX;
    return UCS_OK;
}

static ucs_status_t
uct_rdu_md_detect_memory_type(uct_md_h md, const void *address, size_t length,
                               ucs_memory_type_t *mem_type_p)
{
    /* TODO (Milestone 3): call sal_client_is_dev_mem(address) */
    return UCS_ERR_INVALID_ADDR;
}

static ucs_status_t
uct_rdu_mem_query(uct_md_h uct_md, const void *address, size_t length,
                  uct_md_mem_attr_t *mem_attr)
{
    uct_rdu_md_t    *md = ucs_derived_of(uct_md, uct_rdu_md_t);
    uint32_t         rdu_id;
    uint64_t         dev_addr;
    ucs_sys_device_t sys_dev;

    if (rdu_detect(address, &rdu_id, &dev_addr) != 0) {
        return UCS_ERR_INVALID_ADDR;
    }

    sys_dev = (rdu_id < UCT_RDU_MAX_RDUS) ? md->sys_dev[rdu_id]
                                          : UCS_SYS_DEVICE_ID_UNKNOWN;

    /* Populate memtype cache so future lookups return RDU without slowpath.
     * Caching the RDU's sys_dev here is what lets UCP's lane scorer compute
     * mem<->NIC distance per buffer and pick the right rail. */
    ucs_memtype_cache_update(address, length, UCS_MEMORY_TYPE_RDU, sys_dev);

    if (mem_attr->field_mask & UCT_MD_MEM_ATTR_FIELD_MEM_TYPE) {
        mem_attr->mem_type = UCS_MEMORY_TYPE_RDU;
    }
    if (mem_attr->field_mask & UCT_MD_MEM_ATTR_FIELD_SYS_DEV) {
        mem_attr->sys_dev = sys_dev;
    }
    if (mem_attr->field_mask & UCT_MD_MEM_ATTR_FIELD_BASE_ADDRESS) {
        mem_attr->base_address = (void *)address;
    }
    if (mem_attr->field_mask & UCT_MD_MEM_ATTR_FIELD_ALLOC_LENGTH) {
        mem_attr->alloc_length = length;
    }
    return UCS_OK;
}

/*
 * Register a BAR2 VA with the IB layer via ibv_reg_mr.
 * Path 1a (ZONE_DEVICE): the kernel driver registers BAR2 as
 * MEMORY_DEVICE_PCI_P2PDMA so ib_umem_get handles these pages through the
 * mainline pci_p2pdma_map_sg path.  No peer-memory-client (rdu_peer_mem.ko)
 * is required.
 */
static ucs_status_t
uct_rdu_mem_reg(uct_md_h uct_md, void *address, size_t length,
                const uct_md_mem_reg_params_t *params, uct_mem_h *memh_p)
{
    uct_rdu_md_t  *md = ucs_derived_of(uct_md, uct_rdu_md_t);
    uint32_t       rdu_id;
    uint64_t       dev_addr;

    if (rdu_detect(address, &rdu_id, &dev_addr) != 0) {
        ucs_error("rdu_md: mem_reg: address %p not an RDU BAR2 VA", address);
        return UCS_ERR_INVALID_ADDR;
    }

    if (rdu_id >= UCT_RDU_MAX_RDUS || md->pd[rdu_id] == NULL) {
        /* Lazy PD open: NRM may not have been initialized at md_open time. */
        ucs_status_t st = uct_rdu_open_pd_for_rdu(md, rdu_id);
        if (st != UCS_OK)
            return st;
    }

    struct ibv_mr *mr = ibv_reg_mr(md->pd[rdu_id], address, length,
                                   UCT_RDU_MR_ACCESS);
    if (!mr) {
        ucs_error("rdu_md: ibv_reg_mr(%p, %zu) failed: %m", address, length);
        return UCS_ERR_IO_ERROR;
    }

    uct_rdu_memh_t *memh = ucs_malloc(sizeof(*memh), "uct_rdu_memh");
    if (!memh) {
        ibv_dereg_mr(mr);
        return UCS_ERR_NO_MEMORY;
    }
    memh->mr     = mr;
    memh->rdu_id = rdu_id;
    *memh_p      = (uct_mem_h)memh;

    ucs_debug("rdu_md: registered rdu%u bar2_va=%p len=%zu lkey=0x%x",
              rdu_id, address, length, mr->lkey);
    return UCS_OK;
}

static ucs_status_t
uct_rdu_mem_dereg(uct_md_h md, const uct_md_mem_dereg_params_t *params)
{
    uct_rdu_memh_t *memh = (uct_rdu_memh_t *)params->memh;
    if (!memh) return UCS_OK;

    ucs_memtype_cache_update(memh->mr->addr, memh->mr->length,
                             UCS_MEMORY_TYPE_HOST, UCS_SYS_DEVICE_ID_UNKNOWN);
    ibv_dereg_mr(memh->mr);
    ucs_free(memh);
    return UCS_OK;
}

static uct_md_ops_t uct_rdu_md_ops = {
    .close              = uct_rdu_md_close,
    .query              = uct_rdu_md_query,
    .mem_alloc          = (uct_md_mem_alloc_func_t)ucs_empty_function_return_unsupported,
    .mem_free           = (uct_md_mem_free_func_t)ucs_empty_function_return_unsupported,
    .mem_advise         = (uct_md_mem_advise_func_t)ucs_empty_function_return_unsupported,
    .mem_reg            = uct_rdu_mem_reg,
    .mem_dereg          = uct_rdu_mem_dereg,
    .mem_query          = uct_rdu_mem_query,
    .mkey_pack          = (uct_md_mkey_pack_func_t)ucs_empty_function_return_success,
    .mem_attach         = (uct_md_mem_attach_func_t)ucs_empty_function_return_unsupported,
    .mem_elem_pack      = (uct_md_mem_elem_pack_func_t)ucs_empty_function_return_unsupported,
    .detect_memory_type = uct_rdu_md_detect_memory_type,
};

static ucs_status_t
uct_rdu_md_open(uct_component_t *component, const char *md_name,
                const uct_md_config_t *md_config, uct_md_h *md_p)
{
    uct_rdu_md_t *md;

    md = ucs_calloc(1, sizeof(uct_rdu_md_t), "uct_rdu_md_t");
    if (md == NULL) {
        ucs_error("failed to allocate uct_rdu_md_t");
        return UCS_ERR_NO_MEMORY;
    }

    md->super.ops       = &uct_rdu_md_ops;
    md->super.component = &uct_rdu_component;

    /* ucs_calloc zeroes, but UNKNOWN==UINT8_MAX — explicit init. */
    for (uint32_t rdu = 0; rdu < UCT_RDU_MAX_RDUS; rdu++) {
        md->sys_dev[rdu] = UCS_SYS_DEVICE_ID_UNKNOWN;
    }

    /*
     * Eagerly open PDs for any RDU already initialized by the caller's
     * nrm_alloc() call.  If NRM hasn't been called yet, PDs will be opened
     * lazily on the first mem_reg call for that rdu_id.
     */
    for (uint32_t rdu = 0; rdu < UCT_RDU_MAX_RDUS; rdu++) {
        char path[PATH_MAX];
        if (rdu_get_pcie_path(rdu, path, sizeof(path)) == 0) {
            (void)uct_rdu_open_pd_for_rdu(md, rdu);  /* best-effort */
        }
    }

    *md_p = (uct_md_h)md;
    return UCS_OK;
}

/* ---- Stub transport iface ----------------------------------------------- */
/*
 * Stub transport: cap.flags=0, max_num_eps=0 — UCP never selects it for data
 * movement.  Its sole purpose is num_tl_resources > 0 so the MD survives
 * ucp_context.c's resource check and stays in context->mem_type_detect_mds.
 * M4 replaces this with real mem_reg / RDMA ops.
 */

typedef struct uct_rdu_iface {
    uct_base_iface_t super;
} uct_rdu_iface_t;

static ucs_status_t
uct_rdu_ep_put_short(uct_ep_h ep, const void *buffer, unsigned length,
                     uint64_t remote_addr, uct_rkey_t rkey)
{
    /* RDU BAR2 VAs are host-dereferenceable.  UCP uses PUT_SHORT for
     * the mem_type_ep CPU-copy staging path (HOST↔RDU). */
    memcpy((void *)remote_addr, buffer, length);
    return UCS_OK;
}

static ucs_status_t
uct_rdu_iface_query(uct_iface_h tl_iface, uct_iface_attr_t *iface_attr)
{
    uct_base_iface_query(ucs_derived_of(tl_iface, uct_base_iface_t),
                         iface_attr);
    iface_attr->cap.flags           = UCT_IFACE_FLAG_CONNECT_TO_IFACE |
                                      UCT_IFACE_FLAG_PUT_SHORT;
    iface_attr->cap.put.max_short   = UINT_MAX;
    iface_attr->bandwidth.dedicated = 0.0001; /* DBL_MIN rounds to 0 when packing */
    iface_attr->bandwidth.shared    = 0;
    iface_attr->max_num_eps         = 0;
    return UCS_OK;
}

static uct_iface_internal_ops_t uct_rdu_iface_internal_ops = {
    .iface_query_v2      = uct_iface_base_query_v2,
    .iface_estimate_perf = (uct_iface_estimate_perf_func_t)ucs_empty_function_return_unsupported,
    .iface_vfs_refresh   = (uct_iface_vfs_refresh_func_t)ucs_empty_function,
    .ep_query            = (uct_ep_query_func_t)ucs_empty_function_return_unsupported,
    .ep_invalidate       = (uct_ep_invalidate_func_t)ucs_empty_function_return_unsupported,
    .ep_connect_to_ep_v2 = (uct_ep_connect_to_ep_v2_func_t)ucs_empty_function_return_unsupported,
    .iface_is_reachable_v2 = (uct_iface_is_reachable_v2_func_t)ucs_empty_function_return_zero,
    .ep_is_connected     = (uct_ep_is_connected_func_t)ucs_empty_function_return_zero_int,
};

static uct_iface_ops_t uct_rdu_iface_ops = {
    .ep_pending_purge  = (uct_ep_pending_purge_func_t)ucs_empty_function,
    .ep_connect        = (uct_ep_connect_func_t)ucs_empty_function_return_success,
    .ep_disconnect     = (uct_ep_disconnect_func_t)ucs_empty_function_return_success,
    .cm_ep_conn_notify = (uct_cm_ep_conn_notify_func_t)ucs_empty_function_return_unsupported,
    .ep_destroy        = (uct_ep_destroy_func_t)ucs_empty_function_return_unsupported,
    .ep_put_short      = uct_rdu_ep_put_short,
    .ep_put_bcopy      = (uct_ep_put_bcopy_func_t)ucs_empty_function_return_unsupported,
    .ep_get_bcopy      = (uct_ep_get_bcopy_func_t)ucs_empty_function_return_unsupported,
    .ep_am_short       = (uct_ep_am_short_func_t)ucs_empty_function_return_unsupported,
    .ep_am_short_iov   = (uct_ep_am_short_iov_func_t)ucs_empty_function_return_unsupported,
    .ep_am_bcopy       = (uct_ep_am_bcopy_func_t)ucs_empty_function_return_unsupported,
    .ep_atomic_cswap64 = (uct_ep_atomic_cswap64_func_t)ucs_empty_function_return_unsupported,
    .ep_atomic64_post  = (uct_ep_atomic64_post_func_t)ucs_empty_function_return_unsupported,
    .ep_atomic64_fetch = (uct_ep_atomic64_fetch_func_t)ucs_empty_function_return_unsupported,
    .ep_atomic_cswap32 = (uct_ep_atomic_cswap32_func_t)ucs_empty_function_return_unsupported,
    .ep_atomic32_post  = (uct_ep_atomic32_post_func_t)ucs_empty_function_return_unsupported,
    .ep_atomic32_fetch = (uct_ep_atomic32_fetch_func_t)ucs_empty_function_return_unsupported,
    .ep_pending_add    = (uct_ep_pending_add_func_t)ucs_empty_function_return_unsupported,
    .ep_flush          = (uct_ep_flush_func_t)ucs_empty_function_return_success,
    .ep_fence          = (uct_ep_fence_func_t)ucs_empty_function_return_unsupported,
    .ep_check          = (uct_ep_check_func_t)ucs_empty_function_return_unsupported,
    .ep_create         = (uct_ep_create_func_t)ucs_empty_function_return_unsupported,
    .iface_flush       = (uct_iface_flush_func_t)ucs_empty_function_return_unsupported,
    .iface_fence       = (uct_iface_fence_func_t)ucs_empty_function_return_unsupported,
    .iface_progress_enable  = (uct_iface_progress_enable_func_t)ucs_empty_function,
    .iface_progress_disable = (uct_iface_progress_disable_func_t)ucs_empty_function,
    .iface_progress    = (uct_iface_progress_func_t)ucs_empty_function_return_zero_int,
    .iface_event_fd_get    = (uct_iface_event_fd_get_func_t)ucs_empty_function_return_unsupported,
    .iface_event_arm       = (uct_iface_event_arm_func_t)ucs_empty_function_return_unsupported,
    .iface_close           = (uct_iface_close_func_t)ucs_empty_function,
    .iface_query           = uct_rdu_iface_query,
    .iface_get_device_address = (uct_iface_get_device_address_func_t)ucs_empty_function_return_success,
    .iface_get_address        = (uct_iface_get_address_func_t)ucs_empty_function_return_success,
    .iface_is_reachable       = uct_base_iface_is_reachable,
    .ep_get_zcopy      = (uct_ep_get_zcopy_func_t)ucs_empty_function_return_unsupported,
    .ep_put_zcopy      = (uct_ep_put_zcopy_func_t)ucs_empty_function_return_unsupported,
    .ep_am_zcopy       = (uct_ep_am_zcopy_func_t)ucs_empty_function_return_unsupported,
    .ep_tag_eager_short = (uct_ep_tag_eager_short_func_t)ucs_empty_function_return_unsupported,
    .ep_tag_eager_bcopy = (uct_ep_tag_eager_bcopy_func_t)ucs_empty_function_return_unsupported,
    .ep_tag_eager_zcopy = (uct_ep_tag_eager_zcopy_func_t)ucs_empty_function_return_unsupported,
    .ep_tag_rndv_zcopy  = (uct_ep_tag_rndv_zcopy_func_t)ucs_empty_function_return_unsupported,
    .ep_tag_rndv_cancel = (uct_ep_tag_rndv_cancel_func_t)ucs_empty_function_return_unsupported,
    .ep_tag_rndv_request = (uct_ep_tag_rndv_request_func_t)ucs_empty_function_return_unsupported,
    .iface_tag_recv_zcopy  = (uct_iface_tag_recv_zcopy_func_t)ucs_empty_function_return_unsupported,
    .iface_tag_recv_cancel = (uct_iface_tag_recv_cancel_func_t)ucs_empty_function_return_unsupported,
};

UCS_CLASS_INIT_FUNC(uct_rdu_iface_t, uct_md_h md, uct_worker_h worker,
                    const uct_iface_params_t *params,
                    const uct_iface_config_t *tl_config)
{
    UCS_CLASS_CALL_SUPER_INIT(uct_base_iface_t, &uct_rdu_iface_ops,
                              &uct_rdu_iface_internal_ops,
                              md, worker, params, tl_config
                              UCS_STATS_ARG(params->stats_root)
                              UCS_STATS_ARG(UCT_IFACE_STATS_TL_NAME));
    return UCS_OK;
}

static UCS_CLASS_CLEANUP_FUNC(uct_rdu_iface_t) {}

UCS_CLASS_DEFINE(uct_rdu_iface_t, uct_base_iface_t);
UCS_CLASS_DEFINE_NEW_FUNC(uct_rdu_iface_t, uct_iface_t, uct_md_h,
                          uct_worker_h, const uct_iface_params_t*,
                          const uct_iface_config_t*);

static ucs_status_t
uct_rdu_query_devices(uct_md_h md, uct_tl_device_resource_t **tl_devices_p,
                      unsigned *num_tl_devices_p)
{
    return uct_single_device_resource(md, "rdu", UCT_DEVICE_TYPE_ACC,
                                      UCS_SYS_DEVICE_ID_UNKNOWN,
                                      tl_devices_p, num_tl_devices_p);
}

UCT_TL_DEFINE(&uct_rdu_component, rdu, uct_rdu_query_devices,
              uct_rdu_iface_t, "RDU_", uct_iface_config_table,
              uct_iface_config_t);

/* ---- Component ---------------------------------------------------------- */

uct_component_t uct_rdu_component = {
    .query_md_resources = uct_md_query_single_md_resource,
    .md_open            = uct_rdu_md_open,
    .cm_open            = (uct_component_cm_open_func_t)ucs_empty_function_return_unsupported,
    .rkey_unpack        = uct_md_stub_rkey_unpack,
    .rkey_ptr           = (uct_component_rkey_ptr_func_t)ucs_empty_function_return_unsupported,
    .rkey_release       = (uct_component_rkey_release_func_t)ucs_empty_function_return_success,
    .rkey_compare       = uct_base_rkey_compare,
    .name               = "rdu",
    .md_config          = {
        .name           = "RDU memory domain",
        .prefix         = "RDU_",
        .table          = uct_rdu_md_config_table,
        .size           = sizeof(uct_rdu_md_config_t),
    },
    .cm_config          = UCS_CONFIG_EMPTY_GLOBAL_LIST_ENTRY,
    .tl_list            = UCT_COMPONENT_TL_LIST_INITIALIZER(&uct_rdu_component),
    .flags              = 0,
    .md_vfs_init        = (uct_component_md_vfs_init_func_t)ucs_empty_function,
};
UCT_COMPONENT_REGISTER(&uct_rdu_component);
