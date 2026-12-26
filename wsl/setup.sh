#!/bin/bash
# 在 WSL 发行版（Ae5，Ubuntu 22.04）里执行：装运行/编译依赖 + 部署后端、shim 源码与脚本。
# 由 scripts/install-wsl.ps1 调用，也可以手动执行：bash wsl/setup.sh
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
PACK=/root/ae5/pack
WORK="$PACK/work"
ROOT=/root/ae5/root

echo "[deps] qemu-user-static / ffmpeg / python3 / arm-linux-gnueabihf 交叉工具链"
need=""
for p in qemu-user-static ffmpeg python3 gcc-arm-linux-gnueabihf g++-arm-linux-gnueabihf binutils-arm-linux-gnueabihf; do
    dpkg -s "$p" >/dev/null 2>&1 || need="$need $p"
done
if [ -n "$need" ]; then
    export DEBIAN_FRONTEND=noninteractive
    apt-get update -qq
    apt-get install -y -qq $need >/dev/null
fi
echo "[deps] ok"

echo "[deploy] $WORK"
mkdir -p "$WORK/shim" "$PACK/bin" "$PACK/src" "$ROOT/tmp" /root/ae5/build
for f in "$HERE"/*.py "$HERE"/*.sh; do
    [ -f "$f" ] || continue
    cp -f "$f" "$WORK/"
done
cp -f "$HERE"/shim/*.cpp "$WORK/shim/"
chmod +x "$WORK"/*.sh 2>/dev/null || true

# /dev/__properties__ 占位文件（20480 字节：16 字节头 + 全 0，与早期版本逐字节一致）
python3 "$HERE/gen_properties.py" "$PACK/bin/__properties__"

python3 -m py_compile "$WORK/ae5_backend.py" && echo "[deploy] BACKEND_PY_OK"

# 旧版模拟器后端曾往 userdata 写 .zeehomb-raw-speed（数字内容）和 .zeehomb-battery。
# 2.37 固件自己的“299 显示”状态文件是双击按键后创建的空文件，不能和旧模拟器伪数据混淆。
# 升级安装时只清掉旧模拟器留下的非空/电池文件；0 字节的状态文件保留，关机重启继续沿用。
UD="$ROOT/tmp/sp/media/flash/userdata"
if [ -f "$UD/.zeehomb-raw-speed" ] && [ -s "$UD/.zeehomb-raw-speed" ]; then
    rm -f "$UD/.zeehomb-raw-speed"
fi
rm -f "$UD/.zeehomb-battery"

# 如果之前已经刷过包（/root/ae5/root 里有固件 root），顺手确保 shim 已按当前源码编译
if [ -f "$ROOT/lib/libc.so.6" ]; then
    sed -i 's/\r$//' "$WORK"/build_shim2.sh "$WORK"/build_shim_md.sh "$WORK"/ensure_shims.sh 2>/dev/null || true
    bash "$WORK/ensure_shims.sh" "$ROOT" || echo "[deploy] shim build failed (首次刷包时会再试)"
fi

# 重启后端：统一走 backend_launch.sh（等端口释放、把日志写到 /root/ae5/backend.log、等 BACKEND_READY）
if [ -f "$WORK/backend_launch.sh" ]; then
    echo "[deploy] backend_launch.sh"
    sed -i 's/\r$//' "$WORK/backend_launch.sh"
    bash "$WORK/backend_launch.sh"
else
    pkill -f "[a]e5_backend.py" 2>/dev/null || true
    sleep 1
    cd /root/ae5
    setsid nohup python3 "$WORK/ae5_backend.py" > /tmp/ae5_backend.log 2>&1 < /dev/null &
    sleep 3
    ss -ltn | grep 1789 || echo NO_LISTEN
fi