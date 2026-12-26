#!/bin/bash
# 确保 /root/ae5/build 下的 ARM shim 与源码同步；缺失或源码有更新时重新编译。
# 链接用的是已解出的固件 root 自带的 libc.so.6 / libdl.so.2（避免 GLIBC_2.34 依赖）。
# 用法: ensure_shims.sh [GUEST_ROOT] [--force]
set -u
WORK="$(cd "$(dirname "$0")" && pwd)"
GUEST="/root/ae5/root"
FORCE=0
for a in "$@"; do
    case "$a" in
        --force) FORCE=1 ;;
        *) GUEST="$a" ;;
    esac
done
OUT="${OUT:-/root/ae5/build}"
SRC="$WORK/shim"

if [ ! -f "$GUEST/lib/libc.so.6" ]; then
    echo "ENSURE_SHIMS_SKIP guest libc not found: $GUEST/lib/libc.so.6"
    echo "  （先刷入一次固件包解出 root，或确认 GUEST_ROOT 路径）"
    exit 1
fi

need_build=0
for pair in "libpropshack_m1.so:propshack_m1.cpp" "libsegv_m1.so:segv.cpp" "libpropshack_md.so:propshack_md.cpp"; do
    out="$OUT/${pair%%:*}"
    src="$SRC/${pair##*:}"
    if [ ! -f "$out" ] || [ "$src" -nt "$out" ]; then need_build=1; fi
done
[ "$FORCE" = 1 ] && need_build=1
if [ "$need_build" = 0 ]; then
    echo "SHIMS_UP_TO_DATE $OUT"
    exit 0
fi

export OUT
bash "$WORK/build_shim2.sh" "$GUEST"
bash "$WORK/build_shim_md.sh" "$GUEST"
echo "SHIMS_BUILT $OUT"