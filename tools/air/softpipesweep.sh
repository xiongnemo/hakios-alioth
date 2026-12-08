#!/bin/bash
# from oosexgang/hakios-xnu-kernel common e72c3edd: components/metal/tools/air/softpipesweep.sh (MIT)
#
# Every fragment, vertex and kernel function of a .metallib (or of a manifest) made into a pipeline on softpipe
# through libhakios.air, a process each (tools/air/softpipesweep.c; a vertex function with tools/air/rast_frag.ll
# for its fragment stage) -- and, the K40's addition (12-09, W9 A1a), RUN once with dummy inputs: dispatched or
# drawn. A function whose process dies -- a NIR validation failure, an assertion, an opcode nir_to_tgsi does not
# know, softpipe itself -- is named, with the phase it died in. The gate is "0 died".
#
#   tools/air/softpipesweep.sh LIBRARY.metallib|MANIFEST.tsv [NAME]
#     MANIFEST.tsv: FILE.bc <tab> vertex|fragment|kernel <tab> ENTRY [<tab> MTLPixelFormat,... [<tab> RENDERER]]
#     RENDERER: softpipe or llvmpipe (12-09: subgroup code, which TGSI has no instructions for; tools/air/ci/
#     manifest.py), the GALLIUM_DRIVER that function runs on -- default $GALLIUM_DRIVER, else softpipe
#   env: SPBUILD (the host build, work/wsl/mk-host-metal-sp.sh: ~/alioth/build/mesa-host-metal-sp/build),
#        JOBS (2), TIMEOUT (120 s a function), MAKE_ONLY=1 (upstream's sweep: make, do not run),
#        DETAIL=FILE (one line per function: outcome, stage, entry, why, renderer)
set -e
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
SPBUILD=${SPBUILD:-$HOME/alioth/build/mesa-host-metal-sp/build}
LIB=$SPBUILD/src/gallium/drivers/freedreno
INPUT=${1:?usage: softpipesweep.sh LIBRARY.metallib|MANIFEST.tsv [NAME]}
NAME=${2:-$(basename "$INPUT")}
[ -f "$LIB/libhakios.air.so" ] || { echo "softpipesweep.sh: no $LIB/libhakios.air.so (work/wsl/mk-host-metal-sp.sh)"; exit 1; }
[ -f "$INPUT" ] || { echo "softpipesweep.sh: no $INPUT"; exit 0; }
LLVM_AS=$(command -v /usr/lib/llvm-20/bin/llvm-as /usr/lib/llvm-19/bin/llvm-as llvm-as 2>/dev/null | head -1)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
cc -O1 -g -I"$ROOT/tools/mesa/metal/air" -o "$WORK/softpipesweep" "$ROOT/tools/air/softpipesweep.c" \
	-L"$LIB" -l:libhakios.air.so -Wl,-rpath,"$LIB"
"$LLVM_AS" -o "$WORK/rf.bc" "$ROOT/tools/air/rast_frag.ll"
if [ "${INPUT##*.}" = metallib ]; then
	python3 "$ROOT/tools/metallib.py" dump "$INPUT" "$WORK/bc" > /dev/null
	# (the file is named as metallib.py dump names it: '/' made '_', at most 120 characters)
	python3 "$ROOT/tools/metallib.py" list "$INPUT" | awk 'NF >= 3 && $3 == "air" { print $1, $2 }' |
	while read -r name stage; do
		file=${name//\//_}
		printf '%s\t%s\t%s\t\n' "$WORK/bc/${file:0:120}.bc" "$stage" "$name"
	done > "$WORK/manifest"
else
	cp "$INPUT" "$WORK/manifest"
fi
# one function: "OUTCOME<tab>STAGE<tab>ENTRY<tab>WHY"
one() {
	local file=$1 stage=$2 entry=$3 formats=$4 drv=${5:-${GALLIUM_DRIVER:-softpipe}} args out rc
	case "$stage" in
	fragment) args=(fragment "$file" "$entry") ;;
	vertex) args=(vertex "$file" "$entry" "$WORK/rf.bc" rf) ;;
	kernel) args=(kernel "$file" "$entry") ;;
	*) return 0 ;;
	esac
	local err=$WORK/err.$$
	out=$(RWA_SOFTWARE=1 GALLIUM_DRIVER=$drv timeout "${TIMEOUT:-120}" "$WORK/softpipesweep" ${MAKE_ONLY:+-m} ${formats:+-c "$formats"} \
		"${args[@]}" 2> "$err")
	rc=$?
	# (12-09, W9 A4) llvmpipe: LLVM's x86 backend cannot copy some 256-bit registers ("LLVM ERROR: Cannot emit
	# physreg copy instruction" -- VideoProcessing's four SubframeDeblock*H kernels, LLVM 18/19 on the CI machines):
	# the function again at 128-bit vectors, which compiles (said in the outcome's why)
	local narrow=
	if [ $rc != 0 ] && [ "$drv" = llvmpipe ] && grep -q 'LLVM ERROR: Cannot emit physreg copy' "$err"; then
		out=$(LP_NATIVE_VECTOR_WIDTH=128 RWA_SOFTWARE=1 GALLIUM_DRIVER=$drv timeout "${TIMEOUT:-120}" "$WORK/softpipesweep" \
			${MAKE_ONLY:+-m} ${formats:+-c "$formats"} "${args[@]}" 2> "$err")
		rc=$?
		narrow="at 128-bit vectors (LLVM cannot compile it at 256)"
	fi
	local last=${out##*$'\n'} phase=making
	case "$out" in made*|*$'\n'made*) phase=running ;; esac
	if [ $rc = 124 ]; then
		printf 'TIMEOUT\t%s\t%s\t%s\t%s\n' "$stage" "$entry" "$phase" "$drv"
	elif [ $rc != 0 ]; then
		local sig= msg
		[ $rc -ge 128 ] && sig=$((rc - 128))
		# the most specific line first: nir_to_tgsi names the opcode before its assertion does (12-09: llvmpipe's
		# visit_intrinsic the intrinsic, "Unsupported intrinsic: ...", and LLVM its own "LLVM ERROR: ...")
		msg=$(grep -m1 -E 'Unknown NIR opcode:|Unhandled|unsupported|not supported|Unsupported intrinsic:|LLVM ERROR' "$err" |
			cut -c1-200)
		[ -n "$msg" ] || msg=$(grep -m1 -E 'Assertion|assert' "$err" | cut -c1-200)
		# (NIR validation prints the shader, then "N errors:", then "error: CONDITION (file:line)" lines: the first)
		[ -n "$msg" ] || msg=$(grep -m1 -E 'error: [A-Za-z_!(]' "$err" | sed 's/^ *//' | cut -c1-200)
		[ -n "$msg" ] || msg=$(grep -m1 -E 'error|Error|abort' "$err" | cut -c1-200)
		[ -n "$msg" ] || msg=$(tail -1 "$err" | cut -c1-200)
		printf 'DIED\t%s\t%s\t%s\t%s\n' "$stage" "$entry" "$phase, rc $rc${sig:+ (signal $sig)}: $msg" "$drv"
	else
		case "$last" in
		ran*) printf 'ran\t%s\t%s\t%s\t%s\n' "$stage" "$entry" "$narrow" "$drv" ;;
		made*) printf 'made\t%s\t%s\t%s\t%s\n' "$stage" "$entry" "$narrow" "$drv" ;;
		notrun*) printf 'notrun\t%s\t%s\t%s\t%s\n' "$stage" "$entry" "${last#*: }" "$drv" ;;
		refused*) printf 'refused\t%s\t%s\t%s\t%s\n' "$stage" "$entry" "${last#*: }" "$drv" ;;
		*) printf 'DIED\t%s\t%s\t%s\t%s\n' "$stage" "$entry" "no verdict: ${last:0:200}" "$drv" ;;
		esac
	fi
	rm -f "$err"
}
export -f one
export WORK MAKE_ONLY TIMEOUT GALLIUM_DRIVER
tr '\t' '\037' < "$WORK/manifest" |
	xargs -d '\n' -P "${JOBS:-2}" -I{} bash -c 'IFS=$'"'"'\037'"'"' read -r f s e c r <<< "$1"; one "$f" "$s" "$e" "$c" "$r"' _ {} \
	> "$WORK/result"
[ -n "$DETAIL" ] && sort -t$'\t' -k3 "$WORK/result" > "$DETAIL"
awk -F'\t' '$1 == "DIED" || $1 == "TIMEOUT" { print $1 "\t" $2 "\t" $3 "\t" $4 }' "$WORK/result"
count() { awk -F'\t' -v k="$1" '$1 == k' "$WORK/result" | wc -l; }
ran=$(count ran) made=$(count made) notrun=$(count notrun) refused=$(count refused) died=$(count DIED) hung=$(count TIMEOUT)
total=$(wc -l < "$WORK/result")
if [ -n "$MAKE_ONLY" ]; then
	echo "softpipesweep.sh: $NAME: $total functions: $made made, $refused refused, $died died, $hung timed out"
else
	echo "softpipesweep.sh: $NAME: $total functions: $ran ran, $notrun made but not run, $refused refused, $died died, $hung timed out"
fi
[ "$died" = 0 ]
