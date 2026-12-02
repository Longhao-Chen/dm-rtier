#!/bin/bash
# dm-rtier 内核构建兼容性探针（只编译，不加载、不改系统）。
#
# 对每个"已装头文件"的内核，用仓库自身规则编译内核模块并判定 PASS/FAIL：
#   make -C <repo>/kernel KVERSION=<kv> [CC=...]
# PASS = 退出码 0（rc=0）；FAIL 时打印去重后的错误种类，便于判断缺哪些 API。
#
# 用法：
#   scripts/kernel-compat-probe.sh                # 探测所有 /usr/src/linux-headers-*-generic
#   scripts/kernel-compat-probe.sh 6.8.0-138-generic 7.0.0-30-generic
#   CC=gcc-14 scripts/kernel-compat-probe.sh 6.18.48-061848-generic   # 指定编译器
#   LOGDIR=/tmp/x scripts/kernel-compat-probe.sh 6.8.0-138-generic    # 指定日志目录
#
# 输出与日志：逐内核一行摘要；完整 make 日志在 $LOGDIR/probe-<kv>.log。
#
# 已知噪音（不计入 warning 数，正常现象，非模块源码警告）：
#   - "warning: the compiler differs from the one used to build the kernel"
#   - "warning: pahole version differs ..."
#   - gcc < 15 编较新内核头文件时的 "‘counted_by’ attribute directive ignored"
#     （该属性 GCC 15 才认识；来自内核自身头文件如 fs.h，不是模块代码）
#
# 工具链提示：以 gcc-14/15 构建的 stable/主线头文件树（如 kernel.ubuntu.com
# mainline）编模块需要 CC>=gcc-14（`-fmin-function-alignment=16`），gcc-13 会直接
# 报 "unrecognized command-line option"。
set -u

# 脚本所在目录的上两级 = 仓库根
SCRIPT_DIR=$(dirname "$(readlink -f "$0")")
REPO=$(dirname "$SCRIPT_DIR")
KDIR_SRC="$REPO/kernel"
LOGDIR=${LOGDIR:-"$REPO/probe-logs"}
mkdir -p "$LOGDIR"

kvs=("$@")
if [ ${#kvs[@]} -eq 0 ]; then
  mapfile -t kvs < <(ls -d /usr/src/linux-headers-*-generic 2>/dev/null \
      | sed -E 's#.*/linux-headers-([0-9].*)-generic#\1-generic#' | sort -V)
fi

overall=0
for kv in "${kvs[@]}"; do
  if [ ! -d "/lib/modules/$kv/build" ]; then
    echo "SKIP  $kv   (no /lib/modules/$kv/build — headers not installed)"
    continue
  fi
  cd "$KDIR_SRC" || { echo "FATAL: no $KDIR_SRC"; exit 1; }
  make clean >/dev/null 2>&1
  log="$LOGDIR/probe-$kv.log"
  # CC 缺省留给内核树自己决定（Ubuntu 头文件通常带 gcc-13 足够；
  # 主线/stable 新树需显式 CC=gcc-14 或更高，见文件头注）。
  if [ -n "${CC:-}" ]; then
    make -j"$(nproc)" KVERSION="$kv" CC="$CC" >"$log" 2>&1
  else
    make -j"$(nproc)" KVERSION="$kv" >"$log" 2>&1
  fi
  rc=$?
  nerr=$(grep -c "error:" "$log")
  # 源码级 warning 数：剔除编译/工具链噪音行
  nwarn=$(grep "warning:" "$log" \
      | grep -vc "compiler differs\|pahole version differs\|counted_by.*attribute")
  if [ $rc -eq 0 ]; then
    size=$(ls -l dm-rtier.ko 2>/dev/null | awk '{print $5}')
    echo "PASS  $kv   (rc=0, warnings=$nwarn, dm-rtier.ko ${size}B)"
    overall=0
  else
    kinds=$(grep -oE "error: [^;]+" "$log" | sort -u | head -8 | tr '\n' '|')
    echo "FAIL  $kv   (rc=$rc, errors=$nerr, warnings=$nwarn)"
    [ -n "$kinds" ] && echo "      $kinds"
    overall=1
  fi
done
cd "$KDIR_SRC" && make clean >/dev/null 2>&1
echo "logs: $LOGDIR"
exit $overall
