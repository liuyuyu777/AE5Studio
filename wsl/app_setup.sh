#!/bin/bash
# 软件侧：把一个固件包装进启动器根目录（刷入）
# 用法: app_setup.sh <PACK.BIN> [DEST]
set -u
PACK="${1:?usage: app_setup.sh <PACK.BIN> [DEST]}"
DEST="${2:-/root/ae5/root}"
WORK="$(cd "$(dirname "$0")" && pwd)"

echo "INSTALL_BEGIN $PACK"
bash "$WORK/rebuild_root_fixed.sh" "$PACK" "$DEST"
rc=$?
if [ $rc -ne 0 ]; then echo "INSTALL_FAILED rc=$rc"; exit $rc; fi

# 装 shim：缺失时现场用刚解出的固件 root 里的 libc 编译（源码见 wsl/shim/）
if [ ! -f /root/ae5/build/libpropshack_m1.so ] || [ ! -f /root/ae5/build/libsegv_m1.so ] \
   || [ ! -f /root/ae5/build/libpropshack_md.so ]; then
  bash "$WORK/ensure_shims.sh" "$DEST" || true
fi
if [ -f /root/ae5/build/libpropshack_m1.so ] && [ -f /root/ae5/build/libsegv_m1.so ]; then
  cp -f /root/ae5/build/libpropshack_m1.so "$DEST/tmp/sp/application/lib/libpropshack.so"
  cp -f /root/ae5/build/libsegv_m1.so "$DEST/tmp/sp/application/lib/libsegv.so"
  chmod 755 "$DEST/tmp/sp/application/lib/libpropshack.so" "$DEST/tmp/sp/application/lib/libsegv.so"
else
  echo "SHIM_MISSING /root/ae5/build/libpropshack_m1.so"
  echo "INSTALL_FAILED shim"
  exit 5
fi
md5sum "$PACK" | awk '{print "PACK_MD5 "$1}'
echo "INSTALL_OK $DEST"