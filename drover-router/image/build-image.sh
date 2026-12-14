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
# Only the D-Link signing step, for tests:
#   sh image/build-image.sh --sign-dlink <dlink-sge-image> <model> <factory image> <recovery image>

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

# D-Link's own firmware page only takes "factory" images that are encrypted and
# signed with D-Link's key. OpenWrt makes them with dlink-sge-image, which up to
# OpenWrt 25.12.6 never sets the signature length it hands to OpenSSL: depending
# on what is left in memory, signing fails and the image gets two all-zero
# signatures (half the time on one machine, every time on another), and D-Link's
# page refuses it. (Fixed in firmware-utils by "dlink-sge-image: initialize the
# signature length".) So the signatures are written here with openssl, with the
# key the tool signs with, and the image is checked. The signatures are
# deterministic: this gives the same image as the tool when its signing works.
#
# SHA-256 of the public key of the key dlink-sge-image signs with for the
# DIR-853, DIR-867, DIR-878, DIR-882, DIR-1935, COVR-C1200 and COVR-P2500
# ("key_legacy_pem" in its source; the tool's copy has the password 12345678).
SGE_KEY_SHA256=ae65ece2ea6526e7c619c64857ae853543f6cb9a55d22f3a89f18edbef074ecc

sign_dlink() { # dlink-sge-image model factory-image recovery-image
	local tool="$1" model="$2" img="$3" plain="$4" t k f
	t="$(mktemp -d)"
	fail() { rm -rf "$t"; die "$(basename "$img"): $*"; }
	case "$model" in
	COVR-X1860* | DIR-X1860-B1* | DIR-X3260* | DIR-1260* | DIR-2150*) ;; # other keys: only checked below
	*)
		command -v openssl >/dev/null 2>&1 || fail "openssl is needed to sign it."
		# The key, out of the tool itself (in the ImageBuilder, dlink-sge-image is
		# a wrapper script and the program is .dlink-sge-image.bin).
		cat "$tool" "$(dirname "$tool")/.$(basename "$tool").bin" 2>/dev/null | LC_ALL=C tr '\000' '\n' |
			LC_ALL=C awk -v p="$t/key" '
				$0 == "-----BEGIN RSA PRIVATE KEY-----" { n++; on = 1 }
				on { print > (p n) }
				$0 == "-----END RSA PRIVATE KEY-----" { on = 0; close(p n) }'
		for k in "$t"/key*; do
			[ -f "$k" ] && [ "$(openssl pkey -in "$k" -passin pass:12345678 -pubout -outform DER 2>/dev/null |
				sha256sum | cut -d' ' -f1)" = "$SGE_KEY_SHA256" ] && break
			k=""
		done
		[ -n "$k" ] && [ -f "$k" ] || fail "D-Link's signing key is not in $tool."
		openssl pkey -in "$k" -passin pass:12345678 -pubout -out "$t/pub" 2>/dev/null || fail "reading D-Link's key failed."
		# The header holds the SHA-512 of the plain image at byte 92 and of the
		# encrypted one at byte 156; their signatures go at bytes 732 and 1244.
		for f in 92:732 156:1244; do
			dd if="$img" of="$t/md" bs=1 skip="${f%:*}" count=64 2>/dev/null
			openssl pkeyutl -sign -inkey "$k" -passin pass:12345678 -pkeyopt digest:sha512 \
				-in "$t/md" -out "$t/sig" 2>/dev/null && [ "$(wc -c <"$t/sig")" -eq 512 ] || fail "signing failed."
			dd if="$t/sig" of="$img" bs=1 seek="${f#*:}" conv=notrunc 2>/dev/null
			dd if="$img" of="$t/sig" bs=1 skip="${f#*:}" count=512 2>/dev/null
			openssl pkeyutl -verify -pubin -inkey "$t/pub" -pkeyopt digest:sha512 \
				-in "$t/md" -sigfile "$t/sig" >/dev/null 2>&1 || fail "its new signature does not verify."
		done
		;;
	esac
	# The tool's own check: the image decrypts to the recovery image, its
	# checksums match, and both signatures verify with the model's key.
	"$tool" "$model" "$img" "$t/plain" -d >"$t/log" 2>&1 && cmp -s "$t/plain" "$plain" &&
		[ "$(grep -c 'verification success' "$t/log")" -eq 2 ] || fail "D-Link's signature does not verify."
	rm -rf "$t"
	say "$(basename "$img"): D-Link signature verified."
}

if [ "${1:-}" = "--write-defaults" ]; then
	[ -n "${2:-}" ] || die "usage: sh build-image.sh --write-defaults <file>"
	check_settings
	write_defaults "$2"
	exit 0
fi
if [ "${1:-}" = "--sign-dlink" ]; then
	[ $# -eq 5 ] || die "usage: sh build-image.sh --sign-dlink <dlink-sge-image> <model> <factory image> <recovery image>"
	sign_dlink "$2" "$3" "$4" "$5"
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

# D-Link's encrypted factory images (they start with "SHRS"): sign and check
# them (see sign_dlink). The model is the name OpenWrt gives the tool, e.g.
# DIR-853 for dlink_dir-853-a3.
SGE="$IB/staging_dir/host/bin/dlink-sge-image"
for factory in "$OUT"/*-squashfs-factory.bin; do
	[ -f "$factory" ] && [ -x "$SGE" ] || continue
	[ "$(dd if="$factory" bs=4 count=1 2>/dev/null)" = SHRS ] || continue
	recovery="${factory%-factory.bin}-recovery.bin"
	[ -f "$recovery" ] || die "$(basename "$factory"): no recovery image next to it to check it against."
	sign_dlink "$SGE" "$(printf '%s' "${PROFILE#dlink_}" | sed 's/-[a-z][0-9]*$//' | tr 'a-z' 'A-Z')" "$factory" "$recovery"
done

(cd "$OUT" && rm -f sha256sums && sha256sum -- *.bin >SHA256SUMS)
say ""
say "Done. Images in $OUT:"
(cd "$OUT" && ls -1 -- *.bin)
has_settings && say "These images contain the passwords you set: keep them private."
exit 0
