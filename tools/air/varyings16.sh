#!/bin/bash
# (2026-12-22) tools/air/varyings16_vs.ll and varyings16_fs.ll -- a varying of every width and interpolation -- through
# the PC's ir3_compiler with metal_vs_out32's switch on (HAKIOS_AIR_VS_OUT32=1, the phone's default), checked:
#   - the vertex stage compiles (a debug ir3 validates NIR between its passes: the dead 16-bit derefs nir_lower_io left
#     made "instr->type == instr->var->type" fail after ir3's nir_lower_io_to_temporaries);
#   - every 16-bit output is stored from a full register (air_finalize.c widen_vs_outputs16);
#   - the fragment stage reads no flat input into a half register (flat.b hrN: the a6xx then reads the varying as
#     halves -- a [[flat]] half4 of 0.5 came back as 0 and 1.75), and its smooth 16-bit inputs stay bary.f into half
#     registers (interpolated in 32 bits and converted, which is right).
#   bash tools/air/varyings16.sh          env: IR3 (default build/mesa-host/build/.../ir3_compiler), LLVM_AS
set -u
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
IR3=${IR3:-$ROOT/build/mesa-host/build/src/gallium/drivers/freedreno/ir3_compiler}
LLVM_AS=${LLVM_AS:-$(command -v /usr/lib/llvm-20/bin/llvm-as /usr/lib/llvm-19/bin/llvm-as llvm-as 2>/dev/null | head -1)}
[ -x "$IR3" ] || { echo "varyings16.sh: no $IR3"; exit 2; }
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
export HAKIOS_AIR_VS_OUT32=1
bad=0
for s in vs fs; do
	"$LLVM_AS" -o "$WORK/$s.bc" "$ROOT/tools/air/varyings16_$s.ll" || exit 2
done
"$IR3" -g 650 "$WORK/vs.bc" v16 > "$WORK/vs.txt" 2>&1 || { echo "FAIL vertex stage: ir3 rc=$?"; grep -m3 -E "error|failed" "$WORK/vs.txt"; bad=1; }
"$IR3" -g 650 "$WORK/fs.bc" f16 > "$WORK/fs.txt" 2>&1 || { echo "FAIL fragment stage: ir3 rc=$?"; bad=1; }
if grep -q "^; VERT: outputs" "$WORK/vs.txt"; then
	if grep "^; VERT: outputs" "$WORK/vs.txt" | grep -q " hr"; then
		echo "FAIL a vertex output in a half register: $(grep '^; VERT: outputs' "$WORK/vs.txt")"; bad=1
	fi
fi
n=$(grep -cE '^(\([a-z0-9]+\))*\s*flat\.b hr' "$WORK/fs.txt")
if [ "$n" != 0 ]; then
	echo "FAIL $n flat inputs read into half registers:"; grep -E '^(\([a-z0-9]+\))*\s*flat\.b hr' "$WORK/fs.txt" | head -4; bad=1
fi
s=$(grep -cE '^(\([a-z0-9]+\))*\s*bary\.f hr' "$WORK/fs.txt")
[ "$s" = 7 ] || { echo "FAIL $s smooth 16-bit components interpolated into half registers, 7 expected"; bad=1; }
f=$(grep -cE '^(\([a-z0-9]+\))*\s*flat\.b r' "$WORK/fs.txt")
[ "$f" = 15 ] || { echo "FAIL $f flat components read into full registers, 15 expected"; bad=1; }
[ $bad = 0 ] && echo "varyings16.sh: both stages compile; 15 flat components read as 32 bits, 7 smooth 16-bit ones interpolated"
exit $bad
