#!/bin/bash
# The kernel's log of the run that just ended, from the loader (fetch-log.ps1's way, for macOS and Linux).
# Boot with ./start.sh --touch-exit; to end iOS, hold five fingers on the screen: the phone goes back to the
# loader (fastboot "xnuloader"). Then: ./fetch-log.sh [OUT]   (default: run-<time>.log beside this script)
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
OUT=${1:-$ROOT/run-$(date +%Y%m%d-%H%M%S).log}
devs=$(fastboot devices | awk '$2 == "fastboot" {print $1}')
[ "$(echo "$devs" | grep -c .)" = 1 ] ||
	{ echo "fetch-log.sh: expected one fastboot device (the loader), found: ${devs:-none}. Hold five fingers on iOS's screen (booted with --touch-exit) to go back to the loader." >&2; exit 1; }
fastboot -s "$devs" oem log
fastboot -s "$devs" get_staged "$OUT"
echo "the log: $OUT ($(wc -c < "$OUT") bytes)"
