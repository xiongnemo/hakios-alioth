#!/bin/bash
# (2026-12-22) tools/air/inline_sampler.ll's four inline samplers as air2nir decodes them (AIR_SAMPLERS=1 air2nir
# --interface), and words Apple's encoder does not write refused by name (the file with s0's word replaced):
#   - s0: address code 0 with border 2 is clamp-to-border, opaque white -- not clamp_to_zero;
#   - s1: the two-word form, border 1 (opaque black) and a LOD bias of 2.0 (0x4000);
#   - s2: clamp_to_zero (code 0, border 0); s3: clamp_to_edge, the default;
#   - refused: an s address code of 4, a filter of 3, a compare function of 9, a border colour of 3, a reduction of 3,
#     bit 60 set, a second word with bit 16 set.
#   bash tools/air/inline_sampler.sh   env: AIR2NIR (default build/mesa-host/build/src/compiler/air/air2nir), LLVM_AS
set -u
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
AIR2NIR=${AIR2NIR:-$ROOT/build/mesa-host/build/src/compiler/air/air2nir}
LLVM_AS=${LLVM_AS:-$(command -v /usr/lib/llvm-20/bin/llvm-as /usr/lib/llvm-19/bin/llvm-as /usr/lib/llvm-18/bin/llvm-as \
	llvm-as 2>/dev/null | head -1)}
[ -x "$AIR2NIR" ] || { echo "inline_sampler.sh: no $AIR2NIR"; exit 2; }
LL=$ROOT/tools/air/inline_sampler.ll
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
T=$'\t'
"$LLVM_AS" -o "$WORK/is.bc" "$LL" || exit 2
if ! AIR_SAMPLERS=1 "$AIR2NIR" --interface "$WORK/is.bc" > "$WORK/is.txt" 2>&1; then
	echo "FAIL air2nir refused the four: $(tail -1 "$WORK/is.txt")"
	exit 1
fi
bad=0
want() {   # INDEX FIELD=VALUE...: sampler INDEX's line holds every FIELD=VALUE
	local line kv
	line=$(grep "^sampler${T}index=$1${T}" "$WORK/is.txt")
	if [ -z "$line" ]; then
		echo "FAIL no sampler $1 in: $(tr '\n' ' ' < "$WORK/is.txt")"
		bad=1
		return
	fi
	shift
	for kv in "$@"; do
		printf '%s\n' "$line" | tr '\t' '\n' | grep -qxF -- "$kv" || { echo "FAIL $kv not in: $line"; bad=1; }
	done
}
want 0 address=border,border,border border=2 bias=0x0000 filter=nearest,nearest compare=8 lod=0x0000,0x7bff
want 1 address=border,border,border border=1 bias=0x4000 word=0x017bff0000080000
want 2 address=zero,zero,zero border=0 bias=0x0000
want 3 address=edge,edge,edge border=0 bias=0x0000
refuse() {   # CONSTANT REGEX LABEL: s0 given CONSTANT is refused, with a message REGEX matches
	sed "s|^@__air_sampler_state = .*|@__air_sampler_state = internal addrspace(2) constant $1, align 8|" "$LL" \
		> "$WORK/r.ll"
	"$LLVM_AS" -o "$WORK/r.bc" "$WORK/r.ll" || { echo "FAIL $3: llvm-as"; bad=1; return; }
	if "$AIR2NIR" --interface "$WORK/r.bc" > "$WORK/r.txt" 2>&1; then
		echo "FAIL $3: translated"
		bad=1
	elif ! grep -qE -- "$2" "$WORK/r.txt"; then
		echo "FAIL $3: refused otherwise: $(tail -1 "$WORK/r.txt")"
		bad=1
	fi
}
refuse 'i64 -9188470239253757948' 'holds an s address code of 4' 'address code 4'
refuse 'i64 -9188470239253756343' 'holds a filter of 3' 'filter 3'
refuse 'i64 -9188470239253692343' 'holds a compare function of 9' 'compare function 9'
refuse 'i64 -8972297457139974144' 'holds a border colour of 3' 'border colour 3'
refuse 'i64 -8323779110798622647' 'holds a reduction of 3' 'reduction 3'
refuse 'i64 -8035548734646910903' 'sets bits 0x1 of 60-62' 'bit 60'
refuse '[2 x i64] [i64 106959391638945792, i64 65536]' 'second word is 0x0000000000010000' 'second word bit 16'
[ $bad = 0 ] && echo "inline_sampler.sh: the 4 inline samplers decoded as their words say, the 7 bad words refused"
exit $bad
