#!/bin/bash
# Tests what "Drover Diagnostics.command --voice" measures, on four imitated calls at once.
#
#   sudo bash voice_check_test.sh
cd "$(dirname "$0")" || exit 1
dir=$(mktemp -d) failed=0
sed -n '/^record_voice() {/,/^}/p; /^judge_voice() {/,/^}/p' "../Drover Diagnostics.command" |
    sed 's/sleep 30/sleep 15/' >"$dir/functions"
. "$dir/functions"
command -v sudo >/dev/null || sudo() { shift; "$@"; }
if [ "$(uname)" = Darwin ]; then loopback=lo0; else loopback=lo; fi

n=0
for call in clean stalls pauses holes; do
    n=$((n + 1))
    [ $loopback = lo ] || for i in 2 3; do ifconfig lo0 alias 127.0.$n.$i; done
    {
        (sleep 1.5; python3 voice_call.py 127.0.$n.2 127.0.$n.3 $call 12) >"$dir/$call.call" 2>&1 &
        record_voice $loopback 127.0.$n.2 "$dir/$call.pcap" >"$dir/$call.record"
        wait
        judge_voice "$dir/$call.pcap" 127.0.$n.2 >"$dir/$call.result" 2>&1
    } &
done
wait
[ $loopback = lo ] || for i in 2 3; do for n in 1 2 3 4; do ifconfig lo0 -alias 127.0.$n.$i; done; done

expect() { # CALL PATTERN
    if grep -Eq "$2" "$dir/$1.result"; then echo "PASS $1: $2"; else echo "FAIL $1: $2"; failed=1; fi
}
for call in clean stalls pauses holes; do
    echo "== $call: $(cat "$dir/$call.call" "$dir/$call.record" | tr '\n' ' ')"
    cat "$dir/$call.result"
    expect $call "^other voices: +2 people, 11[0-9]+ packets, (29|30) lost, up to [5-9][0-9] ms late"
    expect $call "^voice server: +answers after [4-9][0-9] ms on average, 1[4-9][0-9] ms at worst, 0 of 6 pings"
done
expect clean "^your voice: +(599|600|601) packets sent, 0 missing, up to [0-9]{1,2} ms late, 0 more than 60 ms late, 0 short pauses"
expect clean "^result: .* on time"
expect stalls "^your voice: +(599|600|601) packets sent, 0 missing, up to (2[89]|3[0-9])[0-9] ms late, [34][0-9] more than 60 ms late, 0 short"
expect stalls "^result: .* TOO LATE"
expect pauses "^your voice: +[0-9]+ packets sent, 0 missing, up to [0-9]{1,2} ms late, 0 more than 60 ms late, 1 short pauses"
expect pauses "^result: .* on time"
expect holes "^your voice: +[0-9]+ packets sent, 0 missing, up to [0-9]{1,2} ms late, 0 more than 60 ms late, 2 short pauses"
rm -rf "$dir"
exit $failed
