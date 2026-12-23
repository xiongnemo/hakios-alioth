#!/bin/bash
# Make the bootable package for a Redmi K40 / POCO F3 / Mi 11X out of the kit (build-kit.sh, published on GitHub) and what
# cannot be published, made here on your computer:
#   - the system image, from the iOS 16.5 IPSW for the iPhone X that sysimage/fetch.sh downloads from Apple's public
#     servers (nothing is decrypted or circumvented);
#   - the firmware the drivers load, from your phone's own Android (pull-firmware.sh: read-only, needs root);
#   - the loader with the iPhone identity, made from the IPSW's device tree;
#   - the Wi-Fi network iOS joins.
# The package (ios-alioth-k40/, with start.bat) is yours: it holds Apple's files, the vendor's firmware and your Wi-Fi
# password -- do not pass it on. Nothing here writes to the phone.
#
# usage: assemble.sh [OUT_DIR]          (default: ./ios-alioth-k40 beside the kit)
#   ADB=...        the adb to use (on WSL, Windows' adb.exe works: the script finds the package's own)
#   WIFI_SETUP=preconfigured  the network iOS joins at every boot, asked for here (the default; SSID=... PSK=...
#                             avoid the prompt; an empty name there = settings)
#   WIFI_SETUP=settings       no network built in: choose one on the phone, in Settings > Wi-Fi (wifi_file=0; no
#                             password embedded; what is typed there lasts until the phone restarts)
#   FW_FROM=DIR    take the fw-* directories from DIR instead of the phone (a second assembly)
#   SYSIMAGE_FROM=DIR  use an IPSW extraction already made (another kit's source/sysimage)
#   KIT_LANG=en|zh-Hans|zh-Hant  KIT_TOUCH=0|1  KIT_ARGS="KEY=VALUE ..."   the package's settings (boot/settings.txt)
#                  without the questions of step 3b
set -euo pipefail
# (2026-11-20, issue #1) what is made here is read by the phone's iOS, whose daemons refuse group-writable files: the
# same modes whatever the computer's umask (an umask of 002 made every job plist 0664 -- launchd then skipped them)
umask 022
# macOS (2026-12-07, issue #5 by @quanliew28): the scripts below are written for GNU tools (stat -c, realpath -m):
# Homebrew's coreutils first on PATH. What Linux gets from apt, a Mac gets from Homebrew: brew install coreutils
# sevenzip lld lzfse dtc. The kit's directory must be on a case-sensitive volume (iOS's file names differ in case
# only), e.g. a disk image:
#   hdiutil create -size 80g -type SPARSE -fs "Case-sensitive APFS" -volname alioth-build alioth-build.sparseimage
if [ "$(uname)" = Darwin ]; then
	BREW=$(brew --prefix 2> /dev/null || echo /opt/homebrew)
	[ -d "$BREW/opt/coreutils/libexec/gnubin" ] || { echo "assemble: on macOS, first: brew install coreutils sevenzip lld lzfse dtc" >&2; exit 1; }
	export PATH=$BREW/opt/coreutils/libexec/gnubin:$PATH
	probe=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/.case-probe
	rm -f "$probe" "${probe}X"; : > "$probe"
	if [ -e "$(dirname "$probe")/.CASE-PROBE" ]; then
		rm -f "$probe"
		echo "assemble: this kit is on a case-insensitive volume; iOS's file names need a case-sensitive one:" >&2
		echo "  hdiutil create -size 80g -type SPARSE -fs \"Case-sensitive APFS\" -volname alioth-build alioth-build.sparseimage" >&2
		echo "  then unpack the kit in /Volumes/alioth-build" >&2
		exit 1
	fi
	rm -f "$probe"
fi
WIFI_SETUP=${WIFI_SETUP:-preconfigured}
case "$WIFI_SETUP" in
	settings) INCLUDE_WIFI_NETWORK=0 ;;
	preconfigured) INCLUDE_WIFI_NETWORK=1 ;;
	*) echo "assemble: WIFI_SETUP must be settings or preconfigured" >&2; exit 1 ;;
esac
KIT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# A kit on a Windows drive (WSL's /mnt/c ...): the work is done in the Linux file system instead -- iOS's file names
# differ in case only, which a Windows drive cannot keep apart, and it is many times faster -- and only the finished
# package is written beside the kit.
case "$KIT" in
/mnt/[a-z]/*)
	WORK=${ALIOTH_WORK:-$HOME/$(basename "$KIT")}
	echo "assemble: the kit is on a Windows drive; working in $WORK (the Linux file system), the package beside the kit"
	mkdir -p "$WORK"
	cp -a "$KIT/prebuilt" "$KIT/source" "$KIT/assemble.sh" "$KIT/README.md" "$WORK/" 2> /dev/null || cp -a "$KIT/." "$WORK/"
	exec bash "$WORK/assemble.sh" "$(realpath -m "${1:-$KIT/../ios-alioth-k40}")"
	;;
esac
ROOT=$KIT/source
OUT=$(realpath -m "${1:-$KIT/../ios-alioth-k40}")
TOOLS=$KIT/.tools
mkdir -p "$TOOLS"
export PATH=$TOOLS:$PATH
log() { printf '\n== %s\n' "$*"; }
die() { echo "assemble: $*" >&2; exit 1; }
KERNEL_BIN=${KERNEL_BIN:-$KIT/prebuilt/kernel-k40.bin}
[ -f "$KERNEL_BIN" ] && [ -d "$ROOT/devices/redmi-k40" ] || die "this is not an unpacked kit ($KIT)"

log "what this computer needs"
missing=
for t in python3 cc make clang curl unzip git; do command -v $t > /dev/null || missing="$missing $t"; done
command -v lld-link > /dev/null || command -v ld.lld > /dev/null || missing="$missing lld"
# (issue #5, @quanliew28) devices/redmi-k40/tools/mkimage.py runs the device-tree compiler
command -v dtc > /dev/null || missing="$missing dtc"
if [ -n "$missing" ]; then
	echo "missing:$missing"
	if command -v apt-get > /dev/null; then
		echo "installing them with apt (sudo may ask for your password)"
		sudo apt-get update -qq
		pkgs=$(echo "$missing" | sed 's/\bcc\b/build-essential/; s/\bmake\b/build-essential/; s/\blld\b/lld/; s/\bdtc\b/device-tree-compiler/')
		sudo apt-get install -y -qq $pkgs python3-venv > /dev/null
	elif [ "$(uname)" = Darwin ]; then
		die "install:$missing (Xcode's command line tools: xcode-select --install; lld, dtc: brew install lld dtc)"
	else
		die "install:$missing"
	fi
fi
# (the loader is an EFI application: lld as its COFF linker, which it is when called by the name lld-link)
if ! command -v lld-link > /dev/null; then
	for l in lld ld.lld; do command -v $l > /dev/null && { ln -sf "$(command -v $l)" "$TOOLS/lld-link"; break; }; done
fi
command -v lld-link > /dev/null || die "no lld-link (install lld)"
# 7-Zip 23 or newer reads APFS; distributions often have older ones: the official build then, beside the kit
# (the banner is "7-Zip 23.01 ..." or "7-Zip (z) 26.06 ...": the first number after 7-Zip)
v7z() { [ "$("$1" 2>&1 | grep -o '7-Zip[^0-9]*[0-9]*' | head -1 | grep -o '[0-9]*$')" -ge 23 ] 2> /dev/null; }
# (Homebrew's sevenzip and the official builds are called 7zz)
if ! { command -v 7z > /dev/null && v7z 7z; } && command -v 7zz > /dev/null && v7z 7zz; then
	ln -sf "$(command -v 7zz)" "$TOOLS/7z"
fi
if ! { command -v 7z > /dev/null && v7z 7z; }; then
	[ "$(uname)" = Darwin ] && die "7-Zip 23 or newer: brew install sevenzip"
	echo "7-Zip 23 or newer: fetching the official Linux build"
	curl -fsSL https://github.com/ip7z/7zip/releases/download/25.01/7z2501-linux-x64.tar.xz | tar -xJ -C "$TOOLS" 7zz
	ln -sf "$TOOLS/7zz" "$TOOLS/7z"
fi
# lzfse, for the IPSW's device tree (xnuloader/mkidentity.sh), when there is none: built from its BSD source
if ! command -v lzfse > /dev/null && ! python3 -c 'import lzfse' 2> /dev/null && [ ! -x "$ROOT/xnu-deps/host/bin/lzfse" ]; then
	git clone -q --depth 1 https://github.com/lzfse/lzfse "$TOOLS/lzfse-src"
	make -s -C "$TOOLS/lzfse-src" > /dev/null
	mkdir -p "$ROOT/xnu-deps/host/bin"
	cp "$TOOLS/lzfse-src/build/bin/lzfse" "$ROOT/xnu-deps/host/bin/lzfse"
fi
# adb: the given one, the system's, or (on WSL) the package's Windows adb.exe, fetched with Google's platform tools
PT=$TOOLS/platform-tools-windows
fetch_platform_tools() {
	[ -f "$PT/adb.exe" ] && return 0
	curl -fsSL -o "$TOOLS/pt.zip" https://dl.google.com/android/repository/platform-tools-latest-windows.zip
	rm -rf "$PT" && mkdir -p "$PT" && unzip -q -o "$TOOLS/pt.zip" -d "$TOOLS/pt" && cp "$TOOLS"/pt/platform-tools/* "$PT/" && rm -rf "$TOOLS/pt" "$TOOLS/pt.zip"
}
[ "$(uname)" = Darwin ] || fetch_platform_tools     # (macOS: Homebrew's adb, brew install android-platform-tools)
if [ -z "${ADB:-}" ]; then
	if grep -qi microsoft /proc/version 2> /dev/null; then ADB=$PT/adb.exe; chmod +x "$ADB"
	elif command -v adb > /dev/null; then ADB=adb
	else die "no adb: install Android's platform tools (adb), or set ADB=..."; fi
fi
export ADB

log "1/5 the iOS 16.5 IPSW (iPhone X), from Apple's servers: about 7.4 GB the first time"
if [ -n "${SYSIMAGE_FROM:-}" ]; then
	for d in rootfs cryptex cryptex-app 20F66__iPhone10,3_6; do
		[ -e "$ROOT/sysimage/$d" ] || cp -al "$SYSIMAGE_FROM/$d" "$ROOT/sysimage/$d"
	done
	cp -p "$SYSIMAGE_FROM"/{system.manifest,system.files,var.skel,rootfs.slt,.done-*} "$ROOT/sysimage/" 2> /dev/null || true
	# (an extraction made before this kit's files were unpacked: as new as they are, or build.sh takes it for stale)
	touch "$ROOT"/sysimage/.done-* "$ROOT/sysimage/system.manifest"
else
	(cd "$ROOT/sysimage" && bash fetch.sh)
fi

log "2/5 the firmware, from your phone's Android (read-only; allow root for the shell when the phone asks)"
if [ -n "${FW_FROM:-}" ]; then
	for d in fw-gpu fw-audio fw-wifi fw-bluetooth fw-camera fw-sensors fw-haptic fw-modem fw-baseband fw-cdsp; do
		[ -d "$FW_FROM/$d" ] && { rm -rf "$ROOT/$d"; cp -r "$FW_FROM/$d" "$ROOT/$d"; }
	done
else
	bash "$ROOT/devices/redmi-k40/kit/pull-firmware.sh" "$ROOT"
	[ "${MODEM:-0}" = 1 ] && bash "$ROOT/devices/redmi-k40/kit/pull-modem-fw.sh" "$ROOT"
fi
# (2026-12-07, issue #5 by @quanliew28) MODEM=1: iOS's own baseband firmware for its updater, Mav17, from the same IPSW
# (Apple's file, fetched here as the system image is): without it iOS says "An update is required to use cellular data
# on this iPhone". build.sh puts fw-baseband/Mav17 into the system image.
# (12-07) each file when it is missing: a folder from before f203ac22 had the .bbfw only, and the .bbfw alone was
# taken for "fetched" -- the .plist (its images' digests) never came
if [ "${MODEM:-0}" = 1 ]; then
	mkdir -p "$ROOT/fw-baseband/Mav17"
	for m in Mav17-8.50.04.Release.bbfw Mav17-8.50.04.Release.plist; do
		[ -s "$ROOT/fw-baseband/Mav17/$m" ] && continue
		echo "the baseband firmware iOS checks (Mav17): $m from the IPSW"
		(cd "$ROOT/sysimage" && python3 fetch-from-ipsw.py "Firmware/$m" "$ROOT/fw-baseband/Mav17/$m") ||
			die "Firmware/$m was not fetched from the IPSW"
	done
fi
# the loader shows the phone's own serial over USB, so one "fastboot -s" reaches both bootloaders (start.bat takes
# "xnuloader" as well)
s=${SERIAL:-$("$ADB" get-serialno 2> /dev/null | tr -d '\r' || true)}
mkdir -p "$ROOT/fw-usb"
[[ "$s" =~ ^[A-Za-z0-9]+$ ]] && echo "$s" > "$ROOT/fw-usb/serial" || rm -f "$ROOT/fw-usb/serial"

log "3/5 the Wi-Fi network iOS joins at every boot"
if [ "$WIFI_SETUP" = preconfigured ] && { [ ! -f "$ROOT/fw-wifi/network" ] || [ -n "${SSID:-}" ]; }; then
	echo "(Enter alone instead: no network built in -- choose one on the phone, in Settings > Wi-Fi; WIFI_SETUP=settings)"
	[ -n "${SSID:-}" ] || read -r -p "Wi-Fi name (SSID): " SSID || SSID=
	if [ -z "$SSID" ]; then
		WIFI_SETUP=settings INCLUDE_WIFI_NETWORK=0
	else
		[ -n "${PSK:-}" ] || { read -r -s -p "its password: " PSK; echo; }
		mkdir -p "$ROOT/fw-wifi"
		(umask 077; printf '%s\n%s\n' "$SSID" "$PSK" > "$ROOT/fw-wifi/network")
	fi
elif [ "$WIFI_SETUP" = preconfigured ]; then
	echo "the network of $ROOT/fw-wifi/network (WIFI_SETUP=settings: none built in, choose one in Settings > Wi-Fi)"
fi
if [ "$WIFI_SETUP" = settings ]; then
	echo "No network built in (wifi_file=0): choose one on the phone, in Settings > Wi-Fi. What is typed there lasts"
	echo "until the phone restarts (iOS runs from RAM)."
fi

# (2026-12-07) the package's settings, boot/settings.txt: boot-args start.ps1 puts on the kernel's line at every start, in
# place of the same keys' values -- asked here once (before the hour of packing), changed later in the file itself
# (settings.bat / 设置.bat opens it). A package made again keeps its file. KIT_LANG=en|zh-Hans|zh-Hant, KIT_TOUCH=0|1,
# KIT_ARGS="k=v ..." answer without asking; without a terminal nothing is asked (English, no extras).
log "3b/5 the package's settings (boot/settings.txt; change them later in that file: settings.bat / 设置.bat)"
SETTINGS_KEEP=0
if [ -f "$OUT/boot/settings.txt" ] && [ -z "${KIT_LANG:-}${KIT_TOUCH:-}${KIT_ARGS:-}" ]; then
	SETTINGS_KEEP=1
	echo "keeping $OUT/boot/settings.txt (delete it to be asked again):"
	grep -v '^[[:space:]]*#' "$OUT/boot/settings.txt" | grep . | sed 's/^/  /' || echo "  (no settings)"
else
	ask() { if [ -t 0 ]; then read -r -p "$1" REPLY || REPLY=; else REPLY=; fi; }
	if [ -z "${KIT_LANG:-}" ]; then
		echo "System language / 系统语言:  1) English   2) 简体中文 (lang=zh-Hans)   3) 繁體中文 (lang=zh-Hant)"
		ask "[1]: "
		case "$REPLY" in 2) KIT_LANG=zh-Hans ;; 3) KIT_LANG=zh-Hant ;; *) KIT_LANG=en ;; esac
	fi
	if [ -z "${KIT_TOUCH:-}" ]; then
		echo "A replacement screen whose touch does not respond? / 换过屏、触摸没反应？ (touch_crc0=1; the original screen"
		echo "does not need it and is not changed by it)"
		ask "[y/N]: "
		case "$REPLY" in [yY]*) KIT_TOUCH=1 ;; *) KIT_TOUCH=0 ;; esac
	fi
	if [ -z "${KIT_ARGS+x}" ]; then
		echo "Other boot-args, KEY=VALUE separated by spaces (advanced; Enter: none) / 其他内核参数（高级，回车跳过）:"
		echo "  (the list: https://github.com/xiongnemo/hakios-alioth/blob/alioth/docs/alioth/boot-args.md)"
		ask "> "
		KIT_ARGS=$REPLY
	fi
	SETTINGS_WORDS=()
	case "$KIT_LANG" in
		en|'') ;;
		zh-Hans|zh-Hant|zh-Hant-HK) SETTINGS_WORDS+=("lang=$KIT_LANG") ;;
		*) die "KIT_LANG must be en, zh-Hans or zh-Hant (the languages the system image has)" ;;
	esac
	if [ "$KIT_TOUCH" = 1 ]; then SETTINGS_WORDS+=("touch_crc0=1"); fi
	# (2026-12-08, the owner) a cellular package (MODEM=1) starts in airplane mode with Wi-Fi and Bluetooth on: the
	# radio is switched in Control Center (init.c airplane=1). Out of boot/settings.txt, iOS starts with the radio on.
	if [ "${MODEM:-0}" = 1 ] && [[ " ${KIT_ARGS:-} " != *" airplane="* ]]; then SETTINGS_WORDS+=("airplane=1"); fi
	# (an array, never a plain $KIT_ARGS: metal_apps=* would be a file-name pattern)
	read -r -a EXTRA_WORDS <<< "$KIT_ARGS" || true
	# (printable ASCII only, whatever the computer's locale: a range like [!-~] follows the locale's collation)
	boot_word() { local LC_ALL=C; [[ "$1" =~ ^[A-Za-z0-9_.]+=[[:graph:]]*$ ]]; }
	for w in "${EXTRA_WORDS[@]}"; do
		boot_word "$w" || die "\"$w\" is not KEY=VALUE (letters, digits and signs, no spaces)"
		case "${w%%=*}" in epoch|apps_url|apps_token) die "${w%%=*} is set by start.bat itself" ;; esac
		SETTINGS_WORDS+=("$w")
	done
	# (no apostrophe inside ${...:-...}: bash then looks for its pair)
	echo "settings: ${SETTINGS_WORDS[*]:-(none: English, the line as the package has it)}"
fi

log "4/5 the system image and the root disk, with the kit's programs (about an hour, mostly packing 2.3 GB)"
# (2026-12-07, issue #5 by @quanliew28) build.sh remakes system.apfs only when its inputs are newer: a second assembly
# with MODEM changed (the modem's files and Mav17 in, or out again) would keep the old image. The choice the image was
# made with is kept beside it; when it differs, SYSTEM=1.
MODEM_STAMP=$ROOT/out/redmi-k40/userland-build/modem-in-system
MODEM_WANT=$([ "${MODEM:-0}" = 1 ] && echo 1 || echo 0)
if [ -f "$ROOT/out/redmi-k40/userland-build/userland/system.apfs" ] && [ "$(cat "$MODEM_STAMP" 2> /dev/null || echo 0)" != "$MODEM_WANT" ]; then
	echo "MODEM=$MODEM_WANT, the system image was made with the other choice: made again"
	export SYSTEM=1
fi
# (2026-12-13, issue #8 by @jiesenx) the Metal driver: build.sh puts libhakios.metal / libhakios.air into the image only
# with METAL=1, and this script did not pass it -- so kit 1.12, the first with the driver in prebuilt/userland, made an
# image without it unless METAL=1 was set by hand. Now METAL=1 whenever the kit has the driver (METAL=0 leaves it out).
# The driver goes into root.apfs (/redwood/lib, inside run-payload.bin), which build.sh makes at every assembly, so a
# second assembly needs no SYSTEM=1 for it: system.apfs is the same either way.
PRE=${PREBUILT_DIR:-$KIT/prebuilt/userland}
if [ -z "${METAL:-}" ]; then
	METAL=$([ -f "$PRE/libhakios.metal.dylib" ] && [ -f "$PRE/libhakios.air.dylib" ] && echo 1 || echo 0)
fi
METAL_WANT=$([ "$METAL" = 1 ] && echo 1 || echo 0)
echo "METAL=$METAL_WANT ($([ "$METAL_WANT" = 1 ] && echo "the Metal driver goes into the root disk" || echo "no Metal driver"))"
INCLUDE_WIFI_NETWORK=$INCLUDE_WIFI_NETWORK PREBUILT=${PREBUILT:-1} PREBUILT_DIR="$PRE" PREBUILT_GL=${PREBUILT_GL:-0} PREBUILT_GL_DIR="${PREBUILT_GL_DIR:-$KIT/prebuilt/userland}" MODEM=${MODEM:-0} METAL=$METAL_WANT bash "$ROOT/devices/redmi-k40/build-userland.sh" > "$KIT/userland.log" 2>&1 ||
	{ tail -30 "$KIT/userland.log"; die "the images were not made (log: $KIT/userland.log)"; }
U=$ROOT/out/redmi-k40/userland-build/userland
[ -f "$U/root.apfs" ] && [ -f "$U/system.apfs" ] || die "no root.apfs / system.apfs (log: $KIT/userland.log)"
echo "$MODEM_WANT" > "$MODEM_STAMP"        # (what this system image was made with: MODEM=1 or not)
if [ "$METAL_WANT" = 1 ] && [ ! -f "$U/root/lib/libhakios.metal.dylib" ]; then
	die "METAL=1 but the root disk has no libhakios.metal.dylib (log: $KIT/userland.log)"
fi
# (2026-12-13) and the Metal plug-in beside it, which Metal's own discovery opens with the boot-arg metal_plugin=1 (a kit
# built before it has none; the system image's link to it is made with the system image, SYSTEM=1 once)
if [ "$METAL_WANT" = 1 ] && [ -f "$PRE/AliothMetal" ] && [ ! -f "$U/root/lib/AliothMetal.bundle/AliothMetal" ]; then
	die "METAL=1 but the root disk has no lib/AliothMetal.bundle (log: $KIT/userland.log)"
fi

log "5/5 the loader (with the identity from the IPSW), the boot image and the payload"
(cd "$ROOT" && bash devices/redmi-k40/build-loader.sh > "$KIT/loader.log" 2>&1) || { tail -20 "$KIT/loader.log"; die "the loader did not build"; }
O=$ROOT/out/redmi-k40
# (2026-12-23, optional) the untethered start: the dual-boot loader -- the same identity, LOADER_BOOTPART=1, as
# out/redmi-k40/loader-bootpart.efi beside loader.efi -- for the package's dualboot.py
DUALBOOT=1
(cd "$ROOT" && LOADER_BOOTPART=1 bash devices/redmi-k40/build-loader.sh >> "$KIT/loader.log" 2>&1) ||
	{ tail -5 "$KIT/loader.log"; echo "assemble: the dual-boot loader did not build: this package cannot start iOS without a computer"; DUALBOOT=0; }
python3 "$ROOT/xnuloader/mkpayload.py" -o "$O/usb-payload.bin" loader.efi="$O/loader.efi" --usb
(cd "$ROOT" && UEFI_TARGET=alioth FD_BASE=0x9FC00000 FD_SIZE=0x300000 PAYLOAD_BASE=0xF0000000 \
	UEFI_FD=devices/redmi-k40/prebuilt/SILICIUM_UEFI.fd DTB=devices/redmi-k40/prebuilt/device-tree.dtb \
	SHIM=devices/redmi-k40/prebuilt/BootShim.bin \
	python3 devices/redmi-k40/tools/mkimage.py -p "$O/usb-payload.bin" -o "$O/alioth-xnu.img" > /dev/null)
mac=
[ -f "$ROOT/fw-wifi/mac" ] && mac=$(head -1 "$ROOT/fw-wifi/mac" | tr -d '\r ')
# (2026-11-20, issue #1) the regions the zap shader and the DSPs go into, where this phone's own device tree has them
# (pull-firmware.sh saved it): boot-args for those that differ from the kernel's built-in ones, nothing otherwise
regions=
if [ -f "$ROOT/fw-board/runtime-fdt.dtb" ]; then
	regions=$(python3 "$ROOT/devices/redmi-k40/tools/dt-regions.py" "$ROOT/fw-board/runtime-fdt.dtb") ||
		{ echo "assemble: the phone's device tree could not be read: the built-in regions are used"; regions=; }
fi
mkdir -p "$OUT/boot" "$OUT/bin" "$OUT/apps"
# the payload as the one-click script expects it (start.ps1 adds the clock, the camera and the apps' token at boot):
# "XNUP", the kernel, the root disk, the kernel's arguments -- this phone's verified set, usb=3 (the PC sees an iPhone),
# touch_exit=0 (five fingers held on the screen do not end iOS: that is the test runs' way out)
python3 - "$KERNEL_BIN" "$U/root.apfs" "$ROOT/devices/redmi-k40/boot.args" "$mac" "$OUT/boot/run-payload.bin" "$regions" "$WIFI_SETUP" "$ROOT/fw-haptic/aw8697-reg.txt" <<'EOF'
import struct, sys
kernel, root, args, mac, out, regions, wifi_setup, haptic_regs = sys.argv[1:]
words = open(args).read().split()
words = [w for w in words if not w.startswith('wifi_file=')]
words.append('wifi_file=' + ('0' if wifi_setup == 'settings' else '1'))
# (issue #1) this phone's own reserved-memory regions, where they differ from the kernel's built-in ones
for w in regions.split():
    if not any(x.startswith(w.split('=')[0] + '=') for x in words):
        words.append(w)
# (issue #5, @quanliew28) this motor's own resonance trim -- the AW8697's 0x5b as Android left it -- where it is
# not UMI's 0x05, the kernel's built-in one
try:
    import re
    m = re.search(r'reg:\s*0x5b\s*=\s*0x([0-9a-f]{1,2})', open(haptic_regs).read(), re.I)
    if m and int(m.group(1), 16) != 0x05 and int(m.group(1), 16) <= 0x3f and not any(w.startswith('haptic_trim=') for w in words):
        words.append('haptic_trim=%#04x' % int(m.group(1), 16))
        print('the vibration motor: its own resonance trim %#04x (haptic_trim)' % int(m.group(1), 16))
except OSError:
    pass
if not any(w.startswith('usb=') for w in words):
    words.append('usb=3')
if not any(w.startswith('touch_exit=') for w in words):
    words.append('touch_exit=0')
if mac and not any(w.startswith('wifi_mac=') for w in words):
    words.append('wifi_mac=' + mac)
cmdline = ' '.join(['sb_delay=8'] + words)
body = b''
for name, path in (('kernel', kernel), ('ramdisk', root)):
    data = open(path, 'rb').read()
    body += struct.pack('<16sII', name.encode(), len(data), 0) + data + b'\0' * (-len(data) % 16)
c = cmdline.encode() + b'\0'
body += struct.pack('<16sII', b'cmdline', len(c), 0) + c + b'\0' * (-len(c) % 16) + b'\0' * 24
payload = struct.pack('<II', 0x50554E58, len(body)) + body
if len(payload) > 63 << 20:
    sys.exit('assemble: the payload is %d bytes, more than the loader takes (63 MB)' % len(payload))
open(out, 'wb').write(payload)
print('payload %d bytes; kernel arguments: %s' % (len(payload), cmdline.replace(mac, '<this phone>') if mac else cmdline))
EOF
if [ "$SETTINGS_KEEP" = 0 ]; then
	{
		echo "# 每次启动时加进内核参数的设置（start.bat / 启动.bat 读这个文件）。改完保存，下次启动就用上；同名的参数以这里为准。"
		echo "# Settings added to the kernel's arguments at every start (start.bat reads this file): save, and the next start"
		echo "# uses them; a key here wins over the same key in the package's own line."
		echo "# KEY=VALUE，一行一个或用空格分开；# 后面是注释 / one per line or separated by spaces; # starts a comment."
		echo "#"
		echo "#   lang=zh-Hans    简体中文界面 / Simplified Chinese (lang=zh-Hant: 繁體中文; no lang=: English)"
		echo "#   touch_crc0=1    换过的屏触摸没反应时 / a replacement screen whose touch does not respond (issue #4)"
		echo "#   airplane=1      开机时飞行模式，Wi-Fi 和蓝牙照开，蜂窝在控制中心里开关（MODEM=1 的包默认有）"
		echo "#                   start in airplane mode with Wi-Fi and Bluetooth on; Control Center switches the cellular"
		echo "#                   radio (MODEM=1 packages have it)"
		echo "#   more / 更多: https://github.com/xiongnemo/hakios-alioth/blob/alioth/docs/alioth/boot-args.md"
		echo "#"
		for w in "${SETTINGS_WORDS[@]}"; do echo "$w"; done
	} > "$OUT/boot/settings.txt"
	echo "boot/settings.txt: ${SETTINGS_WORDS[*]:-(none)}"
fi
cp "$O/alioth-xnu.img" "$OUT/boot/alioth-boot.img"
# the untethered start (dualboot.py make): what builds boot_a-dualboot.img from the phone's own boot_a -- the dual-boot
# loader, the UEFI, the tail (the kit's prebuilt/, or built here), mkdualboot.py and check.py
rm -rf "$OUT/boot/dualboot/tail.bin" "$OUT/boot/dualboot/loader-bootpart.efi"
if [ $DUALBOOT = 1 ]; then
	mkdir -p "$OUT/boot/dualboot"
	cp "$O/loader-bootpart.efi" "$ROOT/devices/redmi-k40/prebuilt/SILICIUM_UEFI.fd" "$ROOT/devices/redmi-k40/tools/mkdualboot.py" \
		"$ROOT/devices/redmi-k40/dualboot/check.py" "$OUT/boot/dualboot/"
	if [ -f "$KIT/prebuilt/dualboot-tail.bin" ]; then
		cp "$KIT/prebuilt/dualboot-tail.bin" "$OUT/boot/dualboot/tail.bin"
	elif ! bash "$ROOT/devices/redmi-k40/dualboot/build-tail.sh" "$OUT/boot/dualboot/tail.bin" > /dev/null 2>&1; then
		echo "assemble: no tail for the dual boot (a kit before 2026-12-23, and no llvm-objcopy here): dualboot.py cannot build the image"
	fi
fi
echo "copying the system image ($(( $(stat -c %s "$U/system.apfs") >> 20 )) MB)"
cp "$U/system.apfs" "$OUT/boot/system.apfs"
# (keep-data mode, optional) the system image's CRC-32 -- zlib's, the one the loader's "oem verify" prints, in hex --
# and its length: start.ps1 -Persist compares the image the loader read from the phone's DSU with it, and boots from
# RAM as start.bat does when they differ. "<8 hex digits> <bytes>"
python3 - "$OUT/boot/system.apfs" <<'EOF'
import sys, zlib
path = sys.argv[1]
crc = size = 0
with open(path, 'rb') as f:
    for block in iter(lambda: f.read(16 << 20), b''):
        crc = zlib.crc32(block, crc)
        size += len(block)
with open(path + '.crc32', 'w') as out:
    out.write('%08x %d\n' % (crc & 0xffffffff, size))
print('system.apfs: CRC-32 %08x, %d bytes (boot/system.apfs.crc32)' % (crc & 0xffffffff, size))
EOF
P=$ROOT/devices/redmi-k40/kit/package
cp "$P"/*.ps1 "$P"/*.bat "$P"/说明.txt "$P"/README.txt "$OUT/"
# (macOS and Linux: start.sh, dsu.sh, fetch-log.sh -- issue #5, @quanliew28)
cp "$P"/*.sh "$P"/dualboot.py "$OUT/" && chmod +x "$OUT"/*.sh "$OUT"/dualboot.py
cp "$P"/apps-说明.txt "$OUT/apps/说明.txt"
cp "$PT"/adb.exe "$PT"/fastboot.exe "$PT"/AdbWinApi.dll "$PT"/AdbWinUsbApi.dll "$OUT/bin/" 2> /dev/null || true
# the apps written for this port, from their releases on GitHub (installed at every boot from apps/): System Check
# (GPU Check, Sensor Check and Motion Test in one, SystemCheck-<version>.ipa) and Map
for app in ios-system-check:SystemCheck ios-map:Map; do
	repo=${app%%:*} ipa=${app##*:}
	url=$(curl -fsSL "https://api.github.com/repos/xiongnemo/$repo/releases/latest" | grep -o "https://[^\"]*/$ipa-[^\"]*\.ipa" | head -1 || true)
	[ -n "$url" ] && curl -fsSL -o "$OUT/apps/$(basename "$url")" "$url" && echo "apps/$(basename "$url")" || echo "($repo: no release to fetch)"
done
# LocalSend (https://github.com/localsend/localsend, Apache-2.0): files between devices on the same Wi-Fi, since AirDrop
# cannot work here (no AWDL on this Wi-Fi). Its releases have no IPA (iOS: App Store only), so ios-alioth-devtools'
# localsend workflow builds it from LocalSend's source at a pinned tag; its licence goes beside it.
LS=https://github.com/xiongnemo/ios-alioth-devtools/releases/download/localsend-1.19.0
curl -fsSL -o "$OUT/apps/LocalSend-1.19.0.ipa" "$LS/LocalSend-1.19.0.ipa" &&
	curl -fsSL -o "$OUT/apps/LocalSend-LICENSE.txt" "$LS/LocalSend-LICENSE.txt" && echo "apps/LocalSend-1.19.0.ipa" ||
	echo "(LocalSend: no release to fetch)"
echo
echo "assemble: the package is $OUT"
echo "  With the phone in Android and connected, run start.bat (启动.bat) there -- on macOS or Linux, ./start.sh. Nothing is flashed; a reboot brings Android back."
echo "  It holds Apple's files, the vendor's firmware and your Wi-Fi password: keep it to yourself."
echo "  Optional: keep iOS's data between boots (Android's DSU, needs root; unencrypted on the phone): dsu.bat, README.txt."
