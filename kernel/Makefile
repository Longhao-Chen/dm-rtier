# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>

obj-m += dm-rtier.o

RTIER_TRACE ?= y

dm-rtier-y += dm-rtier-target.o dm-rtier-metadata.o dm-rtier-reclaim.o \
	dm-rtier-mblock.o dm-rtier-flush.o dm-rtier-ckpt.o dm-rtier-discard.o \
	dm-rtier-load.o dm-rtier-bitmap.o dm-rtier-zone.o dm-rtier-promote.o

ifeq ($(RTIER_TRACE),y)
dm-rtier-y += dm-rtier-trace.o dm-rtier-trace-state.o
ccflags-y += -DCONFIG_RTIER_TRACE=1
endif

# 共享头在 ../shared（repo 内 `make -C kernel` 与 DKMS 的
# M=.../build/kernel 两种上下文里 ../shared 都解析到同一处；内核 .c 里的
# #include "dm-rtier-*.h" 一行不改）。
ccflags-y += -I$(src) -I$(src)/../shared

# Distributions can backport the extra dm_io() argument without changing
# the base kernel version. Check the target headers, not LINUX_VERSION_CODE.
CFLAGS_dm-rtier-reclaim.o += $(call try-run, \
	printf '%s\n' '$(pound)include <linux/dm-io.h>' \
	'static inline int probe(void) {' \
	'  return dm_io(0$(comma) 1$(comma) 0$(comma) 0$(comma) 0$(comma) 0);' \
	'}' | \
	$(CC) $(NOSTDINC_FLAGS) $(LINUXINCLUDE) $(KBUILD_CPPFLAGS) \
	$(KBUILD_CFLAGS) $(KBUILD_CFLAGS_MODULE) $(CFLAGS_MODULE) \
	-fsyntax-only -x c -, -DRTIER_DM_IO_HAS_UNSUP_BITS)

KVERSION ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVERSION)/build
PWD := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

modules_install:
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install

.PHONY: all clean modules_install
