# Clanker Raider releases

Signed installers for Clanker Raider, a private voice, video and chat app for a group of friends.
This repo holds **only** the releases: no code. Each app checks here for a newer version and updates itself.

**Download:** the latest installer is under [Releases](../../releases/latest) (`Clanker-Raider-Setup-<version>.exe`).
Windows may say it doesn't recognise the app: choose *More info*, then *Run anyway*.

**Signed updates:** every release has `update.json` (the installer's exact size and SHA-512) and `update.json.sig`,
an Ed25519 signature made with the owner's release key. Apps install an update only if that signature checks out
against the key built into them, the version is newer, and the download matches exactly.

Release key fingerprint: **C576-4823-9AF7-23B5** (shown in the app under Settings → ABOUT).
