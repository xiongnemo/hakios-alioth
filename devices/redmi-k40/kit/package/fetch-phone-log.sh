#!/bin/bash
# The phone's whole console log -- the kernel's and every program's, which logsave keeps on the phone (fetch-log.sh's
# log from the loader holds a run's first 256 KB and last 1 MB only): fetched over the network while iOS runs, the
# newest boots' into logs/phone-console-<time>.zip. fetch-phone-log.ps1 for macOS and Linux (2026-12-07, issue #5).
#
# Needs: a boot that kept its logs (./start.sh --keep-data --keep-logs: the phone keeps them on the kept data volume
# only); this computer on the phone's network (the same /24); boot/session-token.txt, which start.sh writes at every
# start (a phone restarted since has another: start it again). The logs hold your Wi-Fi's name and the like: look
# before you send them to anyone.
#
# usage: ./fetch-phone-log.sh [--boots N] [--phone IP]     (N: the newest N boots, default 2; IP: no search)
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BOOTS=2 PHONE=
while [ $# -gt 0 ]; do
	case "$1" in
	--boots) BOOTS=$2; shift ;;
	--phone) PHONE=$2; shift ;;
	*) echo "fetch-phone-log.sh: unknown argument $1" >&2; exit 2 ;;
	esac
	shift
done
[ -f "$ROOT/boot/session-token.txt" ] || { echo "fetch-phone-log.sh: no boot/session-token.txt: start iOS with ./start.sh first" >&2; exit 1; }
command -v python3 > /dev/null || { echo "fetch-phone-log.sh: python3 is not installed" >&2; exit 1; }
mkdir -p "$ROOT/logs"
exec python3 - "$(head -1 "$ROOT/boot/session-token.txt" | tr -d '\r\n ')" "$BOOTS" "$PHONE" "$ROOT/logs" <<'EOF'
import ipaddress, os, socket, sys, time
from concurrent.futures import ThreadPoolExecutor
token, boots, phone, out_dir = sys.argv[1:]
PORT = 48620

def banner(h):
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

if phone:
    hosts = [phone]
else:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(('192.0.2.1', 9)); me = s.getsockname()[0]      # (no packet is sent: the route's own address)
    except OSError:
        sys.exit('no local network address (--phone IP gives the phone\'s)')
    finally:
        s.close()
    hosts = [str(h) for h in ipaddress.ip_network(me + '/24', strict=False).hosts() if str(h) != me]
    print('looking for the phone in %s ...' % ipaddress.ip_network(me + '/24', strict=False))
found = None
with ThreadPoolExecutor(64) as ex:
    for r in ex.map(banner, hosts):
        if r and not found: found = r
        elif r: r[0].close()
if not found:
    sys.exit('the phone was not found on this network: is iOS up and on Wi-Fi, on this computer\'s network?')
c, f = found
print('the phone: %s' % c.getpeername()[0])
c.settimeout(600)
send = lambda t: c.sendall((t + '\n').encode())
send('TOKEN ' + token)
if f.readline().decode().strip() != 'OK':
    sys.exit('the phone refused the token: restarted since? start it again with ./start.sh, then fetch')
send('LOGS %d' % int(boots))
size = -1
while True:
    line = f.readline().decode(errors='replace').rstrip('\n')
    if not line or line.startswith('DONE '): break
    if line.startswith('ZIP '): size = int(line[4:]); break
    print('  ' + line.lstrip('| '))
if size < 0:
    sys.exit('no logs to fetch (the phone\'s reason above)')
target = os.path.join(out_dir, time.strftime('phone-console-%Y%m%d-%H%M%S.zip'))
left = size
with open(target + '.part', 'wb') as o:
    while left > 0:
        b = f.read(min(65536, left))
        if not b: sys.exit('the connection broke off')
        o.write(b); left -= len(b)
os.replace(target + '.part', target)
send('END')
c.close()
print('fetched: %s (%.1f MB). It may hold your Wi-Fi\'s name and the like: look before you send it to anyone.' % (target, size / 1048576))
EOF
