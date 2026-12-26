#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""AE5 后端服务（跑在 WSL 里，root）

前后端分离后的"后端底座"：固件 Qt 进程 + 假 fb + 帧流 + 按键/触摸注入 +
刷入 / 备份 / 恢复（救砖）/ mock 车辆信号。

两个端口：
  17890  视频流（二进制帧，沿用之前的协议；也接受 KEY/TAP 文本行）
  17891  控制面（一行一个 JSON 请求，回一行 JSON）

控制命令：
  {"cmd":"status"}
  {"cmd":"install","bin":"/mnt/d/xxx.BIN","name":"ws237"}
  {"cmd":"start"} / {"cmd":"stop"}
  {"cmd":"backup","name":"good1"}
  {"cmd":"restore","name":"good1"}
  {"cmd":"list_backups"}
  {"cmd":"key","code":17825831}
  {"cmd":"tap","x":226,"y":245}
  {"cmd":"mock","on":true,"profile":"ride"}
"""
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib

try:
    import ae5_mirror
except Exception as _mirror_import_err:      # 未部署模块时后端仍可正常工作
    ae5_mirror = None
    print('[mirror] import failed: %s' % _mirror_import_err, flush=True)

ROOT = '/root/ae5/root'
ROOT_NEXT = '/root/ae5/root_next'      # OTA：新固件先完整解包到这里，旧固件继续跑 OTA 界面
ROOT_PREV = '/root/ae5/root_prev'      # OTA：切换后待清理的旧根目录
# 模拟器自己的“仪表硬件身份”：放在固件 root 之外，刷任何固件都不会被清掉。
# 蓝牙和 WiFi 名称同源（ZEEHO-xxxxxx），BT/WiFi MAC 持久化，所有固件共用同一套身份。
IDENTITY_FILE = '/root/ae5/device_identity.json'
WORK = os.path.dirname(os.path.abspath(__file__))
APP = os.path.join(ROOT, 'tmp/sp/application')
QD = '/usr/bin/qemu-arm-static'
FB = os.path.join(ROOT, 'tmp', 'fb0.raw')
def _data_path(name):
    """找数据文件（bootanim.bin / boot_logo.raw）：/root/ae5/pack、固件根 tmp，
    以及可选的环境变量 AE5_DATA_DIR 指向的目录（放 Windows 端传过来的 boot_logo.raw 等）。"""
    dirs = ['/root/ae5/pack', '/root/ae5/root/tmp']
    extra = os.environ.get('AE5_DATA_DIR')
    if extra:
        dirs.append(extra)
    for d in dirs:
        p = os.path.join(d, name)
        if os.path.exists(p):
            return p
    return os.path.join('/root/ae5/pack', name)


# bootloader 阶段的厂商 splash（1024x600 BGRA 原始帧），由 Windows 端从 boot_logo.png 转换而来
BOOT_LOGO = _data_path('boot_logo.raw')
META = os.path.join(ROOT, 'tmp', 'fb.meta')
KEYF = os.path.join(ROOT, 'tmp', 'ae5.key')
KEYQF = os.path.join(ROOT, 'tmp', 'ae5.keyq')
TAPF = os.path.join(ROOT, 'tmp', 'ae5.tap')
CWF = os.path.join(ROOT, 'tmp', 'ae5.cw')
ECGOF = os.path.join(ROOT, 'tmp', 'ae5.ecgo')   # 强制进入投屏界面(EasyConnect activity)：写 go<序号>，shim 轮询到新序号就 startActivity("cfeasyconnect")
MCUF = os.path.join(ROOT, 'tmp', 'ae5.mcu')
MDF = os.path.join(ROOT, 'tmp', 'ae5.cfcp')
DASH_ACT_SO = os.path.join(APP, 'lib/activity/default/libdashclustoractivity.so')


def firmware_has_native_v299():
    """兼容旧调用/旧前端状态字段：模拟器不再按固件版本/内容区分数据注入。"""
    return False


_MD = {'seq': 0, 'gear': 1, 'speed': 0, 'mode': 0, 'turn_l': 0, 'turn_r': 0,
       'high': 0, 'low': 0, 'parked': 0, 'power': 0, 'soc': 80, 'volt': 768}
_MD_LOCK = threading.RLock()


def md_patch(**kw):
    """MiniDash 用：把模拟器车控状态写成 tmp/ae5.cfcp 给 shim 的假 CFCP 注入 RX 帧。"""
    with _MD_LOCK:
        _MD.update({k: int(v) for k, v in kw.items()})
        _MD['seq'] = (_MD['seq'] + 1) & 0x7fffffff
        try:
            buf = ['seq=%d\n' % _MD['seq'], 'gear=%d\n' % _MD['gear'],
                   'speed=%d\n' % _MD['speed'], 'mode=%d\n' % _MD['mode'],
                   'turn_l=%d\n' % _MD['turn_l'], 'turn_r=%d\n' % _MD['turn_r'],
                   'high=%d\n' % _MD['high'], 'low=%d\n' % _MD['low'],
                   'power=%d\n' % _MD['power'], 'soc=%d\n' % _MD['soc'],
                   'volt=%d\n' % _MD['volt']]
            tmp = MDF + '.tmp'
            with open(tmp, 'w') as f:
                f.write(''.join(buf))
            os.replace(tmp, MDF)
        except OSError:
            pass
BACKUP_DIR = '/root/ae5/backups'
FRAME_PORT = 17890
CTRL_PORT = 17891

MAGIC_FRAME = 0x41453546
MAGIC_HB = 0x41453548

ENV = {
    'LD_LIBRARY_PATH': '/application/lib:/application/lib/module/default:/application/lib/module:'
                       '/usr/local/lib:/usr/local/qt/lib:/lib',
    'LD_PRELOAD': 'libsegv.so libpropshack.so',
    'DASHPROP': '/dev/__properties__',
    'QT_PLUGIN_PATH': '/usr/local/qt/plugins',
    'QT_QPA_PLATFORM': 'linuxfb:mmSize=271x159',
    'QT_QPA_FONTDIR': '/application/fonts',
    'LATERC': '/usr/local/sdkinfo.rc',
    'LOG_DEFAULT_CFG': '/application/etc/log_service/log_default.cfg',
    'SP_CONFIG_MODEL_PLATFORM_CFG': 'cfmoto_8368_U_5_inch_cfg',
    'SP_CONFIG_GLB_GMNCFG_MODEL_UBOOT_CFG': 'gemini_evb_def_config',
    'SP_CONFIG_GLB_GMNCFG_MODEL_ECOS_CFG': 'sunplus/gemini_disc',
    'SP_CONFIG_GLB_GMNCFG_MODEL_KERNEL_CFG': 'cfmoto_8368_U_5_inch_eabihf_defconfig',
    'SP_CONFIG_GLB_GMNCFG_MODEL_SDK_CFG': 'gemini_servo_cfg',
    'SP_CONFIG_GLB_GMNCFG_MODEL_APP_CFG': 'sunplus/sunplus_demo',
    'SP_CONFIG_MODEL_SDK_PUBLISH_VERSION': '22.0.1.0.0.0.1.0',
    'SP_CONFIG_MODEL_SDK_BRANCH_NAME': '8368-U_MajorRelease_3.0',
    'SP_CONFIG_MODEL_CUSTOMER_VERSION': 'WS.2.37',
    'SP_CONFIG_MODEL_GEMINI_BUILD_TIME': '2026/08/11_15:27',
    'SP_CONFIG_MODEL_GEMINI_PROJECT_CODE': 'AE5I',
    'SDK_STEP1_START': 'init.svc.servicemanager;init.svc.resourcemanager;init.svc.deviceserver;',
    'HOME': '/root',
    'PATH': '/usr/sbin:/usr/bin:/sbin:/bin',
    'AE5_FB_SAMPLE_MS': '16',
    'AE5_FB_W': '1024',
    'AE5_FB_H': '600',
}


class State:
    def __init__(self):
        self.lock = threading.Lock()
        self.proc = None
        self.install_state = 'idle'     # idle|running|staged|swapping|ok|failed
        self.install_log = []
        self.install_pid = None
        self.ota_pending = None
        self.ota_pending_name = 'ota'
        self.mock_on = False
        self.mock = {'speed': 0, 'batt': 0, 'gear': 0, 'mode': 'idle'}
        self.vehicle = {'sidestand': 0, 'seat': 0}   # sidestand: 0=放下 1=收起；seat: 0=无人 1=有人
        # 喂给固件 MCUCOMModule 信号的数值（单位已按 UI 实测标定：
        #   odo/trip1 为 0.1km，trip1_e/instant_e 为 0.1Wh，avg_power 为 0.1Wh/km，
        #   range 为 1km，batt_all 为 1%（底部电量条与百分比都吃它）
        self.mcu = {
            'odo': 3940, 'trip1': 25, 'trip2': 0, 'range': 80,
            'speed': 0, 'battery': 80, 'gear': 0,
            'sidestand': 0, 'seat': 0, 'seat_ready': 0,
            'power100': 80, 'power_num': 80,
            'instant_e': 140, 'instant_e100': 350, 'avg_power': 270, 'avg_speed': 25,
            'trip1_e': 680, 'batt_all': 88,
            # 驾驶模式（MCUCOM_SIGNAL_DRIVING_MODE）：0=ECO 1=SPORT 2=STREET
            # 固件开机画面本身就是 ECO；默认给 0（ECO），这样开机后不会过几秒被信号触发
            # 自动切到别的挡位（要换挡由用户按 MODE+/MODE- 手动切）
            'drive_mode': 0, 'spd_unit': 0, 'temp_unit': 0,
        }
        self.boot_frames = []     # [(seq, zlib数据)] 开机动画帧（真实固件渲染，缓存供回放）
        self.boot_at = 0.0
        self.start_time = 0.0     # 本次固件启动的时刻（开机动画按它算时间轴）
        self.bootanim = None      # (w, h, [zlib帧], fps) 来自当前包的 anm_logo 分区
        # 开机动画播完后「最后一帧停多久」再切实时画面（秒）。0 = 立刻切。
        # 真机上系统起得慢，logo 会一直停在屏上；这里固件 2s 就绪，留一点停留才像真机。
        self.boot_hold = 0.0
        self.po_anim = None       # (w, h, [zlib帧], fps) 固件自带的关机动画 shutdown.h264
        self.power_off = False    # True = 屏已按固件关机动画收屏，不再推实时画面
        self.po_t0 = 0.0          # 关机动画起播时刻
        self.play = None          # {'anim': (w,h,frames,fps), 't0': 时刻, 'loop': bool, 'name': str} 按需回放
        self.last_pack = ''       # 最近一次刷入的包（重解开机动画用）
        # 灯光开关（模拟车把开关）：左右转向/双闪走闪光器节拍，远光是稳态
        self.lamp = {'left': 0, 'right': 0, 'hazard': 0, 'high': 0}
        self.lamp_phase = 0       # 闪光器当前相位 0=灭 1=亮
        self.lamp_hz = 1.4        # 闪光频率（次/秒，实车约 85 次/分）
        # 转向灯自动回位（仿实车 TIM 逻辑）：打灯后累计行驶距离，满 m 米开始计时，
        # 再过 hold 秒自动关灯。hazard（双闪）不自动关。
        self.turn = {'m': 200.0, 'hold': 5.0, 'dist': 0.0, 'armed': 0,
                     'auto': 0, 'last': ''}
        self.mcu_frames = {}      # name -> bytes（原始 MCU 帧，给 rx_*_handle 用）
        self.mcu_calls = []       # [(sym, a, b)] 任意两参调用，写进 call: 行
        self.raw_lines = []       # 原样写进 ae5.mcu 的自定义行（invokei:/themem: 等调试口）
        self.spel = 0.0           # 右侧能量条数值（单位 W；0 = 虚线），写进 ele: 行
        self.pwr_on = False       # 功率模拟开关（关 = 按车速自动算）
        self.ele_on = True        # 实车链路：顶替固件的瞬时电耗数字，绘制全由固件跑
        self.ele_e = 0.0          # 兼容字段（旧的 e-30000 口径），现不再使用
        self.pwr_w = 0            # 手动功率，单位 W（-3000 ~ 50000）
        self.frames = 0
        self.fps = 0.0
        self.last_error = ''
        self.backups = []
        self.env_rebuilding = False   # True 时后台循环不许往 ROOT 写文件（刷机/OTA 正在删除或替换根目录）


ST = State()


# ---------------- mock 车辆信号 ----------------
def mock_loop():
    t0 = time.time()
    while True:
        time.sleep(0.2)
        if not ST.mock_on:
            continue
        t = time.time() - t0
        import math
        # 车速只由 GUI 的模拟时速滑块提供，mock 不再碰 speed
        batt = int(60 + 15 * math.sin(t / 7.0))
        gear = 1 + int((t / 5) % 3)
        ST.mock = {'batt': batt, 'gear': gear, 'mode': 'ride',
                   'speed': int(ST.mcu.get('speed', 0))}
        write_mcu(battery=batt, batt_all=batt, gear=gear)


def lamp_loop():
    """转向灯 / 双闪闪光器。

    实车的转向灯不是「MCU 给一个常亮信号」，而是闪光器按 ~85 次/分 把灯信号
    反复置 1/置 0，仪表只是跟着画。之前模拟器把 turn_l/turn_r 一置 1 就不动，
    屏上转向箭头就长亮了 —— 这里补上节拍：只要开关在开，就按 lamp_hz 翻转。
    双闪 = 左右同时按同一节拍闪。远光是稳态，不参与节拍。
    """
    last = None
    side = None          # 当前打的是哪一侧（左右单边才算，双闪不算）
    t_last = time.time()
    dist = 0.0           # 本次打灯以来行驶的米数
    t_arm = 0.0          # 满距离门槛、开始计时的时刻（0=还没到门槛）
    while True:
        time.sleep(0.05)
        now = time.time()
        dt = now - t_last
        t_last = now
        if dt < 0 or dt > 1.0:
            dt = 0.0
        L = ST.lamp
        T = ST.turn
        cur = 'left' if L.get('left') else ('right' if L.get('right') else None)
        if cur != side:
            # 换边或关灯 → 里程/计时全部重新开始
            side = cur
            dist = 0.0
            t_arm = 0.0
            T['armed'] = 0
            T['dist'] = 0.0
            if not cur:
                T['last'] = T['last'] if T.get('last') else ''
        if side and not L.get('hazard'):
            # 实车 TIM：按当前车速把里程积起来（speed 单位 0.1km/h → m/s 除以 36）
            spd = float(ST.mcu.get('speed', 0) or 0)
            dist += (spd / 36.0) * dt
            T['dist'] = round(dist, 1)
            if not t_arm and dist >= float(T.get('m', 200.0)):
                t_arm = now
                T['armed'] = 1
            elif t_arm and (now - t_arm) >= float(T.get('hold', 5.0)):
                # 到达「距离 + 计时」条件 → 自动回位（关掉这一侧的转向灯）
                L[side] = 0
                T['auto'] = int(T.get('auto', 0)) + 1
                T['last'] = '%s %.0fm+%.1fs' % ('左' if side == 'left' else '右',
                                                dist, now - t_arm)
                side = None
                dist = 0.0
                t_arm = 0.0
                T['armed'] = 0
                T['dist'] = 0.0
        on = bool(L.get('hazard') or L.get('left') or L.get('right'))
        if not on:
            vals = (0, 0)
        else:
            # 半周期翻转
            period = 1.0 / max(0.2, float(ST.lamp_hz))
            ST.lamp_phase = 1 if (time.time() % period) < (period / 2.0) else 0
            ph = ST.lamp_phase
            vals = (1 if (ph and (L.get('left') or L.get('hazard'))) else 0,
                    1 if (ph and (L.get('right') or L.get('hazard'))) else 0)
        if vals != last:
            last = vals
            try:
                write_mcu(turn_l=vals[0], turn_r=vals[1])
            except Exception:
                pass
            try:
                md_patch(turn_l=vals[0], turn_r=vals[1])
            except Exception:
                pass


def dist_loop():
    """MCU 的里程累加：按车速对时间积分，写回 odo / trip1 / trip1_e（单位 0.1km、0.1Wh）。
    实车里程表就是这么来的——仪表只显示 MCU 给的累计值，自己不做积分。"""
    last = time.time()
    acc_o = acc_t = acc_e = 0.0
    while True:
        time.sleep(0.25)
        now = time.time()
        dt = now - last
        last = now
        if dt <= 0 or dt > 3:
            continue
        try:
            # 不能只看 ST.proc：GUI 复用已在运行的后端时，固件是本进程之前那个
            # 后端启动的，ST.proc 为 None，但固件确实在跑（里程还得积）。
            if not fw_running():
                continue
        except Exception:
            continue
        spd = float(ST.mcu.get('speed', 0))          # 0.1 km/h
        if spd <= 0:
            acc_e = 0.0
            continue
        d = spd * dt / 3600.0                        # 0.1km 增量
        acc_o += d
        acc_t += d
        # 单次电耗按「平均电耗 × 里程」走：avg_power 单位 0.1Wh/km，d 单位 0.1km
        acc_e += float(ST.mcu.get('avg_power', 270)) * d / 10.0
        upd = {}
        if acc_o >= 1.0:
            n = int(acc_o); acc_o -= n
            upd['odo'] = int(ST.mcu.get('odo', 0)) + n
        if acc_t >= 1.0:
            n = int(acc_t); acc_t -= n
            upd['trip1'] = int(ST.mcu.get('trip1', 0)) + n
        if acc_e >= 1.0:
            n = int(acc_e); acc_e -= n
            upd['trip1_e'] = int(ST.mcu.get('trip1_e', 0)) + n
        if upd:
            write_mcu(**upd)


def watts_to_units(w):
    """功率（W）→ 瞬时电耗数字：两者现在同值，直接传瓦数。

    固件链路（全部由固件自己跑，我们只提供它本该从计量模块拿到的那个数）：
      shim 顶替 DrawSportMode::updateEleConsumption(double)
        → 写成员 QString（表上的瞬时电耗数字）
        → slot_EleConsumption 定时把那串数字读回 ×10
        → drawInsEleConsumption(v) 画曲线，v = 10 × 瓦数
    原厂口径下 5000 W 就把这条画到顶、-2000 W 到底，滑块更大的区间留给别的固件。
    """
    return float(w)


def bar_loop():
    """右侧「峰值能量条」：由模拟车速换算出瞬时功率/动能回收，走 spel 通道。

    固件自己算出来的瞬时电耗在这台模拟器上恒为 -2xxxxx（贴着底部），原因是
    它要的原始 instant_e 编码我们喂不进去。所以这里把绘制入口的输入换成模拟
    值（图仍然由固件自己的 drawInsEleConsumption 画）：
      0        = 虚线（无功率输出）
      正值     = 功率输出 → 条往上
      负值     = 动能回收 → 条压到虚线下方
    实测量程：+1000 ≈ 上抬 13px，+5000 左右到顶；-1000 ≈ 下压 33px，
    -2000 左右到底。
    """
    prev = 0.0
    val = 0.0
    last = time.time()
    while True:
        time.sleep(0.2)
        now = time.time()
        dt = now - last
        last = now
        if dt <= 0:
            continue
        try:
            if not fw_running():
                continue
        except Exception:
            continue
        v = float(ST.mcu.get('speed', 0)) / 10.0      # km/h
        acc = (v - prev) / dt                          # km/h/s
        prev = v
        if ST.pwr_on:
            # 手动功率模拟：滑块（W）直接决定能量条，不做平滑（跟手）
            val = watts_to_units(ST.pwr_w)
        else:
            if v < 0.5 and acc > -1.5:
                tgt = 0.0                              # 停车：回虚线
            elif acc < -1.5:
                tgt = -min(1800.0, 400.0 + abs(acc) * 220.0)   # 减速 → 动能回收
            else:
                tgt = min(5200.0, v * v / 5.0)         # 功率输出随车速上升
            if tgt < 0 and val > 200:
                val = tgt                              # 收油/刹车：立刻进回收段
            else:
                val += (tgt - val) * 0.35              # 其余同向平滑，别让条抖
        if abs(val) < 2:
            val = 0.0
        if abs(val - ST.spel) >= 2:
            ST.spel = round(val, 1)
            write_mcu()


_MCU_LOCK = threading.RLock()

def write_mcu(**kw):
    """写 tmp/ae5.mcu：shim 轮询后把值 emit 成 MCUCOMModule 的信号。

    多线程调用（dist_loop 4Hz、mock_loop 5Hz、控制面）必须串行，否则会出现
    「A 线程 copy 了旧快照 → B 线程写入新值 → A 线程把旧快照写回」的丢更新，
    表现就是刚设定的车速隔一会儿自己变回 0。
    """
    with _MCU_LOCK:
        _write_mcu_locked(kw)


def _write_mcu_locked(kw):
    cur = dict(ST.mcu)
    cur.update({k: int(v) for k, v in kw.items()})
    ST.mcu = cur
    if ST.env_rebuilding:
        # 刷机流程正在 rm -rf / 替换 ROOT，后台 mock/里程循环不能往里重建 tmp/ae5.mcu，
        # 否则 rm -rf 会报「Directory not empty」把刷机打断。
        return
    try:
        os.makedirs(os.path.dirname(MCUF), exist_ok=True)
        # 原子写：先写临时文件再 rename。shim 每 100ms 读一次，
        # 直接覆盖写会被读到「写了一半」的内容（speed 被截成 3、30 等），
        # 表现就是仪表上的时速数字乱跳、在 0 和终值之间闪。
        buf = []
        for ln in ST.raw_lines:
            buf.append(ln.rstrip('\n') + '\n')
        for k, v in cur.items():
            # 车速不走 MCUCOM_SIGNAL_WHEEL_SPD：反复调那个槽会让仪表中间的大数字
            # 在「设定值 / 0」之间翻转。改走 fspd:，由 shim 钩 vehicle_info1 getter，
            # 让固件自己 1Hz 的刷新路径（update_speed_data + refresh_speed）画出来。
            if k == 'speed':
                continue
            buf.append('%s=%d\n' % (k, v))
        # 校准：这个包的刷新路径会少画 1 km/h（实测 fspd 310 → 表显 30，
        # 1620 → 161），所以非零车速补 10（0.1km/h）；车速 0 直接给 0，
        # 否则 10 会被画成 1。
        _s = int(cur.get('speed', 0))
        buf.append('fspd:%d\n' % ((_s + 10) if _s > 0 else 0))
        for k, b in ST.mcu_frames.items():
            buf.append('f:%s=%s\n' % (k, b.hex()))
        for sym, a, b in ST.mcu_calls:
            buf.append('call:%s=%d,%d\n' % (sym, a, b))
        buf.append('spel:0\n')            # 绘制层覆盖保持关闭，只走实车链路
        if ST.ele_on:
            # 实车链路：只给「瞬时电耗数字」，后面的解码/文案/画条全在固件里
            buf.append('ele:%d\n' % int(round(ST.spel)))
        tmp = MCUF + '.new'
        with open(tmp, 'w') as f:
            f.write(''.join(buf))
        os.replace(tmp, MCUF)
    except OSError:
        pass


def set_mcu_frame(key, hexstr):
    try:
        ST.mcu_frames[key] = bytes.fromhex(hexstr)
    except ValueError:
        return {'ok': False, 'error': 'bad hex'}
    write_mcu()
    return {'ok': True, 'frames': {k: v.hex() for k, v in ST.mcu_frames.items()}}


# ---------------- 模拟器底层：固定 WiFi / 蓝牙硬件身份 ----------------
def _mac_bytes(s):
    """解析 aa:bb:cc:dd:ee:ff / aa-bb-... → 6 字节；非法返回 None。"""
    parts = str(s or '').strip().lower().replace('-', ':').split(':')
    if len(parts) != 6:
        return None
    try:
        b = [int(x, 16) for x in parts]
    except ValueError:
        return None
    if any(x < 0 or x > 255 for x in b):
        return None
    return bytes(b)


def _mac_str(b):
    return ':'.join('%02x' % x for x in b)


def _identity_suffix(ident):
    """名称里的 6 位十六进制后缀；名称和两个 MAC 的末 3 字节永远保持一致。"""
    m = re.search(r'^ZEEHO-([0-9a-fA-F]{6})$', str(ident.get('name', '')))
    if m:
        return bytes.fromhex(m.group(1).lower())
    for k in ('bt_mac', 'wifi_mac'):
        b = _mac_bytes(ident.get(k))
        if b:
            return b[3:6]
    return None


def _new_device_identity():
    """第一次生成身份：随机生成一个独立身份（名称 ZEEHO-xxxxxx，BT/WiFi 同名）。
    不读固件日志，避免新安装的模拟器都继承镜像里同一个旧名字。"""
    suffix = os.urandom(3)
    while suffix in (b'\x00\x00\x00', b'\xff\xff\xff'):
        suffix = os.urandom(3)
    bt = bytes((0x02, 0xae, 0x50)) + suffix      # 本地管理、单播地址
    wifi = bytes((0x02, 0xae, 0x51)) + suffix    # 末 3 字节与 BT 相同 → 名称一致
    return {'version': 1, 'name': 'ZEEHO-' + suffix.hex(),
            'bt_mac': _mac_str(bt), 'wifi_mac': _mac_str(wifi)}


def ensure_device_identity():
    """读取或创建持久身份文件。文件在 /root/ae5/ 下，不属于任何固件 root，
    刷固件（install / OTA）都不会删除它；每台模拟器各有一份独立身份。"""
    loaded = None
    ident = None
    try:
        with open(IDENTITY_FILE, 'r') as f:
            loaded = json.load(f)
            ident = loaded
    except (OSError, ValueError):
        ident = None
    if not isinstance(ident, dict):
        ident = _new_device_identity()
    suffix = _identity_suffix(ident)
    if suffix is None:
        suffix = _new_device_identity()['name'].split('-', 1)[1]
        suffix = bytes.fromhex(suffix)
    # 如果只改了名称或某个 MAC，统一把两个 MAC 的末 3 字节对齐到名称后缀
    bt = _mac_bytes(ident.get('bt_mac'))
    wifi = _mac_bytes(ident.get('wifi_mac'))
    bt_prefix = bt[0:3] if bt and bt[0:3] not in (b'\x00\x00\x00', b'\xff\xff\xff') else bytes((0x02, 0xae, 0x50))
    wifi_prefix = wifi[0:3] if wifi and wifi[0:3] not in (b'\x00\x00\x00', b'\xff\xff\xff') else bytes((0x02, 0xae, 0x51))
    out = {
        'version': 1,
        'name': 'ZEEHO-' + suffix.hex(),
        'bt_mac': _mac_str(bt_prefix + suffix),
        'wifi_mac': _mac_str(wifi_prefix + suffix),
    }
    try:
        os.makedirs(os.path.dirname(IDENTITY_FILE), exist_ok=True)
        if not isinstance(loaded, dict) or out != loaded:
            tmp = IDENTITY_FILE + '.new'
            with open(tmp, 'w') as f:
                json.dump(out, f, ensure_ascii=False, indent=2)
            os.replace(tmp, IDENTITY_FILE)
    except OSError as e:
        print('[radio] save identity failed: %s' % e, flush=True)
    return out


def _write_sysfs_text(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + '.new'
    with open(tmp, 'w') as f:
        f.write(text)
    os.replace(tmp, path)


def write_radio_sysfs(ident):
    """把模拟器身份落到 guest 看到的 /sys/class/...（chroot 里 /sys 是普通目录）。
    固件（MiniDash / 原厂系）都从这两个地址取 BT/WiFi 名称；
    它们每次启动由 prepare_env 重写，固件刷机重建 root 后也会自动补回。"""
    base = os.path.join(ROOT, 'sys', 'class')
    bt = os.path.join(base, 'bluetooth', 'hci0')
    wl = os.path.join(base, 'net', 'wlan0')
    _write_sysfs_text(os.path.join(bt, 'address'), ident['bt_mac'] + '\n')
    _write_sysfs_text(os.path.join(bt, 'name'), 'hci0\n')
    _write_sysfs_text(os.path.join(wl, 'address'), ident['wifi_mac'] + '\n')
    _write_sysfs_text(os.path.join(wl, 'operstate'), 'up\n')
    _write_sysfs_text(os.path.join(wl, 'type'), '1\n')
    _write_sysfs_text(os.path.join(wl, 'addr_len'), '6\n')


def _ip_run(args, timeout=5):
    ipbin = shutil.which('ip') or '/usr/sbin/ip'
    try:
        r = subprocess.run([ipbin] + list(args), capture_output=True, text=True, timeout=timeout)
        return r.returncode, (r.stdout or ''), (r.stderr or '')
    except Exception as e:
        return 127, '', str(e)


def ensure_virtual_wlan0(ident):
    """在 WSL 网络命名空间里准备虚拟 wlan0 + 192.168.0.1/24。
    固件的 CarPlay/CarLink 服务会 bind 192.168.0.1:57209/17000；
    没有这个地址时就会每秒报 listen 192.168.0.1:57209 failed errno=99。
    如果之后用户直通了真实 USB 网卡并出现 wlan0，则保留真实接口，只补 IP。"""
    rc, out, err = _ip_run(['-o', 'link', 'show', 'dev', 'wlan0'])
    if rc != 0:
        rc, out, err = _ip_run(['link', 'add', 'wlan0', 'type', 'dummy'])
        if rc != 0:
            print('[radio] create wlan0 dummy failed: %s' % (err.strip() or out.strip()), flush=True)
            return False
    _, dout, _ = _ip_run(['-d', 'link', 'show', 'dev', 'wlan0'])
    is_dummy = ('dummy' in (dout or ''))
    if is_dummy:
        # 让虚拟网卡 MAC 与 /sys/class/net/wlan0/address 完全一致
        cur = ''
        try:
            with open('/sys/class/net/wlan0/address') as f:
                cur = f.read().strip().lower()
        except OSError:
            pass
        if cur != ident['wifi_mac']:
            _ip_run(['link', 'set', 'dev', 'wlan0', 'down'])
            _ip_run(['link', 'set', 'dev', 'wlan0', 'address', ident['wifi_mac']])
    _ip_run(['addr', 'replace', '192.168.0.1/24', 'dev', 'wlan0'])
    _ip_run(['link', 'set', 'dev', 'wlan0', 'up'])
    return True


def radio_status():
    try:
        ident = ensure_device_identity()
    except Exception as e:
        return {'ok': False, 'error': str(e)}
    return {'ok': True, 'name': ident['name'], 'bt_mac': ident['bt_mac'],
            'wifi_mac': ident['wifi_mac'], 'wifi_iface': 'wlan0',
            'wifi_ip': '192.168.0.1/24', 'bt_iface': 'hci0'}


# ---------------- 固件进程 ----------------
def prepare_env():
    os.makedirs(os.path.join(ROOT, 'dev'), exist_ok=True)
    os.makedirs(os.path.join(ROOT, 'tmp'), exist_ok=True)
    # 真机的 /media/flash/userdata 是系统自带的固定目录（里面有什么由固件自己维护）。
    # 模拟器同样只保证目录存在，绝不代固件写任何状态文件（例如 2.37 的 .zeehomb-raw-speed）。
    os.makedirs(os.path.join(ROOT, 'tmp/sp/media/flash/userdata'), exist_ok=True)
    # 模拟器底层固定 BT/WiFi 身份：每次固件启动前落到 guest 的 /sys 和 WSL 的虚拟 wlan0。
    try:
        _ident = ensure_device_identity()
        write_radio_sysfs(_ident)
        ensure_virtual_wlan0(_ident)
        print('[radio] name=%s bt_mac=%s wifi_mac=%s wlan0=192.168.0.1/24' % (
            _ident['name'], _ident['bt_mac'], _ident['wifi_mac']), flush=True)
    except Exception as e:
        print('[radio] prepare failed: %s' % e, flush=True)
    fbdev = os.path.join(ROOT, 'dev', 'fb0')
    if not os.path.exists(fbdev):
        open(fbdev, 'w').close()
    mid = os.path.join(ROOT, 'etc', 'machine-id')
    if not os.path.exists(mid) or os.path.getsize(mid) == 0:
        with open(mid, 'w') as f:
            f.write('0e2196983426bef35d773705cbd5b883\n')
    dst = os.path.join(ROOT, 'usr/bin/qemu-arm-static')
    try:
        if not os.path.exists(dst) or os.path.getsize(dst) != os.path.getsize(QD):
            tmp = dst + '.new'
            shutil.copyfile(QD, tmp)
            os.chmod(tmp, 0o755)
            os.replace(tmp, dst)
        os.chmod(dst, 0o755)
    except OSError:
        pass


def _launcher_is_minidash():
    """当前包的 Launcher 是否 MiniDash（非 Qt 自制固件）。"""
    lp = os.path.join(ROOT, 'tmp/sp/application/bin/Launcher')
    try:
        with open(lp, 'rb') as f:
            b = f.read(8 * 1024 * 1024)
        return b'MiniDash' in b
    except OSError:
        return False


def pack_overlay_preload():
    """读当前装进 ROOT 的包里 init.rc 的 `service Launcher` 块，取出它自己设置的
    LD_PRELOAD（厂商叠加层 .so，例如 WS.2.36 的 libae5projection.so、WS.2.37 的
    libae5settings.so）。真机是 init 起服务时注入的，我们直接起进程要自己补。"""
    try:
        with open(os.path.join(ROOT, 'init.rc'), 'r', errors='replace') as f:
            lines = f.read().splitlines()
    except OSError:
        return ''
    inside = False
    for line in lines:
        s = line.strip()
        if s.startswith('service '):
            parts = s.split()
            inside = len(parts) > 1 and parts[1] == 'Launcher'
            continue
        if inside and s.startswith('setenv LD_PRELOAD'):
            parts = s.split(None, 2)
            return parts[2].strip() if len(parts) > 2 else ''
    return ''


def dump_pack_overlay():
    """把当前包装的叠加层信息写进 props.log，方便对照。"""
    ovl = pack_overlay_preload()
    try:
        with open(os.path.join(ROOT, 'tmp', 'pack.overlay'), 'w') as f:
            f.write(ovl + '\n')
    except OSError:
        pass
    return ovl




BOOTANIM = _data_path('bootanim.bin')


def _load_bootanim(path=None):
    """读当前固件包自带的开机动画：<count,w,h[,fps*100]> + 每帧 zlib(BGRA)。

    默认优先读固件根下 tmp/bootanim.bin（install 时现解出来的那支），
    找不到才退回旧的数据目录副本，避免读到历史遗留的旧解码结果。
    """
    cands = [path] if path else [os.path.join(ROOT, 'tmp', 'bootanim.bin'),
                                 _data_path('bootanim.bin')]
    blob = None
    for p in cands:
        try:
            with open(p, 'rb') as f:
                blob = f.read()
            break
        except OSError:
            continue
    if blob is None:
        return None
    try:
        if len(blob) < 12:
            return None
        cnt, w, h = struct.unpack('<III', blob[:12])
        off = 12
        fps = 0.0
        if len(blob) >= 16:
            (cand,) = struct.unpack('<I', blob[12:16])
            if 100 <= cand <= 6000:          # 新版头：fps*100
                fps = cand / 100.0
                off = 16
        frames = []
        for _ in range(cnt):
            (n,) = struct.unpack('<I', blob[off:off + 4])
            off += 4
            frames.append(blob[off:off + n])
            off += n
        if fps <= 0:
            fps = 30.0
        return (w, h, frames, fps)
    except Exception:
        return None

# ---------------- 开机动画：包里 anm_logo 分区（H.264/MKV）→ BGRA 帧 ----------------
PART_TABLE = 0xE80
PART_ENTRY = 0x80
BOOT_DIR = os.path.join(ROOT, 'tmp', 'boot')
BOOTANIM_FILE = os.path.join(ROOT, 'tmp', 'bootanim.bin')
LASTPACK_FILE = os.path.join(ROOT, 'tmp', 'last_pack.txt')


def _pack_parts(pack):
    """读 GEMINI 包 0xE80 起的分区表：[(name, off, size)]。"""
    parts = []
    with open(pack, 'rb') as f:
        f.seek(PART_TABLE)
        blob = f.read(PART_ENTRY * 24)
    for i in range(24):
        e = blob[i * PART_ENTRY:(i + 1) * PART_ENTRY]
        if len(e) < PART_ENTRY:
            break
        name = e[0:0x20].split(b'\x00')[0].decode('latin1', 'replace').strip()
        if not name:
            break
        off, size = struct.unpack('<2I', e[0x44:0x4C])
        if off and size:
            parts.append((name, off, size))
    return parts


def _read_part(pack, off, size):
    with open(pack, 'rb') as f:
        f.seek(off)
        return f.read(size)


def _probe_mkv(mkv):
    """ffprobe 拿分辨率与帧率；失败就退回 1024x600@60。"""
    w, h, fps = 1024, 600, 60.0
    try:
        r = subprocess.run(['ffprobe', '-v', 'error', '-select_streams', 'v:0',
                            '-show_entries', 'stream=width,height,r_frame_rate',
                            '-of', 'default=nw=1:nk=1', mkv],
                           capture_output=True, text=True, timeout=30)
        lines = [x.strip() for x in (r.stdout or '').split('\n') if x.strip()]
        if len(lines) >= 2:
            if lines[0].isdigit():
                w = int(lines[0])
            if lines[1].isdigit():
                h = int(lines[1])
        if len(lines) >= 3 and '/' in lines[2]:
            a, b = lines[2].split('/', 1)
            if int(b or 1) and int(a) and 1 <= int(a) / int(b) <= 240:
                fps = int(a) / float(b)
    except Exception:
        pass
    return w, h, fps


def _decode_mkv(mkv, out):
    w, h, fps = _probe_mkv(mkv)
    tmp = out + '.raw'
    cmd = ['ffmpeg', '-y', '-v', 'error', '-i', mkv, '-f', 'rawvideo',
           '-pix_fmt', 'bgra', '-s', '%dx%d' % (w, h), tmp]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    except (OSError, subprocess.SubprocessError) as e:
        return {'ok': False, 'error': 'ffmpeg: %s' % e}
    if r.returncode != 0:
        return {'ok': False, 'error': 'ffmpeg rc=%d %s' % (r.returncode, (r.stderr or '')[-300:])}
    fsz = w * h * 4
    try:
        raw = open(tmp, 'rb').read()
    finally:
        try:
            os.unlink(tmp)
        except OSError:
            pass
    n = len(raw) // fsz
    if n <= 0:
        return {'ok': False, 'error': 'no frames decoded'}
    frames = [zlib.compress(raw[i * fsz:(i + 1) * fsz], 1) for i in range(n)]
    with open(out, 'wb') as f:
        f.write(struct.pack('<III', n, w, h))
        f.write(struct.pack('<I', int(fps * 100)))
        for fr in frames:
            f.write(struct.pack('<I', len(fr)))
            f.write(fr)
    return {'ok': True, 'frames': n, 'w': w, 'h': h, 'fps': round(fps, 2),
            'bytes': os.path.getsize(out), 'mkv': os.path.getsize(mkv)}


POWEROFF_SRC = os.path.join(ROOT, 'tmp/sp/usr/local/share/shutdown.h264')
POWEROFF_FILE = os.path.join(ROOT, 'tmp/poweroff.bin')


def _load_poweroff():
    """读固件自带的关机动画（同一套 <cnt,w,h,fps*100> + zlib(BGRA) 格式）。"""
    return _load_bootanim(POWEROFF_FILE)


def build_poweroff_anim(force=False):
    """把固件资产 shutdown.h264 解成 BGRA 帧序列（像素全部来自固件自身，不绘制不插帧）。"""
    if not force:
        a = _load_poweroff()
        if a:
            return {'ok': True, 'cached': True, 'frames': len(a[2]), 'w': a[0], 'h': a[1],
                    'fps': round(a[3], 2)}
    if not os.path.exists(POWEROFF_SRC):
        return {'ok': False, 'error': 'no %s' % POWEROFF_SRC}
    r = _decode_mkv(POWEROFF_SRC, POWEROFF_FILE)
    r['cached'] = False
    return r


def build_bootanim(pack, quick=False):
    """把包里 anm_logo 分区的 MKV 解成 BGRA 帧序列。

    像素全部来自包自带资产，由解码器还原，不做任何绘制或插帧。
    quick=True 只解开机那一支（启动前调用，抢时间），另两支按需再解。
    """
    if not pack or not os.path.exists(pack):
        return {'ok': False, 'error': 'no pack'}
    try:
        parts = _pack_parts(pack)
    except OSError as e:
        return {'ok': False, 'error': 'read pack: %s' % e}
    os.makedirs(BOOT_DIR, exist_ok=True)
    saved = {}
    for name, off, size in parts:
        if not name.startswith(('anm_logo', 'isp_logo', 'pat_logo')):
            continue
        if quick and name in ('isp_logo', 'pat_logo'):
            continue
        blob = _read_part(pack, off, size)
        # 原始分区段存 .part，别占用 <name>.bin（那是解码后的帧序列）
        with open(os.path.join(BOOT_DIR, name + '.part'), 'wb') as f:
            f.write(blob)
        saved[name] = size
        j = blob.find(b'\x1a\x45\xdf\xa3')
        if j >= 0:
            with open(os.path.join(BOOT_DIR, name + '.mkv'), 'wb') as f:
                f.write(blob[j:])
    mkv = os.path.join(BOOT_DIR, 'anm_logo.mkv')
    if not os.path.exists(mkv):
        return {'ok': False, 'error': 'pack has no anm_logo', 'parts': saved}
    res = _decode_mkv(mkv, BOOTANIM_FILE)
    res['parts'] = saved
    # 另外两支：anm_logo1=充电动画，anm_logo2=密码解锁动画，一并解成可回放帧
    extra = {}
    if not quick:
        for nm in ('anm_logo1', 'anm_logo2'):
            m = os.path.join(BOOT_DIR, nm + '.mkv')
            if os.path.exists(m):
                r2 = _decode_mkv(m, os.path.join(BOOT_DIR, nm + '.bin'))
                extra[nm] = ('%d帧 %dx%d %.1ffps' % (r2['frames'], r2['w'], r2['h'], r2['fps'])
                             if r2.get('ok') else r2.get('error'))
    res['extra'] = extra
    res['quick'] = bool(quick)
    print('[bootanim] %s' % res, flush=True)
    return res


def _save_last_pack(pack):
    """记住最近刷入的包：后端/机器重启后，启动时还要按它重新解开机动画。"""
    ST.last_pack = pack
    try:
        os.makedirs(os.path.join(ROOT, 'tmp'), exist_ok=True)
        with open(LASTPACK_FILE, 'w') as f:
            f.write(pack + '\n')
    except OSError:
        pass


def _load_last_pack():
    if ST.last_pack:
        return ST.last_pack
    for p in (LASTPACK_FILE, '/root/ae5/pack/last_pack.txt'):
        try:
            with open(p) as f:
                v = f.read().strip()
            if v:
                ST.last_pack = v
                return v
        except OSError:
            continue
    return ''


def load_pack_bootanim(quick=True):
    """启动固件前调用：每次都按“当前装的这个包”现场重解开机动画。

    返回 (ok, info) —— 成功用新解的，失败就退回已有缓存，绝不让启动失败。
    """
    pack = _load_last_pack()
    t0 = time.time()
    info = ''
    ok = False
    if pack and os.path.exists(pack):
        try:
            r = build_bootanim(pack, quick=quick)
            ok = bool(r.get('ok'))
            info = ('%d 帧 %dx%d %.1ffps' % (r['frames'], r['w'], r['h'], r['fps'])
                    if ok else str(r.get('error')))
        except Exception as e:      # noqa
            info = 'decode exception: %s' % e
    else:
        info = 'no pack recorded'
    ST.bootanim = _load_bootanim()
    msg = '[start] 按包重解开机动画 %s（%.2fs）→ %s' % (
        os.path.basename(pack) if pack else '-', time.time() - t0,
        info if ok else ('失败(%s)，用缓存 %s' % (info, '有' if ST.bootanim else '无')))
    print(msg, flush=True)
    try:
        ST.install_log.append(msg)
    except Exception:
        pass
    return ok, info


def _capture_boot_frames(seconds=6.0):
    """启动后采样固件自己渲染的开机画面，缓存起来供客户端回放。"""
    t0 = time.time()
    prev = None
    frames = []
    while time.time() - t0 < seconds:
        try:
            st = os.stat(FB)
        except OSError:
            time.sleep(0.02)
            continue
        key = (st.st_mtime_ns, st.st_size)
        if key != prev:
            prev = key
            try:
                with open(FB, 'rb') as f:
                    d = f.read()
            except OSError:
                d = b''
            if len(d) == 1024 * 600 * 4:
                frames.append((len(frames) + 1, zlib.compress(d, 6)))
        time.sleep(0.015)
    with ST.lock:
        ST.boot_frames = frames[:40]
        ST.boot_at = time.time()
    print('[boot] frames cached: %d' % len(frames), flush=True)

def start_firmware():
    prepare_env()
    # 启动固件 = 亮屏：清掉上一次「关机（固件动画）收屏」留下的状态。
    # 之前这里没重置：点过『关机（固件动画）』(ST.power_off=True) 之后再点②启动/或重新刷包，
    # serve_frames 仍然走 power_off 分支，只推关机动画最后一帧（全黑）→ 前端就是一片黑，
    # 表现为“刷入固件后启动无法正常显示”。
    ST.power_off = False
    ST.po_t0 = 0.0
    ST.play = None
    # 新启动的固件进程还没进投屏界面：清掉跨进程的 ecstate 标记
    try:
        os.remove(os.path.join(ROOT, 'tmp', 'ae5.ecstate'))
    except OSError:
        pass
    # 帧注入是在 Qt 起来前打进解析器的，开机瞬间喂原始帧会让固件崩（实测 defunct）。
    # 每次启动清掉帧/两参调用，只保留标量信号。
    ST.mcu_frames = {}
    ST.mcu_calls = []
    ST.spel = 0.0
    # 单次里程 / 单次电耗 关机清零（实车掉电即归零，总里程 odo 掉电保留）
    ST.mcu['trip1'] = 0
    ST.mcu['trip1_e'] = 0
    # 驾驶模式回到固件开机自带的 ECO(0)：否则固件开机先显示 ECO，几秒后收到上次残留的
    # 信号（SPORT/STREET）会自己切一次挡，看起来像"自动换挡"
    ST.mcu['drive_mode'] = 0
    # 启动前重写 mcu 文件，避免上一次残留的 ckc:/call: 行在 Qt 还没初始化时执行
    try:
        write_mcu()
    except Exception:
        pass
    # 开机默认停在【停车界面】：shim 起来后会读 tmp/ae5.dash，
    # 0 = 停车场景（无 READY 灯、lamp bits[3:2] 清空），1 = 骑行界面。
    # 这里在拉起固件之前就写死 0，保证每次开机先落在停车页，而不是上次留下的读数。
    try:
        os.makedirs(os.path.join(ROOT, 'tmp'), exist_ok=True)
        with open(os.path.join(ROOT, 'tmp', 'ae5.dash'), 'w') as f:
            f.write('0\n')
        with open(ECGOF, 'w') as f:
            f.write('0\n')
        # 刷机重建 ROOT 会把 tmp/ae5.video 删掉；重新创建并让后端映射到新 inode，
        # 否则后端还在写已删除的旧文件，固件 shim 永远映射不到视频层（投屏整屏黑）。
        if ae5_mirror is not None:
            ae5_mirror.ensure_video_plane()
    except OSError:
        pass
    # 已在运行就直接返回，不能先 pkill（否则 poll 还没回收时会误报 already running 并把固件杀掉）
    if ST.proc and ST.proc.poll() is None:
        return {'ok': True, 'pid': ST.proc.pid, 'note': 'already running'}
    # 清掉历史遗留的固件进程：多个实例同时写 tmp/fb0.raw 会让画面错乱
    kill_all_firmware()
    for f in (FB, os.path.join(ROOT, 'tmp/fb0.tmp'), CWF, KEYQF):
        try:
            os.unlink(f)
        except OSError:
            pass
    env = dict(ENV)
    # 可选覆盖：root/tmp/ae5.env 里每行 KEY=VALUE（换渲染方式/Qt 选项时用）
    try:
        with open(os.path.join(ROOT, 'tmp', 'ae5.env')) as fenv:
            for line in fenv:
                line = line.strip()
                if line and '=' in line and not line.startswith('#'):
                    k, v = line.split('=', 1)
                    env[k.strip()] = v.strip()
    except OSError:
        pass
    # 版本号等配置从“当前装的这个包”的 sdkinfo.rc 里读，不能写死
    for rc in (os.path.join(ROOT, 'usr/local/sdkinfo.rc'),
               os.path.join(ROOT, 'tmp/sp/usr/local/sdkinfo.rc')):
        if not os.path.exists(rc):
            continue
        try:
            with open(rc, 'r', errors='replace') as f:
                for line in f:
                    line = line.strip()
                    if not line.startswith('export '):
                        continue
                    parts = line[7:].split(None, 1)
                    if len(parts) == 2 and parts[0].startswith('SP_CONFIG_'):
                        env[parts[0]] = parts[1].strip().strip('"').strip("'")
        except OSError:
            pass
        break
    env['AE5ROOT'] = ''
    # 包自己的厂商叠加层：真机是 init.rc 里 service Launcher 的 setenv LD_PRELOAD 注入的，
    # 直接起进程不会带上它，导致 2.36 的投屏(libae5projection) / 2.37 的增强设置(libae5settings)
    # 这些“新功能 UI”永远不出现。这里从 init.rc 解析出来补进 LD_PRELOAD。
    ovl = pack_overlay_preload()
    if ovl:
        names = [os.path.basename(x) for x in ovl.replace(':', ' ').split()]
        cur = env.get('LD_PRELOAD', '').split()
        for n in names:
            if n not in cur:
                cur.append(n)
        env['LD_PRELOAD'] = ' '.join(cur)
    env['AE5_PACK_OVERLAY'] = ovl or ''
    try:
        os.remove(CWF)          # 清掉上次会话遗留的 cw 指令，避免开机 8 秒后又把档位切回去
    except OSError:
        pass
    # 模拟器不再探测固件版本/特征，也不再给固件注入专属环境变量；
    # 所有固件都走同一份数据和同一套注入规则。
    env.pop('AE5_SIM_NATIVE_V299', None)
    # LD_PRELOAD 里的裸文件名靠动态链接器的搜索路径解析。实测有启动会报
    # "object 'libpropshack.so' from LD_PRELOAD cannot be preloaded ... ignored"
    # —— 也就是说那次启动**根本没加载 shim**（没有 KEEP、没有崩溃日志、没有守卫），
    # 于是"有时稳有时崩"里混进了这种假象。这里把每一项换成 chroot 内的绝对路径。
    def _abs_preload(tok):
        if tok.startswith('/'):
            return tok
        for base in ('/tmp/sp/application/lib', '/usr/local/lib', '/tmp/sp/usr/local/lib',
                     '/tmp/sp/usr/local/qt/lib',
                     '/usr/local/qt/lib', '/lib', '/usr/lib'):
            if os.path.exists(os.path.join(ROOT, base.lstrip('/'), tok)):
                return base + '/' + tok
        return tok
    if env.get('LD_PRELOAD'):
        env['LD_PRELOAD'] = ' '.join(_abs_preload(t) for t in env['LD_PRELOAD'].split())
    if _launcher_is_minidash():
        # MiniDash 是独立非 Qt Launcher：原版 propshack 覆盖了 free/new/dl 等符号，
        # 会导致它在线程里 dlsym 时递归爆栈 SIGSEGV；换成只做假 /dev/fb0 的迷你 shim。
        try:
            src_md = '/root/ae5/build/libpropshack_md.so'
            dst_md = os.path.join(ROOT, 'tmp/sp/application/lib/libpropshack.so')
            os.makedirs(os.path.dirname(dst_md), exist_ok=True)
            shutil.copyfile(src_md, dst_md)
            os.chmod(dst_md, 0o755)
        except OSError as e:
            print('[start] minidash shim copy failed: %s' % e, flush=True)
        env['LD_PRELOAD'] = '/tmp/sp/application/lib/libpropshack.so'
        env['AE5_SIM_RELAX_OTA'] = '1'
    else:
        # 所有常规固件共用同一份显示层 shim（含固件层视频层合成/DisplayControl 钩子）。
        # 每次启动都从 build 目录覆盖安装，避免刷包/恢复后残留旧版 shim 导致投屏或显示不一致。
        try:
            libdir = os.path.join(ROOT, 'tmp/sp/application/lib')
            os.makedirs(libdir, exist_ok=True)
            for src, name in (('/root/ae5/build/libpropshack_m1.so', 'libpropshack.so'),
                              ('/root/ae5/build/libsegv_m1.so', 'libsegv.so')):
                dst_p = os.path.join(libdir, name)
                shutil.copyfile(src, dst_p)
                os.chmod(dst_p, 0o755)
        except OSError as e:
            print('[start] main shim copy failed: %s' % e, flush=True)
    print('[start] LD_PRELOAD=%s  overlay=%s' % (env['LD_PRELOAD'], ovl or '-'), flush=True)
    # 每次启动都按“当前装的这个包”现场重解开机动画（不信任任何历史缓存）：
    # 换过包 / 改过 logo / 后端重启过，都以此为准。解失败就退回已有缓存，不阻塞启动。
    load_pack_bootanim(quick=True)
    cmd = ['/usr/sbin/chroot', ROOT, '/usr/bin/qemu-arm-static']
    _ql = env.get('AE5_QEMU_LOG')
    if _ql:
        cmd += ['-d', _ql, '-D', '/tmp/q.log']
    _st = env.get('AE5_QEMU_STRACE')
    if _st:
        cmd += ['-strace']
    cmd += ['/application/bin/Launcher']

    def _shim_loaded(pid):
        """看进程里有没有加载 shim。ld.so 那几行 "cannot be preloaded" 会由子进程
        打出来，不能拿来判断主进程；直接查 /proc/<pid>/maps 才是准的。"""
        try:
            with open('/proc/%d/maps' % pid, 'r', errors='replace') as f:
                return 'propshack' in f.read()
        except OSError:
            return False

    # 开机动画先播：包里 anm_logo（ZEEHO logo）要完整播完，之后才拉起固件。
    # 固件自己也有一段启动动画——车从右侧滑进画面、左栏元素逐个淡入（约 0.7~1.9s）。
    # 以前两支动画是并行的：logo 还在放的时候车已经滑到中间，切过去就像“动画没放完就进系统 UI”。
    # 现在串行：logo 播完 → 固件启动 → 它自己的滑入动画从头放。
    ST.bootanim = _load_bootanim()
    ST.start_time = time.time()
    if ST.bootanim:
        bdur = len(ST.bootanim[2]) / float(ST.bootanim[3] or 30.0)
        print('[start] 先播开机动画 %.2fs，之后才拉起固件' % bdur, flush=True)
        time.sleep(bdur + 0.10)
    for attempt in range(1, 4):
        kill_all_firmware()
        err = subprocess.STDOUT
        if _st:
            # -strace 走 stderr：单独落到 strace.log，别把 launcher.out 淹掉
            err = open('/root/ae5/strace.log', 'wb')
        with open('/root/ae5/launcher.out', 'wb') as out:
            ST.proc = subprocess.Popen(cmd, cwd=ROOT, env=env, stdout=out, stderr=err,
                                       preexec_fn=os.setsid)
        ok = False
        for _ in range(14):                     # ≈1.4s 内等进程起来并加载 shim
            time.sleep(0.1)
            if ST.proc.poll() is not None:
                break
            if _shim_loaded(ST.proc.pid):
                ok = True
                break
        if ok:
            break
        why = 'exited rc=%s' % ST.proc.poll() if ST.proc.poll() is not None else 'shim 未加载'
        print('[start] 第 %d 次启动失败（%s），重试' % (attempt, why), flush=True)
        ST.install_log.append('[start] 第 %d 次启动失败（%s），重试' % (attempt, why))
        stop_firmware()
        if attempt == 3:
            ST.last_error = 'firmware start failed: ' + why
            return {'ok': False, 'error': why}
    # 开机动画的时间轴在拉起固件之前就已经开始（见上面的串行安排），这里只报一下状态
    print('[start] bootanim=%s' % ('%d 帧 @%.1ffps' % (len(ST.bootanim[2]), ST.bootanim[3])
                                   if ST.bootanim else '无'), flush=True)
    # 固件起来后先把车辆数据推一遍
    try:
        write_mcu()
    except Exception:
        pass
    # 缓存开机动画帧（真实固件渲染），供客户端稍后回放
    try:
        with ST.lock:
            ST.boot_frames = []
            ST.boot_at = 0.0
        _after_start_capture()
    except Exception:
        pass
    return {'ok': True, 'pid': ST.proc.pid}


def stop_firmware():
    if ST.proc and ST.proc.poll() is None:
        try:
            os.killpg(os.getpgid(ST.proc.pid), 15)
        except OSError:
            ST.proc.kill()
        try:
            ST.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            ST.proc.kill()
    ST.proc = None
    ST.start_time = 0.0
    kill_all_firmware()
    return {'ok': True}


def kill_all_firmware():
    """杀掉所有 qemu-arm-static（包括后端重启前遗留的）。"""
    try:
        subprocess.run(['pkill', '-9', '-f', 'qemu-arm-static'], capture_output=True)
    except OSError:
        pass


def _qemu_launcher_pids():
    """扫 /proc 找真正在跑的 Launcher（固件会 fork 出子进程，Popen 的父进程可能先退）。"""
    pids = []
    try:
        names = os.listdir('/proc')
    except OSError:
        return pids
    for d in names:
        if not d.isdigit():
            continue
        try:
            with open('/proc/%s/cmdline' % d, 'rb') as f:
                cl = f.read()
        except OSError:
            continue
        if b'qemu-arm-static' in cl and b'Launcher' in cl and b'ae5_backend' not in cl:
            pids.append(int(d))
    return pids


def fw_running():
    if ST.proc and ST.proc.poll() is None:
        return True
    return bool(_qemu_launcher_pids())


# ---------------- 刷入 / 备份 / 恢复 ----------------
def install_thread(bin_path, name):
    log = ST.install_log
    ST.install_state = 'running'
    ST.env_rebuilding = True
    # 刷入会把根目录整个删掉重建，必须先把固件停了，否则跑着的是旧代码
    stop_firmware()
    # 重新刷包后屏幕要回到“已开机”状态（否则上一次关机收屏的 ST.power_off 会一直把画面锁黑）
    ST.power_off = False
    ST.po_t0 = 0.0
    ST.play = None
    script = os.path.join(WORK, 'app_setup.sh')
    try:
        p = subprocess.Popen(['bash', script, bin_path, ROOT], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True, errors='replace')
        ST.install_pid = p.pid
        for line in p.stdout:
            line = line.rstrip()
            if line:
                log.append(line)
                if len(log) > 500:
                    del log[:200]
        p.wait()
        if p.returncode == 0:
            apply_pkg_patches()
            _save_last_pack(bin_path)
            if ae5_mirror is not None:
                ae5_mirror.ensure_video_plane()
            # 刷完先把三支动画都解一遍（充电/解锁随时可点）；启动时还会按包再重解一次开机那支
            threading.Thread(target=build_bootanim, args=(bin_path,), daemon=True).start()
        ST.install_state = 'ok' if p.returncode == 0 else 'failed'
        if p.returncode != 0:
            ST.last_error = 'install rc=%d' % p.returncode
    except Exception as e:      # noqa
        ST.install_state = 'failed'
        ST.last_error = 'install exception: %s' % e
    finally:
        ST.install_pid = None
        ST.env_rebuilding = False


def _remove_tree(path):
    """卸掉 chroot 里可能残留的 proc/sys/dev 挂载后删除目录。"""
    q = path.replace("'", "'\\''")
    subprocess.run(['bash', '-c',
                    "umount -l '%s/proc' 2>/dev/null || true; "
                    "umount -l '%s/sys' 2>/dev/null || true; "
                    "umount -l '%s/dev' 2>/dev/null || true; "
                    "rm -rf '%s'" % (q, q, q, q)],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def ota_stage_thread(bin_path, name):
    """OTA 的第一步：旧固件保持运行（继续画 OTA 升级页），把新固件解包到 ROOT_NEXT。

    不动当前 ROOT，也不停固件，所以解包日志和升级页进度可以同时出现；
    解包完成后状态置为 staged，再由 Studio 调 ota_swap 做瞬间切换。
    """
    log = ST.install_log
    ST.install_state = 'running'
    script = os.path.join(WORK, 'app_setup.sh')
    try:
        _remove_tree(ROOT_NEXT)
        p = subprocess.Popen(['bash', script, bin_path, ROOT_NEXT],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             text=True, errors='replace')
        ST.install_pid = p.pid
        for line in p.stdout:
            line = line.rstrip()
            if line:
                log.append(line)
                if len(log) > 500:
                    del log[:200]
        p.wait()
        if p.returncode == 0:
            apply_pkg_patches(ROOT_NEXT)
            ST.ota_pending = bin_path
            ST.ota_pending_name = name
            ST.install_state = 'staged'
        else:
            ST.install_state = 'failed'
            ST.last_error = 'ota stage rc=%d' % p.returncode
    except Exception as e:      # noqa
        ST.install_state = 'failed'
        ST.last_error = 'ota stage exception: %s' % e
    finally:
        ST.install_pid = None


def ota_post_swap(bin_path):
    try:
        build_bootanim(bin_path)
    except Exception:
        pass
    try:
        _remove_tree(ROOT_PREV)
    except Exception:
        pass


def ota_swap():
    """OTA 第二步：旧固件停掉后，把已解包好的 ROOT_NEXT 原子换到 ROOT。"""
    if ST.install_state != 'staged' or not ST.ota_pending:
        return {'ok': False, 'error': '没有已暂存好的 OTA 固件'}
    ST.install_state = 'swapping'
    ST.env_rebuilding = True
    stop_firmware()
    try:
        if os.path.exists(ROOT_PREV):
            _remove_tree(ROOT_PREV)
        os.rename(ROOT, ROOT_PREV)
        os.rename(ROOT_NEXT, ROOT)
        os.makedirs(os.path.join(ROOT, 'tmp'), exist_ok=True)
        if ae5_mirror is not None:
            ae5_mirror.ensure_video_plane()
        ST.power_off = False
        ST.po_t0 = 0.0
        ST.play = None
        _save_last_pack(ST.ota_pending)
        pending = ST.ota_pending
        ST.ota_pending = None
        ST.install_state = 'ok'
        ST.env_rebuilding = False
        threading.Thread(target=ota_post_swap, args=(pending,), daemon=True).start()
        return {'ok': True}
    except Exception as e:      # noqa
        ST.env_rebuilding = False
        if not os.path.exists(ROOT) and os.path.exists(ROOT_PREV):
            try:
                os.rename(ROOT_PREV, ROOT)
            except Exception:
                pass
        ST.install_state = 'failed'
        ST.last_error = 'ota swap exception: %s' % e
        return {'ok': False, 'error': str(e)}


def do_backup(name):
    os.makedirs(BACKUP_DIR, exist_ok=True)
    name = ''.join(c for c in name if c.isalnum() or c in '-_.') or 'auto'
    path = os.path.join(BACKUP_DIR, name + '.tar.gz')
    dirs = ['tmp/sp/application', 'usr/local', 'etc', 'lib', 'bin', 'sbin']
    cmd = ['tar', 'czf', path, '-C', ROOT]
    cmd += [d for d in dirs if os.path.isdir(os.path.join(ROOT, d))]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        return {'ok': False, 'error': r.stderr[-500:]}
    return {'ok': True, 'name': name, 'size': os.path.getsize(path)}


def do_restore(name):
    name = ''.join(c for c in name if c.isalnum() or c in '-_.')
    path = os.path.join(BACKUP_DIR, name + '.tar.gz')
    if not os.path.exists(path):
        return {'ok': False, 'error': 'no such backup'}
    stop_firmware()
    for d in ('tmp/sp/application', 'usr/local'):
        p = os.path.join(ROOT, d)
        if os.path.isdir(p):
            shutil.rmtree(p, ignore_errors=True)
    r = subprocess.run(['tar', 'xzf', path, '-C', ROOT], capture_output=True, text=True)
    if r.returncode != 0:
        return {'ok': False, 'error': r.stderr[-500:]}
    fix_shims()
    apply_pkg_patches()
    return {'ok': True, 'name': name, 'restored': True}


def list_backups():
    os.makedirs(BACKUP_DIR, exist_ok=True)
    out = []
    for f in sorted(os.listdir(BACKUP_DIR)):
        if f.endswith('.tar.gz'):
            out.append({'name': f[:-7], 'size': os.path.getsize(os.path.join(BACKUP_DIR, f))})
    return out


def fix_shims():
    """恢复/刷入后把 shim 放回位（备份里可能省略，旧备份也没有）。"""
    dst = os.path.join(ROOT, 'tmp/sp/application/lib')
    _ps = '/root/ae5/build/libpropshack_md.so' if _launcher_is_minidash() else '/root/ae5/build/libpropshack_m1.so'
    for src, name in ((_ps, 'libpropshack.so'),
                      ('/root/ae5/build/libsegv_m1.so', 'libsegv.so')):
        try:
            if os.path.exists(src):
                os.makedirs(dst, exist_ok=True)
                shutil.copyfile(src, os.path.join(dst, name))
                os.chmod(os.path.join(dst, name), 0o755)
        except OSError:
            pass


def apply_pkg_patches(root=ROOT):
    """刷入/恢复后按特征码给"包里自己的库"打补丁（幂等，失败不影响流程）。

    这样换任何固件包（改了 UI、开机动画、加了功能）都能自动适配，
    不需要把补丁硬编码在某一份 rootfs 里。
    """
    script = os.path.join(WORK, 'ae5_postpatch.py')
    if not os.path.exists(script):
        ST.install_log.append('[patch] 找不到 ae5_postpatch.py，跳过')
        return
    try:
        r = subprocess.run(['python3', script, root], capture_output=True,
                           text=True, errors='replace', timeout=180)
        for line in (r.stdout or '').splitlines():
            if line.strip():
                ST.install_log.append(line)
        if r.returncode != 0 and (r.stderr or '').strip():
            ST.install_log.append('[patch] rc=%d %s' % (r.returncode, r.stderr.strip()[-300:]))
    except Exception as e:      # noqa
        ST.install_log.append('[patch] 执行失败: %s' % e)


# ---------------- 键盘 / 触摸 ----------------
_seq_key = [0]
_seq_tap = [0]


def inject_key(code, mode=0, hold=0):
    _seq_key[0] = max(_seq_key[0] + 1, int(time.time() * 1000) & 0x7fffffff)
    try:
        os.makedirs(os.path.dirname(KEYF), exist_ok=True)
        line = '%d %d %d %d\n' % (_seq_key[0], int(code), int(mode), int(hold))
        with open(KEYF, 'w') as f:
            f.write(line)
        try:
            with open(KEYQF, 'a') as f:
                f.write(line)
        except OSError:
            pass
        return {'ok': True}
    except OSError as e:
        return {'ok': False, 'error': str(e)}


_seq_cw = [0]


def set_speed_limit(toggle=0, mode=None):
    """双击自定义键：切表显上限 25 <-> 299。
    shim 的 cw 线程轮询 tmp/ae5.cw：写 "t<序号>" = 切一次；写 1/2 = 直接设 299/25 档。
    按键交互（单击/双击/长按、25↔299 切换）一律由固件自己处理，模拟器只发按键事件，
    不再写入 tmp/ae5.cw 篡改 ConfigWord。"""
    return {'ok': False,
            'error': '按键只发送按键事件，表显上限切换由固件自己处理，模拟器不再代切'}


def inject_tap(x, y):
    _seq_tap[0] = max(_seq_tap[0] + 1, int(time.time() * 1000) & 0x7fffffff)
    try:
        with open(TAPF, 'w') as f:
            f.write('%d %d %d\n' % (_seq_tap[0], int(x), int(y)))
        return {'ok': True}
    except OSError as e:
        return {'ok': False, 'error': str(e)}


DASHF = os.path.join(ROOT, 'tmp', 'ae5.dash')
LAYOUTF = os.path.join(ROOT, 'tmp', 'ae5.layout')
PROFILEDIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'AE5Studio', 'profiles')


_seq_ecgo = [0]
KEY_BACK_CODE = 0x110022E


def cancel_ecgo():
    """撤销尚未执行的“进投屏界面”请求（不注入 BACK，避免误退出仪表页）。"""
    try:
        os.makedirs(os.path.dirname(ECGOF), exist_ok=True)
        with open(ECGOF, 'w') as f:
            f.write('cancel\n')
        return True
    except OSError:
        return False


def set_ecact(on):
    """强制进入/退出固件的投屏界面（EasyConnect activity，中间黑屏只保留上下两条状态栏）：
       on=1：往 tmp/ae5.ecgo 写 go<序号>，shim 轮询到新令牌后在 GUI 线程调 ActivityManager->startActivity("cfeasyconnect")；
       on=0：对当前界面发一次 BACK 键（按下+抬起），EasyConnect activity 收到 BACK 自己退回仪表主界面。"""
    v = 1 if (str(on).lower() in ('1', 'on', 'true', 'yes') or on is True or on == 1) else 0
    try:
        os.makedirs(os.path.dirname(ECGOF), exist_ok=True)
        if v:
            _seq_ecgo[0] = max(_seq_ecgo[0] + 1, int(time.time() * 1000) & 0x7fffffff)
            with open(ECGOF, 'w') as f:
                f.write('go%d\n' % _seq_ecgo[0])
            return {'ok': True, 'ecact': 1}
        # 取消失败重试：投屏会话结束得早时，shim 可能还没等到 cfeasyconnect 注册，
        # 若不撤销，它会在会话结束后突然进投屏界面并停在全黑视频层。
        cancel_ecgo()
        inject_key(KEY_BACK_CODE, 1)
        time.sleep(0.12)
        inject_key(KEY_BACK_CODE, 2)
        return {'ok': True, 'ecact': 0}
    except OSError as e:
        return {'ok': False, 'error': str(e)}


ECSTATEF = os.path.join(ROOT, 'tmp', 'ae5.ecstate')
_mirror_mon = {'active': False, 'entered': False, 'off_since': 0.0}


def _ec_state_file():
    try:
        with open(ECSTATEF, 'r') as f:
            return f.read().strip() == '1'
    except OSError:
        return False


def mirror_ec_monitor():
    """手机投屏会话起来时，像真机一样切到固件的 EasyConnect 投屏界面；
    投屏结束后（且界面是我们自动切进去的）发 BACK 退回仪表。
    手机视频帧本身只写进显示控制器视频层共享内存，最终画面由固件 UI 层 + 视频层合成。"""
    while True:
        time.sleep(0.25)
        if ae5_mirror is None:
            continue
        try:
            st = ae5_mirror.status()
        except Exception:
            continue
        active = bool(st.get('active'))
        now = time.time()
        if active:
            if not _mirror_mon['active']:
                _mirror_mon['active'] = True
                _mirror_mon['off_since'] = 0.0
                if _ec_state_file():
                    _mirror_mon['entered'] = False
                else:
                    set_ecact(1)
                    _mirror_mon['entered'] = True
                    print('[mirror] 自动进入固件投屏界面（EasyConnect activity）', flush=True)
        elif _mirror_mon['active']:
            if _mirror_mon['off_since'] == 0.0:
                _mirror_mon['off_since'] = now
            elif now - _mirror_mon['off_since'] >= 1.2:
                _mirror_mon['active'] = False
                _mirror_mon['off_since'] = 0.0
                entered = _mirror_mon['entered']
                _mirror_mon['entered'] = False
                if entered:
                    if _ec_state_file():
                        set_ecact(0)
                    else:
                        # 会话结束时 EasyConnect 还没真正启动（cfeasyconnect 尚未注册），
                        # 撤掉 pending 的 ecgo 请求，防止稍后突然进投屏界面停在全黑。
                        cancel_ecgo()
                    print('[mirror] 投屏结束，退出固件投屏界面', flush=True)


def set_dash_mode(mode, x=None, y=None):
    """切换仪表显示模式（宿主侧 shim 实现，固件真实渲染）。
    mode: 'ride' 骑行界面 / 'park' 停车界面"""
    ride = 1 if str(mode).lower() in ('ride', 'riding', '1', 'on', 'true') else 0
    if _launcher_is_minidash():
        if ride:
            md_patch(parked=0, gear=1,
                     speed=max(0, min(1990, int(round(float(ST.mcu.get('speed', 0) or 0))))))
        else:
            md_patch(parked=1, gear=0, speed=0)
        return {'ok': True, 'dash': 'ride' if ride else 'park'}
    try:
        os.makedirs(os.path.dirname(DASHF), exist_ok=True)
        with open(DASHF, 'w') as f:
            f.write('%d\n' % ride)
    except OSError as e:
        return {'ok': False, 'error': str(e)}
    write_mcu()
    return {'ok': True, 'dash': 'ride' if ride else 'park'}


def set_dash_layout(gear):
    """实验：让固件自己的 DASHobj_showInit 按 DashGearInfo(2..5) 装载布局。
    走 shim 的 GUI 线程跳板，改动只在内存，重启固件即恢复。"""
    try:
        g = int(gear)
    except (TypeError, ValueError):
        return {'ok': False, 'error': 'bad gear'}
    if g < 0 or g > 15:
        return {'ok': False, 'error': 'gear out of range'}
    try:
        os.makedirs(os.path.dirname(LAYOUTF), exist_ok=True)
        with open(LAYOUTF, 'w') as f:
            f.write('%d\n' % g)
    except OSError as e:
        return {'ok': False, 'error': str(e)}
    return {'ok': True, 'layout': g}


def dash_profile():
    """返回当前固件包的布局适配信息（符号名/偏移/推荐档位）。"""
    prof = {'theme_getinstance': '_ZN11DashTheme0111getInstanceEP7QWidget',
            'dashobj_showinit': '_ZN13platformtheme16DASHobj_showInitEb',
            'infoobj_show': '_ZN13platformtheme12INFOobj_showE12DashGearInfo',
            'gearinfo_offset': 1412,
            'gui_slot': '_ZN10BaseWidget25slots_get_fun_config_wordEv',
            'ride_gear': 4, 'park_gear': 2}
    return {'ok': True, 'profile': prof}


_ride_auto_busy = False


def _auto_ride_seq():
    """边撑收起 + 坐垫有人 → 模拟 CFCP/CAN 的『自动进入骑行模式』序列：
    CFRide 帧 → cfgword bit2 → invoke slots_get_fun_config_word → initCfmotoRide。"""
    global _ride_auto_busy
    try:
        time.sleep(0.3)
        ST.mcu_frames['cfride'] = b'\x01'
        write_mcu()
        time.sleep(0.3)
        ST.mcu_frames['cfride'] = b''
        write_mcu()
        time.sleep(0.2)
        for line in ('patchv:_ZN9IpcModule18get_ipc_cfgwordfunEv=0,4,0',
                     'invoke:slots_get_fun_config_word=90'):
            with open(MCUF, 'a') as f:
                f.write(line + '\n')
            time.sleep(0.25)
            write_mcu()
            time.sleep(0.25)
    except Exception:
        pass
    finally:
        _ride_auto_busy = False


WAKE_KEYS = ['odo', 'trip1', 'trip2', 'range', 'speed', 'battery', 'power100',
             'power_num', 'instant_e', 'instant_e100', 'avg_power', 'avg_speed',
             'trip1_e', 'batt_all', 'batt_l1', 'batt_l2', 'drive_mode',
             'big_light', 'sidestand', 'seat', 'seat_ready']

INFO2_NORMAL = bytes([0, 0, 0, 0, 0, 1] + [0] * 18)   # byte5=1 → 驻车挡(H)，0 → 常规(数字速度卡)


def _wake_seq():
    """固件起来后补发一遍 MCU 值。

    UI 是启动之后才建的，开机第一次派发的信号全丢；libmcucommodule 又有
    "值没变就不派发"的去重。所以先整表清 0、再写回真值 —— 每个 key 都必然
    经历一次"变化"，不管这个包订了哪些信号都能被重新派发到。
    （早先的"+1 再还原"对部分信号无效，左栏会一直停在"骑行获得数据~"。）
    最后把 vehicle_info2 从全 0 切到正常帧，骑行卡片才会自己完成一次刷新。
    """
    keys = list(ST.mcu.keys())
    real = dict(ST.mcu)          # 先快照，写 0 会把 ST.mcu 覆盖掉
    try:
        for k in keys:
            write_mcu(**{k: 0})
            time.sleep(0.02)
    except Exception:
        pass
    time.sleep(0.15)
    for k in keys:
        v = real.get(k)
        if v is None:
            continue
        try:
            write_mcu(**{k: int(v)})
            time.sleep(0.03)
        except Exception:
            pass
    try:
        ST.mcu_frames['info2'] = INFO2_NORMAL
        write_mcu()
        time.sleep(0.25)
        ST.mcu_frames['info2'] = bytes(24)      # 收到唤醒后停在"非驻车"= 数字速度卡
        write_mcu()
    except Exception:
        pass


def set_vehicle(**kw):
    for k in ('sidestand', 'seat'):
        if k in kw and kw[k] is not None:
            ST.vehicle[k] = 1 if int(kw[k]) else 0
    # 顺手把状态写到固件根里，方便以后 shim/主题前端消费
    try:
        d = os.path.join(ROOT, 'tmp')
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, 'ae5.sidestand'), 'w') as f:
            f.write('%d\n' % ST.vehicle['sidestand'])
        with open(os.path.join(d, 'ae5.seat'), 'w') as f:
            f.write('%d\n' % ST.vehicle['seat'])
    except OSError:
        pass
    try:
        write_mcu(sidestand=ST.vehicle['sidestand'], seat=ST.vehicle['seat'],
                  seat_ready=ST.vehicle['seat'])
    except Exception:
        pass
    global _ride_auto_busy
    if ST.vehicle.get('sidestand') == 1 and ST.vehicle.get('seat') == 1:
        if not _ride_auto_busy:
            _ride_auto_busy = True
            threading.Thread(target=_auto_ride_seq, daemon=True).start()
    else:
        _ride_auto_busy = False
    return {'ok': True, 'vehicle': dict(ST.vehicle)}


# ---------------- 画面/状态 ----------------
def read_meta():
    try:
        with open(META) as f:
            p = f.read().split()
        return int(p[0]), int(p[1])
    except Exception:
        return 1024, 600


def status():
    w, h = read_meta()
    _rc = None
    if ST.proc is not None:
        _rc = ST.proc.poll()
    return {
        'proc_rc': _rc,
        'ok': True,
        'running': fw_running(),
        'pid': (ST.proc.pid if (ST.proc and ST.proc.poll() is None)
                else (_qemu_launcher_pids() or [None])[0]),
        'resolution': [w, h],
        'frames': ST.frames,
        'fps': round(ST.fps, 2),
        'install': ST.install_state,
        'install_log_tail': ST.install_log[-8:],
        'mock': ST.mock if ST.mock_on else None,
        'vehicle': dict(ST.vehicle),
        'mcu': dict(ST.mcu),
        'backups': list_backups(),
        'last_error': ST.last_error,
        'bootanim': ('%d帧 %dx%d %sfps' % (len(ST.bootanim[2]), ST.bootanim[0], ST.bootanim[1],
                                           round(ST.bootanim[3], 1))) if ST.bootanim else None,
        'bootanim_file': os.path.exists(BOOTANIM_FILE),
        'anims': sorted(f[:-4] for f in os.listdir(BOOT_DIR) if f.endswith('.bin')) if os.path.isdir(BOOT_DIR) else [],
        'playing': (ST.play or {}).get('name'),
        'power': ('off' if ST.power_off else 'on'),
        'poweroff_anim': ('%d帧 @%.1ffps' % (len(ST.po_anim[2]), ST.po_anim[3]))
                          if ST.po_anim else None,
        'lamp': dict(ST.lamp),
        'turn': dict(ST.turn),
        'native_v299': False,   # 保留字段兼容旧前端；模拟器已不按固件区分数据
        'minidash': _launcher_is_minidash(),
        'radio': radio_status(),
        'mirror': (ae5_mirror.status() if ae5_mirror else
                   {'ok': False, 'running': False, 'error': 'ae5_mirror not loaded'}),
        'launcher_out_tail': tail('/root/ae5/launcher.out', 5),
    }


def tail(path, n):
    try:
        with open(path, 'r', errors='replace') as f:
            return [l.rstrip() for l in f.readlines()[-n:]]
    except OSError:
        return []


# ---------------- 视频流 ----------------
def _after_start_capture():
    threading.Thread(target=_capture_boot_frames, daemon=True).start()


def frame_server():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(('127.0.0.1', FRAME_PORT))
    srv.listen(1)
    while True:
        try:
            conn, _ = srv.accept()
        except OSError:
            continue
        # 每个客户端一个线程：旧客户端（被杀/半开）不会挡住新客户端
        threading.Thread(target=_serve_one, args=(conn,), daemon=True).start()


def _serve_one(conn):
    try:
        serve_frames(conn)
    except Exception:
        import traceback
        try:
            with open('/root/ae5/frame_err.log', 'a') as _f:
                _f.write(traceback.format_exc() + '\n')
        except OSError:
            pass
    finally:
        try:
            conn.close()
        except OSError:
            pass


def serve_frames(conn):
    conn.settimeout(0.2)
    last = None
    seq = 0
    frames = 0
    t0 = time.time()
    inbuf = b''
    ba = ST.bootanim
    boot_idx = -1          # 兼容旧字段（不再使用）
    boot_i = -1            # 开机动画顺序推帧的下标；-1 = 还没开始
    boot_t0 = 0.0
    boot_done = 0.0
    play_idx = -1
    po_idx = -1
    last_mirror_seq = -1
    # 连上就先推一张当前画面，避免静止时前端一片黑（开机动画窗口内交给动画）
    boot_dur = (len(ba[2]) / float(ba[3] or 30.0)) if ba else 0.0
    if not (ba and ST.start_time and (time.time() - ST.start_time) < boot_dur + 0.12):
        if not fw_running():
            # 固件没跑：推全黑，别把上一次进程残留在 fb0.raw 里的旧仪表画面闪给客户端
            w, h = 1024, 600
            try:
                w, h = read_meta()
            except Exception:
                pass
            if w and h:
                seq += 1
                black = b'\x00\x00\x00\xff' * (w * h)
                conn.sendall(struct.pack('<IIIII', MAGIC_FRAME, seq, w, h, len(black)))
                conn.sendall(black)
        else:
            try:
                with open(FB, 'rb') as f:
                    snap = f.read()
                w, h = read_meta()
                if len(snap) == w * h * 4:
                    seq += 1
                    conn.sendall(struct.pack('<IIIII', MAGIC_FRAME, seq, w, h, len(snap)))
                    conn.sendall(snap)
                    st0 = os.stat(FB)
                    last = (st0.st_mtime_ns, st0.st_size)
            except OSError:
                pass
    while True:
        # 收按键/触摸
        try:
            conn.setblocking(False)
            chunk = conn.recv(256)
            conn.setblocking(True)
        except (BlockingIOError, socket.timeout):
            chunk = b''
            try:
                conn.setblocking(True)
            except OSError:
                pass
        except OSError:
            break
        if chunk:
            inbuf += chunk
            while b'\n' in inbuf:
                line, inbuf = inbuf.split(b'\n', 1)
                parts = line.decode('latin1').strip().split()
                if len(parts) == 2 and parts[0] == 'KEY':
                    inject_key(parts[1])
                elif len(parts) == 3 and parts[0] == 'KEY':
                    inject_key(parts[1], parts[2])
                elif len(parts) == 4 and parts[0] == 'KEY':
                    inject_key(parts[1], parts[2], parts[3])
                elif len(parts) == 3 and parts[0] == 'TAP':
                    inject_tap(parts[1], parts[2])
        # 手机投屏（ZEENO / 极核投屏协议）：解码帧写入显示控制器视频层共享内存，
        # 由固件显示 shim（propshack）按固件 DisplayControl 下发的矩形叠在 UI 层上输出；
        # 后端这里只透传 fb0.raw 的固件层最终画面，不再整帧覆盖固件输出。
        # 关机：按固件自带 shutdown.h264 的时间轴播完，停在最后一帧，不再推实时画面
        if ST.power_off:
            po = ST.po_anim
            if po and ST.po_t0:
                pfp = po[3] or 25.0
                pel = time.time() - ST.po_t0
                pidx = max(0, min(len(po[2]) - 1, int(pel * pfp)))
                if pidx != po_idx:
                    po_idx = pidx
                    pd = zlib.decompress(po[2][pidx])
                    seq += 1
                    conn.sendall(struct.pack('<IIIII', MAGIC_FRAME, seq, po[0], po[1], len(pd)))
                    conn.sendall(pd)
            else:
                w, h = 1024, 600
                seq += 1
                black = b'\x00\x00\x00\xff' * (w * h)
                conn.sendall(struct.pack('<IIIII', MAGIC_FRAME, seq, w, h, len(black)))
                conn.sendall(black)
            # 关机动画放完（停在最后一帧）后仍要发心跳：否则客户端 recv 超时 → 判定“帧流断开”
            # → 每秒重连一次（AE5Studio.log 里刷了 125 条 帧流断开/已重连）。
            try:
                conn.sendall(struct.pack('<III', MAGIC_HB, seq, 0))
            except socket.timeout:
                pass
            time.sleep(0.03)
            continue
        # 开机阶段：把包里 anm_logo(=MKV) 的帧【按顺序逐帧】推完，再交给固件实时画面。
        # 不能按墙钟取下标（旧写法）：单帧是 1024x600 裸 BGRA = 2.4MB，60fps 要 147MB/s，
        # 链路跟不上时墙钟照走、下标直接跳到后段，后面的帧永远发不出去，客户端看到的就是
        # “动画没放完就跳进系统 UI”。改成顺序推、按帧率配速、落后不跳帧。
        ba = ST.bootanim or ba
        if ba and ST.start_time:
            el = time.time() - ST.start_time
            bdur = len(ba[2]) / float(ba[3] or 30.0)
            if boot_i < 0 and -0.05 <= el < bdur + 0.12:
                boot_i = 0
                boot_t0 = time.time()
            if 0 <= boot_i < len(ba[2]):
                bd = zlib.decompress(ba[2][boot_i])
                seq += 1
                conn.sendall(struct.pack('<IIIII', MAGIC_FRAME, seq, ba[0], ba[1], len(bd)))
                conn.sendall(bd)
                boot_i += 1
                due = boot_t0 + boot_i / float(ba[3] or 30.0)
                dt = due - time.time()
                if dt > 0:
                    time.sleep(min(dt, 0.05))
                continue
            # 动画已推完：把最后一帧（完整 ZEEHO logo）停在屏上再切实时画面。
            # 包里的 anm_logo 只有 100 帧 / 1.867s，播完就是「logo 淡入完成」的静帧；
            # 真机上系统起得慢，这帧会一直停在屏上，我们这边固件 2s 就绪，不设停留就会
            # 看着像“动画刚放完就蹦进系统 UI”。
            if boot_i >= len(ba[2]) and boot_i > 0 and ST.boot_hold > 0:
                if boot_done == 0.0:
                    boot_done = time.time()
                if time.time() - boot_done < ST.boot_hold:
                    time.sleep(0.02)
                    continue
                boot_done = -1.0     # 只停一次，之后直接放行到实时画面
        # 按需回放：包里其它动画（充电动画 anm_logo1 / 解锁动画 anm_logo2）
        pl = ST.play
        if pl and pl.get('anim'):
            an = pl['anim']
            afps = an[3] or 30.0
            adur = len(an[2]) / afps
            ael = time.time() - pl['t0']
            if pl.get('loop') or ael < adur:
                ae = (ael % adur) if pl.get('loop') else ael
                pi = max(0, min(len(an[2]) - 1, int(ae * afps)))
                if pi != play_idx:
                    play_idx = pi
                    pd = zlib.decompress(an[2][pi])
                    seq += 1
                    conn.sendall(struct.pack('<IIIII', MAGIC_FRAME, seq, an[0], an[1], len(pd)))
                    conn.sendall(pd)
                time.sleep(0.008)
                continue
            ST.play = None
            play_idx = -1
        now = time.time()
        try:
            st = os.stat(FB)
        except OSError:
            st = None
        if st and st.st_size > 0 and (st.st_mtime_ns, st.st_size) != last:
            try:
                with open(FB, 'rb') as f:
                    data = f.read()
            except OSError:
                data = b''
            if data:
                w, h = read_meta()
                if len(data) == w * h * 4:
                    last = (st.st_mtime_ns, st.st_size)
                    seq += 1
                    frames += 1
                    ST.frames += 1
                    conn.sendall(struct.pack('<IIIII', MAGIC_FRAME, seq, w, h, len(data)))
                    conn.sendall(data)
                    if now - t0 >= 1.0:
                        ST.fps = frames / (now - t0)
                        frames = 0
                        t0 = now
                    continue
        conn.sendall(struct.pack('<III', MAGIC_HB, seq, int(ST.fps * 10)))
        time.sleep(0.03)


# ---------------- 控制面 ----------------
def handle(cmd):
    c = cmd.get('cmd')
    if c == 'status':
        return status()
    if c == 'start':
        return start_firmware()
    if c == 'stop':
        return stop_firmware()
    if c == 'install':
        if ST.install_state == 'running':
            return {'ok': False, 'error': 'install already running'}
        if ST.install_state in ('staged', 'swapping'):
            return {'ok': False, 'error': 'ota already staged (%s)' % ST.install_state}
        threading.Thread(target=install_thread, args=(cmd['bin'], cmd.get('name', 'fw')), daemon=True).start()
        return {'ok': True, 'state': 'running'}
    if c == 'ota_stage':
        if ST.install_state in ('running', 'staged', 'swapping'):
            return {'ok': False, 'error': 'install already running (%s)' % ST.install_state}
        ST.install_log = []
        ST.ota_pending = None
        threading.Thread(target=ota_stage_thread,
                         args=(cmd['bin'], cmd.get('name', 'ota')), daemon=True).start()
        return {'ok': True, 'state': 'running'}
    if c == 'ota_swap':
        return ota_swap()
    if c == 'backup':
        return do_backup(cmd.get('name', 'auto'))
    if c == 'postpatch':
        apply_pkg_patches()
        return {'ok': True, 'log_tail': ST.install_log[-10:]}
    if c == 'bootanim':
        pack = cmd.get('bin') or ST.last_pack
        r = build_bootanim(pack)
        ST.bootanim = _load_bootanim()
        return r
    if c == 'anim':
        # 回放包里其它动画：name=anm_logo1(充电)/anm_logo2(解锁)/boot，loop=1 循环
        name = cmd.get('name') or 'anm_logo1'
        loop = bool(int(cmd.get('loop', 0) or 0))
        if name in ('boot', 'anm_logo'):
            an = ST.bootanim or _load_bootanim()
        else:
            pbin = os.path.join(BOOT_DIR, name + '.bin')
            an = _load_bootanim(pbin) if os.path.exists(pbin) else None
            if not an:
                # 没解过（或解坏了）就按当前包补解一次：换包后直接点也能用
                pk = _load_last_pack()
                if pk and os.path.exists(pk):
                    build_bootanim(pk)
                    an = _load_bootanim(pbin)
        if not an:
            return {'ok': False, 'error': 'no animation: %s' % name}
        ST.play = {'anim': an, 't0': time.time(), 'loop': loop, 'name': name}
        return {'ok': True, 'name': name, 'frames': len(an[2]), 'w': an[0], 'h': an[1],
                'fps': an[3], 'loop': loop, 'dur': round(len(an[2]) / (an[3] or 30.0), 2)}
    if c == 'anim_stop':
        ST.play = None
        return {'ok': True}
    if c in ('mirror_start', 'mirror_stop', 'mirror_status', 'mirror'):
        if ae5_mirror is None:
            return {'ok': False, 'error': 'ae5_mirror not loaded'}
        if c == 'mirror_start':
            return {'ok': bool(ae5_mirror.start()), 'mirror': ae5_mirror.status()}
        if c == 'mirror_stop':
            ae5_mirror.stop()
            return {'ok': True, 'mirror': ae5_mirror.status()}
        return {'ok': True, 'mirror': ae5_mirror.status()}
    if c == 'lamp':
        # lamp turn=l|r|none / lamp hazard=0|1 / lamp high=0|1
        L = ST.lamp
        t = cmd.get('turn')
        if t is not None:
            t = str(t).lower()
            L['left'] = 1 if t in ('l', 'left', '1') else 0
            L['right'] = 1 if t in ('r', 'right', '2') else 0
        for k in ('hazard', 'high'):
            if k in cmd:
                L[k] = int(cmd.get(k, 0) or 0)
        # 自动回位门槛：m=米数、hold=秒数、reset=1 清空累计
        T = ST.turn
        if 'm' in cmd:
            T['m'] = float(cmd.get('m') or 0)
        if 'hold' in cmd:
            T['hold'] = float(cmd.get('hold') or 0)
        if int(cmd.get('reset', 0) or 0):
            T.update({'dist': 0.0, 'armed': 0, 'last': ''})
        if 'high' in cmd:
            write_mcu(high_beam=L['high'])
            md_patch(high=L['high'])
        return {'ok': True, 'lamp': dict(L), 'turn': dict(T)}
    if c == 'power':
        # 关机/开机：只回放固件自带的关机动画（shutdown.h264），不执行任何真实关机动作
        off = int(cmd.get('off', cmd.get('power', 1)) or 0)
        if off:
            if ST.po_anim is None:
                r = build_poweroff_anim()
                if not r.get('ok'):
                    return {'ok': False, 'error': r.get('error')}
                ST.po_anim = _load_poweroff()
            if not ST.po_anim:
                return {'ok': False, 'error': 'poweroff anim load failed'}
            ST.power_off = True
            ST.po_t0 = time.time()
            return {'ok': True, 'power': 'off', 'frames': len(ST.po_anim[2]),
                    'w': ST.po_anim[0], 'h': ST.po_anim[1], 'fps': ST.po_anim[3],
                    'dur': round(len(ST.po_anim[2]) / (ST.po_anim[3] or 25.0), 2)}
        ST.power_off = False
        ST.po_t0 = 0.0
        if ST.bootanim is None:
            ST.bootanim = _load_bootanim()      # 开机动画：包里 anm_logo 解出的帧
        ST.start_time = time.time()          # 让包里 anm_logo 开机动画从头再放一遍
        return {'ok': True, 'power': 'on', 'bootanim': bool(ST.bootanim)}
    if c == 'restore':
        return do_restore(cmd.get('name', ''))
    if c == 'list_backups':
        return {'ok': True, 'backups': list_backups()}
    if c == 'key':
        return inject_key(cmd.get('code', 0), cmd.get('mode', 0), cmd.get('hold', 0))
    if c == 'cw':
        return set_speed_limit(cmd.get('toggle', 0), cmd.get('mode'))
    if c == 'tap':
        return inject_tap(cmd.get('x', 0), cmd.get('y', 0))
    if c == 'mock':
        ST.mock_on = bool(cmd.get('on'))
        if not ST.mock_on:
            ST.mock = {'speed': 0, 'batt': 0, 'gear': 0, 'mode': 'idle'}
            # 关掉模拟信号 = 松开油门：车速一起归零，仪表回 0
            write_mcu(speed=0)
        return {'ok': True, 'mock': ST.mock if ST.mock_on else None}
    if c == 'vehicle':
        return set_vehicle(sidestand=cmd.get('sidestand'), seat=cmd.get('seat'))
    if c == 'dash':
        return set_dash_mode(cmd.get('mode', 'park'), cmd.get('x'), cmd.get('y'))
    if c == 'ecact':
        return set_ecact(cmd.get('on', 0))
    if c == 'boot':
        # boot hold=<秒>：开机动画播完后，最后一帧（完整 logo）在屏上停多久再切实时画面
        if 'hold' in cmd:
            try:
                ST.boot_hold = max(0.0, min(15.0, float(cmd.get('hold'))))
            except (TypeError, ValueError):
                return {'ok': False, 'error': 'bad hold'}
        return {'ok': True, 'hold': ST.boot_hold}
    if c == 'dash_layout':
        return set_dash_layout(cmd.get('value', 4))
    if c == 'dash_profile':
        return dash_profile()
    if c == 'bootinfo':
        with ST.lock:
            n = len(ST.boot_frames)
            at = ST.boot_at
        return {'ok': True, 'frames': n, 'age': (time.time() - at) if at else None}
    if c == 'mcuframe':
        if cmd.get('vals') is not None:
            import struct as _s
            fmt = cmd.get('fmt', 'I')
            raw = b''.join(_s.pack('<' + fmt, int(v) & 0xFFFFFFFF) for v in cmd['vals'])
            ST.mcu_frames[cmd.get('key', '')] = raw
            write_mcu()
            return {'ok': True, 'frames': {k: v.hex() for k, v in ST.mcu_frames.items()}}
        return set_mcu_frame(cmd.get('key', ''), cmd.get('hex', ''))
    if c == 'mcusig':
        kv = {k: int(v) for k, v in cmd.items() if k != 'cmd'}
        ignored = []
        # 车速并入「模拟信号」：信号没开的时候不接受任何车速写入，免得滑块/脚本
        # 在信号关闭状态下把仪表上的数字顶上去。
        if 'speed' in kv and not ST.mock_on:
            ignored.append('speed')
            kv.pop('speed')
        if kv:
            write_mcu(**kv)
            if _launcher_is_minidash():
                if 'speed' in kv and not _MD.get('parked'):
                    md_patch(speed=max(0, min(1990, int(round(kv['speed'])))))
                if 'big_light' in kv:
                    md_patch(low=1 if int(kv['big_light']) else 0)
                if 'high_beam' in kv:
                    md_patch(high=1 if int(kv['high_beam']) else 0)
                if 'drive_mode' in kv:
                    md_patch(mode=int(kv['drive_mode']) & 0x0f)
        return {'ok': True, 'mcu': dict(ST.mcu), 'ignored': ignored}
    if c == 'mcu_call':
        ST.mcu_calls = [(cmd.get('sym', ''), int(cmd.get('a', 0)), int(cmd.get('b', 0)))]
        write_mcu()
        return {'ok': True, 'calls': ST.mcu_calls}
    if c == 'mcu_call_clear':
        ST.mcu_calls = []
        write_mcu()
        return {'ok': True, 'calls': []}
    if c == 'revhold':
        # 倒挡的「按住 BACK」：真车长按 BACK 进倒挡、松手退出，且只有车速 0 才进得去。
        # 单独写一个文件给 shim 轮询，避免和 ae5.mcu 里的一次性命令互相顶。
        p = os.path.join(ROOT, 'tmp', 'ae5.rev')
        try:
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, 'w') as f:
                f.write('1' if int(cmd.get('on', 0)) else '0')
        except OSError as e:
            return {'ok': False, 'error': str(e)}
        return {'ok': True, 'revhold': 1 if int(cmd.get('on', 0)) else 0}
    if c == 'raw':
        # 调试用：把任意 shim 命令行原样写进 ae5.mcu（invokei: / themem: 等）
        if int(cmd.get('clear', 0)):
            ST.raw_lines = []
        ln = cmd.get('line')
        if ln:
            ln = str(ln).strip()
            if cmd.get('add'):
                if ln not in ST.raw_lines:
                    ST.raw_lines.append(ln)
            else:
                ST.raw_lines = [ln]
        write_mcu()
        return {'ok': True, 'raw': ST.raw_lines}
    if c == 'psig':
        # 功率模拟开关 + 滑块值（W，-3000~50000）。开关关着时能量条回到按车速自动。
        if 'on' in cmd:
            ST.pwr_on = bool(int(cmd.get('on', 0)))
        if 'w' in cmd:
            ST.pwr_w = max(-3000, min(50000, int(float(cmd.get('w', 0)))))
        if not ST.pwr_on:
            ST.spel = 0.0
        try:
            md_patch(power=(max(-15000, min(25000, int(ST.pwr_w))) if ST.pwr_on else 0))
        except Exception:
            pass
        write_mcu()
        return {'ok': True, 'pwr_on': ST.pwr_on, 'pwr_w': ST.pwr_w}
    if c == 'real':
        # 真车口径：按 RS485 规范拼 4940(计量器) / 5940(MCU) 两帧，再解码回数值，
        # 由解码结果驱动能量条 —— 功率/电压/电流三者自洽（P=U*I，U 随 SOC 走）。
        try:
            import ae5_rs485 as RS
        except Exception as e:
            return {'ok': False, 'error': 'no ae5_rs485: %s' % e}
        w = max(-3000.0, min(50000.0, float(cmd.get('power', ST.pwr_w or 0))))
        soc = cmd.get('soc')
        if soc is not None:
            soc = float(soc)
        else:
            soc = float(ST.mcu.get('batt_all', 88))
            if soc > 100:
                soc = soc / 10.0
        if 'speed' in cmd:
            spd = int(float(cmd.get('speed', 0)))
        else:
            spd = int(round(float(ST.mcu.get('speed', 0)) / 10.0))
        f49, f59 = RS.frames(power_w=w, soc_pct=soc, speed_kmh=spd)
        # 车速同时落到 0.1km/h 的 speed 字段：write_mcu 会写成 fspd:<speed+10>，
        # shim 拿它覆盖 vehicle_info1[0]，由固件自己 1Hz 的刷新路径把数字画出来。
        # 只放进 f49/f59 报文时固件不解码车速，屏上会一直停在 0。
        ST.mcu['speed'] = max(0, min(999, int(spd))) * 10
        s49, p49 = RS.unwrap(f49)
        s59, p59 = RS.unwrap(f59)
        if p49 is None or p59 is None:
            return {'ok': False, 'error': 'frame checksum failed'}
        d49, d59 = RS.unpack_49(p49), RS.unpack_59(p59)
        ST.pwr_on = bool(int(cmd.get('on', 1)))
        ST.pwr_w = d59['power_w']
        if ST.pwr_on:
            ST.spel = round(watts_to_units(ST.pwr_w), 1)
        try:
            md_patch(power=(max(-15000, min(25000, int(ST.pwr_w))) if ST.pwr_on else 0))
        except Exception:
            pass
        write_mcu()
        return {'ok': True, 'pwr_on': ST.pwr_on, 'pwr_w': ST.pwr_w,
                'meter': d49, 'mcu': d59,
                'f49': f49.hex(), 'f59': f59.hex()}
    if c == 'spel':
        # 直接给能量条数值（单位 W，0 = 虚线，正 = 输出，负 = 回收）；
        # 走 ele: 实车链路，绘制仍由固件自己完成。
        v = float(cmd.get('v', 0))
        ST.spel = v
        ST.ele_on = True
        write_mcu()
        return {'ok': True, 'spel': v}
    if c == 'ele':
        # 实车链路：给固件的「瞬时电耗数字」（= 瓦数），由固件自己写数字、算条高、绘制
        ST.spel = float(cmd.get('e', cmd.get('v', 0)))
        ST.ele_on = True
        write_mcu()
        return {'ok': True, 'ele': ST.spel}
    if c == 'wake':
        threading.Thread(target=_wake_seq, daemon=True).start()
        return {'ok': True, 'state': 'running'}
    if c == 'shutdown':
        stop_firmware()
        os._exit(0)
    if c == 'wipe':
        # 退出时调用：停固件 + 清掉已刷入的固件根，下次必须重新刷包。
        # 160MB 根目录直接 rmtree 会卡住前端，先改名（瞬间完成）再后台删。
        stop_firmware()
        trash = None
        if os.path.exists(ROOT):
            trash = ROOT + '.trash.%d' % int(time.time())
            try:
                os.rename(ROOT, trash)
            except OSError:
                trash = None
        ST.install_state = 'idle'
        ST.install_log = []
        ST.mcu_frames = {}
        ST.mcu_calls = []

        def _rm():
            if trash:
                shutil.rmtree(trash, ignore_errors=True)
        threading.Thread(target=_rm, daemon=True).start()
        return {'ok': True, 'wiped': True, 'root': ROOT}
    return {'ok': False, 'error': 'unknown cmd'}


def ctrl_server():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(('127.0.0.1', CTRL_PORT))
    srv.listen(4)
    while True:
        try:
            conn, _ = srv.accept()
        except OSError:
            continue
        threading.Thread(target=serve_ctrl, args=(conn,), daemon=True).start()


def serve_ctrl(conn):
    conn.settimeout(120)
    buf = b''
    try:
        while True:
            data = conn.recv(4096)
            if not data:
                break
            buf += data
            while b'\n' in buf:
                line, buf = buf.split(b'\n', 1)
                if not line.strip():
                    continue
                try:
                    req = json.loads(line.decode('utf-8'))
                except ValueError:
                    conn.sendall((json.dumps({'ok': False, 'error': 'bad json'}) + '\n').encode())
                    continue
                try:
                    resp = handle(req)
                except Exception as e:      # noqa
                    resp = {'ok': False, 'error': '%s: %s' % (type(e).__name__, e)}
                conn.sendall((json.dumps(resp, ensure_ascii=False) + '\n').encode())
    except (socket.timeout, OSError):
        pass
    finally:
        conn.close()


def main():
    os.makedirs(BACKUP_DIR, exist_ok=True)
    threading.Thread(target=mock_loop, daemon=True).start()
    threading.Thread(target=dist_loop, daemon=True).start()
    threading.Thread(target=lamp_loop, daemon=True).start()
    threading.Thread(target=bar_loop, daemon=True).start()
    threading.Thread(target=frame_server, daemon=True).start()
    if ae5_mirror is not None:
        try:
            ae5_mirror.start()
        except Exception as _me:
            print('[mirror] start failed: %s' % _me, flush=True)
        threading.Thread(target=mirror_ec_monitor, daemon=True).start()
    try:
        if _launcher_is_minidash():
            md_patch()
    except Exception:
        pass
    print('BACKEND_READY ctrl=%d frame=%d root=%s' % (CTRL_PORT, FRAME_PORT, ROOT), flush=True)
    ctrl_server()


if __name__ == '__main__':
    main()
