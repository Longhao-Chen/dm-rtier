# SPDX-License-Identifier: CC0-1.0
#
# Copyright (C) 2019 Western Digital Corporation or its affiliates.
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>

AC_INIT([dm-rtier-tools], [1.0.0], [Longhao.Chen@outlook.com])

AC_PREFIX_DEFAULT(/usr)
AC_CONFIG_HEADERS([src/config.h])
AC_CONFIG_MACRO_DIR([m4])
AC_CONFIG_AUX_DIR([build-aux])
AM_INIT_AUTOMAKE([-Wall foreign subdir-objects])
AM_SILENT_RULES([yes])

AC_USE_SYSTEM_EXTENSIONS
AC_SYS_LARGEFILE

m4_ifdef([AM_PROG_AR], [AM_PROG_AR])
m4_pattern_allow([AM_PROG_AR])
LT_INIT

# Checks for programs.
AC_PROG_CC
AM_PROG_CC_C_O

# Checks for header files.
AC_CHECK_HEADER(libgen.h, [],
		[AC_MSG_ERROR([Couldn't find libgen.h])])
AC_CHECK_HEADER(mntent.h, [],
		[AC_MSG_ERROR([Couldn't find mntent.h])])
AC_CHECK_HEADER(linux/fs.h, [],
		[AC_MSG_ERROR([Couldn't find linux/fs.h])])
AC_CHECK_HEADER(linux/blkzoned.h, [],
		[AC_MSG_ERROR([Couldn't find linux/blkzoned.h])])

AC_CHECK_MEMBER([struct blk_zone.capacity],
		[AC_DEFINE(HAVE_BLK_ZONE_REP_V2, [1],
			   [report zones includes zone capacity])],
		[], [[#include <linux/blkzoned.h>]])

# Checks for libraries.
PKG_CHECK_MODULES([blkid], [blkid],
		  [], [AC_MSG_ERROR([Could not find libblkid])])
PKG_CHECK_MODULES([kmod], [libkmod],
		  [], [AC_MSG_ERROR([Could not find libkmod])])
PKG_CHECK_MODULES([libudev], [libudev],
		  [], [AC_MSG_ERROR([Could not find libudev])])
PKG_CHECK_MODULES([uuid], [uuid],
		  [], [AC_MSG_ERROR([Could not find libuuid])])
PKG_CHECK_MODULES([devmapper], [devmapper],
		  [], [AC_MSG_ERROR([Could not find libdevmapper])])

# dmrt-trace collector (can be disabled to match RTIER_TRACE=n).
AC_ARG_ENABLE([trace],
	[AS_HELP_STRING([--disable-trace],
			[do not build the dmrt-trace collector])],
	[enable_trace="$enableval"], [enable_trace=yes])
AM_CONDITIONAL([BUILD_TRACE], [test "x$enable_trace" != xno])

# Bash completion install directory for the dmradm completion file.
# Auto-detect via pkg-config bash-completion when available; fall back to
# the legacy /etc/bash_completion.d. --with-bash-completion-dir=DIR
# overrides, =no disables installing the completion file.
AC_ARG_WITH([bash-completion-dir],
	[AS_HELP_STRING([--with-bash-completion-dir=DIR],
			[bash completion directory (default: pkg-config
			 bash-completion's completionsdir, else
			 /etc/bash_completion.d)])],
	[with_bashcompdir="$withval"],
	[with_bashcompdir=""])
# Autoconf reports a bare --with-foo as withval "yes": treat it exactly
# like the not-given case (auto-detect) instead of installing into a
# directory literally named "yes".
AS_IF([test "x$with_bashcompdir" = xno],
	[BASHCOMPDIR=""],
	[AS_IF([test -n "$with_bashcompdir" -a "x$with_bashcompdir" != xyes],
		[BASHCOMPDIR="$with_bashcompdir"],
		[PKG_CHECK_EXISTS([bash-completion],
			[BASHCOMPDIR="`$PKG_CONFIG --variable=completionsdir bash-completion`"],
			[BASHCOMPDIR="/etc/bash_completion.d"])])])
AC_SUBST([BASHCOMPDIR])
AM_CONDITIONAL([INSTALL_BASH_COMPLETION],
	       [test -n "$BASHCOMPDIR"])

AC_CONFIG_FILES([
	Makefile
	man/Makefile
        src/Makefile
])

AC_OUTPUT

