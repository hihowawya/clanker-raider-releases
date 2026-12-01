# Drover for macOS

A macOS take on [discord-drover](https://github.com/hdrover/discord-drover). It makes the Discord desktop app use an
HTTP or SOCKS5 proxy, and it works around voice chat blocking. It affects only Discord: no VPN, no system
proxy settings and no kernel extension.

| | Windows Drover | Drover for macOS |
|---|---|---|
| How it loads | `version.dll` next to `Discord.exe` | `libdrover.dylib` through `DYLD_INSERT_LIBRARIES`, started by a "Discord (Drover)" app |
| Proxy for chat and updates | `--proxy-server` added to Discord's command line | same |
| HTTP proxy with password | yes | yes |
| SOCKS5 proxy with password | no | yes |
| Voice fix (0x00, 0x01 before the first voice packet) | yes | yes |
| `drover-packet.bin` | yes | yes |
| Direct mode (voice fix only) | yes | yes |
| Discord, PTB, Canary | yes | yes |

## Install

1. Unzip `Drover-macOS.zip`.
2. Double-click **Install Drover.command**. If macOS says it is from an unidentified developer, right-click it and
   choose **Open**. On macOS 15 and later, go to System Settings → Privacy & Security and click **Open Anyway**.
   You can also run `bash "Install Drover.command"` in Terminal.
3. Enter your proxy and click **Install**. Examples:
   `socks5://127.0.0.1:1080`, `http://user:password@proxy.example.com:3128`.
   Leave the field empty for **Direct mode**, for places where Discord works but voice is blocked.
4. When asked, let Drover **re-sign** Discord (see below).
5. Start Discord with **Discord (Drover)** in `~/Applications`. Drag it to the Dock in place of Discord. Opening
   Discord any other way (its own Dock icon, Spotlight, "Open Discord on startup") skips Drover.

To change the proxy, run the installer again or edit `~/Library/Application Support/Drover/drover.ini`.
Changes apply the next time you start Discord (Drover). To remove everything, run the installer and click
**Uninstall**.

## Why Discord has to be re-signed

macOS refuses to load outside code into an app signed with the "hardened runtime", which Discord is.
The voice fix and proxy passwords need `libdrover.dylib` inside Discord, so the installer re-signs Discord on
your Mac with `codesign --force --deep --sign -`. The side effects:

- macOS asks again for microphone and camera access, and Discord may ask for keychain access once.
- Discord's own *app* updates (rare) may fail. Normal Discord updates still work. If an app update fails,
  download Discord again from discord.com and open Discord (Drover); it offers to re-sign it again.
- Uninstalling Drover does not undo the re-signing. Discord keeps working; download it again for the original
  signature.

If you skip re-signing, Drover runs in **proxy only** mode: Discord gets `--proxy-server`, but there is no voice
fix and no proxy password support (the proxy must not need a password).

## Files

`~/Library/Application Support/Drover/`:

- `drover.ini`: settings. `proxy = ...`, and `log = 1` (or `2` for more detail) to write `drover.log` for troubleshooting. `Drover Diagnostics.command` collects a report on the Desktop.
- `drover-packet.bin`: optional. Its bytes are sent before the voice fix on each new voice connection. It is
  re-read every time, so you can swap it without restarting Discord.
- `libdrover.dylib`, `drover-launch`: the library and the launcher.

## How it works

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
make test     # proxy and voice tests with the library injected (also runs on Linux, as LD_PRELOAD)
bash tests/mac_install_test.sh   # installer + launcher test with a fake hardened Discord.app (macOS)
make package  # build/Drover-macOS.zip
```

GitHub Actions (`.github/workflows/drover-mac.yml`) runs all of this on Linux and macOS and uploads
`Drover-macOS.zip` as a build artifact.
