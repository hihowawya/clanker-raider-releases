#!/bin/bash
# Installs, updates, breaks and removes the drover-relay service, for real.
# Only for Macs that do not use Drover, like CI's. UID must be able to use sudo
# without a password. Run "make package" first.
#
#   sudo bash tests/mac_setup_test.sh UID FOLDER_WITH_VERSION_0.2.0
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
user=$1 old=$2
SETUP="$ROOT/drover-relay-setup.sh" NEW="$ROOT/build/drover-relay"
BIN="/Library/Application Support/Drover/drover-relay"
PLIST=/Library/LaunchDaemons/local.drover.relay.plist
LOG=/Library/Logs/Drover/drover-relay.log
tmp=$(mktemp -d /tmp/drover-test.XXXXXX) failures=0 # a folder that UID can reach
printf '#!/bin/sh\necho "I am broken" >&2\nexit 1\n' >"$tmp/broken"
chmod +x "$tmp/broken"

# What a user has: the downloaded folder, and Discord.
unzip -q "$ROOT/build/Drover-macOS.zip" -d "$tmp/download"
app="$tmp/Discord.app"
mkdir -p "$app/Contents"
plutil -create xml1 "$app/Contents/Info.plist"
plutil -insert CFBundleIdentifier -string com.hnc.Discord "$app/Contents/Info.plist"
chown -R "$user" "$tmp"
installer() {
    sudo -H -u "#$user" bash "$tmp/download/Drover/Install Drover.command" --no-gui --app "$app" "$@" </dev/null
}

check() { # name, command...
    local name=$1
    shift
    if "$@" >"$tmp/out" 2>&1; then
        echo "PASS $name"
    else
        echo "FAIL $name"
        sed 's/^/   | /' "$tmp/out"
        failures=$((failures + 1))
    fi
}
not() { ! "$@"; }
running() { launchctl print system/local.drover.relay; }
rules() { /sbin/pfctl -a com.apple/drover -s nat 2>/dev/null | grep drover_skip; }
ready() { tail -n 6 "$LOG" | grep -E 'ready:|self-test ok'; }
gone() { not running && not rules && [ ! -e "$PLIST" ] && [ ! -e "$BIN" ]; }

check "a relay that does not work is refused" not bash "$SETUP" install "$user" "$tmp/broken"
check "and leaves nothing behind" gone

check "version 0.2.0 installs" bash "$old/drover-relay-setup.sh" install "$user" "$old/drover-relay"
check "a broken update is refused" not bash "$SETUP" install "$user" "$tmp/broken"
check "and the old version is back" cmp "$BIN" "$old/drover-relay"
check "running" running
check "with its rules" rules
check "and its self-test passed" ready

check "the update installs" installer --direct
sed 's/^/   | /' "$tmp/out"
cp "$tmp/out" "$tmp/said"
check "and says so" grep "Drover is installed (Direct mode)" "$tmp/said"
check "running" running
check "the new version" cmp "$BIN" "$NEW"
check "with a valid plist" plutil -lint "$PLIST"
check "status says so" bash "$SETUP" status
sed 's/^/   | /' "$tmp/out"
python3 "$ROOT/tests/mac_pf_test.py" installed "$user" || failures=$((failures + 1))

check "it uninstalls" installer --uninstall
check "completely" gone

rm -rf "$tmp"
[ "$failures" = 0 ] && echo "relay setup test passed" || echo "$failures relay setup test(s) FAILED"
[ "$failures" = 0 ]
