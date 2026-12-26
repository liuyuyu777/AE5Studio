#!/bin/bash
# 启动后端服务（脱离当前 WSL 会话）。app 通过 wsl.exe 调这个脚本。
set -u
pkill -f ae5_backend.py 2>/dev/null
# 等端口真正释放，否则新进程 bind 会失败（app 里表现为“后端启动失败”空错误）
for i in $(seq 1 40); do
  ss -ltn 2>/dev/null | grep -qE ':(17890|17891)\b' || break
  sleep 0.1
done
cd /root/ae5 || exit 1
try_start() {
  : > /root/ae5/backend.log
  setsid python3 /root/ae5/pack/work/ae5_backend.py > /root/ae5/backend.log 2>&1 < /dev/null &
  for i in $(seq 1 40); do
    sleep 0.2
    if grep -q BACKEND_READY /root/ae5/backend.log 2>/dev/null; then return 0; fi
  done
  return 1
}
if try_start; then echo BACKEND_OK; exit 0; fi
pkill -f ae5_backend.py 2>/dev/null
sleep 1
if try_start; then echo BACKEND_OK; exit 0; fi
echo BACKEND_FAIL
tail -20 /root/ae5/backend.log 2>/dev/null
exit 1