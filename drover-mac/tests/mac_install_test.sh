#!/bin/bash
# macOS-only test of the installer and launcher, run in CI. Uses a throwaway
# HOME and a fake, hardened-runtime "Discord.app".
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export HOME="$(mktemp -d)"
export DROVER_NO_GUI=1
export DROVER_SKIP_RELAY=1 # the relay needs root; tests/relay_test.py covers it
APP="$HOME/Apps/Discord.app"
fail() { echo "FAIL: $*"; exit 1; }
pass() { echo "PASS: $*"; }

# A fake Discord (own executable name, so a real running Discord does not interfere): hardened runtime, no DYLD entitlements, like a locked-down app.
mkdir -p "$APP/Contents/MacOS"
clang -O1 -o "$APP/Contents/MacOS/FakeDiscord" "$ROOT/tests/fakediscord.c"
cat >"$APP/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>FakeDiscord</string>
<key>CFBundleIdentifier</key><string>com.hnc.Discord</string>
<key>CFBundlePackageType</key><string>APPL</string>
</dict></plist>
EOF
codesign --force --options runtime --sign - "$APP"

"$ROOT/drover-launch" --check "$APP" && fail "hardened app should not allow injection"
pass "hardened app is detected as needing a re-sign"

# Real Discord's signature, if this runner happens to have Discord installed.
if [ -d /Applications/Discord.app ]; then
    if "$ROOT/drover-launch" --check /Applications/Discord.app; then r=yes; else r=no; fi
    echo "INFO: installed Discord allows injection without re-signing: $r"
fi

bash "$ROOT/Install Drover.command" --no-gui --app "$APP" --resign yes \
    --proxy "socks5://user:secret@127.0.0.1:1080" </dev/null
SUPPORT="$HOME/Library/Application Support/Drover"
[ -f "$SUPPORT/libdrover.dylib" ] || fail "library not installed"
grep -q '^proxy = socks5://user:secret@127.0.0.1:1080$' "$SUPPORT/drover.ini" || fail "drover.ini not written"
L="$HOME/Applications/Discord (Drover).app"
[ -x "$L/Contents/MacOS/drover" ] || fail "launcher app not created"
plutil -lint "$L/Contents/Info.plist" >/dev/null || fail "launcher Info.plist invalid"
"$ROOT/drover-launch" --check "$APP" || fail "app still not injectable after re-sign"
pass "installer wrote settings, created the launcher and re-signed the app"

# Start the fake Discord through the launcher app's own script.
rm -f "$HOME/fakediscord-report.txt"
"$L/Contents/MacOS/drover" </dev/null
for _ in $(seq 1 20); do [ -s "$HOME/fakediscord-report.txt" ] && break; sleep 0.5; done
cat "$HOME/fakediscord-report.txt"
grep -q '^arg=--proxy-server=socks5://127.0.0.1:1080$' "$HOME/fakediscord-report.txt" || fail "proxy switch missing"
grep -q '^env DROVER_PROXY=socks5://user:secret@127.0.0.1:1080$' "$HOME/fakediscord-report.txt" || fail "DROVER_PROXY missing"
grep -q '^libdrover_loaded=1$' "$HOME/fakediscord-report.txt" || fail "libdrover was not loaded into the app"
pass "launcher started the app with the proxy switch and libdrover loaded"

# Direct mode: no proxy switch, library still loaded.
bash "$ROOT/Install Drover.command" --no-gui --app "$APP" --resign yes --direct </dev/null
rm -f "$HOME/fakediscord-report.txt"
"$L/Contents/MacOS/drover" </dev/null
for _ in $(seq 1 20); do [ -s "$HOME/fakediscord-report.txt" ] && break; sleep 0.5; done
grep -q '^arg=' "$HOME/fakediscord-report.txt" && fail "direct mode should pass no proxy switch"
grep -q '^libdrover_loaded=1$' "$HOME/fakediscord-report.txt" || fail "libdrover not loaded in direct mode"
pass "direct mode (re-signed app, --resign yes)"

# Default Direct mode: no re-signing and no launcher; drover-relay does the voice fix.
bash "$ROOT/Install Drover.command" --no-gui --app "$APP" --direct </dev/null
[ -e "$L" ] && fail "direct mode without --resign should not create a launcher"
pass "default direct mode leaves Discord alone"

bash "$ROOT/Install Drover.command" --no-gui --app "$APP" --uninstall </dev/null
[ -e "$L" ] && fail "launcher not removed"
[ -e "$SUPPORT" ] && fail "support folder not removed"
pass "uninstall"
echo "macOS install test passed"
