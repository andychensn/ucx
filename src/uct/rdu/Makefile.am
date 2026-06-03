#
# Copyright (C) SambaNova Systems, 2025. ALL RIGHTS RESERVED.
# See file LICENSE for terms.
#

if HAVE_RDU

module_LTLIBRARIES     = libuct_rdu.la

libuct_rdu_la_CPPFLAGS = $(BASE_CPPFLAGS) $(IBVERBS_CPPFLAGS) $(RDU_ALLOC_CPPFLAGS)
libuct_rdu_la_LIBADD   = $(top_builddir)/src/ucs/libucs.la \
                          $(top_builddir)/src/uct/libuct.la
libuct_rdu_la_LDFLAGS  = $(IBVERBS_LDFLAGS) $(RDU_ALLOC_LIBS) -version-info $(SOVERSION)
libuct_rdu_la_SOURCES  = rdu_md.c

noinst_HEADERS = rdu_md.h

include $(top_srcdir)/config/module.am

endif
