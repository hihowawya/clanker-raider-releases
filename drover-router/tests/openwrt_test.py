#!/usr/bin/env python3
"""
drover-router on real OpenWrt. Boots an OpenWrt x86-64 root filesystem (its own
procd, netifd, fw4 firewall and logd) as the router of a simulated home network,
installs Drover with install.sh the way a user would, and checks a phone's
Discord voice connections through it, firewall restarts, settings changes,
crash recovery and uninstalling.

    phone (192.168.50.2) --eth0-- OpenWrt (lan 192.168.50.1, wan 203.0.113.1) --eth1-- server (203.0.113.10)

    sudo python3 tests/openwrt_test.py openwrt-25.12.6-x86-64-rootfs.tar.gz

With --image it instead boots OpenWrt the way a firmware image made by
image/build-image.sh does: Drover's files and first-start settings are in the
root file system before the first boot, and nothing is installed by hand.

Needs root, iproute2, nft, unshare, nsenter and openssl. Uses bin/drover-router-x86_64.
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROUTER_DIR = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import router_test as rt  # noqa: E402

NS_PHONE, NS_ROUTER, NS_SERVER = "owrtp", "owrtr", "owrts"
sh = rt.sh
expect = rt.expect


def bridges_work():
    """netifd creates bridges with vlan_filtering set; some sandbox kernels lack that."""
    ns = "owrtbr"
    sh("ip", "netns", "add", ns, check=False)
    ok = sh("ip", "link", "add", "b0", "type", "bridge", "vlan_filtering", "0", ns=ns, check=False).returncode == 0
    sh("ip", "netns", "del", ns, check=False)
    return ok


NETWORK = """
config interface 'loopback'
	option device 'lo'
	option proto 'static'
	option ipaddr '127.0.0.1'
	option netmask '255.0.0.0'

config globals 'globals'
	option ula_prefix 'fd12:3456:789a::/48'
%(bridge)s
config interface 'lan'
	option device '%(lan)s'
	option proto 'static'
	option ipaddr '192.168.50.1'
	option netmask '255.255.255.0'

config interface 'wan'
	option device 'eth1'
	option proto 'static'
	option ipaddr '203.0.113.1'
	option netmask '255.255.255.0'
	option gateway '203.0.113.10'

config route
	option interface 'wan'
	option target '10.99.0.0/24'
	option gateway '203.0.113.10'
"""

BRIDGE = """
config device
	option name 'br-lan'
	option type 'bridge'
	list ports 'eth0'
"""

# First-start settings of the --image test (what build-image.sh puts in an image).
IMAGE_SETTINGS = {"LAN_IP": "192.168.50.1", "COUNTRY": "AE", "WIFI_SSID": "Drover test",
                  "WIFI_KEY": "drover-test-key", "ROOT_PASSWORD": "drover-test-pw"}


class OpenWrt:
    def __init__(self, rootfs_tar, image=False):
        self.image = image
        self.first_boot = {}
        self.tar = os.path.abspath(rootfs_tar)
        self.tmp = tempfile.mkdtemp(prefix="drover-openwrt-")
        self.root = os.path.join(self.tmp, "rootfs")
        self.server_log = os.path.join(self.tmp, "server.jsonl")
        self.console = os.path.join(self.tmp, "console.log")
        self.unshare = None
        self.init_pid = None
        self.server = None
        self.lan = "br-lan" if bridges_work() else "eth0"

    def run(self, script, check=False, timeout=180):
        """A shell command inside OpenWrt."""
        r = subprocess.run(["nsenter", "-t", str(self.init_pid), "-m", "-u", "-n", "-p", "-r", "-w",
                            "/bin/sh", "-c", script], capture_output=True, text=True, timeout=timeout)
        if check and r.returncode != 0:
            raise RuntimeError("on the router: %s\n-> exit %d\n%s%s" % (script, r.returncode, r.stdout, r.stderr))
        return r

    def up(self):
        os.makedirs(self.root)
        subprocess.run(["tar", "-xzf", self.tar, "-C", self.root], check=True)
        for ns in (NS_PHONE, NS_ROUTER, NS_SERVER):
            sh("ip", "netns", "del", ns, check=False)
            sh("ip", "netns", "add", ns)
            sh("ip", "link", "set", "lo", "up", ns=ns)
        sh("ip", "link", "add", "owrta", "netns", NS_PHONE, "type", "veth", "peer", "name", "owrtb", "netns", NS_ROUTER)
        sh("ip", "link", "set", "owrta", "name", "eth0", ns=NS_PHONE)
        sh("ip", "link", "set", "owrtb", "name", "eth0", ns=NS_ROUTER)
        sh("ip", "link", "add", "owrtc", "netns", NS_ROUTER, "type", "veth", "peer", "name", "owrtd", "netns", NS_SERVER)
        sh("ip", "link", "set", "owrtc", "name", "eth1", ns=NS_ROUTER)
        sh("ip", "link", "set", "owrtd", "name", "eth0", ns=NS_SERVER)
        sh("ip", "addr", "add", rt.PHONE + "/24", "dev", "eth0", ns=NS_PHONE)
        sh("ip", "link", "set", "eth0", "up", ns=NS_PHONE)
        sh("ip", "route", "add", "default", "via", "192.168.50.1", ns=NS_PHONE)
        sh("ip", "addr", "add", rt.SERVER + "/24", "dev", "eth0", ns=NS_SERVER)
        sh("ip", "addr", "add", rt.PRIVATE_SERVER + "/32", "dev", "lo", ns=NS_SERVER)
        sh("ip", "link", "set", "eth0", "up", ns=NS_SERVER)
        sh("ip", "route", "add", "default", "via", "203.0.113.1", ns=NS_SERVER)

        network = NETWORK % {"bridge": BRIDGE if self.lan == "br-lan" else "", "lan": self.lan}
        if self.image:
            # What build-image.sh puts into the image's root file system.
            sh("sh", os.path.join(ROUTER_DIR, "install.sh"), "stage", self.root, "x86_64", self.lan)
            os.makedirs(os.path.join(self.root, "etc/board.d"), exist_ok=True)
            subprocess.run(["sh", os.path.join(ROUTER_DIR, "image", "build-image.sh"), "--write-defaults",
                            os.path.join(self.root, "etc/board.d/99-drover-settings")],
                           env=dict(os.environ, **IMAGE_SETTINGS), check=True)
        else:
            with open(os.path.join(self.root, "etc/config/network"), "w") as f:
                f.write(network)
            # Drover's files, where a user would copy them.
            d = os.path.join(self.root, "root/drover")
            os.makedirs(os.path.join(d, "bin"))
            shutil.copy(os.path.join(ROUTER_DIR, "install.sh"), d)
            for name in ("drover-router-x86_64", "SHA256SUMS"):
                shutil.copy(os.path.join(ROUTER_DIR, "bin", name), os.path.join(d, "bin"))

        self.unshare = subprocess.Popen(
            ["ip", "netns", "exec", NS_ROUTER, "unshare", "--pid", "--fork", "--mount", "--uts", "--propagation",
             "private", "chroot", self.root, "/sbin/init"],
            stdin=subprocess.DEVNULL, stdout=open(self.console, "w"), stderr=subprocess.STDOUT)
        for _ in range(100):
            try:
                kids = open("/proc/%d/task/%d/children" % (self.unshare.pid, self.unshare.pid)).read().split()
            except OSError:
                kids = []
            if kids:
                self.init_pid = int(kids[0])
                break
            time.sleep(0.1)
        expect(self.init_pid, "OpenWrt's init did not start")
        if self.image:
            # The first start: OpenWrt writes its settings and starts what the image enabled.
            for _ in range(90):
                if self.run("pidof drover-router").stdout.strip() and \
                        self.run("ls /etc/uci-defaults/50-root-passwd 2>/dev/null").stdout.strip() == "":
                    break
                time.sleep(1)
            self.first_boot = {
                "drover_pid": self.run("pidof drover-router").stdout.strip(),
                "drover_table": self.nft_table(),
                "lan_ip": self.run("uci -q get network.lan.ipaddr").stdout.strip(),
                "shadow_root": self.run("grep '^root:' /etc/shadow").stdout.strip(),
                "board": self.run("cat /etc/board.json").stdout,
                "keep": self.run("sysupgrade -l").stdout,
            }
            # The test network's addresses on the WAN side (a home router gets these from the
            # provider's box), and the LAN without a bridge where this kernel can't make one.
            self.run("cat > /etc/config/network <<'EOF'\n%sEOF\n"
                     "uci set drover.main.lan='%s' && uci commit drover && "
                     "/etc/init.d/network restart && /etc/init.d/drover restart" % (network, self.lan), check=True)
        for _ in range(90):
            r = self.run("ubus call network.interface.lan status | jsonfilter -e '@.up';"
                         "ubus call network.interface.wan status | jsonfilter -e '@.up';"
                         "nft list table inet fw4 >/dev/null 2>&1 && echo fw4")
            if r.stdout.split() == ["true", "true", "fw4"]:
                break
            time.sleep(1)
        else:
            raise RuntimeError("OpenWrt did not bring up lan, wan and its firewall:\n" +
                               "".join(self.logs().splitlines(True)[-30:]))

        # OpenWrt's logd also reads the kernel's messages from /proc/kmsg, which this
        # container shares with the machine running it. When a program there reads them
        # too (a system logger such as rsyslog), logd can lose the race for a message and
        # then wait inside the kernel's read for the next one, answering no logread
        # meanwhile. A real router has no second reader: give logd an empty kernel log.
        self.run("mount -o bind /dev/null /proc/kmsg && /etc/init.d/log restart", check=True)
        for _ in range(40):
            try:
                if self.run("logread >/dev/null 2>&1 && echo ok", timeout=10).stdout.strip() == "ok":
                    break
            except subprocess.TimeoutExpired:
                pass
            time.sleep(0.25)
        else:
            raise RuntimeError("OpenWrt's log did not come back after restarting logd")

        self.server = subprocess.Popen(["ip", "netns", "exec", NS_SERVER, sys.executable, "-I", rt.__file__,
                                        "--role", "server", self.server_log])
        time.sleep(0.5)

    # The interface router_test's checks use.
    def client(self, steps):
        r = sh(sys.executable, "-I", rt.__file__, "--role", "client", json.dumps(steps), ns=NS_PHONE)
        return json.loads(r.stdout)

    def server_packets(self):
        time.sleep(0.2)
        if not os.path.exists(self.server_log):
            return []
        return [json.loads(line) for line in open(self.server_log) if line.strip()]

    def logs(self, match=None):
        """The router's log (only the lines with match), or a note if logread does not answer."""
        try:
            return self.run("logread" + (" -e '%s'" % match if match else ""), timeout=30).stdout
        except subprocess.TimeoutExpired:
            return "(logread did not answer within 30 s)\n"

    def relay_output(self):
        return self.logs("drover")

    def nft_table(self):
        r = sh("nft", "list", "table", "ip", "drover", ns=NS_ROUTER, check=False)
        return r.stdout if r.returncode == 0 else None

    def relay_pid(self):
        r = self.run("pidof drover-router")
        return r.stdout.strip()

    def wait_table(self, present=True, pid_not=None, timeout=20):
        for _ in range(timeout * 4):
            if (self.nft_table() is not None) == present and (not present or (self.relay_pid() and self.relay_pid() != pid_not)):
                return
            time.sleep(0.25)
        raise rt.Failure("drover table %s after %d s" % ("missing" if present else "still there", timeout))

    def down(self):
        if self.server:
            self.server.kill()
            self.server.wait()
        if self.init_pid:
            try:
                os.kill(self.init_pid, 9)  # init of its own PID namespace: everything in it goes
            except ProcessLookupError:
                pass
        if self.unshare:
            self.unshare.wait(timeout=30)
        for ns in (NS_PHONE, NS_ROUTER, NS_SERVER):
            sh("ip", "netns", "del", ns, check=False)
        shutil.rmtree(self.tmp, ignore_errors=True)


def installer_tests(net, test):
    """Installing with install.sh on a running OpenWrt, the way a user does it."""
    out = {}

    def install():
        r = net.run("cd /root/drover && sh ./install.sh")
        out["install"] = r.stdout + r.stderr
        expect(r.returncode == 0 and "Drover is running" in r.stdout, "install.sh failed:\n" + out["install"])
    test("install.sh installs and starts it", install)
    test("installer found the LAN device (%s)" % net.lan,
         lambda: expect("devices on %s" % net.lan in out.get("install", ""), out.get("install")))
    test("service is enabled at boot", lambda: expect("S95drover" in net.run("ls /etc/rc.d").stdout, "no S95drover"))
    test("kept across firmware upgrades",
         lambda: expect("/usr/sbin/drover-router" in net.run("cat /etc/sysupgrade.conf").stdout, "not in sysupgrade.conf"))
    test("rules only take the LAN's traffic",
         lambda: expect('iifname != "%s"' % net.lan in (net.nft_table() or ""), net.nft_table()))
    test("voice from the phone gets the prelude", lambda: rt.check_prelude(net, 50001, 9001))
    test("other UDP is left alone", lambda: rt.check_untouched(
        net, [{"sock": "v", "op": "send", "host": rt.SERVER, "port": 50002, "data": (b"z" * 100).hex()},
              {"sock": "v", "op": "recv"}], 50002, label="100-byte first packet"))

    def log_levels():
        log = net.relay_output()
        line = [l for l in log.splitlines() if "running:" in l]
        expect(line and "daemon.info" in line[-1], "start message not logged as info:\n" + log)
        expect("daemon.err" not in log, "errors in the log:\n" + log)
    test("log lines are info, not errors", log_levels)

    def report():
        r = net.run("/etc/init.d/drover report", timeout=60)
        expect("Drover is running." in r.stdout, r.stdout + r.stderr)
        expect("fixed since it started: 1" in r.stdout, "counter not shown:\n" + r.stdout)
        expect("sent the Drover prelude" in r.stdout, "no recent activity:\n" + r.stdout)
    test("/etc/init.d/drover report", report)

    def firewall_restart():
        net.run("/etc/init.d/firewall restart", check=True)
        expect(net.nft_table() is not None, "drover table gone after firewall restart")
        rt.check_prelude(net, 50003, 9003)
    test("firewall restart keeps it working", firewall_restart)

    def service_restart():
        pid = net.relay_pid()
        net.run("/etc/init.d/drover restart", check=True)
        net.wait_table(pid_not=pid)
        rt.check_prelude(net, 50004, 9004)
    test("service restart", service_restart)

    def wait_mode(want_length, old_pid):
        for _ in range(60):
            t = net.nft_table()
            if t and (("udp length 82" in t) == want_length) and net.relay_pid() not in ("", old_pid):
                return
            time.sleep(0.25)
        raise rt.Failure("mode change not applied:\n%s" % net.nft_table())

    def uci_change():
        # The way a user does it by hand...
        pid = net.relay_pid()
        net.run("uci set drover.main.mode=all && uci commit drover && /etc/init.d/drover reload", check=True)
        wait_mode(False, pid)
        # ...and the way LuCI's Save & Apply does it (a config.change event to procd).
        pid = net.relay_pid()
        net.run("uci set drover.main.mode=discord && uci commit drover && "
                "ubus call service event '{\"type\":\"config.change\",\"data\":{\"package\":\"drover\"}}'",
                check=True)
        wait_mode(True, pid)
    test("settings changed with uci apply right away", uci_change)

    def crash():
        pid = net.relay_pid()
        net.run("kill -9 %s" % pid, check=True)
        net.wait_table(pid_not=pid, timeout=20)
        rt.check_prelude(net, 50005, 9005)
    test("procd restarts it if it crashes", crash)

    def stop():
        net.run("/etc/init.d/drover stop", check=True)
        net.wait_table(present=False)
        expect(net.relay_pid() == "", "still running")
        rt.check_untouched(net, [{"sock": "v", "op": "send", "host": rt.SERVER, "port": 50006,
                                  "data": rt.discovery(9006).hex()},
                                 {"sock": "v", "op": "recv"}], 50006, label="stopped")
        net.run("/etc/init.d/drover start", check=True)
        net.wait_table()
    test("stop removes the rules, start brings them back", stop)

    def reinstall():
        net.run("uci set drover.main.verbose=1 && uci commit drover", check=True)
        r = net.run("cd /root/drover && sh ./install.sh")
        expect(r.returncode == 0, r.stdout + r.stderr)
        expect(net.run("uci get drover.main.verbose").stdout.strip() == "1", "settings were overwritten")
        rt.check_prelude(net, 50007, 9007)
    test("running install.sh again updates it and keeps settings", reinstall)

    def damaged():
        net.run("cd /root/drover/bin && cp SHA256SUMS /tmp/sums.bak && "
                "h=$(sed -n 's/^\\([0-9a-f]*\\)  drover-router-x86_64$/\\1/p' SHA256SUMS) && "
                "sed -i \"s/$h/$(echo $h | tr 0-9a-e 1-9a-f0)/\" SHA256SUMS && ! grep -q $h SHA256SUMS", check=True)
        r = net.run("cd /root/drover && sh ./install.sh")
        net.run("cp /tmp/sums.bak /root/drover/bin/SHA256SUMS", check=True)
        expect(r.returncode != 0 and "damaged" in r.stderr, "checksum mismatch not caught:\n" + r.stdout + r.stderr)
        expect(net.relay_pid() != "", "a failed update stopped the running one")
    test("a damaged download is refused", damaged)

    def uninstall():
        r = net.run("cd /root/drover && sh ./install.sh uninstall")
        expect(r.returncode == 0 and "removed" in r.stdout, r.stdout + r.stderr)
        expect(net.nft_table() is None, "table still there")
        left = net.run("ls /usr/sbin/drover-router /etc/init.d/drover /etc/config/drover /etc/drover /etc/rc.d/S95drover 2>/dev/null").stdout
        expect(left.strip() == "", "files left: " + left)
        expect("drover" not in net.run("cat /etc/sysupgrade.conf").stdout, "sysupgrade.conf not cleaned")
        rt.check_untouched(net, [{"sock": "v", "op": "send", "host": rt.SERVER, "port": 50008,
                                  "data": rt.discovery(9008).hex()},
                                 {"sock": "v", "op": "recv"}], 50008, label="uninstalled")
    test("uninstall removes everything", uninstall)

    def online_install():
        # The one-line install a user pastes, served from a web server on the "internet" side.
        # (Not "python -m http.server": it looks up its own name in DNS first, and there is no DNS here.)
        code = ("import functools, http.server, socketserver\n"
                "socketserver.TCPServer.allow_reuse_address = True\n"
                "h = functools.partial(http.server.SimpleHTTPRequestHandler, directory=%r)\n"
                "socketserver.TCPServer((%r, 8080), h).serve_forever()\n") % (ROUTER_DIR, rt.SERVER)
        web = subprocess.Popen(["ip", "netns", "exec", NS_SERVER, sys.executable, "-I", "-c", code],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            time.sleep(1)
            base = "http://%s:8080" % rt.SERVER
            r = net.run("cd /tmp && wget -q -O- %s/install.sh | DROVER_BASE=%s sh" % (base, base))
            expect(r.returncode == 0 and "downloading" in r.stdout and "Drover is running" in r.stdout,
                   r.stdout + r.stderr)
            rt.check_prelude(net, 50009, 9009)
            r = net.run("cd /tmp && wget -q -O- %s/install.sh | sh -s -- uninstall" % base)
            expect(r.returncode == 0 and "removed" in r.stdout, r.stdout + r.stderr)
            expect(net.nft_table() is None, "table still there")
        finally:
            web.kill()
            web.wait()
    test("one-line install and uninstall, downloading", online_install)


def image_tests(net, test):
    """A router that started from an image made by image/build-image.sh."""
    fb = net.first_boot

    def started():
        if not (fb["drover_pid"] and fb["drover_table"]):
            raise rt.Failure("not running after the first start:\n" + net.relay_output())
    test("Drover started by itself on the first start", started)
    test("first start used the image's LAN address",
         lambda: expect(fb["lan_ip"].split("/")[0] == IMAGE_SETTINGS["LAN_IP"], "lan address: %r" % fb["lan_ip"]))

    def password():
        h = fb["shadow_root"].split(":")[1]
        expect(h.startswith("$6$"), "no password set: %r" % fb["shadow_root"][:8])
        r = subprocess.run(["openssl", "passwd", "-6", "-salt", h.split("$")[2], "-stdin"],
                           input=IMAGE_SETTINGS["ROOT_PASSWORD"], capture_output=True, text=True)
        expect(r.stdout.strip() == h, "the stored password is not the image's")
    test("first start set the router password", password)

    def wifi():
        d = json.loads(fb["board"]).get("wlan", {}).get("defaults", {})
        ssid = d.get("ssids", {}).get("all", {})
        expect(d.get("country") == IMAGE_SETTINGS["COUNTRY"] and ssid.get("ssid") == IMAGE_SETTINGS["WIFI_SSID"] and
               ssid.get("key") == IMAGE_SETTINGS["WIFI_KEY"] and ssid.get("encryption") == "psk2", "wlan defaults: %r" % d)
    test("Wi-Fi settings wait for the radios", wifi)
    test("kept across firmware upgrades",
         lambda: expect("/usr/sbin/drover-router" in fb["keep"] and "/etc/init.d/drover" in fb["keep"],
                        "sysupgrade -l:\n" + fb["keep"]))
    test("voice from the phone gets the prelude", lambda: rt.check_prelude(net, 50001, 9001))

    def report():
        r = net.run("/etc/init.d/drover report", timeout=60)
        expect("Drover is running." in r.stdout and "fixed since it started: 1" in r.stdout, r.stdout + r.stderr)
    test("/etc/init.d/drover report", report)



def run(rootfs_tar, image=False):
    net = OpenWrt(rootfs_tar, image)
    results = []

    def test(name, fn):
        try:
            fn()
            results.append((name, None))
            print("PASS  " + name, flush=True)
        except Exception as e:  # noqa: BLE001
            results.append((name, e))
            print("FAIL  %s: %s" % (name, e), flush=True)
            try:
                print("      router log:\n" + "".join("        " + l for l in net.relay_output().splitlines(True)[-15:]),
                      flush=True)
            except Exception:  # noqa: BLE001
                pass

    try:
        net.up()
        release = net.run("cat /etc/openwrt_release | grep DISTRIB_DESCRIPTION").stdout.strip()
        print("booted %s, LAN on %s" % (release, net.lan), flush=True)

        if net.image:
            image_tests(net, test)
        else:
            installer_tests(net, test)
    finally:
        net.down()

    failed = [n for n, e in results if e]
    print("\n%d passed, %d failed" % (len(results) - len(failed), len(failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if a != "--image"]
    if len(args) != 1:
        print(__doc__)
        sys.exit(2)
    sys.exit(run(args[0], image="--image" in sys.argv[1:]))
