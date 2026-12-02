# SPDX-License-Identifier: CC0-1.0
#
# Copyright (C) 2020 Western Digital Corporation or its affiliates.
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>

ACLOCAL_AMFLAGS = -I m4

SUBDIRS = src man
EXTRA_DIST = autogen.sh COPYING.GPL CONTRIBUTING README.md completion/dmradm

# Bash completion for dmradm, installed to the directory detected in
# configure.ac (disabled with --without-bash-completion-dir).
if INSTALL_BASH_COMPLETION
bashcompdir = @BASHCOMPDIR@
dist_bashcomp_DATA = completion/dmradm
endif

# The trace file ABI header lives outside tools/ (kernel must include the
# same file). A clean dist tarball must carry it, or a default y build from
# the tarball fails to find <dm-rtier-trace.h>. The source-tree build uses
# ../shared; the dist copy is placed under src/ and found via -I$(top_srcdir)/src.
dist-hook:
	@if [ -f "$(top_srcdir)/../shared/dm-rtier-trace.h" ]; then \
		cp "$(top_srcdir)/../shared/dm-rtier-trace.h" "$(distdir)/src/"; \
	elif [ -f "$(top_srcdir)/src/dm-rtier-trace.h" ]; then \
		cp "$(top_srcdir)/src/dm-rtier-trace.h" "$(distdir)/src/"; \
	else \
		echo "error: dm-rtier-trace.h not found for dist" >&2; exit 1; \
	fi

CLEANFILES = *.tar.gz
DISTCLEANFILES = *.tar.gz configure configure~
