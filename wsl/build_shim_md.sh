#!/bin/bash
# MiniDash（第三方非 Qt 固件）专用迷你 shim：只做假 /dev/fb0 等最小集合。
# 用法: build_shim_md.sh [GUEST_ROOT]   输出到 /root/ae5/build/libpropshack_md.so
set -eux
WORK="$(cd "$(dirname "$0")" && pwd)"
GUEST="${1:-/root/ae5/root}"
OUT="${OUT:-/root/ae5/build}"
GCCDIR="$(dirname "$(arm-linux-gnueabihf-g++ -print-libgcc-file-name)")"
mkdir -p "$OUT"

COMMON=(-O2 -fPIC -fno-exceptions -fno-rtti -fno-stack-protector -fno-threadsafe-statics)
LINK=(-shared -nostdlib -L"$GUEST/lib" -L"$GUEST/usr/lib" -l:libc.so.6 -l:libdl.so.2 -lgcc)

arm-linux-gnueabihf-g++ -c "${COMMON[@]}" -o "$OUT/propshack_md.o" "$WORK/shim/propshack_md.cpp"
arm-linux-gnueabihf-gcc "${LINK[@]}" -o "$OUT/libpropshack_md.so" \
  "$OUT/propshack_md.o" "$GCCDIR/crtbeginS.o" "$GCCDIR/crtendS.o"

ls -l "$OUT/libpropshack_md.so"