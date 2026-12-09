#!/bin/bash
# The Metal front-end's translation checks against a base revision, over the whole corpus (fetch-corpus.sh) -- the
# builds are mk-mesa.sh rel, base REV and debug. Writes, in MC_OUT:
#   corpus-tree.txt, corpus-base.txt   air2nir --report of this tree and of the base revision (corpus-report.sh)
#   nirdiff.txt                        the NIR and interface of every function, base against tree (nirdiff.sh)
#   ir3-gained.tsv                     the debug ir3_compiler over the functions only the tree translates
#   ir3-all.tsv                        ... and over every function the tree translates (IR3_ALL=0: not)
#   readercheck.txt                    upstream's reader check against the tree's reader (readercheck.sh)
#   base.txt                           which revision the base is
#   nir-changes.txt                    the lines BASE..HEAD adds to nir-changes.tsv (deliberate NIR changes)
#   simd-audit.tsv                     every function using a SIMD-group feature: operations, width read, signs of 32
# usage: check.sh BASEREV
set -uo pipefail
. "$(dirname "$(readlink -f "$0")")/env.sh"
HERE=$MC_ROOT/tools/air/ci
BASEREV=${1:?usage: check.sh BASEREV}
O=$MC_OUT
git -C "$MC_ROOT" log -1 --format='%H %s' "$BASEREV" > "$O/base.txt"
git -C "$MC_ROOT" log -1 --format='%H %s' HEAD > "$O/tree.txt"
# (12-09) the deliberate translation changes of the commits checked: the lines they ADD to nir-changes.tsv
git -C "$MC_ROOT" diff "$BASEREV" HEAD -- tools/air/ci/nir-changes.tsv | sed -n 's/^+\([^+#]\)/\1/p' > "$O/nir-changes.txt" || true
cp "$MC_CORPUS/libs-phone.txt" "$O/"
step() { echo "== $(date +%T) $*"; }

step "corpus report: the tree"
bash "$HERE/corpus-report.sh" "$AIR2NIR_REL" "$O/corpus-tree.txt"
step "corpus report: the base"
bash "$HERE/corpus-report.sh" "$AIR2NIR_BASE" "$O/corpus-base.txt"
key() { awk -F'\t' '/\ttranslate=ok/ { print $1 "\t" substr($2, 8) }' "$1" | LC_ALL=C sort -u; }
key "$O/corpus-tree.txt" > "$MC_WORK/tree.keys"
key "$O/corpus-base.txt" > "$MC_WORK/base.keys"
LC_ALL=C comm -13 "$MC_WORK/base.keys" "$MC_WORK/tree.keys" > "$O/gained.keys"
LC_ALL=C comm -23 "$MC_WORK/base.keys" "$MC_WORK/tree.keys" > "$O/lost.keys"
echo "translated: tree $(wc -l < "$MC_WORK/tree.keys"), base $(wc -l < "$MC_WORK/base.keys"); gained $(wc -l < "$O/gained.keys"), LOST $(wc -l < "$O/lost.keys")"

step "NIR: base against tree"
bash "$HERE/nirdiff.sh" "$AIR2NIR_BASE" "$AIR2NIR_REL" "$O/nirdiff.txt"

step "debug ir3 over the $(wc -l < "$O/gained.keys") gained"
bash "$HERE/ir3-debug.sh" "$O/gained.keys" "$O/ir3-gained.tsv"

step "reader check"
bash "$HERE/readercheck.sh" "$O/readercheck.txt"
echo "readercheck rc $?" >> "$O/readercheck.txt"

# (W10 P3.1) every function that uses a SIMD-group feature: its operations, whether it reads the width, the signs of a
# width of 32 written into it (informational: report.py's section 5)
step "SIMD-group audit"
python3 -I "$HERE/simd-audit.py" "$MC_CORPUS/libs.txt" "$MC_CORPUS" > "$O/simd-audit.tsv" 2> "$O/simd-audit.log" || \
	echo "simd-audit.py rc $?" >> "$O/simd-audit.log"
cat "$O/simd-audit.log"

if [ "${IR3_ALL:-1}" = 1 ]; then
	step "debug ir3 over all $(wc -l < "$MC_WORK/tree.keys") translated (budget ${IR3_BUDGET:-2400} s)"
	timeout "${IR3_BUDGET:-2400}" bash "$HERE/ir3-debug.sh" "$MC_WORK/tree.keys" "$O/ir3-all.tsv"
	echo "ir3-all rc $?" > "$O/ir3-all.rc"
fi
step "done"
