#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# dm-rtier 一键编译安装 / 卸载脚本（根目录）。
#
# 无参数默认：编译并安装（或更新已有的）内核模块 + 用户态工具（dmradm、
# dmrt-trace）两者。
#
# 用法：
#   ./install.sh                 安装 / 更新 内核模块 + 用户态工具（默认）
#   ./install.sh kernel          只安装 / 更新内核模块（DKMS）
#   ./install.sh tools           只安装 / 更新用户态工具 dmradm/dmrt-trace
#   ./install.sh uninstall       卸载内核模块 + 用户态工具
#   ./install.sh uninstall-kernel 只卸载内核模块
#   ./install.sh uninstall-tools  只卸载用户态工具
#   ./install.sh --no-reload kernel
#                                只更新磁盘上的模块镜像，不卸载/重载运行中模块
#   ./install.sh -h|--help       打印本用法
#
# 内核模块走 scripts/dkms-install.sh（干净版 DKMS 源，remove/add/build/install +
# modprobe）；dmradm/dmrt-trace 走 tools 的 autotools 流程（autogen/configure/
# make/make install，默认安装到 /usr/sbin）。
set -euo pipefail

# Kernel/collector compile switch: y (default) or n. n must remove all trace
# code from the module and skip building dmrt-trace.
RTIER_TRACE=${RTIER_TRACE:-y}
case "$RTIER_TRACE" in
	y|n) ;;
	*) echo "error: RTIER_TRACE must be y or n" >&2; exit 1 ;;
esac
export RTIER_TRACE

# DKMS 包名（= dkms.conf 的 PACKAGE_NAME，用于 dkms -m 与 /usr/src 目录）。
NAME=dm-rtier
# 内核模块名（加载后 /sys/module 目录名）：Kbuild 把 .ko 文件名里的 '-' 归一为
# '_'（KBUILD_MODNAME），sysfs 与 modprobe 必须用 dm_rtier——用连字符读
# /sys/module/dm-rtier/ 恒不存在，卸载守卫会退化成死代码。
KMOD=dm_rtier
REPO_ROOT="$(cd "$(dirname "$0")" && pwd)"
# The version is single-sourced from dkms.conf (PACKAGE_VERSION): the DKMS
# package version, the /usr/src/dm-rtier-<VER> directory and the dkms -v
# argument must all agree with it.
VER=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"$/\1/p' "$REPO_ROOT/dkms.conf")
[ -n "$VER" ] || { echo "error: PACKAGE_VERSION not found in dkms.conf" >&2; exit 1; }

usage() {
	cat <<'EOF'
dm-rtier 一键编译安装 / 卸载脚本（根目录）。

无参数默认：编译并安装（或更新已有的）内核模块 + 用户态工具（dmradm、
dmrt-trace）两者。

用法：
  ./install.sh                   安装 / 更新 内核模块 + 用户态工具（默认）
  ./install.sh kernel            只安装 / 更新内核模块（DKMS）
  ./install.sh tools             只安装 / 更新用户态工具 dmradm/dmrt-trace
  ./install.sh uninstall         卸载内核模块 + 用户态工具
  ./install.sh uninstall-kernel  只卸载内核模块
  ./install.sh uninstall-tools   只卸载用户态工具
  ./install.sh -h|--help         打印本用法

选项：
  --no-reload   只把模块镜像装到磁盘，不 modprobe -r / modprobe，也不做
                “运行镜像 = 已安装镜像”的硬自检；用于模块仍被引用（refcnt>0，
                例如 target 在跑或引用残留）时先更新磁盘镜像。运行中的仍是
                旧镜像，需重启或引用释放后执行
                'modprobe -r dm_rtier && modprobe dm_rtier' 才生效。
                只对 kernel（以及默认的 all）有意义；对 tools 无效果。
EOF
}

# ---------------------------------------------------------------- kernel

install_kernel() {
	echo "==> 安装内核模块 ${NAME}（DKMS，RTIER_TRACE=${RTIER_TRACE}，no-reload=${NO_RELOAD}）"
	if [ "$NO_RELOAD" = yes ]; then
		"$REPO_ROOT/scripts/dkms-install.sh" --no-reload
	else
		"$REPO_ROOT/scripts/dkms-install.sh"
	fi
}

uninstall_kernel() {
	echo "==> 卸载内核模块 ${NAME}"
	# 模块仍被引用（refcnt > 0）时拒绝卸载，避免半卸载后继续跑。
	if [ -f "/sys/module/${KMOD}/refcnt" ]; then
		rc=$(cat "/sys/module/${KMOD}/refcnt" 2>/dev/null || echo 0)
		if [ "$rc" != "0" ]; then
			echo "error: ${KMOD} refcnt=${rc}（模块仍被引用：可能有 target 在跑，也可能是引用残留），拒绝卸载" >&2
			exit 1
		fi
		sudo modprobe -r "$KMOD"
	fi
	sudo dkms remove -m "$NAME" -v "$VER" --all 2>/dev/null || true
	echo "==> 内核模块已卸载"
}

# ---------------------------------------------------------------- tools

# dmradm 的 autotools 构建依赖。缺任何一个都会让 autogen/configure 失败；
# 其中缺 pkg-config 宏文件（pkg.m4，含 PKG_CHECK_MODULES）的典型症状是
# autoconf 报 "possibly undefined macro: AC_MSG_ERROR"——报错漂移到内置宏，
# 与项目代码无关，容易误诊。
check_tools_deps() {
	local missing=0
	local tool m4dir pkg

	# 构建链可执行文件（C 编译器 cc/gcc 任一即可）
	for tool in autoconf automake libtoolize pkg-config make; do
		if ! command -v "$tool" >/dev/null 2>&1; then
			echo "error: 缺少构建工具 '$tool'" >&2
			missing=1
		fi
	done
	if ! command -v cc >/dev/null 2>&1 && ! command -v gcc >/dev/null 2>&1; then
		echo "error: 缺少 C 编译器（cc / gcc）" >&2
		missing=1
	fi

	# pkg-config 宏文件 pkg.m4（configure.ac 的 PKG_CHECK_MODULES 依赖它）
	if command -v aclocal >/dev/null 2>&1; then
		m4dir=$(aclocal --print-ac-dir 2>/dev/null | head -1) || m4dir=
		if [ -n "$m4dir" ] && [ ! -f "$m4dir/pkg.m4" ]; then
			echo "error: 缺少 pkg-config 宏文件 '$m4dir/pkg.m4'" >&2
			missing=1
		fi
	fi

	# configure 期 PKG_CHECK_MODULES 硬检查的开发库（.pc 文件）
	if command -v pkg-config >/dev/null 2>&1; then
		for pkg in blkid libkmod libudev uuid devmapper; do
			if ! pkg-config --exists "$pkg" 2>/dev/null; then
				echo "error: 缺少开发库 '$pkg'（pkg-config 找不到其 .pc 文件，configure 会失败）" >&2
				missing=1
			fi
		done
	fi

	if [ "$missing" -ne 0 ]; then
		cat >&2 <<'EOF'
构建依赖缺失。Debian/Ubuntu 可用以下命令补齐：
  apt-get install autoconf automake libtool pkg-config make gcc \
                  libblkid-dev libkmod-dev libudev-dev uuid-dev libdevmapper-dev
其他发行版请用对应的包管理器安装等价包。
EOF
		exit 1
	fi
}

install_tools() {
	check_tools_deps
	echo "==> 编译并安装 dmradm/dmrt-trace（autotools，RTIER_TRACE=${RTIER_TRACE}）"
	cd "$REPO_ROOT/tools"
	./autogen.sh
	if [ "$RTIER_TRACE" = n ]; then
		./configure --disable-trace
	else
		./configure
	fi
	make
	if [ "$RTIER_TRACE" = n ]; then
		# configure --disable-trace does not remove a stale binary from a
		# previous y configure; packaging/install must not leave it behind.
		rm -f src/dmrt-trace src/dmrt_trace-dmrt_trace.o
	fi
	sudo make install
	if [ "$RTIER_TRACE" = n ]; then
		# A previous y install may have put dmrt-trace and its man page
		# in the system; --disable-trace must remove them, not just
		# avoid rebuilding the work-tree binary.
		sudo rm -f /usr/sbin/dmrt-trace /usr/local/sbin/dmrt-trace \
			/usr/share/man/man8/dmrt-trace.8.gz \
			/usr/local/share/man/man8/dmrt-trace.8.gz \
			/usr/share/man/man8/dmrt-trace.8 \
			/usr/local/share/man/man8/dmrt-trace.8
	fi
	echo "==> dmradm/dmrt-trace 已安装：$(command -v dmradm 2>/dev/null || echo /usr/sbin/dmradm)"
}

uninstall_tools() {
	echo "==> 卸载 dmradm/dmrt-trace"
	# 已 configure 的树用 make uninstall（尊重当时的 --prefix）；不要再用
	# 无条件删除 /usr 和 /usr/local 两套二进制，否则可能误删另一份安装。
	if [ -f "$REPO_ROOT/tools/Makefile" ]; then
		( cd "$REPO_ROOT/tools" && sudo make uninstall )
	else
		# 没有 Makefile 时才按默认 prefix（AC_PREFIX_DEFAULT(/usr)）回退。
		sudo rm -f /usr/sbin/dmradm /usr/local/sbin/dmradm
		sudo rm -f /usr/share/bash-completion/completions/dmradm \
			/etc/bash_completion.d/dmradm
	fi
	# 无论当前配置是 y 还是 --disable-trace，都清掉旧版本可能安装的
	# collector 及其 man 页；这不是另一份 dmradm 安装。
	sudo rm -f /usr/sbin/dmrt-trace /usr/local/sbin/dmrt-trace \
		/usr/share/man/man8/dmrt-trace.8.gz \
		/usr/local/share/man/man8/dmrt-trace.8.gz \
		/usr/share/man/man8/dmrt-trace.8 \
		/usr/local/share/man/man8/dmrt-trace.8
	echo "==> dmradm/dmrt-trace 已卸载"
}

# ---------------------------------------------------------------- 分派

# 选项与命令分开解析，允许 "kernel --no-reload" 与 "--no-reload kernel"。
NO_RELOAD=no
COMMANDS=()
while [ $# -gt 0 ]; do
	case "$1" in
	--no-reload) NO_RELOAD=yes ;;
	-h|--help|help) usage; exit 0 ;;
	-*)
		echo "error: 未知选项 '$1'" >&2
		usage >&2
		exit 1
		;;
	*) COMMANDS+=("$1") ;;
	esac
	shift
done

if [ ${#COMMANDS[@]} -gt 1 ]; then
	echo "error: 一次只能给一个命令：${COMMANDS[*]}" >&2
	usage >&2
	exit 1
fi
CMD="${COMMANDS[0]:-all}"

case "$CMD" in
	uninstall|uninstall-kernel|uninstall-tools)
		if [ "$NO_RELOAD" = yes ]; then
			echo "warn: --no-reload 只用于安装，卸载时忽略" >&2
		fi
		;;
esac

case "$CMD" in
	""|all)
		install_kernel
		install_tools
		;;
	kernel)
		install_kernel
		;;
	tools)
		if [ "$NO_RELOAD" = yes ]; then
			echo "warn: --no-reload 只影响内核模块安装，对 tools 无效果" >&2
		fi
		install_tools
		;;
	uninstall)
		uninstall_kernel
		uninstall_tools
		;;
	uninstall-kernel)
		uninstall_kernel
		;;
	uninstall-tools)
		uninstall_tools
		;;
	*)
		echo "error: 未知命令 '$CMD'" >&2
		usage >&2
		exit 1
		;;
esac
