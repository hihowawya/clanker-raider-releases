#!/bin/bash
# Installs, updates, breaks and removes the drover-relay service, for real.
# Only for Macs that do not use Drover, like CI's.
#
#   sudo bash tests/mac_setup_test.sh UID FOLDER_WITH_VERSION_0.2.0
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
user=$1 old=$2
SETUP="$ROOT/drover-relay-setup.sh" NEW="$ROOT/build/drover-relay"
BIN="/Library/Application Support/Drover/drover-relay"
PLIST=/Library/LaunchDaemons/local.drover.relay.plist
LOG=/Library/Logs/Drover/drover-relay.log
tmp=$(mktemp -d) failures=0
printf '#!/bin/sh\necho "I am broken" >&2\nexit 1\n' >"$tmp/broken"
chmod +x "$tmp/broken"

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

check "the update installs" bash "$SETUP" install "$user" "$NEW"
sed 's/^/   | /' "$tmp/out"
check "running" running
check "the new version" cmp "$BIN" "$NEW"
check "with a valid plist" plutil -lint "$PLIST"
check "status says so" bash "$SETUP" status
sed 's/^/   | /' "$tmp/out"
python3 "$ROOT/tests/mac_pf_test.py" installed "$user" || failures=$((failures + 1))

check "it uninstalls" bash "$SETUP" uninstall
check "completely" gone

rm -rf "$tmp"
[ "$failures" = 0 ] && echo "relay setup test passed" || echo "$failures relay setup test(s) FAILED"
[ "$failures" = 0 ]
