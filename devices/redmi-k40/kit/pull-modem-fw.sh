#!/bin/bash
# Read-only pull of the POCO F3 / Redmi K40 / Mi 11X (alioth) external SDX55M modem firmware,
# EFS/DDR/debug partitions, and /readonly/firmware/image (modem_pr + *.jsn) from Android.
# Nothing on the phone is modified. The resulting fw-modem/ contains device-unique EFS (IMEI)
# and must NEVER be shared or packed with SHARE=1.
#
# usage: pull-modem-fw.sh OUT_DIR       (ADB=path/to/adb, SERIAL=...)
set -euo pipefail
OUT=${1:?usage: pull-modem-fw.sh OUT_DIR}
ADB=${ADB:-adb}
command -v "$ADB" > /dev/null 2>&1 || [ -x "$ADB" ] || { echo "pull-modem-fw: no adb ($ADB)" >&2; exit 1; }
A=("$ADB")
[ -z "${SERIAL:-}" ] || A+=(-s "$SERIAL")

run() { printf '%s\n' "$1" | "${A[@]}" shell su 2>/dev/null | tr -d '\r'; }
need() { echo "pull-modem-fw: $1 not found on the phone" >&2; exit 1; }

state=$("${A[@]}" get-state 2>/dev/null | tr -d '\r' || true)
[ "$state" = device ] || { echo "pull-modem-fw: no phone in Android over adb (state: ${state:-none})" >&2; exit 1; }
model=$("${A[@]}" shell getprop ro.product.device | tr -d '\r')
# alioth, or aliothin (Xiaomi Mi 11X, the same phone)
case "$model" in alioth|aliothin) ;; *) echo "pull-modem-fw: this is \"$model\", not alioth (Redmi K40 / POCO F3 / Mi 11X)" >&2; exit 1;; esac
run id | grep -q 'uid=0' || { echo "pull-modem-fw: su gave no root shell (allow it on the phone, then run this again)" >&2; exit 1; }

mkdir -p "$OUT/fw-modem/sdx55m" "$OUT/fw-modem/parts" "$OUT/fw-modem/ro"

echo "pull-modem-fw: SDX55M images (/vendor/firmware_mnt/image/sdx55m)"
img_list=$(run "find /vendor/firmware_mnt/image/sdx55m -maxdepth 1 -type f | sort" | grep '^/' || true)
[ -n "$img_list" ] || need "/vendor/firmware_mnt/image/sdx55m"
tmp_sdx=$(mktemp -d)
"${A[@]}" exec-out "su -c 'tar -C /vendor/firmware_mnt/image/sdx55m -cf - . 2>/dev/null'" | tar --no-same-permissions -C "$tmp_sdx" -xf -
chmod -R u+rwX "$tmp_sdx"
find "$tmp_sdx" -maxdepth 1 -type f -exec cp -f {} "$OUT/fw-modem/sdx55m/" \;
chmod -R u+rwX,go+rX "$OUT/fw-modem/sdx55m"
rm -rf "$tmp_sdx"

for req in sbl1.mbn multi_image.mbn xbl_cfg.elf multi_image_qti.mbn devcfg.mbn tz.mbn aop.mbn qdsp6sw.mbn apps.mbn acdb.mbn apdp.mbn hyp.mbn sec.elf; do
	[ -f "$OUT/fw-modem/sdx55m/$req" ] || need "sdx55m/$req"
done
echo "  $(find "$OUT/fw-modem/sdx55m" -maxdepth 1 -type f | wc -l) files -> $OUT/fw-modem/sdx55m"

echo "pull-modem-fw: SDX55M partitions (EFS, DDR, MSADP)"
slot=$("${A[@]}" shell getprop ro.boot.slot_suffix 2>/dev/null | tr -d '\r' || true)
for part in mdm1m9kefs1 mdm1m9kefs2 mdm1m9kefs3 mdmddr msadp; do
	blk=$(run "for b in /dev/block/by-name/$part /dev/block/by-name/${part}${slot} /dev/block/bootdevice/by-name/$part /dev/block/bootdevice/by-name/${part}${slot}; do [ -e \"\$b\" ] && { echo \"\$b\"; break; }; done" | head -1)
	[ -n "$blk" ] || need "block device $part"
	expected=$(run "blockdev --getsize64 '$blk'" | grep -E '^[0-9]+$' | head -1 || true)
	[ -n "$expected" ] && [ "$expected" -gt 0 ] || need "size of $blk"
	dst="$OUT/fw-modem/parts/$part.img"
	"${A[@]}" exec-out "su -c 'cat \"$blk\" 2>/dev/null'" > "$dst.tmp"
	actual=$(stat -c '%s' "$dst.tmp")
	[ "$actual" -eq "$expected" ] || { rm -f "$dst.tmp"; echo "pull-modem-fw: $part size mismatch ($actual != $expected)" >&2; exit 1; }
	mv -f "$dst.tmp" "$dst"
	chmod 644 "$dst"
	echo "  $part ($((actual >> 10)) KB) -> $dst"
done

echo "pull-modem-fw: TFTP /readonly/firmware/image (modem_pr and *.jsn)"
tmp_ro=$(mktemp -d)
"${A[@]}" exec-out "su -c 'cd /vendor/firmware_mnt/image && tar -cf - modem_pr \$(ls -1 *.jsn sdx55m/*.jsn 2>/dev/null) 2>/dev/null'" | tar --no-same-permissions -C "$tmp_ro" -xf -
chmod -R u+rwX "$tmp_ro"
rm -rf "$OUT/fw-modem/ro"
mkdir -p "$OUT/fw-modem/ro"
python3 - "$tmp_ro" "$OUT/fw-modem/ro" <<'EOF'
import os, shutil, sys

src_root, dst_root = sys.argv[1], sys.argv[2]
TFTP_RO_DIRECT = 80
direct = hashed = 0

for top, _, files in os.walk(src_root):
    for f in sorted(files):
        sp = os.path.join(top, f)
        rel = os.path.relpath(sp, src_root).replace(os.sep, '/').lower()
        if len(rel) <= TFTP_RO_DIRECT:
            dp = os.path.join(dst_root, rel)
            direct += 1
        else:
            h = 2166136261
            for b in rel.encode('utf-8'):
                h = ((h ^ b) * 16777619) & 0xffffffff
            dp = os.path.join(dst_root, 'h', f'{h:08x}')
            hashed += 1
        os.makedirs(os.path.dirname(dp), exist_ok=True)
        shutil.copyfile(sp, dp)
        os.chmod(dp, 0o644)

print(f'  staged {direct + hashed} TFTP /readonly/ files ({direct} direct, {hashed} FNV-1a hashed) -> {dst_root}')
EOF
rm -rf "$tmp_ro"

echo "pull-modem-fw: done -> $OUT/fw-modem ($(du -sh "$OUT/fw-modem" | cut -f1))"
