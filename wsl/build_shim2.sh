#!/bin/bash
# 用固件(guest)自己的 libc.so.6 / libdl.so.2 链接 shim，避免依赖宿主 GLIBC_2.34。
# 用法: build_shim2.sh [GUEST_ROOT]   输出到 /root/ae5/build
set -eux
WORK="$(cd "$(dirname "$0")" && pwd)"
GUEST="${1:-/root/ae5/root}"
OUT="${OUT:-/root/ae5/build}"
GCCDIR="$(dirname "$(arm-linux-gnueabihf-g++ -print-libgcc-file-name)")"
mkdir -p "$OUT"

COMMON=(-O2 -fPIC -fno-exceptions -fno-rtti -fno-stack-protector -fno-threadsafe-statics)
LINK=(-shared -nostdlib -L"$GUEST/lib" -L"$GUEST/usr/lib" -l:libc.so.6 -l:libdl.so.2 -lgcc)

arm-linux-gnueabihf-g++ -c "${COMMON[@]}" -DNOSKIP -o "$OUT/propshack_m1.o" "$WORK/shim/propshack_m1.cpp"
arm-linux-gnueabihf-gcc "${LINK[@]}" -o "$OUT/libpropshack_m1.so" \
  "$OUT/propshack_m1.o" "$GCCDIR/crtbeginS.o" "$GCCDIR/crtendS.o"

arm-linux-gnueabihf-g++ -c "${COMMON[@]}" -o "$OUT/segv.o" "$WORK/shim/segv.cpp"
arm-linux-gnueabihf-gcc "${LINK[@]}" -o "$OUT/libsegv_m1.so" \
  "$OUT/segv.o" "$GCCDIR/crtbeginS.o" "$GCCDIR/crtendS.o"

ls -l "$OUT"/libpropshack_m1.so "$OUT"/libsegv_m1.so
for f in "$OUT"/libpropshack_m1.so "$OUT"/libsegv_m1.so; do
  echo "=== $f ==="
  arm-linux-gnueabihf-readelf -d "$f" | grep NEEDED || true
  arm-linux-gnueabihf-readelf -V "$f" | grep -E 'Name:' || true
done