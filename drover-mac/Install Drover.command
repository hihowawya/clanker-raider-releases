#!/bin/bash
# Drover for macOS installer. Double-click it, or run it from Terminal:
#
#   bash "Install Drover.command"                          dialogs, like drover.exe
#   bash "Install Drover.command" --proxy socks5://127.0.0.1:1080
#   bash "Install Drover.command" --direct                 voice fix only, no proxy
#   bash "Install Drover.command" --uninstall
#
# The voice fix is drover-relay, a small background service that works with
# Discord exactly as downloaded (it asks for your administrator password).
#
# Other options: --no-gui (ask in Terminal), --no-relay (skip the voice fix),
# --resign yes|no (default: no; re-signing Discord breaks its updater, see README),
# --app /path/to/Discord.app (default: every Discord, PTB and Canary found).

set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
SUPPORT="$HOME/Library/Application Support/Drover"
LAUNCHERS="$HOME/Applications"
INI="$SUPPORT/drover.ini"
PLISTBUDDY=/usr/libexec/PlistBuddy

ACTION="" PROXY="" RESIGN=no GUI=1 APPS=() RELAY=1
[ -n "${DROVER_SKIP_RELAY:-}" ] && RELAY=0
while [ $# -gt 0 ]; do
    case "$1" in
        --proxy) PROXY="${2:-}"; ACTION=install; shift ;;
        --direct) PROXY=""; ACTION=install ;;
        --uninstall) ACTION=uninstall ;;
        --resign) RESIGN="${2:-no}"; shift ;;
        --no-relay) RELAY=0 ;;
        --no-gui) GUI=0 ;;
        --app) APPS+=("${2%/}"); shift ;;
        -h|--help) sed -n '2,15p' "$0"; exit 0 ;;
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

as_root() { # command line (already quoted)
    if [ "$(id -u)" = 0 ]; then
        bash -c "$1"
    elif [ "$GUI" = 1 ]; then
        osascript - "$1" >/dev/null <<'EOF'
on run argv
    do shell script (item 1 of argv) with prompt "Drover needs your password to install or remove its voice fix for Discord." with administrator privileges
end run
EOF
    else
        sudo bash -c "$1"
    fi
}

relay_running() { launchctl print system/local.drover.relay >/dev/null 2>&1; }

relay_setup() { # install|uninstall
    local setup="$HERE/drover-relay-setup.sh" bin=""
    [ -f "$setup" ] || return 1
    if [ "$1" = uninstall ]; then
        [ -e /Library/LaunchDaemons/local.drover.relay.plist ] || return 0
        as_root "bash $(printf '%q' "$setup") uninstall"
        return
    fi
    for bin in "$HERE/drover-relay" "$HERE/build/drover-relay" ""; do
        [ -n "$bin" ] && [ -f "$bin" ] && break
    done
    [ -n "$bin" ] || return 1
    as_root "bash $(printf '%q' "$setup") install $(id -u) $(printf '%q' "$bin") $(printf '%q' "$SUPPORT/drover-packet.bin")"
}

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

remove_launchers() {
    local l
    for l in "$LAUNCHERS"/*" (Drover).app"; do
        [ -d "$l" ] || continue
        [[ "$("$PLISTBUDDY" -c 'Print :CFBundleIdentifier' "$l/Contents/Info.plist" 2>/dev/null)" == local.drover.* ]] && rm -rf "$l"
    done
}

uninstall() {
    remove_launchers
    rm -rf "$SUPPORT"
    [ "$RELAY" = 0 ] || relay_setup uninstall || say "Could not remove the Drover voice fix service. Run the installer again and choose Uninstall."
    say "Drover is uninstalled. Discord itself was left as it is: if Drover re-signed it, it keeps working normally. To get Discord's original signature back, download Discord again from discord.com."
}

install() {
    local lib="" app ok=() proxy_only=() failed=()
    # In a copy of the source, whatever is in build/ may be older than that.
    if [ -f "$HERE/src/drover-relay.c" ] && xcode-select -p >/dev/null 2>&1 && ! make -C "$HERE" >/dev/null; then
        say "Drover could not be built. Download Drover-macOS.zip instead."
        exit 1
    fi
    for lib in "$HERE/libdrover.dylib" "$HERE/build/libdrover.dylib" ""; do
        [ -n "$lib" ] && [ -f "$lib" ] && break
    done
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

    local relay_ok=0
    if [ "$RELAY" = 1 ]; then
        relay_setup install && relay_ok=1
    fi

    if [ -z "$PROXY" ] && [ "$RESIGN" != yes ]; then
        # Direct mode: the relay is all there is. No launcher needed.
        remove_launchers
        if [ "$relay_ok" = 1 ]; then
            say "Drover is installed (Direct mode).

The voice fix runs in the background and starts with your Mac. Open Discord the usual way; there is nothing else to do. If you are in a voice channel now, leave it and join it again."
        elif [ "$RELAY" = 1 ] && relay_running; then
            say "Nothing has changed: the Drover voice fix that was there before is still running. Either the password prompt was cancelled, or the new version failed its self-test on this Mac (see /Library/Logs/Drover/drover-relay.log)."
            exit 1
        elif [ "$RELAY" = 1 ]; then
            say "The Drover voice fix could not be installed (the password prompt was cancelled, or the service failed its self-test; see /Library/Logs/Drover/drover-relay.log). Run the installer again."
            exit 1
        fi
        return 0
    fi

    for app in "${APPS[@]}"; do
        make_launcher "$app"
        if "$SUPPORT/drover-launch" --check "$app"; then
            ok+=("$app")
            continue
        fi
        if [ "$RESIGN" = yes ]; then
            if "$SUPPORT/drover-launch" --prepare "$app"; then ok+=("$app"); else failed+=("$app"); fi
        else
            proxy_only+=("$app")
        fi
    done

    local msg="Drover is installed.

Start Discord with \"Discord (Drover)\" in your Applications folder (~/Applications) so it uses the proxy. Drag it to the Dock in place of Discord. Starting Discord the usual way (Dock, Spotlight, login item) skips the proxy."
    if [ "$relay_ok" = 1 ]; then
        msg="$msg

The voice fix runs in the background for any Discord."
    elif [ "$RELAY" = 1 ]; then
        msg="$msg

The voice fix could not be installed or updated (password prompt cancelled, or see /Library/Logs/Drover/drover-relay.log). Run the installer again to retry."
    fi
    if [ ${#proxy_only[@]} -gt 0 ] && printf '%s' "$PROXY" | grep -q '@'; then
        msg="$msg

Note: Discord can't log in to a proxy with a password unless it is re-signed (--resign yes), and re-signing breaks Discord's own updater. Use a proxy without a password if you can."
    fi
    [ ${#failed[@]} -gt 0 ] && msg="$msg

Re-signing failed for: ${failed[*]}. If macOS asked about \"App Management\", allow Terminal in System Settings > Privacy & Security > App Management and run the installer again."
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
