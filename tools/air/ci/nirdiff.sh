#!/bin/bash
# The NIR (and --interface) of every function of the corpus from two air2nir builds -- the base revision's and this
# tree's -- compared shader by shader (nirdiff.py): a change must not alter one instruction of a function that
# translated before. A function only the tree translates is a gain; one only the base translates, or one whose NIR
# or interface differs, is named.
# usage: nirdiff.sh BASE_AIR2NIR TREE_AIR2NIR OUT.txt [LIBS]       (KEEP=DIR keeps the tree's NIR files there)
set -euo pipefail
. "$(dirname "$(readlink -f "$0")")/env.sh"
A=${1:?usage: nirdiff.sh BASE_AIR2NIR TREE_AIR2NIR OUT.txt [LIBS]}
Bn=${2:?}
OUT=${3:?}
LIBS=${4:-$MC_CORPUS/libs.txt}
D=$MC_WORK/nirdiff
rm -rf "$D"
mkdir -p "$D/a" "$D/b"
ran() { [ "$1" = 124 ] || [ "$1" -ge 128 ] && echo "$3: rc $1" >> "$2"; return 0; }
one() {   # INDEX LIBRARY
	local side bin
	for side in a b; do
		bin=$A; [ $side = b ] && bin=$Bn
		# (air2nir exits 1 when a function of the library does not translate: only a timeout or a signal is a failure)
		timeout 900 "$bin" "$2" > "$D/$side/$1.nir" 2> /dev/null || ran $? "$D/$side/$1.rc" NIR
		timeout 900 "$bin" --interface "$2" > "$D/$side/$1.iface" 2> /dev/null || ran $? "$D/$side/$1.rc" interface
	done
}
export -f one ran
export A Bn D
t0=$(date +%s)
nl -ba -w1 -s$'\t' "$LIBS" | tee "$D/libs.tsv" |
	xargs -d '\n' -P "$JOBS" -I{} bash -c 'IFS=$'"'"'\t'"'"' read -r i l <<< "$1"; one "$i" "$l"' _ {}
python3 -I "$MC_ROOT/tools/air/ci/nirdiff.py" "$D" "$MC_CORPUS" > "$OUT"
echo "nirdiff.sh: $(wc -l < "$LIBS") libraries in $(( $(date +%s) - t0 )) s: $(tail -1 "$OUT")"
if [ -n "${KEEP:-}" ]; then
	rm -rf "$KEEP"; mv "$D/b" "$KEEP"; cp "$D/libs.tsv" "$KEEP/"
fi
rm -rf "$D"
