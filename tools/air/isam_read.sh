#!/bin/bash
# SPDX-License-Identifier: MIT
# metal_isam_ssbo=1: which loads of a device buffer the translator lets ir3 read through the texture cache
# (air_to_nir.c sample_read_only_buffers). tools/air/isam_read.ll with one thing changed at a time. No GPU required.
#   bash tools/air/isam_read.sh   env: AIR2NIR, LLVM_AS
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
AIR2NIR=${AIR2NIR:-$ROOT/build/mesa-host/build/src/compiler/air/air2nir}
LLVM_AS=${LLVM_AS:-llvm-as}
LL=$ROOT/tools/air/isam_read.ll
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cases=0

# expect LOADS WHAT FILE SED...: how many loads of FILE, edited, are marked, and the whole stage with the switch off
expect() {
    local want=$1 what=$2 ll=$3 bad=
    shift 3
    sed "$@" "$ll" > "$work/c.ll"
    if [ $# -gt 1 ] && cmp -s "$ll" "$work/c.ll"; then bad="the edit changed nothing"; fi
    "$LLVM_AS" -o "$work/c.bc" "$work/c.ll"
    HAKIOS_METAL_ISAM_SSBO=1 "$AIR2NIR" "$work/c.bc" > "$work/on" 2>&1 || bad="not translated"
    "$AIR2NIR" "$work/c.bc" > "$work/off" 2>&1 || bad="not translated with the switch off"
    grep -q '@load_ssbo' "$work/on" || bad="no load left to look at"
    [ "$(grep -c '@load_ssbo.*reorderable' "$work/on" || true)" = "$want" ] || bad="not $want loads marked"
    grep -q reorderable "$work/off" && bad="marked with the switch off"
    # nothing else of the shader may change
    diff <(sed 's/access=readonly|reorderable/access=none/' "$work/on") "$work/off" > /dev/null || bad="more changed"
    if [ -n "$bad" ]; then
        echo "FAIL $what: $bad"
        grep -n 'load_ssbo\|rror' "$work/on" || true
        exit 1
    fi
    cases=$((cases + 1))
}
same='s/^$//'
FS=$ROOT/tools/air/isam_read_fs.ll
export HAKIOS_AIR_FC_LOCATIONS=1   # (an index out of a program-scope variable is refused without it)
barrier='call void @air.wg.barrier(i32 2, i32 1)'

expect 2 'words and halves, not bytes' "$LL" "$same"
grep '@load_ssbo' "$work/on" | grep -v reorderable | grep -q '^ *8 ' || { echo 'FAIL the unmarked load is not the byte'; exit 1; }
HAKIOS_METAL_ISAM_SSBO=1 "$AIR2NIR" --interface "$work/c.bc" | grep -q 'metal_isam_ssbo=1: 2 loads .* device buffers 0x3$'
HAKIOS_METAL_ISAM_SSBO=1 "$AIR2NIR" --roundtrip "$work/c.bc" | grep -q '^roundtrip ok'
expect 1 'a fragment stage' "$FS" "$same"
expect 1 'a vertex stage' "$ROOT/tools/air/isam_read_vs.ll" "$same"

# one or two numbers at a time: the A650's isam reads one, where an ldib reads four
for n in 2 3 4; do
    expect $((n > 2 ? 1 : 2)) "a load of $n words" "$LL" \
        "s/%a = load i32, \(.*\)/%aa = load <$n x i32>, \1\n  %a = extractelement <$n x i32> %aa, i32 1/"
done

# a writer anywhere in the stage
expect 0 'another buffer declared read_write' "$LL" '/"bytes"/s/"air.read"/"air.read_write"/'
expect 0 'another buffer declared write' "$LL" '/"bytes"/s/"air.read"/"air.write"/'
expect 0 'a store through a read-only argument' "$LL" "s/$barrier/store i32 0, ptr addrspace(1) %p32/"
# one index for two arguments
expect 0 'two arguments at one index' "$LL" '/"halves"/s/"air.location_index", i32 1/"air.location_index", i32 0/'
expect 0 'an index out of a program-scope variable' "$LL" -e 's/^target triple.*/&\n@idx = internal addrspace(2) constant i32 1, align 4/' \
    -e '/"halves"/s/"air.location_index", i32 1/"air.location_index", ptr addrspace(2) @idx/'
# a member of an argument buffer
expect 0 'an argument buffer' "$LL" -e '/^define/s/ptr addrspace(1) %halves, /ptr addrspace(2) %set, /' \
    -e 's/^target triple.*/&\n%struct.set = type { ptr addrspace(1) }/' \
    -e 's/^  %p16 = /  %at = getelementptr inbounds %struct.set, ptr addrspace(2) %set, i64 0, i32 0\n  %halves = load ptr addrspace(1), ptr addrspace(2) %at, align 8\n  %p16 = /' \
    -e '/^!6 = /s/.*/!6 = !{i32 1, !"air.indirect_buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !11, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"set", !"air.arg_name", !"set"}\n!11 = !{i32 0, i32 8, i32 0, !"ushort", !"halves", !"air.indirect_argument", !12}\n!12 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"ushort", !"air.arg_name", !"halves"}/'
# ordered accesses
expect 0 'a volatile load' "$LL" 's/%a = load i32/%a = load volatile i32/'
expect 0 'an atomic load' "$LL" -e 's/^declare void @air.wg.barrier.*/&\ndeclare i32 @air.atomic.global.load.i32(ptr addrspace(1), i32, i32, i1)/' \
    -e "s/$barrier/%z = call i32 @air.atomic.global.load.i32(ptr addrspace(1) %p32, i32 0, i32 2, i1 true)/"
expect 1 'one argument declared coherent' "$LL" '/"words"/s/"air.read"/"air.read", !"air.coherent"/'
expect 1 'one argument declared volatile' "$LL" '/"halves"/s/"air.read"/"air.read", !"air.volatile"/'
expect 0 'a raster order group' "$FS" '/"words"/s/"air.read"/"air.read", !"air.raster_order_group", i32 0/'
# the framebuffer read as a texture (the iOS 27 port's rule)
expect 0 'a framebuffer fetch' "$FS" -e '/^define/s/%in) {/%in, <4 x float> %was) {/' -e 's/^  ret <4 x float> %s/  %u = fadd <4 x float> %s, %was\n  ret <4 x float> %u/' \
    -e 's/^!5 = .*/!5 = !{!6, !7, !8, !9}\n!9 = !{i32 3, !"air.render_target", i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"was"}/'
# a barrier, and an image the stage writes
for flags in 1 4 5 7; do
    expect 0 "a barrier of flags $flags beside an image store" "$LL" "s/$barrier/call void @air.wg.barrier(i32 $flags, i32 1)/"
done
expect 0 'a barrier of flags only the shader knows' "$LL" "s/$barrier/call void @air.wg.barrier(i32 %x, i32 1)/"
expect 2 'a device barrier without an image store' "$LL" "s/$barrier/call void @air.wg.barrier(i32 1, i32 1)/;/tail call void @air.write/d;/texture2d<uint, write>/s/write/read/g"
echo "isam_read: $cases cases: direct read-only words and halves marked, and nothing where a stage writes or orders them"
