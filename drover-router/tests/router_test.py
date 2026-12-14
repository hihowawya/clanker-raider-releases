#!/usr/bin/env python3
"""
End-to-end test for drover-router in a simulated home network (Linux network
namespaces; needs root, iproute2 and nft):

    phone (192.168.50.2) --br-lan-- router (NAT, drover-router) --wan-- server (203.0.113.10, 10.99.0.10)

The "server" records every UDP packet it gets and answers like a Discord
voice server: a 74-byte IP discovery request gets a 74-byte response with the
address it saw, anything else is echoed back.

    sudo python3 tests/router_test.py build/drover-router
"""

import json
import os
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

SERVER = "203.0.113.10"
PRIVATE_SERVER = "10.99.0.10"
ROUTER_WAN = "203.0.113.1"
ROUTER_LAN = "192.168.50.1"
PHONE = "192.168.50.2"
SERVER_PORTS = [50001, 50002, 50003, 50004, 50005, 50006, 50007, 50008, 50009, 19300, 40000]
PACKET_FILE_CONTENT = b"DROVER-TEST-PACKET"

TAG = "drv%d" % (os.getpid() % 100000)
# Run the relay through an emulator, e.g. DROVER_TEST_WRAP=qemu-mips-static for a big-endian MIPS build.
WRAP = os.environ.get("DROVER_TEST_WRAP", "").split()
NS_PHONE, NS_ROUTER, NS_SERVER = TAG + "p", TAG + "r", TAG + "s"


def sh(*args, check=True, ns=None, **kw):
    cmd = (["ip", "netns", "exec", ns] if ns else []) + list(args)
    return subprocess.run(cmd, check=check, capture_output=True, text=True, **kw)


def discovery(ssrc):
    return struct.pack(">HHI", 1, 70, ssrc) + b"\0" * 64 + struct.pack(">H", 0)


# ---------------------------------------------------------------------------
# Roles run inside the namespaces
# ---------------------------------------------------------------------------

def role_server(log_path):
    socks = []
    for addr in (SERVER, PRIVATE_SERVER):
        for port in SERVER_PORTS:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.bind((addr, port))
            socks.append(s)
    log = open(log_path, "a", buffering=1)
    while True:
        ready, _, _ = select.select(socks, [], [])
        for s in ready:
            data, src = s.recvfrom(65535)
            here = s.getsockname()
            log.write(json.dumps({"t": time.time(), "src": list(src), "dst": list(here), "data": data.hex()}) + "\n")
            if len(data) == 74 and data[:4] == b"\x00\x01\x00\x46":
                ip = src[0].encode().ljust(64, b"\0")
                s.sendto(struct.pack(">HH", 2, 70) + data[4:8] + ip + struct.pack(">H", src[1]), src)
            elif len(data) > 2 and data != PACKET_FILE_CONTENT:  # like Discord, ignore the prelude
                s.sendto(b"echo:" + data, src)


def role_client(spec_json):
    """Runs a list of steps on fresh sockets; prints a JSON result."""
    spec = json.loads(spec_json)
    socks, out = {}, {}
    for step in spec:
        name = step["sock"]
        if name not in socks:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.bind((PHONE, 0))
            socks[name] = s
            out[name] = {"port": s.getsockname()[1], "replies": []}
        s = socks[name]
        if step["op"] == "send":
            s.sendto(bytes.fromhex(step["data"]), (step["host"], step["port"]))
        elif step["op"] == "recv":
            s.settimeout(step.get("timeout", 2.0))
            t0 = time.time()
            try:
                data, src = s.recvfrom(65535)
                out[name]["replies"].append({"src": list(src), "data": data.hex(), "rtt": time.time() - t0})
            except socket.timeout:
                out[name]["replies"].append(None)
        elif step["op"] == "sleep":
            time.sleep(step["sec"])
    print(json.dumps(out))


# ---------------------------------------------------------------------------
# Test harness
# ---------------------------------------------------------------------------

class Net:
    def __init__(self, relay_bin):
        self.relay_bin = os.path.abspath(relay_bin)
        self.tmp = tempfile.mkdtemp(prefix="drover-router-test-")
        self.server_log = os.path.join(self.tmp, "server.jsonl")
        self.relay = None
        self.relay_log = None
        self.server = None

    def up(self):
        for ns in (NS_PHONE, NS_ROUTER, NS_SERVER):
            sh("ip", "netns", "add", ns)
            sh("ip", "link", "set", "lo", "up", ns=ns)
        # phone <-> router: the router's port lan1 is in the bridge br-lan, as on OpenWrt
        sh("ip", "link", "add", TAG + "a", "netns", NS_PHONE, "type", "veth", "peer", "name", TAG + "b", "netns", NS_ROUTER)
        sh("ip", "link", "set", TAG + "a", "name", "eth0", ns=NS_PHONE)
        sh("ip", "link", "set", TAG + "b", "name", "lan1", ns=NS_ROUTER)
        sh("ip", "link", "add", "br-lan", "type", "bridge", ns=NS_ROUTER)
        sh("ip", "link", "set", "lan1", "master", "br-lan", ns=NS_ROUTER)
        sh("ip", "link", "set", "lan1", "up", ns=NS_ROUTER)
        # router <-> server
        sh("ip", "link", "add", TAG + "c", "netns", NS_ROUTER, "type", "veth", "peer", "name", TAG + "d", "netns", NS_SERVER)
        sh("ip", "link", "set", TAG + "c", "name", "wan", ns=NS_ROUTER)
        sh("ip", "link", "set", TAG + "d", "name", "eth0", ns=NS_SERVER)

        sh("ip", "addr", "add", PHONE + "/24", "dev", "eth0", ns=NS_PHONE)
        sh("ip", "link", "set", "eth0", "up", ns=NS_PHONE)
        sh("ip", "route", "add", "default", "via", ROUTER_LAN, ns=NS_PHONE)

        sh("ip", "addr", "add", ROUTER_LAN + "/24", "dev", "br-lan", ns=NS_ROUTER)
        sh("ip", "addr", "add", ROUTER_WAN + "/24", "dev", "wan", ns=NS_ROUTER)
        sh("ip", "link", "set", "br-lan", "up", ns=NS_ROUTER)
        sh("ip", "link", "set", "wan", "up", ns=NS_ROUTER)
        sh("ip", "route", "add", "10.99.0.0/24", "via", SERVER, ns=NS_ROUTER)
        sh("sysctl", "-qw", "net.ipv4.ip_forward=1", ns=NS_ROUTER)

        sh("ip", "addr", "add", SERVER + "/24", "dev", "eth0", ns=NS_SERVER)
        sh("ip", "addr", "add", PRIVATE_SERVER + "/32", "dev", "lo", ns=NS_SERVER)
        sh("ip", "link", "set", "eth0", "up", ns=NS_SERVER)
        sh("ip", "route", "add", "default", "via", ROUTER_WAN, ns=NS_SERVER)

        # What OpenWrt's firewall does for LAN -> WAN: masquerade.
        nat = ("table ip fwtest {\n"
               "  chain srcnat { type nat hook postrouting priority srcnat; oifname \"wan\" masquerade; }\n"
               "}\n")
        subprocess.run(["ip", "netns", "exec", NS_ROUTER, "nft", "-f", "-"], input=nat, text=True, check=True)

        self.server = subprocess.Popen(["ip", "netns", "exec", NS_SERVER, sys.executable, "-I", os.path.abspath(__file__),
                                        "--role", "server", self.server_log])
        time.sleep(0.5)

    def start_relay(self, *args):
        self.relay_log = os.path.join(self.tmp, "relay-%d.log" % int(time.time() * 1000))
        self.relay = subprocess.Popen(["ip", "netns", "exec", NS_ROUTER] + WRAP + [self.relay_bin, "--verbose"] + list(args),
                                      stdout=open(self.relay_log, "w"), stderr=subprocess.STDOUT)
        for _ in range(50):
            if "running" in self.relay_output():
                return
            if self.relay.poll() is not None:
                raise RuntimeError("drover-router exited:\n" + self.relay_output())
            time.sleep(0.1)
        raise RuntimeError("drover-router did not start:\n" + self.relay_output())

    def stop_relay(self):
        if self.relay and self.relay.poll() is None:
            self.relay.send_signal(signal.SIGTERM)
            self.relay.wait(timeout=10)
        self.relay = None

    def relay_output(self):
        return open(self.relay_log).read() if self.relay_log else ""

    def has_proc(self):
        return sh("cat", "/proc/net/nf_conntrack", ns=NS_ROUTER, check=False).returncode == 0

    def has_netlink(self):
        r = sh(*(WRAP + [self.relay_bin, "--check"]), ns=NS_ROUTER, check=False)
        return "connection table: ctnetlink" in r.stdout

    def nft_table(self):
        r = sh("nft", "list", "table", "ip", "drover", ns=NS_ROUTER, check=False)
        return r.stdout if r.returncode == 0 else None

    def client(self, steps):
        r = sh(sys.executable, "-I", os.path.abspath(__file__), "--role", "client", json.dumps(steps), ns=NS_PHONE)
        return json.loads(r.stdout)

    def server_packets(self):
        time.sleep(0.2)
        if not os.path.exists(self.server_log):
            return []
        return [json.loads(line) for line in open(self.server_log) if line.strip()]

    def down(self):
        self.stop_relay()
        if self.server:
            self.server.kill()
            self.server.wait()
        for ns in (NS_PHONE, NS_ROUTER, NS_SERVER):
            sh("ip", "netns", "del", ns, check=False)


# ---------------------------------------------------------------------------
# Checks
# ---------------------------------------------------------------------------

def packets_from(pkts, src):
    return [p for p in pkts if tuple(p["src"]) == tuple(src)]


def find_flow_src(pkts, data_hex, dst_port, after=0.0):
    for p in pkts:
        if p["data"] == data_hex and p["dst"][1] == dst_port and p["t"] >= after:
            return tuple(p["src"])
    return None


class Failure(Exception):
    pass


def expect(cond, msg):
    if not cond:
        raise Failure(msg)


def voice_flow(net, port, ssrc, extra=3, host=SERVER):
    """A Discord-like flow: discovery, its response, then a few voice-sized packets."""
    disc = discovery(ssrc)
    steps = [{"sock": "v", "op": "send", "host": host, "port": port, "data": disc.hex()},
             {"sock": "v", "op": "recv"}]
    for i in range(extra):
        steps += [{"sock": "v", "op": "send", "host": host, "port": port, "data": (b"voice-%d-%d" % (ssrc, i)).hex()},
                  {"sock": "v", "op": "recv"}]
    t0 = time.time()
    res = net.client(steps)["v"]
    return disc, res, t0


def check_prelude(net, port, ssrc, with_file=False, host=SERVER):
    disc, res, t0 = voice_flow(net, port, ssrc, host=host)
    replies = res["replies"]
    expect(all(r is not None for r in replies), "some replies never arrived: %r" % replies)
    for r in replies:
        expect(tuple(r["src"]) == (host, port), "reply came from %r, not the server %s:%d" % (r["src"], host, port))
    expect(replies[0]["data"][:8] == "00020046", "first reply is not a discovery response")
    for i, r in enumerate(replies[1:]):
        expect(bytes.fromhex(r["data"]) == b"echo:" + (b"voice-%d-%d" % (ssrc, i)), "echo %d is wrong" % i)

    pkts = net.server_packets()
    src = find_flow_src(pkts, disc.hex(), port, after=t0 - 1)
    expect(src is not None, "server never got the discovery packet")
    flow = packets_from(pkts, src)
    want = ([PACKET_FILE_CONTENT.hex()] if with_file else []) + ["00", "01", disc.hex()]
    got = [p["data"] for p in flow[:len(want)]]
    expect(got == want, "server got %r first, wanted %r" % (got, want))
    gap = flow[len(want) - 1]["t"] - flow[len(want) - 2]["t"]
    expect(gap >= 0.045, "only %.1f ms between the prelude and the first packet" % (gap * 1000))
    expect(src[1] != res["port"], "flow kept the phone's own port; it did not go through the relay")
    # The discovery response carries the address the server saw: the relay's.
    resp = bytes.fromhex(replies[0]["data"])
    seen_port = struct.unpack(">H", resp[72:74])[0]
    expect(seen_port == src[1], "discovery response port %d != relay port %d" % (seen_port, src[1]))
    return src


def check_untouched(net, steps_first, port, host=SERVER, label=""):
    """Flow should go straight through NAT: no prelude, the phone's own port kept."""
    t0 = time.time()
    res = net.client(steps_first)["v"]
    pkts = net.server_packets()
    mine = [p for p in pkts if p["t"] >= t0 - 1 and p["dst"] == [host, port]]
    expect(mine, "%s: server got nothing" % label)
    src = tuple(mine[0]["src"])
    expect(src[1] == res["port"], "%s: source port changed (%d -> %d): it went through the relay" % (label, res["port"], src[1]))
    expect(all(p["data"] not in ("00", "01") for p in packets_from(pkts, src)), "%s: got a prelude" % label)
    expect(all(r is not None for r in res["replies"]), "%s: replies missing" % label)
    return res


def run(relay_bin):
    net = Net(relay_bin)
    results = []

    def test(name, fn, skip=None):
        if skip:
            results.append((name, "skip"))
            print("SKIP  %s (%s)" % (name, skip), flush=True)
            return
        try:
            fn()
            results.append((name, None))
            print("PASS  " + name, flush=True)
        except Exception as e:  # noqa: BLE001
            results.append((name, e))
            print("FAIL  %s: %s" % (name, e), flush=True)
            print("      relay log:\n" + "".join("        " + l for l in net.relay_output().splitlines(True)[-15:]), flush=True)

    try:
        net.up()
        packet_file = os.path.join(net.tmp, "drover-packet.bin")
        open(packet_file, "wb").write(PACKET_FILE_CONTENT)
        missing_packet = os.path.join(net.tmp, "none.bin")

        net.start_relay("--packet", missing_packet)
        test("nft table is installed", lambda: expect(net.nft_table() and "redirect to :7853" in net.nft_table(),
                                                      "table missing:\n%s" % net.nft_table()))
        test("voice flow on 50001 gets the prelude, replies come from the server",
             lambda: check_prelude(net, 50001, 1001))
        test("voice flow on 19300 gets the prelude", lambda: check_prelude(net, 19300, 1002))

        def non_voice_first():
            steps = [{"sock": "v", "op": "send", "host": SERVER, "port": 50002, "data": (b"x" * 100).hex()},
                     {"sock": "v", "op": "recv"},
                     {"sock": "v", "op": "send", "host": SERVER, "port": 50002, "data": discovery(1003).hex()},
                     {"sock": "v", "op": "recv"}]
            check_untouched(net, steps, 50002, label="100-byte first packet")
        test("flow whose first packet is not a discovery is left alone", non_voice_first)

        test("other ports are left alone", lambda: check_untouched(
            net, [{"sock": "v", "op": "send", "host": SERVER, "port": 40000, "data": discovery(1004).hex()},
                  {"sock": "v", "op": "recv"}], 40000, label="port 40000"))
        test("private addresses are left alone", lambda: check_untouched(
            net, [{"sock": "v", "op": "send", "host": PRIVATE_SERVER, "port": 50001, "data": discovery(1005).hex()},
                  {"sock": "v", "op": "recv"}], 50001, host=PRIVATE_SERVER, label="10.99.0.10"))

        def concurrent():
            steps = []
            for name, port, ssrc in (("a", 50003, 2001), ("b", 50004, 2002)):
                steps += [{"sock": name, "op": "send", "host": SERVER, "port": port, "data": discovery(ssrc).hex()}]
            steps += [{"sock": "a", "op": "recv"}, {"sock": "b", "op": "recv"}]
            for i in range(5):
                for name, port in (("a", 50003), ("b", 50004)):
                    steps += [{"sock": name, "op": "send", "host": SERVER, "port": port, "data": (b"%s-%d" % (name.encode(), i)).hex()}]
                for name in ("a", "b"):
                    steps += [{"sock": name, "op": "recv"}]
            out = net.client(steps)
            for name, port in (("a", 50003), ("b", 50004)):
                reps = out[name]["replies"]
                expect(all(r is not None for r in reps), "%s: missing replies" % name)
                expect(all(tuple(r["src"]) == (SERVER, port) for r in reps), "%s: reply from wrong address" % name)
                expect([bytes.fromhex(r["data"]) for r in reps[1:]] == [b"echo:" + (b"%s-%d" % (name.encode(), i)) for i in range(5)],
                       "%s: replies mixed up" % name)
        test("two voice flows at once stay apart", concurrent)

        def hold_does_not_block():
            steps = [{"sock": "a", "op": "send", "host": SERVER, "port": 50005, "data": discovery(3001).hex()},
                     {"sock": "a", "op": "recv"},
                     {"sock": "b", "op": "send", "host": SERVER, "port": 50006, "data": discovery(3002).hex()},
                     {"sock": "a", "op": "send", "host": SERVER, "port": 50005, "data": b"during-hold".hex()},
                     {"sock": "a", "op": "recv"},
                     {"sock": "b", "op": "recv"}]
            out = net.client(steps)
            rtt = out["a"]["replies"][1]["rtt"]
            expect(out["a"]["replies"][1] is not None and out["b"]["replies"][0] is not None, "replies missing")
            expect(rtt < 0.035, "an existing flow waited %.1f ms while another started" % (rtt * 1000))
        test("a new voice flow's 50 ms wait does not stall others", hold_does_not_block)

        def restart_pickup():
            steps = [{"sock": "v", "op": "send", "host": SERVER, "port": 50007, "data": discovery(4001).hex()},
                     {"sock": "v", "op": "recv"},
                     {"sock": "v", "op": "sleep", "sec": 0.1}]
            # The client process keeps one socket across the restart, so do it all in one go via a thread.
            import threading
            result = {}

            def go():
                result["out"] = net.client(steps + [{"sock": "v", "op": "sleep", "sec": 1.5},
                                                    {"sock": "v", "op": "send", "host": SERVER, "port": 50007, "data": b"after-restart".hex()},
                                                    {"sock": "v", "op": "recv"}])
            th = threading.Thread(target=go)
            th.start()
            time.sleep(0.6)
            net.stop_relay()
            net.start_relay("--packet", missing_packet)
            th.join()
            reps = result["out"]["v"]["replies"]
            expect(reps[0] is not None, "no discovery response")
            expect(reps[1] is not None and bytes.fromhex(reps[1]["data"]) == b"echo:after-restart",
                   "flow did not survive a restart: %r" % reps[1])
            expect(tuple(reps[1]["src"]) == (SERVER, 50007), "reply after restart from %r" % reps[1]["src"])
        test("a running call survives a restart of the relay", restart_pickup)
        net.stop_relay()
        test("stopping removes the nft table", lambda: expect(net.nft_table() is None, "table still there"))
        test("after stopping, voice goes straight out", lambda: check_untouched(
            net, [{"sock": "v", "op": "send", "host": SERVER, "port": 50008, "data": discovery(5001).hex()},
                  {"sock": "v", "op": "recv"}], 50008, label="relay stopped"))

        available = {"netlink": net.has_netlink(), "proc": net.has_proc()}
        for lookup in ("proc", "netlink"):
            name = "lookup=%s with drover-packet.bin: prelude is file, 0x00, 0x01" % lookup
            if not available[lookup]:
                test(name, None, skip="this kernel has no %s" % ("ctnetlink" if lookup == "netlink" else "/proc/net/nf_conntrack"))
                continue
            net.start_relay("--packet", packet_file, "--lookup", lookup)
            test(name, lambda: check_prelude(net, 50009, 6000 + len(lookup), with_file=True))
            net.stop_relay()

        net.start_relay("--packet", missing_packet, "--mode", "all")
        test("mode=all: table has no length match", lambda: expect("length" not in net.nft_table(), net.nft_table()))

        def mode_all():
            t0 = time.time()
            steps = [{"sock": "v", "op": "send", "host": SERVER, "port": 50002, "data": (b"y" * 100).hex()},
                     {"sock": "v", "op": "recv"}]
            res = net.client(steps)["v"]
            expect(res["replies"][0] is not None, "no reply")
            pkts = [p for p in net.server_packets() if p["t"] >= t0 - 1]
            src = find_flow_src(pkts, (b"y" * 100).hex(), 50002)
            got = [p["data"] for p in packets_from(pkts, src)][:3]
            expect(got == ["00", "01", (b"y" * 100).hex()], "got %r" % got)
        test("mode=all: any first packet gets the prelude", mode_all)
        net.stop_relay()

        def bad_args():
            r = sh(*(WRAP + [net.relay_bin, "--lan", "br-lan; flush ruleset"]), ns=NS_ROUTER, check=False)
            expect(r.returncode == 2, "accepted a bad --lan")
            r = sh(*(WRAP + [net.relay_bin, "--ports", "1-2 } ; flush ruleset"]), ns=NS_ROUTER, check=False)
            expect(r.returncode == 2, "accepted bad --ports")
        test("bad arguments are refused", bad_args)
    finally:
        net.down()

    failed = [n for n, e in results if e and e != "skip"]
    skipped = [n for n, e in results if e == "skip"]
    print("\n%d passed, %d failed, %d skipped" % (len(results) - len(failed) - len(skipped), len(failed), len(skipped)))
    return 1 if failed else 0


if __name__ == "__main__":
    if len(sys.argv) >= 3 and sys.argv[1] == "--role":
        if sys.argv[2] == "server":
            role_server(sys.argv[3])
        elif sys.argv[2] == "client":
            role_client(sys.argv[3])
        sys.exit(0)
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    sys.exit(run(sys.argv[1]))
