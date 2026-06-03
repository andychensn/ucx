#
# Copyright (C) SambaNova Systems, 2025. ALL RIGHTS RESERVED.
# See file LICENSE for terms.
#

AC_ARG_WITH([rdu-alloc-inc],
    [AS_HELP_STRING([--with-rdu-alloc-inc=DIR], [rdu_alloc include directory])],
    [RDU_ALLOC_CPPFLAGS="-I${withval}"],
    [RDU_ALLOC_CPPFLAGS=""])
AC_ARG_WITH([rdu-alloc-lib],
    [AS_HELP_STRING([--with-rdu-alloc-lib=DIR], [rdu_alloc library directory])],
    [RDU_ALLOC_LIBS="-L${withval} -lrdu_alloc -Wl,-rpath,${withval}"],
    [RDU_ALLOC_LIBS=""])
AC_SUBST([RDU_ALLOC_CPPFLAGS])
AC_SUBST([RDU_ALLOC_LIBS])

AS_IF([test "x$with_ib" = "xyes"],
      [have_rdu=yes
       uct_modules="${uct_modules}:rdu"],
      [have_rdu=no])

AM_CONDITIONAL([HAVE_RDU], [test "x$have_rdu" = "xyes"])
AC_CONFIG_FILES([src/uct/rdu/Makefile])
