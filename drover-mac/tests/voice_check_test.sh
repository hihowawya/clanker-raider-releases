#!/bin/bash
# Tests what "Drover Diagnostics.command --voice" measures.
#
#   sudo bash voice_check_test.sh
cd "$(dirname "$0")" || exit 1
dir=$(mktemp -d) failed=0
sed -n '/^record_voice() {/,/^}/p; /^judge_voice() {/,/^}/p' "../Drover Diagnostics.command" |
    sed 's/sleep 30/sleep 9/' >"$dir/functions"
. "$dir/functions"
command -v sudo >/dev/null || sudo() { shift; "$@"; }

expect() { # CALL PATTERN
    if grep -Eq "$2" "$dir/$1"; then echo "PASS $1: $2"; else echo "FAIL $1: $2"; failed=1; fi
}

# Is a call judged correctly?
for call in clean stalls pauses holes; do
    python3 voice_call.py $call 12 "$dir/$call.pcap"
    judge_voice "$dir/$call.pcap" 10.0.0.2 >"$dir/$call" 2>&1
    echo "== $call"; cat "$dir/$call"
    expect $call "^other voices: +2 people, 1170 packets, 29 lost, up to 8[89] ms late, 18[0-9] more than 60 ms late"
    expect $call "^voice server: +answers after 56 ms on average, 1(39|40) ms at worst, 0 of 6 pings unanswered"
done
expect clean "^your voice: +600 packets sent, 0 missing, up to [34] ms late, 0 more than 60 ms late, 0 short pauses"
expect clean "^result: .* on time"
expect stalls "^your voice: +600 packets sent, 0 missing, up to (279|280) ms late, 3[2-4] more than 60 ms late, 0 short"
expect stalls "^result: .* TOO LATE"
expect pauses "^your voice: +541 packets sent, 0 missing, up to [34] ms late, 0 more than 60 ms late, 1 short pauses"
expect pauses "^result: .* on time"
expect holes "^your voice: +572 packets sent, 0 missing, up to [34] ms late, 0 more than 60 ms late, 2 short pauses"
expect holes "^result: .* on time"

# Does the recording have every packet, with the time at which it left?
if [ "$(uname)" = Darwin ]; then loopback=lo0; else loopback=lo; fi
[ $loopback = lo ] || for i in 2 3; do ifconfig lo0 alias 127.0.9.$i; done
record_voice $loopback 127.0.9.2 "$dir/recording.pcap" >"$dir/messages" &
sleep 1.5
python3 voice_call.py stalls 6 "$dir/times" 127.0.9.2 127.0.9.3
wait
[ $loopback = lo ] || for i in 2 3; do ifconfig lo0 -alias 127.0.9.$i; done
tcpdump -r "$dir/recording.pcap" -n -tt src host 127.0.9.2 2>/dev/null | cut -d' ' -f1 | paste "$dir/times" - |
    awk 'NF != 3 { missing++; next }
        { off = $3 < $1 ? $1 - $3 : $3 > $2 ? $3 - $2 : 0; if (off > worst) worst = off; if (off > 0.01) wrong++ }
        END { printf "%d packets, %d missing, times wrong by up to %.1f ms, %d by more than 10 ms\n", NR, missing, worst * 1000, wrong }' \
        >"$dir/recording"
echo "== recording"; cat "$dir/messages" "$dir/recording"; judge_voice "$dir/recording.pcap" 127.0.9.2
expect recording "^303 packets, 0 missing, .*, [0-3] by more than 10 ms"
rm -rf "$dir"
exit $failed
