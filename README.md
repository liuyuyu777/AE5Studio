# AE5Studio · 极核 AE5 仪表模拟器

在 Windows 上把极核 AE5 的**真实固件包**跑起来：固件自己的 Qt 仪表程序在 WSL2 里通过
`qemu-arm-static` + `chroot` 运行，模拟器只提供假的 binder 总线、假的 `/dev/fb0` 和模拟车辆信号，
再把固件画出来的画面实时传回 Windows 显示——**仪表画面不是模拟器画的，是固件自己渲染的**。

> 仅供学习、研究与个人折腾使用。仓库只包含模拟器源码，**不包含任何固件包（.BIN）或厂商二进制资产**，
> 固件需自行准备。

## 功能

- **固件真实渲染**：选固件包 `GEMINI_PACK_*.BIN` → 解出 `rootfs / spapp / spsdk` 三个 squashfs 分区 →
  补 `module/default` → 装 shim → 造 `/dev` → 起固件 `Launcher`，实时帧流显示（默认 1024×600）。
- **模拟车辆信号**：车速滑块 / 功率滑块 / 电量 / 档位 / 定速巡航 / 左右转向灯 / 双闪 / 远光 /
  边撑 / 坐垫 / 骑行-停车界面切换；对应车况报文走 RS485 帧编码（`ae5_rs485.py`）。
- **手把按键**：▲ ▼ BACK SET ＊（自定义键）以及定速巡航、转向灯、喇叭等键值，点击即注入固件；
  单击/双击/长按由固件自己判断。
- **WiFi OTA**：固件进入 OTA 界面后，模拟器在 Windows 侧监听 `10086`（及 `8080`）当 OTA 接收端，
  接收 Zeeno OTA / Swift OTA 工具推送的 `.BIN`，解包到 `root_next` 校验后自动切换并重启虚拟仪表。
- **手机投屏（ZEENO / 极核 ZYNPG 协议）**：`10930` 接收端 + `10922/10711/10710` 反向通道，
  H.264 由 ffmpeg 解码进共享内存视频层 `tmp/ae5.video`，再由显示层 shim 与固件 UI 合成输出
  （视频层 1024×488，跟随固件 EasyConnect 投屏界面进出）；同时支持 CarLife 模式与画面调节。
- **模拟器硬件身份**：每台模拟器固定 `ZEEHO-xxxxxx` 蓝牙/WiFi 名称、持久化 MAC
  （`/root/ae5/device_identity.json`），刷任何固件都不变。
- **备份 / 恢复（救砖）**：把刷好的固件 root 打包备份；恢复时自动补回 shim。
- **开机 / 关机动画**：从固件 `anm_logo` 分区解出开机动画（`bootanim.bin`）并按固件时序播放；
  关机只回放固件自带的关机动画，不执行任何真实关机动作。
- **MiniDash 第三方固件支持**：非 Qt 的 MiniDash Launcher 使用单独的迷你 shim（`propshack_md.cpp`）。

## 架构

```
┌──────────────────────── Windows（主控 + 显示）────────────────────────┐
│ windows/AE5Studio.py   tkinter GUI                                     │
│   · 选包 / 刷入 / 启动停止 / 模拟信号 / 手把按键 / 界面切换 / 备份恢复   │
│   · 17890 收固件帧流并显示（BGRA），17891 发 JSON 控制命令              │
│   · 10930 手机投屏转发（0.0.0.0:10930 → WSL 127.0.0.1:10930）           │
│   · 10086 / 8080 WiFi OTA 接收端（ae5_ota.py / ae5_md_ota.py）          │
│   · 通过 wsl.exe -d Ae5 调后端脚本、保活后端、导出日志                  │
└───────────────▲──────────────────────────────────┬────────────────────┘
                │ TCP 17890 帧流                   │ TCP 17891 控制面
┌───────────────┴──────────────────────────────────▼────────────────────┐
│ WSL 发行版 Ae5（root）：wsl/ae5_backend.py                             │
│   · 固件生命周期：chroot + qemu-arm-static 跑 /application/bin/Launcher │
│   · 帧服务：读 root/tmp/fb0.raw → 17890（magic+seq+w+h+len+BGRA）       │
│   · 按键 / 触摸注入：root/tmp/ae5.key / root/tmp/ae5.tap                │
│   · 刷入：app_setup.sh → rebuild_root_fixed.sh → extract_fixed.py      │
│           （sq2.py 解 squashfs）→ ensure_shims.sh 编译并安装 shim       │
│   · 车况：ae5_rs485.py 编解码 49 计量器 / 59 MCU 等 RS485 帧并写回 shim │
│   · 投屏：ae5_mirror.py 收 ZYNPG 10930 协议 → ffmpeg → tmp/ae5.video    │
│   · OTA：解包 root_next 校验 → 切换 root / 回滚 root_prev               │
└───────────────┬───────────────────────────────────────────────────────┘
                │ LD_PRELOAD（固件进程内）
┌───────────────▼───────────────────────────────────────────────────────┐
│ wsl/shim/propshack_m1.cpp → libpropshack_m1.so（+ segv.cpp 兜底）      │
│   · 假 binder / 假 /dev/fb0 / 假属性 / 显示层合成 / 按键注入 /         │
│     MCU 车况信号注入 / EasyConnect 视频层钩子 / 投屏状态切换 等         │
│   · 只改运行期行为，不修改固件 BIN；所有常规固件共用同一套 shim        │
└───────────────────────────────────────────────────────────────────────┘
```

## 仓库结构

```
AE5Studio/
├─ windows/                  Windows 端（主控 + 显示）
│  ├─ AE5Studio.py           tkinter 图形界面（主程序）
│  ├─ ae5_ota.py             WiFi OTA 接收端（常规固件，10086 / 8080）
│  ├─ ae5_md_ota.py          WiFi OTA 接收端（MiniDash）
│  ├─ ctl.py                 命令行调后端控制面（调试用）
│  ├─ 启动.bat               双击启动（自动检查并安装 Pillow）
│  └─ requirements.txt       Windows 依赖（Pillow）
├─ wsl/                      WSL 内后端（部署到 /root/ae5/pack/work）
│  ├─ ae5_backend.py         后端底座：17890 帧流 + 17891 控制面
│  ├─ ae5_mirror.py          手机投屏接收端（ZYNPG / ZEENO 10930 协议）
│  ├─ ae5_rs485.py           RS485 车况帧编解码（49/59/…帧）
│  ├─ ae5_postpatch.py       刷入后的固件库通用补丁器（按特征字节）
│  ├─ app_setup.sh           刷入入口：解包 + 编译/安装 shim
│  ├─ rebuild_root_fixed.sh  解三个 squashfs 分区、补 module/default、造 /dev
│  ├─ extract_fixed.py       解包实现（依赖 sq2.py）
│  ├─ sq2.py                 squashfs 解析
│  ├─ ensure_shims.sh        缺 shim 或源码更新时自动编译
│  ├─ build_shim2.sh         libpropshack_m1.so + libsegv_m1.so 编译脚本
│  ├─ build_shim_md.sh       libpropshack_md.so（MiniDash）编译脚本
│  ├─ backend_launch.sh      启动后端（等待端口释放 / BACKEND_READY）
│  ├─ setup.sh               部署入口：装依赖 + 部署脚本 + 生成占位文件 + 起后端
│  ├─ gen_properties.py      生成 /root/ae5/pack/bin/__properties__ 占位文件
│  └─ shim/
│     ├─ propshack_m1.cpp    主 shim（约 340KB C++）
│     ├─ propshack_md.cpp    MiniDash 迷你 shim
│     └─ segv.cpp            段错误兜底 / 线程级故障隔离
├─ android-mirror/           手机投屏发送端（AE5Mirror Android APP 源码）
├─ scripts/
│  └─ install-wsl.ps1        WSL 环境一键部署（装依赖、部署后端、启动后端）
├─ docs/
│  └─ ARCHITECTURE.md        控制面 / 帧流 / 刷机 / 投屏 / OTA 协议细节
├─ LICENSE                   MIT
└─ .gitignore
```

## 环境要求

- Windows 10 2004+ / Windows 11，启用 **WSL2**（BIOS 里打开虚拟化）。
- WSL 发行版名为 **`Ae5`**（Ubuntu 22.04 为底）——前后端约定写死了发行版名与 `/root/ae5` 路径。
- Windows 端：Python 3.10+（带 tkinter）+ Pillow。
- WSL 内：`qemu-user-static`、`ffmpeg`、`python3`、ARM 交叉工具链
  （`gcc-arm-linux-gnueabihf` / `g++-arm-linux-gnueabihf` / `binutils-arm-linux-gnueabihf`，用于源码编译 shim），
  `scripts/install-wsl.ps1` / `wsl/setup.sh` 会自动 `apt-get install`。

## 快速开始

### 1. 部署 WSL 后端

在仓库根目录执行（PowerShell）：

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install-wsl.ps1
```

脚本会：

1. 检查 WSL 里有没有 `Ae5` 发行版；没有但已有 `Ubuntu-22.04` 时，自动 `wsl --export` + `wsl --import`
   成 `Ae5`（默认放到 `%LOCALAPPDATA%\AE5Studio\wsl\Ae5`，可加 `-WslDir "D:\wsl\Ae5"`）。
   两者都没有时会提示先执行 `wsl --install -d Ubuntu-22.04`（或在支持 `--name` 的新版 WSL 上
   `wsl --install -d Ubuntu-22.04 --name Ae5 --no-launch`），装好后再跑一遍本脚本。
2. 调用 `wsl\setup.sh`：在 `Ae5` 里安装依赖，把 `wsl/` 下的脚本与 shim 源码部署到
   `/root/ae5/pack/work`（含 `shim/`），生成 `/root/ae5/pack/bin/__properties__`，
   最后通过 `backend_launch.sh` 启动后端并等 `BACKEND_OK`。

也可以手动部署（已有 `Ae5` 发行版时）：

```powershell
wsl -d Ae5 -u root bash /mnt/d/你的路径/AE5Studio/wsl/setup.sh
```

### 2. 运行 Windows 端

```powershell
python -m pip install pillow
python windows\AE5Studio.py
```

或者直接双击 `windows\启动.bat`（找不到 Pillow 会自动 `pip install`）。

### 3. 使用流程

1. 点「选择…」挑一个固件包 `GEMINI_PACK_*.BIN`。
2. 点「① 刷入启动器」：解出三个 squashfs 分区、补模块、编译/安装 shim、造 `/dev`（日志有进度）。
3. 点「② 启动虚拟仪表」：qemu 拉起固件 `Launcher`，预览区实时显示仪表画面（默认 1024×600）。
4. 顶栏可切换 模拟信号 / 骑行界面 / 停车界面 / 包内动画 / 关机（固件动画）；
   右侧是手把按键与自定义键值发送；下方可进入 WiFi OTA 与手机投屏。
5. 关闭程序会自动清除本次刷入的固件（固件包本体不动）；下次打开重新选包、点 ① 即可。

## 常用操作

### 手把按键

固件使用自定义键值（不是标准 `Qt::Key_*`），从 `BaseWidget::keyPressEvent` /
`KeyDelegate::keyPressEvent` 的分发表反推：

| 按钮 | 键值 | 说明 |
|---|---|---|
| ▲ | `0x1100227` | 上 |
| ▼ | `0x110022b` | 下 |
| BACK | `0x110022e` | 左箭头 = 固件返回 |
| SET | `0x1100226` | 右箭头 = 固件确认 |
| ＊ | `0x1100236` | 自定义键（FN）：单击 / 双击 / 长按由固件自己判断 |

界面上还可以发送任意 16 进制自定义键值（调试其它按键用）。

### WiFi OTA

- 固件进入 OTA 界面（白框 / MiniDash OTA 页）后，模拟器才开启 `10086`、`8080` 监听；
  离开后自动关闭。
- 手机连同一 Wi-Fi，把 Zeeno OTA 刷机工具 / AE5I-OTA-Tool 的目标改为「电脑 IP:10086」，
  推送 `.BIN`（或用界面上的「本地模拟 OTA 推送…」自测）。
- 校验通过后固件解包到 `root_next`，切换 root 并重启虚拟仪表；失败会回滚。

### 手机投屏（AE5Mirror）

- 源码在 `android-mirror/`。手机与电脑连同一 Wi-Fi，安装并打开 APK，目标 IP 填模拟器日志提示的
  `ZEENO 填 <电脑IP>:10930`。
- 模拟器运行时在 Windows 侧监听 `0.0.0.0:10930` 并转发到 WSL 后端（需要时放行防火墙 TCP 10930）。
- 后端解码后的画面写入共享内存视频层 `tmp/ae5.video`，固件进入投屏界面（EasyConnect）时由显示层
  shim 与固件 UI（顶/底状态栏）合成，退出投屏后自动回到固件画面。
- 支持 ZEENO / 极核 ZYNPG 协议，也支持 CarLife 车机互联模式（详见 `android-mirror/README.md`）。

### shim 的编译

- 自动：刷入固件包时 `app_setup.sh` 发现 `/root/ae5/build/` 缺 shim（或源码比 `.so` 新），
  会调用 `ensure_shims.sh` 用**刚解出的固件 root 自带的 `libc.so.6` / `libdl.so.2`** 链接
  （避免宿主 GLIBC 2.34 符号依赖，兼容固件里的 glibc 2.30）→ 输出到 `/root/ae5/build/`。
- 手动强制重编：

  ```powershell
  wsl -d Ae5 -u root bash /root/ae5/pack/work/ensure_shims.sh /root/ae5/root --force
  # 或者单独编主 shim：
  wsl -d Ae5 -u root bash /root/ae5/pack/work/build_shim2.sh /root/ae5/root
  ```

## 控制面 / 帧流 / 投屏协议

- 控制面 `17891`：一行一个 JSON（`{"cmd":"status"}`、`install`、`start` / `stop`、`key`、`tap`、
  `mock`、`vehicle`、`lamp`、`power`、`backup` / `restore`、`ota_stage` / `ota_swap` 等），
  完整列表与字段说明见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。
- 帧流 `17890`：`magic(0x41453546)+seq+w+h+len+BGRA` 二进制帧，心跳 `0x41453548`，
  同一连接也接受 `KEY <code>\n` / `TAP <x> <y>\n` 文本行。
- 调试工具：`python windows\ctl.py 17891 status` 可直接查后端状态。

## 已知限制

- 画面是 qemu 里固件 Qt 的软件渲染：局部刷新可达 30~60 fps，全屏重绘受限（属 qemu 能力上限）。
- 固件包需自备；不同固件版本功能不同（电压/电流、胎压、双分辨率投屏、速度卡等取决于所刷固件）。
- 模拟器依赖发行版名 `Ae5` 与 `/root/ae5` 路径；换机器请按上面步骤重建。
- 蓝牙/WiFi 等后台线程偶发空指针：shim 已做空指针保护与线程级故障隔离，不影响 UI。

## 致谢 / 参考

- RS485 车况帧编解码口径参考 [`cluck798/zeeho-diag`](https://github.com/cluck798/zeeho-diag) 的 `rs485_items.json`。
- 手机投屏协议参考 ZYNPG_JH / ZEENO 的 10930 投屏协议与 CarLife 2.0 握手流程。
- MiniDash 等第三方固件支持来自对其非 Qt Launcher 的适配。

## License

[MIT](LICENSE)