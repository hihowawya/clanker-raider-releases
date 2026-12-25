#!/usr/bin/env python3
"""drover-relay on a real Mac, with the real pf. Only the internet is fake: a tunnel
interface leads to voice servers, past an ISP that blocks every connection whose
first packet is Discord's 74-byte voice request.

    sudo python3 tests/mac_pf_test.py build/drover-relay UID [older drover-relay]
    sudo python3 tests/mac_pf_test.py installed UID    the service that runs already

UID is an ordinary user, whose sockets stand in for Discord's.
"""
import atexit
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

DISCOVERY = bytes([0, 1, 0, 70]) + bytes(70)
MAC, PEER, NET, SELFTEST_NET = "10.77.0.1", "10.77.0.2", "203.0.113.0/24", "192.0.2.0/24"
VOICE, VOICE2, SILENT = "203.0.113.5", "203.0.113.6", "203.0.113.66"
RELAY, UID, OLD_RELAY = None, None, None
relay_log = None
net = None
failures = 0


def run(*args, ok=True):
    r = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if ok and r.returncode:
        print(f"{' '.join(args)}: {r.stdout}")
    return r.stdout


def section(name):
    print(f"\n== {name}", flush=True)


def check(name, ok, detail=""):
    global failures
    print(("PASS " if ok else "FAIL ") + name + (f"  ({detail})" if detail != "" else ""), flush=True)
    if not ok:
        failures += 1
        if failures <= 5:
            dump()
    return ok


def dump():
    """What one wants to know after a failure."""
    print("   | relay log:")
    if relay_log and os.path.exists(relay_log):
        print("".join("   |   " + line for line in open(relay_log).readlines()[-25:]), end="")
    for args in (["-a", "com.apple/drover", "-s", "nat"], ["-a", "com.apple/drover", "-v", "-s", "rules"],
                 ["-v", "-s", "state"], ["-s", "info"]):
        print("   | pfctl " + " ".join(args))
        lines = [x for x in run("/sbin/pfctl", *args).splitlines(True) if "ALTQ" not in x]
        print("".join("   |   " + x for x in lines[:50]), end="")
    print("   | flows on the internet: " + ", ".join(
        f"{key}: {len(f.packets)} packets{' BLOCKED' if f.blocked else ''}" for key, f in list(net.flows.items())[-20:]),
        flush=True)


def checksum(data):
    data += b"\0" * (len(data) % 2)
    total = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return ~total & 0xFFFF


class Flow:
    """A connection, as the ISP and the server see it."""

    def __init__(self, first):
        self.blocked = len(first) == len(DISCOVERY)
        self.packets = []  # (when, data)
        self.talking = 0  # when the last voice packet came
        self.sent = 0


class Internet(threading.Thread):
    def __init__(self):
        super().__init__(daemon=True)
        self.flows = {}  # (the Mac's port, server, server's port): Flow
        self.down = False
        self.shut = set()  # the Mac's ports that get no answer
        self.bad_checksums = 0
        self.ticks = []  # shows when this machine was too busy to do anything
        self.open_tunnel()
        self.start()
        threading.Thread(target=self.speak, daemon=True).start()

    def open_tunnel(self):
        self.tunnel = socket.socket(socket.PF_SYSTEM, socket.SOCK_DGRAM, socket.SYSPROTO_CONTROL)
        self.tunnel.connect("com.apple.net.utun_control")
        name = self.tunnel.getsockopt(socket.SYSPROTO_CONTROL, 2, 32).split(b"\0")[0].decode()  # UTUN_OPT_IFNAME
        run("/sbin/ifconfig", name, "inet", MAC, PEER, "mtu", "1400", "up")
        run("/sbin/route", "-n", "add", "-net", NET, "-interface", name)
        self.name = name

    def like_vpn(self):
        """What a tunnel is like. The relay's self-test uses it, too."""
        run("/sbin/route", "-n", "add", "-net", SELFTEST_NET, "-interface", self.name)

    def like_wifi(self):
        """On Wi-Fi and Ethernet, macOS sends what is for the Mac's own address to lo0."""
        run("/sbin/route", "-n", "delete", "-net", SELFTEST_NET, ok=False)
        run("/sbin/route", "-n", "add", "-host", MAC, "127.0.0.1")

    def read_tunnel(self):
        return self.tunnel.recv(65536)[4:]

    def write_tunnel(self, packet):
        self.tunnel.send(struct.pack("!I", socket.AF_INET) + packet)

    def run(self):
        while True:
            packet = self.read_tunnel()
            if packet[0] >> 4 != 4 or packet[9] != 17:
                continue
            udp = packet[(packet[0] & 15) * 4:]
            port, server_port, length, udp_sum = struct.unpack("!4H", udp[:8])
            if udp_sum and checksum(packet[12:20] + struct.pack("!HH", 17, length) + udp[:length]):
                self.bad_checksums += 1
                continue
            self.received((port, socket.inet_ntoa(packet[16:20]), server_port), udp[8:length])

    def received(self, key, data):
        if self.down or key[0] in self.shut:
            return
        flow = self.flows.setdefault(key, Flow(data))
        if flow.blocked:
            return
        flow.packets.append((time.monotonic(), data))
        if data == DISCOVERY:
            self.send(key, b"\0\2" + data[2:])
        elif data[:1] == b"V":
            flow.talking = time.monotonic()
        elif data[:1] == b"E":
            self.send(key, data)

    def speak(self):
        """The servers' end of the calls: a packet every 20 ms for whoever talks."""
        while True:
            self.ticks.append(time.monotonic())
            for key, flow in list(self.flows.items()):
                if key[1] != SILENT and time.monotonic() - flow.talking < 1:
                    flow.sent += 1
                    self.send(key, b"S%d" % flow.sent)
            time.sleep(0.02)

    def send(self, key, data):
        port, server, server_port = key
        udp = struct.pack("!4H", server_port, port, 8 + len(data), 0) + data
        ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(udp), 0, 0, 64, 17, 0, socket.inet_aton(server),
                         socket.inet_aton(MAC))
        self.write_tunnel(ip[:10] + struct.pack("!H", checksum(ip)) + ip[12:] + udp)

    def flows_to(self, server):
        return {key[0]: flow for key, flow in list(self.flows.items()) if key[1:] == server}


def user_socket(uid=None):
    os.seteuid(uid or UID)
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    finally:
        os.seteuid(0)
    return s


def recv(sock, timeout):
    sock.settimeout(timeout)
    try:
        return sock.recvfrom(65536)
    except (socket.timeout, ConnectionRefusedError):
        return None, None


def longest_gap(times, start, end):
    times = [start] + [t for t in times if start < t < end] + [end]
    return max(b - a for a, b in zip(times, times[1:])) * 1000


class Call:
    """Discord's end of a voice connection."""

    def __init__(self, port, server=VOICE):
        self.server = (server, port)
        self.sock = user_socket()
        self.heard = []  # (when, sender)
        self.talking = False

    def open(self, timeout=3):
        self.sock.sendto(DISCOVERY, self.server)
        return recv(self.sock, timeout) == (b"\0\2" + DISCOVERY[2:], self.server)

    def port(self):
        return self.sock.getsockname()[1]

    def flow(self):
        """The connection as the server sees it, if it comes from Discord's own port."""
        return net.flows_to(self.server).get(self.port())

    def talk(self):
        self.talking = True
        for t in (self.speak, self.listen):
            threading.Thread(target=t, daemon=True).start()
        time.sleep(0.5)

    def speak(self):
        while self.talking:
            self.sock.sendto(b"V" + bytes(100), self.server)
            time.sleep(0.02)

    def listen(self):
        while self.talking:
            data, sender = recv(self.sock, 0.2)
            if data:
                self.heard.append((time.monotonic(), sender))

    def gaps(self, start):
        """The longest silence since then in ms, at the server and here"""
        end = time.monotonic()
        spoken = [t for f in net.flows_to(self.server).values() for t, d in f.packets if d[:1] == b"V"]
        return longest_gap(sorted(spoken), start, end), longest_gap([t for t, _ in self.heard], start, end)

    def check_gaps(self, name, start):
        up, down = self.gaps(start)
        machine = longest_gap(list(net.ticks), start, time.monotonic())
        return check(name, max(up, down) < machine + 150,
                     f"longest silence {up:.0f} ms up, {down:.0f} ms down; {machine:.0f} ms is the machine's own")


def open_calls(ports, timeout=3):
    """Discord opens many voice connections at once. True for each one that works."""
    calls = [Call(p) for p in ports]
    start = time.monotonic()
    for c in calls:
        c.sock.sendto(DISCOVERY, c.server)
    results = []
    for c in calls:
        answer = recv(c.sock, timeout)
        results.append(answer == (b"\0\2" + DISCOVERY[2:], c.server))
        if not results[-1]:
            seen = {key[0]: [f"{len(d)} bytes after {(t - start) * 1000:.0f} ms" for t, d in f.packets if t >= start]
                    for key, f in list(net.flows.items()) if key[1:] == c.server}
            print(f"     {c.port()} -> {c.server[1]} failed: got {answer}, a second later {recv(c.sock, 1)}; the server got "
                  f"{ {port: packets for port, packets in seen.items() if packets or port == c.port()} }")
            if relay_log:
                print("".join("     | " + x for x in open(relay_log) if f":{c.port()} " in x), end="")
    return results


def missed(before):
    """New calls whose first packet went to the server without the relay"""
    return [key for key, flow in list(net.flows.items()) if key not in before and flow.blocked]


class Relay:
    def __init__(self, *args, binary=None):
        global relay_log
        self.log = relay_log = os.path.join(tempfile.mkdtemp(), "relay.log")
        self.process = subprocess.Popen([binary or RELAY, "--uid", str(UID), "--log", self.log, *args])
        atexit.register(self.process.terminate)  # in case this test crashes

    def text(self):
        return open(self.log).read() if os.path.exists(self.log) else ""

    def wait_for(self, text, timeout=15, count=1):
        end = time.monotonic() + timeout
        while self.text().count(text) < count:
            if time.monotonic() > end or self.process.poll() is not None:
                return False
            time.sleep(0.05)
        return True

    def signal(self, sig):
        self.process.send_signal(sig)

    def stop(self):
        self.signal(signal.SIGCONT)
        self.process.terminate()
        code = self.process.wait(10)
        lines = self.text().splitlines(True)
        if len(lines) > 100:
            lines[20:-20] = ["...\n"]
        print("".join("   | " + line for line in lines), flush=True)
        return code


def test_vpn():
    section("direct mode with a VPN")
    net.like_vpn()
    relay = Relay()
    check("the relay picks direct mode", relay.wait_for("ready: calls go directly"))
    check("and sees that relay mode cannot work", "is a VPN on?" in relay.text())
    call = Call(19305)
    check("a call connects", call.open())
    check("from Discord's own port", call.flow() is not None)
    opened = open_calls(range(19310, 19323))
    check("13 connections at once", all(opened), opened if not all(opened) else "")
    net.like_wifi()
    check("the relay notices the new network", relay.wait_for("another address now", 15))
    check("and stays in direct mode", Call(19306).open() and "switching" not in relay.text())
    relay.stop()


def test_direct():
    section("direct mode")
    relay = Relay()
    if not check("the relay picks direct mode", relay.wait_for("ready: calls go directly"), run("sw_vers").split()[-3:]):
        relay.stop()
        return

    call = Call(19338)
    check("a call connects", call.open())
    flow = call.flow()
    if check("the server sees Discord's own port", flow and len(net.flows_to(call.server)) == 1,
             (call.port(), list(net.flows_to(call.server)))):
        data = [d for _, d in flow.packets]
        check("prelude, then Discord's packet", data == [b"\0", b"\1", DISCOVERY], data if len(data) != 3 else "")
        pause = (flow.packets[2][0] - flow.packets[1][0]) * 1000 if len(data) > 2 else 0
        check("50 ms apart", 45 < pause < 300, f"{pause:.0f} ms")

    call.talk()
    relay.signal(signal.SIGSTOP)
    start = time.monotonic()
    time.sleep(2)
    call.check_gaps("the call goes on while the relay is frozen", start)
    relay.signal(signal.SIGCONT)
    check("everything comes from the server's address", {s for _, s in call.heard} == {call.server},
          {s for _, s in call.heard})

    start = time.monotonic()
    opened = open_calls(range(19310, 19323))
    time.sleep(0.5)
    check("13 more connections at once", all(opened), opened if not all(opened) else "")
    call.check_gaps("and the call does not notice", start)

    s = user_socket()
    for server in ((VOICE, 19341), (VOICE2, 19342)):
        s.sendto(DISCOVERY, server)
    check("one socket, two servers", {recv(s, 3)[1], recv(s, 3)[1]} == {(VOICE, 19341), (VOICE2, 19342)})

    s = user_socket()
    s.connect((VOICE, 50007))
    s.send(DISCOVERY)
    answers = [recv(s, 3)[0]]
    s.send(b"E1")
    answers.append(recv(s, 3)[0])
    check("a program that connects its socket", answers == [b"\0\2" + DISCOVERY[2:], b"E1"], answers)
    ports = list(net.flows_to((VOICE, 50007)))
    check("from its own port", ports == [s.getsockname()[1]], (s.getsockname()[1], ports))

    other = Call(19343)
    other.sock = user_socket(1)
    check("another user's call connects", other.open())
    first = other.flow() and len(other.flow().packets[0][1])
    check("the relay opened it, too", first == 1, f"its first packet had {first} bytes" if first != 1 else "")

    s = user_socket()
    answers = []
    for i in range(3):
        s.sendto(b"E%d" % i, (VOICE, 55000))
        answers.append(recv(s, 3)[0])
    first = [[d for _, d in f.packets] for f in net.flows_to((VOICE, 55000)).values()]
    check("other programs' packets pass unchanged", answers == [b"E0", b"E1", b"E2"] and first == [answers],
          (answers, first) if first != [answers] else "")

    section("direct mode: someone else changes pf")
    start = time.monotonic()
    run("/sbin/pfctl", "-a", "com.apple/drover", "-F", "all")
    check("the relay notices that its rules are gone", relay.wait_for("ready:", 20, 2),
          f"{time.monotonic() - start:.0f} s")
    check("calls connect again", Call(19325).open())
    call.check_gaps("the running call does not notice", start)
    start = time.monotonic()
    run("/sbin/pfctl", "-F", "all")
    run("/sbin/pfctl", "-d", ok=False)
    check("the relay notices that all rules are gone and pf is off", relay.wait_for("ready:", 20, 3),
          f"{time.monotonic() - start:.0f} s")
    check("calls connect again", Call(19326).open())
    call.check_gaps("the running call does not notice", start)

    section("direct mode: the relay stops")
    check("still in direct mode", "switching" not in relay.text())
    start = time.monotonic()
    check("it ends cleanly", relay.stop() == 0)
    rules = run("/sbin/pfctl", "-a", "com.apple/drover", "-s", "rules") + run("/sbin/pfctl", "-a", "com.apple/drover",
                                                                              "-s", "nat")
    check("and takes its rules with it", "drover_skip" not in rules, rules if "drover_skip" in rules else "")
    time.sleep(1)
    call.check_gaps("the running call does not notice", start)
    relay = Relay()
    relay.wait_for("ready:")
    time.sleep(1)
    call.check_gaps("nor that the relay is back", start)
    check("the relay is in direct mode again", "ready: calls go directly" in relay.text())
    call.talking = False

    section("direct mode: calls stay silent")
    silent = [Call(p, SILENT) for p in (19330, 19331)]
    for c in silent:
        c.open()
        c.talk()
    check("the relay falls back to relay mode", relay.wait_for("ready: calls pass through the relay", 25))
    for c in silent:
        c.talking = False
    call = Call(19327)
    check("calls connect", call.open())
    check("through the relay", net.flows_to(call.server) and not call.flow())
    relay.stop()


def test_bursts(mode):
    section(f"{mode} mode: 390 new connections, 13 at a time")
    run("/sbin/pfctl", "-F", "states")  # sockets may get the port of an earlier one, for which pf still has a state
    relay = Relay("--mode", mode, "--verbose")
    check("the relay starts", relay.wait_for("ready:"))
    # Ports that go to 26 different listeners, see pf_rules() in drover-relay.c.
    for ports in range(19310, 19323), range(50040, 50053):
        before = set(net.flows)
        failed = sum(open_calls(ports, 1).count(False) for _ in range(15))
        check(f"all of them connect, ports {ports[0]}-{ports[-1]}", not failed, f"{failed} failed" if failed else "")
        check("none gets past the relay", not missed(before), missed(before) or "")
    if mode == "direct":
        returned = relay.text().count("our own packet")
        check("the relay's own packets do not come back to it", not returned, returned or "")
    # On the other ports the relay depends on pf to know whose packet it is.
    before = set(net.flows)
    failed = sum(open_calls(range(60050, 60063), 1).count(False) for _ in range(15))
    print(f"     on other ports, {failed} of 195 failed, and {len(missed(before))} got past the relay")
    relay.stop()


def unanswered(ports):
    """New calls. If the relay sends from their own ports, they get no answer."""
    for call in [Call(p) for p in ports]:
        call.sock.bind(("", 0))
        net.shut.add(call.port())
        call.sock.sendto(DISCOVERY, call.server)


def test_unanswered():
    section("the voice servers do not answer")
    relay = Relay()
    relay.wait_for("ready: calls go directly")
    call = Call(19332)
    check("a call connects", call.open())
    call.talk()
    time.sleep(6)
    start = time.monotonic()
    unanswered((19301, 19302, 19303))
    time.sleep(2)
    check("the relay leaves a running call alone", "switching" not in relay.text())
    call.check_gaps("which goes on", start)
    call.talking = False
    time.sleep(16)
    unanswered((19333, 19334, 19335))
    check("the relay tries relay mode", relay.wait_for("ready: calls pass through the relay", 10))
    call = Call(19336)
    check("calls connect", call.open())
    check("through the relay", net.flows_to(call.server) and not call.flow())
    net.down = True
    unanswered((19337, 19338, 19339))
    check("if that does not help, back to direct mode", relay.wait_for("ready: calls go directly", 10, 2))
    net.down = False
    check("calls connect again", Call(19340).open())
    net.shut.clear()  # later sockets may get the same ports
    relay.stop()


def test_relay():
    section("relay mode")
    relay = Relay("--mode", "relay")
    start = time.monotonic()
    check("the relay starts", relay.wait_for("ready: calls pass through the relay"))
    call = Call(19339)
    check("a call connects", call.open())
    check("through the relay", net.flows_to(call.server) and not call.flow())
    call.talk()
    now = time.monotonic()
    opened = open_calls(range(19310, 19323))
    time.sleep(0.5)
    check("13 more connections at once", all(opened), opened if not all(opened) else "")
    call.check_gaps("and the call does not notice", now)
    check("everything comes from the server's address", {s for _, s in call.heard} == {call.server})
    time.sleep(max(0, start + 25 - time.monotonic()))
    call.check_gaps("nothing interrupts it later", now)
    check("no false alarm about pf", relay.text().count("ready:") == 1 and "stopped" not in relay.text())
    call.talking = False
    check("the relay ends cleanly", relay.stop() == 0)


def test_update():
    section("update from an older version during a call")
    token = run("/sbin/pfctl", "-E").split("Token : ")[-1].strip()  # pf stays on, and so do its states
    old = Relay(binary=OLD_RELAY)
    check("the older version starts", old.wait_for("self-test ok"))
    call = Call(19340)
    check("a call connects", call.open())
    call.talk()
    now = time.monotonic()
    before = set(net.flows)
    open_calls(range(19310, 19323))
    time.sleep(0.5)
    print("     13 new connections interrupted the call for %.0f ms up, %.0f ms down in the older version, and %d of "
          "them got past it" % (*call.gaps(now), len(missed(before))))
    check("through the relay", not call.flow())
    old.stop()
    relay = Relay()
    check("the new version starts in direct mode", relay.wait_for("ready: calls go directly"))
    time.sleep(1)
    now = time.monotonic()
    time.sleep(1)
    check("the call goes direct", call.flow() is not None)
    call.check_gaps("and on", now)
    check("a new one connects, too", Call(19328).open())
    check("the relay stays in direct mode", "switching" not in relay.text())
    call.talking = False
    relay.stop()
    run("/sbin/pfctl", "-X", token)


def test_installed():
    global relay_log
    relay_log = "/Library/Logs/Drover/drover-relay.log"
    section("the installed service")
    call = Call(19344)
    check("a call connects", call.open())
    check("and goes direct", call.flow() is not None)
    call.talk()
    start = time.monotonic()
    opened = open_calls(range(19310, 19323))
    time.sleep(1)
    check("13 more connections at once", all(opened), opened if not all(opened) else "")
    call.check_gaps("and the call does not notice", start)
    call.talking = False


def main():
    global RELAY, UID, OLD_RELAY, net
    RELAY, UID = os.path.abspath(sys.argv[1]), int(sys.argv[2])
    OLD_RELAY = os.path.abspath(sys.argv[3]) if len(sys.argv) > 3 else None
    net = Internet()
    if sys.argv[1] == "installed":
        net.like_wifi()
        test_installed()
    else:
        section("without Drover")
        check("the ISP blocks calls", not Call(19300).open(1))
        test_vpn()
        test_direct()
        test_unanswered()
        test_relay()
        test_bursts("direct")
        test_bursts("relay")
        if OLD_RELAY:
            test_update()
    section("result")
    check("no damaged packets", not net.bad_checksums, net.bad_checksums)
    print(f"\n{failures} test(s) FAILED" if failures else "\nall pf tests passed")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
