#!/bin/bash
# Local end-to-end builder for the cellular POCO F3 / Redmi K40 / Mi 11X boot package
# (uses the locally compiled cellular XNU kernel, loader.efi, userland with
# libhakios.prefs.dylib & CommCenter, pulled fw-modem/, fw-baseband/Mav17, and
# reuses prebuilt Mesa/GL from alioth-kit-1.7.2).
set -euo pipefail

DEVICE_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
ROOT=$(cd "$DEVICE_DIR/../.." && pwd)
OUT=${1:-/home/otavio/alioth-modem/out/ios-alioth-k40-modem}
WIN_OUT=${WIN_OUT:-/mnt/c/Users/Otávio/Downloads/ios-alioth-k40-modem}
KIT_REF=${KIT_REF:-/mnt/c/Users/Otávio/Downloads/ios-alioth-k40}
PREBUILT_GL_DIR=${PREBUILT_GL_DIR:-/home/otavio/alioth-kit-1.7.2/prebuilt/userland}
KERNEL_BIN="$ROOT/out/redmi-k40/xnu/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837"
ADB=${ADB:-$KIT_REF/bin/adb.exe}

export PATH="$HOME/.local/bin:$PATH"
die() { echo "build-modem-package: $*" >&2; exit 1; }
log() { printf '\n== %s\n' "$*"; }

[ -f "$KERNEL_BIN" ] || die "cellular kernel missing at $KERNEL_BIN"
[ -d "$ROOT/fw-baseband/Mav17" ] || die "Mav17 baseband firmware missing at $ROOT/fw-baseband/Mav17"

if [ ! -f "$ROOT/fw-modem/sdx55m/sbl1.mbn" ] || [ ! -f "$ROOT/fw-modem/parts/mdm1m9kefs1.img" ]; then
	log "Pulling POCO F3 modem firmware & partitions via ADB (requires Android + Magisk su)"
	ADB="$ADB" bash "$DEVICE_DIR/kit/pull-modem-fw.sh" "$ROOT"
fi

if [ ! -f "$ROOT/fw-gpu/a650_gmu.bin" ] || [ ! -f "$ROOT/fw-board/runtime-fdt.dtb" ]; then
	log "Pulling base hardware firmware via ADB"
	ADB="$ADB" bash "$DEVICE_DIR/kit/pull-firmware.sh" "$ROOT"
fi

log "Verifying upstream templates and building cellular loader + alioth-boot.img"
python3 "$DEVICE_DIR/prepare.py" verify
(cd "$ROOT" && bash devices/redmi-k40/build-loader.sh)
O="$ROOT/out/redmi-k40"
python3 "$ROOT/xnuloader/mkpayload.py" -o "$O/usb-payload.bin" loader.efi="$O/loader.efi" --usb
(cd "$ROOT" && UEFI_TARGET=alioth FD_BASE=0x9FC00000 FD_SIZE=0x300000 PAYLOAD_BASE=0xF0000000 \
	UEFI_FD=devices/redmi-k40/prebuilt/SILICIUM_UEFI.fd DTB=devices/redmi-k40/prebuilt/device-tree.dtb \
	SHIM=devices/redmi-k40/prebuilt/BootShim.bin \
	python3 devices/redmi-k40/tools/mkimage.py -p "$O/usb-payload.bin" -o "$O/alioth-xnu.img" > /dev/null)

U="$O/userland-build/userland"
if [ "${FORCE_SYSTEM:-0}" = 1 ] || [ ! -f "$U/system.apfs" ]; then
	log "Building cellular userland (root.apfs + ~2.5 GB system.apfs with MODEM=1 & Mav17)"
	(
		unset CPATH LIBRARY_PATH
		INCLUDE_WIFI_NETWORK=${INCLUDE_WIFI_NETWORK:-0} \
		PREBUILT_GL=1 PREBUILT_GL_DIR="$PREBUILT_GL_DIR" \
		MODEM=1 SYSTEM=1 \
		bash "$DEVICE_DIR/build-userland.sh"
	)
else
	log "Rebuilding root.apfs only (SYSTEM_KEEP=1 PREBUILT=1 reusing $U/system.apfs; set FORCE_SYSTEM=1 to rebuild system.apfs)"
	(
		unset CPATH LIBRARY_PATH
		INCLUDE_WIFI_NETWORK=${INCLUDE_WIFI_NETWORK:-0} \
		PREBUILT=1 PREBUILT_DIR="$U/obj" \
		SYSTEM_KEEP=1 MODEM=1 \
		bash "$DEVICE_DIR/build-userland.sh"
	)
fi

[ -f "$U/root.apfs" ] && [ -f "$U/system.apfs" ] || die "root.apfs or system.apfs missing after build"

mac=
[ -f "$ROOT/fw-wifi/mac" ] && mac=$(head -1 "$ROOT/fw-wifi/mac" | tr -d '\r ')
regions=
if [ -f "$ROOT/fw-board/runtime-fdt.dtb" ]; then
	regions=$(python3 "$DEVICE_DIR/tools/dt-regions.py" "$ROOT/fw-board/runtime-fdt.dtb")
fi
WIFI_SETUP=settings
[ -f "$ROOT/fw-wifi/network" ] && [ "${INCLUDE_WIFI_NETWORK:-0}" != 0 ] && WIFI_SETUP=preconfigured

log "Packaging cellular boot directory -> $OUT"
rm -rf "$OUT"
mkdir -p "$OUT/boot" "$OUT/bin" "$OUT/apps"

python3 - "$KERNEL_BIN" "$U/root.apfs" "$DEVICE_DIR/boot.args" "$mac" "$OUT/boot/run-payload.bin" "$regions" "$WIFI_SETUP" <<'EOF'
import struct, sys
kernel, root, args, mac, out, regions, wifi_setup = sys.argv[1:]
words = open(args).read().split()
words = [w for w in words if not w.startswith('wifi_file=')]
words.append('wifi_file=' + ('0' if wifi_setup == 'settings' else '1'))
for w in regions.split():
    if not any(x.startswith(w.split('=')[0] + '=') for x in words):
        words.append(w)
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
    sys.exit('build-modem-package: payload %d bytes exceeds 63 MB limit' % len(payload))
open(out, 'wb').write(payload)
print('payload %d bytes (%d MB); cmdline: %s' % (len(payload), len(payload) >> 20, cmdline))
EOF

cp "$O/alioth-xnu.img" "$OUT/boot/alioth-boot.img"
cp "$U/system.apfs" "$OUT/boot/system.apfs"

P="$DEVICE_DIR/kit/package"
cp "$P"/*.ps1 "$P"/*.bat "$P"/说明.txt "$P"/README.txt "$OUT/"
if [ -d "$KIT_REF/bin" ]; then
	cp "$KIT_REF/bin"/* "$OUT/bin/" 2>/dev/null || true
fi
if [ -d "$KIT_REF/apps" ]; then
	cp "$KIT_REF/apps"/* "$OUT/apps/" 2>/dev/null || true
else
	cp "$P/apps-说明.txt" "$OUT/apps/说明.txt"
fi

if [ -n "$WIN_OUT" ]; then
	log "Syncing package to Windows Downloads -> $WIN_OUT"
	mkdir -p "$WIN_OUT/boot" "$WIN_OUT/bin" "$WIN_OUT/apps"
	cp -f "$OUT/boot/alioth-boot.img" "$WIN_OUT/boot/"
	cp -f "$OUT/boot/run-payload.bin" "$WIN_OUT/boot/"
	src_sys_sz=$(stat -c%s "$OUT/boot/system.apfs")
	dst_sys_sz=$(stat -c%s "$WIN_OUT/boot/system.apfs" 2>/dev/null || echo 0)
	if [ "${FORCE_SYSTEM:-0}" = 1 ] || [ "$src_sys_sz" != "$dst_sys_sz" ] || [ "$U/system.apfs" -nt "$WIN_OUT/boot/system.apfs" ]; then
		cp -f "$OUT/boot/system.apfs" "$WIN_OUT/boot/"
	else
		echo "  keeping existing $WIN_OUT/boot/system.apfs ($dst_sys_sz bytes)"
	fi
	cp -f "$OUT/bin"/* "$WIN_OUT/bin/" 2>/dev/null || true
	cp -f "$OUT/apps"/* "$WIN_OUT/apps/" 2>/dev/null || true
	cp -f "$OUT"/*.ps1 "$OUT"/*.bat "$OUT"/说明.txt "$OUT"/README.txt "$WIN_OUT/"
fi

log "DONE: $OUT (Windows: $WIN_OUT)"
