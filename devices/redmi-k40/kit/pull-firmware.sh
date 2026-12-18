#!/bin/bash
# The firmware this port's drivers load, copied from the phone's own Android into the fw-* directories build.sh reads
# (GPU, audio DSP and amplifiers, Wi-Fi, Bluetooth, vibration, cameras, sensor DSP). Read-only: nothing on the phone
# is written. The phone must be in Android with USB debugging on, and give root to the shell (su: Magisk or the like),
# because the DSPs' images, the Bluetooth partition and the calibration in /mnt/vendor/persist are root's.
#
# usage: pull-firmware.sh OUT_DIR       (ADB=path/to/adb, SERIAL=... to pick one phone of several)
set -euo pipefail
OUT=${1:?usage: pull-firmware.sh OUT_DIR}
ADB=${ADB:-adb}
command -v "$ADB" > /dev/null 2>&1 || [ -x "$ADB" ] || { echo "pull-firmware: no adb ($ADB)" >&2; exit 1; }
A=("$ADB")
[ -z "${SERIAL:-}" ] || A+=(-s "$SERIAL")
# A command for the phone's shell, as root: given on su's standard input, so its quotes and wildcards are the phone
# shell's own. Its output without the carriage returns Windows' adb adds.
run() { printf '%s\n' "$1" | "${A[@]}" shell su 2>/dev/null | tr -d '\r'; }
# Files listed by a command on the phone (one path a line), into a directory, each by its own name: tar through
# exec-out, which is binary-safe. Prints how many; fails when the list is empty.
grab() {
	local into=$1 list
	list=$(run "$2" | grep '^/' | sort -u || true)
	[ -n "$list" ] || return 1
	mkdir -p "$into"
	local t
	t=$(mktemp -d)
	# (tar's own messages must not get into the stream: adb's exec-out carries the phone's stderr with its stdout)
	"${A[@]}" exec-out "su -c 'tar -cf - $(echo $list) 2>/dev/null'" | tar -C "$t" -xf - 2>/dev/null || true
	find "$t" -type f -exec cp -f {} "$into/" \;
	chmod -R u+rwX "$into"                 # (the phone's are read-only for everyone but root)
	rm -rf "$t"
	echo "  $(echo "$list" | wc -l) files -> $into"
}
need() { echo "pull-firmware: $1 not found on the phone" >&2; exit 1; }

state=$("${A[@]}" get-state 2>/dev/null | tr -d '\r' || true)
[ "$state" = device ] || { echo "pull-firmware: no phone in Android over adb (state: ${state:-none})" >&2; exit 1; }
model=$("${A[@]}" shell getprop ro.product.device | tr -d '\r')
# alioth, or aliothin (Xiaomi Mi 11X, the same phone)
case "$model" in alioth|aliothin) ;; *) echo "pull-firmware: this is \"$model\", not alioth (Redmi K40 / POCO F3 / Mi 11X)" >&2; exit 1;; esac
run id | grep -q 'uid=0' || { echo "pull-firmware: su gave no root shell (allow it on the phone, then run this again)" >&2; exit 1; }
mkdir -p "$OUT"

echo "pull-firmware: GPU"
grab "$OUT/fw-gpu" "find /vendor/firmware -maxdepth 1 -name 'a650_*'" || need "a650_* (GPU)"

echo "pull-firmware: audio DSP and speaker amplifiers"
grab "$OUT/fw-audio" "find /vendor/firmware_mnt/image -maxdepth 1 -name 'adsp.*'" || need "adsp.* (audio DSP)"
grab "$OUT/fw-audio/cs35l41" "find /vendor/firmware -maxdepth 1 -name 'cs35l41-dsp1-spk-prot-revb2.*' -o -maxdepth 1 \
	-name 'cs35l41-dsp1-spk-prot-RCV-revb2.bin'; find /mnt/vendor/persist -name 'cs35l41_cal*.bin'" || need "cs35l41 tuning"

echo "pull-firmware: Bluetooth"
grab "$OUT/fw-bluetooth" "find /vendor/bt_firmware /bt_firmware /vendor/firmware -name htbtfw20.tlv -o -name htnv20.bin" ||
	need "htbtfw20.tlv / htnv20.bin (Bluetooth)"

# The stock NVM has no address of its own in tag 2 (a placeholder): Android hands the controller this phone's, which
# Android keeps (Settings' bluetooth_address; some builds have it as ro.boot.btmacaddr). Written into the NVM here, as Linux's btqca.c does at run time; without
# it every K40 would have the same Bluetooth address.
bd=$("${A[@]}" shell settings get secure bluetooth_address | tr -d '\r')
[[ "$bd" == *:* ]] || bd=$("${A[@]}" shell getprop ro.boot.btmacaddr | tr -d '\r')
[[ "$bd" == *:* ]] || bd=$("${A[@]}" shell getprop persist.vendor.service.bdroid.bdaddr | tr -d '\r')
# (2026-12-19, issue #12 by @kobe-koto) Some phones' Android reports an address beginning with ff: bit 0 of its first
# byte set (a group address), which the kernel's Bluetooth driver refuses (umi_bluetooth.c: EINVAL, no Bluetooth). Such
# an address, or all zeros / all ff, is not used: the factory Wi-Fi address + 1 instead (persist's wlan_mac.bin), and
# without that a locally administered one made from a hash of this phone's serial number (it stays on this computer).
wlan=$(run "cat /mnt/vendor/persist/wlan_mac.bin 2>/dev/null" | head -n 4)
serial=$("${A[@]}" shell getprop ro.serialno | tr -d '\r')
bd=$(python3 - "$bd" "$wlan" "$serial" <<'EOF'
import hashlib, re, sys
bd, wlan, serial = sys.argv[1:]
def usable(a):
    if not re.fullmatch(r'([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}', a or ''):
        return False
    b = bytes.fromhex(a.replace(':', ''))
    return not (b[0] & 1) and b != bytes(6) and b != b'\xff' * 6
if usable(bd):
    print(bd); sys.exit(0)
if not re.fullmatch(r'([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}', bd or ''):
    why = 'Android gave no Bluetooth address'
elif bytes.fromhex(bd.replace(':', '')) in (bytes(6), b'\xff' * 6):
    why = '"%s" is no address of a phone' % bd
else:
    why = '"%s" is a group address (bit 0 of its first byte set), which the Bluetooth driver refuses' % bd
m = re.search(r'([0-9A-Fa-f]{2}(?::?[0-9A-Fa-f]{2}){5})', wlan or '')
if m:
    n = (int(m.group(1).replace(':', ''), 16) + 1) & 0xFFFFFFFFFFFF
    a = ':'.join('%02x' % b for b in n.to_bytes(6, 'big'))
    if usable(a):
        print('  %s: the factory Wi-Fi address + 1 is used instead' % why, file=sys.stderr)
        print(a); sys.exit(0)
if serial:
    h = bytearray(hashlib.sha256(('hakios-bt:' + serial).encode()).digest()[:6])
    h[0] = (h[0] & 0xfc) | 0x02                  # locally administered, not a group address
    print('  %s: a locally administered address made from this phone is used instead' % why, file=sys.stderr)
    print(':'.join('%02x' % b for b in h)); sys.exit(0)
print(bd)
EOF
)
python3 - "$OUT/fw-bluetooth/htnv20.bin" "$bd" <<'EOF' || need "this phone's Bluetooth address (turn Bluetooth on once in Android)"
import re, struct, sys
path, bd = sys.argv[1:]
if not re.fullmatch(r'([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}', bd):
    sys.exit(1)
data = bytearray(open(path, 'rb').read())
assert data[0] == 2 and int.from_bytes(data[1:4], 'little') == len(data) - 4, 'not a QCA NVM file'
off = 4
while off + 12 <= len(data):                   # records: u16 tag, u16 length, 8 bytes of header, the data
    tag, length = struct.unpack('<HH', data[off:off + 4])
    if tag == 2:
        data[off + 12:off + 18] = bytes.fromhex(bd.replace(':', ''))[::-1]   # (least significant byte first)
        open(path, 'wb').write(data)
        print('  the Bluetooth address written into htnv20.bin')
        sys.exit(0)
    off += 12 + length
sys.exit('no address tag in htnv20.bin')
EOF

echo "pull-firmware: vibration"
grab "$OUT/fw-haptic" "ls /vendor/firmware/aw8697_haptic.bin" || echo "  (none: no vibration patterns)"
# (2026-12-07, issue #5 by @quanliew28) the AW8697's registers as Android leaves them: its 0x5b is this motor's
# resonance trim from its own calibration (assemble.sh puts haptic_trim= on the line when it is not UMI's 0x05)
reg=$(run "cat /sys/bus/i2c/devices/*-005a/reg 2>/dev/null")
if [ -n "$reg" ]; then
	mkdir -p "$OUT/fw-haptic"
	printf '%s\n' "$reg" > "$OUT/fw-haptic/aw8697-reg.txt"
	echo "  the AW8697's registers -> fw-haptic/aw8697-reg.txt"
fi

echo "pull-firmware: Wi-Fi"
# (in the modem partition's image/ on this phone; /vendor/firmware on others)
grab "$OUT/fw-wifi/qca6390" "for d in /vendor/firmware_mnt/image/qca6390 /vendor/firmware/qca6390; do for f in amss20.bin m3.bin \
	regdb.bin bd_k11a.elf; do [ -f \$d/\$f ] && echo \$d/\$f; done; done" || need "qca6390/ (Wi-Fi)"
grab "$OUT/fw-wifi" "find /vendor/etc /vendor/firmware -name WCNSS_qcom_cfg.ini | head -1" || echo "  (no WCNSS_qcom_cfg.ini)"
# (the address the radio is to use: Android's for Wi-Fi, which the router knows already)
mac=$(run "cat /sys/class/net/wlan0/address" | head -1)
[[ "$mac" =~ ^[0-9a-f:]{17}$ ]] && echo "$mac" > "$OUT/fw-wifi/mac" || echo "  (no Wi-Fi address: wlan0 is down)"

echo "pull-firmware: cameras"
grab "$OUT/fw-camera" "find /vendor/lib64/camera -maxdepth 1 -name 'com.qti.sensormodule.alioth_*.bin' -o -maxdepth 1 \
	-name 'com.qti.tuned.alioth_*.bin'" || need "com.qti.sensormodule.alioth_* (cameras)"
# (each camera's module from the maker this phone has: Android's persist.vendor.camera.*.info)
"${A[@]}" shell getprop | tr -d '\r' | grep 'persist.vendor.camera.*info' | grep -o 'alioth_[a-z0-9]*_[a-z0-9]*_[a-z]*' |
	sort -u > "$OUT/fw-camera/fitted" || true

echo "pull-firmware: sensor DSP"
grab "$OUT/fw-sensors" "find /vendor/firmware_mnt/image -maxdepth 1 -name 'slpi.*'" || need "slpi.* (sensor DSP)"
S="$OUT/fw-sensors/sensors"
rm -rf "$S"
mkdir -p "$S/mnt/vendor/persist/sensors" "$S/vendor/etc/acdbdata" "$S/sys/devices/soc0" "$S/usr/lib/qcom/adsp"
# (what the sensors' process reads through the kernel, laid out as hexagonrpcd names it: its JSON configuration, the
# registry and calibration, the SLPI's own libraries, the SoC's identity -- see bsd/dev/hakios.slpi.c)
"${A[@]}" exec-out "su -c 'tar -C /vendor/etc -cf - sensors 2>/dev/null'" 2>/dev/null | tar -C "$S/vendor/etc" -xf -
"${A[@]}" exec-out "su -c 'tar -C /mnt/vendor/persist/sensors -cf - . 2>/dev/null'" 2>/dev/null | tar -C "$S/mnt/vendor/persist/sensors" -xf - || true
"${A[@]}" exec-out "su -c 'tar -C /vendor/dsp/sdsp -cf - . 2>/dev/null'" 2>/dev/null | tar -C "$S/usr/lib/qcom/adsp" -xf - || true
run 'for f in /sys/devices/soc0/*; do [ -f "$f" ] && echo "${f##*/} = $(cat "$f" 2>/dev/null)"; done' |
	while IFS= read -r line; do
		n=${line%% = *}; v=${line#* = }
		case "$n" in */*|""|.*) continue;; esac
		printf '%s\n' "$v" > "$S/sys/devices/soc0/$n"
	done
[ -d "$S/vendor/etc/sensors" ] || need "/vendor/etc/sensors"

# (2026-12-10, W10 P6.3) the compute DSP (cDSP), for cdsp=1 only (not run on a phone yet; first boots with the owner):
# its image and the unsigned process's shell, from the same Qualcomm build (bsd/dev/hakios.cdsp.c). Not required: a
# phone without them still gets everything else. Our skel (devices/redmi-k40/dsp) is not the phone's: build.sh adds it.
echo "pull-firmware: compute DSP (for cdsp=1)"
if grab "$OUT/fw-cdsp" "find /vendor/firmware_mnt/image -maxdepth 1 -name 'cdsp.*'"; then
	grab "$OUT/fw-cdsp" "find /vendor/dsp/cdsp -maxdepth 1 -name fastrpc_shell_unsigned_3" ||
		echo "pull-firmware: no /vendor/dsp/cdsp/fastrpc_shell_unsigned_3: cdsp=1 stops at its check 3" >&2
else
	echo "pull-firmware: no cdsp.* (compute DSP) in /vendor/firmware_mnt/image: cdsp=1 will not find its image" >&2
fi

# (2026-11-20, issue #1) The phone's device tree as its firmware left it: XBL sizes removed_region by itself, and the
# regions the GPU's zap shader and the audio and sensor DSPs are loaded into move with it from one firmware to the next.
# assemble.sh takes them from here (tools/dt-regions.py -> board_pil_* boot-args).
mkdir -p "$OUT/fw-board"
D="$OUT/fw-board/runtime-fdt.dtb"
"${A[@]}" exec-out "su -c 'cat /sys/firmware/fdt'" > "$D" 2> /dev/null || true
if [ "$(head -c 4 "$D" 2> /dev/null | od -An -tx1 | tr -d ' \n')" = "d00dfeed" ]; then
	echo "  the device tree ($(($(wc -c < "$D") >> 10)) KB) -> $D"
else
	rm -f "$D"
	echo "pull-firmware: the phone's /sys/firmware/fdt could not be read: the built-in regions are used" >&2
fi

echo "pull-firmware: $OUT: $(find "$OUT" -type f | wc -l) files, $(du -sh "$OUT" | cut -f1)"
