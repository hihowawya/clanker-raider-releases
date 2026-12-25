#!/usr/bin/env python3
"""Many bursts of new connections in both modes, with a VPN, and with the Mac's firewall on.

    sudo python3 .github/lab/bursts.py RELAY UID ROUNDS
"""
import os
import sys
import time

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


# With the Mac's own firewall on, answers from the server have to get through, too.
FIREWALL = "/usr/libexec/ApplicationFirewall/socketfilterfw"


def ordinary():
    """Does a program get its answers without the relay?"""
    s = t.user_socket()
    try:
        s.sendto(b"E1", (t.VOICE, 1234))
    except OSError as e:
        return str(e)
    return "yes" if t.recv(s, 1)[0] == b"E1" else "no answer"


for options in ("--setglobalstate", "--setstealthmode"), ("--setblockall",):
    t.section("the Mac's firewall is on: " + " ".join(options))
    for option in options:
        print(t.run(FIREWALL, option, "on").strip())
    start = time.monotonic()
    while ordinary() != "yes" and time.monotonic() - start < 20:
        time.sleep(0.5)
    print(f"     does an ordinary program get its answer? {ordinary()}, after {time.monotonic() - start:.1f} s")
    if ordinary() == "yes":
        for mode in "direct", "relay":
            t.test_bursts(mode)
for option in "--setblockall", "--setstealthmode", "--setglobalstate":
    print(t.run(FIREWALL, option, "off").strip())
print(f"{t.failures} failures")
sys.exit(1 if t.failures else 0)
