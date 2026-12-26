#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""AE5 仪表 WiFi OTA 协议的模拟器端实现。

协议来源（两份参考客户端，10 字节头完全一致）：
  - GitHub yin-john/AE5I-OTA-Tool（AE5I-OTA-Tool）
  - Zeeno OTA 刷机工具 1.0.0（反编译 KeyOtaProtocol / KeyOtaEngine）

帧格式（全部大端）：
    magic  : 2 字节 00 00
    cmd    : 4 字节 uint32
    length : 4 字节 uint32
    payload: length 字节

模拟器在 Windows 侧监听 TCP 10086，接收手机 App 推来的 GEMINI 固件包：
  1. 按 App 的节奏完成 VERSION / OTA_PREPARE / OTA_START /
     OTA_PROGRESS / OTA_VERIFY / OTA_END 握手与传输；
  2. 收到分片写入沙盒暂存文件，OTA_VERIFY 时核对大小 / MD5 / 包头；
  3. OTA_END 后回调 Studio，由 Studio 用模拟器自己的刷入流程把新固件
     解到 WSL 的模拟根目录并重新启动虚拟仪表（只在模拟器沙盒内操作，
     不涉及任何真机或系统刷写）。

兼容两种客户端顺序：
  - Zeeno APK：PREPARE("GEMINI_PACK.BIN:<size>") -> START("GEMINI_PACK.BIN")
               -> PROGRESS... -> VERIFY -> END（可分开两次连接，第二次只发 END）
  - Swift 仓库：START(<json {size,md5,name,type}>) -> 等 PREPARE
               -> PROGRESS... -> END -> 等 VERIFY
"""

import hashlib
import json
import os
import socket
import struct
import threading
import time

CMD_VERSION = 0x10000001
CMD_LOG = 0x10000002
CMD_OTA_START = 0x10000003
CMD_OTA_PREPARE = 0x10000004
CMD_OTA_PROGRESS = 0x10000005
CMD_OTA_VERIFY = 0x10000006
CMD_OTA_END = 0x10000007
CMD_OTA_CANCEL = 0x10000043

CMD_NAMES = {
    CMD_VERSION: "VERSION",
    CMD_LOG: "LOG",
    CMD_OTA_START: "OTA_START",
    CMD_OTA_PREPARE: "OTA_PREPARE",
    CMD_OTA_PROGRESS: "OTA_PROGRESS",
    CMD_OTA_VERIFY: "OTA_VERIFY",
    CMD_OTA_END: "OTA_END",
    CMD_OTA_CANCEL: "OTA_CANCEL",
}
HEADER_SIZE = 10
MAX_FRAME = 16 * 1024 * 1024
DEFAULT_PORT = 10086
PUSH_NAME = "GEMINI_PACK.BIN"
CHUNK_SIZE = 4096


def cmd_name(cmd):
    return CMD_NAMES.get(cmd, "0x%08x" % cmd)


def encode_frame(cmd, payload=b""):
    if payload is None:
        payload = b""
    if isinstance(payload, str):
        payload = payload.encode("utf-8")
    return b"\x00\x00" + struct.pack(">II", cmd & 0xFFFFFFFF, len(payload)) + payload


def _read_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


def read_frame(sock):
    """读一帧。对端正常关闭返回 None；超时会抛 socket.timeout。"""
    hdr = _read_exact(sock, HEADER_SIZE)
    if hdr is None:
        return None
    if hdr[0] != 0 or hdr[1] != 0:
        raise ValueError("bad frame magic: %02x %02x" % (hdr[0], hdr[1]))
    cmd, ln = struct.unpack(">II", hdr[2:10])
    if ln > MAX_FRAME:
        raise ValueError("frame too large: %d" % ln)
    payload = b""
    if ln:
        payload = _read_exact(sock, ln)
        if payload is None:
            return None
    return cmd, payload


def read_frame_or_none(sock, timeout=3.0):
    old = sock.gettimeout()
    try:
        sock.settimeout(timeout)
        return read_frame(sock)
    except (socket.timeout, OSError, ValueError):
        return None
    finally:
        try:
            sock.settimeout(old)
        except OSError:
            pass


def inspect_pack(path):
    """轻量校验 GEMINI 固件包：包大小、包头魔数、版本串、整包 MD5。"""
    size = os.path.getsize(path)
    h = hashlib.md5()
    head = b""
    with open(path, "rb") as f:
        first = f.read(128)
        head = first
        h.update(first)
        while True:
            b = f.read(4 << 20)
            if not b:
                break
            h.update(b)
    md5 = h.hexdigest()
    info = {"ok": False, "size": size, "md5": md5, "version": "?", "error": ""}
    if size < 1024 * 1024:
        info["error"] = "固件包太小（%d 字节）" % size
        return info
    if head[:6] != b"GEMINI":
        info["error"] = "包头不是 GEMINI 格式"
        return info
    try:
        info["version"] = head[0x40:0x50].split(b"\x00")[0].decode("latin1", "replace") or "?"
    except Exception:
        pass
    info["ok"] = True
    return info


class OTAServer:
    """面向手机 App 的 OTA 接收端（Windows 侧监听，供 Studio 调用）。"""

    def __init__(self, stage_dir, get_version=None, on_event=None,
                 on_staged=None, on_commit=None, host="0.0.0.0", port=DEFAULT_PORT):
        self.stage_dir = stage_dir
        self.get_version = get_version or (lambda: "SW.1.01.15")
        self.on_event = on_event or (lambda msg: None)
        self.on_staged = on_staged or (lambda info: None)
        self.on_commit = on_commit or (lambda info: None)
        self.host = host
        self.port = port
        self._srv = None
        self._thread = None
        self._stop = False
        self._lock = threading.Lock()
        self.state = {
            "phase": "idle",     # idle|waiting|receiving|verifying|staged|committing|error
            "peer": "",
            "name": "",
            "size": 0,
            "received": 0,
            "md5": "",
            "version": "",
            "message": "等待连接",
            "error": "",
        }
        self._xfer = None        # 当前连接的传输会话
        self._staged = None      # 已校验完成、等待 OTA_END 的文件信息
        self._last_commit = 0.0
        self._prev_phase = "idle"

    # ---------------- 生命周期 ----------------
    @property
    def listening(self):
        return self._srv is not None and not self._stop

    def _prune_staging(self, keep=3):
        try:
            files = [os.path.join(self.stage_dir, f) for f in os.listdir(self.stage_dir)
                     if f.startswith("GEMINI_PACK_OTA_") and f.upper().endswith(".BIN")]
            files.sort(key=lambda p: os.path.getmtime(p), reverse=True)
            for p in files[keep:]:
                try:
                    os.remove(p)
                except OSError:
                    pass
        except OSError:
            pass

    def start(self):
        if self.listening:
            return True
        os.makedirs(self.stage_dir, exist_ok=True)
        self._prune_staging()
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            srv.bind((self.host, self.port))
            srv.listen(8)
        except OSError as e:
            try:
                srv.close()
            except OSError:
                pass
            self._set_state(phase="error", error=str(e), message="端口 %d 监听失败：%s" % (self.port, e))
            self.on_event("✗ OTA 端口 %d 监听失败：%s" % (self.port, e))
            return False
        srv.settimeout(0.5)
        self._srv = srv
        self._stop = False
        self._set_state(phase="idle", error="", message="监听 %s:%d" % (self.host, self.port))
        self._thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._thread.start()
        self.on_event("· OTA 接收端已开启：0.0.0.0:%d（手机 App 填本机局域网 IP）" % self.port)
        return True

    def stop(self):
        self._stop = True
        try:
            if self._srv:
                self._srv.close()
        except OSError:
            pass
        self._srv = None
        self._abort_xfer(remove=True)
        self._set_state(phase="idle", message="已关闭")

    # ---------------- 状态 ----------------
    def _set_state(self, **kw):
        with self._lock:
            self.state.update(kw)
            snap = dict(self.state)
        self.on_event(("OTA|%s" % json.dumps(snap, ensure_ascii=False)))

    def snapshot(self):
        with self._lock:
            return dict(self.state)

    def _emit_status(self, force=False):
        with self._lock:
            phase = self.state["phase"]
            if phase != self._prev_phase or force:
                self._prev_phase = phase
                self.on_event("OTA|" + json.dumps(dict(self.state), ensure_ascii=False))

    def _new_stage_path(self):
        os.makedirs(self.stage_dir, exist_ok=True)
        name = "GEMINI_PACK_OTA_%s.BIN" % time.strftime("%Y%m%d_%H%M%S")
        path = os.path.join(self.stage_dir, name)
        i = 1
        while os.path.exists(path):
            path = os.path.join(self.stage_dir, name[:-4] + "_%d.BIN" % i)
            i += 1
        return path

    # ---------------- 连接处理 ----------------
    def _accept_loop(self):
        while not self._stop and self._srv:
            try:
                conn, addr = self._srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle_conn, args=(conn, addr), daemon=True).start()

    def _handle_conn(self, conn, addr):
        peer = "%s:%s" % (addr[0], addr[1])
        conn.settimeout(30.0)
        self.on_event("· OTA 客户端接入：%s" % peer)
        try:
            while not self._stop:
                try:
                    fr = read_frame(conn)
                except socket.timeout:
                    # 传输等待分片之间可能停顿，继续等；完全空闲超时则关闭会话
                    if self._xfer and self._xfer.get("file"):
                        continue
                    break
                except (OSError, ValueError) as e:
                    self.on_event("· OTA 连接 %s 读帧异常：%s" % (peer, e))
                    break
                if fr is None:
                    break
                cmd, payload = fr
                keep = self._dispatch(conn, peer, cmd, payload)
                if not keep:
                    break
        finally:
            # 连接断开时如果正在传输且未完成，清掉半截文件
            if self._xfer and self._xfer.get("peer") == peer and not self._xfer.get("verified"):
                self._abort_xfer(remove=True)
            try:
                conn.close()
            except OSError:
                pass
            self.on_event("· OTA 客户端断开：%s" % peer)

    def _dispatch(self, conn, peer, cmd, payload):
        if cmd == CMD_VERSION:
            ver = ""
            try:
                ver = str(self.get_version() or "").strip() or "SW.1.01.15"
            except Exception:
                ver = "SW.1.01.15"
            conn.sendall(encode_frame(CMD_VERSION, ver.encode("utf-8")))
            self.on_event("· OTA VERSION 查询 -> %s" % ver)
            return True

        if cmd == CMD_LOG:
            try:
                self.on_event("· OTA 客户端日志：%s" % payload.decode("utf-8", "replace"))
            except Exception:
                pass
            return True

        if cmd == CMD_OTA_PREPARE:
            # Zeeno APK 的预准备：payload 是 "GEMINI_PACK.BIN:<size>"
            txt = payload.decode("utf-8", "replace").strip()
            size = 0
            if ":" in txt:
                try:
                    size = int(txt.rsplit(":", 1)[1])
                except ValueError:
                    size = 0
            x = self._start_xfer(peer, size=size, md5="", name=PUSH_NAME)
            conn.sendall(encode_frame(CMD_OTA_PREPARE, b"READY"))
            self.on_event("· OTA_PREPARE：%s（%s 字节）-> 暂存 %s" %
                          (txt or PUSH_NAME, format(x["size"], ","), os.path.basename(x["path"])))
            return True

        if cmd == CMD_OTA_START:
            txt = payload.decode("utf-8", "replace").strip()
            if txt.startswith("{"):
                # Swift 客户端：START 里带 JSON {size, md5, name, type}
                try:
                    j = json.loads(txt)
                except Exception:
                    j = {}
                size = int(j.get("size") or 0)
                md5 = str(j.get("md5") or "").strip().lower()
                name = str(j.get("name") or PUSH_NAME)
                x = self._start_xfer(peer, size=size, md5=md5, name=name)
                conn.sendall(encode_frame(CMD_OTA_PREPARE, b"READY"))
                self.on_event("· OTA_START(JSON)：%s  %s 字节  md5=%s -> PREPARE READY" %
                              (name, format(x["size"], ","), md5 or "?"))
            else:
                # Zeeno APK：PREPARE 之后单独发 START("GEMINI_PACK.BIN")
                if not self._xfer or not self._xfer.get("file"):
                    self._start_xfer(peer, size=0, md5="", name=txt or PUSH_NAME)
                else:
                    self._xfer["peer"] = peer
                conn.sendall(encode_frame(CMD_OTA_START, b"READY"))
                self.on_event("· OTA_START：%s -> READY" % (txt or PUSH_NAME))
            return True

        if cmd == CMD_OTA_PROGRESS:
            x = self._xfer
            if not x or not x.get("file"):
                self.on_event("⚠ 收到 OTA_PROGRESS 但没有进行中的传输，忽略")
                return True
            try:
                x["file"].write(payload)
            except OSError as e:
                self._fail_xfer("写暂存文件失败：%s" % e)
                return True
            x["received"] += len(payload)
            total = x["size"] or x["received"]
            pct = min(100, int(x["received"] * 100 / total)) if total else 0
            now = time.time()
            with self._lock:
                self.state.update(phase="receiving", received=x["received"], size=total,
                                  message="接收中 %d%%（%s / %s）" %
                                          (pct, format(x["received"], ","), format(total, ",")))
            if now - x.get("last_ui", 0) >= 0.25 or x["received"] >= total:
                x["last_ui"] = now
                self._emit_status(force=True)
            return True

        if cmd == CMD_OTA_VERIFY:
            info, err = self._finish_xfer(verify=True)
            if err:
                conn.sendall(encode_frame(CMD_OTA_VERIFY, ("FAIL:" + err).encode("utf-8")))
                self.on_event("✗ OTA_VERIFY 失败：%s" % err)
            else:
                conn.sendall(encode_frame(CMD_OTA_VERIFY, b"OK"))
                self.on_event("✓ OTA_VERIFY 通过：%s  %s 字节  md5 %s" %
                              (os.path.basename(info["path"]), format(info["size"], ","), info["md5"]))
            return True

        if cmd == CMD_OTA_END:
            # 1) 先用当前连接（如果有）校验；2) 否则用之前 staged 的文件
            info = None
            if self._xfer and self._xfer.get("file"):
                info, err = self._finish_xfer(verify=True)
                if err:
                    conn.sendall(encode_frame(CMD_OTA_VERIFY, ("FAIL:" + err).encode("utf-8")))
                    self.on_event("✗ OTA_END 校验失败：%s" % err)
                    return False
            else:
                with self._lock:
                    info = dict(self._staged) if self._staged else None
                    self._staged = None      # 取走暂存，重复的 OTA_END 不会再触发第二次
            if not info:
                conn.sendall(encode_frame(CMD_OTA_VERIFY, b"FAIL:no staged firmware"))
                self.on_event("✗ 收到 OTA_END，但没有已校验的固件")
                return False
            conn.sendall(encode_frame(CMD_OTA_VERIFY, b"OK"))
            self._set_state(phase="committing", message="校验通过，开始刷入模拟器…", error="")
            self.on_event("✓ 收到 OTA_END：开始把 %s 刷入模拟器" % os.path.basename(info["path"]))
            threading.Thread(target=self._do_commit, args=(dict(info),), daemon=True).start()
            return False

        if cmd == CMD_OTA_CANCEL:
            self._abort_xfer(remove=True)
            self._set_state(phase="idle", message="客户端取消传输")
            self.on_event("· 客户端取消 OTA")
            return False

        # 未知命令：只记日志，不断开
        self.on_event("· OTA 未知命令 0x%08x（%d 字节）" % (cmd, len(payload)))
        return True

    # ---------------- 传输会话 ----------------
    def _start_xfer(self, peer, size=0, md5="", name=PUSH_NAME):
        self._abort_xfer(remove=True)
        with self._lock:
            self._staged = None
        path = self._new_stage_path()
        f = open(path, "wb")
        x = {"peer": peer, "file": f, "path": path, "name": os.path.basename(name) or PUSH_NAME,
             "size": max(0, int(size)), "expected_md5": (md5 or "").lower(), "received": 0,
             "verified": False, "info": None, "last_ui": 0.0}
        self._xfer = x
        self._set_state(phase="waiting", peer=peer, name=x["name"], size=x["size"],
                        received=0, md5="", version="", error="",
                        message="等待传输（0 / %s）" % format(x["size"], ","))
        return x

    def _close_xfer_file(self):
        x = self._xfer
        if x and x.get("file"):
            try:
                x["file"].close()
            except OSError:
                pass
            x["file"] = None

    def _abort_xfer(self, remove=False):
        x = self._xfer
        if not x:
            return
        self._close_xfer_file()
        if remove and x.get("path") and os.path.exists(x["path"]):
            try:
                os.remove(x["path"])
            except OSError:
                pass
        self._xfer = None

    def _fail_xfer(self, err):
        self._set_state(phase="error", error=err, message="失败：%s" % err)
        self.on_event("✗ OTA 失败：%s" % err)
        self._abort_xfer(remove=True)

    def _finish_xfer(self, verify=True):
        x = self._xfer
        if not x:
            with self._lock:
                info = dict(self._staged) if self._staged else None
            if info:
                return info, ""
            return None, "没有进行中的传输"
        self._close_xfer_file()
        if not verify:
            info = {"path": x["path"], "name": x["name"], "size": x["received"],
                    "md5": "", "version": "?"}
            self._xfer = None
            return info, ""
        path = x["path"]
        err = ""
        if not os.path.exists(path):
            err = "暂存文件不存在"
        elif x["size"] and x["received"] != x["size"]:
            err = "大小不符（收到 %d / 声明 %d）" % (x["received"], x["size"])
        with self._lock:
            self.state.update(phase="verifying", received=x["received"],
                              message="正在校验固件完整性…")
        self._emit_status(force=True)
        if not err:
            try:
                got = inspect_pack(path)
            except OSError as e:
                got = {"ok": False, "error": "读取失败：%s" % e}
            if not got.get("ok"):
                err = got.get("error") or "不是有效的 GEMINI 固件"
            elif x["expected_md5"] and got["md5"].lower() != x["expected_md5"]:
                err = "MD5 不符（收到 %s，期望 %s）" % (got["md5"], x["expected_md5"])
            else:
                x["received"] = got["size"]
                info = {"path": path, "name": x["name"], "size": got["size"],
                        "md5": got["md5"], "version": got["version"],
                        "time": time.time()}
                x["verified"] = True
                x["info"] = info
                self._xfer = None
                with self._lock:
                    self._staged = dict(info)
                    self.state.update(phase="staged", peer=x["peer"], name=x["name"],
                                      size=got["size"], received=got["size"],
                                      md5=got["md5"], version=got["version"], error="",
                                      message="校验通过 %s（%s，%s）等待 OTA_END" %
                                              (x["name"], format(got["size"], ","), got["md5"][:8]))
                try:
                    self.on_staged(dict(info))
                except Exception:
                    pass
                return info, ""
        # 校验失败：清掉坏文件
        self._xfer = None
        try:
            os.remove(path)
        except OSError:
            pass
        with self._lock:
            self.state.update(phase="error", error=err, message="校验失败：%s" % err)
        self._emit_status(force=True)
        return None, err

    def _do_commit(self, info):
        try:
            self.on_commit(info)
        except Exception as e:
            self._set_state(phase="error", error=str(e), message="提交失败：%s" % e)
            self.on_event("✗ OTA 提交失败：%s" % e)

    # 给 Studio 主动更新阶段用
    def note(self, phase=None, message=None, error=None):
        kw = {}
        if phase is not None:
            kw["phase"] = phase
        if message is not None:
            kw["message"] = message
        if error is not None:
            kw["error"] = error
        if kw:
            self._set_state(**kw)


def push_firmware(host, port, path, protocol="zeeno", progress=None, timeout=60.0):
    """本地模拟 OTA 客户端（与 APK 相同的协议），用于在 Studio 里自测完整推送。"""
    size = os.path.getsize(path)
    md5 = hashlib.md5()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(4 << 20), b""):
            md5.update(b)
    md5 = md5.hexdigest()
    sock = socket.create_connection((host, int(port)), timeout=10.0)
    sock.settimeout(timeout)
    try:
        # 1) VERSION
        sock.sendall(encode_frame(CMD_VERSION))
        fr = read_frame(sock)
        if not fr or fr[0] != CMD_VERSION:
            raise RuntimeError("VERSION 无响应")
        version = fr[1].decode("utf-8", "replace").strip()

        if protocol == "swift":
            info = {"size": size, "md5": md5, "name": os.path.basename(path), "type": "gemini"}
            sock.sendall(encode_frame(CMD_OTA_START, json.dumps(info, sort_keys=True,
                                                               separators=(",", ":")).encode()))
            fr = read_frame(sock)
            if not fr or fr[0] != CMD_OTA_PREPARE:
                raise RuntimeError("OTA_START 后没有收到 OTA_PREPARE")
        else:
            # 2) OTA_PREPARE("GEMINI_PACK.BIN:<size>")
            sock.sendall(encode_frame(CMD_OTA_PREPARE,
                                      ("%s:%d" % (PUSH_NAME, size)).encode()))
            read_frame_or_none(sock, timeout=3.0)
            # 3) OTA_START("GEMINI_PACK.BIN")
            sock.sendall(encode_frame(CMD_OTA_START, PUSH_NAME.encode()))
            read_frame_or_none(sock, timeout=3.0)

        # 4) OTA_PROGRESS 分片
        sent = 0
        with open(path, "rb") as f:
            while True:
                chunk = f.read(16384)
                if not chunk:
                    break
                sock.sendall(encode_frame(CMD_OTA_PROGRESS, chunk))
                sent += len(chunk)
                if progress:
                    progress(sent, size, version)
        if protocol != "swift":
            # 5) OTA_VERIFY
            sock.sendall(encode_frame(CMD_OTA_VERIFY))
            fr = read_frame(sock)
            if not fr or fr[0] != CMD_OTA_VERIFY:
                raise RuntimeError("OTA_VERIFY 无响应")
            resp = fr[1].decode("utf-8", "replace")
            if resp != "OK":
                raise RuntimeError("OTA_VERIFY 失败：%s" % resp)
        # 6) OTA_END
        sock.sendall(encode_frame(CMD_OTA_END))
        fr = read_frame(sock)
        if not fr or fr[0] != CMD_OTA_VERIFY:
            raise RuntimeError("OTA_END 后没有收到 OTA_VERIFY")
        resp = fr[1].decode("utf-8", "replace")
        if resp != "OK":
            raise RuntimeError("OTA_END 失败：%s" % resp)
        return {"ok": True, "version": version, "md5": md5, "size": size, "resp": resp}
    finally:
        try:
            sock.close()
        except OSError:
            pass


def probe_version(host, port, timeout=3.0):
    sock = socket.create_connection((host, int(port)), timeout=timeout)
    try:
        sock.settimeout(timeout)
        sock.sendall(encode_frame(CMD_VERSION))
        fr = read_frame(sock)
        if fr and fr[0] == CMD_VERSION:
            return fr[1].decode("utf-8", "replace").strip()
        return ""
    finally:
        try:
            sock.close()
        except OSError:
            pass