#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""MiniDash 6.3.0 自带 OTA 接口的模拟器适配。

MiniDash 6.3 的 Launcher 自带 8080 HTTP 页面/OTA 上传接口：
  - GET  http://127.0.0.1:8080/             自带 OTA 网页
  - POST http://127.0.0.1:8080/api/ota/upload   接收 GEMINI_PACK.BIN
正常情况下该接口要求 X-OTA-V5Sig: MD5USBFW1.<payload>.<sig> 的 Ed25519 签名。
模拟器启动 MiniDash 时已由 shim 放行验签（AE5_SIM_RELAX_OTA=1），这里只需要
按 BIN 的 SHA256 / 大小生成结构合法的 MD5USBFW1 头即可。

本模块还提供 Windows 局域网到 WSL 8080 的 HTTP 中继：
  - 手机打开 http://<电脑局域网IP>:8081/ 就是 MiniDash 自带 OTA 页面；
  - 页面里的签名输入框会自动预填占位值；
  - 中继拦截 /api/ota/upload，自动按上传的 BIN 重新生成 X-OTA-V5Sig 头再转给固件。
"""
import base64
import hashlib
import http.client
import http.server
import json
import os
import socket
import subprocess
import tempfile
import threading
import time
import urllib.parse

WSL_DISTRO = "Ae5"
MINIDASH_PORT = 8080
LAN_RELAY_PORT = 8081
ROLLBACK_COUNTER = 999999
HKEY = "ota-2026-q4"


def _no_window_flags():
    if os.name == "nt":
        return getattr(subprocess, "CREATE_NO_WINDOW", 0)
    return 0


def wsl_ip(timeout=3.0):
    """取 WSL2 的 vEthernet 地址；失败返回 127.0.0.1。"""
    try:
        r = subprocess.run(
            ["wsl.exe", "-d", WSL_DISTRO, "-u", "root", "hostname", "-I"],
            capture_output=True, text=True, encoding="utf-8", errors="replace",
            timeout=timeout, creationflags=_no_window_flags())
        for tok in (r.stdout or "").split():
            if tok.count(".") == 3 and all(p.isdigit() for p in tok.split(".")):
                return tok
    except Exception:
        pass
    return "127.0.0.1"


def lan_ip():
    """取本机局域网 IPv4（用于给手机显示访问地址）。"""
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect(("8.8.8.8", 80))
            ip = s.getsockname()[0]
            if ip and not ip.startswith("127."):
                return ip
        finally:
            s.close()
    except Exception:
        pass
    try:
        return socket.gethostbyname(socket.gethostname())
    except Exception:
        return "127.0.0.1"


def _b64u(raw):
    if isinstance(raw, str):
        raw = raw.encode("utf-8")
    return base64.urlsafe_b64encode(raw).decode("ascii").rstrip("=")


def build_token(size, sha256_hex, rollback_counter=ROLLBACK_COUNTER,
                fw_version="MiniDash-sim", key_id=HKEY):
    payload = {
        "v": 1,
        "product": "AE5_i_MiniDash",
        "fw_version": fw_version,
        "purpose": "raw_ed25519",
        "plain_size": int(size),
        "plain_sha256": str(sha256_hex).lower(),
        "rollback_counter": int(rollback_counter),
        "key_id": key_id,
    }
    js = json.dumps(payload, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    # 模拟器 shim 已放行验签，这里只要求 64 字节结构合法的 Ed25519 签名占位
    return "MD5USBFW1.%s.%s" % (_b64u(js), _b64u(b"\x00" * 64))


def hash_file(path, progress=None, base_pct=3, span_pct=4):
    """流式算 SHA256 + MD5 + 大小；大文件不整包读进内存。"""
    size = os.path.getsize(path)
    h256 = hashlib.sha256()
    hmd5 = hashlib.md5()
    done = 0
    with open(path, "rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h256.update(b)
            hmd5.update(b)
            done += len(b)
            if progress and size:
                progress(base_pct + int(done * span_pct / size), "计算校验和")
    return size, h256.hexdigest(), hmd5.hexdigest()


def pack_version(path):
    try:
        with open(path, "rb") as f:
            h = f.read(0x50)
        if h[:6] == b"GEMINI":
            v = h[0x40:0x50].split(b"\x00")[0].decode("latin1", "replace").strip()
            if v:
                return v
    except Exception:
        pass
    return "?"


def status(host=None, port=MINIDASH_PORT, timeout=1.5):
    """读取 MiniDash /api/status；连不上返回 None。"""
    host = host or wsl_ip()
    for h in (host, "127.0.0.1"):
        try:
            c = http.client.HTTPConnection(h, port, timeout=timeout)
            c.request("GET", "/api/status")
            r = c.getresponse()
            data = r.read()
            c.close()
            if r.status == 200:
                return json.loads(data.decode("utf-8", "replace"))
        except Exception:
            continue
    return None


def detect_minidash():
    """当前运行中的是不是 MiniDash 固件；返回 (bool, status_dict|None)。"""
    st = status()
    if not st:
        return False, None
    fw = str(st.get("firmware") or "")
    return ("MiniDash" in fw), st


def upload(path, progress=None, host=None, port=MINIDASH_PORT, timeout=180,
           rollback_counter=ROLLBACK_COUNTER):
    """把普通 GEMINI_PACK.BIN 提交到 MiniDash 自带 8080 OTA 接口。

    progress(pct, text) 会按上传/校验过程回调；成功返回固件 JSON 响应。
    """
    path = os.path.abspath(path)
    size, sha256_hex, md5_hex = hash_file(path, progress)
    token = build_token(size, sha256_hex, rollback_counter=rollback_counter)
    host = host or wsl_ip()
    conn = http.client.HTTPConnection(host, port, timeout=timeout)
    try:
        conn.putrequest("POST", "/api/ota/upload")
        conn.putheader("Content-Type", "application/octet-stream")
        conn.putheader("Content-Length", str(size))
        conn.putheader("X-OTA-V5Sig", token)
        conn.endheaders()
        sent = 0
        with open(path, "rb") as f:
            while True:
                b = f.read(256 * 1024)
                if not b:
                    break
                conn.send(b)
                sent += len(b)
                if progress and size:
                    progress(7 + int(sent * 92 / size), "上传到 MiniDash 8080")
        resp = conn.getresponse()
        raw = resp.read()
        code = resp.status
    finally:
        try:
            conn.close()
        except Exception:
            pass
    try:
        j = json.loads(raw.decode("utf-8", "replace"))
    except Exception:
        j = {"ok": False, "error": "HTTP %s" % code,
             "detail": raw[:300].decode("utf-8", "replace")}
    if code != 200 or not j.get("ok"):
        raise RuntimeError("%s：%s" % (j.get("error") or ("HTTP %d" % code),
                                       j.get("detail") or j.get("message") or ""))
    return {"ok": True, "size": size, "sha256": sha256_hex, "md5": md5_hex,
            "version": pack_version(path), "path": path,
            "response": j}


def _patch_minidash_html(body):
    """给 MiniDash 自带网页的签名输入框预填占位值，让手机只需选 BIN 点上传。"""
    txt = body.decode("utf-8", "replace")
    key = 'id="f_ota_sig"'
    pos = txt.find(key)
    if pos >= 0:
        end = txt.find(">", pos)
        if end > pos and "value=" not in txt[pos:end]:
            txt = txt[:end] + ' value="sim-auto"' + txt[end:]
    tip = ('<div style="margin:8px 0;padding:8px 10px;border-radius:8px;'
           'background:#10281c;color:#9bf23a;font-size:12px">'
           'AE5Studio 模拟器：选择 BIN 后直接点“上传 (.BIN + .v5sig)”，'
           '签名头由模拟器自动生成（仅模拟器有效）。</div>')
    if "AE5Studio 模拟器：选择 BIN" not in txt:
        body_end = txt.find("</body>")
        if body_end >= 0:
            txt = txt[:body_end] + tip + txt[body_end:]
        else:
            txt += tip
    return txt.encode("utf-8")


class MiniDashRelay:
    """Windows 侧局域网 HTTP 中继：0.0.0.0:LAN_RELAY_PORT -> WSL:8080。

    对 /api/ota/upload 特殊处理：把手机请求体落盘、按 BIN 重新生成
    X-OTA-V5Sig 头后转发，成功后回调 on_upload(info)。
    """

    def __init__(self, incoming_dir, on_upload=None, on_event=None,
                 port=LAN_RELAY_PORT):
        self.incoming_dir = incoming_dir
        self.on_upload = on_upload or (lambda info: None)
        self.on_event = on_event or (lambda msg: None)
        self.port = int(port)
        self._srv = None
        self._thread = None
        self.upstream_host = wsl_ip()
        self._lock = threading.Lock()

    @property
    def running(self):
        return self._srv is not None

    def url(self):
        return "http://%s:%d/" % (lan_ip(), self.port)

    def start(self):
        with self._lock:
            if self._srv is not None:
                return True
            self.upstream_host = wsl_ip()
            relay = self

            class Handler(http.server.BaseHTTPRequestHandler):
                protocol_version = "HTTP/1.1"

                def log_message(self, fmt, *args):
                    return

                def _send(self, code, body, ctype="application/json; charset=utf-8",
                          extra=None):
                    self.send_response(code)
                    self.send_header("Content-Type", ctype)
                    self.send_header("Content-Length", str(len(body)))
                    self.send_header("Cache-Control", "no-store")
                    self.send_header("Connection", "close")
                    for k, v in (extra or {}).items():
                        self.send_header(k, v)
                    self.end_headers()
                    try:
                        self.wfile.write(body)
                    except OSError:
                        pass

                def _forward_get(self, path):
                    host, port = relay.upstream_host, MINIDASH_PORT
                    c = http.client.HTTPConnection(host, port, timeout=15)
                    try:
                        c.request("GET", path, headers={"Connection": "close"})
                        r = c.getresponse()
                        body = r.read()
                        ctype = r.getheader("Content-Type") or "application/octet-stream"
                        if r.status == 200 and path.split("?")[0] in ("/", "/index.html"):
                            body = _patch_minidash_html(body)
                        self._send(r.status, body, ctype)
                    except Exception as e:
                        self._send(502, json.dumps({"ok": False, "error": "relay_upstream",
                                                   "detail": str(e)}).encode())
                    finally:
                        try:
                            c.close()
                        except Exception:
                            pass

                def _proxy_other_post(self, path):
                    try:
                        ln = int(self.headers.get("Content-Length") or 0)
                    except ValueError:
                        ln = 0
                    data = self.rfile.read(ln) if ln > 0 else b""
                    host, port = relay.upstream_host, MINIDASH_PORT
                    c = http.client.HTTPConnection(host, port, timeout=60)
                    try:
                        hdrs = {}
                        for k in ("Content-Type", "X-OTA-Passphrase", "X-OTA-Session",
                                  "X-OTA-Lease-B64", "X-OTA-V5Sig"):
                            v = self.headers.get(k)
                            if v:
                                hdrs[k] = v
                        c.request("POST", path, body=data, headers=hdrs)
                        r = c.getresponse()
                        body = r.read()
                        self._send(r.status, body,
                                   r.getheader("Content-Type") or
                                   "application/json; charset=utf-8")
                    except Exception as e:
                        self._send(502, json.dumps({"ok": False, "error": "relay_upstream",
                                                   "detail": str(e)}).encode())
                    finally:
                        try:
                            c.close()
                        except Exception:
                            pass

                def _handle_minidash_ota_upload(self):
                    try:
                        ln = int(self.headers.get("Content-Length") or 0)
                    except ValueError:
                        ln = 0
                    if ln <= 0:
                        self._send(400, b'{"ok":false,"error":"empty_body"}')
                        return
                    os.makedirs(relay.incoming_dir, exist_ok=True)
                    tmp = os.path.join(
                        relay.incoming_dir,
                        "GEMINI_PACK_MD_%s.BIN" % time.strftime("%Y%m%d_%H%M%S"))
                    i = 1
                    while os.path.exists(tmp):
                        tmp = os.path.join(
                            relay.incoming_dir,
                            "GEMINI_PACK_MD_%s_%d.BIN" % (time.strftime("%Y%m%d_%H%M%S"), i))
                        i += 1
                    h256 = hashlib.sha256()
                    hmd5 = hashlib.md5()
                    remaining = ln
                    try:
                        with open(tmp, "wb") as f:
                            while remaining > 0:
                                b = self.rfile.read(min(256 * 1024, remaining))
                                if not b:
                                    break
                                f.write(b)
                                h256.update(b)
                                hmd5.update(b)
                                remaining -= len(b)
                        if remaining != 0:
                            raise IOError("上传中断（还差 %d 字节）" % remaining)
                    except Exception as e:
                        try:
                            os.remove(tmp)
                        except OSError:
                            pass
                        self._send(400, json.dumps(
                            {"ok": False, "error": "upload_failed", "detail": str(e)},
                            ensure_ascii=False).encode())
                        return
                    sha = h256.hexdigest()
                    token = build_token(ln, sha)
                    host, port = relay.upstream_host, MINIDASH_PORT
                    c = http.client.HTTPConnection(host, port, timeout=180)
                    try:
                        c.putrequest("POST", "/api/ota/upload")
                        c.putheader("Content-Type", "application/octet-stream")
                        c.putheader("Content-Length", str(ln))
                        c.putheader("X-OTA-V5Sig", token)
                        c.endheaders()
                        with open(tmp, "rb") as f:
                            while True:
                                b = f.read(256 * 1024)
                                if not b:
                                    break
                                c.send(b)
                        r = c.getresponse()
                        body = r.read()
                        code = r.status
                        ctype = r.getheader("Content-Type") or "application/json; charset=utf-8"
                    except Exception as e:
                        self._send(502, json.dumps({"ok": False, "error": "upstream_failed",
                                                    "detail": str(e)}).encode())
                        try:
                            c.close()
                        except Exception:
                            pass
                        return
                    try:
                        c.close()
                    except Exception:
                        pass
                    try:
                        j = json.loads(body.decode("utf-8", "replace"))
                    except Exception:
                        j = {"ok": False, "error": "bad_upstream_response"}
                    if code == 200 and j.get("ok"):
                        info = {"path": tmp, "size": ln, "sha256": sha,
                                "md5": hmd5.hexdigest(), "version": pack_version(tmp),
                                "source": "phone-web"}
                        relay.on_event("· 手机网页上传已提交到 MiniDash 自带接口：%s（%s）" %
                                       (os.path.basename(tmp), format(ln, ",")))
                        try:
                            relay.on_upload(info)
                        except Exception as e:
                            relay.on_event("⚠ MiniDash 上传后回调异常：%s" % e)
                    else:
                        try:
                            if os.path.exists(tmp):
                                os.remove(tmp)
                        except OSError:
                            pass
                    self._send(code, body, ctype)

                def do_GET(self):
                    self._forward_get(self.path)

                def do_HEAD(self):
                    self._forward_get(self.path)

                def do_POST(self):
                    path = self.path.split("?")[0]
                    if path == "/api/ota/upload":
                        self._handle_minidash_ota_upload()
                    else:
                        self._proxy_other_post(self.path)

            try:
                srv = http.server.ThreadingHTTPServer(("0.0.0.0", self.port), Handler)
            except OSError as e:
                self.on_event("✗ MiniDash 手机网页端口 %d 监听失败：%s" % (self.port, e))
                return False
            srv.daemon_threads = True
            self._srv = srv
            self._thread = threading.Thread(target=srv.serve_forever,
                                            kwargs={"poll_interval": 0.3},
                                            daemon=True)
            self._thread.start()
            self.on_event("· MiniDash 自带 OTA 网页已对手机开放：%s（端口 %d → WSL %s:%d）" %
                          (self.url(), self.port, self.upstream_host, MINIDASH_PORT))
            return True

    def stop(self):
        srv = self._srv
        self._srv = None
        if srv is not None:
            try:
                srv.shutdown()
            except Exception:
                pass
            try:
                srv.server_close()
            except Exception:
                pass
            self.on_event("· MiniDash 手机网页入口已关闭")