#!/bin/bash
# EVERY function of the corpus executed on the PC: made into a pipeline through libhakios.air (mk-mesa.sh sp) and
# run once with dummy inputs by tools/air/softpipesweep.sh -- on softpipe, or on llvmpipe where the function's NIR
# uses subgroup operations (manifest.py) -- and every kernel compared with LLVM on this processor by
# tools/air/kernelref.py. Writes, in MC_OUT:
#   sweep/libs.tsv, sweep/INDEX.tsv   one line a function of corpus library INDEX: outcome, stage, entry, why, renderer
#   sweep/ca.tsv                      CoreAnimation's 451 specialised modules (ca.py), with this panel's formats
#   kernelref-suite.txt               kernelref.py --suite (alioth-tests kernels + the fixtures, their own inputs)
#   kernelref-corpus.tsv/.txt         kernelref.py --corpus over every kernel of the corpus, the defaults (the kernels
#                                     tools/air/kernelchecks.py lists: its realistic inputs, dispatch and checks)
# usage: sweep.sh            env: TIMEOUT (60 s a function), JOBS
set -euo pipefail
. "$(dirname "$(readlink -f "$0")")/env.sh"
HERE=$MC_ROOT/tools/air/ci
O=$MC_OUT/sweep
S=$MC_WORK/sweep
rm -rf "$O" "$S"
mkdir -p "$O" "$S/nir"
[ -f "$SPBUILD/src/gallium/drivers/freedreno/libhakios.air.so" ] || { echo "sweep.sh: no libhakios.air.so (mk-mesa.sh sp)"; exit 1; }
export TIMEOUT=${TIMEOUT:-60}
git -C "$MC_ROOT" log -1 --format='%H %s' HEAD > "$MC_OUT/tree.txt"
cp "$MC_CORPUS/libs-phone.txt" "$MC_OUT/"

t0=$(date +%s)
# 1. the NIR of every function, to find the subgroup code (the tree's air2nir, assertions on: a library it dies on
#    is decided by the AIR instead)
#    (its deaths -- an assertion of the front-end a release build does not make -- are kept: air2nir-assert.tsv)
nir1() {   # INDEX LIBRARY AIR2NIR DIR
	local rc=0
	timeout 900 "$3" "$2" > "$4/$1.nir" 2> "$4/$1.err" || rc=$?
	if [ "$rc" = 124 ] || [ "$rc" -ge 128 ]; then
		printf '%s\t%s\t%s\tafter %s\t%s\n' "$1" "${2#"$MC_CORPUS"/}" "$rc" "$(grep -a '^name: ' "$4/$1.nir" | tail -1 | cut -c7-)" \
			"$(grep -a -m1 -E 'Assertion|error|abort' "$4/$1.err" | sed 's#[^ ]*mesa-[0-9.]*/src/##; s#\.\./src/##' | cut -c1-240)"
	fi
	rm -f "$4/$1.err"
}
export -f nir1
nl -ba -w1 -s$'\t' "$MC_CORPUS/libs.txt" |
	xargs -d '\n' -P "$JOBS" -I{} bash -c 'IFS=$'"'"'\t'"'"' read -r i l <<< "$1"; nir1 "$i" "$l" "$2" "$3"' \
		_ {} "$AIR2NIR_SP" "$S/nir" | LC_ALL=C sort -n > "$O/air2nir-assert.tsv"
echo "sweep.sh: the tree's air2nir with assertions died on $(wc -l < "$O/air2nir-assert.tsv") libraries"
python3 -I "$HERE/manifest.py" "$MC_CORPUS/libs.txt" "$MC_CORPUS" "$S" "$S/nir" | tee "$O/manifest.txt"
cp "$S/libs.tsv" "$O/libs.tsv"
rm -rf "$S/nir"
t1=$(date +%s)
echo "sweep.sh: manifests in $((t1 - t0)) s"

# 2. the sweep: library by library (the outcome files are named by INDEX; libs.tsv says which library that is)
while IFS=$'\t' read -r i key _; do
	[ -s "$S/m/$i.tsv" ] || { : > "$O/$i.tsv"; continue; }
	DETAIL="$O/$i.tsv" bash "$MC_ROOT/tools/air/softpipesweep.sh" "$S/m/$i.tsv" "$key" < /dev/null 2>&1 | grep -E '^softpipesweep.sh:' || true
done < "$S/libs.tsv" | tee "$O/sweep.log" | awk 'NR % 20 == 0 { print; fflush() }'
python3 -I "$HERE/ca.py" "$MC_CORPUS/rootfs/System/Library/Frameworks/QuartzCore.framework/default.pipelinelib" "$S/ca" > "$S/ca0.tsv"
python3 -I "$HERE/manifest.py" --renderer "$S/ca0.tsv" > "$S/ca.tsv"
DETAIL="$O/ca.tsv" bash "$MC_ROOT/tools/air/softpipesweep.sh" "$S/ca.tsv" ca 2>&1 | grep -E '^softpipesweep.sh:' | tee -a "$O/sweep.log" || true
t2=$(date +%s)
echo "sweep.sh: sweep of $(cat "$O"/[0-9]*.tsv "$O/ca.tsv" | wc -l) functions in $((t2 - t1)) s"

# 2b. (2026-12-15, ca-fastdraw) a CoreAnimation-shaped stream of CoreAnimation's own pipelines (tools/air/cadraws.c:
#     passes alternating between two targets, each sampling the one before, vertices and constants at new offsets every
#     draw) drawn on softpipe with HAKIOS_METAL_CA_FASTDRAW off and on, with the phone's default switches: every
#     target's checksum must be the same -- the fast path's folded vertex offsets, shared vertex elements and kept
#     framebuffer draw what the plain path draws. Indexed quads, then strips (the first vertex's road) with every
#     third constant buffer at an offset that is a copy. -> cadraws.txt: PASS|FAIL <tab> arguments <tab> what
CAP="PBGRABsovXm_A2Xhf PBGRABsovXm_TlrpA2Xhf_Iclr_Iclr PBGRABsovXm_TimgA2Xhf_Isrc PBGRABsovXm_TmuaA2Xhf_Igrn_Isup"
LIB=$SPBUILD/src/gallium/drivers/freedreno
: > "$O/cadraws.txt"
if python3 -I "$HERE/ca.py" "$MC_CORPUS/rootfs/System/Library/Frameworks/QuartzCore.framework/default.pipelinelib" \
		"$S/cad" $CAP > "$S/cad.txt" &&
	cc -O1 -g -I"$MC_ROOT/tools/mesa/metal/air" -o "$S/cadraws" "$MC_ROOT/tools/air/cadraws.c" -L"$LIB" \
		-l:libhakios.air.so -Wl,-rpath,"$LIB"; then
	for args in "-r 2" "-x -r 1 -u 3"; do
		sums=()
		fastline=
		for fast in 0 1; do
			out=$(env RWA_SOFTWARE=1 GALLIUM_DRIVER=softpipe HAKIOS_METAL_CA_FASTDRAW=$fast HAKIOS_METAL_UBO_ALIGN=16 \
				HAKIOS_METAL_UBO_RANGE=1 HAKIOS_AIR_PTR_SLOTS=1 HAKIOS_AIR_OUT_ONCE=1 HAKIOS_AIR_VS_OUT32=1 \
				HAKIOS_AIR_QUAD_HELPERS=1 HAKIOS_METAL_MIXED_SIZES=1 timeout 600 "$S/cadraws" -W 120 -H 240 -w 1 -f 3 \
				-c $args $(cat "$S/cad.txt") 2>&1) || true
			sums+=("$(echo "$out" | grep '^cadraws: checksum' | cut -d' ' -f3- || true)")
			[ "$fast" = 1 ] && fastline=$(echo "$out" | grep '^cadraws: fast:' | cut -d' ' -f3- || true)
		done
		if [ -n "${sums[0]}" ] && [ "${sums[0]}" = "${sums[1]}" ] && echo "${sums[0]}" | grep -q '/[1-9]'; then
			printf 'PASS\t%s\tthe same pixels off and on (%s); fast: %s\n' "$args" "${sums[0]}" "$fastline"
		else
			printf 'FAIL\t%s\toff [%s] on [%s] (fast: %s)\n' "$args" "${sums[0]}" "${sums[1]}" "$fastline"
		fi
	done >> "$O/cadraws.txt"
else
	printf 'FAIL\t-\tno stream: ca.py or cadraws.c did not build\n' >> "$O/cadraws.txt"
fi
cut -c1-200 "$O/cadraws.txt"

# 3. kernelref: the suite, then every kernel of the corpus (and CoreAnimation has none)
ALIOTH_TESTS=$MC_CORPUS/public/alioth-tests.metallib python3 -I "$MC_ROOT/tools/air/kernelref.py" --suite \
	> "$MC_OUT/kernelref-suite.txt" 2>&1 || true
tail -1 "$MC_OUT/kernelref-suite.txt"
while IFS=$'\t' read -r i key _; do
	awk -F'\t' -v k="$key" '$2 == "kernel" { print $1 "\t" $3 "\t" k }' "$S/m/$i.tsv"
done < "$S/libs.tsv" > "$S/kernels.tsv"
# (--tolerance 1e-5: Apple's kernels are built with fast math, which allows that much; the suite stays exact)
python3 -I "$MC_ROOT/tools/air/kernelref.py" --corpus "$S/kernels.tsv" --jobs "$JOBS" --tolerance 1e-5 \
	--out "$MC_OUT/kernelref-corpus.tsv" \
	> "$MC_OUT/kernelref-corpus.txt" 2>&1 || true
tail -1 "$MC_OUT/kernelref-corpus.txt"
echo "sweep.sh: kernelref in $(( $(date +%s) - t2 )) s"
rm -rf "$S"
