#!/usr/bin/env python3
"""Tests for drover-relay without root: --no-pf --fixed-dest sends every flow to
a local UDP server, which records what arrives. The clients send to the relay
themselves, in place of pf. tests/mac_pf_test.py covers the rest on a real Mac.

    python3 tests/relay_test.py build/drover-relay
"""
import os
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

RELAY = os.path.abspath(sys.argv[1])
DISCOVERY = bytes([0, 1, 0, 70]) + bytes(70)  # Discord's 74-byte IP discovery request
failures = 0


def check(name, ok, detail=""):
    global failures
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else f"  ({detail})"), flush=True)
    if not ok:
        failures += 1


def udp(addr="127.0.0.1", share=True):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    if share:  # Linux lets the relay share a port only if both sockets ask for it; macOS does not need this
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((addr, 0))
    s.settimeout(2)
    return s


def recv(sock, timeout=2):
    """(data, sender), or (None, None) if nothing comes."""
    sock.settimeout(timeout)
    try:
        return sock.recvfrom(65536)
    except (socket.timeout, ConnectionRefusedError):
        return None, None


def drain(sock, timeout=0.4):
    """[(data, sender, when)] until nothing comes any more"""
    got = []
    while True:
        data, sender = recv(sock, timeout)
        if data is None:
            return got
        got.append((data, sender, time.time()))


class Relay:
    def __init__(self, mode, server, packet=None):
        tmp = tempfile.mkdtemp()
        with udp(share=False) as s:
            self.addr = s.getsockname()
        self.log = os.path.join(tmp, "relay.log")
        args = [RELAY, "--no-pf", "--mode", mode, "--fixed-dest", "127.0.0.1:%d" % server.getsockname()[1],
                "--port", str(self.addr[1]), "--log", self.log, "--verbose"]
        if packet:
            args += ["--packet", os.path.join(tmp, "drover-packet.bin")]
            with open(args[-1], "wb") as f:
                f.write(packet)
        self.process = subprocess.Popen(args)
        for _ in range(100):
            if "listening" in self.text():
                break
            time.sleep(0.05)

    def text(self):
        return open(self.log).read() if os.path.exists(self.log) else ""

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.process.send_signal(signal.SIGCONT)
        self.process.terminate()
        code = self.process.wait(5)
        check("the relay ends cleanly", code == 0, code)
        print("".join("     | " + line for line in self.text().splitlines(True)), end="", flush=True)


def test_opening(mode, packet):
    """What the server gets when a voice connection opens."""
    name = f"{mode}{', drover-packet.bin' if packet else ''}"
    with udp() as server, udp("0.0.0.0") as client, Relay(mode, server, packet) as relay:
        client.sendto(DISCOVERY, relay.addr)
        client.sendto(b"second", relay.addr)
        got = drain(server)
        data = [d for d, _, _ in got]
        want = ([packet] if packet else []) + [b"\0", b"\1", DISCOVERY, b"second"]
        check(f"{name}: prelude, then the packets in order", data == want, data)
        if data != want:
            return
        check(f"{name}: 50 ms pause after the prelude", 0.045 < got[-2][2] - got[-3][2] < 0.3, got[-2][2] - got[-3][2])
        senders = {a for _, a, _ in got}
        own = ("127.0.0.1", client.getsockname()[1])
        check(f"{name}: everything from one port", len(senders) == 1, senders)
        check(f"{name}: {'its own' if mode == 'direct' else 'another'} port", (senders == {own}) == (mode == "direct"),
              (senders, own))
        server.sendto(b"answer", got[-1][1])
        check(f"{name}: the first answer comes through the relay", recv(client) == (b"answer", relay.addr))
        time.sleep(0.1)
        if mode == "direct":
            os.kill(relay.process.pid, signal.SIGSTOP)
            for i in range(20):  # the call goes on without the relay
                server.sendto(b"%d" % i, own)
            check(f"{name}: the rest comes from the server itself",
                  [recv(client) for _ in range(20)] == [(b"%d" % i, server.getsockname()) for i in range(20)])
            client.sendto(b"direct", server.getsockname())
            check(f"{name}: and the server hears the program", recv(server) == (b"direct", own))
            os.kill(relay.process.pid, signal.SIGCONT)
        client.sendto(b"again", relay.addr)  # e.g. pf forgot the connection
        check(f"{name}: a later packet arrives, too", recv(server) == (b"again", got[-1][1]))
        server.sendto(b"later", got[-1][1])
        check(f"{name}: and the answer to it", recv(client)[0] == b"later")

        # another connection, with a prelude of its own
        with udp("0.0.0.0") as other:
            other.sendto(DISCOVERY, relay.addr)
            more = drain(server)
            check(f"{name}: a new connection gets its own prelude", [d for d, _, _ in more] == want[:-1], more)
            check(f"{name}: and its own port", {a for _, a, _ in more}.isdisjoint(senders), more)
    check(f"{name}: logged", "opening, sent prelude" in relay.text() and "the server answered in" in relay.text())


def test_other(mode):
    """Other programs' packets pass as they are."""
    with udp() as server, udp("0.0.0.0") as client, Relay(mode, server) as relay:
        for size in (1, 73, 75, 1200):
            client.sendto(bytes(size), relay.addr)
        got = drain(server)
        check(f"{mode}: no prelude for other packets", [len(d) for d, _, _ in got] == [1, 73, 75, 1200], got)
        check(f"{mode}: at once", got and got[-1][2] - got[0][2] < 0.045)
        if got:
            server.sendto(b"answer", got[-1][1])
            check(f"{mode}: the answer arrives", recv(client)[0] == b"answer")


def test_port_in_use():
    """Direct mode with a program whose port cannot be shared."""
    with udp() as server, udp(share=False) as client, Relay("direct", server) as relay:
        client.sendto(DISCOVERY, relay.addr)
        got = drain(server)
        check("port not shareable: prelude, then packet", [d for d, _, _ in got] == [b"\0", b"\1", DISCOVERY], got)
        if got:
            check("port not shareable: from another port", got[0][1] != client.getsockname(), got)
            for i in range(3):
                server.sendto(b"%d" % i, got[0][1])
            check("port not shareable: answers come through the relay",
                  [recv(client) for _ in range(3)] == [(b"%d" % i, relay.addr) for i in range(3)])
            client.sendto(b"more", relay.addr)
            check("port not shareable: same port as before", recv(server) == (b"more", got[0][1]))


def test_silent_server():
    """No answer: the relay lets go of the port after 3 s, and a late answer still arrives."""
    with udp() as server, udp("0.0.0.0") as client, Relay("direct", server) as relay:
        client.sendto(DISCOVERY, relay.addr)
        sender = drain(server)[-1][1]
        time.sleep(3.2)
        check("silent server: logged", "no answer from the server in 3 s" in relay.text())
        server.sendto(b"late", sender)
        check("silent server: a late answer goes to the program", recv(client) == (b"late", server.getsockname()))


def test_running_call(new_connections=13):
    """A call that goes through the relay (the fallback) while Discord opens more connections."""
    arrivals = {"up": [], "down": []}
    running = True
    caller_port = []

    def server_side():
        while running:
            data, sender = recv(server, 0.2)
            if data and data[:1] == b"C":
                arrivals["up"].append(time.perf_counter())
                caller_port[:] = [sender]

    def client_side():
        while running:
            if recv(call, 0.2)[0]:
                arrivals["down"].append(time.perf_counter())

    def talk():
        while running:
            call.sendto(b"C" + bytes(100), relay.addr)
            if caller_port:
                server.sendto(b"S" + bytes(100), caller_port[0])
            time.sleep(0.01)

    with udp() as server, udp() as call, Relay("relay", server) as relay:
        threads = [threading.Thread(target=t) for t in (server_side, client_side, talk)]
        for t in threads:
            t.start()
        time.sleep(1)
        extra = [udp() for _ in range(new_connections)]
        for s in extra:
            s.sendto(DISCOVERY, relay.addr)
        time.sleep(1)
        running = False
        for t in threads:
            t.join()
        for way, times in arrivals.items():
            gap = max((b - a for a, b in zip(times, times[1:])), default=9) * 1000
            # Version 0.2.0 stopped for 50 ms per new connection, 650 ms here.
            check(f"{new_connections} new connections do not interrupt a call ({way}: {gap:.0f} ms at most)", gap < 250)


for m in ("relay", "direct"):
    test_opening(m, None)
    test_opening(m, b"\xde\xad\xbe\xef" * 8)
    test_other(m)
test_port_in_use()
test_silent_server()
test_running_call()

print("\nall relay tests passed" if not failures else f"\n{failures} relay test(s) FAILED")
sys.exit(1 if failures else 0)
