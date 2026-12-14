#!/bin/sh
# Drover's Discord voice fix on an OpenWrt router (22.03 or newer), for every
# device on the home network: iPhone, Android, PlayStation, computers.
#
# Install or update, on the router over SSH:
#   wget -O- https://raw.githubusercontent.com/hihowawya/clanker-raider-releases/refs/heads/claude/discord-drover-mac-kaqkp2/drover-router/install.sh | sh
#
# Remove it again:
#   wget -O- https://raw.githubusercontent.com/hihowawya/clanker-raider-releases/refs/heads/claude/discord-drover-mac-kaqkp2/drover-router/install.sh | sh -s -- uninstall
#
# See what it is doing:
#   /etc/init.d/drover report
#
# Without internet on the router: copy this script and bin/drover-router-<cpu>
# (and bin/SHA256SUMS) to the router's /tmp, then run: sh /tmp/install.sh

DROVER_BASE="${DROVER_BASE:-https://raw.githubusercontent.com/hihowawya/clanker-raider-releases/refs/heads/claude/discord-drover-mac-kaqkp2/drover-router}"
BIN=/usr/sbin/drover-router
INIT=/etc/init.d/drover
CONF=/etc/config/drover
DATA=/etc/drover

say() { printf '%s\n' "$*"; }
die() { printf 'Drover: %s\n' "$*" >&2; exit 1; }

cpu_name() {
	local a=""
	[ -f /etc/openwrt_release ] && a="$(. /etc/openwrt_release; echo "$DISTRIB_ARCH")"
	[ -n "$a" ] || a="$(apk --print-arch 2>/dev/null </dev/null)"
	case "$a" in
		mipsel* | mipsle*) echo mipsel ;;
		mips64*) echo "" ;;
		mips*) echo mips ;;
		aarch64*) echo aarch64 ;;
		arm*) echo arm ;;
		x86_64*) echo x86_64 ;;
		*)
			case "$(uname -m)" in
				aarch64 | arm64) echo aarch64 ;;
				armv6* | armv7* | armv8l) echo arm ;;
				x86_64 | amd64) echo x86_64 ;;
				*) echo "" ;;
			esac
			;;
	esac
}

lan_device() {
	local dev=""
	dev="$(ubus call network.interface.lan status 2>/dev/null </dev/null | jsonfilter -e '@.l3_device' 2>/dev/null)"
	[ -n "$dev" ] || dev="$(uci -q get network.lan.device 2>/dev/null)"
	[ -n "$dev" ] || dev="br-lan"
	echo "$dev"
}

fetch() { # url file
	if command -v wget >/dev/null 2>&1; then
		wget -q -O "$2" "$1" </dev/null
	else
		curl -fsSL -o "$2" "$1" </dev/null
	fi
}

install_pkg() {
	if command -v apk >/dev/null 2>&1; then
		apk update </dev/null >/dev/null 2>&1
		apk add "$1" </dev/null
	elif command -v opkg >/dev/null 2>&1; then
		opkg update </dev/null >/dev/null 2>&1
		opkg install "$1" </dev/null
	else
		return 1
	fi
}

write_init() {
	cat >"$INIT" <<'EOF'
#!/bin/sh /etc/rc.common
# Drover's Discord voice fix for every device on the network (drover-router).
# Settings: /etc/config/drover

START=95
STOP=10
USE_PROCD=1
PROG=/usr/sbin/drover-router
EXTRA_COMMANDS="report"
EXTRA_HELP="	report	Show what the Discord voice fix has been doing"

start_service() {
	local enabled lan ports port mode packet verbose
	config_load drover
	config_get_bool enabled main enabled 1
	[ "$enabled" -eq 1 ] || return 0
	config_get lan main lan br-lan
	config_get ports main ports '19294-19344, 50000-65535'
	config_get port main port 7853
	config_get mode main mode discord
	config_get packet main packet /etc/drover/drover-packet.bin
	config_get_bool verbose main verbose 0

	procd_open_instance
	procd_set_param command "$PROG" --lan "$lan" --ports "$ports" --port "$port" --mode "$mode" --packet "$packet"
	[ "$verbose" -eq 1 ] && procd_append_param command --verbose
	procd_set_param respawn 3600 5 5
	procd_set_param stdout 1
	procd_set_param stderr 1
	procd_close_instance
}

service_stopped() {
	# drover-router removes its rules when it stops; this is in case it was killed.
	nft delete table ip drover 2>/dev/null
	return 0
}

service_triggers() {
	procd_add_reload_trigger drover
}

report() {
	if pidof drover-router >/dev/null 2>&1; then
		echo "Drover is running."
	else
		echo "Drover is NOT running. Start it with: /etc/init.d/drover start"
	fi
	local n
	n="$(nft list table ip drover 2>/dev/null | sed -n 's/.*counter packets \([0-9]*\).*/\1/p')"
	[ -n "$n" ] && echo "Discord voice connections it has fixed since it started: $n"
	echo "Recent activity:"
	logread -e drover 2>/dev/null | tail -n 12
}
EOF
	chmod 755 "$INIT"
}

write_config() {
	[ -f "$CONF" ] && return 0
	cat >"$CONF" <<EOF
# Drover's Discord voice fix (drover-router). After a change: /etc/init.d/drover restart

config drover 'main'
	option enabled '1'
	# Network devices whose Discord voice gets fixed (space-separated), e.g. 'br-lan br-guest'
	option lan '$1'
	# Discord's voice ports
	option ports '19294-19344, 50000-65535'
	# 'discord': only connections that start like Discord voice. 'all': every UDP connection to those ports.
	option mode 'discord'
	# Optional extra first packet, like Drover's drover-packet.bin on Windows
	option packet '/etc/drover/drover-packet.bin'
	option verbose '0'
	option port '7853'
EOF
}

keep_on_upgrade() {
	local f
	for f in "$BIN" "$INIT" "$DATA/" /etc/rc.d/S95drover /etc/rc.d/K10drover; do
		grep -qxF "$f" /etc/sysupgrade.conf 2>/dev/null || echo "$f" >>/etc/sysupgrade.conf
	done
}

uninstall() {
	[ -x "$INIT" ] && { "$INIT" stop; "$INIT" disable; } </dev/null 2>/dev/null
	nft delete table ip drover 2>/dev/null
	rm -f "$BIN" "$INIT" "$CONF"
	rm -rf "$DATA"
	if [ -f /etc/sysupgrade.conf ]; then
		grep -vxF -e "$BIN" -e "$INIT" -e "$DATA/" -e /etc/rc.d/S95drover -e /etc/rc.d/K10drover \
			/etc/sysupgrade.conf >/tmp/sysupgrade.conf.drover
		cat /tmp/sysupgrade.conf.drover >/etc/sysupgrade.conf
		rm -f /tmp/sysupgrade.conf.drover
	fi
	say "Drover is removed from this router."
}

main() {
	[ "$(id -u)" = 0 ] || die "run this as root on the router."
	[ -f /etc/openwrt_release ] || die "this is for routers running OpenWrt."
	case "$1" in
		uninstall | remove) uninstall; return ;;
		"") ;;
		*) die "unknown command '$1' (use: uninstall)" ;;
	esac
	command -v nft >/dev/null 2>&1 || die "this router has no nftables: it needs OpenWrt 22.03 or newer. Update OpenWrt first."

	local cpu lan tmp here sums want got
	cpu="$(cpu_name)"
	[ -n "$cpu" ] || die "this router's CPU ($(uname -m)) is not supported yet."
	say "Drover: router CPU family is $cpu."

	tmp="/tmp/drover-router.new"
	rm -f "$tmp" /tmp/drover-SHA256SUMS
	here="$(dirname "$0" 2>/dev/null)"
	if [ -f "./drover-router-$cpu" ] || [ -f "$here/drover-router-$cpu" ] || [ -f "$here/bin/drover-router-$cpu" ]; then
		for f in "./drover-router-$cpu" "$here/drover-router-$cpu" "$here/bin/drover-router-$cpu"; do
			[ -f "$f" ] && { cp "$f" "$tmp"; sums="$(dirname "$f")/SHA256SUMS"; break; }
		done
		say "Drover: using the copy in $(dirname "$f")."
		[ -f "$sums" ] && cp "$sums" /tmp/drover-SHA256SUMS
	else
		say "Drover: downloading..."
		fetch "$DROVER_BASE/bin/drover-router-$cpu" "$tmp" || die "download failed. Is the router online? Try: wget -O /dev/null https://raw.githubusercontent.com"
		fetch "$DROVER_BASE/bin/SHA256SUMS" /tmp/drover-SHA256SUMS || die "download of SHA256SUMS failed."
	fi
	if [ -f /tmp/drover-SHA256SUMS ]; then
		want="$(sed -n "s/^\([0-9a-f]\{64\}\)  drover-router-$cpu\$/\1/p" /tmp/drover-SHA256SUMS)"
		got="$(sha256sum "$tmp" | cut -d' ' -f1)"
		[ -n "$want" ] && [ "$want" = "$got" ] || die "the downloaded program is damaged (checksum mismatch). Try again."
	fi
	chmod 755 "$tmp"
	"$tmp" --version >/dev/null 2>&1 </dev/null || die "the program does not run on this router (CPU $cpu, $(uname -m))."

	[ -x "$INIT" ] && "$INIT" stop </dev/null >/dev/null 2>&1
	mv "$tmp" "$BIN"
	mkdir -p "$DATA"
	lan="$(lan_device)"
	write_init
	write_config "$lan"
	keep_on_upgrade

	if ! "$BIN" --check </dev/null >/dev/null 2>&1; then
		say "Drover: adding the kernel module that lets it read the connection table..."
		install_pkg kmod-nf-conntrack-netlink >/dev/null 2>&1
	fi
	"$BIN" --check </dev/null || die "this router is missing something (see above)."

	"$INIT" enable </dev/null
	"$INIT" start </dev/null
	local i=0
	while [ $i -lt 10 ] && ! nft list table ip drover >/dev/null 2>&1; do
		sleep 1
		i=$((i + 1))
	done
	if ! nft list table ip drover >/dev/null 2>&1; then
		logread -e drover 2>/dev/null | tail -n 10
		die "it did not start (see the lines above)."
	fi
	say ""
	say "Drover is running on this router, for devices on $lan."
	say "Now join a Discord voice channel on a phone or computer on this router's Wi-Fi."
	say "To see what it did:  /etc/init.d/drover report"
	say "Settings:            /etc/config/drover"
}

main "$@"
