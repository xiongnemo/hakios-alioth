#!/bin/bash
# iOS 16 on the Redmi K40 / POCO F3 / Mi 11X (alioth): boot from RAM, as start.ps1 does on Windows -- for macOS and Linux.
# Nothing is flashed or erased; a reboot brings Android back.
#
# usage: start.sh [--serial S] [--back wide|ultra|macro] [--touch-exit] [--no-baseband] [--args "k=v ..."]
#                 [--keep-data [--keep-logs] [--new-volume]]   |   --update-dsu   |   --push-apps
#   --keep-data: the system image read from the phone's DSU (dsu.sh install) and /private/var on its data area
#     (start.ps1 -Persist). Checked in Android, then by the loader (CRC-32 against boot/system.apfs.crc32); if
#     anything does not match, a RAM boot as without it -- the kept data untouched. logsave=0 unless --keep-logs
#     (kept logs would be stored unencrypted). The HFS Plus volume is made (var_hfs_new=1) on the first keep-data
#     boot after an install or reset-data only (boot/dsu.json), or with --new-volume.
#   --update-dsu: no iOS boot -- this package's system.apfs written into the phone's DSU by the loader (oem dsu write:
#     system_gsi's own place only; iOS's data area is not touched), read back and CRC-checked, then back to Android
#     (start.ps1 -UpdateDsu). For a new package with the data kept; a loader without oem dsu write says so
#   --push-apps: no boot -- apps/ sent again to the iOS that is running, with the last start's token
#     (boot/session-token.txt): for a phone that joined Wi-Fi after start.sh stopped waiting
#   --args: boot-args for this boot only, added to the payload's line (one given there with the same key is replaced)
#   boot/settings.txt: the package's settings (assemble asked for them; settings.bat / 设置.bat opens the file on
#     Windows), KEY=VALUE each, put on the line at every start the same way; --args comes after them.
#   needs adb and fastboot on PATH (Android's platform tools; macOS: brew install android-platform-tools) and python3.
#   The phone in Android, connected by a USB cable (fastboot does not go over Wi-Fi).
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BOOT=$ROOT/boot
SERIAL= BACK=wide TOUCH_EXIT=0 NO_BASEBAND=0 EXTRA= KEEP=0 KEEP_LOGS=0 NEW_VOLUME=0 UPDATE_DSU=0 PUSH_ONLY=0
while [ $# -gt 0 ]; do
	case "$1" in
	--serial) SERIAL=$2; shift ;;
	--back) BACK=$2; shift ;;
	--touch-exit) TOUCH_EXIT=1 ;;
	--no-baseband) NO_BASEBAND=1 ;;
	--args) EXTRA="$EXTRA $2"; shift ;;
	--keep-data) KEEP=1 ;;
	--keep-logs) KEEP_LOGS=1 ;;
	--new-volume) NEW_VOLUME=1 ;;
	--update-dsu) UPDATE_DSU=1; KEEP=1 ;;
	--push-apps) PUSH_ONLY=1 ;;
	*) echo "start.sh: unknown argument $1" >&2; exit 2 ;;
	esac
	shift
done
case "$BACK" in wide|ultra|macro) ;; *) echo "start.sh: --back is wide, ultra or macro" >&2; exit 2 ;; esac
say() { printf '\n== %s\n' "$*"; }
die() { echo "start.sh: $*" >&2; exit 1; }
for t in adb fastboot python3; do command -v $t > /dev/null || die "$t is not installed"; done
# (a timeout for the commands that wait for a device forever; macOS has no timeout(1) without coreutils)
tmo() { local s=$1; shift; python3 -c 'import subprocess,sys
try: sys.exit(subprocess.run(sys.argv[2:], timeout=int(sys.argv[1])).returncode)
except subprocess.TimeoutExpired: sys.exit(124)' "$s" "$@"; }
FB() { tmo "$1" fastboot -s "$FBSERIAL" "${@:2}"; }

push_apps() {
say "installing the apps of apps/ (leave this open)"
# start.ps1's Send-Apps: the phone's ipainstall -d on port 48620, found on this computer's /24, takes apps_token
python3 - "$ROOT/apps" "$TOKEN" <<'EOF'
import ipaddress, os, socket, sys, time
from concurrent.futures import ThreadPoolExecutor
apps, token = sys.argv[1:]
PORT = 48620
ipas = sorted((os.path.join(apps, f) for f in os.listdir(apps) if f.endswith('.ipa')), key=os.path.getsize)
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
try:
    s.connect(('192.0.2.1', 9)); me = s.getsockname()[0]
except OSError:
    sys.exit('no local network address: apps/ not installed this time')
finally:
    s.close()
net = ipaddress.ip_network(me + '/24', strict=False)
hosts = [str(h) for h in net.hosts() if str(h) != me]
print('%d IPA: %s (pushed from %s once iOS is up)' % (len(ipas), ', '.join(map(os.path.basename, ipas)), me))
def probe(h):
    try:
        c = socket.create_connection((h, PORT), timeout=1.5)
        c.settimeout(3)
        f = c.makefile('rb')
        if f.readline().decode(errors='replace').strip() == 'hakios-apps 1':
            return c, f
        c.close()
    except OSError:
        pass
    return None
print('waiting for the phone to start and join Wi-Fi...')
phone, deadline = None, time.time() + 1800
while not phone and time.time() < deadline:
    with ThreadPoolExecutor(64) as ex:
        for r in ex.map(probe, hosts):
            if r and not phone: phone = r
            elif r: r[0].close()
    if not phone: time.sleep(10)
if not phone:
    sys.exit('the phone was not found on this network in 30 minutes: apps/ not installed (once it is on Wi-Fi: ./start.sh --push-apps)')
c, f = phone
print('the phone: %s' % c.getpeername()[0])
c.settimeout(300)
send = lambda t: c.sendall((t + '\n').encode())
done = 0
send('TOKEN ' + token)
if f.readline().decode().strip() != 'OK':
    sys.exit('the phone refused this boot\'s token')
for p in ipas:
    n = os.path.getsize(p)
    print('  %s (%.1f MB)...' % (os.path.basename(p), n / 1048576))
    send('FILE %d %s' % (n, os.path.basename(p)))
    with open(p, 'rb') as src:
        c.sendfile(src)
    while True:
        line = f.readline().decode(errors='replace').rstrip('\n')
        if not line or line.startswith('DONE '): break
        print('    ' + line.lstrip('| '))
    if line == 'DONE 1': done += 1; print('    installed')
    else: print('    not installed (see the phone\'s reason above)')
send('END')
c.close()
print('%d of %d IPA installed (on the home screen\'s last page)' % (done, len(ipas)))
EOF
}
if [ $PUSH_ONLY = 1 ]; then
	TOKEN=$(cat "$BOOT/session-token.txt" 2> /dev/null || true)
	[ -n "$TOKEN" ] || die "no boot/session-token.txt: --push-apps is for an iOS started by this start.sh"
	ls "$ROOT"/apps/*.ipa > /dev/null 2>&1 || die "no .ipa in apps/"
	push_apps
	exit
fi
IMAGE=$BOOT/alioth-boot.img PAYLOAD=$BOOT/run-payload.bin SYSTEM=$BOOT/system.apfs
say "the boot files"
for f in "$IMAGE" "$PAYLOAD" "$SYSTEM"; do [ -f "$f" ] || die "missing: $f"; done
echo "$(basename "$IMAGE"), $(basename "$PAYLOAD"), $(basename "$SYSTEM")"

say "the phone"
if [ -z "$SERIAL" ]; then
	cands=()
	for s in $(tmo 30 adb devices | awk '$2 == "device" {print $1}'); do
		case "$s" in emulator-*|127.0.0.1:*|localhost:*) continue ;; esac
		d=$(tmo 10 adb -s "$s" shell getprop ro.product.device 2> /dev/null | tr -d '\r' || true)
		# alioth, or aliothin (Xiaomi Mi 11X, the same phone)
		[[ "$d" =~ ^alioth(in)?$ ]] && cands+=("$s")
	done
	# (one phone on USB and on wireless adb at once: adb-<serial>-xxxx._adb-tls-connect._tcp beside <serial> -- the USB one)
	if [ ${#cands[@]} -gt 1 ]; then
		usb=()
		for s in "${cands[@]}"; do case "$s" in *._adb-tls-connect.*|*:[0-9]*) ;; *) usb+=("$s") ;; esac; done
		[ ${#usb[@]} -eq 1 ] && for s in "${cands[@]}"; do case "$s" in "adb-${usb[0]}-"*|"${usb[0]}") ;; *) usb=(); break ;; esac; done
		[ ${#usb[@]} -eq 1 ] && cands=("${usb[0]}")
	fi
	[ ${#cands[@]} -eq 1 ] || die "expected exactly one alioth (K40 / POCO F3 / Mi 11X) on adb, found ${#cands[@]}; --serial chooses one"
	SERIAL=${cands[0]}
fi
echo "serial: $SERIAL"
case "$SERIAL" in *._adb-tls-connect.*|*:[0-9]*) echo "note: this is a wireless adb connection; fastboot needs the USB cable plugged in" ;; esac
ok=0
for i in $(seq 90); do
	[ "$(tmo 10 adb -s "$SERIAL" shell getprop sys.boot_completed 2> /dev/null | tr -d '\r')" = 1 ] && { ok=1; break; }
	sleep 1
done
[ $ok = 1 ] || die "Android has not finished starting: run this again from Android's home screen"
[ -z "$(tmo 10 fastboot devices)" ] || die "another fastboot device is connected: disconnect it first"

# --keep-data, in Android: root; gsi_tool status installed + disabled (enabled: turned off first); both image files
# there; the package's CRC-32 to check the loader's read against. Anything wrong: a RAM boot, said why.
USE_DSU=0 DSU_DATA=0 VOLUME=none SYSLEN=$(stat -f %z "$SYSTEM" 2> /dev/null || stat -c %s "$SYSTEM")
if [ $KEEP = 1 ]; then
	say "the DSU (keep-data)"
	VOLUME=strip
	why=
	su_() { tmo "${2:-30}" adb -s "$SERIAL" shell "su -c '$1'" | tr -d '\r'; }
	CRC_FILE=$SYSTEM.crc32
	EXPECT_CRC=$( [ -f "$CRC_FILE" ] && awk -v n="$SYSLEN" '{ if ($2 == "" || $2 == n) print tolower($1) }' "$CRC_FILE" || true)
	if [ -z "$EXPECT_CRC" ]; then why="no boot/system.apfs.crc32 for this system.apfs (assemble again)"
	elif [ "$(su_ 'id -u' 2> /dev/null)" != 0 ]; then why="no root (su) in Android: allow Shell in Magisk"
	else
		st=$(su_ 'gsi_tool status' 60 2>&1 || true)
		if printf '%s\n' "$st" | grep -qx running; then why="Android is running a DSU"
		elif ! printf '%s\n' "$st" | grep -qx installed; then why="no DSU installed (./dsu.sh install)"
		else
			if printf '%s\n' "$st" | grep -qx enabled; then
				echo "the DSU was set to start at Android's next boot: turning that off first (gsi_tool disable)"
				su_ 'gsi_tool disable' 60 > /dev/null || true
				st=$(su_ 'gsi_tool status' 60 2>&1 || true)
			fi
			sys_b=0 data_b=0
			while read -r n f; do
				case "$f" in */system_gsi.img*) sys_b=$((sys_b + n)) ;; */userdata_gsi.img*) data_b=$((data_b + n)) ;; esac
			done < <(su_ 'find /data/gsi/dsu -name "*_gsi.img*" -type f -exec stat -c "%s %n" {} + 2>/dev/null; true' 60 || true)
			if ! printf '%s\n' "$st" | grep -qx disabled; then why="gsi_tool status is not installed + disabled"
			elif [ $sys_b = 0 ] || [ $data_b = 0 ]; then why="gsid lists a DSU but its image files are gone: ./dsu.sh remove, then install"
			elif [ $sys_b -lt $SYSLEN ]; then why="the DSU's system image is smaller than this package's: not installed from it"
			else
				USE_DSU=1
				[ $data_b -ge $((12 << 30)) ] && DSU_DATA=1
				echo "installed and off for Android; system_gsi $((sys_b >> 20)) MB, userdata_gsi $((data_b >> 20)) MB; expecting CRC-32 $EXPECT_CRC"
			fi
		fi
	fi
	[ -z "$why" ] || echo "keep-data not used: $why -- a RAM boot instead; iOS's data is not kept this time (what is on the phone is untouched)"
fi

say "to the bootloader"
tmo 30 adb -s "$SERIAL" reboot bootloader || true
FBSERIAL=
for i in $(seq 30); do
	fbs=$(tmo 10 fastboot devices 2> /dev/null | awk '$2 == "fastboot" {print $1}' || true)
	[ "$(echo "$fbs" | grep -c .)" -gt 1 ] && die "more than one fastboot device"
	[ -n "$fbs" ] && { FBSERIAL=$fbs; break; }
	sleep 1
done
[ -n "$FBSERIAL" ] || die "$SERIAL did not reach the bootloader (is the USB cable in?)"

say "the loader (RAM only)"
FB 60 boot "$IMAGE" > /dev/null
# the loader's USB serial is the phone's own (an older loader's is "xnuloader"): either, as long as it says product: xnuloader
BLSERIAL=$FBSERIAL up=0
for i in $(seq 40); do
	for c in "$BLSERIAL" xnuloader; do
		FBSERIAL=$c
		FB 10 getvar product 2>&1 | grep -q 'product: *xnuloader' && { up=1; break 2; }
	done
	sleep 1
done
[ $up = 1 ] || die "the loader did not come up (still in the bootloader?)"
echo "the loader is up"

if [ $UPDATE_DSU = 1 ]; then
	[ $USE_DSU = 1 ] || { FB 30 reboot > /dev/null 2>&1 || true; die "no DSU to update (the reason above): nothing written; the phone goes back to Android"; }
	say "this package's system image into the phone's DSU (iOS's data area is not touched)"
	FB 30 oem ramdisk > /dev/null
	t0=$(date +%s)
	FB 1800 stage "$SYSTEM" > /dev/null
	echo "the system image is in the phone's memory ($(( $(date +%s) - t0 )) s); writing it into system_gsi"
	if ! r=$(FB 900 oem dsu write 2>&1); then
		printf '%s\n' "$r" | tail -3
		die "oem dsu write failed (a loader without it is too old; a write cut off leaves the DSU's system image incomplete: run --update-dsu again). iOS's data area was not touched"
	fi
	FB 120 oem dsu load "$(printf '%x' "$SYSLEN")" > /dev/null
	v=$(FB 300 oem verify 2>&1 || true)
	got=$(printf '%s\n' "$v" | sed -n 's/.*crc32 \([0-9a-fA-F]*\), *\([0-9]*\) bytes.*/\1 \2/p' | head -1)
	[ "$(echo "$got" | awk '{print tolower($1)}')" = "$EXPECT_CRC" ] && [ "$(echo "$got" | awk '{print $2}')" = "$SYSLEN" ] ||
	    die "read back from the DSU it does not match (${got:-no CRC}; expected $EXPECT_CRC $SYSLEN): run --update-dsu again"
	python3 - "$BOOT/dsu.json" "$EXPECT_CRC" "$SYSLEN" <<'PY'
import json, sys, time
p, crc, n = sys.argv[1:]
try: r = json.load(open(p))
except Exception: r = {}
r.update({"system_apfs_crc32": crc, "system_apfs_bytes": int(n), "system_apfs_sha256": None,
          "updated": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())})
open(p, "w").write(json.dumps(r, indent=2) + "\n")
PY
	echo "the DSU's system image is updated and checked (CRC-32 $EXPECT_CRC, $(( $(date +%s) - t0 )) s). Back to Android; from now on ./start.sh --keep-data"
	FB 30 reboot > /dev/null 2>&1 || true
	exit 0
fi

if [ $USE_DSU = 1 ]; then
	# the loader reads system.apfs's length from the DSU's system_gsi (oem dsu load, hex), oem verify gives its CRC-32;
	# any step wrong: the RAM boot below, without the data volume's arguments
	say "the system image from the DSU (not over USB)"
	t0=$(date +%s)
	got= why=
	if ! r=$(FB 60 oem dsu 2>&1); then why="oem dsu: $(printf '%s\n' "$r" | grep -E 'FAILED|bootloader' | tail -1)"
	elif ! r=$(FB 120 oem dsu load "$(printf '%x' "$SYSLEN")" 2>&1); then why="oem dsu load: $(printf '%s\n' "$r" | grep -E 'FAILED|bootloader' | tail -1)"
	else
		v=$(FB 300 oem verify 2>&1 || true)
		got=$(printf '%s\n' "$v" | sed -n 's/.*crc32 \([0-9a-fA-F]*\), *\([0-9]*\) bytes.*/\1 \2/p' | head -1)
		if [ -n "$got" ]; then
			[ "$(echo "$got" | awk '{print tolower($1)}')" = "$EXPECT_CRC" ] && [ "$(echo "$got" | awk '{print $2}')" = "$SYSLEN" ] ||
			    why="the DSU's system image is not this package's (CRC-32 and length $got, expected $EXPECT_CRC $SYSLEN): a new package? ./dsu.sh remove + install"
			[ -n "$why" ] || echo "read from the DSU and checked by the loader (CRC-32 $EXPECT_CRC), $(( $(date +%s) - t0 )) s"
		elif printf '%s\n' "$v" | grep -q 'no download yet'; then
			# kit 1.9's loader: oem verify does not cover a DSU load (5e15023b, after 1.9). Checked here instead:
			# boot/dsu.json -- what dsu.sh installed, its SHA-256 compared on the phone -- against this package's file
			if [ -f "$BOOT/dsu.json" ] && python3 -c 'import json,sys; r=json.load(open(sys.argv[1])); sys.exit(0 if str(r.get("system_apfs_crc32")).lower() == sys.argv[2] and r.get("system_apfs_bytes") == int(sys.argv[3]) else 1)' "$BOOT/dsu.json" "$EXPECT_CRC" "$SYSLEN"; then
				echo "read from the DSU, $(( $(date +%s) - t0 )) s (this loader cannot CRC a DSU read: boot/dsu.json says the DSU holds this package's system.apfs, CRC-32 $EXPECT_CRC)"
			else
				why="this loader cannot check a DSU read and boot/dsu.json does not name this package's system.apfs"
			fi
		else
			why="oem verify: $(printf '%s\n' "$v" | grep -E 'FAILED|bootloader' | tail -1)"
		fi
	fi
	if [ -z "$why" ]; then
		[ $DSU_DATA = 1 ] && VOLUME=data
	else
		echo "the DSU was not used ($why) -- a RAM boot over USB instead; iOS's data is not kept this time"
		USE_DSU=0
	fi
fi
if [ $USE_DSU = 0 ]; then
	say "the system image (keep the cable in)"
	FB 30 oem ramdisk > /dev/null
	t0=$(date +%s)
	FB 1800 stage "$SYSTEM" > /dev/null
	echo "system image staged in $(( $(date +%s) - t0 )) s"
fi

say "the kernel"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
# (2026-12-07) a token for every boot, IPAs or not: fetch-phone-log.sh asks the phone for its console logs with it
TOKEN=$(python3 -c 'import secrets; print(secrets.token_hex(16))')
VOLNEW=0
if [ "$VOLUME" = data ]; then
	if [ $NEW_VOLUME = 1 ] || { [ -f "$BOOT/dsu.json" ] && python3 -c 'import json,sys; sys.exit(0 if json.load(open(sys.argv[1])).get("new_volume_pending") else 1)' "$BOOT/dsu.json"; }; then VOLNEW=1; fi
fi
# the payload's command line with the clock, the back camera, the apps' token (start.ps1's Update-XnuPayloadTime)
python3 - "$PAYLOAD" "$TMP/payload.bin" "$(date +%s)" "$BACK" "$TOKEN" "$TOUCH_EXIT" "$NO_BASEBAND" "$EXTRA" "$VOLUME" "$VOLNEW" "$KEEP_LOGS" "$BOOT/settings.txt" <<'EOF'
import re, struct, sys
src, out, epoch, back, token, touch_exit, no_bb, extra, volume, volnew, keep_logs, settings_path = sys.argv[1:]
# boot/settings.txt (start.ps1's Read-BootSettings): KEY=VALUE words, # comments; bad words and the keys this script
# sets itself left out, said why; the last of a key counts
settings = []
try:
    for raw in open(settings_path, encoding='utf-8-sig'):
        for w in raw.split('#', 1)[0].split():
            if not re.fullmatch(r'[A-Za-z0-9_.]+=[\x21-\x7e]*', w):
                print('boot/settings.txt: "%s" is not KEY=VALUE (letters, digits and signs, no spaces): left out' % w)
                continue
            if w.split('=')[0] in ('epoch', 'apps_url', 'apps_token'):
                print('boot/settings.txt: %s is set by this script: left out' % w.split('=')[0])
                continue
            settings = [s for s in settings if s.split('=')[0] != w.split('=')[0]] + [w]
except OSError:
    pass
if settings:
    print('settings (boot/settings.txt): ' + ' '.join(settings))
data = open(src, 'rb').read()
if data[:4] != b'XNUP' or struct.unpack_from('<I', data, 4)[0] != len(data) - 8:
    sys.exit('start.sh: invalid XNUP header')
body, off, found, ended = b'', 8, False, False
while off + 24 <= len(data):
    name = data[off:off + 16].rstrip(b'\0')
    length, reserved = struct.unpack_from('<II', data, off + 16)
    if not name:
        if length or off + 24 != len(data): sys.exit('start.sh: invalid XNUP terminator')
        body += b'\0' * 24; ended = True; break
    padded = length + (-length % 16)
    if off + 24 + padded > len(data): sys.exit('start.sh: truncated XNUP entry %r' % name)
    if name == b'cmdline':
        if found or not length or data[off + 23 + length] != 0: sys.exit('start.sh: invalid command line')
        found = True
        line = data[off + 24:off + 23 + length].decode()
        line = re.sub(r'(?<!\S)(epoch|cam_back|apps_url|apps_token)=\S+', '', line)
        if no_bb == '1':
            line = re.sub(r'(?<!\S)(dt_baseband|mdm_step|mdm_cc|mdm_msi|mdm_irq|mdm_pon_type|mdm_gen|mdm_idle|mdm_keep)=\S+', '', line)
        words = line.split() + ['epoch=' + epoch]
        if volume in ('strip', 'data'):
            # (start.ps1 -Persist: the line's own data volume arguments out; the DSU's in only when it was read and checked)
            words = [w for w in words if not re.match(r'(ufs|ufs_write|var_hfs\w*|dsu_newfs)=', w)]
            if volume == 'data':
                # dsu_newfs=1: a loader that has it (after kit 1.9) tells the kernel var_hfs_new=2 when it has just claimed a
                # new area; kit 1.9's loader has not, so var_hfs_new=1 on the first boot after an install (init makes a
                # volume only where there is none, never over a kept one)
                words += ['ufs=2', 'ufs_write=1', 'dsu_newfs=1'] + (['var_hfs_new=1'] if volnew == '1' else [])
                if keep_logs != '1':
                    words = [w for w in words if not w.startswith('logsave=')] + ['logsave=0']
        if back != 'wide': words.append('cam_back=' + back)
        if token: words.append('apps_token=' + token)
        if touch_exit == '1': words = [w for w in words if not w.startswith('touch_exit=')] + ['touch_exit=1']
        for e in settings + extra.split():
            words = [w for w in words if w.split('=')[0] != e.split('=')[0]] + [e]
        c = ' '.join(words).encode() + b'\0'
        if len(c) - 1 > 1022:
            sys.exit('start.sh: the kernel\'s line is %d bytes, more than 1022: take some settings out' % (len(c) - 1))
        body += data[off:off + 16] + struct.pack('<II', len(c), reserved) + c + b'\0' * (-len(c) % 16)
    else:
        body += data[off:off + 24 + padded]
    off += 24 + padded
if not (found and ended): sys.exit('start.sh: XNUP command line or terminator missing')
open(out, 'wb').write(struct.pack('<II', 0x50554E58, len(body)) + body)
EOF
echo "the clock set from this computer"
[ "$BACK" = wide ] || echo "the Camera app's back camera: $BACK"
[ -z "${EXTRA// /}" ] || echo "boot-args for this boot:$EXTRA"
if [ "$VOLUME" = data ]; then
	echo "keep-data: ufs=2 ufs_write=1$([ $VOLNEW = 1 ] && echo ' var_hfs_new=1 (the volume is made this boot)') -- /private/var on the DSU's data area"
	[ $KEEP_LOGS = 1 ] || echo "logsave=0: the console logs are not written to the data area (--keep-logs keeps them)"
fi
FB 300 stage "$TMP/payload.bin" > /dev/null

say "starting iOS"
FB 30 oem run > /dev/null
printf '%s\n' "$TOKEN" > "$BOOT/session-token.txt"     # (this boot's, for fetch-phone-log.sh; the next start replaces it)
echo "sent: wait for the home screen. A reboot of the phone brings Android back."
if [ "${VOLNEW:-0}" = 1 ] && [ -f "$BOOT/dsu.json" ]; then
	python3 -c 'import json,sys; p=sys.argv[1]; r=json.load(open(p)); r["new_volume_pending"]=False; open(p,"w").write(json.dumps(r, indent=2)+"\n")' "$BOOT/dsu.json"
	echo "(the next keep-data boots use this volume as it is; if this boot ends up without it -- iOS's data in RAM -- run with --new-volume once)"
fi

ls "$ROOT"/apps/*.ipa > /dev/null 2>&1 || exit 0
push_apps
