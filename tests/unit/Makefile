# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Unit tests for the dm-rtier userspace helpers.
#
# These do not need root or a zoned device. Build and run with:
#
#	make && ./test_units
#
# or with sanitizers, which is how the uninitialised-memory bug in dmradm
# was originally found:
#
#	make asan && ./test_units

SRCDIR    := ../../tools/src
GENDIR    := gen

# dmr.h does #include "config.h", which normally comes from autoconf. If the
# tools tree has not been configured, fall back to a generated stub so that
# the unit tests can always be built standalone.
CONFIG_H  := $(GENDIR)/config.h

CFLAGS  ?= -O1 -g
CFLAGS  += -Wall -Wextra -Wno-unused-parameter -std=gnu11
# shared/: the shared kernel/userspace pure-C headers.
CPPFLAGS += -I$(SRCDIR) -I$(GENDIR) -I../../shared

PKGS     := blkid uuid libkmod libudev devmapper
PKG_CFLAGS := $(shell pkg-config --cflags $(PKGS) 2>/dev/null)
PKG_LIBS   := $(shell pkg-config --libs $(PKGS) 2>/dev/null)

# dmr_dev.c and dmr_lib.c provide the non-inline helpers under test
# (address mapping, CRC); dmr_dumpfmt.c is the pure formatter used by
# --dump (role classification, JSON escaping); dmr_recover.c supplies
# dmr_recover_min_ssd_zones() (replacement-SSD minimum estimate) and
# dmr_format.c its dmr_write_super() dependency. dmradm.c is
# deliberately excluded: it holds main().
OBJS := test_units.o dmr_dev.o dmr_lib.o dmr_dumpfmt.o dmr_recover.o \
	dmr_format.o

TARGET := test_units

.PHONY: all asan clean run
all: $(TARGET)

# Header dependencies: dmr.h, the shared kernel/userspace headers and the
# generated config.h must all force a rebuild when they change - without
# this, a stale .o from an interrupted run silently links old code (a
# mutation in dmr.h plus a leftover object once produced a false-green
# run). -MMD/-MP emit per-object .d files; -include wires them in.
DEPFLAGS := -MMD -MP
DEPS := $(OBJS:.o=.d)

CFLAGS += $(DEPFLAGS)
-include $(DEPS)

asan: CFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
asan: LDFLAGS += -fsanitize=address,undefined
asan: clean $(TARGET)

$(CONFIG_H):
	@mkdir -p $(GENDIR)
	@{ \
	  echo '/* Generated fallback for standalone unit test builds. */'; \
	  echo '#ifndef DM_RTIER_TEST_CONFIG_H'; \
	  echo '#define DM_RTIER_TEST_CONFIG_H'; \
	  echo '/* autoconf normally supplies these via AC_USE_SYSTEM_EXTENSIONS */'; \
	  echo '#ifndef _GNU_SOURCE'; \
	  echo '#define _GNU_SOURCE 1'; \
	  echo '#endif'; \
	  echo '#define HAVE_BLK_ZONE_REP_V2 1'; \
	  echo '#endif'; \
	} > $@

test_units.o: test_units.c $(CONFIG_H)
	$(CC) $(CPPFLAGS) $(PKG_CFLAGS) $(CFLAGS) -c -o $@ $<

dmr_%.o: $(SRCDIR)/dmr_%.c $(CONFIG_H)
	$(CC) $(CPPFLAGS) $(PKG_CFLAGS) $(CFLAGS) -c -o $@ $<

$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(PKG_LIBS)

run: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET) *.o *.d
	rm -rf $(GENDIR)
