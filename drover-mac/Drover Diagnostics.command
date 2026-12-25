#!/bin/bash
# Collects what is needed to work out why Drover is not working, with
# passwords hidden, into ~/Desktop/drover-report.txt.
#
# Best used like this: join a voice channel, wait until it fails or cuts out, then
# run this and stay in the channel until it is done.

SUPPORT="$HOME/Library/Application Support/Drover"
OUT="$HOME/Desktop/drover-report.txt"
RELAY_LOG=/Library/Logs/Drover/drover-relay.log
hide() { sed -E 's#(://[^:/@ ]*:)[^ ]*@#\1***@#g'; }

# Where do packets get lost: on the way to the router, on the internet, or on the
# way to the voice server? Five pings a second to each of them, for 30 seconds.
connection_test() {
    local dir name host router voice
    dir=$(mktemp -d)
    router=$(route -n get default 2>/dev/null | awk '/gateway:/ {print $2}')
    voice=$(sed -n 's/.*\] voice .* -> \([0-9.]*\):.*/\1/p' "$RELAY_LOG" 2>/dev/null | tail -n 1)
    for name in "router $router" "internet 1.1.1.1" "voice-server $voice"; do
        host=${name#* }
        [ -n "$host" ] && ping -n -i 0.2 -c 150 "$host" >"$dir/${name%% *}" 2>&1 &
    done
    wait
    for name in router internet voice-server; do
        [ -f "$dir/$name" ] && printf '%-13s ' "$name" && awk '
            /timeout/ { lost++; if (++run > worst) worst = run }
            /time=/ { run = 0; answers++; split($0, a, "time="); if (a[2] + 0 > slowest) slowest = a[2] + 0
                      if (a[2] + 0 > 100) late++ }
            END { if (!answers) print "does not answer pings (some never do)"
                  else printf "%d of 150 lost, longest outage %.1f s, slowest answer %.0f ms, %d over 100 ms\n",
                      lost, worst * 0.2, slowest, late }' "$dir/$name"
    done
    rm -rf "$dir"
}

echo "This takes about a minute. If voice cuts out, stay in the voice channel meanwhile."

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
    "/Library/Application Support/Drover/drover-relay" --version 2>&1
    tail -n 150 "$RELAY_LOG" 2>&1

    echo; echo "== Connection"
    system_profiler SPAirPortDataType 2>/dev/null |
        awk '/Other Local Wi-Fi Networks/ { exit } /PHY Mode|Channel:|Signal \/ Noise|Transmit Rate/'
    connection_test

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
