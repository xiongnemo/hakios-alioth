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
#   corpus-simd32.txt, nirdiff-simd32.txt, simd32-changed.keys, ir3-simd32-on.tsv, ir3-simd32-off.tsv, simd32-cost.tsv
#                                      (W10 P3.5) boot-arg metal_simd32=1 against the switch off (below)
#   corpus-phone.txt, corpus-phone-base.txt, nirdiff-phone.txt, phone-gained.keys, ir3-phone-gained.tsv
#                                      (2026-12-22) the tree against the base with the phone's switches (below)
#   inline-sampler.txt, samplers-corpus.txt
#                                      (2026-12-22) tools/air/inline_sampler.sh; the corpus's inline sampler words
#   corpus-fc0.txt                     (2026-12-22) the corpus report with every function constant 0, specialised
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

# (W10 P3.5) boot-arg metal_simd32=1 (HAKIOS_AIR_SIMD32=1: every kernel on Metal's 32-lane SIMD-group, off by default):
# the tree's air2nir with it against the tree's own without it -- what it changes, function by function, and the
# debug ir3 over those both ways (report.py's section 3b and its simd32 gate: nothing lost, no air2nir death, every
# function it changes or gains compiles). Writes corpus-simd32.txt, nirdiff-simd32.txt, simd32-changed.keys (the
# changed and the gained), ir3-simd32-on.tsv, ir3-simd32-off.tsv.
step "metal_simd32=1: the corpus and its NIR against the switch off"
S32=$MC_WORK/air2nir-simd32
printf '#!/bin/bash\nHAKIOS_AIR_SIMD32=1 exec %q "$@"\n' "$AIR2NIR_REL" > "$S32"
chmod +x "$S32"
bash "$HERE/corpus-report.sh" "$S32" "$O/corpus-simd32.txt"
# (the interface line simd_width=32 every kernel gains -- its threadExecutionWidth -- counted apart: ignored=N)
NIRDIFF_IGNORE='^simd_width=' bash "$HERE/nirdiff.sh" "$AIR2NIR_REL" "$S32" "$O/nirdiff-simd32.txt"
key "$O/corpus-simd32.txt" > "$MC_WORK/s32.keys"
{
	LC_ALL=C comm -13 "$MC_WORK/tree.keys" "$MC_WORK/s32.keys"
	sed -n 's/^DIFFERS \([^\t]*\)\t\(interface \)\{0,1\}\(.*\)$/\1\t\3/p' "$O/nirdiff-simd32.txt" | sed 's/ #[0-9]*$//'
} | LC_ALL=C sort -u > "$O/simd32-changed.keys"
step "metal_simd32=1: debug ir3 over the $(wc -l < "$O/simd32-changed.keys") functions it changes or gains, on and off"
HAKIOS_AIR_SIMD32=1 bash "$HERE/ir3-debug.sh" "$O/simd32-changed.keys" "$O/ir3-simd32-on.tsv"
bash "$HERE/ir3-debug.sh" "$O/simd32-changed.keys" "$O/ir3-simd32-off.tsv"
step "metal_simd32=1: each SIMD-group function's instructions in the debug ir3, off and on (simd32-cost.tsv)"
python3 -I "$HERE/simd32-cost.py" "$IR3_DEBUG" > "$O/simd32-cost.tsv" 2> "$O/simd32-cost.log" || \
	echo "simd32-cost.py rc $?" >> "$O/simd32-cost.log"

# (2026-12-22) THE PHONE'S TRANSLATION SWITCHES: what alioth_metal.m turns on in every process unless a boot-arg says
# =0 -- metal_ptr_slots (HAKIOS_AIR_PTR_SLOTS), metal_split_locals (HAKIOS_AIR_SPLIT_LOCALS) -- and metal_simd32, the
# phone's default (air_simd32_width), all off in the corpus report above. The tree against the base with them
# (report.py's section 3c and its phone gate: nothing lost, no NIR or interface changed but nir-changes.tsv's, no
# air2nir death with the tree only -- a change behind one of these switches is seen here and nowhere above), and why
# the rest does not translate there. Writes corpus-phone.txt, corpus-phone-base.txt, nirdiff-phone.txt.
PHONE_ENV='HAKIOS_AIR_PTR_SLOTS=1 HAKIOS_AIR_SPLIT_LOCALS=1 HAKIOS_AIR_SIMD32=1'
step "the phone's switches ($PHONE_ENV): the corpus and its NIR, tree against base"
printf '#!/bin/bash\n%s exec %q "$@"\n' "$PHONE_ENV" "$AIR2NIR_REL" > "$MC_WORK/air2nir-phone"
printf '#!/bin/bash\n%s exec %q "$@"\n' "$PHONE_ENV" "$AIR2NIR_BASE" > "$MC_WORK/air2nir-phone-base"
chmod +x "$MC_WORK/air2nir-phone" "$MC_WORK/air2nir-phone-base"
bash "$HERE/corpus-report.sh" "$MC_WORK/air2nir-phone" "$O/corpus-phone.txt"
bash "$HERE/corpus-report.sh" "$MC_WORK/air2nir-phone-base" "$O/corpus-phone-base.txt"
bash "$HERE/nirdiff.sh" "$MC_WORK/air2nir-phone-base" "$MC_WORK/air2nir-phone" "$O/nirdiff-phone.txt"
# ... and the debug ir3 over what the tree gains with them, compiled with them (ir3-phone-gained.tsv): the functions
# section 3 cannot see
key "$O/corpus-phone.txt" > "$MC_WORK/phone.keys"
key "$O/corpus-phone-base.txt" > "$MC_WORK/phone-base.keys"
LC_ALL=C comm -13 "$MC_WORK/phone-base.keys" "$MC_WORK/phone.keys" > "$O/phone-gained.keys"
step "the phone's switches: debug ir3 over the $(wc -l < "$O/phone-gained.keys") functions the tree gains with them"
env $PHONE_ENV bash "$HERE/ir3-debug.sh" "$O/phone-gained.keys" "$O/ir3-phone-gained.tsv"

# (2026-12-22) every function constant 0, as a pipeline's specialisation (AIR_FC set and empty: air2nir.c apply_fc_env
# gives no values, specialize on) -- informational: what the corpus report refuses only for want of a pipeline's
# constants (a resource index the static initializers compute, "(metal_fc_locations=1 works it out)") translated as a
# pipeline with constants is (report.py's section 1). Writes corpus-fc0.txt.
step "every function constant 0, as a pipeline's specialisation (AIR_FC=)"
printf '#!/bin/bash\nexport AIR_FC=\nexec %q "$@"\n' "$AIR2NIR_REL" > "$MC_WORK/air2nir-fc0"
chmod +x "$MC_WORK/air2nir-fc0"
bash "$HERE/corpus-report.sh" "$MC_WORK/air2nir-fc0" "$O/corpus-fc0.txt"

# (2026-12-22) inline samplers: tools/air/inline_sampler.sh (the decode of the fixture's four words, and seven words
# Apple's encoder does not write refused), and every inline sampler of the corpus as the tree decodes it, the distinct
# words counted (AIR_SAMPLERS=1 air2nir --interface) -- what says whether a change of the decode reaches a module.
# Writes inline-sampler.txt, samplers-corpus.txt (COUNT, then the line's fields after the index).
step "inline samplers: tools/air/inline_sampler.sh, and the corpus's words"
AIR2NIR=$AIR2NIR_REL LLVM_AS=$(command -v llvm-as) bash "$MC_ROOT/tools/air/inline_sampler.sh" \
	> "$O/inline-sampler.txt" 2>&1
echo "inline_sampler.sh rc $?" >> "$O/inline-sampler.txt"
cat "$O/inline-sampler.txt"
# (grep --line-buffered: a line one write, which the pipe keeps whole between the JOBS writers; a block-buffered write
# past PIPE_BUF was cut into by another library's lines -- run 51061224269's 85 "words" for 75)
census() {
	AIR_SAMPLERS=1 timeout 300 "$AIR2NIR_REL" --interface "$1" 2> /dev/null |
		grep --line-buffered '^sampler' || true
}
export -f census
export AIR2NIR_REL
xargs -d '\n' -P "$JOBS" -n 1 bash -c 'census "$0"' < "$MC_CORPUS/libs.txt" | cut -f3- | LC_ALL=C sort | uniq -c |
	LC_ALL=C sort -rn > "$O/samplers-corpus.txt"
echo "the corpus's inline samplers: $(awk '{ n += $1 } END { print n + 0 }' "$O/samplers-corpus.txt") in" \
     "$(wc -l < "$O/samplers-corpus.txt") distinct words"

if [ "${IR3_ALL:-1}" = 1 ]; then
	step "debug ir3 over all $(wc -l < "$MC_WORK/tree.keys") translated (budget ${IR3_BUDGET:-2400} s)"
	timeout "${IR3_BUDGET:-2400}" bash "$HERE/ir3-debug.sh" "$MC_WORK/tree.keys" "$O/ir3-all.tsv"
	echo "ir3-all rc $?" > "$O/ir3-all.rc"
fi
step "done"
