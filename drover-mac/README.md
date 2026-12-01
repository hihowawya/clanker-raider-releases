# Drover for macOS

A macOS take on [discord-drover](https://github.com/hdrover/discord-drover). It works around voice chat blocking,
and it can make the Discord desktop app use an HTTP or SOCKS5 proxy. No VPN, no system proxy settings, no kernel
extension, and Discord itself is left exactly as downloaded.

| | Windows Drover | Drover for macOS |
|---|---|---|
| How it works | `version.dll` next to `Discord.exe` | voice: `drover-relay` background service; proxy: a "Discord (Drover)" app |
| Proxy for chat and updates | `--proxy-server` added to Discord's command line | same |
| HTTP proxy with password | yes | only with `--resign yes` (see below) |
| SOCKS5 proxy with password | no | only with `--resign yes` |
| Voice fix (0x00, 0x01 before the first voice packet) | yes | yes |
| `drover-packet.bin` | yes | yes |
| Direct mode (voice fix only) | yes | yes |
| Discord, PTB, Canary | yes | yes |

## Install

1. Unzip `Drover-macOS.zip`.
2. Double-click **Install Drover.command**. If macOS says it is from an unidentified developer, right-click it and
   choose **Open**. On macOS 15 and later, go to System Settings → Privacy & Security and click **Open Anyway**.
   You can also run `bash "Install Drover.command"` in Terminal.
3. Leave the field empty for **Direct mode** (voice fix only, for places where Discord works but voice is
   blocked), or enter a proxy such as `socks5://127.0.0.1:1080`, then click **Install**.
4. Enter your Mac's password when asked. It installs the voice fix service.
5. Direct mode: open Discord the usual way. With a proxy: start Discord with **Discord (Drover)** in
   `~/Applications` (drag it to the Dock in place of Discord); opening Discord any other way skips the proxy.

To change the proxy, run the installer again or edit `~/Library/Application Support/Drover/drover.ini`.
To remove everything, run the installer and click **Uninstall**.

## The voice fix: drover-relay

Drover on Windows loads into Discord. On a Mac that needs Discord to be re-signed, and current Discord
breaks when re-signed: `/Applications/Discord.app` turns into a small updater stub after Discord's first
run, and a re-signed stub fails with "Installation paused". So the voice fix works at the network level
instead:

- `pf` rules (anchor `com.apple/drover`) send your user's outgoing UDP to public addresses on Discord's
  voice ports (19294-19344 and 50000-65535) to `drover-relay`, a small service running as root.
- For each new flow the relay looks up the real destination in pf's state table (`DIOCNATLOOK`). If the
  first packet is 74 bytes (Discord's voice IP discovery), it first sends `drover-packet.bin` (if present),
  then `0x00` and `0x01`, waits 50 ms, then forwards the packet: the same as Drover on Windows.
- All packets and replies are forwarded unchanged after that; to Discord, replies come from the voice server.
- On start it checks itself by sending a test packet to 192.0.2.1 (a documentation-only address) as your
  user; if that does not come back through pf, the installer removes the service again. It removes its pf
  rules when it stops.

Files: `/Library/Application Support/Drover/drover-relay`, `/Library/LaunchDaemons/local.drover.relay.plist`,
log in `/Library/Logs/Drover/drover-relay.log`. `drover-relay-setup.sh status` shows whether it runs.

## Proxy passwords and re-signing

Discord's Chromium cannot log in to a proxy. That needs `libdrover.dylib` inside Discord, which needs Discord
re-signed without the hardened runtime: `bash "Install Drover.command" --proxy ... --resign yes`. This is no
longer the default because it breaks Discord's own updater (see above); if Discord shows "Installation
paused", download Discord again from discord.com. Use a proxy without a password where you can.

## Files

`~/Library/Application Support/Drover/`:

- `drover.ini`: settings. `proxy = ...`, and `log = 1` (or `2` for more detail) to write `drover.log` (libdrover
  only). `Drover Diagnostics.command` collects a report, including the relay log, on the Desktop.
- `drover-packet.bin`: optional. Its bytes are sent before the voice fix on each new voice connection. The
  installer copies it for the relay, so run the installer again after changing it.
- `libdrover.dylib`, `drover-launch`: the library and the launcher.

## How the proxy works

`drover-launch` starts Discord's executable with `--proxy-server=<proxy>`, so Chromium sends all chat and
update traffic through the proxy, with DNS resolved by the proxy. It also sets `DYLD_INSERT_LIBRARIES`, which
loads `libdrover.dylib` into Discord and its helper processes. The library hooks `socket`, `close`, `write`,
`send`, `sendto`, `sendmsg`, `sendmsg_x`, `read`, `recv` and `recvfrom`:

- **Voice:** when a new UDP socket's first packet is 74 bytes (Discord's voice IP discovery), it first sends
  `drover-packet.bin` if present, then `0x00` and `0x01`, then waits 50 ms. This is the same as Drover on
  Windows.
- **HTTP proxy password:** adds `Proxy-Authorization` to the first request a socket sends to the proxy.
- **SOCKS5 password:** Chromium offers "no authentication" only, so the greeting is replaced with a
  username/password login.
- **HTTP to SOCKS5:** clients that use `http_proxy` and send `CONNECT` to the SOCKS5 proxy get it translated,
  like Drover does for Discord's updater.

## Build and test

```sh
make          # build/libdrover.dylib, universal (arm64 + x86_64), on a Mac with Xcode Command Line Tools
make test     # libdrover tests (injected; also on Linux as LD_PRELOAD) and drover-relay tests (no root needed)
bash tests/mac_install_test.sh   # installer + launcher test with a fake hardened Discord.app (macOS)
make package  # build/Drover-macOS.zip
```

GitHub Actions (`.github/workflows/drover-mac.yml`) runs all of this on Linux and macOS and uploads
`Drover-macOS.zip` as a build artifact.
