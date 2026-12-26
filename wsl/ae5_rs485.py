# -*- coding: utf-8 -*-
"""AE5 RS485 车况帧编解码（口径来自 cluck798/zeeho-diag 的 rs485_items.json）

帧结构：43 46 | 系统码 | 40 | payload | 校验(前面所有字节之和 & 0xFF) | 45 44
系统码：49 计量器 / 51 BMS / 59 MCU(控制器) / 81 仪表整车 / 89 TBOX / 8B 后雷达

本模块只实现当前模拟器要用的两帧：
  49 0x40  计量器：电量/总电压/总电流/电池温度/剩余容量/计量器温度
  59 0x40  MCU  ：控温/实时功率/母线电压电流/三相压流/电机温度/转把/显示车速

注意 59 帧有"半字节共用"的紧凑排布（同一字节的高低半字节属于不同字段），
编码和解码必须按同一张表来，否则功率和母线电压会互相踩。
"""

SOF = b'\x43\x46'
EOF = b'\x45\x44'

# off, 长度, 名称, 单位, 解码(lambda x: bytes -> 值), 编码(lambda 值 -> [bytes])
# 49 帧 -------------------------------------------------------------
SYS_METER = 0x49
SYS_MCU = 0x59


def _u16(b0, b1):
    return b0 * 256 + b1


def wrap(syscode, payload):
    body = SOF + bytes([syscode & 0xFF, 0x40]) + bytes(payload)
    ck = sum(body) & 0xFF
    return body + bytes([ck]) + EOF


def unwrap(buf):
    """返回 (syscode, payload) 或 None"""
    if len(buf) < 8 or buf[:2] != SOF or buf[-2:] != EOF:
        return None
    body = buf[:-3]
    if (sum(body) & 0xFF) != buf[-3]:
        return None
    return buf[2], bytes(buf[4:-3])


# ---------------- 49 计量器 ----------------
LEN_49 = 58          # off56 计量器温度 之后留 1 字节


def pack_49(soc_pct=88.0, pack_v=76.8, pack_a=42.5, batt_temp_c=28,
            remain_wh=2304, meter_temp_c=30):
    b = bytearray(LEN_49)
    b[0] = max(0, min(255, int(round(soc_pct / 0.5))))                     # ×0.5 %
    v = max(0, min(0xFFFF, int(round(pack_v / 0.1))))
    b[1], b[2] = (v >> 8) & 0xFF, v & 0xFF                                  # ×0.1 V
    i = max(0, min(0xFFFF, int(round((pack_a + 500.0) / 0.1))))
    b[3], b[4] = (i >> 8) & 0xFF, i & 0xFF                                  # ×0.1 −500 A
    b[5] = max(0, min(255, int(batt_temp_c) + 40))                          # −40 ℃
    w = max(0, min(0x0FFF, int(remain_wh)))
    b[9] = (w >> 8) & 0x0F                                                  # (x1&0x0F)*256+x2
    b[10] = w & 0xFF
    b[56] = max(0, min(255, int(meter_temp_c) + 40))
    return bytes(b)


def unpack_49(p):
    return {
        'soc_pct': p[0] * 0.5,
        'pack_v': _u16(p[1], p[2]) * 0.1,
        'pack_a': _u16(p[3], p[4]) * 0.1 - 500.0,
        'batt_temp_c': p[5] - 40,
        'remain_wh': (p[9] & 0x0F) * 256 + p[10],
        'meter_temp_c': p[56] - 40,
    }


# ---------------- 59 MCU ----------------
LEN_59 = 38


def pack_59(ctrl_temp_c=32.0, power_w=0, bus_v=76.8, bus_a=0.0,
            u_v=0.0, v_v=0.0, w_v=0.0, u_a=0.0, v_a=0.0, w_a=0.0,
            motor_temp_c=35.0, throttle_v=0.85, speed_kmh=0):
    b = bytearray(LEN_59)
    b[2] = max(0, min(255, int(round((ctrl_temp_c + 50.0) / 0.75))))       # ×0.75 −50

    # 实时功率 off4..5，12bit：raw=(W+30000)/20；高 4 位在 byte5 高半字节
    pr = int(round((max(-30000, min(51900, power_w)) + 30000) / 20.0))
    pr = max(0, min(0x0FFF, pr))
    b[4] = (pr >> 4) & 0xFF
    b[5] = (b[5] & 0x0F) | ((pr & 0x0F) << 4)

    # 母线电压 off5..6，high nibble 在 byte5 低半字节
    vr = max(0, min(0x0FFF, int(round((bus_v + 100.0) * 10.0))))
    b[5] = (b[5] & 0xF0) | ((vr >> 8) & 0x0F)
    b[6] = vr & 0xFF

    # 母线电流 off7..8
    ar = max(0, min(0x0FFF, int(round((bus_a + 100.0) * 10.0))))
    b[7] = (ar >> 8) & 0x0F
    b[8] = ar & 0xFF

    # 三相电压：U off9..10 高半字节 / V off10..11 低半字节 / W off12..13 高半字节
    for (off, val, hi) in ((9, u_v, True), (12, w_v, True)):
        r = max(0, min(0x0FFF, int(round((val + 100.0) * 10.0))))
        b[off] = (r >> 4) & 0xFF
        b[off + 1] = (b[off + 1] & 0x0F) | ((r & 0x0F) << 4)
    r = max(0, min(0x0FFF, int(round((v_v + 100.0) * 10.0))))
    b[10] = (b[10] & 0xF0) | ((r >> 8) & 0x0F)
    b[11] = r & 0xFF

    # 三相电流：U off13..14 低半字节 / V off15..16 低半字节 / W off17..18 高半字节
    r = max(0, min(0x0FFF, int(round((u_a + 100.0) * 10.0))))
    b[13] = (b[13] & 0xF0) | ((r >> 8) & 0x0F)
    b[14] = r & 0xFF
    r = max(0, min(0x0FFF, int(round((v_a + 100.0) * 10.0))))
    b[15] = (r >> 8) & 0x0F
    b[16] = r & 0xFF
    r = max(0, min(0x0FFF, int(round((w_a + 100.0) * 10.0))))
    b[17] = (r >> 4) & 0xFF
    b[18] = (b[18] & 0x0F) | ((r & 0x0F) << 4)

    b[27] = max(0, min(255, int(round((motor_temp_c + 50.0) / 0.75))))
    b[34] = max(0, min(255, int(round(throttle_v / 0.1))))
    s = max(0, min(0x1FF, int(speed_kmh)))
    b[36] = (s >> 8) & 0x01
    b[37] = s & 0xFF
    return bytes(b)


def unpack_59(p):
    pr = ((p[4] * 256 + (p[5] & 0xF0)) >> 4)
    power = pr * 20 - 30000
    vr = ((p[5] & 0x0F) * 256 + p[6])
    ar = ((p[7] & 0x0F) * 256 + p[8])
    u_v = ((p[9] * 256 + (p[10] & 0xF0)) >> 4) * 0.1 - 100
    v_v = ((p[10] & 0x0F) * 256 + p[11]) * 0.1 - 100
    w_v = ((p[12] * 256 + (p[13] & 0xF0)) >> 4) * 0.1 - 100
    u_a = ((p[13] & 0x0F) * 256 + p[14]) * 0.1 - 100
    v_a = ((p[15] & 0x0F) * 256 + p[16]) * 0.1 - 100
    w_a = ((p[17] * 256 + (p[18] & 0xF0)) >> 4) * 0.1 - 100
    return {
        'ctrl_temp_c': p[2] * 0.75 - 50,
        'power_w': power,
        'bus_v': vr * 0.1 - 100,
        'bus_a': ar * 0.1 - 100,
        'u_v': u_v, 'v_v': v_v, 'w_v': w_v,
        'u_a': u_a, 'v_a': v_a, 'w_a': w_a,
        'motor_temp_c': p[27] * 0.75 - 50,
        'throttle_v': p[34] * 0.1,
        'speed_kmh': (p[36] & 0x01) * 256 + p[37],
    }


# ---------------- SOC → 电压（72V 系统，20S） ----------------
def pack_voltage(soc_pct):
    """72V 20S 磷酸铁锂大致区间：满 84.0 V、空 60.0 V，按 SOC 线性（够用即可）"""
    soc = max(0.0, min(100.0, float(soc_pct))) / 100.0
    return 60.0 + (84.0 - 60.0) * soc


def frames(power_w=0.0, soc_pct=88.0, speed_kmh=0, ctrl_temp=30.0, motor_temp=35.0):
    """按"控制器上报功率、计量器上报电压电流"的真实分工生成两帧。
    电流由 P=U*I 反算，电压由 SOC 决定 —— 三者天然自洽。"""
    v = pack_voltage(soc_pct)
    a = (power_w / v) if v > 1 else 0.0
    f49 = wrap(SYS_METER, pack_49(soc_pct=soc_pct, pack_v=v, pack_a=a,
                                  batt_temp_c=int(25 + soc_pct * 0.06),
                                  remain_wh=int(soc_pct * 26.0), meter_temp_c=int(ctrl_temp)))
    f59 = wrap(SYS_MCU, pack_59(ctrl_temp_c=ctrl_temp, power_w=power_w, bus_v=v, bus_a=a,
                                u_v=v / 3.0, v_v=v / 3.0, w_v=v / 3.0,
                                u_a=a / 3.0, v_a=a / 3.0, w_a=a / 3.0,
                                motor_temp_c=motor_temp, throttle_v=0.8 + min(1.2, abs(power_w) / 20000.0),
                                speed_kmh=speed_kmh))
    return f49, f59


if __name__ == '__main__':
    import sys
    print('==== 自检：编码 → 解码 → 比对 ====')
    tests = [0.0, 500.0, 3000.0, 5000.0, 12000.0, 50000.0, -500.0, -2000.0, -3000.0]
    ok = True
    for w in tests:
        f49, f59 = frames(power_w=w, soc_pct=88.0, speed_kmh=45)
        s49, p49 = unwrap(f49)
        s59, p59 = unwrap(f59)
        d49, d59 = unpack_49(p49), unpack_59(p59)
        err = abs(d59['power_w'] - w)
        flag = 'OK ' if err <= 20 else 'ERR'
        if err > 20:
            ok = False
        print('%s 设定 %8.0f W → 解码 %8d W (Δ%4d) | U=%6.2fV I=%7.2fA SOC=%5.1f%% Wh=%4d | 车速 %d'
              % (flag, w, d59['power_w'], err, d49['pack_v'], d49['pack_a'],
                 d49['soc_pct'], d49['remain_wh'], d59['speed_kmh']))
    f49, f59 = frames(power_w=5000, soc_pct=88.0, speed_kmh=45)
    print('\n59 帧:', f59.hex(' ').upper())
    print('49 帧:', '...' + f49.hex(' ').upper()[-60:])
    print('\n全部通过' if ok else '\n有超差项')
