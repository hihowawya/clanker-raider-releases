#!/bin/sh
# Builds an OpenWrt firmware image with Drover already in it, using OpenWrt's
# official ImageBuilder: the same packages as OpenWrt's own image for the
# router, plus Drover's files. It can also preset the router's first-start
# settings, so after flashing it comes back with its Wi-Fi and address set up
# and Drover running, with nothing else to do.
#
# Example, a D-Link DIR-853 A3 that replaces D-Link's software:
#
#   OPENWRT=25.12.6 TARGET=ramips/mt7621 PROFILE=dlink_dir-853-a3 CPU=mipsel \
#   LAN_IP=192.168.0.1 COUNTRY=AE \
#   WIFI_2G='MyWiFi' WIFI_5G='MyWiFi-5GHz' WIFI_KEY='wifi password' \
#   ROOT_PASSWORD='router password' \
#   sh image/build-image.sh ~/drover-image
#
#   OPENWRT        OpenWrt release, e.g. 25.12.6
#   TARGET         OpenWrt target of the router, e.g. ramips/mt7621
#   PROFILE        the router's profile, e.g. dlink_dir-853-a3
#   CPU            Drover build for it: mipsel, mips, aarch64, arm or x86_64
#   LAN_IP         router's address on the home network (OpenWrt's default: 192.168.1.1)
#   COUNTRY        Wi-Fi country code, e.g. AE, GB, US (required for Wi-Fi settings)
#   WIFI_SSID      one Wi-Fi name for every band, or WIFI_2G and WIFI_5G per band
#   WIFI_KEY       Wi-Fi password, 8-63 characters (WPA2)
#   ROOT_PASSWORD  password for the router's web page and SSH (user name: root)
#   PACKAGES       packages in the image (default: the same as OpenWrt's own image)
#   WORK           folder for downloads and the ImageBuilder (default: <output>/.work)
#
# Without any of LAN_IP, COUNTRY, WIFI_* and ROOT_PASSWORD the image starts like
# OpenWrt's own: 192.168.1.1, Wi-Fi off, no password.
#
# The Wi-Fi and router passwords end up inside the image: keep it private.
#
# Only the first-start settings script, for tests:
#   sh image/build-image.sh --write-defaults <file>

set -eu

say() { printf '%s\n' "$*"; }
die() { printf 'build-image: %s\n' "$*" >&2; exit 1; }

HERE="$(cd "$(dirname "$0")" && pwd)"

: "${LAN_IP:=}" "${COUNTRY:=}" "${WIFI_SSID:=}" "${WIFI_2G:=}" "${WIFI_5G:=}" "${WIFI_KEY:=}" "${ROOT_PASSWORD:=}"

# A value in single quotes for a shell script.
q() { printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"; }

check_settings() {
	local v
	for v in "$LAN_IP" "$COUNTRY" "$WIFI_SSID" "$WIFI_2G" "$WIFI_5G" "$WIFI_KEY" "$ROOT_PASSWORD"; do
		case "$v" in *[[:cntrl:]]*) die "settings cannot contain control characters or line breaks." ;; esac
	done
	if [ -n "$LAN_IP" ]; then
		printf '%s\n' "$LAN_IP" | grep -Eq '^(25[0-5]|2[0-4][0-9]|1?[0-9]?[0-9])(\.(25[0-5]|2[0-4][0-9]|1?[0-9]?[0-9])){3}$' ||
			die "LAN_IP '$LAN_IP' is not an address like 192.168.0.1."
	fi
	if [ -n "$WIFI_SSID$WIFI_2G$WIFI_5G" ]; then
		[ -n "$WIFI_KEY" ] || die "set WIFI_KEY, the Wi-Fi password."
		[ ${#WIFI_KEY} -ge 8 ] && [ ${#WIFI_KEY} -le 63 ] || die "WIFI_KEY must be 8 to 63 characters."
		[ -n "$COUNTRY" ] || die "set COUNTRY, the two-letter Wi-Fi country code (OpenWrt only turns 5 GHz on with one)."
		for v in "$WIFI_SSID" "$WIFI_2G" "$WIFI_5G"; do
			[ "$(printf '%s' "$v" | wc -c)" -le 32 ] || die "Wi-Fi name '$v' is longer than 32 bytes."
		done
	elif [ -n "$WIFI_KEY" ]; then
		die "WIFI_KEY is set but no Wi-Fi name (WIFI_SSID, or WIFI_2G and WIFI_5G)."
	fi
	if [ -n "$COUNTRY" ]; then
		printf '%s\n' "$COUNTRY" | grep -Eq '^[A-Z][A-Z]$' || die "COUNTRY must be two capital letters, like AE."
	fi
}

has_settings() { [ -n "$LAN_IP$COUNTRY$WIFI_SSID$WIFI_2G$WIFI_5G$ROOT_PASSWORD" ]; }

# /etc/board.d/99-drover-settings: OpenWrt runs it once, on the first start
# (and again after a reset to defaults), before it writes its settings. The
# Wi-Fi names and password become the defaults OpenWrt gives the radios when it
# finds them, so the Wi-Fi comes up configured whenever the driver is ready.
write_defaults() {
	local hash=""
	if [ -n "$ROOT_PASSWORD" ]; then
		command -v openssl >/dev/null 2>&1 || die "openssl is needed to store ROOT_PASSWORD safely."
		hash="$(printf '%s' "$ROOT_PASSWORD" | openssl passwd -6 -stdin)" || die "openssl passwd failed."
	fi
	{
		echo "# First-start settings for this router, chosen when the image was built"
		echo "# (drover-router/image/build-image.sh)."
		echo ". /lib/functions/uci-defaults.sh"
		echo "board_config_update"
		[ -n "$LAN_IP" ] && echo "ucidef_set_interface lan ipaddr $(q "$LAN_IP")"
		[ -n "$COUNTRY" ] && echo "ucidef_set_country $(q "$COUNTRY")"
		[ -n "$WIFI_SSID" ] && echo "ucidef_set_wireless all $(q "$WIFI_SSID") psk2 $(q "$WIFI_KEY")"
		[ -n "$WIFI_2G" ] && echo "ucidef_set_wireless 2g $(q "$WIFI_2G") psk2 $(q "$WIFI_KEY")"
		[ -n "$WIFI_5G" ] && echo "ucidef_set_wireless 5g $(q "$WIFI_5G") psk2 $(q "$WIFI_KEY")"
		[ -n "$hash" ] && echo "ucidef_set_root_password_hash $(q "$hash")"
		echo "board_config_flush"
		echo "exit 0"
	} >"$1"
}

if [ "${1:-}" = "--write-defaults" ]; then
	[ -n "${2:-}" ] || die "usage: sh build-image.sh --write-defaults <file>"
	check_settings
	write_defaults "$2"
	exit 0
fi

OUT="${1:-}"
[ -n "$OUT" ] || die "usage: OPENWRT=... TARGET=... PROFILE=... CPU=... sh build-image.sh <output folder>  (see the top of this file)"
: "${OPENWRT:?set OPENWRT, e.g. 25.12.6}" "${TARGET:?set TARGET, e.g. ramips/mt7621}" \
	"${PROFILE:?set PROFILE, e.g. dlink_dir-853-a3}" "${CPU:?set CPU: mipsel, mips, aarch64, arm or x86_64}"
check_settings
for t in curl make tar zstd sha256sum; do
	command -v "$t" >/dev/null 2>&1 || die "this needs $t."
done

mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
WORK="${WORK:-$OUT/.work}"
mkdir -p "$WORK/dl"
T1="${TARGET%/*}"
T2="${TARGET#*/}"
SITE="https://downloads.openwrt.org/releases/$OPENWRT/targets/$T1/$T2"
IBNAME="openwrt-imagebuilder-$OPENWRT-$T1-$T2.Linux-x86_64"
IB="$WORK/$IBNAME"
FILES="$WORK/files"
trap 'rm -rf "$FILES"' EXIT
trap 'exit 1' INT TERM

curl -fsSL -o "$WORK/dl/sha256sums" "$SITE/sha256sums" || die "cannot download $SITE/sha256sums (is $OPENWRT/$TARGET right?)"

verified() { # file name-on-the-server
	local want
	want="$(sed -n "s/^\([0-9a-f]\{64\}\) \*$2\$/\1/p" "$WORK/dl/sha256sums")"
	[ -n "$want" ] && [ -f "$1" ] && [ "$(sha256sum "$1" | cut -d' ' -f1)" = "$want" ]
}

if ! verified "$WORK/dl/$IBNAME.tar.zst" "$IBNAME.tar.zst"; then
	say "Downloading OpenWrt's ImageBuilder for $TARGET ($OPENWRT)..."
	curl -fsSL -o "$WORK/dl/$IBNAME.tar.zst" "$SITE/$IBNAME.tar.zst" || die "ImageBuilder download failed."
	verified "$WORK/dl/$IBNAME.tar.zst" "$IBNAME.tar.zst" || die "the ImageBuilder download does not match OpenWrt's checksum."
	rm -rf "$IB"
fi
if [ ! -f "$IB/.drover-unpacked" ]; then
	rm -rf "$IB"
	tar --zstd -xf "$WORK/dl/$IBNAME.tar.zst" -C "$WORK"
	touch "$IB/.drover-unpacked"
fi
make -s -C "$IB" info 2>/dev/null | grep "^$PROFILE:" >/dev/null || die "no profile '$PROFILE' for $TARGET (see: make -C $IB info)."
# The 25.12.6 ImageBuilder misreads packages' ABI versions now that the package
# lists carry more than one tag, and then fails with "openwrt:section (no such
# package)". Same fix as OpenWrt's "imagebuilder: fix parsing ABI for apk packages".
if grep -q "grep openwrt:abiversion | awk" "$IB/Makefile"; then
	sed -i "s#| grep openwrt:abiversion | awk -F= .*#| tr ' ' '\\\\n' | grep '^openwrt:abiversion=' | cut -d= -f2)#" "$IB/Makefile"
fi

# The packages OpenWrt's own image for this router has, read from that image.
official_packages() {
	local img="openwrt-$OPENWRT-$T1-$T2-$PROFILE-squashfs-sysupgrade.bin" d="$WORK/official" root
	rm -rf "$d"
	mkdir -p "$d"
	curl -fsSL -o "$d/$img" "$SITE/$img" && verified "$d/$img" "$img" || return 1
	tar -xf "$d/$img" -C "$d" 2>/dev/null || return 1 # NAND routers: a tar with the root file system
	root="$(find "$d" -path '*/sysupgrade-*/root' | head -n 1)"
	[ -n "$root" ] || return 1
	"$IB/staging_dir/host/bin/unsquashfs4" -q -d "$d/rootfs" "$root" etc/apk/world >/dev/null 2>&1 || return 1
	[ -s "$d/rootfs/etc/apk/world" ] || return 1
	sed 's/[=~<>].*//' "$d/rootfs/etc/apk/world" | tr '\n' ' '
}
if [ -z "${PACKAGES:-}" ]; then
	PACKAGES="$(official_packages)" || PACKAGES="luci"
	rm -rf "$WORK/official"
fi

rm -rf "$FILES"
mkdir -p "$FILES"
sh "$HERE/../install.sh" stage "$FILES" "$CPU" br-lan
if has_settings; then
	mkdir -p "$FILES/etc/board.d"
	write_defaults "$FILES/etc/board.d/99-drover-settings"
fi

say "Building the image for $PROFILE..."
make -C "$IB" image PROFILE="$PROFILE" PACKAGES="$PACKAGES" FILES="$FILES" BIN_DIR="$OUT" EXTRA_IMAGE_NAME=drover \
	>"$WORK/build.log" 2>&1 || { tail -n 30 "$WORK/build.log" >&2; die "the ImageBuilder failed (log: $WORK/build.log)."; }

# D-Link's own firmware page only takes "factory" images that OpenWrt encrypts
# and signs with dlink-sge-image. That tool sometimes writes a signature that
# does not verify; D-Link's page would refuse such a file, so check it and make
# it again from the unencrypted (recovery) image until it verifies.
SGE="$IB/staging_dir/host/bin/dlink-sge-image"
for factory in "$OUT"/*-squashfs-factory.bin; do
	[ -f "$factory" ] && [ -x "$SGE" ] || continue
	recovery="${factory%-factory.bin}-recovery.bin"
	[ -f "$recovery" ] || continue
	model="$(printf '%s' "${PROFILE#dlink_}" | sed 's/-[a-z][0-9]*$//' | tr 'a-z' 'A-Z')"
	"$SGE" "$model" "$factory" "$WORK/sge-check" -d >"$WORK/sge.log" 2>&1 || continue
	cmp -s "$WORK/sge-check" "$recovery" || continue # not an SGE image
	n=0
	while [ "$(grep -c 'verification success' "$WORK/sge.log")" -lt 2 ]; do
		n=$((n + 1))
		[ $n -le 20 ] || die "could not get a factory image whose signature verifies."
		say "The factory image's signature did not verify; signing it again ($n)."
		"$SGE" "$model" "$recovery" "$factory" >/dev/null 2>&1
		"$SGE" "$model" "$factory" "$WORK/sge-check" -d >"$WORK/sge.log" 2>&1 || true
		cmp -s "$WORK/sge-check" "$recovery" || echo "content mismatch" >"$WORK/sge.log"
	done
	say "$(basename "$factory"): D-Link signature verified."
	rm -f "$WORK/sge-check" "$WORK/sge.log"
done

(cd "$OUT" && rm -f sha256sums && sha256sum -- *.bin >SHA256SUMS)
say ""
say "Done. Images in $OUT:"
(cd "$OUT" && ls -1 -- *.bin)
has_settings && say "These images contain the passwords you set: keep them private."
exit 0
