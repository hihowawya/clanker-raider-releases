#!/usr/bin/env python3
"""Which rules does pfctl accept, and what do they match? Run as root with the user's uid."""
import socket
import subprocess
import sys

UID = int(sys.argv[1])
PRE = "pass out on ! lo0 inet proto udp from any to 192.0.2.0/24 port 19294:19344 "
SO_TRAFFIC_CLASS = 0x1086


def pfctl(*args, text=None):
    p = subprocess.run(["pfctl", *args], input=text, capture_output=True, text=True)
    return p.returncode, p.stdout, "\n".join(l for l in p.stderr.splitlines() if "ALTQ" not in l and l.strip())


print("== syntax")
good = []
for what in ["sc be", "sc bk", "sc bk_sys", "sc rd", "sc RD", "sc oam", "sc av", "sc rv", "sc vi", "sc vo", "sc ctl", "sc sig",
             "sc 3", "sc 0x13", "tos 0x04", "dscp ef", "dscp 0x04", "user != 0", "user != root", "user unknown",
             "user { 501, unknown }", f"user {UID} group 20", "tag X", "tagged X"]:
    code, out, err = pfctl("-n", "-v", "-a", "com.apple/lab", "-f", "-", text=PRE + what + " no state\n")
    first = err.splitlines()[-1] if err else ""
    print(f"  {what:24} {'ok' if code == 0 else 'NO':3} {out.strip().splitlines()[-1][-60:] if out.strip() else first}")
    if code == 0:
        good.append(what)

print("== what they match: 10 packets from root with each traffic class")
classes = {"none": None, "BK_SYS": 100, "BK": 200, "BE": 0, "RD": 300, "OAM": 400, "AV": 500, "RV": 600, "VI": 700, "VO": 800,
           "CTL": 900, "tos 0x04": "tos", "tos 0x02": "ecn"}
marks = [g for g in good if g.startswith(("sc", "tos", "dscp"))] + ["user != 0"]
pfctl("-E")
print(" " * 12 + "".join(f"{m:>11}" for m in marks))
for name, value in classes.items():
    pfctl("-a", "com.apple/lab", "-f", "-", text="".join(PRE + m + " no state\n" for m in marks))
    counts = []
    # the last matching rule counts the packet, so ask for one rule at a time
    for m in marks:
        pfctl("-a", "com.apple/lab", "-f", "-", text=PRE + m + " no state\n")
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.IPPROTO_IP, socket.IP_TTL, 1)
        try:
            if value == "tos":
                s.setsockopt(socket.IPPROTO_IP, socket.IP_TOS, 4)
            elif value == "ecn":
                s.setsockopt(socket.IPPROTO_IP, socket.IP_TOS, 2)
            elif value is not None:
                s.setsockopt(socket.SOL_SOCKET, SO_TRAFFIC_CLASS, value)
        except OSError as e:
            counts.append("err%d" % e.errno)
            continue
        for _ in range(10):
            s.sendto(b"x", ("192.0.2.1", 19300))
        s.close()
        out = pfctl("-a", "com.apple/lab", "-v", "-s", "rules")[1]
        counts.append(out.split("Packets:")[1].split()[0] if "Packets:" in out else "?")
    print(f"  {name:10}" + "".join(f"{c:>11}" for c in counts))
pfctl("-a", "com.apple/lab", "-F", "all")
