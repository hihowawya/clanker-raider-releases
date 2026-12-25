#!/bin/bash
# Installs or removes drover-relay, Drover's voice fix that works without
# touching Discord. Runs as root (the installer calls it through an
# administrator password prompt).
#
#   drover-relay-setup.sh install UID RELAY_BINARY [PACKET_FILE]
#   drover-relay-setup.sh uninstall
#   drover-relay-setup.sh status
#
# A relay that does not pass its self-test on this Mac is removed again, and the
# one that was there before is put back.

set -u

LABEL=local.drover.relay
DIR="/Library/Application Support/Drover"
BIN="$DIR/drover-relay"
PACKET="$DIR/drover-packet.bin"
PLIST="/Library/LaunchDaemons/$LABEL.plist"
LOGDIR=/Library/Logs/Drover
LOG="$LOGDIR/drover-relay.log"

die() { echo "drover-relay-setup: $*" >&2; exit 1; }

stop_daemon() {
    launchctl bootout "system/$LABEL" 2>/dev/null
    for _ in $(seq 20); do
        launchctl print "system/$LABEL" >/dev/null 2>&1 || break
        sleep 0.5
    done
    /sbin/pfctl -a com.apple/drover -F all >/dev/null 2>&1
    return 0
}

# Starts the installed relay. Succeeds once it logs one of the given messages.
start_daemon() { # extended regular expression
    local size
    size=$(($(wc -c <"$LOG")))
    launchctl bootstrap system "$PLIST" || return 1
    for _ in $(seq 40); do
        sleep 0.5
        [ "$(($(wc -c <"$LOG")))" -ge "$size" ] || size=0 # it started a new log
        tail -c "+$((size + 1))" "$LOG" | grep -qE "$1" && return 0
    done
    return 1
}

remove_files() { rm -f "$PLIST" "$BIN" "$PACKET"; }

case "${1:-}" in
install)
    [ "$(id -u)" = 0 ] || die "must run as root"
    uid="${2:-}" src="${3:-}" packet="${4:-}"
    [[ "$uid" =~ ^[0-9]+$ ]] && [ "$uid" -gt 0 ] || die "bad uid: $uid"
    [ -f "$src" ] || die "relay binary not found: $src"

    old=$(mktemp -d) || die "cannot create a temporary folder"
    trap 'rm -rf "$old"' EXIT
    for f in "$PLIST" "$BIN" "$PACKET"; do
        [ -f "$f" ] && cp -p "$f" "$old/"
    done

    stop_daemon
    remove_files
    mkdir -p "$DIR" "$LOGDIR"
    chown root:wheel "$DIR" "$LOGDIR"
    chmod 755 "$DIR" "$LOGDIR"
    install -m 755 -o root -g wheel "$src" "$BIN"
    xattr -c "$BIN" 2>/dev/null
    if [ -n "$packet" ] && [ -f "$packet" ]; then
        install -m 644 -o root -g wheel "$packet" "$PACKET"
    fi
    : >>"$LOG"
    chmod 644 "$LOG"

    cat >"$PLIST" <<EOF_PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>$LABEL</string>
    <key>ProgramArguments</key>
    <array>
        <string>$BIN</string>
        <string>--uid</string><string>$uid</string>
        <string>--packet</string><string>$PACKET</string>
        <string>--log</string><string>$LOG</string>
    </array>
    <key>RunAtLoad</key><true/>
    <key>KeepAlive</key><true/>
    <key>ThrottleInterval</key><integer>5</integer>
    <key>ProcessType</key><string>Interactive</string>
</dict>
</plist>
EOF_PLIST
    chown root:wheel "$PLIST"
    chmod 644 "$PLIST"

    if start_daemon '\] ready: '; then
        tail -n 5 "$LOG"
        echo "$("$BIN" --version) installed and running"
        exit 0
    fi
    # Never leave redirect rules behind that nothing answers.
    tail -n 10 "$LOG" >&2
    stop_daemon
    remove_files
    if [ -f "$old/$LABEL.plist" ] && [ -f "$old/drover-relay" ]; then
        cp -p "$old/$LABEL.plist" "$PLIST"
        cp -p "$old/drover-relay" "$BIN"
        [ -f "$old/drover-packet.bin" ] && cp -p "$old/drover-packet.bin" "$PACKET"
        # Version 0.2.0 only logs the second one.
        start_daemon '\] ready: |self-test ok' || die "neither the new relay nor the old one works; see $LOG"
        die "the new relay did not pass its self-test, so the old one is back; see $LOG"
    fi
    die "relay self-test did not pass, so it was removed again; see $LOG"
    ;;
uninstall)
    [ "$(id -u)" = 0 ] || die "must run as root"
    stop_daemon
    remove_files
    rmdir "$DIR" 2>/dev/null
    echo "drover-relay removed"
    ;;
status)
    if launchctl print "system/$LABEL" >/dev/null 2>&1; then echo running; else echo "not running"; fi
    [ -x "$BIN" ] && "$BIN" --version
    [ -f "$LOG" ] && tail -n 10 "$LOG"
    ;;
*)
    sed -n '2,12p' "$0"
    exit 2
    ;;
esac
