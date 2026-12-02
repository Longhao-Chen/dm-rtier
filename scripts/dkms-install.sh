#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# 组装最小 DKMS 源目录（kernel/ + shared/ + dkms.conf）并走完整
# add/build/install。构建隔离 —— 干净版 DKMS 源（只含 kernel/+shared/+dkms.conf）。
#
# 取代旧的「cp -r. /usr/src/dm-rtier-1.0.0」整仓拷贝：源目录里只保留内核
# 模块 + 共享头，不含 tools/tests/docs 等内容。
#
# 选项：
#   --no-reload  只更新磁盘上的模块镜像：跳过 refcnt 前置检查、modprobe -r、
#                modprobe 和「运行镜像 = 已安装镜像」的硬自检。用于模块仍被
#                引用（target 在跑或引用残留）时先安装。运行中的仍是旧镜像，
#                需重启或引用释放后 'modprobe -r dm_rtier && modprobe dm_rtier'
#                才生效。
set -euo pipefail

NO_RELOAD=no
while [ $# -gt 0 ]; do
	case "$1" in
	--no-reload) NO_RELOAD=yes ;;
	-h|--help)
		echo "usage: $0 [--no-reload]" >&2
		exit 0
		;;
	*)
		echo "error: unknown argument '$1'" >&2
		echo "usage: $0 [--no-reload]" >&2
		exit 1
		;;
	esac
	shift
done

# Kernel/collector compile switch. The assembled source tree gets the same
# value in dkms.conf's MAKE[0], so DKMS rebuilds use the requested variant.
RTIER_TRACE=${RTIER_TRACE:-y}
case "$RTIER_TRACE" in
	y|n) ;;
	*) echo "error: RTIER_TRACE must be y or n" >&2; exit 1 ;;
esac

# DKMS 包名（= dkms.conf 的 PACKAGE_NAME，用于 /usr/src 目录与 dkms -m）。
NAME=dm-rtier
# 内核模块名（加载后 /sys/module 目录名）：Kbuild 把 .ko 文件名里的 '-' 归一为
# '_'（KBUILD_MODNAME），所以 sysfs 与 modprobe 必须用 dm_rtier——用连字符读
# /sys/module/dm-rtier/ 恒不存在，卸载守卫会退化成死代码、更新时装完仍跑旧镜像。
KMOD=dm_rtier
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# Version single-sourced from dkms.conf (PACKAGE_VERSION), same as install.sh:
# the DKMS source directory and the installed package must agree with the
# dkms.conf the build reads.
VER=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"$/\1/p' "$REPO_ROOT/dkms.conf")
[ -n "$VER" ] || { echo "error: PACKAGE_VERSION not found in dkms.conf" >&2; exit 1; }
SRC="/usr/src/${NAME}-${VER}"

cd "$REPO_ROOT"

# 前置：默认要求模块可卸载（refcnt == 0），避免半卸载后继续。
# --no-reload 只更新磁盘镜像、保持模块加载：refcnt 非 0 也继续（target 在跑
# 或引用残留时这正是想要的），此时运行中的仍是旧镜像。
if [ -f "/sys/module/${KMOD}/refcnt" ]; then
	rc=$(cat "/sys/module/${KMOD}/refcnt" 2>/dev/null || echo 0)
	if [ "$rc" != "0" ]; then
		if [ "$NO_RELOAD" = yes ]; then
			echo "warn: ${KMOD} refcnt=${rc}，模块仍被引用；--no-reload 跳过卸载，只更新磁盘镜像" >&2
			echo "warn: 运行中的仍是旧镜像，重启或引用释放后重载才生效" >&2
		else
			echo "error: ${KMOD} refcnt=${rc}（模块仍被引用：可能有 target 在跑，也可能是引用残留），拒绝卸载" >&2
			echo "       只想更新磁盘镜像时加 --no-reload（运行中的仍是旧镜像）" >&2
			exit 1
		fi
	elif [ "$NO_RELOAD" = no ]; then
		sudo modprobe -r "$KMOD"
	fi
fi

# 1. 组装最小源码树（只拷 kernel/ + shared/ + dkms.conf）。
sudo rm -rf "$SRC"
sudo mkdir -p "$SRC"
sudo cp -r kernel "$SRC/kernel"
sudo cp -r shared "$SRC/shared"
sudo cp dkms.conf "$SRC/dkms.conf"
sudo sed -i "s#MAKE\[0\]=\"make #MAKE[0]=\"make RTIER_TRACE=${RTIER_TRACE} #" "$SRC/dkms.conf"
git rev-parse --short HEAD | sudo tee "$SRC/GIT_COMMIT" >/dev/null 2>&1 || true

# 关键卫生：拷贝树必须剔除一切构建产物。仓库 kernel/ 里若残留其它内核编译的
# *.o/*.ko/.*.cmd/Module.symvers（例如在仓库内跑过 make 验证），DKMS 的 make 会因
# 产物时间戳新于源码而跳过重编，装出混合内核版本的坏模块——实测表现为错误路径
# refcnt 泄漏、D 状态挂死等随机行为（6.18.48 全量审计轮即被此坑污染）。拷贝即清理，
# 不依赖 dkms remove 的语义。
sudo find "$SRC/kernel" \( -name '*.o' -o -name '*.ko' -o -name '.*.cmd' \
	-o -name 'Module.symvers' -o -name 'modules.order' \) -delete

# 2. 标准 DKMS 流程（remove 清旧构建产物，避免装上前一天的旧构建）。
sudo dkms remove -m "$NAME" -v "$VER" --all 2>/dev/null || true
sudo dkms add    -m "$NAME" -v "$VER"
sudo dkms build  -m "$NAME" -v "$VER"
sudo dkms install -m "$NAME" -v "$VER"

# --no-reload：不碰运行中模块。dkms remove/install 只改磁盘 .ko，内存里仍是
# 旧镜像；这里不做 modprobe，也不把 srcversion 不一致当失败（那是预期状态）。
if [ "$NO_RELOAD" = yes ]; then
	if [ ! -f "/sys/module/${KMOD}/srcversion" ]; then
		echo "==> 磁盘镜像已安装；模块当前未加载（--no-reload 未加载它）"
		exit 0
	fi
	running=$(cat "/sys/module/${KMOD}/srcversion" 2>/dev/null || true)
	installed=$(modinfo -F srcversion "$KMOD" 2>/dev/null || true)
	echo "srcversion: running=${running:-?} installed=${installed:-?}"
	if [ -n "$running" ] && [ -n "$installed" ] &&
	   [ "$running" = "$installed" ]; then
		echo "==> 磁盘镜像已安装，运行中镜像已是同一版本（无需重载）"
	else
		echo "warn: 磁盘镜像已更新；运行中仍是旧镜像（--no-reload 未卸载模块）" >&2
		echo "warn: 重启后生效，或引用释放后执行：" >&2
		echo "warn:   sudo modprobe -r ${KMOD} && sudo modprobe ${KMOD}" >&2
	fi
	exit 0
fi

sudo modprobe "$KMOD"

# 身份自检：装完必须跑新镜像。dkms install 只替换磁盘 .ko、不替换已加载镜像；
# 若卸载到加载之间模块被别处重新拉起（或本次构建实际跳过/失败），内存里仍是旧镜像
# 而 srcversion 看着正常。running != installed 即判定失败，阻止"装完跑旧代码"。
running=$(cat "/sys/module/${KMOD}/srcversion" 2>/dev/null || true)
installed=$(modinfo -F srcversion "$KMOD" 2>/dev/null || true)
echo "srcversion: running=${running:-?} installed=${installed:-?}"
if [ -z "$running" ] || [ -z "$installed" ] || [ "$running" != "$installed" ]; then
	echo "error: installed module identity not verified" >&2
	echo "       (running ${running:-?}, installed ${installed:-?})" >&2
	echo "       the module did not load, modinfo failed, or a stale image is" >&2
	echo "       live; run 'modprobe -r ${KMOD} && modprobe ${KMOD}' and re-check" >&2
	exit 1
fi
