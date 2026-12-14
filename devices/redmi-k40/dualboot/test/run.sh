#!/bin/bash
# The dual-boot tail's host tests, on made-up inputs only (no Xiaomi, Google or Apple file): runs locally and in
# .github/workflows/dualboot-check.yml.
#
#   bash devices/redmi-k40/dualboot/test/run.sh [--slot SLOT.bin ...]
#
#   1. the tail (build-tail.sh: position independent, 0x40..0x1000)
#   2. its decision (decide.c, built for this computer) on made-up device trees: the signal, its look-alikes, broken ones
#   3. mkdualboot on a made-up boot image: what it must refuse, and dualboot/check.py on what it makes
#   4. the tail's own bytes from those images in Unicorn (test/tailrun.py): Android and iOS exits, at two bases
#   --slot: also run the tail of these kernel slots (check.py --slot) on the device trees, under the alarm rule
#
# Needs clang, ld.lld, llvm-objcopy/-objdump/-readelf, cc, dtc, python3; for step 4 a Python with unicorn
# (PYTHON_UNICORN, default python3), skipped -- and said so -- without it. (Unicorn, not qemu-aarch64 user mode:
# qemu 10's user mode cannot place its guest on WSL 1, where this was written.)
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DB=$(dirname "$HERE")
TOOLS=$(cd "$DB/../tools" && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/dualboot-test.XXXXXX")
trap 'rm -rf "$T"' EXIT
SLOTS=()
while [ $# -gt 0 ]; do
	case $1 in
	--slot) SLOTS+=("$2"); shift ;;
	*) echo "run.sh: unknown argument $1" >&2; exit 2 ;;
	esac
	shift
done
pass=0 fail=0
ok() { pass=$((pass + 1)); }
no() { fail=$((fail + 1)); echo "FAIL $*"; }
pick() { for t in "$@"; do command -v "$t" > /dev/null && { echo "$t"; return; }; done; }
PY=${PYTHON_UNICORN:-python3}

echo "== 1. the tail"
bash "$DB/build-tail.sh" "$T/tail.bin" || { echo "FAIL: the tail does not build"; exit 1; }

echo "== 2. the decision on made-up device trees"
cc -O2 -Wall -Wextra -Werror -fno-strict-aliasing -I"$DB" -o "$T/decide_host" "$HERE/decide_host.c" "$DB/decide.c" ||
	{ echo "FAIL: decide_host does not build"; exit 1; }
mkdir -p "$T/dtb"
# dts NAME BOOTARGS PUREASON [EXTRA-IN-CHOSEN [EXTRA-AT-ROOT]]: filler nodes first (the walk must skip them whole)
dts() {
	local pu=""
	[ -n "$3" ] && pu="pureason = <$3>;"
	cat > "$T/dtb/$1.dts" <<EOF
/dts-v1/;
/ {
	model = "made-up";
	#address-cells = <2>;
	#size-cells = <2>;
	soc {
		ranges;
		a@1000 { reg = <0 0x1000 0 0x100>; status = "okay"; chosen { bootargs = "androidboot.alarmboot=true"; }; };
		b@2000 { reg = <0 0x2000 0 0x100>; blob = [00 01 02 03 04 05 06]; names = "x", "yy", "zzz"; };
	};
	${5:-}
	chosen {
		$2
		$pu
		linux,initrd-start = <0 0xae1bf000>;
		${4:-}
	};
	memory { device_type = "memory"; reg = <0 0x80000000 0 0x40000000>; };
};
EOF
	dtc -q -I dts -O dtb -o "$T/dtb/$1.dtb" "$T/dtb/$1.dts" || no "dtc $1"
}
N='androidboot.force_normal_boot=1'
S='androidboot.slot_suffix=_a'
A='androidboot.alarmboot=true'
dts rtc "bootargs = \"console=ttyMSM0 $N $S $A rootwait\";" 0x40001
dts reboot "bootargs = \"console=ttyMSM0 $N $S\";" 0x40001
dts after-rtc "bootargs = \"$N $S\";" 0x40001
dts cold "bootargs = \"$N $S\";" 0x80080
dts cold-volup "bootargs = \"$S rootwait\";" 0x80080
dts sw-recovery "bootargs = \"$S\";" 0x40001
dts oem "bootargs = \"$N $S\";" 0x80001
dts rtc-poweron "bootargs = \"$N $A\";" 0x40004
dts rtc-poweron-cold "bootargs = \"$N $A\";" 0x80004
dts rtc-keypon "bootargs = \"$N $A\";" 0x40080
dts alarm-no-pureason "bootargs = \"$N $A\";" ""
dts alarm-pureason-8 "bootargs = \"$N $A\";" "0x40001 0"
dts alarm-suffixed "bootargs = \"$N ${A}x\";" 0x40001
dts alarm-prefixed "bootargs = \"$N x$A\";" 0x40001
dts alarm-alone "bootargs = \"$A\";" 0x40001
dts alarm-tab "bootargs = \"$N\t$A\tquiet\";" 0x40001
dts alarm-subnode "bootargs = \"$N\";" 0x40001 "sub { bootargs = \"$A\"; };"
dts alarm-unterminated "bootargs = [61 6e 64 72 6f 69 64 62 6f 6f 74 2e 61 6c 61 72 6d 62 6f 6f 74 3d 74 72 75 65];" 0x40001
dts alarm-other-prop "bootargs = \"$N\"; bootargs2 = \"$A\";" 0x40001
dts no-chosen-props "" ""
python3 - "$T/dtb" <<'EOF'
import os, struct, sys
d = sys.argv[1]
rtc = open(os.path.join(d, 'rtc.dtb'), 'rb').read()
open(os.path.join(d, 'bad-magic.dtb'), 'wb').write(b'\xd0\x0d\xfe\xee' + rtc[4:])
open(os.path.join(d, 'too-big.dtb'), 'wb').write(rtc[:4] + struct.pack('>I', 0x01000000) + rtc[8:])
b = bytearray(rtc); struct.pack_into('>I', b, 36, len(rtc) * 2)                 # size_dt_struct past the end
open(os.path.join(d, 'struct-overrun.dtb'), 'wb').write(bytes(b))
b = bytearray(rtc); off = struct.unpack_from('>I', b, 8)[0]; struct.pack_into('>I', b, off, 7)   # a bad token
open(os.path.join(d, 'bad-token.dtb'), 'wb').write(bytes(b))
open(os.path.join(d, 'empty.dtb'), 'wb').write(b'')
EOF
# CASE: expected verdict under alarm / alarm,key / force
CASES="rtc:ios:ios:ios reboot:android:android:ios after-rtc:android:android:ios cold:android:android:ios
cold-volup:android:ios:ios sw-recovery:android:android:ios oem:android:android:ios rtc-poweron:android:android:ios
rtc-poweron-cold:android:android:ios rtc-keypon:android:android:ios alarm-no-pureason:android:android:ios
alarm-pureason-8:android:android:ios alarm-suffixed:android:android:ios alarm-prefixed:android:android:ios
alarm-alone:ios:ios:ios alarm-tab:ios:ios:ios alarm-subnode:android:android:ios alarm-unterminated:android:android:ios
alarm-other-prop:android:android:ios no-chosen-props:android:android:ios bad-magic:android:android:ios
too-big:android:android:ios struct-overrun:android:android:ios bad-token:android:android:ios empty:android:android:ios"
for c in $CASES; do
	IFS=: read -r name e1 e2 e3 <<< "$c"
	for r in "alarm:$e1" "alarm,key:$e2" "force:$e3"; do
		if out=$("$T/decide_host" --rules "${r%%:*}" --expect "${r##*:}" "$T/dtb/$name.dtb"); then ok; else no "decide $name (${r%%:*}): $out"; fi
	done
done
for m in 1 2 3; do
	if out=$("$T/decide_host" --misalign $m --expect android "$T/dtb/rtc.dtb"); then ok; else no "decide misaligned by $m: $out"; fi
done
"$T/decide_host" "$T/dtb/rtc.dtb" | sed 's#(.*/#(#'
"$T/decide_host" --rules alarm,key "$T/dtb/cold-volup.dtb" | sed 's#(.*/#(#'
echo "decision: $pass passed, $fail failed"

echo "== 3. mkdualboot on a made-up boot image, and check.py"
python3 "$HERE/mkfake.py" "$T/in" > /dev/null || { echo "FAIL: mkfake"; exit 1; }
I=$T/in
mk() { python3 "$TOOLS/mkdualboot.py" --fd "$I/fd.bin" --tail "$T/tail.bin" "$@"; }
refuse() {
	local why=$1; shift
	if out=$(mk "$@" -o "$T/x.img" 2>&1); then no "mkdualboot took $why"; else ok; echo "  refused ($why): ${out#mkdualboot: }"; fi
}
refuse "0x800 not empty" --boot "$I/boot-dirty.img" --loader "$I/loader.efi"
refuse "no room below image_size" --boot "$I/boot-small.img" --loader "$I/loader.efi"
refuse "an EFI stub" --boot "$I/boot-efi.img" --loader "$I/loader.efi"
refuse "a loader without the bundle path" --boot "$I/boot.img" --loader "$I/loader-old.efi"
refuse "a bundle without a kernel" --boot "$I/boot.img" --loader "$I/loader.efi" --bundle "$I/bundle-nokernel.bin" --bundle-offset 0x1000000
refuse "a bundle with --force-ios" --boot "$I/boot.img" --loader "$I/loader.efi" --bundle "$I/bundle.bin" --force-ios
refuse "a bundle on the vbmeta" --boot "$I/boot.img" --loader "$I/loader.efi" --bundle "$I/bundle.bin" --bundle-offset 0x600000
mk --boot "$I/boot.img" --loader "$I/loader.efi" --bundle "$I/bundle.bin" --bundle-offset 0x1000000 --label made-up \
	-o "$T/dual.img" --manifest "$T/dual.json" | sed 's/^/  /' || no "mkdualboot"
refuse "an image patched already" --boot "$T/dual.img" --loader "$I/loader.efi"
mk --boot "$I/boot.img" --loader "$I/loader.efi" --key-rule -o "$T/dual-key.img" > /dev/null || no "mkdualboot --key-rule"
mk --boot "$I/boot.img" --loader "$I/loader.efi" --force-ios --usb -o "$T/dual-forced.img" > /dev/null || no "mkdualboot --force-ios"
mk --boot "$I/boot.img" --loader "$I/loader.efi" --ram -o "$T/dual-ram.img" > /dev/null || no "mkdualboot --ram"
mk --boot "$I/boot.img" --loader "$I/loader.efi" --force-ios -o "$T/dual-forced-nousb.img" > /dev/null || no "mkdualboot --force-ios (no usb)"
for v in dual dual-key dual-forced dual-ram dual-forced-nousb; do
	if python3 "$DB/check.py" "$T/$v.img" --stock "$I/boot.img" --fd "$I/fd.bin" --loader "$I/loader.efi" \
		--tail "$T/tail.bin" --slot "$T/$v.slot" > "$T/$v.check" 2>&1; then ok; else no "check.py $v"; cat "$T/$v.check"; fi
done
grep -E 'FAIL|WARN|bundle|hash descriptor|code1' "$T/dual.check" | sed 's/^/  /'
[ "$(stat -c %s "$T/dual.img")" = "$(stat -c %s "$I/boot.img")" ] && ok || no "the image is not partition-sized"
# a bundle that no longer matches its hash must be seen by check.py
python3 - "$T/dual.img" "$T/dual-torn.img" <<'EOF'
import sys
d = bytearray(open(sys.argv[1], 'rb').read()); d[0x1000000 + 4096 + 100] ^= 1; open(sys.argv[2], 'wb').write(d)
EOF
if python3 "$DB/check.py" "$T/dual-torn.img" > /dev/null 2>&1; then no "check.py took a torn bundle"; else ok; fi

echo "== 4. the tail's own bytes in Unicorn (test/tailrun.py: EL1, MMU off, every access of its own aligned)"
if ! "$PY" -c 'import unicorn' 2> /dev/null; then
	echo "SKIPPED: no Python with unicorn (PYTHON_UNICORN=a python that has it, e.g. a venv with pip install unicorn)"
else
	# SLOT [--base B] CASE-COLUMN: every made-up device tree against the verdict of that column (1 alarm, 2 key, 3 force)
	runs() {
		local slot=$1 col=$2 base=() args=()
		[ $# -gt 2 ] && base=(--base "$3")
		for c in $CASES; do
			IFS=: read -r name e1 e2 e3 <<< "$c"
			case $col in 1) e=$e1 ;; 2) e=$e2 ;; *) e=$e3 ;; esac
			args+=("$T/dtb/$name.dtb:$e")
		done
		if "$PY" "$HERE/tailrun.py" "$slot" "${base[@]}" "${args[@]}" > "$T/runs" 2>&1; then ok; else no "tailrun $(basename "$slot") ${base[*]}"; fi
		grep FAIL "$T/runs"
		grep -E '  (rtc|reboot|cold-volup)\.dtb' "$T/runs" | sed "s#^#  $(basename "$slot" .slot): #"
	}
	runs "$T/dual.slot" 1
	runs "$T/dual-key.slot" 2
	runs "$T/dual-forced.slot" 3
	runs "$T/dual-forced-nousb.slot" 3
	runs "$T/dual.slot" 1 0x8a280000
	for s in "${SLOTS[@]}"; do
		echo "  the given slot $s, alarm rule:"
		runs "$s" 1
	done
fi
echo "dualboot tests: $pass passed, $fail failed"
[ $fail -eq 0 ]
