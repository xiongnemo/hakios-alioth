#!/bin/bash
# The DEBUG ir3_compiler (assertions on, NIR validated after every pass; mk-mesa.sh debug) over the functions KEYS
# names, JOBS at a time, for the Adreno 650: which of them a release build would compile past a failed assertion or
# an invalid NIR. One line each in OUT: rc <tab> LIBRARY <tab> FUNCTION <tab> seconds <tab> first message.
# usage: ir3-debug.sh KEYS OUT.tsv        KEYS: LIBRARY (below MC_CORPUS) <tab> FUNCTION, a line each
#        env TIMEOUT (300 s a function)
set -euo pipefail
. "$(dirname "$(readlink -f "$0")")/env.sh"
KEYS=${1:?usage: ir3-debug.sh KEYS OUT.tsv}
OUT=${2:?}
[ -x "$IR3_DEBUG" ] || { echo "ir3-debug.sh: no $IR3_DEBUG (mk-mesa.sh debug)"; exit 1; }
one() {   # LIBRARY FUNCTION
	local out rc=0 t0 msg
	out=$(mktemp)
	t0=$(date +%s)
	timeout "${TIMEOUT:-300}" "$IR3_DEBUG" -g 650 "$MC_CORPUS/$1" "$2" > "$out" 2>&1 || rc=$?
	msg=$(grep -a -m1 -E 'Assertion|invalid|error: [a-z]|Segmentation|Aborted' "$out" | grep -v 'error: shader:\|error: name:' | cut -c1-200 || true)
	[ -n "$msg" ] || [ "$rc" = 0 ] || msg=$(tail -1 "$out" | cut -c1-200)
	# (W10 P3.3) what the variant came to: instructions, registers (half, full), private-memory accesses (stp/ldp:
	# scratch and spills), loops -- the last variant the compiler printed
	st=$(awk '/; .* prog [0-9]+\/[0-9]+: [0-9]+ instr,/ { match($0, /[0-9]+ instr/); i = substr($0, RSTART, RLENGTH) }
		/; .* prog [0-9]+\/[0-9]+: .* half, .* full/ { match($0, /-?[0-9]+ half, -?[0-9]+ full/); h = substr($0, RSTART, RLENGTH) }
		/; .* prog [0-9]+\/[0-9]+: .* loops/ { match($0, /-?[0-9]+ loops/); l = substr($0, RSTART, RLENGTH) }
		/[^a-z](stp|ldp)\./ { p++ }
		END { if (i != "") printf "%s, %s, %d stp/ldp, %s", i, h, p, l }' "$out")
	printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$rc" "$1" "$2" "$(( $(date +%s) - t0 ))" "$msg" "$st"
	rm -f "$out"
}
export -f one
export IR3_DEBUG MC_CORPUS TIMEOUT
t0=$(date +%s)
: > "$OUT"
if [ -s "$KEYS" ]; then
	xargs -d '\n' -P "$JOBS" -I{} bash -c 'IFS=$'"'"'\t'"'"' read -r l f <<< "$1"; one "$l" "$f"' _ {} < "$KEYS" > "$OUT"
fi
echo "ir3-debug.sh: $(wc -l < "$OUT") functions in $(( $(date +%s) - t0 )) s: $(awk -F'\t' '$1 == 0' "$OUT" | wc -l) compiled," \
     "$(awk -F'\t' '$1 != 0' "$OUT" | wc -l) failed"
