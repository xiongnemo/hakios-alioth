#!/bin/bash
# Keeping iOS's data (optional): the Android side -- dsu.ps1 for macOS and Linux.
#
# The package's system image and a data area for iOS, installed as Android's own Dynamic System (DSU) files in /data:
# no partition is changed and nothing of Android's moves. ./start.sh --keep-data then has the loader read the system
# image from there (seconds instead of 2.3 GB over USB) and keeps /private/var on the data area. Needs root in Android
# (Magisk) and an Android that has DSU (gsid, gsi_tool). ./start.sh without --keep-data never uses it.
#
#   dsu.sh status                                what the phone has and can do (reads only)
#   dsu.sh install [--data-gib 16|32|48] [--system-only]
#                                                --system-only: no data area (a 2 GiB one the loader ignores): fast
#                                                boots, iOS's data stays in RAM, nothing personal on the flash
#   dsu.sh remove                                gsi_tool wipe: the system image and iOS's data area
#   dsu.sh reset-data                            gsi_tool wipe-data: the next keep-data boot makes a new volume
#   --yes: no questions; --serial S: that phone
#
# Privacy: iOS's data area is NOT encrypted on the flash (README.txt). Updating the DSU's system image after a new
# package (dsu.ps1 update) is not ported: remove + install (iOS's data starts again from nothing).
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
SYSTEM=$ROOT/boot/system.apfs
CRC=$SYSTEM.crc32
JSON=$ROOT/boot/dsu.json
PHONE_COPY=/data/local/tmp/hk-system.apfs
PHONE_SCRIPT=/data/local/tmp/hk-dsu.sh
PHONE_LOG=/data/local/tmp/hk-dsu.log
GIB=$((1 << 30))
PAD_BYTES=$((4 * GIB))          # system_gsi = the image padded with zeros to this
MIN_DATA_BYTES=$((12 * GIB))    # the loader ignores a smaller userdata_gsi (loader/dsu_data.c, DD_MIN_BLOCKS)
SYSTEM_ONLY_BYTES=$((2 * GIB))
KEEP_FREE_BYTES=$((10 * GIB))   # left free for Android after the install (Google's advice for DSU)

CMD=${1:-status}; [ $# -gt 0 ] && shift
DATA_GIB=0 SYSTEM_ONLY=0 YES=0 SERIAL=
while [ $# -gt 0 ]; do
	case "$1" in
	--data-gib) DATA_GIB=$2; shift ;;
	--system-only) SYSTEM_ONLY=1 ;;
	--yes) YES=1 ;;
	--serial) SERIAL=$2; shift ;;
	*) echo "dsu.sh: unknown argument $1" >&2; exit 2 ;;
	esac
	shift
done
case "$CMD" in status|install|remove|reset-data) ;; *) echo "dsu.sh: status, install, remove or reset-data" >&2; exit 2 ;; esac
case "$DATA_GIB" in 0|16|32|48) ;; *) echo "dsu.sh: --data-gib is 16, 32 or 48" >&2; exit 2 ;; esac

say() { printf '\n== %s\n' "$*"; }
warn() { printf '%s\n' "$*" >&2; }
die() { echo "dsu.sh: $*" >&2; exit 1; }
gib() { python3 -c "import sys; print('%.1f GiB' % (int(sys.argv[1]) / (1 << 30)))" "$1"; }
tmo() { local s=$1; shift; python3 -c 'import subprocess,sys
try: sys.exit(subprocess.run(sys.argv[2:], timeout=int(sys.argv[1])).returncode)
except subprocess.TimeoutExpired: sys.exit(124)' "$s" "$@"; }
command -v adb > /dev/null || die "adb is not installed (macOS: brew install android-platform-tools)"
command -v python3 > /dev/null || die "python3 is not installed"

# the phone's shell (adb's shell user), and the same as root -- su -c '...', never with a ' inside
sh_() { tmo "${2:-30}" adb -s "$SERIAL" shell "$1" | tr -d '\r'; }
su_() { case "$1" in *"'"*) die "a root command with a single quote: $1" ;; esac; tmo "${2:-30}" adb -s "$SERIAL" shell "su -c '$1'" | tr -d '\r'; }

# the phone, as start.sh chooses it: one alioth in Android, its USB connection when it is on wireless adb as well
select_phone() {
	if [ -z "$SERIAL" ]; then
		local cands=() usb=() s d
		for s in $(tmo 30 adb devices | awk '$2 == "device" {print $1}'); do
			case "$s" in emulator-*|127.0.0.1:*|localhost:*) continue ;; esac
			d=$(tmo 10 adb -s "$s" shell getprop ro.product.device 2> /dev/null | tr -d '\r' || true)
			# alioth, or aliothin (Xiaomi Mi 11X, the same phone)
			[[ "$d" =~ ^alioth(in)?$ ]] && cands+=("$s")
		done
		if [ ${#cands[@]} -gt 1 ]; then
			for s in "${cands[@]}"; do case "$s" in *._adb-tls-connect.*|*:[0-9]*) ;; *) usb+=("$s") ;; esac; done
			[ ${#usb[@]} -eq 1 ] && for s in "${cands[@]}"; do case "$s" in "adb-${usb[0]}-"*|"${usb[0]}") ;; *) usb=(); break ;; esac; done
			[ ${#usb[@]} -eq 1 ] && cands=("${usb[0]}")
		fi
		[ ${#cands[@]} -eq 1 ] || die "expected exactly one alioth (K40 / POCO F3 / Mi 11X) in Android on adb, found ${#cands[@]}; --serial chooses one"
		SERIAL=${cands[0]}
	fi
	echo "serial: $SERIAL"
	local i
	for i in $(seq 90); do [ "$(sh_ 'getprop sys.boot_completed' 10 2> /dev/null)" = 1 ] && return 0; sleep 1; done
	die "Android has not finished booting: run this again from Android's home screen"
}

# What the phone has. Sets: F_ROOT F_DYN F_VAB F_GSITOOL F_BUSY F_FREE F_SUPER ST_* IMG_SYSTEM IMG_DATA
facts() {
	F_ROOT=0 F_DYN=0 F_VAB=0 F_GSITOOL=0 F_BUSY=0 F_FREE=-1 F_SUPER=0 IMG_SYSTEM=0 IMG_DATA=0 ST_TEXT=
	[ "$(su_ 'id -u' 2> /dev/null)" = 0 ] && F_ROOT=1
	[ "$(sh_ 'getprop ro.boot.dynamic_partitions')" = true ] && F_DYN=1
	[ "$(sh_ 'getprop ro.virtual_ab.enabled')" = true ] && F_VAB=1
	sh_ 'ls /system/bin/gsi_tool' > /dev/null 2>&1 && F_GSITOOL=1
	if [ $F_ROOT = 1 ] && [ $F_GSITOOL = 1 ]; then ST_TEXT=$(su_ 'gsi_tool status' 60 2>&1 || true); fi
	if [ $F_ROOT = 1 ]; then
		local l n
		while read -r n l; do
			case "$l" in */system_gsi.img*) IMG_SYSTEM=$((IMG_SYSTEM + n)) ;; */userdata_gsi.img*) IMG_DATA=$((IMG_DATA + n)) ;; esac
		done < <(su_ 'find /data/gsi/dsu -name "*_gsi.img*" -type f -exec stat -c "%s %n" {} + 2>/dev/null; true' 60 || true)
		[ -n "$(su_ 'pidof gsi_tool; true')" ] && F_BUSY=1
		if [ $F_VAB = 1 ]; then
			F_SUPER=$(su_ 'blockdev --getsize64 /dev/block/by-name/super 2>/dev/null || blockdev --getsize64 /dev/block/bootdevice/by-name/super' || true)
			[[ "$F_SUPER" =~ ^[0-9]+$ ]] || F_SUPER=$KEEP_FREE_BYTES
		fi
	fi
	F_FREE=$(sh_ 'df -k /data' | awk 'NF >= 4 && $(NF-2) ~ /^[0-9]+$/ {v = $(NF-2)} END {print v * 1024}')
	ST_LINES=$(printf '%s\n' "$ST_TEXT" | sed 's/^ *//; s/ *$//' | grep -v '^AVB public key' | grep . || true)
	has() { printf '%s\n' "$ST_LINES" | grep -qx "$1"; }
	ST_NORMAL=0 ST_INSTALLED=0 ST_ENABLED=0 ST_DISABLED=0 ST_RUNNING=0
	has normal && ST_NORMAL=1; has installed && ST_INSTALLED=1; has enabled && ST_ENABLED=1
	has disabled && ST_DISABLED=1; has running && ST_RUNNING=1
	true
}

state() {
	[ $F_ROOT = 1 ] || { echo noroot; return; }
	[ $F_DYN = 1 ] && [ $F_GSITOOL = 1 ] || { echo nodsu; return; }
	[ $ST_RUNNING = 1 ] && { echo running; return; }
	[ $ST_NORMAL = 1 ] && [ $ST_INSTALLED = 0 ] && ! printf '%s\n' "$ST_LINES" | grep -q '^installed: ' && { echo none; return; }
	[ $ST_INSTALLED = 1 ] && { [ $IMG_SYSTEM = 0 ] || [ $IMG_DATA = 0 ]; } && { echo stale; return; }
	[ $ST_INSTALLED = 1 ] && [ $ST_DISABLED = 1 ] && { echo ready; return; }
	[ $ST_INSTALLED = 1 ] && [ $ST_ENABLED = 1 ] && { echo enabled; return; }
	echo half
}

show_facts() {
	echo "  root (su): $([ $F_ROOT = 1 ] && echo yes || echo 'no (allow Shell when Magisk asks)')"
	echo "  dynamic partitions: $([ $F_DYN = 1 ] && echo yes || echo no), gsi_tool: $([ $F_GSITOOL = 1 ] && echo yes || echo no)"
	[ $F_VAB = 1 ] && echo "  Virtual A/B: yes; gsid keeps the super partition's size free as well, $(gib "$F_SUPER")"
	[ -n "$ST_LINES" ] && echo "  gsi_tool status: $(printf '%s\n' "$ST_LINES" | paste -sd, - | sed 's/,/, /g')"
	[ $IMG_SYSTEM -gt 0 ] || [ $IMG_DATA -gt 0 ] && echo "  the DSU's image files: system_gsi $(gib $IMG_SYSTEM), userdata_gsi $(gib $IMG_DATA)"
	[ "$F_FREE" -ge 0 ] && echo "  /data free: $(gib "$F_FREE")"
	true
}

# /data needed at install time: gsid wants each image's size plus (Virtual A/B) the super partition's size free, with
# the 2.3 GB copy still there; and Android should keep 10 GiB after it. A GiB more for good measure.
need_bytes() { local data=$1 gsi=$2 copy=$3 super=$4 m=$(($3 + $4)); [ $m -lt $KEEP_FREE_BYTES ] && m=$KEEP_FREE_BYTES; echo $((data + gsi + m + GIB)); }

size_choices() {
	local g need
	for g in 16 32 48; do
		need=$(need_bytes $((g * GIB)) "$2" "$1" "$F_SUPER")
		echo "  $g GiB: needs about $(gib $need) -> $([ "$F_FREE" -ge $need ] && echo fits || echo 'not enough')"
	done
}

PRIVACY="Privacy, plainly: iOS's data (photos, messages, Wi-Fi passwords, the keychain, app data, kept logs) is stored
unencrypted on the phone's flash. Anyone with root, an unlocked bootloader (which this port needs anyway) or EDL can
read it without any password; an iOS passcode does not encrypt it. Removing the DSU does not guarantee the data is
erased; a factory reset does. Android's own data stays encrypted as before."

confirm() {
	printf '\n%s\n' "$1"
	[ $YES = 1 ] && return 0
	local a; read -r -p "Type yes to go on (anything else stops here): " a || a=
	[ "$a" = yes ] || die "stopped; nothing was changed"
}

pkg_crc() { [ -f "$CRC" ] && awk '{print tolower($1); exit}' "$CRC" | sed 's/^crc32//'; }

show_package() {
	[ -f "$SYSTEM" ] && echo "  this package's system.apfs: $(gib "$(stat -f %z "$SYSTEM" 2> /dev/null || stat -c %s "$SYSTEM")"), CRC-32 $(pkg_crc || echo '(no system.apfs.crc32)')"
	[ -f "$JSON" ] && echo "  boot/dsu.json: $(python3 -c 'import json,sys; r=json.load(open(sys.argv[1])); print("installed %s, data area %s GiB, system.apfs CRC-32 %s, new volume pending: %s" % (r["installed"], r["data_gib"], r["system_apfs_crc32"], r.get("new_volume_pending")))' "$JSON")"
	true
}

do_status() {
	say "the phone"; facts; show_facts; show_package
	say "what it means"
	case $(state) in
	noroot) warn "No root in Android: installing the DSU, and the check before every keep-data boot, need root (Magisk)." ;;
	nodsu) warn "This Android has no DSU (dynamic partitions + gsi_tool): keep-data mode cannot work here; start.sh works as always." ;;
	running) warn "Android is running a DSU right now: restart the phone into its normal Android first." ;;
	none)
		local size gsi
		size=$( [ -f "$SYSTEM" ] && (stat -f %z "$SYSTEM" 2> /dev/null || stat -c %s "$SYSTEM") || echo 2600000000)
		gsi=$PAD_BYTES; [ "$size" -gt $PAD_BYTES ] && gsi=$(( (size + GIB - 1) / GIB * GIB ))
		echo "No DSU installed. ./dsu.sh install can install one; the free space each data area size needs:"
		size_choices "$size" "$gsi" ;;
	ready)
		echo "Installed, and off for Android's own boots. ./start.sh --keep-data boots iOS with it."
		if [ $IMG_DATA -ge $MIN_DATA_BYTES ]; then echo "iOS's data is kept in its data area: $(gib $IMG_DATA)"
		else echo "The system image only (a data area under 12 GiB, which the loader does not use): iOS's data still in RAM."; fi ;;
	enabled) warn "Installed, but set to start at Android's next boot. ./start.sh --keep-data turns that off first; by hand: adb shell su -c \"gsi_tool disable\". Do not restart into Android before that." ;;
	stale) warn "gsid lists a DSU but its image files are gone (Android's data wiped?): ./dsu.sh remove, then install again." ;;
	*) warn "A DSU install that did not finish (or one that is not this package's): ./dsu.sh remove cleans it up; if it is another DSU of yours, think first." ;;
	esac
}

do_install() {
	[ -f "$SYSTEM" ] || die "the system image is missing: $SYSTEM"
	local size gsi ud need sha psha st i log rc g t0
	size=$(stat -f %z "$SYSTEM" 2> /dev/null || stat -c %s "$SYSTEM")
	gsi=$PAD_BYTES; [ "$size" -gt $PAD_BYTES ] && gsi=$(( (size + GIB - 1) / GIB * GIB ))
	say "the phone"; facts; show_facts
	case $(state) in
	noroot) die "no root (su) in Android: installing the DSU needs root (Magisk; allow Shell when the phone asks)" ;;
	nodsu) die "this Android has no DSU (dynamic partitions + /system/bin/gsi_tool): it cannot be installed here" ;;
	running) die "Android is running a DSU right now: restart the phone into its normal Android first" ;;
	none) ;;
	*) die "there is a DSU on the phone already ($ST_LINES). ./dsu.sh status tells more; to install again, ./dsu.sh remove first (iOS's data goes with it)" ;;
	esac
	[ $F_BUSY = 0 ] || die "a gsi_tool is running on the phone (another install?): wait for it to end"
	[ "$F_FREE" -ge 0 ] || die "could not read /data's free space"
	if [ $SYSTEM_ONLY = 1 ]; then ud=$SYSTEM_ONLY_BYTES; else
		g=$DATA_GIB
		if [ "$g" = 0 ]; then
			say "the size of iOS's data area"; size_choices "$size" "$gsi"
			if [ $YES = 1 ]; then g=16; echo "  16 GiB (--data-gib chooses another)"; else
				read -r -p "Type 16, 32 or 48 (Enter alone = 16): " g || g=; g=${g:-16}
				case "$g" in 16|32|48) ;; *) die "not one of the choices: $g" ;; esac
			fi
		fi
		ud=$((g * GIB))
	fi
	need=$(need_bytes $ud $gsi "$size" "$F_SUPER")
	echo "  system_gsi $(gib $gsi) (system.apfs $(gib "$size") + zeros), userdata_gsi $(gib $ud); needs about $(gib "$need")"
	[ "$F_FREE" -ge "$need" ] || die "not enough free space in /data: about $(gib "$need") needed, $(gib "$F_FREE") there"
	if [ $SYSTEM_ONLY = 1 ]; then
		confirm "About to install: the system image only (Apple's files, nothing personal), as Android's Dynamic System (DSU) files in /data. No partition is changed, nothing of Android's moves. iOS's data stays in RAM."
	else
		confirm "About to install: the system image and a $((ud / GIB)) GiB data area for iOS, as Android's Dynamic System (DSU) files in /data. No partition is changed, nothing of Android's moves.

$PRIVACY"
	fi

	t0=$(date +%s)
	say "system.apfs's SHA-256 on this computer"
	sha=$( { if command -v sha256sum > /dev/null; then sha256sum "$SYSTEM"; else shasum -a 256 "$SYSTEM"; fi; } | awk '{print $1}'); echo "$sha"
	say "copying the system image to the phone ($(gib "$size"), a minute or two over USB)"
	su_ "rm -f $PHONE_COPY $PHONE_SCRIPT $PHONE_LOG" > /dev/null 2>&1 || true
	if ! tmo 1800 adb -s "$SERIAL" push "$SYSTEM" "$PHONE_COPY"; then su_ "rm -f $PHONE_COPY" || true; die "the copy to the phone failed: nothing installed"; fi
	say "checking the copy on the phone"
	psha=$(sh_ "sha256sum $PHONE_COPY" 600 | awk '{print tolower($1)}'); echo "$psha"
	if [ "$psha" != "$sha" ]; then su_ "rm -f $PHONE_COPY" || true; die "the copy on the phone differs from this computer's (a USB error?): deleted, nothing installed"; fi
	if [ "$gsi" != "$size" ]; then
		# (zeros after the APFS container: the loader reads only the container's own length)
		sh_ "truncate -s $gsi $PHONE_COPY" > /dev/null
		[ "$(sh_ "stat -c %s $PHONE_COPY")" = "$gsi" ] || { su_ "rm -f $PHONE_COPY" || true; die "the copy could not be padded to $gsi bytes: deleted, nothing installed"; }
	fi

	say "installing (gsi_tool, as root on the phone, a few minutes)"
	# On the phone, detached from adb (nohup): a cable that goes meanwhile cannot leave the install half done, or one that
	# Android would boot at its next start -- gsi_tool install always ends by enabling the image for one boot, so it is
	# disabled AT ONCE in the same script. The image goes to gsid through a pipe of the root shell: SELinux lets gsid read
	# that, not a file of /data/local/tmp. A failed install is cancelled and wiped there too (the phone had no DSU before).
	local body; body=$(mktemp)
	cat > "$body" <<EOF
#!/system/bin/sh
# dsu.sh install, on the phone as root; detaches itself first
if [ "\$1" != child ]; then nohup sh $PHONE_SCRIPT child > /dev/null 2>&1 & exit 0; fi
{
  id -u
  cat $PHONE_COPY | gsi_tool install --gsi-size $gsi --userdata-size $ud --no-reboot
  rc=\$?
  echo INSTALL=\$rc
  gsi_tool disable
  echo DISABLE=\$?
  rm -f $PHONE_COPY
  if [ \$rc -ne 0 ]; then
    gsi_tool cancel
    echo CANCEL=\$?
    gsi_tool wipe
    echo WIPE=\$?
  fi
  gsi_tool status
  echo DONE
} > $PHONE_LOG 2>&1
EOF
	tmo 60 adb -s "$SERIAL" push "$body" "$PHONE_SCRIPT" > /dev/null; rm -f "$body"
	su_ "sh $PHONE_SCRIPT" 60 > /dev/null
	log=
	for i in $(seq 120); do
		sleep 10
		log=$(su_ "cat $PHONE_LOG 2>/dev/null; true" 30 2> /dev/null) || { warn "  (the phone did not answer this time; the install goes on there)"; continue; }
		if printf '%s\n' "$log" | grep -qx DONE; then break; fi
		[ $((i % 3)) = 0 ] && echo "  [$((i * 10)) s] $(printf '%s\n' "$log" | grep . | tail -1)"
	done
	printf '%s\n' "$log" | grep -qx DONE || die "not finished after 20 minutes. The install goes on by itself on the phone; run ./dsu.sh status later. Do not restart the phone before it says disabled"
	printf '%s\n' "$log" | grep . | sed 's/^/  | /'
	rc=$(printf '%s\n' "$log" | sed -n 's/^INSTALL=\([0-9]*\)$/\1/p' | head -1)
	[ "${rc:-1}" = 0 ] || die "gsi_tool install failed (INSTALL=${rc:-?}, the phone's reason above): cancelled and wiped on the phone"
	facts
	if [ $ST_INSTALLED = 1 ] && [ $ST_ENABLED = 1 ]; then
		warn "the DSU is still set to start at Android's next boot: turning that off now (gsi_tool disable)"
		su_ 'gsi_tool disable' 60 > /dev/null; facts
	fi
	[ $ST_INSTALLED = 1 ] && [ $ST_DISABLED = 1 ] || die "after the install gsi_tool status is not installed + disabled ($ST_LINES). Do not restart the phone yet; run ./dsu.sh status, and ./dsu.sh remove if needed"

	python3 - "$JSON" "$([ $SYSTEM_ONLY = 1 ] && echo 0 || echo $((ud / GIB)))" "$SYSTEM_ONLY" "$gsi" "$ud" "$size" "$sha" "$(pkg_crc)" "$(( $(date +%s) - t0 ))" <<'EOF'
import json, sys, time
out, data_gib, system_only, gsi, ud, size, sha, crc, secs = sys.argv[1:]
r = {"installed": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "data_gib": int(data_gib),
     "system_only": system_only == "1", "system_gsi_bytes": int(gsi), "userdata_gsi_bytes": int(ud),
     "system_apfs_bytes": int(size), "system_apfs_sha256": sha, "system_apfs_crc32": crc or None, "seconds": int(secs),
     # (start.sh --keep-data: var_hfs_new=1 -- make the HFS Plus volume -- on the first keep-data boot only)
     "new_volume_pending": system_only != "1"}
open(out, "w").write(json.dumps(r, indent=2) + "\n")
EOF
	say "installed"
	echo "From now on ./start.sh --keep-data boots iOS with the system image read from the DSU, in seconds;"
	[ $SYSTEM_ONLY = 1 ] && echo "iOS's data stays in RAM (--system-only)." || echo "iOS's data is kept in the data area (the first keep-data boot makes an empty volume there)."
	echo "./start.sh without --keep-data still boots from RAM and does not touch the DSU."
	echo "Do not use Android's Developer options > DSU Loader / Dynamic System, nor the buttons of a Dynamic System notification: they delete this DSU (iOS's data with it) or make Android boot it."
}

do_remove() {
	say "the phone"; facts; show_facts
	case $(state) in
	noroot) die "no root (su) in Android: removing the DSU needs root" ;;
	nodsu) die "this Android has no DSU (gsi_tool), so there is nothing to remove" ;;
	running) die "Android is running a DSU right now: restart the phone into its normal Android first" ;;
	none) echo "There is no DSU on the phone: nothing to remove."; su_ "rm -f $PHONE_COPY $PHONE_SCRIPT $PHONE_LOG" > /dev/null 2>&1 || true; rm -f "$JSON"; return ;;
	esac
	[ $F_BUSY = 0 ] || die "a gsi_tool is running on the phone (an install still going?): wait for it to end"
	confirm "Removing the phone's DSU: the system image and iOS's data area (photos, apps, settings...) go, for good. The blocks are only given back to Android and may stay readable until they are written again; a factory reset is the sure way to erase them."
	say "gsi_tool cancel + wipe"
	su_ 'gsi_tool cancel' 60 > /dev/null 2>&1 || true
	su_ 'gsi_tool wipe' 300 || true
	su_ "rm -f $PHONE_COPY $PHONE_SCRIPT $PHONE_LOG" > /dev/null 2>&1 || true
	facts; echo "  gsi_tool status: $ST_LINES"
	[ $ST_NORMAL = 1 ] || die "after the wipe gsi_tool status is not normal: run ./dsu.sh status"
	rm -f "$JSON"
	echo "Removed. ./start.sh boots from RAM as always."
}

do_reset_data() {
	say "the phone"; facts; show_facts
	case $(state) in
	noroot) die "no root (su) in Android: this needs root" ;;
	running) die "Android is running a DSU right now: restart the phone into its normal Android first" ;;
	ready|enabled) ;;
	*) die "there is no installed DSU on the phone: nothing to empty" ;;
	esac
	[ $IMG_DATA -ge $MIN_DATA_BYTES ] || { echo "This DSU has no data area (the system image only): nothing to empty."; return; }
	confirm "Emptying iOS's data: the next ./start.sh --keep-data makes a new, empty volume on the data area; photos, apps and settings are gone. This is not an erase: the old contents stay on those blocks until the new volume writes over them."
	say "gsi_tool wipe-data"
	su_ 'gsi_tool wipe-data' 300 || true
	# (the loader claims the emptied area again at the next keep-data boot; the volume is then made once more)
	[ -f "$JSON" ] && python3 -c 'import json,sys; p=sys.argv[1]; r=json.load(open(p)); r["new_volume_pending"]=True; open(p,"w").write(json.dumps(r, indent=2)+"\n")' "$JSON"
	echo "(kit 1.9's loader does not know dsu_newfs: there the old volume may simply be found again -- ./dsu.sh remove + install is the sure way to start over)"
	echo "Done: the mark at the start of the data area is gone. At the next ./start.sh --keep-data the loader takes it as a new data area, and iOS makes a new volume there."
}

say "finding the phone"
select_phone
case "$CMD" in
status) do_status ;;
install) do_install ;;
remove) do_remove ;;
reset-data) do_reset_data ;;
esac
