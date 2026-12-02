# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# 薄分发入口：内核模块本体在 kernel/，用户态在 tools/，共享头在 shared/。
# 仓库目录与构建隔离（薄分发入口）。

.PHONY: all kernel tools unit dkms install uninstall \
	install-kernel install-tools uninstall-kernel uninstall-tools clean

RTIER_TRACE ?= y

ifeq ($(strip $(RTIER_TRACE)),)
$(error RTIER_TRACE must be y or n)
endif
ifneq ($(RTIER_TRACE),y)
ifneq ($(RTIER_TRACE),n)
$(error RTIER_TRACE must be y or n)
endif
endif

all: kernel

kernel:
	$(MAKE) -C kernel RTIER_TRACE=$(RTIER_TRACE)

tools:
	cd tools && ./autogen.sh && \
		./configure $(if $(filter n,$(RTIER_TRACE)),--disable-trace) && \
		$(MAKE)
	@if [ "$(RTIER_TRACE)" = n ]; then \
		rm -f tools/src/dmrt-trace tools/src/dmrt_trace-dmrt_trace.o; \
	fi

unit:
	$(MAKE) -C tests/unit

dkms:
	scripts/dkms-install.sh

# 一键编译安装 / 卸载（转发到根目录 install.sh）。
install:
	./install.sh

uninstall:
	./install.sh uninstall

install-kernel:
	./install.sh kernel

install-tools:
	./install.sh tools

uninstall-kernel:
	./install.sh uninstall-kernel

uninstall-tools:
	./install.sh uninstall-tools

clean:
	$(MAKE) -C kernel clean
	$(MAKE) -C tests/unit clean
	@if [ -f tools/Makefile ]; then $(MAKE) -C tools clean; \
	else echo "tools/ not configured (run tools/autogen.sh && tools/configure)"; fi
