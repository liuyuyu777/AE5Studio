#!/bin/bash
# 解包固件包三个 squashfs 分区 + 补齐 module/default + 造 /dev。
# shim 的安装由调用方（app_setup.sh）在 ensure_shims.sh 编译/确认后完成。
# 用法: rebuild_root_fixed.sh <PACK.BIN> [DEST]
set -euxo pipefail
PACK="${1:?usage: rebuild_root_fixed.sh <PACK.BIN> [DEST]}"
DEST="${2:-/root/ae5/root}"
WORK="$(cd "$(dirname "$0")" && pwd)"
BIN="$(dirname "$WORK")/bin"          # /root/ae5/pack/bin/__properties__（setup.sh 生成）

# 上一次运行可能在 DEST 里挂过 proc/sys，先摘掉再删，否则 rm 会报 Operation not permitted
umount -l "$DEST/proc" 2>/dev/null || true
umount -l "$DEST/sys"  2>/dev/null || true
umount -l "$DEST/dev"  2>/dev/null || true
rm -rf "$DEST"
mkdir -p "$DEST"
python3 "$WORK/extract_fixed.py" "$PACK" "$DEST"

APP="$DEST/tmp/sp/application"
for f in "$APP"/lib/module/*.so; do
  [ -e "$f" ] || continue
  cp -f "$f" "$APP/lib/module/default/"
done

# 之前为了先跑通主界面把这两个删了；但"车机投屏(CarPlay)"和设置菜单就在里面，
# 删了界面里就不出现这些新功能，所以保留。
# rm -f "$DEST/usr/local/lib/libae5settings.so" "$DEST/usr/local/lib/libae5projection.so"

mkdir -p "$DEST/dev" "$DEST/proc" "$DEST/sys" "$DEST/tmp"
for spec in "null 1 3" "zero 1 5" "full 1 7" "random 1 8" "urandom 1 9" "tty 5 0"; do
  set -- $spec
  [ -e "$DEST/dev/$1" ] || mknod -m 666 "$DEST/dev/$1" c "$2" "$3"
done
cp -f "$BIN/__properties__" "$DEST/dev/__properties__"
chmod 444 "$DEST/dev/__properties__"

du -sh "$DEST"
ls -l "$DEST/application/bin/Launcher" 2>/dev/null || ls -l "$APP/bin/Launcher"
echo ROOT_READY