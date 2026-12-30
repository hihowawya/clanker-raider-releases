#!/usr/bin/env python3
"""Imitates a Discord call of a user who is heard fine, or whose sound stalls, pauses or has holes.

    voice_call.py clean|stalls|pauses|holes SECONDS RECORDING
        writes what tcpdump would record on the user's computer, without waiting

    voice_call.py clean|stalls|pauses|holes SECONDS TIMES USER_IP SERVER_IP
        sends the call between two addresses of this computer, and writes just before and
        just after which moment each of the user's packets left
"""
import random
import socket
import struct
import sys
import time

kind, seconds, output, addresses = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4:]


def rtp(seq, stamp, who):
    return struct.pack("!BBHII", 0x90, 0x78, seq & 0xFFFF, stamp & 0xFFFFFFFF, who) + bytes(110)


def packets():
    """(seconds since the start, sent by the user, contents)"""
    chance = random.Random(1)  # the same call every time
    seq, stamp = 65500, 0xFFFFFFFF - 48000  # both wrap around soon
    for i in range(seconds * 50):
        t = i * 0.02
        if kind == "pauses" and 3 < t % 5 < 3.6:
            stamp += 960 if t % 10 < 5 else 0  # sometimes the clock goes on meanwhile
            continue
        if kind == "holes" and 4 < t % 6 < 4.3:  # the sound never becomes a packet
            continue
        leaves = t + chance.uniform(0, 0.004)
        if kind == "stalls" and 2 < t % 4 < 2.3:  # nothing for 300 ms, then all at once
            leaves = t - t % 4 + 2.3
        yield leaves, True, rtp(seq, stamp, 0x1111)
        seq, stamp = seq + 1, stamp + 960
    for i in range(seconds // 2):  # Discord pings its server
        yield 2 * i, True, bytes.fromhex("1337cafe") + struct.pack("!I", i)
        yield 2 * i + (0.14 if i == 2 else 0.04), False, bytes.fromhex("1337f00d") + struct.pack("!I", i)
    for i in range(seconds * 50):  # two others: one is fine, one loses every 20th packet and jitters
        yield i * 0.02, False, rtp(100 + i, 5000 + i * 960, 0x2222)
        if i % 20:
            yield i * 0.02 + chance.uniform(0, 0.09), False, rtp(100 + i, 5000 + i * 960, 0x3333)


def record(call):
    user, server = socket.inet_aton("10.0.0.2"), socket.inet_aton("10.0.0.3")
    with open(output, "wb") as f:
        f.write(struct.pack("=IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 96, 1))
        for t, by_user, data in call:
            port = 50001 if t < seconds / 2 else 50002  # Discord changes it once a minute
            ends, ports = (user + server, (port, 19315)) if by_user else (server + user, (19315, port))
            data = struct.pack("!BBHIBBH8s", 0x45, 0, 28 + len(data), 0, 64, 17, 0, ends) + struct.pack(
                "!HHHH", *ports, 8 + len(data), 0) + data
            frame = bytes(12) + b"\x08\x00" + data
            f.write(struct.pack("=IIII", 1767139200 + int(t), int(t % 1 * 1e6), min(len(frame), 96), len(frame)))
            f.write(frame[:96])


def send(call):
    server, user = (socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(2))
    user.bind((addresses[0], 0))
    server.bind((addresses[1], 19315))
    start = time.time()
    with open(output, "w") as f:
        for t, by_user, data in call:
            while time.time() < start + t:
                time.sleep(0.0005)
            before = time.time()
            if by_user:
                user.sendto(data, server.getsockname())
                print("%.6f %.6f" % (before, time.time()), file=f)
            else:
                server.sendto(data, user.getsockname())


(send if addresses else record)(sorted(packets(), key=lambda packet: packet[0]))
