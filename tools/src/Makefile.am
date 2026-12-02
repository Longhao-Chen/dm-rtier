# SPDX-License-Identifier: CC0-1.0
#
# Copyright (C) 2020 Western Digital Corporation or its affiliates.
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>

AM_CPPFLAGS = -O2 -Wall -Wextra -Wno-unused-parameter \
	      $(kmod_CFLAGS) $(blkid_CFLAGS) $(uuid_CFLAGS) $(devmapper_CFLAGS) \
	      $(libudev_CFLAGS)

sbin_PROGRAMS = dmradm

if BUILD_TRACE
sbin_PROGRAMS += dmrt-trace
dmrt_trace_SOURCES = dmrt_trace.c
dmrt_trace_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/src -I$(top_srcdir)/../shared
dmrt_trace_LDADD =
endif

CFILES = dmr_dev.c \
	dmr_lib.c \
	dmr_format.c \
	dmr_check.c \
	dmr_repair.c \
	dmr_recover.c \
	dmr_devmapper.c \
	dmr_dump.c \
	dmr_dumpfmt.c \
	dmr_status.c \
	dmradm.c
HFILES = dmr.h \
	dmr_internal.h

dmradm_SOURCES = ${CFILES} ${HFILES}
dmradm_LDADD =
dmradm_LDFLAGS = $(blkid_LIBS) $(uuid_LIBS) $(devmapper_LIBS) $(kmod_LIBS) \
		 $(libudev_LIBS)

# --disable-trace must not leave a stale y-configured collector behind.
clean-local:
	-rm -f dmrt-trace dmrt_trace$(OBJEXT)
