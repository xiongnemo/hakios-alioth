#!/bin/bash
# (2026-12-22) tools/air/sampler_gap_fs.ll -- texture 0 sampled through sampler 1, once at its varying as it is and
# once at an offset -- through the PC's ir3_compiler, checked:
#   - the sample at the varying is a pre-fetch (SP_FS_PREFETCH_CMD) and reads sampler 1, not the sampler at its
#     texture's index (tools/mesa/metal/ir3-prefetch-sampler.patch: System Check's Scene, "the source as it is");
#   - the other sample reads s#1, t#0;
#   - nothing saturates the output (x 4, above 1 on purpose, for a float attachment).
#   bash tools/air/sampler_gap.sh   env: IR3 (an ir3_compiler built with tools/mesa/metal/ir3-*.patch; default
#                                   build/mesa-host/build/.../ir3_compiler), LLVM_AS
set -u
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
IR3=${IR3:-$ROOT/build/mesa-host/build/src/gallium/drivers/freedreno/ir3_compiler}
LLVM_AS=${LLVM_AS:-$(command -v /usr/lib/llvm-20/bin/llvm-as /usr/lib/llvm-19/bin/llvm-as llvm-as 2>/dev/null | head -1)}
[ -x "$IR3" ] || { echo "sampler_gap.sh: no $IR3"; exit 2; }
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
"$LLVM_AS" -o "$WORK/fs.bc" "$ROOT/tools/air/sampler_gap_fs.ll" || exit 2
"$IR3" -g 650 "$WORK/fs.bc" sg > "$WORK/fs.txt" 2>&1 || { echo "FAIL ir3 rc=$?"; exit 1; }
bad=0
pf=$(grep -E '^@tex\(' "$WORK/fs.txt")
case "$pf" in
*"samp=1, tex=0"*) ;;
"") echo "FAIL no pre-fetch (the sample at the varying is not one)"; bad=1 ;;
*) echo "FAIL the pre-fetch reads another sampler: $pf"; bad=1 ;;
esac
grep -qE '^(\([a-z0-9]+\))*\s*sam .*s#1, t#0' "$WORK/fs.txt" || { echo "FAIL the other sample is not s#1, t#0"; bad=1; }
if awk '/^; FRAG: NIR compiler/{on=1} on' "$WORK/fs.txt" | grep -qE '\(sat\)'; then
	echo "FAIL something in the shader saturates"; bad=1
fi
[ $bad = 0 ] && echo "sampler_gap.sh: the pre-fetch reads sampler 1 ($pf), the other sample s#1 t#0, nothing saturated"
exit $bad
