#!/bin/bash
# Drover for macOS installer. Double-click it, or run it from Terminal:
#
#   bash "Install Drover.command"                          dialogs, like drover.exe
#   bash "Install Drover.command" --proxy socks5://127.0.0.1:1080
#   bash "Install Drover.command" --direct                 voice fix only, no proxy
#   bash "Install Drover.command" --uninstall
#
# Other options: --no-gui (ask in Terminal), --resign yes|no (default: ask),
# --app /path/to/Discord.app (default: every Discord, PTB and Canary found).

set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
SUPPORT="$HOME/Library/Application Support/Drover"
LAUNCHERS="$HOME/Applications"
INI="$SUPPORT/drover.ini"
PLISTBUDDY=/usr/libexec/PlistBuddy

ACTION="" PROXY="" RESIGN=ask GUI=1 APPS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --proxy) PROXY="${2:-}"; ACTION=install; shift ;;
        --direct) PROXY=""; ACTION=install ;;
        --uninstall) ACTION=uninstall ;;
        --resign) RESIGN="${2:-ask}"; shift ;;
        --no-gui) GUI=0 ;;
        --app) APPS+=("${2%/}"); shift ;;
        -h|--help) sed -n '2,11p' "$0"; exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done
[ "$(uname -s)" = Darwin ] || { echo "Drover for macOS only runs on a Mac." >&2; exit 1; }
command -v osascript >/dev/null || GUI=0
export DROVER_NO_GUI=""
[ "$GUI" = 0 ] && export DROVER_NO_GUI=1

say() {
    printf '%s\n' "$1"
    [ "$GUI" = 1 ] && osascript - "$1" >/dev/null 2>&1 <<'EOF'
on run argv
    display dialog (item 1 of argv) with title "Drover" buttons {"OK"} default button "OK"
end run
EOF
    return 0
}

ask() { # message, no-button, yes-button
    if [ "$GUI" = 1 ]; then
        local r
        r=$(osascript - "$1" "$2" "$3" 2>/dev/null <<'EOF'
on run argv
    set d to display dialog (item 1 of argv) with title "Drover" buttons {item 2 of argv, item 3 of argv} default button (item 3 of argv)
    return button returned of d
end run
EOF
        )
        [ "$r" = "$3" ]
    else
        local a
        printf '%s\n[y = %s / n = %s] ' "$1" "$3" "$2"
        read -r a
        case "$a" in [yY]*) return 0 ;; *) return 1 ;; esac
    fi
}

plist() { "$PLISTBUDDY" -c "Print :$2" "$1/Contents/Info.plist" 2>/dev/null; }

ini_get() {
    [ -f "$INI" ] || return 0
    sed -n "s/^[[:space:]]*$1[[:space:]]*=[[:space:]]*//p" "$INI" | tail -n 1 | sed 's/[[:space:]]*$//'
}

find_discord() {
    local dir name
    for dir in /Applications "$HOME/Applications"; do
        for name in "Discord" "Discord PTB" "Discord Canary"; do
            if [ -d "$dir/$name.app" ] && [[ "$(plist "$dir/$name.app" CFBundleIdentifier)" == com.hnc.Discord* ]]; then
                APPS+=("$dir/$name.app")
            fi
        done
    done
}

launcher_path() { echo "$LAUNCHERS/$(basename "$1" .app) (Drover).app"; }

make_launcher() { # discord app
    local app="$1" l icon bid
    l=$(launcher_path "$app")
    bid=$(plist "$app" CFBundleIdentifier)
    rm -rf "$l"
    mkdir -p "$l/Contents/MacOS" "$l/Contents/Resources"
    icon=$(plist "$app" CFBundleIconFile)
    [ -n "$icon" ] && [ "${icon%.icns}" = "$icon" ] && icon="$icon.icns"
    [ -n "$icon" ] && cp "$app/Contents/Resources/$icon" "$l/Contents/Resources/AppIcon.icns" 2>/dev/null
    cat >"$l/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key><string>drover</string>
    <key>CFBundleIdentifier</key><string>local.drover.${bid#com.hnc.}</string>
    <key>CFBundleName</key><string>$(basename "$l" .app)</string>
    <key>CFBundleIconFile</key><string>AppIcon</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>0.1.0</string>
    <key>LSUIElement</key><true/>
</dict>
</plist>
EOF
    {
        echo '#!/bin/bash'
        echo '# Starts Discord through Drover. Created by the Drover installer.'
        printf 'exec "$HOME/Library/Application Support/Drover/drover-launch" %q\n' "$app"
    } >"$l/Contents/MacOS/drover"
    chmod +x "$l/Contents/MacOS/drover"
    touch "$l"
}

uninstall() {
    local l
    for l in "$LAUNCHERS"/*" (Drover).app"; do
        [ -d "$l" ] || continue
        [[ "$("$PLISTBUDDY" -c 'Print :CFBundleIdentifier' "$l/Contents/Info.plist" 2>/dev/null)" == local.drover.* ]] && rm -rf "$l"
    done
    rm -rf "$SUPPORT"
    say "Drover is uninstalled. Discord itself was left as it is: if Drover re-signed it, it keeps working normally. To get Discord's original signature back, download Discord again from discord.com."
}

install() {
    local lib="" app ok=() proxy_only=() failed=()
    for lib in "$HERE/libdrover.dylib" "$HERE/build/libdrover.dylib" ""; do
        [ -n "$lib" ] && [ -f "$lib" ] && break
    done
    if [ -z "$lib" ] && [ -f "$HERE/src/drover.c" ] && command -v clang >/dev/null; then
        make -C "$HERE" >/dev/null && lib="$HERE/build/libdrover.dylib"
    fi
    if [ -z "$lib" ] || [ ! -f "$HERE/drover-launch" ]; then
        say "libdrover.dylib or drover-launch is missing next to the installer. Download the whole Drover folder again."
        exit 1
    fi

    mkdir -p "$SUPPORT/run" "$LAUNCHERS"
    cp "$lib" "$SUPPORT/libdrover.dylib"
    cp "$HERE/drover-launch" "$SUPPORT/drover-launch"
    chmod +x "$SUPPORT/drover-launch"
    [ -f "$HERE/drover-packet.bin" ] && cp "$HERE/drover-packet.bin" "$SUPPORT/"
    xattr -dr com.apple.quarantine "$SUPPORT" 2>/dev/null
    local log
    log=$(ini_get log)
    printf '[drover]\n; http://host:port, http://user:password@host:port or socks5://user:password@host:port\n; empty = Direct mode (voice fix only)\nproxy = %s\n; 1 = write drover.log in this folder\nlog = %s\n' \
        "$PROXY" "${log:-0}" >"$INI"

    for app in "${APPS[@]}"; do
        make_launcher "$app"
        if "$SUPPORT/drover-launch" --check "$app"; then
            ok+=("$app")
            continue
        fi
        local yes=0
        case "$RESIGN" in
            yes) yes=1 ;;
            no) yes=0 ;;
            *) ask "$(basename "$app" .app) has to be re-signed on this Mac so that Drover can load into it. That is needed for the voice fix and for proxies with a password.

Re-signing removes Discord's own signature. macOS will ask for microphone and camera access again, and Discord may ask for keychain access once. Discord's own app updates can fail afterwards; if that happens, download Discord again and open Discord (Drover): it offers to re-sign it again.

You can also skip this and use the proxy only (no voice fix, no proxy password)." "Proxy only" "Re-sign" && yes=1 ;;
        esac
        if [ "$yes" = 1 ]; then
            if "$SUPPORT/drover-launch" --prepare "$app"; then ok+=("$app"); else failed+=("$app"); fi
        else
            proxy_only+=("$app")
        fi
    done

    local msg="Drover is installed.

Start Discord with \"Discord (Drover)\" in your Applications folder (~/Applications). Drag it to the Dock in place of Discord. Starting Discord the usual way (Dock, Spotlight, login item) skips Drover."
    [ ${#proxy_only[@]} -gt 0 ] && msg="$msg

Proxy only (not re-signed): ${proxy_only[*]}"
    [ ${#failed[@]} -gt 0 ] && msg="$msg

Re-signing failed for: ${failed[*]}. If macOS asked about \"App Management\", allow Terminal in System Settings > Privacy & Security > App Management and run the installer again."
    if [ -z "$PROXY" ] && [ ${#ok[@]} -eq 0 ]; then
        msg="$msg

Warning: Direct mode only does the voice fix, and no Discord was re-signed, so Drover has nothing to do."
    fi
    say "$msg"
    if [ ${#APPS[@]} -gt 0 ] && ask "Start Discord through Drover now?" "Later" "Start"; then
        open "$(launcher_path "${APPS[0]}")"
    fi
}

[ ${#APPS[@]} -eq 0 ] && find_discord
if [ ${#APPS[@]} -eq 0 ] && [ "$ACTION" != uninstall ]; then
    say "Discord was not found in /Applications or ~/Applications. Install Discord first (or pass --app /path/to/Discord.app)."
    exit 1
fi

if [ -z "$ACTION" ]; then
    current=$(ini_get proxy)
    if [ "$GUI" = 1 ]; then
        reply=$(osascript - "$current" 2>/dev/null <<'EOF'
on run argv
    set d to display dialog "Drover for macOS makes Discord use a proxy and works around voice chat blocking.

Proxy for Discord, for example:
    socks5://127.0.0.1:1080
    http://user:password@proxy.example.com:3128

Leave it empty for Direct mode: no proxy, voice fix only (for places where Discord works but voice is blocked)." with title "Drover" default answer (item 1 of argv) buttons {"Uninstall", "Cancel", "Install"} default button "Install"
    return (button returned of d) & linefeed & (text returned of d)
end run
EOF
        ) || exit 0
        button=$(printf '%s\n' "$reply" | head -n 1)
        PROXY=$(printf '%s\n' "$reply" | sed -n '2,$p' | tr -d '\r\n' | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')
        case "$button" in
            Install) ACTION=install ;;
            Uninstall) ACTION=uninstall ;;
            *) exit 0 ;;
        esac
    else
        printf 'Proxy (http://host:port or socks5://user:pass@host:port; empty = Direct mode; "uninstall" to remove) [%s]: ' "$current"
        read -r PROXY
        [ -z "$PROXY" ] && PROXY="$current"
        if [ "$PROXY" = uninstall ]; then ACTION=uninstall; else ACTION=install; fi
    fi
fi

if [ "$ACTION" = uninstall ]; then
    uninstall
    exit 0
fi

if [ -n "$PROXY" ] && ! DROVER_NO_GUI=1 bash "$HERE/drover-launch" --parse "$PROXY" >/dev/null; then
    say "That proxy is not valid: $PROXY
Use http://host:port, http://user:password@host:port or socks5://user:password@host:port."
    exit 1
fi
install
