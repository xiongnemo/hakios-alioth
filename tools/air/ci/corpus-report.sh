#!/bin/bash
# air2nir --report over every library of the corpus (MC_CORPUS/libs.txt), JOBS libraries at a time: one line a
# function -- "LIBRARY<tab>module=NAME<tab>container=...<tab>stage=...<tab>translate=ok|fail<tab>..." -- LIBRARY the
# path below MC_CORPUS (rootfs/System/Library/..., flutter/..., public/...). A library whose air2nir run died or ran
# out of time gets one line "LIBRARY<tab>module=-<tab>air2nir=rc N", so that a crash is not a smaller corpus.
# usage: corpus-report.sh AIR2NIR OUT.txt [LIBS (default MC_CORPUS/libs.txt)]
set -euo pipefail
. "$(dirname "$(readlink -f "$0")")/env.sh"
BIN=${1:?usage: corpus-report.sh AIR2NIR OUT.txt [LIBS]}
OUT=${2:?usage: corpus-report.sh AIR2NIR OUT.txt [LIBS]}
LIBS=${3:-$MC_CORPUS/libs.txt}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
one() {   # INDEX LIBRARY
	local key=${2#"$MC_CORPUS"/} rc=0
	timeout 600 "$BIN" --report "$2" > "$T/$1.out" 2>&1 || rc=$?
	awk -v k="$key" '{ print k "\t" $0 }' "$T/$1.out" > "$T/$1.txt"
	[ "$rc" = 0 ] || printf '%s\tmodule=-\tair2nir=rc %s\n' "$key" "$rc" >> "$T/$1.txt"
}
export -f one
export BIN T MC_CORPUS
t0=$(date +%s)
nl -ba -w1 -s$'\t' "$LIBS" | xargs -d '\n' -P "$JOBS" -I{} bash -c 'IFS=$'"'"'\t'"'"' read -r i l <<< "$1"; one "$i" "$l"' _ {}
n=$(wc -l < "$LIBS")
: > "$OUT"
for i in $(seq 1 "$n"); do cat "$T/$i.txt" >> "$OUT"; done
echo "corpus-report.sh: $(basename "$BIN") over $n libraries in $(( $(date +%s) - t0 )) s: $(grep -c 'translate=ok' "$OUT") translated," \
     "$(grep -c 'translate=fail' "$OUT") not, $(grep -c 'air2nir=rc' "$OUT") air2nir runs failed"
