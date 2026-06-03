/**
 * Copyright (C) SambaNova Systems, 2025. ALL RIGHTS RESERVED.
 * See file LICENSE for terms.
 */

#ifndef UCT_RDU_MD_H
#define UCT_RDU_MD_H

#include <uct/base/uct_md.h>
#include <ucs/sys/topo/base/topo.h>
#include <infiniband/verbs.h>

extern uct_component_t uct_rdu_component;

/* Maximum RDUs supported per host (matches NRDUS_PER_HOST in snp_types.h) */
#define UCT_RDU_MAX_RDUS 16

/**
 * Per-RDU registration handle stored as uct_mem_h.
 */
typedef struct uct_rdu_memh {
    struct ibv_mr *mr;
    uint32_t       rdu_id;
} uct_rdu_memh_t;

/**
 * RDU memory domain descriptor.
 * One PD per RDU, selected by PCIe-topology distance to the closest RDMA NIC.
 */
typedef struct uct_rdu_md {
    struct uct_md        super;
    struct ibv_context  *ctx[UCT_RDU_MAX_RDUS];     /* IB context per RDU */
    struct ibv_pd       *pd[UCT_RDU_MAX_RDUS];      /* PD per RDU */
    ucs_sys_device_t     sys_dev[UCT_RDU_MAX_RDUS]; /* RDU PCIe sys_dev for UCP
                                                       lane scoring; UNKNOWN
                                                       if BDF resolution failed */
} uct_rdu_md_t;

/**
 * RDU MD configuration.
 */
typedef struct uct_rdu_md_config {
    uct_md_config_t super;
} uct_rdu_md_config_t;

#endif /* UCT_RDU_MD_H */
