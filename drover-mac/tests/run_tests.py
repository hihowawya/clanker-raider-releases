#!/usr/bin/env python3
"""End-to-end tests for libdrover.

Starts a strict HTTP proxy (needs a password), a strict SOCKS5 proxy (needs a
password), a target web server and a UDP recorder, then runs tests/tclient
with libdrover injected (DYLD_INSERT_LIBRARIES on macOS, LD_PRELOAD on Linux)
and checks what reached the servers.

    python3 tests/run_tests.py build/libdrover.dylib build/tclient
"""
import base64
import os
import platform
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

USER, PASSWORD = "drover", "p@ss:w0rd"
LIB, CLIENT = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
PRELOAD_VAR = "DYLD_INSERT_LIBRARIES" if platform.system() == "Darwin" else "LD_PRELOAD"


def listen(kind=socket.SOCK_STREAM):
    s = socket.socket(socket.AF_INET, kind)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", 0))
    if kind == socket.SOCK_STREAM:
        s.listen(16)
    return s, s.getsockname()[1]


def serve(sock, handler):
    def loop():
        while True:
            c, _ = sock.accept()
            threading.Thread(target=handler, args=(c,), daemon=True).start()
    threading.Thread(target=loop, daemon=True).start()


def recv_exact(c, n):
    b = b""
    while len(b) < n:
        d = c.recv(n - len(b))
        if not d:
            raise EOFError
        b += d
    return b


def pipe(a, b):
    def one(x, y):
        try:
            while True:
                d = x.recv(65536)
                if not d:
                    break
                y.sendall(d)
        except OSError:
            pass
        finally:
            for s in (x, y):
                try:
                    s.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
    threading.Thread(target=one, args=(a, b), daemon=True).start()
    one(b, a)


# --- target web server ------------------------------------------------------
target_sock, TARGET_PORT = listen()


def target_handler(c):
    data = b""
    while b"\r\n\r\n" not in data:
        d = c.recv(4096)
        if not d:
            return
        data += d
    c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok")
    c.close()


serve(target_sock, target_handler)

# --- HTTP proxy that insists on Basic auth ----------------------------------
http_sock, HTTP_PORT = listen()
http_seen = []
EXPECTED_AUTH = "Basic " + base64.b64encode(f"{USER}:{PASSWORD}".encode()).decode()


def http_handler(c):
    data = b""
    while b"\r\n\r\n" not in data:
        d = c.recv(4096)
        if not d:
            return
        data += d
    head, rest = data.split(b"\r\n\r\n", 1)
    lines = head.decode("latin-1").split("\r\n")
    http_seen.append(lines)
    headers = {}
    for line in lines[1:]:
        k, _, v = line.partition(":")
        headers[k.strip().lower()] = v.strip()
    if headers.get("proxy-authorization") != EXPECTED_AUTH:
        c.sendall(b"HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 0\r\n\r\n")
        c.close()
        return
    host, port = lines[0].split()[1].rsplit(":", 1)
    up = socket.create_connection((host, int(port)))
    c.sendall(b"HTTP/1.1 200 Connection established\r\n\r\n")
    if rest:
        up.sendall(rest)
    pipe(c, up)


serve(http_sock, http_handler)

# --- SOCKS5 proxy that insists on username/password -------------------------
socks_sock, SOCKS_PORT = listen()
socks_seen = []


def socks_handler(c):
    try:
        ver, n = recv_exact(c, 2)
        methods = recv_exact(c, n)
        if 2 not in methods:
            socks_seen.append("no-auth-offered")
            c.sendall(b"\x05\xff")
            c.close()
            return
        c.sendall(b"\x05\x02")
        _, ul = recv_exact(c, 2)
        user = recv_exact(c, ul).decode()
        (pl,) = recv_exact(c, 1)
        pw = recv_exact(c, pl).decode()
        if (user, pw) != (USER, PASSWORD):
            socks_seen.append("bad-password")
            c.sendall(b"\x01\x01")
            c.close()
            return
        c.sendall(b"\x01\x00")
        _, cmd, _, atyp = recv_exact(c, 4)
        if atyp == 3:
            (hl,) = recv_exact(c, 1)
            host = recv_exact(c, hl).decode()
        elif atyp == 1:
            host = socket.inet_ntoa(recv_exact(c, 4))
        else:
            host = socket.inet_ntop(socket.AF_INET6, recv_exact(c, 16))
        (port,) = struct.unpack(">H", recv_exact(c, 2))
        socks_seen.append(f"ok {host}:{port}")
        up = socket.create_connection((host, port))
        c.sendall(b"\x05\x00\x00\x01" + socket.inet_aton("127.0.0.1") + struct.pack(">H", 1080))
        pipe(c, up)
    except EOFError:
        pass


serve(socks_sock, socks_handler)

# --- UDP recorder -----------------------------------------------------------
udp_sock, UDP_PORT = listen(socket.SOCK_DGRAM)
udp_seen = []


def udp_loop():
    while True:
        d, _ = udp_sock.recvfrom(65536)
        udp_seen.append(d)


threading.Thread(target=udp_loop, daemon=True).start()

# --- tests ------------------------------------------------------------------
tmp = tempfile.mkdtemp()
PACKET = os.path.join(tmp, "drover-packet.bin")
LOG = os.path.join(tmp, "drover.log")
failures = []


def run(args, proxy=None, packet=None, inject=True):
    env = dict(os.environ)
    if inject:
        env[PRELOAD_VAR] = LIB
    if proxy is not None:
        env["DROVER_PROXY"] = proxy
        env["DROVER_LOG"] = LOG
    if packet:
        env["DROVER_PACKET"] = packet
    p = subprocess.run([CLIENT] + [str(a) for a in args], env=env, capture_output=True, text=True, timeout=30)
    return p.returncode, p.stdout + p.stderr


def check(name, ok, detail=""):
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else f"\n     {detail}"))
    if not ok:
        failures.append(name)


def udp_case(name, how, first_len, proxy, packet, expect):
    udp_seen.clear()
    code, out = run(["udp", UDP_PORT, how, first_len], proxy=proxy, packet=packet)
    time.sleep(0.3)
    check(name, code == 0 and udp_seen == expect, f"exit={code} got={[d[:12] for d in udp_seen]} {out}")


A74 = b"A" * 74
with open(PACKET, "wb") as f:
    f.write(b"PRELUDE")

for how in ("sendto", "send", "write", "sendmsg"):
    udp_case(f"voice fix via {how}", how, 74, "", None, [b"\x00", b"\x01", A74, b"after"])
udp_case("voice fix sends drover-packet.bin first", "sendto", 74, "", PACKET,
         [b"PRELUDE", b"\x00", b"\x01", A74, b"after"])
udp_case("other first packets are left alone", "sendto", 73, "", PACKET, [b"A" * 73, b"after"])
udp_case("nothing happens without the launcher's settings", "sendto", 74, None, PACKET, [A74, b"after"])

LONG_UA = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) discord/0.0.1"
http_url = f"http://{USER}:p%40ss%3Aw0rd@127.0.0.1:{HTTP_PORT}"

code, out = run(["http", HTTP_PORT, TARGET_PORT, LONG_UA], inject=False)
check("test HTTP proxy really demands a password", code == 8 and "407" in out, out)

http_seen.clear()
code, out = run(["http", HTTP_PORT, TARGET_PORT, LONG_UA], proxy=http_url)
check("HTTP proxy login added (same-length rewrite)", code == 0, out)
check("rewritten request is the same length",
      bool(http_seen) and not any(l.lower().startswith("user-agent") for l in http_seen[-1]), http_seen)

code, out = run(["http", HTTP_PORT, TARGET_PORT, "curl/8", "sendrecv"], proxy=http_url)
check("HTTP proxy login added (short User-Agent, send/recv)", code == 0, out)

code, out = run(["socks", SOCKS_PORT, TARGET_PORT], proxy=f"socks5://127.0.0.1:{SOCKS_PORT}")
check("SOCKS5 without credentials is refused by test proxy", code == 9, out)

socks_url = f"socks5://{USER}:p%40ss%3Aw0rd@127.0.0.1:{SOCKS_PORT}"
code, out = run(["socks", SOCKS_PORT, TARGET_PORT], proxy=socks_url)
check("SOCKS5 login added to Chromium-style greeting", code == 0, out)

code, out = run(["socks", SOCKS_PORT, TARGET_PORT, "sendrecv"], proxy=socks_url)
check("SOCKS5 login added (send/recv)", code == 0, out)

code, out = run(["socks", SOCKS_PORT, TARGET_PORT], proxy=f"socks5://{USER}:wrong@127.0.0.1:{SOCKS_PORT}")
check("wrong SOCKS5 password fails cleanly", code == 9, out)

socks_seen.clear()
code, out = run(["http", SOCKS_PORT, TARGET_PORT, LONG_UA], proxy=socks_url)
check("HTTP CONNECT converted to SOCKS5", code == 0 and any(s.startswith("ok 127.0.0.1") for s in socks_seen),
      out + str(socks_seen))

code, out = run(["http", SOCKS_PORT, TARGET_PORT, LONG_UA, "sendrecv"], proxy=socks_url)
check("HTTP CONNECT converted to SOCKS5 (send/recv)", code == 0, out)

print()
print(open(LOG).read() if os.path.exists(LOG) else "(no log)")
if failures:
    print(f"{len(failures)} test(s) failed")
    sys.exit(1)
print("all tests passed")
