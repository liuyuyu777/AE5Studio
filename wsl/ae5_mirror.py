#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""极核投屏接收端（兼容 ZYNPG_JH / ZEENO 的 10930 投屏协议）。

协议角色：
  - 手机（ZEENO）先连本机 TCP 10930，发 0x70000010 探针；
  - 本端回 0x70000011 {"status":true}，然后反向连接手机监听的
    10922(会话控制) / 10711(媒体控制) / 10710(视频数据)；
  - 会话控制：0x10010 取 RSA2048 身份签名，0x20000 启动投屏；
  - 媒体控制：0x10 回显 HUID 签名并协商 1024x600，0x70 启动媒体；
  - 视频通道：本端发 0x72 拉帧，手机回 H.264 Annex B 帧；
    第一帧包前有 8 字节 0 前缀，随后 u32 LE 长度 + 访问单元，后续只有长度 + 访问单元。

解码用系统自带 ffmpeg，输出视频层的 1024x488 BGRA 裸帧（手机端把 1024x488
有效画布放在 1024x600 码流的 y=56..543 区域，正好等于固件 EasyConnectModule
通过 DisplayControl::setDisplayRect(0,56,1024,488) 指定的硬件视频层矩形），
再写入共享内存视频层 tmp/ae5.video；由固件显示的 shim 视频层按 UI 图层合成，
后端不再整帧覆盖固件画面。
"""

import base64
import json
import mmap
import os
import random
import shutil
import socket
import struct
import subprocess
import threading
import time

WIDTH = 1024
HEIGHT = 600
# 固件 EasyConnectModuleImpl::setVideoSrc() 下发的硬件视频层矩形：QRect(0,56,1024,488)
VIDEO_W = 1024
VIDEO_H = 488
VIDEO_CROP_Y = 56
FPS = 30
MIRROR_PORT = 10930
CONTROL_PORT = 10922
AUX_PORT = 10711
VIDEO_PORT = 10710
FRAME_BYTES = VIDEO_W * VIDEO_H * 4

# 模拟器显示控制器视频层共享内存（由 propshack 显示层合成到 fb0）
VIDEO_PLANE_MAGIC = 0x56494450
VIDEO_PLANE_HDR = 4096
VIDEO_PLANE_SLOT = WIDTH * HEIGHT * 4
VIDEO_PLANE_PATH = os.environ.get('AE5_VIDEO_PLANE') or '/root/ae5/root/tmp/ae5.video'


class VideoPlane:
    """把解码后的手机帧写进模拟器“硬件视频层”双缓冲共享内存。

    布局（小端 u32）：
      0 magic  4 version  8 seq  12 width  16 height  20 stride
      24 format(BGRA=1)  28 active  32 black
      4096 起为两个 1024x600x4 的帧槽，槽位 = seq & 1。
    写入时先写非当前槽，再更新几何字段，最后写 seq；显示层 shim 读 seq 与槽位。
    """

    def __init__(self, path=None):
        self.path = path or VIDEO_PLANE_PATH
        self.fd = None
        self.mm = None
        self.seq = 0
        self.lock = threading.Lock()
        self._open()

    def _open(self):
        try:
            os.makedirs(os.path.dirname(self.path), exist_ok=True)
            self.fd = os.open(self.path, os.O_RDWR | os.O_CREAT, 0o644)
            need = VIDEO_PLANE_HDR + 2 * VIDEO_PLANE_SLOT
            if os.fstat(self.fd).st_size != need:
                os.ftruncate(self.fd, need)
            self.mm = mmap.mmap(self.fd, need, mmap.MAP_SHARED,
                                mmap.PROT_READ | mmap.PROT_WRITE)
            struct.pack_into('<IIIIIIIII', self.mm, 0,
                             VIDEO_PLANE_MAGIC, 1, self.seq, VIDEO_W, VIDEO_H,
                             VIDEO_W * 4, 1, 0, 1)
        except Exception:
            self.mm = None
            if self.fd is not None:
                try:
                    os.close(self.fd)
                except Exception:
                    pass
                self.fd = None

    def _path_current_locked(self):
        """当前打开的共享内存文件是否仍是路径上的那个 inode（ROOT 被重刷后会变）。"""
        if self.mm is None or self.fd is None:
            return False
        try:
            a = os.fstat(self.fd)
            b = os.stat(self.path)
        except OSError:
            return False
        need = VIDEO_PLANE_HDR + 2 * VIDEO_PLANE_SLOT
        return (a.st_dev == b.st_dev and a.st_ino == b.st_ino and
                a.st_size == need and b.st_size == need)

    def _reopen_locked(self):
        """路径被删/被重建（刷固件会整个替换 ROOT）时，重新打开新文件。"""
        try:
            if self.mm is not None:
                self.mm.close()
        except Exception:
            pass
        self.mm = None
        if self.fd is not None:
            try:
                os.close(self.fd)
            except Exception:
                pass
            self.fd = None
        self._open()

    def ensure_current(self):
        with self.lock:
            if self._path_current_locked():
                return True
            self._reopen_locked()
            return self.mm is not None

    def ok(self):
        return self._path_current_locked()

    def write_frame(self, frame):
        if len(frame) != FRAME_BYTES:
            return False
        with self.lock:
            if not self._path_current_locked():
                self._reopen_locked()
            if self.mm is None:
                return False
            self.seq = (self.seq + 1) & 0xffffffff
            if self.seq == 0:
                self.seq = 1
            slot = self.seq & 1
            off = VIDEO_PLANE_HDR + slot * VIDEO_PLANE_SLOT
            self.mm[off:off + FRAME_BYTES] = frame
            struct.pack_into('<IIII', self.mm, 12, VIDEO_W, VIDEO_H, VIDEO_W * 4, 1)
            struct.pack_into('<II', self.mm, 28, 1, 0)   # active=1, black=0
            struct.pack_into('<I', self.mm, 8, self.seq)
        return True

    def disable(self):
        with self.lock:
            if not self._path_current_locked():
                self._reopen_locked()
            if self.mm is None:
                return
            try:
                struct.pack_into('<II', self.mm, 28, 0, 1)  # active=0, black=1
            except Exception:
                pass

    def close(self):
        with self.lock:
            try:
                if self.mm is not None and self._path_current_locked():
                    struct.pack_into('<II', self.mm, 28, 0, 1)
            except Exception:
                pass
            try:
                if self.mm is not None:
                    self.mm.close()
            except Exception:
                pass
            self.mm = None
            if self.fd is not None:
                try:
                    os.close(self.fd)
                except Exception:
                    pass
                self.fd = None


def _recv_exact(sock, n, timeout=None):
    """收满 n 字节；timeout 是总超时（None=一直等，靠对端关闭/本端 close 唤醒）。"""
    buf = bytearray()
    deadline = (time.time() + timeout) if timeout is not None else None
    sock.settimeout(0.25)
    while len(buf) < n:
        if deadline is not None and time.time() >= deadline:
            raise TimeoutError('recv timeout after %d/%d bytes' % (len(buf), n))
        try:
            chunk = sock.recv(n - len(buf))
        except socket.timeout:
            continue
        except OSError as e:
            raise EOFError('socket closed: %s' % e)
        if not chunk:
            raise EOFError('peer closed')
        buf += chunk
    return bytes(buf)


def control_frame(cmd, ident=0, payload=b''):
    size = 16 + len(payload)
    return struct.pack('<IIII', cmd & 0xffffffff, size, (cmd ^ size) & 0xffffffff,
                       ident & 0xffffffff) + payload


def read_control(sock, timeout=None):
    hdr = _recv_exact(sock, 16, timeout)
    cmd, size, check, ident = struct.unpack('<IIII', hdr)
    if size < 16 or size > 65536 or check != ((cmd ^ size) & 0xffffffff):
        raise ValueError('bad control header cmd=0x%08x size=%d' % (cmd, size))
    payload = _recv_exact(sock, size - 16, timeout) if size > 16 else b''
    return cmd, ident, payload


def aux_frame(cmd, payload=b'', token=0):
    return struct.pack('<HHI', cmd & 0xffff, len(payload), token & 0xffffffff) + payload


def read_aux(sock, timeout=None):
    hdr = _recv_exact(sock, 8, timeout)
    cmd, length, token = struct.unpack('<HHI', hdr)
    if length > 8192:
        raise ValueError('aux frame too long: %d' % length)
    payload = _recv_exact(sock, length, timeout) if length else b''
    return cmd, token, payload


def _json_payload(data):
    data = bytes(data or b'').rstrip(b'\x00')
    if not data:
        return {}
    try:
        obj = json.loads(data.decode('utf-8', 'replace'))
        return obj if isinstance(obj, dict) else {}
    except ValueError:
        return {}


class ControlChannel:
    """控制通道读写分离：后台收帧，请求按响应命令号匹配。"""

    def __init__(self, sock, on_event=None, on_log=None):
        self.sock = sock
        self.lock = threading.Lock()
        self.pending = {}
        self.closed = False
        self.events = []
        self.on_event = on_event
        self.on_log = on_log or (lambda s: None)
        self.reader = threading.Thread(target=self._read_loop, daemon=True)
        self.reader.start()

    def _read_loop(self):
        try:
            while not self.closed:
                cmd, ident, payload = read_control(self.sock, timeout=None)
                with self.lock:
                    q = self.pending.get(cmd)
                    if q is not None:
                        self.pending.pop(cmd, None)
                        try:
                            q.put_nowait((cmd, ident, payload))
                        except Exception:
                            pass
                        continue
                obj = _json_payload(payload)
                self.events.append((time.time(), cmd, payload))
                if len(self.events) > 80:
                    self.events = self.events[-80:]
                self.on_log('控制通知 0x%08x payload=%s' % (cmd, (json.dumps(obj, ensure_ascii=False)
                                                              if obj else payload[:64].hex())))
                if self.on_event:
                    try:
                        self.on_event(cmd, ident, payload)
                    except Exception:
                        pass
        except (EOFError, OSError, ValueError) as e:
            if not self.closed:
                self.on_log('控制通道结束：%s' % e)
                self.closed = True

    def send(self, cmd, payload=b'', ident=0):
        data = control_frame(cmd, ident, payload)
        with self.lock:
            self.sock.sendall(data)

    def request(self, cmd, payload=b'', ident=0, timeout=5.0, expect=None):
        expect = expect if expect is not None else ((cmd + 1) & 0xffffffff)
        q = __import__('queue').Queue(maxsize=2)
        with self.lock:
            self.pending[expect] = q
        self.send(cmd, payload, ident)
        try:
            rcmd, rident, rpayload = q.get(timeout=timeout)
            return rcmd, rident, rpayload
        finally:
            with self.lock:
                self.pending.pop(expect, None)

    def close(self):
        self.closed = True
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass


class MirrorSession:
    def __init__(self, receiver, peer_ip, announce_sock):
        self.receiver = receiver
        self.peer_ip = peer_ip
        self.announce_sock = announce_sock
        self.closed = threading.Event()
        self.ctrl = None
        self.aux_sock = None
        self.video_sock = None
        self.ffmpeg = None
        self.source_mode = 'mirror'
        self.cl_scale_pct = 100
        self.cl_off_x = 0
        self.cl_off_y = 0
        self.cl_fill = False
        self.signed_huid = b''
        self.huid = ''
        self.notifications = {}
        self.started_event = threading.Event()
        self.log = receiver.log
        self.t0 = time.time()
        self.frames_received = 0
        self.video_thread = None
        self.decoder_thread = None
        self.stderr_thread = None
        self.decoder_err = []

    # ---------- 网络小工具 ----------
    def _connect_phone(self, port, timeout=4.0):
        deadline = time.time() + timeout
        last = None
        while time.time() < deadline and not self.closed.is_set():
            try:
                s = socket.create_connection((self.peer_ip, port), timeout=1.0)
                s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                s.settimeout(None)
                return s
            except OSError as e:
                last = e
                time.sleep(0.12)
        raise OSError('反向连接 %s:%d 失败：%s' % (self.peer_ip, port, last))

    def _on_ctrl_event(self, cmd, ident, payload):
        obj = _json_payload(payload)
        self.notifications[cmd] = obj if obj else payload
        if cmd == 0x20590 and int(obj.get('control', 1)) == 1:
            self.started_event.set()
        if cmd == 0x20590 and int(obj.get('control', 1)) == 0:
            self.log('手机通知停止投屏')
            self.close()

    # ---------- 主流程 ----------
    def run(self):
        self.got_probe = False
        try:
            self._announce()
            self._connect_channels()
            self._control_handshake()
            self._aux_handshake()
            self._start_decoder()
            self._video_loop()
        except Exception as e:
            if not self.closed.is_set() and self.got_probe:
                self.receiver.set_error(str(e))
                self.log('投屏会话失败：%s' % e)
            elif not self.closed.is_set():
                self.log('探测连接关闭（未收到投屏请求）')
        finally:
            self.close()
            if self.receiver.session is self:
                self.receiver.session = None
            self.receiver.session_closed(self)

    def _announce(self):
        try:
            cmd, ident, payload = read_control(self.announce_sock, timeout=6.0)
            if cmd != 0x70000010:
                raise ValueError('探针命令不是 0x70000010：0x%08x' % cmd)
            self.got_probe = True
            info = _json_payload(payload)
            mode = str(info.get('mode') or 'mirror').lower()
            self.source_mode = mode if mode in ('mirror', 'carlife') else 'mirror'
            try:
                pct = int(float(info.get('carlifeScale', 100)))
            except (TypeError, ValueError):
                pct = 100
            self.cl_scale_pct = max(60, min(200, pct))
            try:
                ox = int(float(info.get('carlifeOffsetX', 0)))
            except (TypeError, ValueError):
                ox = 0
            try:
                oy = int(float(info.get('carlifeOffsetY', 0)))
            except (TypeError, ValueError):
                oy = 0
            self.cl_off_x = max(-400, min(400, ox))
            self.cl_off_y = max(-244, min(244, oy))
            fill = info.get('carlifeFill', False)
            if isinstance(fill, str):
                fill = fill.strip().lower() in ('1', 'true', 'yes', 'on')
            self.cl_fill = bool(fill)
            if self.source_mode == 'carlife':
                self.log('手机探针：CarLife 模式，来源 %s；画面调节 缩放 %d%% 水平 %+d 垂直 %+d %s' % (
                    self.peer_ip, self.cl_scale_pct, self.cl_off_x, self.cl_off_y,
                    '铺满' if self.cl_fill else '适应'))
            else:
                self.log('收到手机探针：%s，来源 %s' % (json.dumps(info, ensure_ascii=False), self.peer_ip))
            reply = json.dumps({'status': True}, separators=(',', ':')).encode()
            self.announce_sock.sendall(control_frame(0x70000011, ident, reply))
            try:
                self.announce_sock.close()
            except OSError:
                pass
        except (EOFError, TimeoutError, ConnectionResetError, BrokenPipeError):
            # 端口扫描/普通 TCP 探测没有发协议帧，静默忽略即可
            self.got_probe = False
            raise EOFError('announce closed before probe')

    def _connect_channels(self):
        self.ctrl_sock = self._connect_phone(CONTROL_PORT)
        self.aux_sock = self._connect_phone(AUX_PORT)
        self.video_sock = self._connect_phone(VIDEO_PORT)
        for s in (self.ctrl_sock, self.aux_sock, self.video_sock):
            try:
                s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            except OSError:
                pass
        self.ctrl = ControlChannel(self.ctrl_sock, on_event=self._on_ctrl_event, on_log=self.log)
        self.log('已反向连接手机 %s：控制 10922 / 媒体 10711 / 视频 10710' % self.peer_ip)

    def _control_handshake(self):
        huid = 'AE5SIM-%08X%08X' % (random.getrandbits(32), random.getrandbits(32))
        self.huid = huid
        payload = json.dumps({'HUName': 'AE5-DASH', 'HUID': huid},
                             separators=(',', ':')).encode()
        cmd, _, rp = self.ctrl.request(0x10010, payload, ident=1, timeout=6.0)
        if cmd != 0x10011:
            raise ValueError('0x10010 回复命令异常：0x%08x' % cmd)
        obj = _json_payload(rp)
        enc = obj.get('encryptedHUID')
        if not isinstance(enc, str) or not enc:
            raise ValueError('手机身份回复缺少 encryptedHUID')
        try:
            self.signed_huid = base64.b64decode(enc)
        except Exception as e:
            raise ValueError('encryptedHUID base64 无效：%s' % e)
        self.log('手机身份：%s / %s，签名 %d 字节' % (
            obj.get('phoneBrand', '?'), obj.get('phoneModel', '?'), len(self.signed_huid)))

        # 时间同步（手机侧必须能回 0x10451，回错了也不影响主要投屏，但按原厂顺序走一遍）
        try:
            self.ctrl.request(0x10450, b'', ident=2, timeout=4.0)
        except Exception as e:
            self.log('时间同步请求无响应（继续）：%s' % e)

        # 触发手机进入投屏：手机会回 0x20001，随后主动发 0x204c0/0x20020/0x20030/
        # 0x20050/0x205a0/0x20590 一串状态通知，并启动 0x70000000 心跳。
        try:
            self.ctrl.request(0x20000, b'', ident=3, timeout=5.0)
        except Exception as e:
            self.log('0x20000 投屏启动回复超时（继续看通知）：%s' % e)
        self.started_event.wait(timeout=3.0)
        self.log('手机已进入投屏状态：%s' % ('是' if self.started_event.is_set() else '未收到 0x20590，按继续处理'))

    def _aux_roundtrip(self, cmd, payload=b'', expect=None, timeout=5.0, token=0):
        expect = expect if expect is not None else ((cmd + 1) & 0xffff)
        self.aux_sock.sendall(aux_frame(cmd, payload, token))
        rcmd, rtoken, rpayload = read_aux(self.aux_sock, timeout=timeout)
        if rcmd != expect:
            raise ValueError('媒体通道 0x%04x 预期回 0x%04x，收到 0x%04x' % (cmd, expect, rcmd))
        return rpayload

    def _aux_handshake(self):
        # 极核媒体配置：前 32 字节里前 4 字节是宽高（小端），32 字节后回显 HUID 签名
        header = struct.pack('<HH', WIDTH, HEIGHT) + b'\x00' * 28
        rp = self._aux_roundtrip(0x10, header + self.signed_huid, timeout=6.0)
        if len(rp) >= 8:
            proto, w, h = struct.unpack('<IHH', rp[:8])
            self.log('媒体配置应答：proto=%s %dx%d' % (proto, w, h))
        else:
            self.log('媒体配置应答长度异常：%s' % rp.hex())

        self._aux_roundtrip(0x70, b'', timeout=5.0)
        self.log('媒体启动应答 0x71，等待手机首帧/拉帧')

        # 原厂仪表通常会问这两项；手机按固定格式回，不影响推流
        try:
            rp = self._aux_roundtrip(0x30, b'', timeout=3.0)
            self.log('0x30 应答：%s' % rp.hex())
        except Exception as e:
            self.log('0x30 可选握手忽略：%s' % e)
        try:
            rp = self._aux_roundtrip(0x60, b'', timeout=3.0)
            self.log('0x60 应答：%s' % _json_payload(rp))
        except Exception as e:
            self.log('0x60 可选握手忽略：%s' % e)

    # ---------- H.264 / ffmpeg ----------
    def _build_carlife_vf(self):
        """CarLife 画布 → 固件视频层 1024x488：支持手机端调节的缩放/偏移/铺满。"""
        if self.cl_fill:
            base = ('scale=1024:488:force_original_aspect_ratio=increase,'
                    'crop=1024:488')
        else:
            base = ('scale=1024:488:force_original_aspect_ratio=decrease,'
                    'pad=1024:488:(ow-iw)/2:(oh-ih)/2:black')
        scale = max(0.60, min(2.00, self.cl_scale_pct / 100.0))
        ox = max(-400, min(400, int(self.cl_off_x)))
        oy = max(-244, min(244, int(self.cl_off_y)))
        sw = max(2, int(round(VIDEO_W * scale)) & ~1)
        sh = max(2, int(round(VIDEO_H * scale)) & ~1)
        if sw == VIDEO_W and sh == VIDEO_H and ox == 0 and oy == 0:
            return base
        # 放大到 sw x sh 后放进足够大的黑色画布，再按偏移裁回 1024x488；
        # 正偏移 = 画面向右/向下移动（裁剪窗口相应左移/上移）。
        cw = max(sw, VIDEO_W + 2 * abs(ox))
        ch = max(sh, VIDEO_H + 2 * abs(oy))
        if cw & 1:
            cw += 1
        if ch & 1:
            ch += 1
        cx = (cw - VIDEO_W) // 2 - ox
        cy = (ch - VIDEO_H) // 2 - oy
        parts = [base]
        if sw != VIDEO_W or sh != VIDEO_H:
            parts.append('scale=%d:%d' % (sw, sh))
        if cw != sw or ch != sh:
            parts.append('pad=%d:%d:(ow-iw)/2:(oh-ih)/2:black' % (cw, ch))
        parts.append('crop=%d:%d:%d:%d' % (VIDEO_W, VIDEO_H, cx, cy))
        return ','.join(parts)

    def _start_decoder(self):
        ffmpeg = shutil.which('ffmpeg') or '/usr/bin/ffmpeg'
        if self.source_mode == 'carlife':
            # CarLife 是手机车联组件自己的 H.264 画布（常见 848x480，或按请求返回
            # 1024x488）。默认等比缩放并居中放进固件视频层 1024x488；手机端可再调
            # 缩放/水平偏移/垂直偏移/铺满（适应留黑边 or 等比裁边填满）。
            vf = self._build_carlife_vf()
            self.log('CarLife 画面滤镜：%s' % vf)
        else:
            # 手机码流 1024x600：y=56..543 是 1024x488 有效画布（手机端按固件
            # DisplayControl 的视频层矩形渲染）。解码只做 1:1 裁剪，不二次缩放，
            # 避免文字经过 scale+pad 再次变糊。
            vf = 'crop=%d:%d:0:%d' % (VIDEO_W, VIDEO_H, VIDEO_CROP_Y)
        cmd = [
            ffmpeg, '-hide_banner', '-loglevel', 'error',
            # 实测 ffmpeg 4.4 在 -fflags nobuffer 下遇到部分合法 H.264 流（如 CarLife
            # 848x480 车联组件的输出）会 0 帧输出；去掉 nobuffer，改用 -flags low_delay
            # + 小探测窗口，既保持低延迟又能稳定解出首帧。
            '-flags', 'low_delay',
            '-analyzeduration', '0', '-probesize', '1024', '-fpsprobesize', '0',
            '-f', 'h264', '-i', 'pipe:0',
            '-an', '-sn', '-dn',
            '-vf', vf,
            # 注意：ffmpeg 4.4 在 -fflags nobuffer 下给 rawvideo 输出加 -threads
            # 会导致 0 帧输出（实测），这里用默认线程参数。
            '-pix_fmt', 'bgra',
            '-f', 'rawvideo', 'pipe:1',
        ]
        self.ffmpeg = subprocess.Popen(
            cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            bufsize=0)
        self.decoder_thread = threading.Thread(target=self._decoder_loop, daemon=True)
        self.decoder_thread.start()
        self.stderr_thread = threading.Thread(target=self._decoder_stderr, daemon=True)
        self.stderr_thread.start()
        self.log('H.264 解码器已启动')

    def _decoder_stderr(self):
        try:
            while not self.closed.is_set() and self.ffmpeg:
                line = self.ffmpeg.stderr.readline()
                if not line:
                    break
                text = line.decode('utf-8', 'replace').strip()
                if text:
                    self.decoder_err.append(text)
                    if len(self.decoder_err) > 30:
                        self.decoder_err = self.decoder_err[-30:]
                    if len(self.decoder_err) <= 3:
                        self.log('ffmpeg: %s' % text[:200])
        except Exception:
            pass

    def _decoder_loop(self):
        try:
            out = self.ffmpeg.stdout
            buf = bytearray()
            while not self.closed.is_set():
                chunk = out.read(65536)
                if not chunk:
                    break
                buf += chunk
                while len(buf) >= FRAME_BYTES:
                    frame = bytes(buf[:FRAME_BYTES])
                    del buf[:FRAME_BYTES]
                    self.receiver.set_frame(frame)
        except Exception as e:
            if not self.closed.is_set():
                self.log('解码输出线程结束：%s' % e)

    def _feed_decoder(self, access_unit):
        if not access_unit or self.ffmpeg is None:
            return
        try:
            # Popen(bufsize=0) 的 stdin 是裸 FileIO：大帧（关键帧）一次 write
            # 可能只写进 64KB 管道缓冲的一部分，返回值 < len 时必须循环补写。
            view = memoryview(access_unit)
            while view:
                n = self.ffmpeg.stdin.write(view)
                if not n:
                    raise OSError('ffmpeg stdin 写入返回 0')
                view = view[n:]
        except (BrokenPipeError, OSError) as e:
            raise OSError('写入 ffmpeg 失败：%s' % e)

    def _send_pull(self):
        """在视频通道发 0x72 空载荷拉帧请求。"""
        self.video_sock.sendall(aux_frame(0x72, b'', 0))

    def _video_loop(self):
        # 首帧：手机在收到 0x72 前可能先主动发一帧占位；两种顺序都兼容。
        # 先发一个拉帧请求，手机处理完首帧后会立刻读到它。
        self._send_pull()
        first = True
        while not self.closed.is_set():
            try:
                if first:
                    hdr = _recv_exact(self.video_sock, 12, timeout=20.0)
                    if hdr[:8] != b'\x00' * 8:
                        self.log('提示：首帧前缀非全 0：%s' % hdr[:8].hex())
                    length = struct.unpack('<I', hdr[8:12])[0]
                    first = False
                else:
                    hdr = _recv_exact(self.video_sock, 4, timeout=20.0)
                    length = struct.unpack('<I', hdr)[0]
                if length < 4 or length > 8 * 1024 * 1024:
                    raise ValueError('视频帧长度异常：%d' % length)
                au = _recv_exact(self.video_sock, length, timeout=10.0)
            except (TimeoutError, EOFError) as e:
                if not self.closed.is_set():
                    raise IOError('等待手机视频帧失败：%s' % e)
                break
            if not au.startswith(b'\x00\x00\x00\x01'):
                # 有些实现会多给 00 00 01 或填充；不强求，交给 ffmpeg
                pass
            self.frames_received += 1
            self.receiver.note_video_frame(self, len(au))
            self._feed_decoder(au)
            # 每收到一帧再拉下一帧；真手机自己会按目标帧率节流，这里只兜底限速
            # （避免测试源/异常源无节制灌帧把解码器打满）。
            now = time.time()
            if getattr(self, '_last_pull_t', 0.0) and now - self._last_pull_t < 1.0 / 60.0:
                self.closed.wait(1.0 / 60.0 - (now - self._last_pull_t))
            self._last_pull_t = time.time()
            try:
                self._send_pull()
            except OSError:
                break

    def close(self):
        if self.closed.is_set():
            return
        self.closed.set()
        try:
            if self.ctrl:
                # 通知手机关闭投屏（与 ZEENO close 的 0x20590 control=0 对应）
                try:
                    self.ctrl.send(0x20590, json.dumps({'control': 0}).encode(), 0xffffffff)
                except Exception:
                    pass
                self.ctrl.close()
        except Exception:
            pass
        for s in (self.announce_sock, self.aux_sock, self.video_sock):
            try:
                if s:
                    s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                if s:
                    s.close()
            except OSError:
                pass
        if self.ffmpeg:
            try:
                self.ffmpeg.terminate()
            except Exception:
                pass
            try:
                self.ffmpeg.wait(timeout=1.0)
            except Exception:
                try:
                    self.ffmpeg.kill()
                except Exception:
                    pass
            self.ffmpeg = None
        self.log('投屏会话已结束（收到 %d 帧）' % self.frames_received)


class ProjectionReceiver:
    def __init__(self, port=MIRROR_PORT, log=None):
        self.port = port
        self.log = log or (lambda s: print('[mirror] %s' % s, flush=True))
        self.lock = threading.Lock()
        self.server_sock = None
        self.server_thread = None
        self.running = False
        self.session = None
        self.seq = 0
        self.frame = None
        self.frame_t = 0.0
        self.frame_count = 0
        self.frame_times = []
        self.video_frames = 0
        self.video_times = []
        self.last_error = ''
        self.last_peer = ''
        self.video_plane = VideoPlane()

    def start(self):
        with self.lock:
            if self.running:
                return True
        try:
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(('0.0.0.0', self.port))
            srv.listen(8)
            srv.settimeout(0.5)
        except OSError as e:
            self.last_error = '监听 %d 失败：%s' % (self.port, e)
            self.log(self.last_error)
            return False
        with self.lock:
            self.server_sock = srv
            self.running = True
        self.server_thread = threading.Thread(target=self._accept_loop, daemon=True)
        self.server_thread.start()
        self.log('极核投屏接收端已监听 0.0.0.0:%d（ZEEHO / ZYNPG_JH 协议）' % self.port)
        if self.video_plane.ok():
            self.log('视频层共享内存就绪：%s（固件层合成，后端不再覆盖整帧）' % self.video_plane.path)
        else:
            self.log('警告：视频层共享内存 %s 打开失败' % self.video_plane.path)
        return True

    def stop(self):
        with self.lock:
            self.running = False
            srv, self.server_sock = self.server_sock, None
            sess, self.session = self.session, None
        if srv:
            try:
                srv.close()
            except OSError:
                pass
        if sess:
            sess.close()
        with self.lock:
            self.frame = None
            self.frame_t = 0.0
            self.last_peer = ''
        if self.video_plane.ok():
            self.video_plane.disable()

    def set_error(self, text):
        self.last_error = str(text)
        self.log('错误：%s' % text)

    def _accept_loop(self):
        while True:
            with self.lock:
                if not self.running or not self.server_sock:
                    return
                srv = self.server_sock
            try:
                conn, addr = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            threading.Thread(target=self._handle_announce, args=(conn, addr), daemon=True).start()

    def _read_peer_ip(self, conn, fallback):
        """支持 Windows 前端转发的 PROXY 协议头，拿到手机真实 IP。"""
        try:
            conn.settimeout(5.0)
            head = b''
            while len(head) < 6:
                try:
                    chunk = conn.recv(6, socket.MSG_PEEK)
                except socket.timeout:
                    break
                if not chunk:
                    break
                head = chunk[:6]
                if len(head) >= 6:
                    break
                time.sleep(0.02)
            if head.startswith(b'PROXY '):
                line = b''
                while b'\n' not in line and len(line) < 256:
                    c = conn.recv(1)
                    if not c:
                        break
                    line += c
                parts = line.decode('latin1', 'replace').strip().split()
                if len(parts) >= 3 and parts[0] == 'PROXY':
                    return parts[2]
        except OSError:
            pass
        finally:
            try:
                conn.settimeout(None)
            except OSError:
                pass
        return fallback

    def _handle_announce(self, conn, addr):
        peer_ip = self._read_peer_ip(conn, addr[0])
        with self.lock:
            old = self.session
            self.session = None
            self.last_peer = peer_ip
            self.last_error = ''
        if old:
            self.log('新手机连接，结束旧投屏会话 %s' % old.peer_ip)
            old.close()
        sess = MirrorSession(self, peer_ip, conn)
        with self.lock:
            if not self.running:
                conn.close()
                return
            self.session = sess
        self.log('手机 %s 请求投屏，开始协商' % peer_ip)
        sess.run()

    def session_closed(self, sess):
        with self.lock:
            if self.session is None:
                self.frame = None
                self.frame_t = 0.0
        if self.session is None and self.video_plane.ok():
            self.video_plane.disable()

    def note_video_frame(self, sess, size):
        now = time.time()
        with self.lock:
            self.video_frames += 1
            self.video_times.append(now)
            self.video_times = self.video_times[-60:]

    def set_frame(self, data):
        if len(data) != FRAME_BYTES:
            return
        now = time.time()
        # 不做 ok() 预判：ROOT 被刷机替换后文件会消失，write_frame 内部会自动重开新路径。
        self.video_plane.write_frame(data)
        with self.lock:
            self.seq += 1
            self.frame = data
            self.frame_t = now
            self.frame_count += 1
            self.frame_times.append(now)
            self.frame_times = [t for t in self.frame_times if now - t <= 3.0]

    def latest_frame(self, max_age=1.5):
        now = time.time()
        with self.lock:
            if not self.frame or now - self.frame_t > max_age:
                return None
            return self.seq, VIDEO_W, VIDEO_H, self.frame

    def active(self):
        return self.latest_frame() is not None

    def status(self):
        now = time.time()
        with self.lock:
            fr = self.frame_times[-60:]
            vr = self.video_times[-60:]
            fps = 0.0
            if len(fr) >= 2 and fr[-1] > fr[0]:
                fps = (len(fr) - 1) / (fr[-1] - fr[0])
            vfps = 0.0
            if len(vr) >= 2 and vr[-1] > vr[0]:
                vfps = (len(vr) - 1) / (vr[-1] - vr[0])
            return {
                'ok': True,
                'running': bool(self.running),
                'port': self.port,
                'active': bool(self.frame and now - self.frame_t <= 1.5),
                'peer': self.last_peer or None,
                'session': bool(self.session and not self.session.closed.is_set()),
                'width': WIDTH, 'height': HEIGHT,
                'video_width': VIDEO_W, 'video_height': VIDEO_H,
                'video_layer': bool(self.video_plane.ok()),
                'video_layer_path': self.video_plane.path if self.video_plane.ok() else None,
                'frames_decoded': self.frame_count,
                'frames_video': self.video_frames,
                'fps': round(fps, 1),
                'video_fps': round(vfps, 1),
                'last_frame_age': round(now - self.frame_t, 2) if self.frame_t else None,
                'last_error': self.last_error or None,
                'protocol': 'zeeho-zynpg-jh',
            }


# 后端进程内共享实例
RECEIVER = None


def start(port=MIRROR_PORT, log=None):
    global RECEIVER
    if RECEIVER is None:
        RECEIVER = ProjectionReceiver(port=port, log=log)
    return RECEIVER.start()


def get_receiver():
    return RECEIVER


def ensure_video_plane():
    """确保 tmp/ae5.video 出现在当前 ROOT（刷机替换 ROOT 后调用，shim 才能映射到）。"""
    if RECEIVER is None:
        try:
            start()
        except Exception:
            return False
    return RECEIVER.video_plane.ensure_current() if RECEIVER is not None else False


def stop():
    if RECEIVER:
        RECEIVER.stop()


def status():
    if RECEIVER:
        return RECEIVER.status()
    return {'ok': False, 'running': False, 'error': 'mirror receiver not initialized'}


def latest_frame(max_age=1.5):
    if RECEIVER:
        return RECEIVER.latest_frame(max_age=max_age)
    return None