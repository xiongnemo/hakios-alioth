#!/bin/bash
# (2026-12-22, issue #17) The reader against modules as LLVM wrote them before 3.6/3.7, as an older Apple metal
# compiler still does: each fixture below assembled by llvm-as, rewritten by tools/air/oldmeta.py, and both
# translated by air2nir -- the two translations must be the same, and the rewritten module must hold the old records
# and none of the new ones (else it proves nothing). LLVM reads the rewritten module too (llvm-dis), as a check on the
# rewriting itself.
#   metadata (METADATA_OLD_NODE, STRING_OLD): six fixtures
#   GEP_OLD, INBOUNDS_GEP_OLD, STORE_OLD, LOAD without its type: tools/air/oldinst.ll, its pointers made typed
#   (--typed 1,2) as LLVM 3.5's were -- which alone must not change the translation either
#   bash tools/air/oldmeta.sh        env: AIR2NIR (default build/mesa-host/build/src/compiler/air/air2nir), LLVM_BIN
set -u
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
AIR2NIR=${AIR2NIR:-$ROOT/build/mesa-host/build/src/compiler/air/air2nir}
LLVM_BIN=${LLVM_BIN:-$(dirname "$(command -v /usr/lib/llvm-20/bin/llvm-as /usr/lib/llvm-19/bin/llvm-as llvm-as 2>/dev/null | head -1)")}
[ -x "$AIR2NIR" ] || { echo "oldmeta.sh: no $AIR2NIR"; exit 2; }
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
bad=0 n=0

# check LL FN OLD NEW [oldmeta.py options]: OLD and NEW are patterns of llvm-bcanalyzer's record names that the
# rewritten module must (OLD) and must not (NEW) hold
check() {
	local ll=$1 fn=$2 old=$3 new=$4; shift 4
	n=$((n + 1))
	"$LLVM_BIN/llvm-as" -o "$WORK/new.bc" "$ROOT/tools/air/$ll" || { echo "FAIL $ll: llvm-as"; bad=1; return; }
	python3 "$ROOT/tools/air/oldmeta.py" "$@" "$WORK/new.bc" "$WORK/old.bc" || { echo "FAIL $ll: oldmeta.py"; bad=1; return; }
	"$LLVM_BIN/llvm-bcanalyzer" -dump "$WORK/old.bc" > "$WORK/an.txt" 2>&1
	local olds news
	olds=$(grep -cE "<($old)\b" "$WORK/an.txt")
	news=$(grep -cE "<($new)\b" "$WORK/an.txt")
	if [ "$olds" = 0 ] || [ "$news" != 0 ]; then
		echo "FAIL $ll${*:+ $*}: the rewritten module holds $olds old records and $news new ones"; bad=1; return
	fi
	"$LLVM_BIN/llvm-dis" -o /dev/null "$WORK/old.bc" 2> "$WORK/dis.txt" || { echo "FAIL $ll${*:+ $*}: LLVM does not read the rewritten module: $(head -1 "$WORK/dis.txt")"; bad=1; return; }
	"$AIR2NIR" "$WORK/new.bc" $fn > "$WORK/a.txt" 2>&1; local ra=$?
	"$AIR2NIR" "$WORK/old.bc" $fn > "$WORK/b.txt" 2>&1; local rb=$?
	if [ $ra != $rb ] || ! cmp -s "$WORK/a.txt" "$WORK/b.txt"; then
		echo "FAIL $ll${*:+ $*}: the translations differ (rc $ra / $rb):"; diff "$WORK/a.txt" "$WORK/b.txt" | head -6; bad=1; return
	fi
	echo "ok   $ll${*:+ $*}: $olds old records, the same translation (rc $ra)"
}

for spec in stencil_view.ll:sv const_table.ll:ct local_arrays.ll:la vfmt_vf.ll:vfmt_float2 vfmt_fs.ll:vfmt_frag rast_frag.ll:; do
	[ -f "$ROOT/tools/air/${spec%%:*}" ] && check "${spec%%:*}" "${spec#*:}" "OLD_NODE" "NODE|VALUE|STRINGS"
done
# (UnknownCode24: STORE_OLD, which llvm-bcanalyzer has no name for)
check oldinst.ll oi "POINTER" "NODE|VALUE|STRINGS" --typed 1,2
check oldinst.ll oi "INST_GEP_OLD|INST_INBOUNDS_GEP_OLD|UnknownCode24" "INST_GEP|INST_STORE|NODE|VALUE|STRINGS" --typed 1,2 --insts
echo "oldmeta.sh: $n checks, $([ $bad = 0 ] && echo "all the same" || echo "SOME DIFFER")"
exit $bad
