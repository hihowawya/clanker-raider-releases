#!/bin/bash
# Runs the install command from the README on a Mac that has never seen Drover, like a user would. Only for CI's
# throwaway Macs: nobody is there for the password dialog, so a temporary administrator's password goes in its place.
#
#   bash .github/lab/install_command.sh drover-mac/README.md VERSION
set -euo pipefail

command=$(grep -m 1 '^cd "$(mktemp -d)" && curl ' "$1") version=$2
download=${command% && bash *} install=${command##* && }
relay="/Library/Application Support/Drover/drover-relay" log=/Library/Logs/Drover/drover-relay.log
echo "download: $download"
echo "install:  $install"

app=/Applications/Discord.app
if [ ! -d "$app" ]; then
    mkdir -p "$app/Contents"
    plutil -create xml1 "$app/Contents/Info.plist"
    plutil -insert CFBundleIdentifier -string com.hnc.Discord "$app/Contents/Info.plist"
fi

installed() {
    launchctl print system/local.drover.relay | grep -E 'state =|runs =|last exit'
    [ "$("$relay" --version)" = "drover-relay $version" ]
    tail -n 6 "$log" | tee /dev/stderr | grep '\] ready: calls go directly' >/dev/null
}

eval "$download"
ls -l Drover
shasum -a 256 Drover-macOS.zip

echo "== in Terminal, with sudo"
eval "$install --no-gui"
installed

echo "== with dialogs, over the installation from before"
password="lab-$RANDOM$RANDOM$RANDOM"
sudo sysadminctl -addUser droverlab -password "$password" -admin 2>&1 | tail -n 1
sed -i '' -e "s/ with administrator privileges/ user name \"droverlab\" password \"$password\"&/" \
    -e 's/ default button "OK"$/& giving up after 2/' "Drover/Install Drover.command"
grep -c 'user name "droverlab"\|giving up after 2' "Drover/Install Drover.command"
sudo -k
eval "$install"
installed

echo "== and removed, with dialogs"
bash "Drover/Install Drover.command" --uninstall
if launchctl print system/local.drover.relay >/dev/null 2>&1 || [ -e "$relay" ]; then
    echo "it is still there"
    exit 1
fi
echo "all of it works"
