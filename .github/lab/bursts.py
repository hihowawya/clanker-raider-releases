#!/usr/bin/env python3
"""Many bursts of new connections in both modes, with a VPN, and with the Mac's firewall on.

    sudo python3 .github/lab/bursts.py RELAY UID ROUNDS
"""
import os
import sys

sys.path.insert(0, "drover-mac/tests")
import mac_pf_test as t

t.RELAY, t.UID, rounds = os.path.abspath(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
t.net = t.Internet()
t.net.like_vpn()
for i in range(rounds):
    t.test_bursts("direct")
t.net.like_wifi()
for i in range(rounds):
    for mode in "direct", "relay":
        t.test_bursts(mode)

# With the Mac's own firewall set to block everything it can, answers from the server have to get through, too.
FIREWALL = "/usr/libexec/ApplicationFirewall/socketfilterfw"
options = "--setglobalstate", "--setstealthmode", "--setblockall"
for option in options:
    print(t.run(FIREWALL, option, "on").strip())
t.section("the Mac's firewall is on: an ordinary program without the relay")
s = t.user_socket()
s.sendto(b"E1", (t.VOICE, 1234))
t.check("gets its answer", t.recv(s, 2)[0] == b"E1")
for mode in "direct", "relay":
    t.test_bursts(mode)
for option in reversed(options):
    print(t.run(FIREWALL, option, "off").strip())
print(f"{t.failures} failures")
sys.exit(1 if t.failures else 0)
