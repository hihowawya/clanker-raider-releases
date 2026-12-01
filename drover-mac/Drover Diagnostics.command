#!/bin/bash
# Collects what is needed to work out why Drover is not working, with
# passwords hidden, into ~/Desktop/drover-report.txt.
#
# Best used like this: join a voice channel, wait until it fails, then run this.

SUPPORT="$HOME/Library/Application Support/Drover"
OUT="$HOME/Desktop/drover-report.txt"
hide() { sed -E 's#(://[^:/@ ]*:)[^ ]*@#\1***@#g'; }

{
    echo "== Mac"
    sw_vers 2>/dev/null
    echo "arch: $(uname -m)"

    echo; echo "== Drover files"
    ls -la "$SUPPORT" 2>&1
    echo; echo "-- drover.ini"
    hide <"$SUPPORT/drover.ini" 2>&1
    echo; echo "-- libdrover.dylib"
    lipo -info "$SUPPORT/libdrover.dylib" 2>&1
    xattr "$SUPPORT/libdrover.dylib" 2>&1
    echo; echo "-- launcher apps"
    ls -d "$HOME/Applications/"*"(Drover).app" 2>&1

    for app in /Applications/Discord*.app "$HOME/Applications/Discord"*.app; do
        [ -d "$app" ] || continue
        case "$app" in *"(Drover)"*) continue ;; esac
        echo; echo "== $app"
        /usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$app/Contents/Info.plist" 2>&1
        codesign -dv "$app" 2>&1 | grep -E 'Identifier|flags|TeamIdentifier|Signature'
        if "$SUPPORT/drover-launch" --check "$app" 2>/dev/null; then
            echo "libdrover can load into it: yes"
        else
            echo "libdrover can load into it: NO (not re-signed, or Discord updated itself)"
        fi
    done

    echo; echo "== Voice fix service (drover-relay)"
    if launchctl print system/local.drover.relay >/dev/null 2>&1; then echo "running"; else echo "NOT running"; fi
    tail -n 60 /Library/Logs/Drover/drover-relay.log 2>&1

    echo; echo "== Running Discord processes"
    ps -axww -o pid=,command= | grep -i '[d]iscord' | hide | cut -c1-400
    echo; echo "-- processes with libdrover loaded"
    lsof -n 2>/dev/null | grep libdrover.dylib | awk '{print $1, $2}' | sort -u
    echo; echo "-- running with DYLD_INSERT_LIBRARIES"
    for pid in $(pgrep -i discord); do
        ps -E -p "$pid" -o command= 2>/dev/null | grep -q DYLD_INSERT_LIBRARIES && echo "pid $pid: yes"
    done

    echo; echo "== Is the proxy reachable?"
    proxy=$(sed -n 's/^[[:space:]]*proxy[[:space:]]*=[[:space:]]*//p' "$SUPPORT/drover.ini" 2>/dev/null | tail -n 1)
    if [ -n "$proxy" ]; then
        curl -sS -m 15 -o /dev/null -w 'via proxy: HTTP %{http_code}\n' -x "$(printf '%s' "$proxy" | sed 's#^socks5://#socks5h://#')" https://discord.com/api/v9/gateway 2>&1 | hide
    else
        echo "Direct mode (no proxy)"
    fi
    curl -sS -m 15 -o /dev/null -w 'without proxy: HTTP %{http_code}\n' https://discord.com/api/v9/gateway 2>&1

    echo; echo "== drover.log (last 200 lines)"
    tail -n 200 "$SUPPORT/drover.log" 2>&1 | hide
} >"$OUT" 2>&1

cat "$OUT"
echo
echo "Saved to $OUT"
