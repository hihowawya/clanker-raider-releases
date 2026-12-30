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

To install or update the voice fix (Direct mode), paste this into Terminal, press Return, and enter your Mac's
password when asked. If you are in a voice channel, leave it and join it again afterwards.

```sh
cd "$(mktemp -d)" && curl -fsSLO https://raw.githubusercontent.com/hihowawya/clanker-raider-releases/claude/discord-drover-mac-kaqkp2/drover-mac/dist/Drover-macOS.zip && unzip -q Drover-macOS.zip && bash "Drover/Install Drover.command" --direct
```

Or step by step, also with a proxy:

1. Unzip `Drover-macOS.zip` (from `dist/`).
2. Double-click **Install Drover.command**. If macOS says it is from an unidentified developer, right-click it and
   choose **Open**. On macOS 15 and later, go to System Settings → Privacy & Security and click **Open Anyway**.
   You can also run `bash "Install Drover.command"` in Terminal.
3. Leave the field empty for **Direct mode** (voice fix only, for places where Discord works but voice is
   blocked), or enter a proxy such as `socks5://127.0.0.1:1080`, then click **Install**.
4. Enter your Mac's password when asked. It installs the voice fix service.
5. Direct mode: open Discord the usual way. With a proxy: start Discord with **Discord (Drover)** in
   `~/Applications` (drag it to the Dock in place of Discord); opening Discord any other way skips the proxy.

To change the proxy, run the installer again or edit `~/Library/Application Support/Drover/drover.ini`.
To update, run the new version's installer, then leave the voice channel and join it again.
To remove everything, run the installer and click **Uninstall**.

If voice cuts out, join a voice channel and run **Drover Diagnostics.command**. It checks where packets get lost and
saves a report on the Desktop. If others hear you lag, run it in Terminal with `--voice` and keep talking: then it also
measures whether your voice leaves the Mac on time. That needs your Mac password.

## The voice fix: drover-relay

Drover on Windows loads into Discord. On a Mac that needs Discord to be re-signed, and current Discord
breaks when re-signed: `/Applications/Discord.app` turns into a small updater stub after Discord's first
run, and a re-signed stub fails with "Installation paused". So the voice fix works at the network level
instead:

- `pf` rules (anchor `com.apple/drover`) hand outgoing UDP to public addresses on Discord's voice ports to
  `drover-relay`, a small service running as root. That is ports 19294-19344 and 50000-50100, and up to 65535
  for your user's programs.
- For each new connection the relay looks up the real destination in pf's state table (`DIOCNATLOOK`). If the
  first packet is 74 bytes (Discord's voice IP discovery), it first sends `drover-packet.bin` (if present),
  then `0x00` and `0x01`, waits 50 ms, then sends the packet: the same as Drover on Windows.
- It sends these from Discord's own address and port, through a raw socket. That opens a state in pf, and pf
  hands nothing that belongs to a state to the relay. So from the voice server's first answer on, Discord and the
  server talk to each other directly, and the relay cannot slow down or interrupt a call. This is **direct mode**.
- If direct mode does not work on a Mac, the relay forwards every packet instead (**relay mode**). It also tries
  the other mode when three new voice connections in a row get no answer, and direct mode again when the Mac is on
  another network.
- On start it tests itself with packets to 192.0.2.1 (a documentation-only address) sent as your user. If they
  do not come back through pf, the installer puts the previous version back, or removes the service.
- It repeats the test every 10 seconds and loads its pf rules again if another program has removed them. It
  removes them itself when it stops.

Files: `/Library/Application Support/Drover/drover-relay`, `/Library/LaunchDaemons/local.drover.relay.plist`,
log in `/Library/Logs/Drover/drover-relay.log`. `drover-relay-setup.sh status` shows whether it runs. The log
says for each voice connection when it opened, whether the server answered, and how it ended.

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
make test     # libdrover tests (injected; also on Linux as LD_PRELOAD) and drover-relay tests in relay mode
sudo python3 tests/relay_test.py build/drover-relay   # drover-relay tests in both modes
bash tests/mac_install_test.sh   # installer + launcher test with a fake hardened Discord.app (macOS)
sudo python3 tests/mac_pf_test.py build/drover-relay "$(id -u)"   # calls through the real pf and a fake internet (macOS)
make package  # build/Drover-macOS.zip
```

`dist/Drover-macOS.zip` is what the command at the top downloads. For a new version, change `RELAY_VERSION` in
`src/drover-relay.c`, and commit the `Drover-macOS.zip` that GitHub Actions makes of it.

GitHub Actions (`.github/workflows/drover-mac.yml`) runs all of this on Linux, macOS 26 and macOS 27, tests
installing and updating the service (`tests/mac_setup_test.sh`), and uploads `Drover-macOS.zip` as a build artifact.
