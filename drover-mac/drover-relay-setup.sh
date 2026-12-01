#!/bin/bash
# Installs or removes drover-relay, Drover's voice fix that works without
# touching Discord. Runs as root (the installer calls it through an
# administrator password prompt).
#
#   drover-relay-setup.sh install UID RELAY_BINARY [PACKET_FILE]
#   drover-relay-setup.sh uninstall
#   drover-relay-setup.sh status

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
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        launchctl print "system/$LABEL" >/dev/null 2>&1 || break
        sleep 0.5
    done
    /sbin/pfctl -a com.apple/drover -F all >/dev/null 2>&1
    return 0
}

case "${1:-}" in
install)
    [ "$(id -u)" = 0 ] || die "must run as root"
    uid="${2:-}" src="${3:-}" packet="${4:-}"
    [[ "$uid" =~ ^[0-9]+$ ]] && [ "$uid" -gt 0 ] || die "bad uid: $uid"
    [ -f "$src" ] || die "relay binary not found: $src"

    stop_daemon
    mkdir -p "$DIR" "$LOGDIR"
    chown root:wheel "$DIR" "$LOGDIR"
    chmod 755 "$DIR" "$LOGDIR"
    install -m 755 -o root -g wheel "$src" "$BIN"
    xattr -c "$BIN" 2>/dev/null
    rm -f "$PACKET"
    if [ -n "$packet" ] && [ -f "$packet" ]; then
        install -m 644 -o root -g wheel "$packet" "$PACKET"
    fi
    : >>"$LOG"
    chmod 644 "$LOG"

    cat >"$PLIST" <<EOF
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
</dict>
</plist>
EOF
    chown root:wheel "$PLIST"
    chmod 644 "$PLIST"
    launchctl bootstrap system "$PLIST" || die "launchctl bootstrap failed"
    sleep 6
    tail -n 5 "$LOG"
    if ! tail -n 20 "$LOG" | grep -q "self-test ok"; then
        # Never leave redirect rules behind that nothing answers.
        stop_daemon
        rm -f "$PLIST"
        die "relay self-test did not pass, so it was removed again; see $LOG"
    fi
    echo "drover-relay installed and running"
    ;;
uninstall)
    [ "$(id -u)" = 0 ] || die "must run as root"
    stop_daemon
    rm -f "$PLIST" "$BIN" "$PACKET"
    rmdir "$DIR" 2>/dev/null
    echo "drover-relay removed"
    ;;
status)
    if launchctl print "system/$LABEL" >/dev/null 2>&1; then echo running; else echo "not running"; fi
    [ -f "$LOG" ] && tail -n 10 "$LOG"
    ;;
*)
    sed -n '2,9p' "$0"
    exit 2
    ;;
esac
