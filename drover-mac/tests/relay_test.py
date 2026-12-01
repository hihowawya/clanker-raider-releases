#!/usr/bin/env python3
"""Tests for drover-relay without root: --no-pf --fixed-dest sends every flow to
a local UDP server, which records what arrives and echoes it back.

    python3 tests/relay_test.py build/drover-relay
"""
import os
import socket
import subprocess
import sys
import tempfile
import time

RELAY = os.path.abspath(sys.argv[1])
failures = 0


def check(name, ok, detail=""):
    global failures
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else f"  ({detail})"))
    if not ok:
        failures += 1


def free_udp_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
server.bind(("127.0.0.1", 0))
server.settimeout(2)
SERVER_PORT = server.getsockname()[1]


def drain(sock, limit=20, timeout=0.5):
    got = []
    sock.settimeout(timeout)
    try:
        while len(got) < limit:
            got.append(sock.recvfrom(65536))
    except socket.timeout:
        pass
    return got


def run_case(packet_file, first_len, name):
    port = free_udp_port()
    tmp = tempfile.mkdtemp()
    log = os.path.join(tmp, "relay.log")
    args = [RELAY, "--no-pf", "--fixed-dest", f"127.0.0.1:{SERVER_PORT}", "--port", str(port), "--log", log]
    if packet_file is not None:
        pf = os.path.join(tmp, "drover-packet.bin")
        with open(pf, "wb") as f:
            f.write(packet_file)
        args += ["--packet", pf]
    relay = subprocess.Popen(args)
    for _ in range(100):  # wait until it listens
        if os.path.exists(log) and "listening" in open(log).read():
            break
        time.sleep(0.05)
    try:
        client = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        client.bind(("127.0.0.1", 0))
        first = bytes([0, 1, 0, 70]) + bytes(first_len - 4) if first_len >= 4 else b"x" * first_len
        t0 = time.time()
        client.sendto(first, ("127.0.0.1", port))
        client.sendto(b"second", ("127.0.0.1", port))
        got = drain(server)
        data = [d for d, _ in got]
        upstream = {a for _, a in got}

        if first_len == 74:
            want = ([packet_file] if packet_file else []) + [b"\x00", b"\x01", first, b"second"]
            check(f"{name}: prelude then packet", data == want, data)
        else:
            check(f"{name}: no prelude for {first_len}-byte packet", data == [first, b"second"], data)
        check(f"{name}: one upstream socket per flow", len(upstream) == 1, upstream)

        # Replies go back to the client, from the relay's port.
        if upstream:
            server.sendto(b"reply", upstream.pop())
            client.settimeout(2)
            try:
                d, a = client.recvfrom(100)
                check(f"{name}: reply reaches the client", d == b"reply" and a[1] == port, (d, a))
            except socket.timeout:
                check(f"{name}: reply reaches the client", False, "timeout")
            if first_len == 74:
                check(f"{name}: 50 ms pause", time.time() - t0 >= 0.05)

        # A second client is a second flow, with its own prelude.
        c2 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        c2.bind(("127.0.0.1", 0))
        c2.sendto(first, ("127.0.0.1", port))
        got2 = drain(server)
        if first_len == 74:
            check(f"{name}: new flow gets its own prelude", [d for d, _ in got2][-3:] == [b"\x00", b"\x01", first],
                  got2)
            check(f"{name}: new flow, new upstream socket", got2 and got2[0][1] not in {a for _, a in got}, got2)
    finally:
        relay.terminate()
        relay.wait(5)
    with open(log) as f:
        text = f.read()
    if first_len == 74:
        check(f"{name}: log has voice prelude line", "voice: sent prelude" in text, text)
    print(text, end="")


run_case(None, 74, "discovery")
run_case(b"\xde\xad\xbe\xef" * 8, 74, "discovery + drover-packet.bin")
run_case(None, 100, "other UDP")

print("\nall relay tests passed" if not failures else f"\n{failures} relay test(s) FAILED")
sys.exit(1 if failures else 0)
