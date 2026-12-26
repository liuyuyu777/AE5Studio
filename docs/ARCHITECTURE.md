# AE5Studio 架构与协议

本文档描述 AE5Studio 的运行结构、端口协议、WSL 侧目录布局以及刷机 / 投屏 / OTA 的实现要点。
对应源码快照：2026-12-23 的正式安装包（前端 `AE5Studio.py` 12-22 版、后端 `ae5_backend.py` 12-20 版、
显示层 shim `propshack_m1.cpp` 12-22 版）。

## 1. 分层

```
Windows 前端  windows/AE5Studio.py（tkinter + Pillow）
      │  wsl.exe -d Ae5 -u root bash -lc ...   （保活 / 调脚本 / 导出日志）
      │  TCP 127.0.0.1:17890  帧流（收）
      │  TCP 127.0.0.1:17891  控制面（发一行 JSON，收一行 JSON）
      │  TCP 0.0.0.0:10930   手机投屏转发 → WSL 127.0.0.1:10930
      │  TCP 0.0.0.0:10086 / 8080  WiFi OTA 接收端（进入 OTA 模式后才监听）
WSL 后端  /root/ae5/pack/work/ae5_backend.py（root）
      │  chroot /root/ae5/root /usr/bin/qemu-arm-static /application/bin/Launcher
      │  LD_PRELOAD=libsegv.so libpropshack.so <固件自带叠加层>
固件进程  Launcher（ARM32 Qt）→ 写 root/tmp/fb0.raw
```

固件进程里的 shim（`libpropshack_m1.so` + `libsegv_m1.so`）负责：

- 假 binder 驱动（`BINDER_WRITE_READ`、服务表、`BR_REPLY`），让 `ProcessState` 通过；
- 假 `/dev/fb0`（`ioctl` 回填 1024×600×32、`mmap` 匿名内存），内容变化时原子替换 `root/tmp/fb0.raw`；
- 假 `/dev/__properties__` 与属性读写；
- 按键 / 触摸注入（后端写 `tmp/ae5.key`、`tmp/ae5.tap`，shim 轮询后用 Qt 事件接口注入）；
- 车况 / MCU 信号注入（后端写 `tmp/ae5.mcu` 等，shim 接管 MCU 模块回调）；
- 投屏视频层合成（读 `tmp/ae5.video`，按固件的 `DisplayControl` 视频层矩形与 UI 合成）；
- 运行期行为修正（如骑行卡档位、灯光、身份等），**不修改固件 BIN**，所有常规固件共用同一份 shim。

MiniDash（第三方非 Qt Launcher）改用迷你 shim `libpropshack_md.so`（`wsl/shim/propshack_md.cpp`），
后端启动时按 Launcher 类型自动选择。

## 2. 控制面协议（17891）

一行一个 JSON 请求，回一行 JSON 响应。主要命令：

| cmd | 关键参数 | 说明 |
|---|---|---|
| `status` | — | running / pid / 分辨率 / 帧数 / fps / install 进度 / mock 状态 / backup 列表 |
| `install` | `bin`（WSL 路径） | 异步刷入固件包，进度轮询 `status.install` |
| `start` / `stop` | — | 启动 / 停止固件 Launcher |
| `ota_stage` / `ota_swap` | 路径 / 校验信息 | WiFi OTA：解包到 `root_next`、切换 root |
| `backup` / `restore` / `list_backups` | `name` | 备份 / 恢复（救砖，恢复后自动补 shim） |
| `postpatch` | `root` | 对固件 root 执行 `ae5_postpatch.py` 特征补丁 |
| `bootanim` / `anim` / `anim_stop` | `name`、`loop` | 开机动画 / 包内动画播放控制 |
| `power` | `off=0/1` | 关机（回放固件关机动画）/ 开机 |
| `key` | `code`、`mode`、`hold` | 注入一次手把按键（自定义键值见 README） |
| `tap` | `x`、`y` | 注入一次触摸 |
| `lamp` | `turn=l/r/none`、`hazard`、`high`、`m`、`hold` | 转向灯 / 双闪 / 远光，含自动回位参数 |
| `mock` | `on` | 模拟车辆信号总开关（关闭时车速归零） |
| `vehicle` | `sidestand`、`seat` | 边撑 / 坐垫状态 |
| `dash` | `mode=park/ride` | 切换停车 / 骑行界面 |
| `dash_layout` / `dash_profile` | `value` | 仪表布局 / 配置探测 |
| `ecact` | `on` | 进入 / 退出 EasyConnect 投屏界面 |
| `mirror_start` / `mirror_stop` / `mirror_status` | — | 手机投屏接收端控制与状态 |
| `mcuframe` / `mcusig` / `mcu_call` | `key`、`hex` / 键值 | 直接注入 MCU 帧 / 信号（逆向调试用） |
| `real` / `raw` / `psig` / `wake` / `shutdown` 等 | — | 车辆实车报文、原始字节、属性信号等调试入口 |

调试示例：

```powershell
python windows\ctl.py 17891 status
python windows\ctl.py 17891 key code=0x1100226      # 发一次 SET 键
python windows\ctl.py 17891 mock on=true
```

## 3. 帧流协议（17890）

```
magic u32 = 0x41453546 ("AE5F")
seq   u32                递增序号
w, h  u32                像素宽高（默认 1024 x 600，按固件假 fb 实际分辨率）
len   u32                data 字节数
data  len 字节            BGRA 像素（4 字节/像素）
```

心跳帧：`magic = 0x41453548 ("AE5H") + seq + fps*10`（u32）。
同一 TCP 连接也接受文本命令（兼容旧前端）：`KEY <code>\n`、`TAP <x> <y>\n`。

帧率实测（参考）：开机淡入全屏合成 5~58 fps；局部小区域刷新约 45 fps；静止画面不重绘（0 fps）。

## 4. WSL 侧目录布局

```
/root/ae5/
├─ pack/
│  ├─ bin/__properties__       /dev/__properties__ 占位文件（20480 字节，setup.sh 生成）
│  ├─ work/                    后端与脚本（本仓库 wsl/ 部署到这里）
│  │  ├─ ae5_backend.py  ae5_mirror.py  ae5_rs485.py  ae5_postpatch.py
│  │  ├─ app_setup.sh  rebuild_root_fixed.sh  extract_fixed.py  sq2.py
│  │  ├─ ensure_shims.sh  build_shim2.sh  build_shim_md.sh  backend_launch.sh
│  │  ├─ gen_properties.py  setup.sh
│  │  └─ shim/                 propshack_m1.cpp  propshack_md.cpp  segv.cpp
│  └─ src/                     （可选）sq2.py 旧位置，extract_fixed.py 也会找
├─ build/                      编译产物：libpropshack_m1.so / libsegv_m1.so / libpropshack_md.so
├─ root/                       当前固件 root（刷入时解包）
├─ root_next/                   OTA 待切换的新固件 root
├─ root_prev/                   OTA 切换后的旧 root（待清理）
├─ backups/                    备份 tar.gz
├─ device_identity.json        模拟器硬件身份（ZEEHO-xxxxxx / MAC），刷固件不变
├─ backend.log                 后端日志
└─ launcher.out                固件 Launcher 输出
```

## 5. 刷入流程（install）

```
install(bin)
  └─ app_setup.sh <bin> /root/ae5/root
       ├─ rebuild_root_fixed.sh
       │    ├─ umount 旧的 proc/sys/dev（如果有）→ rm -rf root
       │    ├─ extract_fixed.py <bin> <root>     # sq2.py 按固定偏移解 3 个 squashfs：
       │    │    rootfs  @ +0x774800   → <root>/
       │    │    spapp   @ +0x3399800  → <root>/tmp/sp/application
       │    │    spsdk   @ +0xB8A800   → <root>/usr/local
       │    ├─ lib/module/*.so → lib/module/default/
       │    └─ 造 /dev（null zero full random urandom tty）+ 拷 pack/bin/__properties__
       ├─ ensure_shims.sh <root>                 # 缺 shim / 源码更新时编译
       │    ├─ build_shim2.sh   → libpropshack_m1.so + libsegv_m1.so
       │    └─ build_shim_md.sh → libpropshack_md.so
       └─ 拷贝 libpropshack_m1.so / libsegv_m1.so 到 <root>/tmp/sp/application/lib/
            （安装为 libpropshack.so / libsegv.so，Launcher 的 LD_PRELOAD 使用）
```

要点：

- `extract_fixed.py` 先解 rootfs，再预建 `tmp/sp/{application,home,media,mnt,system,var}`
  并**在 DEST 内部跟随符号链接**，避免写到宿主 `/tmp/sp/...`（原版 extract 的 ENOENT 问题）。
- `ensure_shims.sh` 用 `<root>/lib/libc.so.6`、`libdl.so.2` 链接（`-nostdlib`），
  不依赖宿主机的 GLIBC 2.34+ 符号版本，编译产物输出到 `/root/ae5/build/`。
- 刷入完成后后端执行 `ae5_postpatch.py`（按特征字节做幂等补丁，首次改动自动备份 `.orig`）。

## 6. 备份 / 恢复（救砖）

- `backup name`：把 `tmp/sp/application`、`usr/local`、`etc`、`lib`、`bin`、`sbin` 打成
  `/root/ae5/backups/<name>.tar.gz`。
- `restore name`：停固件 → 删 `application` / `usr/local` → 解包还原 → 自动补回 shim → 可重新启动。

## 7. 手机投屏（10930，ZYNPG / ZEENO 协议）

```
手机（AE5Mirror / ZEENO）
   │  TCP 10930 探针 0x70000010（Windows 前端转发到 WSL 后端）
   ▼
wsl/ae5_mirror.py
   │  回 0x70000011 {"status":true}，反向连接手机：10922 会话控制 / 10711 媒体控制 / 10710 视频数据
   │  会话控制 0x10010 取 RSA2048 身份签名；0x20000 启动投屏
   │  媒体控制 0x10 回显 HUID 签名并协商 1024x600；0x70 启动媒体
   │  视频通道 本端发 0x72 拉帧；手机回 H.264 Annex B
   ▼
ffmpeg 解码 → 1024x488 BGRA → 写共享内存视频层 /root/ae5/root/tmp/ae5.video
   ▼
显示层 shim（libpropshack_m1.so）在 EasyConnect 投屏界面按 DisplayControl
视频层矩形 QRect(0,56,1024,488) 把视频层与固件 UI（顶/底状态栏）合成输出
```

- 手机端把 1024×488 有效画布放在 1024×600 码流的 `y=56..543` 区域（与固件视频层 1:1）；
  CarLife 等非 1024×488 画布由接收端 ffmpeg 滤镜等比缩放居中。
- 刷包替换 root 会删掉 `tmp/ae5.video`：后端按 inode/大小自动重新打开，shim 每 200ms 校验映射 inode
  并自动重映射；投屏会话结束会切回主仪表 activity（dashclustor）。
- 投屏断开后，后端通知 shim 退出投屏显示，模拟器回到固件界面。

## 8. WiFi OTA（10086 / 8080）

- `windows/ae5_ota.py`：监听 `0.0.0.0:10086`（兼容 Zeeno APK 与 Swift OTA 仓库两种帧序），
  校验通过后交给后端 `ota_stage` → 解包到 `/root/ae5/root_next` → `ota_swap` 切换 root 并重启。
- `windows/ae5_md_ota.py`：MiniDash 的 OTA 协议（HTTP 服务端 + 固件轮询），同样在进入 OTA 界面后才开启。
- 只有固件界面出现 OTA 入口（白框 / MiniDash OTA 页）时前端才开监听；离开后自动关闭。

## 9. 硬件身份

- `/root/ae5/device_identity.json` 保存每台模拟器的 `ZEEHO-xxxxxx` 名称与蓝牙 / WiFi MAC；
  首次启动随机生成，之后持久化，刷任何固件都不变。
- shim 在固件读取该信息时返回同一份身份；WiFi / 蓝牙名称同源。

## 10. 常见问题排查

- 启动报「帧服务连不上」：`wsl -d Ae5 -u root bash /root/ae5/pack/work/backend_launch.sh`，
  看到 `BACKEND_OK` 即可。
- 刷入失败：看后端 `status.install` 的日志 / `/root/ae5/backend.log`；首次编译 shim 需要 ARM 交叉工具链
  （`scripts/install-wsl.ps1` 会装）。
- 手机投屏连不上：确认手机与电脑同一网段，Windows 防火墙放行 TCP 10930，日志里能看到
  `ZEENO 填 <电脑IP>:10930`。
- 导出日志：GUI 的「导出日志」会打一个 tar 包到 Windows 侧（含 `/root/ae5` 下日志与 launcher.out）。