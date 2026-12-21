#!/bin/bash
# (2026-12-22, issue #17) The reader against metadata as LLVM wrote it before 3.6 (METADATA_OLD_NODE, STRING_OLD):
# each fixture below assembled by llvm-as, rewritten by tools/air/oldmeta.py, and both translated by air2nir -- the
# two translations must be the same, and the rewritten module must hold old nodes (else it proves nothing). LLVM
# reads the rewritten module too (llvm-dis), as a check on the rewriting itself.
#   bash tools/air/oldmeta.sh        env: AIR2NIR (default build/mesa-host/build/src/compiler/air/air2nir), LLVM_BIN
set -u
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
AIR2NIR=${AIR2NIR:-$ROOT/build/mesa-host/build/src/compiler/air/air2nir}
LLVM_BIN=${LLVM_BIN:-$(dirname "$(command -v /usr/lib/llvm-20/bin/llvm-as /usr/lib/llvm-19/bin/llvm-as llvm-as 2>/dev/null | head -1)")}
[ -x "$AIR2NIR" ] || { echo "oldmeta.sh: no $AIR2NIR"; exit 2; }
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
bad=0 n=0
for spec in stencil_view.ll:sv const_table.ll:ct local_arrays.ll:la vfmt_vf.ll:vfmt_float2 vfmt_fs.ll:vfmt_frag rast_frag.ll:; do
	ll=${spec%%:*} fn=${spec#*:}
	[ -f "$ROOT/tools/air/$ll" ] || continue
	n=$((n + 1))
	"$LLVM_BIN/llvm-as" -o "$WORK/new.bc" "$ROOT/tools/air/$ll" || { echo "FAIL $ll: llvm-as"; bad=1; continue; }
	python3 "$ROOT/tools/air/oldmeta.py" "$WORK/new.bc" "$WORK/old.bc" || { echo "FAIL $ll: oldmeta.py"; bad=1; continue; }
	"$LLVM_BIN/llvm-bcanalyzer" -dump "$WORK/old.bc" > "$WORK/an.txt" 2>&1
	olds=$(grep -c "<OLD_NODE" "$WORK/an.txt")
	news=$(grep -cE "<(NODE|VALUE|STRINGS)\b" "$WORK/an.txt")
	if [ "$olds" = 0 ] || [ "$news" != 0 ]; then
		echo "FAIL $ll: the rewritten module holds $olds old nodes and $news new metadata records"; bad=1; continue
	fi
	"$LLVM_BIN/llvm-dis" -o /dev/null "$WORK/old.bc" 2> "$WORK/dis.txt" || { echo "FAIL $ll: LLVM does not read the rewritten module: $(head -1 "$WORK/dis.txt")"; bad=1; continue; }
	"$AIR2NIR" "$WORK/new.bc" $fn > "$WORK/a.txt" 2>&1; ra=$?
	"$AIR2NIR" "$WORK/old.bc" $fn > "$WORK/b.txt" 2>&1; rb=$?
	if [ $ra != $rb ] || ! cmp -s "$WORK/a.txt" "$WORK/b.txt"; then
		echo "FAIL $ll: the translations differ (rc $ra / $rb):"; diff "$WORK/a.txt" "$WORK/b.txt" | head -6; bad=1; continue
	fi
	echo "ok   $ll: $olds old nodes, the same translation (rc $ra)"
done
echo "oldmeta.sh: $n fixtures, $([ $bad = 0 ] && echo "all the same" || echo "SOME DIFFER")"
exit $bad
