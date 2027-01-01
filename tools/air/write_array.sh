#!/bin/bash
# SPDX-License-Identifier: MIT
# Direct write handles at the last two image slots, with and without
# pointer slots for local variables. No GPU required.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
AIR2NIR=${AIR2NIR:-$ROOT/build/mesa-host/build/src/compiler/air/air2nir}
LLVM_AS=${LLVM_AS:-llvm-as}
LL=$ROOT/tools/air/write_array.ll
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
"$LLVM_AS" -o "$work/w.bc" "$LL"
for slots in 0 1; do
    export HAKIOS_AIR_PTR_SLOTS=$slots
    "$AIR2NIR" --interface "$work/w.bc" > "$work/interface"
    "$AIR2NIR" "$work/w.bc" > "$work/nir" 2>&1
    test "$(grep -c '^resource' "$work/interface")" = 2
    test "$(grep -c '@image_store' "$work/nir")" = 2
    for i in 14 15; do
        grep -q "^resource[[:space:]]kind=4[[:space:]]index=$i[[:space:]]" "$work/interface"
        grep -Eq "@image_store [(]%[0-9]+ [(]0x$(printf %x "$i")[)].*image_dim=2D, image_array=false" "$work/nir"
    done
    "$AIR2NIR" --roundtrip "$work/w.bc" | grep -q '^roundtrip ok'
done

reject() {
    sed "$1" "$LL" > "$work/bad.ll"
    "$LLVM_AS" -o "$work/bad.bc" "$work/bad.ll"
    if "$AIR2NIR" --interface "$work/bad.bc" > "$work/error" 2>&1 || ! grep -qF "$2" "$work/error"; then
        echo "FAIL $1"
        cat "$work/error"
        exit 1
    fi
}
reject 's/i32 14, i32 2/i32 15, i32 2/' 'invalid direct write texture array'
reject 's/i32 14, i32 2/i32 14, i32 0/' 'invalid direct write texture array'
reject 's/write>, 2>/write>, 3>/' 'invalid direct write texture array'
reject 's/texture2d</depth2d</' 'invalid direct write texture array'
reject 's/!"air.write"/!"air.write", !"air.sample"/' 'invalid direct write texture array'
reject 's/half, write>/half, read>/' 'invalid direct write texture array'
reject 's/!"air.write"/!"air.read_write"/' 'invalid direct write texture array'
reject 's/i64 1, i32 0/i64 2, i32 0/' 'index out of range'
reject 's/i64 1, i32 0/i64 536870912, i32 0/' 'index out of range'
reject 's/%b = .*/%b = getelementptr i8, ptr %out, i64 7/' 'a load 7 bytes into a texture array'
reject 's/%b = .*/%i = extractelement <2 x i32> %gid, i32 0\n  %b = getelementptr %tex, ptr %out, i32 %i/' 'indexed at run time'
echo 'write_array: distinct stores to images 14 and 15, serialization and refusal cases passed'
