#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""AE5 虚拟仪表 · 固件刷入与实时渲染（Windows 桌面端）

流程：
  1. 选择固件包 (.BIN)
  2. 刷入启动器（解包 + 装 shim）
  3. 启动 -> 在 WSL 里用 qemu-arm 跑固件 Launcher，实时把 800x480 帧拉回显示

依赖：WSL2 发行版 "Ae5"（Ubuntu 22.04 + qemu-user-static），本仓库 work/ 下的脚本。
"""
import hashlib
import json
import os
import queue
import socket
import struct
import subprocess
import sys
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox, simpledialog, ttk

from PIL import Image, ImageTk

import ae5_ota
import ae5_md_ota

WSL_DISTRO = "Ae5"
WSL_ROOT = "/root/ae5/root"
WSL_WORK = "/root/ae5/pack/work"
LAUNCHER = WSL_ROOT + "/tmp/sp/application/bin/Launcher"   # /application 在根里是绝对软链，不能用它判断
BRIDGE_PORT = 17890
CTRL_PORT = 17891
BACKEND_SCRIPT = WSL_WORK + "/ae5_backend.py"
FB_W, FB_H = 1024, 600          # 默认；实际以帧头为准（固件假 fb 分辨率）

# 固件自定义的 Qt 键值（从 BaseWidget / KeyDelegate::keyPressEvent 的分发表反推）：
#   0x1100225 FN（这个键在固件里会拉出 OTA 提示，别拿它当 SET）
#   0x1100226 右  0x1100227 上  0x110022b 下  0x110022e 左
#   0x1100236 / 0x1100238 还在试（目前无副作用，先给 SET/BACK 占位）
# 固件里：左键 = BACK（返回），右键 = SET（确认），原 SET 键(0x1100225) = 自定义键(*)
KEY_UP = 0x1100227
KEY_DOWN = 0x110022b
KEY_BACK = 0x110022e      # 左箭头 = 返回
KEY_SET = 0x1100226       # 右箭头 = 确认
KEY_CUSTOM = 0x1100236    # 自定义键(*)：只发按键事件，单击/双击互动全部由固件自己判断
KEY_OTA = 0x1100232       # 调试用，界面上不再放按钮
KEY_CRUISE = 0x1100234   # 定速巡航（app_key_960 — 待验证）
KEY_TURN_L = 0x1100238
KEY_HORN = 0x1100225     # FN/app_key_fn（待验证）
KEY_TURN_R = 0x1100232   # app_key_ota（待验证）
KEY_MODE_P = 0x1100230
KEY_MODE_M = 0x110022f
KEY_PWR = 0x1100231
KEY_LIGHT = 0x1100233
MAGIC_FRAME = 0x41453546
MAGIC_HB = 0x41453548
MIRROR_PORT = 10930


def _lan_ip():
    """本机局域网 IPv4（给手机 ZEENO 的“局域网投屏模拟器”填地址用）。

    优先 192.168.x（家用 Wi-Fi/路由最常见），其次 10.x、172.16-31；避开
    127/169.254 和 Tailscale 的 100.64-127 网段（除非没有别的地址）。
    """
    def _score(ip):
        if ip.startswith('192.168.'):
            return 0
        if ip.startswith('10.'):
            return 1
        try:
            b = int(ip.split('.')[1])
            if ip.startswith('172.') and 16 <= b <= 31:
                return 2
            if ip.startswith('100.') and 64 <= b <= 127:
                return 5          # Tailscale CGNAT，手机没装 Tailscale 时连不上
        except Exception:
            pass
        return 3

    cands = []
    try:
        for ip in socket.gethostbyname_ex(socket.gethostname())[2]:
            if ip.startswith('127.') or ip.startswith('169.254.'):
                continue
            cands.append(ip)
    except OSError:
        pass
    if cands:
        cands = sorted(set(cands), key=lambda x: (_score(x), x))
        return cands[0]
    s = None
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        if s:
            try:
                s.close()
            except OSError:
                pass


def start_mirror_relay(log=None):
    """Windows 侧 0.0.0.0:10930 → WSL 后端 127.0.0.1:10930 的转发。

    WSL2 NAT 默认不把局域网进来的 10930 交给 WSL，而且后端需要知道手机真实 IP
    才能反向连接手机的 10922/10711/10710。这里用一行 PROXY 头把真实来源 IP 传给后端。
    """
    log = log or (lambda s: None)
    state = {"sock": None}

    def handle(client, addr):
        up = None
        try:
            client.settimeout(5.0)
            # 连 WSL 后端（刚启动时可能还没监听，重试几次）
            for _ in range(12):
                try:
                    up = socket.create_connection(("127.0.0.1", MIRROR_PORT), timeout=1.0)
                    break
                except OSError:
                    time.sleep(0.25)
            if up is None:
                log("· 手机投屏：WSL 后端 10930 未就绪")
                return
            client.settimeout(None)
            up.settimeout(None)
            src_ip, src_port = addr[0], addr[1]
            dst_ip = _lan_ip()
            up.sendall(("PROXY TCP4 %s %s %d %d\r\n" % (src_ip, dst_ip, src_port, MIRROR_PORT)).encode())

            def pump(a, b):
                try:
                    while True:
                        d = a.recv(65536)
                        if not d:
                            break
                        b.sendall(d)
                except OSError:
                    pass
                finally:
                    try:
                        b.shutdown(socket.SHUT_WR)
                    except OSError:
                        pass

            t1 = threading.Thread(target=pump, args=(client, up), daemon=True)
            t2 = threading.Thread(target=pump, args=(up, client), daemon=True)
            t1.start(); t2.start()
            t1.join(); t2.join()
        except OSError:
            pass
        finally:
            for x in (client, up):
                if x:
                    try:
                        x.close()
                    except OSError:
                        pass

    def loop():
        try:
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("0.0.0.0", MIRROR_PORT))
            srv.listen(8)
        except OSError as e:
            log("· 手机投屏转发端口 10930 绑定失败：%s" % e)
            return
        state["sock"] = srv
        log("· 手机投屏接收已开启：ZEENO 填 %s:%d（需同一 Wi-Fi / 放行防火墙）" % (_lan_ip(), MIRROR_PORT))
        while True:
            try:
                c, a = srv.accept()
            except OSError:
                break
            threading.Thread(target=handle, args=(c, a), daemon=True).start()

    threading.Thread(target=loop, daemon=True).start()
    # 等端口完成 bind，方便立刻打日志
    for _ in range(10):
        if state.get("sock"):
            break
        time.sleep(0.05)
    return state


def win_to_wsl_path(p: str) -> str:
    p = os.path.abspath(p)
    drive, rest = os.path.splitdrive(p)
    if drive:
        return "/mnt/" + drive[0].lower() + rest.replace("\\", "/")
    return p.replace("\\", "/")


def wsl(cmd, **kw):
    return subprocess.run(
        ["wsl.exe", "-d", WSL_DISTRO, "-u", "root", "bash", "-lc", cmd],
        capture_output=True, text=True, encoding="utf-8", errors="replace",
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0), **kw)


def ctrl(cmd, timeout=10, **kw):
    """调后端控制面（一行 JSON）。"""
    s = socket.create_connection(("127.0.0.1", CTRL_PORT), timeout=timeout)
    try:
        s.sendall((json.dumps(dict(cmd=cmd, **kw)) + "\n").encode("utf-8"))
        buf = b""
        while b"\n" not in buf:
            d = s.recv(65536)
            if not d:
                break
            buf += d
        return json.loads(buf.split(b"\n")[0].decode("utf-8") or "{}")
    finally:
        s.close()


def app_dir():
    """程序所在目录：源码运行时=脚本目录；PyInstaller frozen 时=exe 所在目录。"""
    if getattr(sys, "frozen", False):
        return os.path.dirname(os.path.abspath(sys.executable))
    return os.path.dirname(os.path.abspath(__file__))


def ensure_boot_logo():
    """把 boot_logo.png 转成后端 bootloader 阶段要用的 boot_logo.raw（BGRA）。"""
    import os as _os
    here = app_dir()
    png = _os.path.join(here, "boot_logo.png")
    raw = _os.path.join(here, "boot_logo.raw")
    try:
        if not _os.path.exists(png):
            return
        if _os.path.exists(raw) and _os.path.getmtime(raw) >= _os.path.getmtime(png):
            return
        from PIL import Image
        img = Image.open(png).convert("RGB").resize((FB_W, FB_H))
        buf = bytearray()
        for r, g, b in img.getdata():
            buf += bytes((b, g, r, 255))
        with open(raw, "wb") as f:
            f.write(bytes(buf))
    except Exception:
        pass

def ctrl_alive():
    try:
        ctrl("status", timeout=1.5)
        return True
    except OSError:
        return False


class Studio:
    def __init__(self, root: tk.Tk):
        self.root = root
        root.title("AE5 虚拟仪表 · 固件刷入与实时渲染")
        root.geometry("880x760")
        root.configure(bg="#101216")

        self.fw_path = None
        self.fw_md5 = None
        self.installed_md5 = None
        self.preview_fps = tk.IntVar(value=30)
        self.render_fps = 0.0
        self.frame_seq = 0
        self.latest = None
        self._frame_buf = None      # 收帧复用的 bytearray（recv_into 直接写入）
        self._photo_size = None
        self.latest_lock = threading.Lock()
        self.fb_w, self.fb_h = FB_W, FB_H
        self.sock = None
        self.reader = None
        self.bridge_proc = None
        self.running = False
        self.busy = False
        self.mock = {}
        self.mock_on = False
        self.vehicle = {"sidestand": 0, "seat": 0}
        self._held = {}              # 正在按着的键：code -> 按下时刻
        self._click_last = {}        # 双击判定：code -> 上次点击时刻
        self._repeat_handles = {}    # 长按连发的 after 句柄
        self.speed_var = tk.DoubleVar(value=0.0)   # 模拟车速滑块（km/h）
        self._spd_last = 0.0                       # 滑块限流时间戳
        self._spd_silent = False                   # True = 程序设置滑块值，不回写后端
        self.parked = False      # 当前是否在 P 档（驻车）画面
        self.power_off = False   # 当前是否处于「固件关机动画收屏」状态
        # 车把灯光开关（远光稳态；转向/双闪由后端闪光器按 1.4Hz 翻转信号）
        self.lamp_state = {'left': 0, 'right': 0, 'hazard': 0, 'high': 0}
        self._sig_cruise = 0                       # 定速巡航状态（1=已设目标时速）
        self._turn_auto_seen = 0                   # 已看到的「自动回位」次数（日志去重）
        self.turn_lbl = None                       # 自动回位状态文字
        self.pwr_on = False                        # 功率模拟开关（关 → 改回按车速自动）
        self.ecui_on = False                       # 投屏界面（固件 EasyConnect activity）开关
        self._pwr_last = 0.0                       # 功率滑块限流时间戳
        self._pwr_silent = False                   # True = 程序设置功率滑块值，不回写后端
        # ---- WiFi OTA（模拟器作接收端，协议见 ae5_ota.py）----
        self.ota_server = None
        self.ota_armed = False      # 只有进入 OTA 界面（白框/MiniDash OTA 页）后才允许开 10086/8080
        self.ota_var = tk.StringVar(value="OTA 接收端：未启动")
        self._ota_q = queue.Queue()
        self._ota_push_busy = False
        self._ota_was_running = False
        self._ota_ui_shown = False
        self._ota_ui_pct = None
        self._ota_ui_active = False
        self._ota_ui_show_line = None
        # 真实 OTA 流程：接收/落盘阶段不弹升级界面；收到 3 字节 OTA 命令后才进入，
        # 进入后进度条按覆写过程一点点涨到 100%，满后自动重启
        self._ota_flash_active = False
        self._ota_flash_job = None
        self._ota_flash_t0 = 0.0
        self._ota_flash_info = None
        self._ota_combo_busy = False
        self._ota_combo_jobs = []
        # ---- MiniDash 6.3 自带 8080 OTA 网页/接口 ----
        self.md_relay = None
        self._md_watch_job = None
        self._md_watch_info = None
        self._md_watch_t0 = 0.0
        self._md_last_prog = -1
        self._md_last_status = ""
        self.native_v299 = False     # 模拟器不再按固件版本区分数据注入，所有固件统一走同一份数据

        self._build_ui()
        self._ota_render({})
        self.root.after(150, self._ota_poll_events)
        self.root.protocol("WM_DELETE_WINDOW", self.on_close)
        for seq, code in (("<Up>", KEY_UP), ("<Down>", KEY_DOWN),
                          ("<Left>", KEY_BACK), ("<Right>", KEY_SET),
                          ("<Return>", KEY_CUSTOM), ("<Escape>", KEY_BACK),
                          ("<Home>", KEY_OTA)):
            root.bind(seq, lambda e, c=code: self.key_down(c))
            root.bind(seq.replace("<", "<KeyRelease-", 1),
                      lambda e, c=code: self.key_up(c))
        root.bind("<F2>", lambda e: self.toggle_ecui())   # F2：进出投屏界面
        self.check_env()
        self.mirror_relay = start_mirror_relay(lambda m: self.root.after(0, self.say, m))
        self.root.after(400, self._attach_existing)
        self.paint_loop()
        threading.Thread(target=self._mock_poll, daemon=True).start()

    # ---------------- UI ----------------
    def _build_ui(self):
        pad = dict(padx=10, pady=6)
        top = tk.Frame(self.root, bg="#101216")
        top.pack(fill="x", **pad)

        tk.Label(top, text="固件包", fg="#9aa4b2", bg="#101216",
                 font=("Microsoft YaHei UI", 10)).pack(side="left")
        self.path_var = tk.StringVar(value="（未选择）")
        tk.Entry(top, textvariable=self.path_var, state="readonly", width=62,
                 bg="#1b1f26", fg="#e6eaf0", relief="flat").pack(side="left", padx=8)
        tk.Button(top, text="选择…", command=self.browse,
                  bg="#2b6cb0", fg="white", relief="flat", padx=12).pack(side="left")

        info = tk.Frame(self.root, bg="#101216")
        info.pack(fill="x", **pad)
        self.info_var = tk.StringVar(value="固件信息：—")
        tk.Label(info, textvariable=self.info_var, fg="#7fd1a0", bg="#101216",
                 font=("Consolas", 9)).pack(side="left")

        btns = tk.Frame(self.root, bg="#101216")
        btns.pack(fill="x", **pad)
        self.btn_install = tk.Button(btns, text="① 刷入启动器", command=self.start_install,
                                     bg="#2f855a", fg="white", relief="flat", padx=16, pady=6)
        self.btn_install.pack(side="left")
        self.btn_run = tk.Button(btns, text="② 启动虚拟仪表", command=self.start_run,
                                 bg="#b7791f", fg="white", relief="flat", padx=16, pady=6,
                                 state="disabled")
        self.btn_run.pack(side="left", padx=10)
        self.btn_stop = tk.Button(btns, text="停止", command=self.stop_run,
                                  bg="#9b2c2c", fg="white", relief="flat", padx=16, pady=6,
                                  state="disabled")
        self.btn_stop.pack(side="left")
        self.btn_mock = tk.Button(btns, text="模拟信号：关", command=self.toggle_mock,
                                  bg="#2d3748", fg="white", relief="flat", padx=12, pady=6)
        self.btn_mock.pack(side="left")
        
        self.btn_ride = tk.Button(btns, text="骑行界面", command=lambda: self.set_dash("ride"),
                                  bg="#2f855a", fg="white", relief="flat", padx=12, pady=6)
        self.btn_ride.pack(side="left", padx=(10, 0))
        self.btn_park = tk.Button(btns, text="停车界面", command=lambda: self.set_dash("park"),
                                  bg="#2d3748", fg="white", relief="flat", padx=12, pady=6)
        self.btn_park.pack(side="left", padx=4)

        # 投屏界面：调固件自带的 EasyConnect activity（中间黑屏、只保留上下状态栏的那种）
        self.btn_ecui = tk.Button(btns, text="投屏界面", command=self.toggle_ecui,
                                  bg="#2d3748", fg="white", relief="flat", padx=12, pady=6)
        self.btn_ecui.pack(side="left", padx=4)

        self.btn_charge = tk.Button(btns, text="包内：充电动画",
                                    command=lambda: self.play_pack_anim("anm_logo1", True),
                                    bg="#553c9a", fg="white", relief="flat", padx=10, pady=6)
        self.btn_charge.pack(side="left", padx=(10, 0))
        self.btn_unlock = tk.Button(btns, text="包内：解锁动画",
                                    command=lambda: self.play_pack_anim("anm_logo2", False),
                                    bg="#553c9a", fg="white", relief="flat", padx=10, pady=6)
        self.btn_unlock.pack(side="left", padx=4)

        # 关机 / 开机：只回放固件自带的关机动画（shutdown.h264），不触发任何真实关机
        self.btn_power = tk.Button(btns, text="关机（固件动画）", command=self.toggle_power_screen,
                                   bg="#742a2a", fg="white", relief="flat", padx=10, pady=6)
        self.btn_power.pack(side="left", padx=(10, 0))

        tk.Label(btns, text="预览帧率", fg="#9aa4b2", bg="#101216").pack(side="left", padx=(24, 4))
        ttk.Combobox(btns, textvariable=self.preview_fps, values=[30, 60], width=4,
                     state="readonly").pack(side="left")

        # ---- WiFi OTA 行：模拟器监听 10086，接收 Zeeno APK / Swift OTA 工具推送 ----
        otar = tk.Frame(self.root, bg="#101216")
        otar.pack(fill="x", padx=10, pady=(0, 4))
        tk.Label(otar, text="WiFi OTA", fg="#9aa4b2", bg="#101216",
                 font=("Microsoft YaHei UI", 9, "bold")).pack(side="left")
        self.btn_ota = tk.Button(otar, text="接收端：开", command=self.toggle_ota_server,
                                 bg="#2d3748", fg="white", relief="flat",
                                 padx=10, pady=2, font=("Microsoft YaHei UI", 9))
        self.btn_ota.pack(side="left", padx=(8, 6))
        self.btn_ota_push = tk.Button(otar, text="本地模拟 OTA 推送…", command=self.ota_local_push,
                                      bg="#2b6cb0", fg="white", relief="flat",
                                      padx=10, pady=2, font=("Microsoft YaHei UI", 9))
        self.btn_ota_push.pack(side="left", padx=(0, 6))
        self.btn_md_web = tk.Button(otar, text="手机 OTA 网页：关", command=self.toggle_md_relay,
                                    bg="#2d3748", fg="white", relief="flat",
                                    padx=10, pady=2, font=("Microsoft YaHei UI", 9))
        self.btn_md_web.pack(side="left", padx=(0, 8))
        tk.Label(otar, textvariable=self.ota_var, fg="#7fd1a0", bg="#101216",
                 font=("Consolas", 9), anchor="w").pack(side="left", fill="x", expand=True)

        mid = tk.Frame(self.root, bg="#101216")
        mid.pack(fill="both", expand=True, **pad)
        self.canvas = tk.Canvas(mid, width=FB_W, height=FB_H, bg="black",
                                highlightthickness=1, highlightbackground="#2d3748")
        self.canvas.pack(side="left", anchor="n")
        self.canvas.create_text(FB_W // 2, FB_H // 2, text="未启动",
                                fill="#4a5568", font=("Microsoft YaHei UI", 16), tags="hint")
        self.img_item = None
        self.photo = None

        # ---- 手把按键（仪表画面右侧）：左把 3 列 × 4 行 + 右把 2 列 × 2 行 ----
        kp = tk.Frame(mid, bg="#101216")
        kp.pack(side="left", fill="y", anchor="n", padx=(8, 0))
        tk.Label(kp, text="手把按键", fg="#9aa4b2", bg="#101216",
                 font=("Microsoft YaHei UI", 9)).pack(anchor="w", pady=(0, 4))

        def kb(parent, text, code, fg="white", bg="#243244", width=8):
            b = tk.Button(parent, text=text, bg=bg, fg=fg, relief="flat", width=width, pady=3,
                          activebackground="#3182ce", activeforeground="white")
            if isinstance(code, int):
                # QKey 码：按下/抬起分开送，长按与双击才有真实时序
                b.bind("<ButtonPress-1>", lambda e, c=code: self.key_down(c))
                b.bind("<ButtonRelease-1>", lambda e, c=code: self.key_up(c))
            else:
                b.configure(command=lambda: self.press_key_btn(code))
            return b

        # ---- 灯光开关（右上角）：远光 / 双闪警报 ----
        lampbox = tk.Frame(kp, bg="#101216")
        lampbox.pack(anchor="w", pady=(0, 6))
        tk.Label(lampbox, text="灯光 / 双闪", fg="#9aa4b2", bg="#101216",
                 font=("Microsoft YaHei UI", 9)).pack(anchor="w", pady=(0, 2))
        lrow = tk.Frame(lampbox, bg="#101216")
        lrow.pack(anchor="w")
        self.high_btn = tk.Button(lrow, text="远光", width=8, pady=3, relief="flat",
                                  bg="#243244", fg="white", activebackground="#3182ce",
                                  command=lambda: self.toggle_lamp("high"))
        self.high_btn.pack(side="left", padx=2)
        self.haz_btn = tk.Button(lrow, text="双闪警报", width=8, pady=3, relief="flat",
                                 bg="#243244", fg="white", activebackground="#3182ce",
                                 command=lambda: self.toggle_lamp("hazard"))
        self.haz_btn.pack(side="left", padx=2)

        # 转向灯自动回位：走够多少米 → 再计时多少秒 → 自动关灯（仿实车 TIM）
        arow = tk.Frame(lampbox, bg="#101216")
        arow.pack(anchor="w", pady=(3, 0))
        tk.Label(arow, text="回位", fg="#718096", bg="#101216",
                 font=("Microsoft YaHei UI", 8)).pack(side="left")
        self.turn_m_var = tk.StringVar(value="200")
        self.turn_s_var = tk.StringVar(value="5")
        e1 = tk.Entry(arow, textvariable=self.turn_m_var, width=4, bg="#1b1f26",
                      fg="#e6eaf0", relief="flat", font=("Consolas", 8), justify="center")
        e1.pack(side="left", padx=(2, 0))
        tk.Label(arow, text="m→", fg="#718096", bg="#101216",
                 font=("Microsoft YaHei UI", 8)).pack(side="left")
        e2 = tk.Entry(arow, textvariable=self.turn_s_var, width=3, bg="#1b1f26",
                      fg="#e6eaf0", relief="flat", font=("Consolas", 8), justify="center")
        e2.pack(side="left", padx=(2, 0))
        tk.Label(arow, text="s", fg="#718096", bg="#101216",
                 font=("Microsoft YaHei UI", 8)).pack(side="left")
        tk.Button(arow, text="应用", command=self.apply_turn_auto, bg="#2d3748",
                  fg="white", relief="flat", font=("Microsoft YaHei UI", 8),
                  padx=4, pady=0).pack(side="left", padx=(4, 0))
        self.turn_lbl = tk.Label(lampbox, text="自动回位：待命", fg="#5a6675",
                                 bg="#101216", font=("Consolas", 8), anchor="w")
        self.turn_lbl.pack(anchor="w", pady=(2, 0))

        left = tk.Frame(kp, bg="#101216")
        left.pack(anchor="w")
        lgrid = [
            [("定速巡航", "CRUISE"), ("▲", KEY_UP), ("＊", KEY_CUSTOM)],
            [("BACK", KEY_BACK), None, ("SET", KEY_SET)],
            [None, ("▼", KEY_DOWN), None],
            [("←转向", "LAMP:L"), ("喇叭", KEY_HORN), ("→转向", "LAMP:R")],
        ]
        for r, row in enumerate(lgrid):
            for c, it in enumerate(row):
                if it:
                    b = kb(left, it[0], it[1])
                    b.grid(row=r, column=c, padx=2, pady=1)
                    if it[1] == "LAMP:L":
                        self.turn_l_btn = b
                    elif it[1] == "LAMP:R":
                        self.turn_r_btn = b
                    elif it[1] == "CRUISE":
                        self.cruise_btn = b
                    elif it[1] == KEY_BACK:
                        # BACK 要按真车来：长按进倒挡、松手退出（按住期间不发返回键，免得跳页）
                        self.back_btn = b
                        b.bind("<ButtonPress-1>", self._back_down)
                        b.bind("<ButtonRelease-1>", self._back_up)
        # OTA 模式组合键：先长按 ▼，再长按 SET，进入 OTA 接收模式
        self.ota_key_btn = tk.Button(
            left, text="OTA模式（▼+SET 10秒）", bg="#2d4a4a", fg="white",
            relief="flat", pady=3, activebackground="#3182ce", activeforeground="white",
            command=self.ota_key_combo)
        self.ota_key_btn.grid(row=len(lgrid), column=0, columnspan=3, sticky="ew",
                              padx=2, pady=(6, 1))

        right = tk.Frame(kp, bg="#101216")
        right.pack(anchor="w", pady=(8, 0))
        rgrid = [
            [("MODE+", "MODE+"), ("绿色·P档", "PARK")],
            [("MODE-", "MODE-"), ("灯光", "SIG:big_light")],
        ]
        for r, row in enumerate(rgrid):
            for c, it in enumerate(row):
                b = kb(right, it[0], it[1])
                b.grid(row=r, column=c, padx=2, pady=1)
                if it[1] == "PARK":
                    self.park_btn = b

        tk.Label(kp, text="自定义键值 0x", fg="#718096", bg="#101216").pack(anchor="w", pady=(10, 0))
        self.key_entry = tk.Entry(kp, width=12, bg="#1b1f26", fg="#e6eaf0", relief="flat")
        self.key_entry.insert(0, "1100238")
        self.key_entry.pack(anchor="w", pady=2)
        krow = tk.Frame(kp, bg="#101216")
        krow.pack(anchor="w")
        tk.Button(krow, text="发送", command=self.send_custom_key, bg="#4a5568", fg="white",
                  relief="flat", width=5).pack(side="left")
        tk.Button(krow, text="导出日志", command=self.export_logs, bg="#2d3748", fg="white",
                  relief="flat", width=8).pack(side="left", padx=(6, 0))

        # ---- 模拟时速滑块（右下角，0–200 km/h）----
        spd = tk.Frame(self.root, bg="#101216")
        spd.pack(fill="x", padx=10, pady=(0, 2))
        tk.Label(spd, text="模拟时速", fg="#9aa4b2", bg="#101216",
                 font=("Microsoft YaHei UI", 9)).pack(side="right", padx=(0, 6))
        self.speed_lbl = tk.Label(spd, text="0 km/h", fg="#7fd1a0", bg="#101216",
                                  font=("Consolas", 11, "bold"), width=9, anchor="e")
        self.speed_lbl.pack(side="right")
        self.speed_scale = tk.Scale(spd, from_=0, to=200, resolution=1, orient="horizontal",
                                    bg="#101216", fg="#e6eaf0", troughcolor="#243244",
                                    highlightthickness=0, bd=0, sliderrelief="flat",
                                    activebackground="#2b6cb0", length=340, showvalue=0)
        self._spd_silent = True            # 先摆初值再挂 command，否则 set() 会把后端车速清 0
        self.speed_scale.set(int(self.speed_var.get()))
        self._spd_silent = False
        self.speed_scale.configure(command=self.on_speed_slide)
        self.speed_scale.pack(side="right", padx=(10, 4))
        self.speed_scale.bind("<Button-1>", self._spd_jump)
        self.speed_scale.bind("<B1-Motion>", self._spd_jump)
        self.speed_scale.bind("<ButtonRelease-1>",
                              lambda e: self.on_speed_slide(self.speed_scale.get(), True))

        # ---- 模拟功率滑块（-3000 ~ 50000 W）+ 旁边的独立开关 ----
        pwr = tk.Frame(self.root, bg="#101216")
        pwr.pack(fill="x", padx=10, pady=(0, 2))
        tk.Label(pwr, text="模拟功率", fg="#9aa4b2", bg="#101216",
                 font=("Microsoft YaHei UI", 9)).pack(side="right", padx=(0, 6))
        self.pwr_lbl = tk.Label(pwr, text="0 W", fg="#5a6675", bg="#101216",
                                font=("Consolas", 11, "bold"), width=10, anchor="e")
        self.pwr_lbl.pack(side="right")
        self.pwr_scale = tk.Scale(pwr, from_=-3000, to=50000, resolution=100,
                                  orient="horizontal", bg="#101216", fg="#e6eaf0",
                                  troughcolor="#1b2230", highlightthickness=0, bd=0,
                                  sliderrelief="flat", activebackground="#2b6cb0",
                                  length=340, showvalue=0, state="disabled")
        self._pwr_silent = True
        self.pwr_scale.set(0)
        self._pwr_silent = False
        self.pwr_scale.configure(command=self.on_power_slide)
        self.pwr_scale.pack(side="right", padx=(10, 4))
        self.pwr_scale.bind("<Button-1>", self._pwr_jump)
        self.pwr_scale.bind("<B1-Motion>", self._pwr_jump)
        self.pwr_scale.bind("<ButtonRelease-1>",
                            lambda e: self.on_power_slide(self.pwr_scale.get(), True))
        # 开关就放在滑块左边，一眼能对应上
        self.btn_pwr = tk.Button(pwr, text="功率模拟：关", command=self.toggle_power,
                                 bg="#2d3748", fg="white", relief="flat", width=12)
        self.btn_pwr.pack(side="right", padx=(6, 10))

        self.root.geometry("%dx%d+0+0" % (FB_W + 82 + 250, FB_H + 340))
        self.root.after(1200, self.sync_speed_from_backend)
        self.root.after(1500, self.poll_lamp)

        self.hud = tk.StringVar(value="渲染帧率：—    状态：空闲")
        tk.Label(self.root, textvariable=self.hud, fg="#e6eaf0", bg="#101216",
                 font=("Consolas", 10), anchor="w").pack(fill="x", padx=12)

        logf = tk.Frame(self.root, bg="#101216")
        logf.pack(fill="both", expand=True, **pad)
        self.log = tk.Text(logf, height=7, bg="#0b0d10", fg="#8fa4bf",
                           insertbackground="#8fa4bf", relief="flat",
                           font=("Consolas", 8))
        self.log.pack(side="left", fill="both", expand=True)
        sb = tk.Scrollbar(logf, command=self.log.yview)
        sb.pack(side="right", fill="y")
        self.log.configure(yscrollcommand=sb.set)

    def press_key_btn(self, code):
        """手把键：有 QKey 码的走 send_key；其余走 MCU 信号通道。"""
        if isinstance(code, str):
            if code == "MODE+":
                self.drive_mode_step(+1)
            elif code == "MODE-":
                self.drive_mode_step(-1)
            elif code == "PARK":
                self.toggle_park()
            elif code == "CRUISE":
                self.toggle_cruise()
            elif code.startswith("SIG:"):
                self.sig_toggle(code[4:])
            elif code.startswith("LAMP:"):
                self.toggle_lamp({"L": "left", "R": "right"}[code[5:]])
        elif code is not None:
            self.send_key(code)

    # ---- OTA 模式组合键：按住 ▼ 不松，再按住 SET 10 秒，直到出现 OTA 白框 ----
    OTA_COMBO_SET_DELAY_MS = 300
    OTA_COMBO_HOLD_MS = 10000
    OTA_COMBO_RELEASE_MS = 500

    def ota_key_combo(self):
        """真车组合键：按住 ▼ 不松 → 再按住 SET 保持 10 秒 → 出现 OTA 白框后松手。
        组合键由车把/MCU 识别并产出 OTA 专用键（0x1100232），Qt 侧收不到同时按住；
        所以这里按住两键 10 秒后补发 OTA 键来复现真车效果（显示 OTA Update 白框）。
        进入后只开启 OTA 接收端；进度升级界面仍要等固件落盘后收到 3 字节 OTA 命令才出现。"""
        if self._ota_combo_busy:
            self.say("· OTA 组合键正在执行…")
            return
        if self.busy:
            self.say("· 正在刷入固件，稍后再按 OTA 组合键")
            return
        if not self.running:
            self.say("· 请先点「② 启动虚拟仪表」，再按 OTA 组合键")
            return
        self._ota_combo_busy = True
        self.say("· OTA 模式：按住 ▼ 不松，0.3 秒后按住 SET 保持 10 秒（中途不要松键）…")
        self.key_down(KEY_DOWN)
        self.root.after(self.OTA_COMBO_SET_DELAY_MS, self._ota_combo_press_set)

    def _ota_combo_press_set(self):
        self.say("· ▼ 保持按住，现在按住 SET（保持 10 秒）…")
        self.key_down(KEY_SET)
        self.root.after(self.OTA_COMBO_HOLD_MS, self._ota_combo_fire_ota)

    def _ota_combo_fire_ota(self):
        self.say("· 已按住 ▼+SET 满 10 秒，触发 OTA 模式…")
        try:
            ctrl("key", code=KEY_OTA, timeout=1.5)
        except OSError as e:
            self.say("✗ 触发 OTA 按键失败：%r" % (e,))
        self.root.after(self.OTA_COMBO_RELEASE_MS, self._ota_combo_done)

    def _ota_combo_done(self):
        # 白框出现后松手：只清本地按住状态，不再补发 KeyRelease，
        # 否则松 SET 会被固件当成一次点击（关掉白框并跳设置页）
        self._held.pop(KEY_SET, None)
        self._held.pop(KEY_DOWN, None)
        self._ota_combo_busy = False
        ok = False
        try:
            ok = self._ota_enter_mode("OTA Update 白框")
        except Exception as e:
            self.say("✗ OTA 模式启动失败：%s" % e)
        if ok:
            self.say("· 已出现 OTA 白框并松开按键：已进入 OTA 模式，开始探测 10086/8080，等待手机推送固件"
                     "（接收落盘后，收到 3 字节 OTA 命令才进入进度升级界面）")

    def toggle_lamp(self, what):
        """车把灯光开关：远光=稳态置位；转向/双闪=交给后端闪光器按节拍闪。

        实车的转向灯由闪光器把灯信号反复置 1/置 0，仪表只是跟着画；
        所以这里不能一发信号就不管（那样箭头会长亮），必须走 lamp 命令。
        """
        L = dict(self.lamp_state)
        if what == "high":
            L["high"] = 0 if L["high"] else 1
        elif what == "hazard":
            L["hazard"] = 0 if L["hazard"] else 1
            if L["hazard"]:
                L["left"] = L["right"] = 0
        elif what in ("left", "right"):
            L[what] = 0 if L[what] else 1
            if L[what]:
                L["hazard"] = 0
                # 实车转向开关是单边的：打一边就把另一边取消
                L["right" if what == "left" else "left"] = 0
        try:
            ctrl("lamp", hazard=L["hazard"], high=L["high"],
                 turn=("l" if L["left"] else ("r" if L["right"] else "none")))
        except Exception as e:
            self.say("✗ 灯光命令失败：%r" % (e,))
            return
        self.lamp_state = L
        self._paint_lamp_btns()
        if what == "high":
            self.say("· 远光 %s" % ("开" if L["high"] else "关"))
        elif what == "hazard":
            self.say("· 双闪警报 %s%s" % ("开" if L["hazard"] else "关",
                                        "（左右同拍闪烁）" if L["hazard"] else ""))
        else:
            on = L["left"] or L["right"]
            self.say("· %s转向 %s%s" % ("左" if what == "left" else "右", "开" if on else "关",
                                       "（按闪光器节拍闪烁）" if on else ""))

    def apply_turn_auto(self):
        """把「走够多少米 + 再计时多少秒」下发给后端。

        实车 TIM 是两条条件串起来的：先靠里程判定「已经离开路口」，
        再延时一小会儿关灯；所以这里两个参数都要能调。
        """
        try:
            m = float(self.turn_m_var.get() or 0)
            h = float(self.turn_s_var.get() or 0)
        except ValueError:
            self.say("✗ 回位参数要是数字")
            return
        try:
            r = ctrl("lamp", m=m, hold=h, reset=1, timeout=2.0)
        except Exception as e:
            self.say("✗ 回位参数下发失败：%r" % (e,))
            return
        if not r.get("ok"):
            self.say("✗ 回位参数下发失败：%s" % r.get("error"))
            return
        self.say("· 转向自动回位：走够 %.0f m 后再等 %.1f s 关灯" % (m, h))

    def poll_lamp(self):
        """每秒拉一次后端灯态：后端会自己关转向（自动回位），按钮和日志要跟上。"""
        try:
            st = ctrl("status", timeout=1.5)
            self.native_v299 = bool(st.get("native_v299"))
            L = st.get("lamp") or {}
            T = st.get("turn") or {}
            new = {'left': int(L.get('left', 0) or 0), 'right': int(L.get('right', 0) or 0),
                   'hazard': int(L.get('hazard', 0) or 0), 'high': int(L.get('high', 0) or 0)}
            prev = self.lamp_state
            if new != prev:
                self.lamp_state = new
                self._paint_lamp_btns()
                was = prev.get('left') or prev.get('right')
                now = new['left'] or new['right']
                if was and not now and int(T.get('auto', 0)) > self._turn_auto_seen:
                    self.say("· 转向灯自动回位：%s" % (T.get('last') or ''))
            self._turn_auto_seen = int(T.get('auto', 0) or 0)
            if self.turn_lbl is not None:
                d = float(T.get('dist', 0) or 0)
                if T.get('armed'):
                    self.turn_lbl.configure(
                        text="已走 %.0f m，计时中（%.0fs 到关）" % (d, float(T.get('hold', 0) or 0)),
                        fg="#ecc94b")
                elif d > 0:
                    self.turn_lbl.configure(
                        text="已走 %.0f / %.0f m" % (d, float(T.get('m', 0) or 0)), fg="#8fa4bf")
                else:
                    self.turn_lbl.configure(text="自动回位：待命", fg="#5a6675")
        except Exception:
            pass
        self.root.after(1000, self.poll_lamp)

    def _paint_lamp_btns(self):
        L = self.lamp_state
        try:
            self.high_btn.configure(bg="#1a4a8a" if L["high"] else "#243244",
                                    text="远光 ✓" if L["high"] else "远光")
            self.haz_btn.configure(bg="#8a2b1a" if L["hazard"] else "#243244",
                                   text="双闪 ✓" if L["hazard"] else "双闪警报")
            self.turn_l_btn.configure(bg="#2f855a" if L["left"] else "#243244")
            self.turn_r_btn.configure(bg="#2f855a" if L["right"] else "#243244")
        except Exception:
            pass

    def toggle_park(self):
        """绿色 P 档键：在 P 档画面和行车画面之间切换。

        这个键在固件里没有任何绑定——KeyDelegate::keyPressEvent 只把
        0x1100224~0x1100233 分给 up/down/left/right/fn，绿色键 0x1100231 不在其中，
        所以「发键码」永远没反应。真车上 P 档是整车状态（边撑/待机）驱动的，
        固件里对应的入口就是我们一直在用的 dash 布局切换，这里直接走它。
        """
        mode = "ride" if self.parked else "park"
        try:
            r = ctrl("dash", mode=mode, timeout=3.0)
        except Exception as e:
            self.say("✗ 切换 P 档失败：%r" % (e,))
            return
        if not r.get("ok"):
            self.say("✗ 切换 P 档失败：%s" % r.get("error"))
            return
        self.parked = (mode == "park")
        try:
            self.park_btn.configure(
                bg="#2f855a" if self.parked else "#243244",
                text="绿色·P档 ✓" if self.parked else "绿色·P档")
        except Exception:
            pass
        self.say("· 仪表切到 %s 画面" % ("P 档（驻车）" if self.parked else "行车"))

    def _spd_jump(self, ev):
        """点/拖滑块槽直接跳到该位置（Tk 老式 Scale 默认一格一格走，手感差）。"""
        try:
            w = self.speed_scale.winfo_width()
            pad = 9
            v = 200.0 * (ev.x - pad) / max(1, (w - 2 * pad))
            v = max(0.0, min(200.0, v))
            self.speed_scale.set(int(round(v)))
            self.on_speed_slide(self.speed_scale.get())
        except Exception:
            pass
        return "break"

    def sync_speed_from_backend(self):
        """启动时把滑块对齐后端当前车速，避免「滑块 0 / 仪表 160」对不上。"""
        try:
            st = ctrl("status", timeout=1.5)
            v = float(st.get("mcu", {}).get("speed", 0)) / 10.0
            # 驾驶模式也跟后端对齐，MODE+/MODE- 从当前挡位（默认 STREET）接着切
            self._drive_mode = int(st.get("mcu", {}).get("drive_mode", 0))
        except (OSError, ValueError, KeyError, TypeError):
            return
        v = max(0.0, min(200.0, v))
        try:
            self._spd_silent = True        # 只摆滑块，不回写后端
            self.speed_scale.configure(command="")
            self.speed_var.set(v)
            self.speed_scale.set(int(round(v)))
            self.speed_scale.configure(command=self.on_speed_slide)
            self._spd_silent = False
            self.speed_lbl.configure(text="%d km/h" % int(round(v)))
            self.say("· 滑块对齐后端车速 %d km/h" % int(round(v)))
        except Exception as e:
            self._spd_silent = False
            self.say("✗ 滑块对齐失败：%r" % (e,))

    def on_speed_slide(self, val, force=False):
        """滑块 → mcusig speed（单位 0.1km/h）。拖动时限流 ~12Hz，松手补发终值。"""
        try:
            v = float(val)
        except (TypeError, ValueError):
            return
        v = max(0.0, min(200.0, v))
        self.speed_var.set(v)
        self.speed_lbl.configure(text="%d km/h" % int(round(v)))
        if self._spd_silent:      # 程序在摆滑块（Tk 的 set() 也会触发 command），别回写后端
            return
        if not getattr(self, "mock_on", False):
            # 车速已并入「模拟信号」：信号关着时滑块只改显示，不往固件发车速
            return
        now = time.time()
        if not force and now - self._spd_last < 0.08:
            return
        self._spd_last = now
        try:
            ctrl("mcusig", speed=int(round(v * 10)))
        except OSError as e:
            self.say("✗ 设置时速 %d km/h 失败：%s" % (int(round(v)), e))

    def _pwr_jump(self, ev):
        """点/拖功率滑块槽直接跳到该位置（-3000 ~ 50000 W）。"""
        try:
            w = self.pwr_scale.winfo_width()
            pad = 9
            span = 50000.0 - (-3000.0)
            v = -3000.0 + span * (ev.x - pad) / max(1, (w - 2 * pad))
            v = max(-3000.0, min(50000.0, v))
            self.pwr_scale.set(int(round(v / 100.0)) * 100)
            self.on_power_slide(self.pwr_scale.get())
        except Exception:
            pass
        return "break"

    def on_power_slide(self, val, force=False):
        """功率滑块 → psig（单位 W）。开关关着时只改显示，不往固件发。"""
        try:
            w = float(val)
        except (TypeError, ValueError):
            return
        w = max(-3000.0, min(50000.0, w))
        self.pwr_lbl.configure(text="%+d W" % int(round(w)))
        if self._pwr_silent:
            return
        if not getattr(self, "pwr_on", False):
            return
        now = time.time()
        if not force and now - self._pwr_last < 0.08:
            return
        self._pwr_last = now
        try:
            ctrl("real", power=int(round(w)))
        except OSError as e:
            self.say("✗ 设置功率 %d W 失败：%s" % (int(round(w)), e))

    def toggle_power(self):
        """功率模拟开关：开 → 滑块接管右侧能量条；关 → 改回按车速自动。"""
        if not self.ensure_backend():
            return
        self.pwr_on = not getattr(self, "pwr_on", False)
        if not self.pwr_on:
            self._reset_power_slider()
        self._set_power_ui(self.pwr_on)
        try:
            if self.pwr_on:
                ctrl("real", power=int(self.pwr_scale.get()))
            else:
                ctrl("psig", on=0, w=0)
        except OSError as e:
            self.say("✗ 功率模拟失败：%s" % e)
            self._set_power_ui(False)
            return
        if self.pwr_on:
            self.say("· 功率模拟开启，滑块 %+d W 接管能量条" % int(self.pwr_scale.get()))
        else:
            self.say("· 功率模拟关闭，能量条改回按车速自动")

    def _reset_power_slider(self):
        """把功率滑块摆回 0 W 并同步数值（静默，不回写后端）。"""
        self._pwr_silent = True
        try:
            self.pwr_scale.configure(command="")
            self.pwr_scale.set(0)
            self.pwr_scale.configure(command=self.on_power_slide)
            self.pwr_scale.update_idletasks()
        except Exception:
            pass
        self._pwr_silent = False
        self.pwr_lbl.configure(text="0 W")

    def _set_power_ui(self, on):
        self.pwr_on = bool(on)
        try:
            self.btn_pwr.configure(text="功率模拟：开" if on else "功率模拟：关",
                                   bg="#2f855a" if on else "#2d3748")
            self.pwr_scale.configure(state=("normal" if on else "disabled"),
                                     troughcolor=("#243244" if on else "#1b2230"))
            self.pwr_lbl.configure(fg=("#f0c060" if on else "#5a6675"))
            self.pwr_scale.update_idletasks()
        except Exception:
            pass

    def sig_toggle(self, key):
        """未知 QKey 码的车把键 → 用 MCUCOM 信号代替（mcusig → shim emit）。"""
        try:
            v = 0 if getattr(self, "_sig_" + key, 0) else 1
            ctrl("mcusig", **{key: v})
            setattr(self, "_sig_" + key, v)
            self.say("· 信号 %s = %d" % (key, v))
        except OSError as e:
            self.say("✗ 信号 %s 失败：%s" % (key, e))

    def _paint_cruise_btn(self):
        try:
            on = bool(getattr(self, "_sig_cruise", 0))
            self.cruise_btn.configure(bg="#2f855a" if on else "#243244",
                                      text="巡航：开" if on else "定速巡航")
        except Exception:
            pass

    def toggle_cruise(self):
        """定速巡航：开时把当前表显车速设为目标时速；再按一次关闭。

        真车是 MCU 同时更新巡航灯状态位和 CRUISE_DEST_SPEED 信号，这里也两点都发，
        模拟器只靠巡航灯信号无法让固件投屏/骑行界面画出目标时速。
        """
        try:
            on = not getattr(self, "_sig_cruise", 0)
            if on:
                st = ctrl("status")
                cur = int((st.get("mcu") or {}).get("speed", 0) or 0)
                if cur <= 0:
                    self.say("· 定速巡航：当前车速为 0，先给车速再按")
                    return
                # 模拟器 fspd 写入时会 +10（表显为 slider+1，实测 speed=250→26），
                # 目标时速按表显车速下发，激活后目标值与当前车速一致。
                target = max(1, min(299, int(round(cur / 10.0)) + 1))
                ctrl("mcusig", cruise=1, cruise_dest_speed=target)
                self._sig_cruise = 1
                self._paint_cruise_btn()
                self.say("· 定速巡航：开（目标 %d km/h）" % target)
            else:
                ctrl("mcusig", cruise=0, cruise_dest_speed=255)
                self._sig_cruise = 0
                self._paint_cruise_btn()
                self.say("· 定速巡航：关")
        except OSError as e:
            self.say("✗ 定速巡航切换失败：%s" % e)

    def drive_mode_step(self, delta):
        try:
            v = (getattr(self, "_drive_mode", 1) + delta) % 3
            ctrl("mcusig", drive_mode=v)
            self._drive_mode = v
            self.say("· driving_mode = %d" % v)
        except OSError as e:
            self.say("✗ driving_mode 失败：%s" % e)

    def export_logs(self):
        """把 WSL 里的详细日志打包拷到本地 logs_export/<时间戳>/（并附 AE5Studio.log）。"""
        import tarfile
        ts = time.strftime("%Y%m%d_%H%M%S")
        outdir = os.path.join(app_dir(), "logs_export", ts)
        try:
            os.makedirs(outdir, exist_ok=True)
            files = ("root/tmp/props.log root/tmp/segv.log root/tmp/hits.log root/tmp/ae5.mcu "
                     "root/tmp/ae5.env root/tmp/ae5.dash root/tmp/ae5.layout backend.log launcher.out build.log")
            cmd = ("cd /root/ae5 2>/dev/null; tar cf /tmp/ae5_logs.tar --ignore-failed-read -C /root/ae5 "
                   + files + " 2>/dev/null; ls -l /tmp/ae5_logs.tar")
            subprocess.run(["wsl.exe", "-d", WSL_DISTRO, "-u", "root", "bash", "-lc", cmd],
                           capture_output=True, timeout=60)
            tarp = os.path.join(outdir, "ae5_logs.tar")
            with open(tarp, "wb") as f:
                subprocess.run(["wsl.exe", "-d", WSL_DISTRO, "-u", "root", "cat", "/tmp/ae5_logs.tar"],
                               stdout=f, timeout=120)
            try:
                with tarfile.open(tarp) as tf:
                    tf.extractall(outdir)
                os.remove(tarp)
            except Exception:
                pass
            src = os.path.join(app_dir(), "AE5Studio.log")
            if os.path.exists(src):
                with open(src, "rb") as fi, open(os.path.join(outdir, "AE5Studio.log"), "wb") as fo:
                    fo.write(fi.read())
            self.say("✓ 日志已导出到 %s" % outdir)
        except Exception as e:
            self.say("✗ 导出日志失败：%s" % e)

    def say(self, msg):
        self.log.insert("end", msg.rstrip() + "\n")
        self.log.see("end")
        try:
            with open(os.path.join(app_dir(), "AE5Studio.log"), "a", encoding="utf-8") as f:
                f.write("%s  %s\n" % (time.strftime("%Y-%m-%d %H:%M:%S"), msg.rstrip()))
        except OSError:
            pass

    def on_close(self):
        """退出时把已刷入的固件清掉：下次启动必须重新刷包。"""
        try:
            self.log.insert("end", "· 正在清除已刷入的固件…\n")
            self.log.see("end")
            self.root.update_idletasks()
        except Exception:
            pass
        try:
            self.running = False
            if self.sock:
                try:
                    self.sock.close()
                except OSError:
                    pass
        except Exception:
            pass
        try:
            ctrl("stop", timeout=10)
        except Exception:
            pass
        try:
            ctrl("wipe", timeout=20)
        except Exception:
            pass
        if self.md_relay is not None:
            try:
                self.md_relay.stop()
            except Exception:
                pass
        try:
            if self.ota_server is not None:
                self.ota_server.stop()
        except Exception:
            pass
        try:
            self.root.destroy()
        except Exception:
            pass

    def _keep_wsl_alive(self):
        """挂一个常驻的 wsl 客户端，防止 WSL 在空闲时把整个发行版关掉。

        setsid 只能让后端脱离当前会话；WSL2 在没有"活动的客户端连接"时会把 VM
        一起关掉，表现为：跑着跑着后端突然没了、/tmp 被清空、正在跑的 qemu 也没了。挂一个 `sleep infinity` 的客户端就能把 VM 钉住。
        """
        p = getattr(self, "_wsl_keep", None)
        if p is not None and p.poll() is None:
            return
        try:
            self._wsl_keep = subprocess.Popen(
                ["wsl.exe", "-d", WSL_DISTRO, "-u", "root", "bash", "-lc", "sleep infinity"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        except OSError:
            self._wsl_keep = None

    def ensure_backend(self):
        """确保 WSL 里的后端服务在跑（setsid 脱离，app 退出也不影响）。"""
        if getattr(self, "_backend_ok", False) and ctrl_alive():
            self._keep_wsl_alive()
            return True
        # 控制面已经在线就直接复用：backend_launch.sh 会 pkill 重启后端，
        # 一重启 ST.mcu 就回默认值（车速/总里程/单次里程全清零），
        # 表现就是「重开 GUI，仪表上的里程和时速都被抹掉」。
        if ctrl_alive():
            self._backend_ok = True
            self._keep_wsl_alive()
            self.say("· 复用已在运行的后端（%d / %d）" % (CTRL_PORT, BRIDGE_PORT))
            return True
        self.say("· 启动后端服务…")
        try:
            r = subprocess.run(["wsl.exe", "-d", WSL_DISTRO, "-u", "root", "bash",
                                WSL_WORK + "/backend_launch.sh"],
                               capture_output=True, text=True, timeout=30,
                               creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            if "BACKEND_OK" not in (r.stdout or ""):
                # 端口被上一个实例占着时脚本会返回失败，但控制面可能是好的：能连就复用
                if ctrl_alive():
                    self._backend_ok = True
                    self.say("· 后端脚本返回异常，但控制面已在线，直接复用")
                else:
                    self.say("✗ 后端启动失败：%s" % ((r.stdout or "") + (r.stderr or ""))[-300:])
                    return False
        except OSError as e:
            self.say("✗ 无法启动后端：%s" % e)
            return False
        self._keep_wsl_alive()
        for _ in range(80):
            if ctrl_alive():
                self._backend_ok = True
                self.say("✓ 后端就绪（控制面 :%d / 帧流 :%d）" % (CTRL_PORT, BRIDGE_PORT))
                return True
            time.sleep(0.25)
        self.say("✗ 后端没有按时起来，看 /root/ae5/backend.log")
        return False

    def check_env(self):
        def work():
            try:
                if not self.ensure_backend():
                    return
                st = ctrl("status")
                res = st.get("resolution") or [0, 0]
                self.say("✓ 后端在线    分辨率 %d×%d    running=%s" % (res[0], res[1], st.get("running")))
                # 跟后端对账「关机收屏」状态：后端才是权威（GUI 重启后本地 self.power_off 是 False，
                # 若后端还停在关机动画的收屏状态，按钮文案/点击语义就会对不上）。
                self._sync_power_ui(st.get("power") == "off")
                r = wsl("test -x '%s' && echo OK || echo NO" % LAUNCHER)
                if (r.stdout or "").strip().endswith("OK"):
                    self.installed_md5 = "existing"
                    self.root.after(0, lambda: self.btn_run.configure(state="normal"))
                    self.say("✓ 已有启动器：%s" % WSL_ROOT)
                else:
                    self.say("· 还没刷入固件（点 ① 刷入启动器）")
            except Exception as e:
                self.say("✗ 无法调用 WSL：%s" % e)
        threading.Thread(target=work, daemon=True).start()

    # ---------------- 固件选择 ----------------
    def browse(self):
        p = filedialog.askopenfilename(
            title="选择固件包",
            filetypes=[("GEMINI 固件包", "*.BIN *.bin"), ("所有文件", "*.*")])
        if not p:
            return
        self.load_firmware(p)

    def load_firmware(self, p):
        self.fw_path = p
        self.path_var.set(p)
        self.installed_md5 = None
        self.btn_run.configure(state="disabled")
        self.info_var.set("固件信息：计算中…（md5 需要几秒）")

        def work():
            size = os.path.getsize(p)
            ver = "?"
            try:
                with open(p, "rb") as f:
                    head = f.read(0x80)
                if head[:6] == b"GEMINI":
                    ver = head[0x40:0x50].split(b"\x00")[0].decode("latin1", "replace")
            except Exception:
                pass
            h = hashlib.md5()
            with open(p, "rb") as f:
                for chunk in iter(lambda: f.read(4 << 20), b""):
                    h.update(chunk)
            md5 = h.hexdigest()
            self.fw_md5 = md5
            self.info_var.set("固件信息：%s    %s 字节    md5 %s    %s"
                              % (os.path.basename(p), format(size, ","), md5, ver))
        threading.Thread(target=work, daemon=True).start()

    # ---------------- 刷入 ----------------
    def start_install(self):
        if not self.fw_path:
            messagebox.showwarning("AE5", "先选择一个固件包")
            return
        if self.busy:
            return
        if not self.ensure_backend():
            return
        self.busy = True
        self.btn_install.configure(state="disabled", text="刷入中…")
        self.btn_run.configure(state="disabled")
        pack = win_to_wsl_path(self.fw_path)
        self.say("=== 刷入 %s ===" % pack)
        try:
            r = ctrl("install", bin=pack, name="fw")
        except OSError as e:
            self.say("✗ 后端不可用：%s" % e)
            self._install_done()
            return
        if not r.get("ok"):
            self.say("✗ 刷入没启动：%s" % r.get("error"))
            self._install_done()
            return
        threading.Thread(target=self._install_poll, daemon=True).start()

    def _install_poll(self):
        last_tail = []
        while True:
            time.sleep(1.0)
            try:
                st = ctrl("status")
            except OSError:
                self.root.after(0, self.say, "✗ 后端连接断开")
                break
            tail = st.get("install_log_tail") or []
            if tail != last_tail:
                for line in tail:
                    if not line.startswith("+"):
                        self.root.after(0, self.say, line)
                last_tail = list(tail)
            state = st.get("install")
            if state in ("ok", "failed"):
                self.root.after(0, self.say, "· 刷入%s" % ("完成" if state == "ok" else "失败"))
                break
        self.root.after(0, self._install_done)

    def _install_done(self):
        self.busy = False
        self.btn_install.configure(state="normal", text="① 刷入启动器")
        r = wsl("test -x '%s' && echo OK" % LAUNCHER)
        if (r.stdout or "").strip() == "OK":
            self.installed_md5 = self.fw_md5
            self.btn_run.configure(state="normal")
            self.say("✓ 刷入完成，可以点 ② 启动")
        else:
            self.say("✗ 刷入没有产生可用的 Launcher")

    # ---------------- WiFi OTA（模拟器作接收端） ----------------
    def _ota_version(self):
        """VERSION 查询返回的仪表版本：优先当前固件包头，其次已刷入的 sdkinfo.rc。"""
        p = getattr(self, "fw_path", None)
        if p and os.path.exists(p):
            try:
                with open(p, "rb") as f:
                    h = f.read(0x50)
                if h[:6] == b"GEMINI":
                    v = h[0x40:0x50].split(b"\x00")[0].decode("latin1", "replace").strip()
                    if v:
                        return v
            except OSError:
                pass
        try:
            r = wsl("cat /root/ae5/root/usr/local/sdkinfo.rc 2>/dev/null | tr -d '\\0' | head -c 300")
            txt = (r.stdout or "")
            for line in txt.splitlines():
                if "CustomerVersion" in line and "=" in line:
                    v = line.split("=", 1)[1].strip().strip('"').strip()
                    if v:
                        return v
        except Exception:
            pass
        return "SW.1.01.15"

    def _ota_enter_mode(self, reason=""):
        """进入 OTA 界面（OTA Update 白框 / MiniDash 自带 OTA 页）后，才开放端口探测。"""
        self.ota_armed = True
        if reason:
            self.say("· 已进入 %s：允许探测 10086 / 8080，开始监听 OTA 接收端…" % reason)
        ok = self.start_ota_server()
        # 进入 OTA 界面后才探测是不是 MiniDash 的 8080 OTA 页
        def probe():
            try:
                is_md, _st = ae5_md_ota.detect_minidash()
            except Exception:
                is_md = False
            if is_md and getattr(self, "ota_armed", False):
                self.root.after(0, lambda: self.start_md_relay(quiet=True))
        try:
            threading.Thread(target=probe, daemon=True).start()
        except Exception:
            pass
        return ok

    def _ota_disarm(self):
        """离开运行/Ota 界面后关掉 10086 和 8080 中继，恢复不可探测。"""
        self.ota_armed = False
        try:
            if self.md_relay is not None and self.md_relay.running:
                self.md_relay.stop()
        except Exception:
            pass
        try:
            if self.ota_server is not None and self.ota_server.listening:
                self.ota_server.stop()
        except Exception:
            pass
        try:
            self.btn_md_web.configure(text="手机 OTA 网页：关", bg="#2d3748")
        except Exception:
            pass
        try:
            self.btn_ota.configure(text="接收端：关", bg="#9b2c2c")
        except Exception:
            pass
        try:
            snap = self.ota_server.snapshot() if self.ota_server is not None else {}
            self._ota_render(snap)
        except Exception:
            pass

    def _auto_check_minidash(self):
        """MiniDash 开机后（它自带 8080 OTA 页面）：不探测端口，只读后端识别结果，自动进入 OTA 模式。"""
        def work():
            for _ in range(8):
                if not self.running or getattr(self, "ota_armed", False):
                    return
                time.sleep(0.5)
                try:
                    is_md = bool(ctrl("status").get("minidash"))
                except Exception:
                    is_md = False
                if is_md:
                    self.root.after(0, lambda: self._ota_enter_mode("MiniDash 自带 OTA 界面"))
                    return
        try:
            threading.Thread(target=work, daemon=True).start()
        except Exception:
            pass

    def start_ota_server(self):
        if not getattr(self, "ota_armed", False):
            self.say("· 还没进入 OTA 界面：先按「OTA模式（▼+SET 10秒）」出现 OTA Update 白框，"
                     "或启动 MiniDash 自带 OTA 界面后，才会开放 10086 / 8080 探测")
            try:
                self._ota_render(self.ota_server.snapshot() if self.ota_server is not None else {})
            except Exception:
                pass
            return False
        if self.ota_server is not None and self.ota_server.listening:
            return True
        try:
            if self.ota_server is None:
                self.ota_server = ae5_ota.OTAServer(
                    os.path.join(app_dir(), "ota_staging"),
                    get_version=self._ota_version,
                    on_event=lambda msg: self._ota_q.put(("event", msg)),
                    on_commit=lambda info: self._ota_q.put(("commit", info)))
            ok = self.ota_server.start()
        except Exception as e:
            self.say("✗ OTA 接收端启动异常：%s" % e)
            ok = False
        try:
            self.btn_ota.configure(text="接收端：开" if ok else "接收端：关",
                                   bg="#2f855a" if ok else "#9b2c2c")
        except Exception:
            pass
        if not ok and self.ota_server is not None:
            self._ota_render(self.ota_server.snapshot())
        elif ok:
            ip = ae5_md_ota.lan_ip()
            self.say("· WiFi OTA 接收端已启动：本机 IP %s，端口 10086（手机 App 填 %s:10086）" %
                     (ip, ip))
            try:
                self._ota_render(self.ota_server.snapshot())
            except Exception:
                pass
        return ok

    def toggle_ota_server(self):
        if self.ota_server is not None and self.ota_server.listening:
            self.ota_server.stop()
            self.say("· OTA 接收端已关闭")
            try:
                self.btn_ota.configure(text="接收端：关", bg="#9b2c2c")
            except Exception:
                pass
            self._ota_render(self.ota_server.snapshot())
        else:
            self.start_ota_server()

    def _ota_ui_cmd(self, line):
        """往固件 shim 写一行 OTA 界面控制命令（otashow / otaprog:<pct>）。"""
        if not self.running:
            return
        try:
            ctrl("raw", line=line, timeout=1.5)
        except Exception:
            pass

    def _ota_ui_update(self, active, pct=None):
        """让虚拟仪表在 OTA 期间显示固件自带的升级页，并推进进度条。"""
        if not active:
            if self._ota_ui_active:
                self._ota_ui_active = False
                self._ota_ui_shown = False
                self._ota_ui_pct = None
                self._ota_ui_show_line = None
                try:
                    ctrl("raw", clear=1, timeout=1.5)
                except Exception:
                    pass
            return
        if not self.running:
            return
        if pct is not None:
            pct = max(0, min(100, int(pct)))
        if not self._ota_ui_shown:
            # 用毫秒时间戳做一次性序号，避免 ae5.mcu 重放旧 otashow 命令
            self._ota_ui_show_line = "otashow:1#%d" % int(time.time() * 1000)
            self._ota_ui_shown = True
            self._ota_ui_active = True
            self._ota_ui_pct = None
        if pct is None:
            pct = self._ota_ui_pct if self._ota_ui_pct is not None else 0
        if pct != self._ota_ui_pct:
            self._ota_ui_pct = pct
            # 两行一起写：otashow 行内容不变会被 shim 去重，只有 otaprog 行生效
            # 第三行让 shim 在 OTA 期间持续把 Upgrade 置顶（避免被仪表外框/状态栏盖住）
            self._ota_ui_cmd("%s\notaprog:%d\nwcallc:Upgrade|_ZN7QWidget5raiseEv=0" % (self._ota_ui_show_line, pct))

    def _ota_render(self, snap):
        phase = snap.get("phase", "idle")
        listening = bool(self.ota_server is not None and self.ota_server.listening)
        ip = ae5_md_ota.lan_ip()
        armed = bool(getattr(self, "ota_armed", False))
        if listening:
            head = "OTA 监听 %s:10086" % ip
        elif armed:
            head = "OTA 已进入，10086 未开启"
        else:
            head = "OTA 未开启（进入 OTA 界面后自动探测 10086/8080）"
        if listening and self.md_relay is not None and self.md_relay.running:
            head += " · 手机网页 %s" % self.md_relay.url()
        msg = ""
        # 真实流程：接收/校验/落盘阶段不显示升级界面；只有收到 3 字节 OTA 命令
        # 进入覆写阶段（_ota_flash_active）后才显示固件自带的 OTA 升级界面并推进进度
        if phase in ("idle", "waiting", "receiving", "verifying", "staged"):
            if not self._ota_flash_active:
                self._ota_ui_update(False)
        elif phase == "error":
            if not self._ota_flash_active:
                self._ota_ui_update(False)
        if phase == "idle":
            if listening:
                msg = "等待连接（手机 App 填 %s:10086）" % ip
            elif not armed:
                msg = "等待进入 OTA 界面（按 OTA模式 ▼+SET 10秒 出现白框后开启）"
            else:
                msg = snap.get("message") or "等待连接"
        elif phase == "waiting":
            msg = "客户端 %s 已连接，等待传输" % (snap.get("peer") or "")
        elif phase == "receiving":
            size = int(snap.get("size") or 0)
            recv = int(snap.get("received") or 0)
            pct = int(recv * 100 / size) if size else 0
            msg = "接收中 %d%%（%s / %s）" % (pct, format(recv, ","), format(size, ","))
        elif phase == "verifying":
            msg = "正在校验固件（大小 / MD5 / GEMINI 包头）…"
        elif phase == "staged":
            msg = "已落盘校验通过，等待 3 字节 OTA 命令…"
        elif phase == "committing":
            msg = snap.get("message") or "正在刷入模拟器…"
        elif phase == "error":
            msg = "错误：%s" % (snap.get("error") or snap.get("message") or "未知")
        else:
            msg = snap.get("message") or phase
        try:
            self.ota_var.set("%s · %s" % (head, msg))
        except Exception:
            pass

    def _ota_poll_events(self):
        try:
            while True:
                item = self._ota_q.get_nowait()
                kind = item[0]
                if kind == "event":
                    payload = item[1]
                    if isinstance(payload, str) and payload.startswith("OTA|"):
                        try:
                            self._ota_render(json.loads(payload[4:]))
                        except Exception:
                            pass
                    else:
                        self.say(payload)
                elif kind == "commit":
                    self._ota_commit(item[1])
                elif kind == "pushprog":
                    sent, total = item[1], item[2]
                    pct = int(sent * 100 / total) if total else 0
                    try:
                        self.ota_var.set("本地 OTA 推送：%d%%（%s / %s）" %
                                         (pct, format(sent, ","), format(total, ",")))
                    except Exception:
                        pass
                elif kind == "mdprog":
                    pct, stage = item[1], item[2]
                    try:
                        self.ota_var.set("MiniDash 自带 OTA：%d%% · %s" % (pct, stage))
                    except Exception:
                        pass
                elif kind == "mduploaded":
                    self._ota_push_busy = False
                    try:
                        self.btn_ota_push.configure(state="normal", text="本地模拟 OTA 推送…")
                    except Exception:
                        pass
                    self._md_ota_submitted(item[1], source="studio")
                elif kind == "mdcommit":
                    self._md_ota_submitted(item[1], source="phone-web")
                elif kind == "mdpushfail":
                    self._ota_push_busy = False
                    try:
                        self.btn_ota_push.configure(state="normal", text="本地模拟 OTA 推送…")
                    except Exception:
                        pass
                    self.say("✗ MiniDash 自带 OTA 推送失败：%s" % item[1])
        except queue.Empty:
            pass
        except Exception:
            pass
        try:
            self.root.after(150, self._ota_poll_events)
        except Exception:
            pass

    def ota_local_push(self):
        """在模拟器内部模拟手机推送：MiniDash 走它自带的 8080 OTA 接口，其他固件走 10086。"""
        if self._ota_push_busy or self.busy:
            return
        if not getattr(self, "ota_armed", False):
            self.say("· 还没进入 OTA 界面：先按「OTA模式（▼+SET 10秒）」出现 OTA Update 白框，"
                     "或启动 MiniDash 自带 OTA 界面后再推送（当前 10086/8080 未开放探测）")
            return
        p = filedialog.askopenfilename(
            title="选择要通过 OTA 推送的固件包",
            filetypes=[("GEMINI 固件包", "*.BIN *.bin"), ("所有文件", "*.*")])
        if not p:
            return
        is_md, _st = False, None
        try:
            is_md, _st = ae5_md_ota.detect_minidash()
        except Exception:
            pass
        if is_md:
            self.md_local_push(p)
            return
        if not self.start_ota_server():
            return
        self._ota_push_busy = True
        try:
            self.btn_ota_push.configure(state="disabled", text="OTA 推送中…")
        except Exception:
            pass
        self.say("=== 本地模拟 OTA 推送：%s（%s）===" % (os.path.basename(p), format(os.path.getsize(p), ",")))

        def work():
            try:
                def prog(sent, total, _ver):
                    self._ota_q.put(("pushprog", sent, total))
                r = ae5_ota.push_firmware("127.0.0.1", 10086, p, protocol="zeeno", progress=prog)
                self.root.after(0, self.say, "✓ 本地 OTA 推送完成（仪表版本 %s，校验 %s）" %
                                (r.get("version"), r.get("resp")))
            except Exception as e:
                self.root.after(0, self.say, "✗ 本地 OTA 推送失败：%s" % e)
                if self.ota_server is not None:
                    self.ota_server.note(phase="error", message="本地推送失败：%s" % e, error=str(e))
            finally:
                self.root.after(0, self._ota_push_done)

        threading.Thread(target=work, daemon=True).start()

    def md_local_push(self, path):
        """把普通 BIN 提交到 MiniDash 自带的 8080 OTA 接口（模拟器放行验签）。"""
        if self._ota_push_busy or self.busy:
            return
        if not self.start_md_relay(quiet=True):
            return
        self._ota_push_busy = True
        try:
            self.btn_ota_push.configure(state="disabled", text="MiniDash OTA 中…")
        except Exception:
            pass
        self.say("=== MiniDash 自带 OTA 推送：%s（%s）===" %
                 (os.path.basename(path), format(os.path.getsize(path), ",")))

        def work():
            try:
                def prog(pct, stage):
                    self._ota_q.put(("mdprog", pct, stage))
                info = ae5_md_ota.upload(path, progress=prog)
                self._ota_q.put(("mduploaded", info))
            except Exception as e:
                self._ota_q.put(("mdpushfail", str(e)))

        threading.Thread(target=work, daemon=True).start()

    def _md_ota_submitted(self, info, source=""):
        """固件已通过 MiniDash 自带接口接收：等它自己的进度页走完，再刷入模拟器并自动开机。"""
        if self.busy:
            self.say("· MiniDash OTA 已接收固件，但当前正在执行其他刷入任务，已忽略")
            return
        info = dict(info or {})
        path = info.get("path") or ""
        if not path or not os.path.exists(path):
            self.say("✗ MiniDash OTA：上传的固件文件不存在")
            return
        self._ota_was_running = bool(self.running)
        self._md_watch_info = info
        self._md_watch_t0 = time.time()
        self._md_last_prog = -1
        self._md_last_status = ""
        self.busy = True
        try:
            self.btn_install.configure(state="disabled", text="MiniDash OTA 刷入中…")
            self.btn_run.configure(state="disabled")
        except Exception:
            pass
        if source == "phone-web":
            self.say("· 手机网页已把固件推给 MiniDash 自带 OTA 接口，等待其自带页面完成…")
        else:
            self.say("· 已提交给 MiniDash 自带 OTA 接口，等待其自带页面完成…")
        try:
            self.root.after_cancel(self._md_watch_job) if self._md_watch_job else None
        except Exception:
            pass
        self._md_watch_job = self.root.after(500, self._md_watch_tick)

    def _md_watch_tick(self):
        """观察 MiniDash 自带 OTA 页面的 ota_progress；走完或固件退出后刷入新固件。"""
        if not self.busy or not self._md_watch_info:
            return
        elapsed = time.time() - self._md_watch_t0
        st = ae5_md_ota.status(timeout=1.0)
        progressed = False
        if st:
            tel = st.get("telemetry") or {}
            active = bool(tel.get("ota_active"))
            try:
                prog = int(tel.get("ota_progress") or 0)
            except (TypeError, ValueError):
                prog = 0
            stxt = str(tel.get("ota_status") or "")
            if prog != self._md_last_prog or stxt != self._md_last_status:
                self._md_last_prog = prog
                self._md_last_status = stxt
                try:
                    self.ota_var.set("MiniDash 自带 OTA：%d%% · %s" % (prog, stxt or "处理中"))
                except Exception:
                    pass
                self.say("· MiniDash 自带 OTA：%d%%%s" %
                         (prog, (" · " + stxt) if stxt else ""))
                progressed = True
            if prog >= 100 and elapsed > 1.0:
                self.say("· MiniDash 自带 OTA 进度已到 100%，准备把新固件刷入模拟器…")
                self._md_finish_install()
                return
        else:
            # 固件进程已经退出（它自己完成了重启/收尾），直接刷入模拟器
            if elapsed > 2.0:
                self.say("· MiniDash 自带 OTA 已结束（固件进程退出），开始把新固件刷入模拟器…")
                self._md_finish_install()
                return
        # 保底：它自己的流程在模拟器里可能等待 MCU 复位，超时后由模拟器完成刷入
        if elapsed > 35.0:
            self.say("· MiniDash 自带 OTA 等待超时（%.0fs），由模拟器接管完成刷入…" % elapsed)
            self._md_finish_install()
            return
        self._md_watch_job = self.root.after(500, self._md_watch_tick)

    def _md_finish_install(self):
        info = self._md_watch_info or {}
        self._md_watch_info = None
        if self._md_watch_job:
            try:
                self.root.after_cancel(self._md_watch_job)
            except Exception:
                pass
            self._md_watch_job = None
        self.root.after(300, lambda x=dict(info): self._ota_commit_run(x))

    def start_md_relay(self, quiet=False):
        """开启 MiniDash 手机 OTA 网页入口：Windows 局域网 :8081 -> WSL :8080。"""
        if not getattr(self, "ota_armed", False):
            if not quiet:
                self.say("· 还没进入 OTA 界面：先进入 OTA Update 白框或 MiniDash 自带 OTA 界面，"
                         "才会开放 8080 手机网页")
            return False
        if self.md_relay is not None and self.md_relay.running:
            if not quiet:
                self.say("· MiniDash 手机 OTA 网页入口已在运行：%s" % self.md_relay.url())
            return True
        try:
            self.md_relay = ae5_md_ota.MiniDashRelay(
                os.path.join(app_dir(), "ota_md_incoming"),
                on_upload=lambda info: self._ota_q.put(("mdcommit", info)),
                on_event=lambda msg: self._ota_q.put(("event", msg)))
            ok = self.md_relay.start()
        except Exception as e:
            self.say("✗ MiniDash 手机 OTA 网页入口启动异常：%s" % e)
            ok = False
        try:
            self.btn_md_web.configure(text="手机 OTA 网页：开" if ok else "手机 OTA 网页：关",
                                      bg="#2f855a" if ok else "#9b2c2c")
        except Exception:
            pass
        if ok:
            self.say("· 手机打开 %s （MiniDash 自带 OTA 网页；选 BIN 后直接点上传）" %
                     self.md_relay.url())
        if self.ota_server is not None:
            try:
                self._ota_render(self.ota_server.snapshot())
            except Exception:
                pass
        return ok

    def toggle_md_relay(self):
        if self.md_relay is not None and self.md_relay.running:
            self.md_relay.stop()
            try:
                self.btn_md_web.configure(text="手机 OTA 网页：关", bg="#2d3748")
            except Exception:
                pass
            if self.ota_server is not None:
                try:
                    self._ota_render(self.ota_server.snapshot())
                except Exception:
                    pass
        else:
            self.start_md_relay()

    def _ota_push_done(self):
        self._ota_push_busy = False
        try:
            self.btn_ota_push.configure(state="normal", text="本地模拟 OTA 推送…")
        except Exception:
            pass

    def _ota_commit(self, info):
        """收到 3 字节 OTA 命令（OTA_END）后触发：先进入固件 OTA 升级页，进度一点点涨到 100%，满后刷入并自动重启。"""
        path = info.get("path") or ""
        if not path or not os.path.exists(path):
            self.say("✗ OTA：暂存固件不存在，无法刷入")
            if self.ota_server is not None:
                self.ota_server.note(phase="error", message="暂存固件不存在", error="missing file")
            return
        if self.busy:
            self.say("✗ OTA：当前正在执行其他刷入任务，本次推送未刷入")
            if self.ota_server is not None:
                self.ota_server.note(phase="error", message="正在刷入其他固件，忙", error="busy")
            return
        # MiniDash 6.3 有自己的 8080 OTA 页面：手机 Zeeno/Studio 10086 收到固件后，
        # 转交给它自带的 /api/ota/upload，让它的页面显示进度，再由本流程完成刷入。
        is_md = False
        try:
            is_md, _st = ae5_md_ota.detect_minidash()
        except Exception:
            pass
        if is_md and self.running:
            try:
                self.ota_server.note(phase="committing",
                                     message="转交 MiniDash 自带 8080 OTA 页面…", error="")
            except Exception:
                pass
            self.say("· 检测到 MiniDash：把 10086 收到的固件转交它自带的 8080 OTA 页面…")
            self._ota_push_busy = False
            try:
                self.btn_ota_push.configure(state="normal", text="本地模拟 OTA 推送…")
            except Exception:
                pass
            self.md_local_push(path)
            return
        self._ota_was_running = bool(self.running)
        self.busy = True
        try:
            self.btn_install.configure(state="disabled", text="OTA 刷入中…")
            self.btn_run.configure(state="disabled")
        except Exception:
            pass
        if self._ota_was_running:
            self._ota_flash_active = True
            self._ota_flash_info = dict(info)
            self._ota_flash_t0 = time.time()
            self.say("· 固件已接收并落盘，向虚拟仪表发送 3 字节 OTA 命令，进入固件自带 OTA 升级页…")
            self._ota_ui_update(True, 0)
            self._ota_flash_job = self.root.after(300, lambda x=dict(info): self._ota_stage_start(x))
        else:
            # 固件不在运行、画面上没法显示升级页：直接进入刷入
            self.root.after(300, lambda x=dict(info): self._ota_commit_run(x))

    def _ota_stage_start(self, info):
        """OTA 升级页已显示：旧固件继续跑着画进度，后台把新固件真正解包到暂存根目录。"""
        if not self._ota_flash_active:
            return
        path = info.get("path") or ""
        if not path or not os.path.exists(path):
            self.say("✗ OTA：暂存固件不存在，无法刷入")
            self._ota_install_done("failed")
            return
        self._ota_stage_info = dict(info)
        self._ota_stage_lines = []
        self._ota_stage_pct = 0
        self._ota_stage_target = 2
        self._ota_anim_tick()
        pack = win_to_wsl_path(path)
        try:
            r = ctrl("ota_stage", bin=pack, name="ota")
        except OSError as e:
            self.say("✗ OTA 刷入没启动：后端不可用（%s）" % e)
            self._ota_install_done("failed")
            return
        if not r.get("ok"):
            self.say("✗ OTA 暂存解包没启动：%s" % r.get("error"))
            self._ota_install_done("failed")
            return
        threading.Thread(target=self._ota_stage_poll, daemon=True).start()

    def _ota_anim_tick(self):
        """把 OTA 升级页进度条按 1% 一格平滑推到当前目标值（目标由真实解包阶段推进）。"""
        if not self._ota_flash_active:
            return
        if self._ota_stage_pct < getattr(self, "_ota_stage_target", 2):
            self._ota_stage_pct = min(100, self._ota_stage_pct + 1)
            self._ota_ui_update(True, self._ota_stage_pct)
        self._ota_stage_job = self.root.after(120, self._ota_anim_tick)

    def _ota_stage_poll(self):
        """跟真实解包日志同步：日志边跑边显示，进度条跟着解包阶段平滑上涨。"""
        info = self._ota_stage_info or {}
        last_tail = []
        seen = []
        t0 = time.time()
        state = "failed"
        saw_running = False
        while True:
            time.sleep(0.25)
            try:
                st = ctrl("status")
            except OSError:
                self.root.after(0, self.say, "✗ OTA 刷入：后端连接断开")
                state = "failed"
                break
            tail = st.get("install_log_tail") or []
            if tail != last_tail:
                for line in tail:
                    if not line.startswith("+") and line not in last_tail:
                        seen.append(line)
                        self.root.after(0, self.say, line)
                last_tail = list(tail)
                self._ota_stage_target = max(
                    getattr(self, "_ota_stage_target", 2),
                    self._ota_progress_from_log(seen))
            state = st.get("install")
            if state == "running":
                saw_running = True
            elapsed = time.time() - t0
            if state == "staged" and (saw_running or elapsed > 0.6):
                self._ota_stage_target = max(98, getattr(self, "_ota_stage_target", 2))
                wait_t0 = time.time()
                while time.time() - wait_t0 < 7.0 and getattr(self, "_ota_stage_pct", 0) < 97:
                    time.sleep(0.15)
                break
            if state == "failed" and (saw_running or elapsed > 2.0):
                break
        if state == "staged":
            self.root.after(500, self._ota_swap_and_finish, info)
        else:
            self.root.after(0, lambda: self.say("✗ OTA 暂存解包失败（state=%s）" % state))
            self.root.after(0, self._ota_install_done, "failed")

    @staticmethod
    def _ota_progress_from_log(lines):
        t = "\n".join(lines)
        pct = 2
        summaries = t.count("   {'file':")
        if "== rootfs" in t:
            pct = max(pct, 6)
        if summaries >= 1:
            pct = max(pct, 14)
        if "== spapp" in t:
            pct = max(pct, 20)
        if summaries >= 2:
            pct = max(pct, 58)
        if "== spsdk" in t:
            pct = max(pct, 64)
        if summaries >= 3:
            pct = max(pct, 92)
        if ("ROOT_READY" in t or "INSTALL_OK" in t or "PACK_MD5" in t
                or "[patch]" in t or "done" in t.split()):
            pct = max(pct, 96)
        return min(98, pct)

    def _ota_swap_and_finish(self, info):
        """解包完成：OTA 页推到 100%，停旧固件、瞬间切换新根目录，然后自动重启。"""
        if not self._ota_flash_active:
            return
        if self._ota_flash_job:
            try:
                self.root.after_cancel(self._ota_flash_job)
            except Exception:
                pass
            self._ota_flash_job = None
        self._ota_ui_update(True, 100)
        self.say("· OTA 升级页进度已到 100%：固件覆写完成，准备自动重启…")
        self._ota_flash_active = False
        self._ota_flash_info = None
        if self.running:
            self.stop_run(keep_canvas=True)
        try:
            r = ctrl("ota_swap")
        except OSError as e:
            self.say("✗ OTA 切换固件失败：后端不可用（%s）" % e)
            self._ota_install_done("failed")
            return
        if not r.get("ok"):
            self.say("✗ OTA 切换固件失败：%s" % r.get("error"))
            self._ota_install_done("failed")
            return
        path = info.get("path") or ""
        size = int(info.get("size") or (os.path.getsize(path) if os.path.exists(path) else 0))
        md5 = info.get("md5") or ""
        ver = info.get("version") or "?"
        self.fw_path = path
        self.fw_md5 = md5
        self.path_var.set(path)
        self.installed_md5 = None
        self.info_var.set("固件信息：%s    %s 字节    md5 %s    %s" %
                          (os.path.basename(path), format(size, ","), md5, ver))
        self.say("=== OTA 刷入模拟器：%s（%s，%s）===" % (os.path.basename(path), ver, format(size, ",")))
        if self.ota_server is not None:
            self.ota_server.note(phase="committing", message="正在重启新固件…", error="")
        self._ota_install_done("ok")

    def _ota_commit_run(self, info):
        path = info.get("path") or ""
        if not path or not os.path.exists(path):
            self.say("✗ OTA：暂存固件不存在，无法刷入")
            self._ota_install_done("failed")
            return
        if self.running:
            self.say("· OTA：先停止当前虚拟仪表进程…")
            self.stop_run(keep_canvas=True)
        # 用收到的固件替换当前选择
        size = int(info.get("size") or os.path.getsize(path))
        md5 = info.get("md5") or ""
        ver = info.get("version") or "?"
        self.fw_path = path
        self.fw_md5 = md5
        self.path_var.set(path)
        self.installed_md5 = None
        self.info_var.set("固件信息：%s    %s 字节    md5 %s    %s" %
                          (os.path.basename(path), format(size, ","), md5, ver))
        self.say("=== OTA 刷入模拟器：%s（%s，%s）===" % (os.path.basename(path), ver, format(size, ",")))
        if self.ota_server is not None:
            self.ota_server.note(phase="committing", message="正在把新固件刷入模拟器沙盒…", error="")
        pack = win_to_wsl_path(path)
        try:
            r = ctrl("install", bin=pack, name="ota")
        except OSError as e:
            self.say("✗ OTA 刷入没启动：后端不可用（%s）" % e)
            self._ota_install_done("failed")
            return
        if not r.get("ok"):
            self.say("✗ OTA 刷入没启动：%s" % r.get("error"))
            self._ota_install_done("failed")
            return
        threading.Thread(target=self._ota_install_poll, daemon=True).start()

    def _ota_install_poll(self):
        last_tail = []
        state = "failed"
        while True:
            time.sleep(1.0)
            try:
                st = ctrl("status")
            except OSError:
                self.root.after(0, self.say, "✗ OTA 刷入：后端连接断开")
                break
            tail = st.get("install_log_tail") or []
            if tail != last_tail:
                for line in tail:
                    if not line.startswith("+"):
                        self.root.after(0, self.say, line)
                last_tail = list(tail)
            state = st.get("install")
            if state in ("ok", "failed"):
                break
        self.root.after(0, self._ota_install_done, state)

    def _ota_install_done(self, state):
        self.busy = False
        self._ota_flash_active = False
        if self._ota_flash_job:
            try:
                self.root.after_cancel(self._ota_flash_job)
            except Exception:
                pass
            self._ota_flash_job = None
        self._ota_flash_info = None
        job = getattr(self, "_ota_stage_job", None)
        if job:
            try:
                self.root.after_cancel(job)
            except Exception:
                pass
            self._ota_stage_job = None
        if self._md_watch_job:
            try:
                self.root.after_cancel(self._md_watch_job)
            except Exception:
                pass
            self._md_watch_job = None
        self._md_watch_info = None
        # 启动新固件前清掉 OTA 界面控制命令，避免新固件一开机又进升级页
        self._ota_ui_update(False)
        try:
            self.btn_install.configure(state="normal", text="① 刷入启动器")
        except Exception:
            pass
        r = wsl("test -x '%s' && echo OK" % LAUNCHER)
        usable = (r.stdout or "").strip().endswith("OK")
        if state == "ok" and usable:
            self.installed_md5 = self.fw_md5
            self.btn_run.configure(state="normal")
            self.say("✓ OTA 刷入完成：模拟器已换成新固件")
            if self.ota_server is not None:
                self.ota_server.note(phase="idle", message="OTA 刷入完成，等待下次连接", error="")
                try:
                    self.ota_server._prune_staging()
                except Exception:
                    pass
            if self._ota_was_running:
                self.say("· OTA 完成，正在启动新固件（虚拟仪表重启）…")
                self.root.after(500, self.start_run)
            else:
                self.say("· 点 ② 启动虚拟仪表 运行新固件")
        else:
            self.say("✗ OTA 刷入失败（state=%s）" % state)
            self._ota_ui_update(False)
            self._stop_reset("OTA 刷入失败")
            if self.ota_server is not None:
                self.ota_server.note(phase="error", message="OTA 刷入失败", error="install %s" % state)

    # ---------------- 启动 / 停止 ----------------
    def start_run(self):
        if self.running:
            return
        try:
            ensure_boot_logo()
        except Exception:
            pass
        if not self.ensure_backend():
            return
        self.running = True
        self.btn_run.configure(state="disabled")
        self.btn_stop.configure(state="normal")
        self.canvas.delete("hint")
        self.hud.set("渲染帧率：—    状态：启动中…")
        threading.Thread(target=self._run_worker, daemon=True).start()

    def _attach_existing(self):
        """后端里固件已经在跑（上次起过、后端重启过）：直接接帧流，不重复起进程。"""
        if self.running or self.busy:
            return
        try:
            if not ctrl_alive():
                return
            st = ctrl("status")
        except OSError:
            return
        if not st.get("running"):
            return
        self.running = True
        self.btn_run.configure(state="disabled")
        self.btn_stop.configure(state="normal")
        self.canvas.delete("hint")
        self.hud.set("渲染帧率：—    状态：接续已有固件…")
        self.say("· 固件已在运行（pid=%s），直接接上" % st.get("pid"))
        threading.Thread(target=self._attach_worker, daemon=True).start()

    def _attach_worker(self):
        try:
            sock = socket.create_connection(("127.0.0.1", BRIDGE_PORT), timeout=2.0)
        except OSError:
            self.root.after(0, self._stop_reset, "帧服务连不上")
            return
        self.sock = sock
        self.root.after(0, self.say, "✓ 已连接后端帧流 :%d" % BRIDGE_PORT)
        self._reader_loop(sock)

    def _run_worker(self):
        try:
            # 后端先跑起来（帧服务在它里面），再连帧、再启动固件
            sock = None
            for _ in range(40):
                if not self.running:
                    return
                try:
                    sock = socket.create_connection(("127.0.0.1", BRIDGE_PORT), timeout=1.5)
                    break
                except OSError:
                    time.sleep(0.25)
            if sock is None:
                self.root.after(0, self._stop_reset, "后端帧服务连不上")
                return
            self.sock = sock
            self.root.after(0, self.say, "✓ 已连接后端帧流 :%d" % BRIDGE_PORT)
            threading.Thread(target=self._reader_loop, args=(sock,), daemon=True).start()
            r = ctrl("start")
            if not r.get("ok"):
                self.root.after(0, self.say, "✗ 启动失败：%s" % r.get("error"))
                self.root.after(0, self._stop_reset, "启动失败")
                return
            self.root.after(0, self.say, "· 固件已启动 pid=%s" % r.get("pid"))
            # MiniDash 启动后如果自带 OTA 页面在运行，自动视为进入 OTA 界面并开放探测
            self._auto_check_minidash()
            # 启动固件 = 后端已清掉「关机收屏」状态（亮屏），GUI 这一侧跟着复位
            self.root.after(0, self._sync_power_ui, False)
            self.root.after(0, self._set_ecui_ui, False)   # 固件重启后默认在主界面
            # 默认关闭模拟信号（要开得手动点“模拟信号”按钮）
            try:
                ctrl("mock", on=False)
                self.root.after(0, self._set_mock_ui, False)
            except OSError:
                pass
        except Exception as e:
            self.root.after(0, self.say, "✗ 启动异常：%s" % e)
            self.root.after(0, self._stop_reset, "异常")

    def _reader_loop(self, sock):
        fps_t0 = time.time()
        frames = 0
        while self.running:
            try:
                hdr = self._recv_exact(sock, 8)
                if not hdr:
                    break
                magic, seq = struct.unpack("<II", hdr)
                if magic == MAGIC_HB:
                    rest = self._recv_exact(sock, 4)
                    if not rest:
                        break
                    fps10 = struct.unpack("<I", rest)[0]
                    if frames == 0 and fps10 > 0:
                        self.render_fps = fps10 / 10.0
                    continue
                if magic != MAGIC_FRAME:
                    break
                rest = self._recv_exact(sock, 12)
                if not rest:
                    break
                w, h, ln = struct.unpack("<III", rest)
                data = self._recv_body(sock, ln)
                if data is None:
                    break
                with self.latest_lock:
                    self.latest = data
                    self.frame_seq = seq
                    self.fb_w, self.fb_h = w, h
                frames += 1
                now = time.time()
                if now - fps_t0 >= 1.0:
                    self.render_fps = frames / (now - fps_t0)
                    frames = 0
                    fps_t0 = now
            except (socket.timeout, OSError):
                continue
        if self.running and sock is self.sock:
            # 后端被重启/换掉时 socket 会断，但固件往往还在跑：自动重连，别把会话停掉
            self._reconnect_loop()

    def _reconnect_loop(self):
        self.root.after(0, self.say, "· 帧流断开，正在重连…")
        for _ in range(80):          # ≈20s 内一直试
            if not self.running:
                return
            try:
                s = socket.create_connection(("127.0.0.1", BRIDGE_PORT), timeout=1.0)
            except OSError:
                time.sleep(0.25)
                continue
            if not self.running:
                try:
                    s.close()
                except OSError:
                    pass
                return
            self.sock = s
            self.root.after(0, self.say, "✓ 帧流已重连")
            self.hud.set("渲染帧率：—    状态：运行中")
            self._reader_loop(s)
            return
        if self.running:
            self.root.after(0, self._stop_reset, "帧流断开")

    @staticmethod
    def _recv_exact(sock, n):
        buf = b""
        while len(buf) < n:
            try:
                chunk = sock.recv(n - len(buf))
            except socket.timeout:
                return None
            if not chunk:
                return None
            buf += chunk
        return buf

    def _recv_body(self, sock, n):
        """收帧体：预分配 bytearray + recv_into 直接写进去。

        原来用 _recv_exact 走 `buf += chunk`：一帧 2.4MB 会被切成几十个 64KB 块，
        每加一块整段重拷一次（O(n²)），单帧就要几十毫秒，帧率直接卡在 3~4fps。
        """
        buf = self._frame_buf
        if buf is None or len(buf) != n:
            buf = bytearray(n)
            self._frame_buf = buf
        mv = memoryview(buf)
        got = 0
        while got < n:
            try:
                k = sock.recv_into(mv[got:], n - got)
            except socket.timeout:
                return None
            if not k:
                return None
            got += k
        return buf

    def stop_run(self, keep_canvas=False):
        self.running = False
        self._ota_disarm()
        self._set_ecui_ui(False)
        try:
            if self.sock:
                self.sock.close()
        except OSError:
            pass
        try:
            ctrl("anim_stop")
            ctrl("stop")
        except OSError:
            pass
        self._stop_reset("正在刷入新固件…" if keep_canvas else "已停止",
                         keep_canvas=keep_canvas)

    # 原厂按键模型（实测反汇编）：按下 → 一条 KeyPress；抬起 → 一条 KeyRelease。
    # 单击 / 双击 / 长按 全部由固件自己判：
    #   · 第一下按下时它起一个 400ms 定时器（DashTheme01DoubleClickDelegate::clickEvent
    #     → QTimer::start(400)）；400ms 内又来同键一下 = 双击，超时才算单击。
    #   · 长按只发长按消息，不发连发。
    # 所以这里绝不能自己合成"双击"或"连发"，只如实发按下/抬起。
    LONG_PRESS_MS = 500      # 仅用于日志提示，不参与发包

    def key_down(self, code):
        """按钮/键盘按下：只送 KeyPress，让固件看到真实的"按着"。"""
        if code in self._held:
            return                      # 系统键盘自动重复：吞掉
        self._held[code] = time.time()
        self._key_event(code, 1)
        if code == KEY_OTA:
            self.root.after(800, lambda: self._ota_enter_mode("OTA 界面"))

    def key_up(self, code):
        """抬起：只送 KeyRelease；单击/长按由固件按“按下时长”自己判。"""
        t0 = self._held.pop(code, None)
        if t0 is None:
            return
        self._key_event(code, 2)
        ms = int((time.time() - t0) * 1000)
        self.say("· 按键 0x%08x %s（%dms，判定权在固件）" % (
            code, "长按" if ms >= self.LONG_PRESS_MS else "单击", ms))

    # ---- BACK 键：长按 = 倒挡（真车：车速 0 才进得去，松手就退出） ----
    def _back_down(self, _ev=None):
        self._back_t = time.time()
        self._back_hold = False
        self._back_job = self.root.after(600, self._back_enter)

    def _back_enter(self):
        self._back_job = None
        self._back_hold = True
        try:
            ctrl("revhold", on=1, timeout=2.0)
        except OSError:
            pass
        self.say("· 长按 BACK：请求倒挡（车速不为 0 不会进）")

    def _back_up(self, _ev=None):
        job = getattr(self, "_back_job", None)
        if job:
            try:
                self.root.after_cancel(job)
            except Exception:
                pass
            self._back_job = None
        if getattr(self, "_back_hold", False):
            self._back_hold = False
            try:
                ctrl("revhold", on=0, timeout=2.0)
            except OSError:
                pass
            self.say("· 松开 BACK：退出倒挡")
        else:
            # 短按 = 正常返回键
            self.key_down(KEY_BACK)
            self.key_up(KEY_BACK)

    def _repeat_start(self, code):
        """（已停用）原厂长按不发连发，这里保留空实现以兼容旧调用。"""
        return

    def _repeat_tick(self, code):
        return

    def _repeat_stop(self, code):
        return

    def _key_event(self, code, mode):
        """mode: 0 单击 / 1 按下 / 2 抬起 / 3 连发（不用）/ 5 双击（不用）"""
        try:
            r = ctrl("key", code=int(code), mode=mode)
            if not r.get("ok"):
                self.say("✗ 按键失败：%s" % r.get("error"))
        except OSError as e:
            self.say("✗ 按键失败：%s" % e)

    def send_key(self, code):
        """一次性单击（键盘快捷键 / 自定义键值用）：只发按键事件，不做任何双击/功能代判。"""
        try:
            r = ctrl("key", code=int(code))
            if r.get("ok"):
                self.say("· 按键 0x%08x" % code)
                return
            self.say("· 按键失败：%s" % r.get("error"))
        except OSError:
            pass
        if self.sock:
            try:
                self.sock.sendall(("KEY %d\n" % code).encode())
                self.say("· 按键 0x%08x" % code)
                return
            except OSError as e:
                self.say("· 按键失败：%s" % e)
                return
        self.say("· 后端没在跑，按键发不出去")

    def send_custom_key(self):
        try:
            v = self.key_entry.get().strip()
            code = int(v, 16) if not v.lower().startswith("0x") else int(v, 16)
        except ValueError:
            self.say("· 键值格式不对，填十六进制，如 1100236")
            return
        self.send_key(code)

    # ---------------- mock ----------------
    def set_dash(self, mode):
        if not self.ensure_backend():
            return
        try:
            ctrl("anim_stop")
            r = ctrl("dash", mode=mode)
        except OSError as e:
            self.say("✗ 切换失败：%s" % e)
            return
        if r.get("ok"):
            self.say("· 仪表已切到%s界面" % ("骑行" if mode == "ride" else "停车"))
        else:
            self.say("✗ 切换失败：%s" % r.get("error"))

    def _sync_power_ui(self, off):
        """把 GUI 里的「关机收屏」状态和按钮文案对齐到后端实际状态。"""
        self.power_off = bool(off)
        try:
            self.btn_power.configure(
                text="开机（播开机动画）" if off else "关机（固件动画）",
                bg="#2c5282" if off else "#742a2a")
        except Exception:
            pass

    def toggle_power_screen(self):
        """关机 / 开机：画面由固件自带的 shutdown.h264 驱动，不执行任何真实关机动作。

        关机 = 按固件资产的时间轴把 shutdown.h264 播完、停在最后一帧（收屏）；
        开机 = 让包里 anm_logo 开机动画从头再放一遍，之后回到固件实时画面。
        """
        if not self.ensure_backend():
            return
        turning_off = not getattr(self, "power_off", False)
        try:
            r = ctrl("power", off=1 if turning_off else 0, timeout=30.0)
        except OSError as e:
            self.say("✗ 关机/开机失败：%s" % e)
            return
        if not r.get("ok"):
            self.say("✗ 关机/开机失败：%s" % r.get("error"))
            return
        self._sync_power_ui(turning_off)
        if turning_off:
            self.say("· 关机：按固件自带动画收屏（%d 帧 %.2fs，未做任何真实关机）"
                     % (r.get("frames", 0), r.get("dur", 0)))
        else:
            self.say("· 开机：重放开机动画，随后回到固件实时画面")

    def play_pack_anim(self, name, loop):
        """回放包自带动画（anm_logo1=充电，anm_logo2=解锁），画面由包里 MKV 解出的帧驱动。"""
        if not self.ensure_backend():
            return
        try:
            r = ctrl("anim", name=name, loop=1 if loop else 0)
        except OSError as e:
            self.say("✗ 回放失败：%s" % e)
            return
        if r.get("ok"):
            self.say("· 回放 %s：%d 帧 %.2fs%s" % (name, r.get("frames", 0), r.get("dur", 0),
                                              "（循环，点『停止』或切界面可离开）" if loop else ""))
        else:
            self.say("✗ 回放失败：%s" % r.get("error"))

    def toggle_ecui(self):
        """进出固件的投屏界面（EasyConnect activity：中间黑屏，只保留上下状态栏）。
        进：后端往 tmp/ae5.ecgo 写令牌，shim 在 GUI 线程调 ActivityManager->startActivity("cfeasyconnect")；
        退：后端发一次 BACK 键，投屏 activity 自己退回仪表主界面。纯调用固件已有逻辑，不改固件。"""
        if not self.ensure_backend():
            return
        want = not getattr(self, "ecui_on", False)
        try:
            r = ctrl("ecact", on=1 if want else 0)
        except OSError as e:
            self.say("✗ 切换投屏界面失败：%s" % e)
            return
        if not r.get("ok"):
            self.say("✗ 切换投屏界面失败：%s" % r.get("error"))
            return
        self._set_ecui_ui(bool(r.get("ecact", want)))
        self.say("· 投屏界面：%s" % ("已进入（F2 / 再点『投屏界面』退出）" if self.ecui_on else "已退出，回到仪表"))

    def _set_ecui_ui(self, on):
        self.ecui_on = bool(on)
        try:
            self.btn_ecui.configure(text="投屏界面：开" if on else "投屏界面",
                                    bg="#2f855a" if on else "#2d3748")
        except Exception:
            pass

    def toggle_mock(self):
        if not self.ensure_backend():
            return
        self.mock_on = not getattr(self, "mock_on", False)
        if not self.mock_on:
            # 关掉模拟信号：先复位滑块（这时还可用，重绘干净），再置灰停用
            self._reset_speed_slider()
        self._set_mock_ui(self.mock_on)
        try:
            ctrl("mock", on=self.mock_on)
        except OSError as e:
            self.say("✗ mock 失败：%s" % e)
            self._set_mock_ui(False)
            return
        self.say("· 模拟车辆信号 %s（车速滑块%s）" % ("开启" if self.mock_on else "关闭",
                                                "已启用" if self.mock_on else "已停用，车速归零"))

    def _reset_speed_slider(self):
        """把滑块摆回 0 并同步绿色数值（静默，不回写后端）。"""
        self._spd_silent = True
        self.speed_var.set(0.0)
        try:
            self.speed_scale.configure(command="")
            self.speed_scale.set(0)
            self.speed_scale.configure(command=self.on_speed_slide)
            self.speed_scale.update_idletasks()
        except Exception:
            pass
        self._spd_silent = False
        self.speed_lbl.configure(text="0 km/h")

    def _set_mock_ui(self, on):
        self.mock_on = bool(on)
        self.btn_mock.configure(text="模拟信号：开" if on else "模拟信号：关",
                                bg="#2f855a" if on else "#2d3748")
        # 车速滑块并入「模拟信号」：只有模拟信号开着，滑块才生效（可拖、会下发车速）
        try:
            self.speed_scale.configure(state=("normal" if on else "disabled"),
                                       troughcolor=("#243244" if on else "#1b2230"))
            self.speed_lbl.configure(fg=("#7fd1a0" if on else "#5a6675"))
            self.speed_scale.update_idletasks()
        except Exception:
            pass

    def _mock_poll(self):
        while True:
            time.sleep(1.0)
            if not getattr(self, "mock_on", False):
                continue
            try:
                st = ctrl("status", timeout=3)
            except OSError:
                continue
            m = st.get("mock")
            if m:
                self.mock = m
            v = st.get("vehicle")
            if v:
                self.vehicle = v

    def _stop_reset(self, why, keep_canvas=False):
        self.running = False
        self.btn_run.configure(state=("disabled" if keep_canvas else
                                      ("normal" if self.installed_md5 else "disabled")))
        self.btn_stop.configure(state="disabled")
        self.hud.set("渲染帧率：—    状态：%s" % why)
        if not keep_canvas:
            self.canvas.create_text(FB_W // 2, FB_H // 2, text=why, fill="#4a5568",
                                    font=("Microsoft YaHei UI", 16), tags="hint")

    # ---------------- 绘制 ----------------
    def paint_loop(self):
        with self.latest_lock:
            data = self.latest
            seq = self.frame_seq
            w, h = self.fb_w, self.fb_h
        if data is not None and len(data) == w * h * 4 and getattr(self, "_last_seq", -1) != seq:
            self._last_seq = seq
            try:
                if (w, h) != getattr(self, "_canvas_size", (FB_W, FB_H)):
                    self._canvas_size = (w, h)
                    self.canvas.configure(width=w, height=h)
                    self.root.geometry("%dx%d+0+0" % (w + 82 + 250, h + 340))
                    self.img_item = None
                img = Image.frombuffer("RGB", (w, h), bytes(data), "raw", "BGRX", 0, 1)
                if self.photo is None or getattr(self, "_photo_size", None) != (w, h):
                    self._photo_size = (w, h)
                    self.photo = ImageTk.PhotoImage(img)
                    self.img_item = None
                else:
                    self.photo.paste(img)      # 复用同一个 Tk 图像，省掉每帧重新分配
                if self.img_item is None:
                    self.img_item = self.canvas.create_image(0, 0, anchor="nw", image=self.photo)
                else:
                    self.canvas.itemconfig(self.img_item, image=self.photo)
            except Exception:
                pass
        if self.running:
            extra = ""
            if self.mock_on and self.mock:
                extra = "    mock 电量 %s%% / 档位 %s（车速只走滑块）" % (
                    self.mock.get("batt"), self.mock.get("gear"))
            self.hud.set("渲染帧率：%.1f fps    显示：%d fps    分辨率：%d×%d    状态：运行中%s"
                         % (self.render_fps, self.preview_fps.get(), self.fb_w, self.fb_h, extra))
        interval = max(8, int(1000 / max(1, self.preview_fps.get())))
        self.root.after(interval, self.paint_loop)


if __name__ == "__main__":
    import sys
    root = tk.Tk()
    studio = Studio(root)
    if len(sys.argv) > 1 and os.path.isfile(sys.argv[1]):
        studio.load_firmware(sys.argv[1])
    if os.environ.get("AE5_AUTOSTART") == "1":
        root.after(1500, studio.start_run)
    root.mainloop()
