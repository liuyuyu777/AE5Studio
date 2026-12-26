import json
import socket
import sys
import time

port = int(sys.argv[1]) if len(sys.argv) > 1 else 17891
req = sys.argv[2] if len(sys.argv) > 2 else 'status'
kw = {}
for a in sys.argv[3:]:
    if '=' in a:
        k, v = a.split('=', 1)
        try:
            kw[k] = json.loads(v)
        except ValueError:
            kw[k] = v

s = socket.create_connection(("127.0.0.1", port), timeout=30)
s.sendall((json.dumps(dict(cmd=req, **kw)) + "\n").encode())
buf = b""
while b"\n" not in buf:
    d = s.recv(65536)
    if not d:
        break
    buf += d
s.close()
print(buf.decode())
