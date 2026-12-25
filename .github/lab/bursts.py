#!/usr/bin/env python3
"""Many bursts of new connections in both modes, and with a VPN. Run as root with the user's uid and how often."""
import os
import sys

sys.path.insert(0, "drover-mac/tests")
import mac_pf_test as t

t.RELAY, t.UID = os.path.abspath("drover-mac/build/drover-relay"), int(sys.argv[1])
rounds = int(sys.argv[2])
t.net = t.Internet()
t.net.like_vpn()
for i in range(rounds):
    t.test_bursts("direct")
t.net.like_wifi()
for i in range(rounds):
    for mode in "direct", "relay":
        t.test_bursts(mode)
print(f"{t.failures} failures")
