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

# Packets and bytes in and out of an interface so far
traffic() { netstat -bn -I "$1" 2>/dev/null | awk '/<Link#/ { print $(NF-6), $(NF-4), $(NF-3), $(NF-1); exit }'; }

# Where do packets get lost: on the way to the router, on the internet, or on the
# way to the voice server? Five pings a second to each of them, for 30 seconds.
# lo0 is busy if calls pass through the relay instead of going directly.
connection_test() {
    local dir name host router voice interface before before_lo start
    dir=$(mktemp -d)
    router=$(route -n get default 2>/dev/null | awk '/gateway:/ {print $2}')
    interface=$(route -n get default 2>/dev/null | awk '/interface:/ {print $2}')
    echo "internet through ${interface:-?}, VPN: $(ifconfig 2>/dev/null |
        awk '/^[a-z]/ { i = $1 } /inet / && i ~ /^(utun|ipsec|ppp)/ { print i; n++ } END { if (!n) print "none" }' | xargs)"
    before=$(traffic "$interface") before_lo=$(traffic lo0) start=$SECONDS
    voice=$(sed -n 's/.*\] voice .* -> \([0-9.]*\):.*/\1/p' "$RELAY_LOG" 2>/dev/null | tail -n 1)
    for name in "router $router" "internet 1.1.1.1" "voice-server $voice"; do
        host=${name#* }
        [ -n "$host" ] && ping -n -i 0.2 -c 150 "$host" >"$dir/${name%% *}" 2>&1 &
    done
    wait
    for name in "$interface $before $(traffic "$interface")" "lo0 $before_lo $(traffic lo0)"; do
        echo "$name" | awk -v t=$((SECONDS - start)) 'NF == 9 && t { printf "%-13s %d packets/s in, %d out, %d kbit/s in, %d out\n",
            $1, ($6 - $2) / t, ($8 - $4) / t, ($7 - $3) / t / 125, ($9 - $5) / t / 125 }'
    done
    for name in router internet voice-server; do
        [ -f "$dir/$name" ] && printf '%-13s ' "$name" && awk '
            /timeout/ { lost++; if (++run > worst) worst = run }
            /time=/ { run = 0; answers++; split($0, a, "time="); sum += a[2]; if (a[2] + 0 > slowest) slowest = a[2] + 0
                      if (a[2] + 0 > 100) late++ }
            END { if (!answers) print "does not answer pings (some never do)"
                  else printf "%d of 150 lost, longest outage %.1f s, answers after %.0f ms on average, %.0f ms at worst, %d over 100 ms\n",
                      lost, worst * 0.2, sum / answers, slowest, late }' "$dir/$name"
    done
    rm -rf "$dir"
}

# Which programs use the internet the most?
busiest_programs() {
    nettop -P -n -L 2 -s 10 -J bytes_in,bytes_out 2>/dev/null | awk -F, '
        /bytes_in/ { n++; for (i = 1; i <= NF; i++) if ($i == "bytes_in") c = i; next }
        n == 1 { bytes_in[$(c-1)] = $c; bytes_out[$(c-1)] = $(c+1) }
        n == 2 { printf "%d kbit/s out, %d in: %s\n", ($(c+1) - bytes_out[$(c-1)]) / 1250, ($c - bytes_in[$(c-1)]) / 1250, $(c-1) }' |
        sort -rn | head -n 8
}

# Bluetooth microphones sound worse and add a delay. Names of personal devices stay out of the report.
sound_devices() {
    system_profiler SPAudioDataType 2>/dev/null | awk '
        function show() {
            if (transport !~ /Built-in|USB|Virtual|HDMI|DisplayPort/) name = "(name hidden)"
            if (transport != "") print name ", " transport ", " rate " Hz" mic use
            transport = rate = mic = use = ""
        }
        /^        [^ ].*:$/ { show(); name = $0; gsub(/^ +|:$/, "", name) }
        /Default Input Device: Yes/ { use = use ", THE MICROPHONE IN USE" }
        /Default Output Device: Yes/ { use = use ", THE SPEAKERS IN USE" }
        /Input Channels:/ { mic = ", has a microphone" }
        /Current SampleRate:/ { rate = $NF }
        /Transport:/ { sub(/.*Transport: /, ""); transport = $0 }
        END { show() }'
}

# Is the Mac too busy to send the voice in time?
load() {
    pmset -g batt 2>/dev/null | head -n 1
    pmset -g 2>/dev/null | grep -i lowpowermode
    pmset -g therm 2>/dev/null | grep -i 'limit\|level'
    memory_pressure -Q 2>/dev/null | tail -n 1
    sysctl -n vm.swapusage 2>/dev/null
    top -l 2 -s 3 -n 10 -o cpu -stats pid,cpu,mem,command 2>/dev/null |
        awk '/^Processes:/ { n++ } n == 2 && (/^Load Avg|^CPU usage|^PhysMem/ || table); n == 2 && /^PID/ { print; table = 1 }'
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
    ps -axo pcpu=,time=,etime=,comm= | awk '/drover-relay$/ { print "CPU " $1 "%, " $2 " of CPU time in " $3 }'
    date "+now: %Y-%m-%d %H:%M:%S"
    tail -n 400 "$RELAY_LOG" 2>&1

    echo; echo "== Connection"
    system_profiler SPAirPortDataType 2>/dev/null |
        awk '/Other Local Wi-Fi Networks/ { exit } /PHY Mode|Channel:|Signal \/ Noise|Transmit Rate/'
    meanwhile=$(mktemp -d)
    busiest_programs >"$meanwhile/programs" &
    load >"$meanwhile/load" &
    connection_test
    echo; echo "-- programs that use the internet the most"
    cat "$meanwhile/programs"
    echo; echo "== Is the Mac overloaded?"
    cat "$meanwhile/load"
    rm -rf "$meanwhile"

    echo; echo "== Sound devices"
    sound_devices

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
pbcopy <"$OUT" 2>/dev/null && echo "It is copied, too: you can paste it into the chat with Cmd+V."
