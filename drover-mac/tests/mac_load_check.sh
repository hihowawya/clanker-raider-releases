#!/bin/bash
# Diagnostics for CI: can macOS load libdrover at all? Tries the normal build
# and one without the private-symbol hooks, and prints the crash report if a
# load aborts. Always exits 0; `make test` decides pass or fail.
cd "$(dirname "$0")/.." || exit 0
make build/tclient >/dev/null
for variant in full no-private; do
    lib="build/check-$variant.dylib"
    extra=""
    [ "$variant" = no-private ] && extra="-DDROVER_NO_PRIVATE_HOOKS"
    clang -O2 -dynamiclib $extra -o "$lib" src/drover.c -Wl,-U,_sendmsg_x -Wl,-U,'_close$NOCANCEL' || continue
    for proxy_set in no yes; do
        rm -rf ~/Library/Logs/DiagnosticReports/tclient* 2>/dev/null
        if [ "$proxy_set" = yes ]; then
            out=$(DROVER_PROXY="" DYLD_INSERT_LIBRARIES="$PWD/$lib" build/tclient 2>&1)
        else
            out=$(DYLD_INSERT_LIBRARIES="$PWD/$lib" build/tclient 2>&1)
        fi
        code=$?
        echo "load check: $variant, DROVER_PROXY set: $proxy_set -> exit $code (2 = loaded fine)"
        [ -n "$out" ] && echo "$out" | head -20
        if [ "$code" -gt 128 ] || [ "$code" -lt 0 ]; then
            sleep 3
            for r in ~/Library/Logs/DiagnosticReports/tclient*; do
                [ -f "$r" ] && { echo "--- crash report $r"; head -c 6000 "$r"; echo; }
            done
        fi
    done
done
exit 0
