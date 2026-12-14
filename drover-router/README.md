# Drover for routers

Drover's Discord voice fix, running on your router instead of on each device.
Every phone, tablet, console and computer on the router's Wi-Fi gets working
Discord voice chat, with nothing to install on them. It is the voice trick of
[Drover for Windows](https://github.com/hdrover/discord-drover), moved to the
router.

It does not route your traffic through a proxy or VPN, and it leaves
everything except the start of Discord voice connections alone.

## What you need

- A router running **OpenWrt 22.03 or newer** (tested on 24.10.8 and 25.12.6).
  Many D-Link models can run OpenWrt: find yours, with its hardware version, at
  <https://openwrt.org/toh/d-link/start>.
- Your devices must connect to *this* router (its Wi-Fi or its LAN ports). It
  can sit behind your internet provider's box; that's fine.
- Router still on its maker's software? See
  [A firmware image with Drover already in it](#a-firmware-image-with-drover-already-in-it).
- SSH to the router. On a Mac, open Terminal and type `ssh root@192.168.1.1`
  (OpenWrt's usual address).

## Install

On the router, over SSH, paste:

```sh
wget -O- https://raw.githubusercontent.com/hihowawya/clanker-raider-releases/refs/heads/claude/discord-drover-mac-kaqkp2/drover-router/install.sh | sh
```

It picks the right program for the router's processor, checks its checksum,
sets Drover up as a service that starts with the router, and checks that it
runs. It ends with:

```
Drover is running on this router, for devices on br-lan.
```

Then join a Discord voice channel on your phone (on this router's Wi-Fi).

## Is it working?

```sh
/etc/init.d/drover report
```

```
Drover is running.
Discord voice connections it has fixed since it started: 3
Recent activity:
... drover: voice: 192.168.1.23:54012 -> 66.22.231.10:50004, sent the Drover prelude
```

Each time a device joins a voice channel you should see a `voice:` line.

## Settings

In `/etc/config/drover` (after a change: `/etc/init.d/drover restart`):

| Option    | Default                          | What it is |
|-----------|----------------------------------|------------|
| `enabled` | `1`                              | `0` turns it off |
| `lan`     | your LAN, usually `br-lan`       | Network devices whose Discord voice is fixed, space-separated (`br-lan br-guest`) |
| `ports`   | `19294-19344, 50000-65535`       | Discord's voice ports |
| `mode`    | `discord`                        | `discord`: only connections that start like Discord voice. `all`: every UDP connection to those ports gets the trick (try this if voice still fails) |
| `packet`  | `/etc/drover/drover-packet.bin`  | Optional extra first packet, like `drover-packet.bin` on Windows |
| `verbose` | `0`                              | `1` logs every connection |

**Guest Wi-Fi:** add its device to `lan` (for example `br-lan br-guest`), and
let the guest zone reach Drover on the router:

```sh
uci add firewall rule
uci set firewall.@rule[-1].name='Allow-Drover-guest'
uci set firewall.@rule[-1].src='guest'
uci set firewall.@rule[-1].proto='udp'
uci set firewall.@rule[-1].dest_port='7853'
uci set firewall.@rule[-1].target='ACCEPT'
uci commit firewall && /etc/init.d/firewall restart
```

## Remove

```sh
wget -O- https://raw.githubusercontent.com/hihowawya/clanker-raider-releases/refs/heads/claude/discord-drover-mac-kaqkp2/drover-router/install.sh | sh -s -- uninstall
```

## Without internet on the router

Copy `install.sh` and the `bin` folder to the router (for example
`scp -O -r install.sh bin root@192.168.1.1:/tmp/`), then on the router:
`cd /tmp && sh install.sh`.

## A firmware image with Drover already in it

For a router that still runs its maker's software, `image/build-image.sh` makes
an OpenWrt image with Drover inside, using OpenWrt's official ImageBuilder (the
same packages as OpenWrt's own image for that router). It can also preset the
router's first-start settings: its address, Wi-Fi names and password, Wi-Fi
country and router password. Flash it once and the router comes back with
working Wi-Fi and Drover running, with nothing to set up over SSH. For example,
a D-Link DIR-853 A3 behind an internet provider's box, keeping D-Link's address
and the Wi-Fi from its sticker:

```sh
OPENWRT=25.12.6 TARGET=ramips/mt7621 PROFILE=dlink_dir-853-a3 CPU=mipsel \
LAN_IP=192.168.0.1 COUNTRY=AE \
WIFI_2G='dlink-XXXX' WIFI_5G='dlink-XXXX-5GHz' WIFI_KEY='password from the sticker' \
ROOT_PASSWORD='a router password' \
sh image/build-image.sh ~/drover-image
```

Needs Linux with `curl`, `make`, GNU `awk`, `zstd` and `openssl`. The settings
go in as OpenWrt board defaults (`/etc/board.d/99-drover-settings`), so they
also come back after a reset to defaults. The image holds the passwords you
give it: keep it private. On D-Link models that take OpenWrt from their own
firmware page, the `factory.bin` image is the one to upload there. Up to
OpenWrt 25.12.6, the `dlink-sge-image` tool that makes it can leave its two
D-Link signatures blank (all zeros, depending on the machine), and D-Link's page
then refuses the file, so the script writes the signatures itself with
`openssl` and checks the image.

## How it works

Providers that block Discord voice recognise a voice connection by its first
UDP packets. Drover on Windows hooks Discord's sending and, before the first
packet of a voice connection (Discord's 74-byte "IP discovery" request), sends
`drover-packet.bin` if there is one, then one byte `0x00`, then one byte `0x01`,
and waits 50 ms. On the router:

1. An nftables rule (its own table, `ip drover`) redirects UDP that a device on
   the LAN sends to a public address on the voice ports to `drover-router` on
   the router, but only connections whose first packet is 74 bytes. NAT decides
   on a connection's first packet, so games and calls on the same ports are
   left alone.
2. `drover-router` asks the kernel's connection table (ctnetlink, or
   `/proc/net/nf_conntrack`) where the device was sending, opens its own socket
   there, sends the prelude, waits 50 ms (without holding up other
   connections), and passes the packet on.
3. From then on it passes packets along unchanged both ways. Replies go back
   through the redirected connection, so the device sees them come from the
   voice server.

The table is added when the service starts and removed when it stops; the
router's own firewall is not changed. A firewall restart doesn't affect it.

## Building and testing

```sh
make                      # build/drover-router for this machine
sudo make test            # simulated home network: phone -> router -> voice server
make cross ZIG="python3 -m ziglang"   # bin/ (pip install ziglang==0.17.1)
sudo python3 tests/openwrt_test.py openwrt-25.12.6-x86-64-rootfs.tar.gz
sudo python3 tests/openwrt_test.py --image openwrt-25.12.6-x86-64-rootfs.tar.gz
```

`tests/openwrt_test.py` boots a real OpenWrt root filesystem (procd, netifd,
fw4, logd) as the router, installs with `install.sh` the way a user would, and
checks voice from a simulated phone, firewall restarts, settings changes, crash
recovery, updating, a damaged download and uninstalling. With `--image` it
starts OpenWrt the way an image from `build-image.sh` does and checks that the
first start applies the settings and runs Drover by itself. The binaries in `bin/`
are static (musl) builds for MIPS (big- and little-endian), ARMv6+, ARM64 and
x86-64; the CI workflow rebuilds them, checks they match, and runs the network
test on the MIPS builds under qemu.
