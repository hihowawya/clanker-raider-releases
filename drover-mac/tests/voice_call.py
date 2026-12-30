#!/usr/bin/env python3
"""Imitates a Discord call between two addresses of this computer.

    voice_call.py CLIENT_IP SERVER_IP clean|stalls|pauses|holes SECONDS
"""
import heapq
import os
import random
import socket
import struct
import sys
import time

client_ip, server_ip, kind, seconds = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4])
events = []


def at(when, action, *args):
    heapq.heappush(events, (when, len(events), random.random(), action, args))


def open_socket(ip, port=0):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind((ip, port))
    s.setblocking(False)
    return s


def rtp(seq, stamp, ssrc):
    return struct.pack("!BBHII", 0x90, 0x78, seq & 0xFFFF, stamp & 0xFFFFFFFF, ssrc) + os.urandom(110)


def from_client(data):
    client.sendto(data, (server_ip, 19315))


def from_server(data):
    if peer:
        server.sendto(data, peer)


def reconnect():
    global client
    client = open_socket(client_ip)  # Discord does this once a minute


server, client, peer = open_socket(server_ip, 19315), open_socket(client_ip), None
start = time.time() + 0.2

t, seq, stamp = 0.0, 65500, 0xFFFFFFFF - 48000  # both wrap around soon
while t < seconds:
    silent = kind == "pauses" and 3 < t % 5 < 3.6  # sometimes the clock goes on meanwhile
    hole = kind == "holes" and 4 < t % 6 < 4.3  # the sound never becomes a packet
    if silent or hole:
        stamp += 960 if silent and t % 10 < 5 else 0
    else:
        leave = t + random.uniform(0, 0.004)
        if kind == "stalls" and 2 < t % 4 < 2.3:  # nothing for 300 ms, then all at once
            leave = t - t % 4 + 2.3
        at(start + leave, from_client, rtp(seq, stamp, 0x1111))
        seq, stamp = seq + 1, stamp + 960
    t += 0.02
at(start + seconds / 2, reconnect)
for i in range(int(seconds / 2)):
    at(start + 2 * i, from_client, bytes.fromhex("1337cafe") + struct.pack("!I", i))
for i in range(int(seconds * 50)):  # two others: one is fine, one loses every 20th packet and jitters
    at(start + i * 0.02, from_server, rtp(100 + i, 5000 + i * 960, 0x2222))
    if i % 20:
        at(start + i * 0.02 + random.uniform(0, 0.09), from_server, rtp(100 + i, 5000 + i * 960, 0x3333))

while time.time() < start + seconds + 0.5:
    while events and events[0][0] <= time.time():
        _, _, _, action, args = heapq.heappop(events)
        action(*args)
    try:
        while True:
            data, peer = server.recvfrom(2000)
            if len(data) == 8:
                at(time.time() + (0.14 if data[7] == 2 else 0.04), from_server, bytes.fromhex("1337f00d") + data[4:])
    except BlockingIOError:
        pass
    time.sleep(0.0005)
