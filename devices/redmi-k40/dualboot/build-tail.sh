#!/bin/bash
# The tail (dualboot.h) as a flat binary for tools/mkdualboot.py: OUT (default out/redmi-k40/dualboot/tail.bin), its
# first byte being the Image's byte 0x40. Needs clang, ld.lld, llvm-objcopy and llvm-objdump (any recent LLVM).
#
#   bash devices/redmi-k40/dualboot/build-tail.sh [OUT]
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
OUT=${1:-$ROOT/out/redmi-k40/dualboot/tail.bin}
mkdir -p "$(dirname "$OUT")"
pick() { for t in "$@"; do command -v "$t" > /dev/null && { echo "$t"; return; }; done; echo "build-tail: none of $*" >&2; exit 1; }
CC=$(pick clang clang-19)
LD=$(pick ld.lld ld.lld-19)
OBJCOPY=$(pick llvm-objcopy llvm-objcopy-19)
OBJDUMP=$(pick llvm-objdump llvm-objdump-19)
READELF=$(pick llvm-readelf llvm-readelf-19)
T=$(mktemp -d "${TMPDIR:-/tmp}/tail.XXXXXX")
trap 'rm -rf "$T"' EXIT
# MMU off: Device memory, so aligned accesses only; no FP/SIMD (CPACR may trap it); tiny code model: ADR only, the
# binary runs at any address; no jump tables (they would hold addresses), no unwind tables
FLAGS=(--target=aarch64-none-elf -ffreestanding -fno-builtin -nostdlib -mgeneral-regs-only -mstrict-align
	-mcmodel=tiny -fno-pic -fno-jump-tables -fno-stack-protector -fno-asynchronous-unwind-tables -fno-unwind-tables
	-fno-strict-aliasing
	-ffunction-sections -Os -Wall -Wextra -Werror -I"$HERE")
"$CC" "${FLAGS[@]}" -c "$HERE/tail.S" -o "$T/tail_s.o"
"$CC" "${FLAGS[@]}" -c "$HERE/tail.c" -o "$T/tail_c.o"
"$CC" "${FLAGS[@]}" -c "$HERE/decide.c" -o "$T/decide.o"
"$LD" -T "$HERE/tail.ld" --gc-sections -static -o "$T/tail.elf" "$T/tail_s.o" "$T/tail_c.o" "$T/decide.o"
"$OBJCOPY" -O binary "$T/tail.elf" "$OUT"
# what must not be in it: absolute or page-relative addressing (an address in a literal pool, adrp, movz/movk of a
# symbol). Only PC-relative relocations are allowed: adr, ldr literal, branches.
"$READELF" -r "$T/tail_s.o" "$T/tail_c.o" "$T/decide.o" | awk '$3 ~ /^R_AARCH64_/ { print $3 }' | sort -u > "$T/relocs"
if grep -v -E '^R_AARCH64_(ADR_PREL_LO21|LD_PREL_LO19|CALL26|JUMP26|CONDBR19|TSTBR14|PREL32|PREL64)$' "$T/relocs"; then
	echo "build-tail: position-dependent relocations in the tail (above)" >&2; exit 1
fi
"$OBJDUMP" -d --no-show-raw-insn "$T/tail.elf" > "$T/dis"
if grep -E '\sadrp\s' "$T/dis"; then
	echo "build-tail: adrp in the tail" >&2; exit 1
fi
SIZE=$(stat -c %s "$OUT")
PARAMS=$(grep -a -b -o HKDTAIL1 "$OUT" | cut -d: -f1)
[ "$(echo "$PARAMS" | grep -c .)" = 1 ] || { echo "build-tail: not exactly one parameter block" >&2; exit 1; }
[ $(( (0x40 + PARAMS) % 8 )) = 0 ] || { echo "build-tail: the parameter block is not 8-aligned" >&2; exit 1; }
[ $((0x40 + SIZE)) -le $((0x1000)) ] || { echo "build-tail: $SIZE bytes, more than 0x40..0x1000 holds" >&2; exit 1; }
echo "build-tail: $OUT: $SIZE bytes (Image 0x40..$(printf '%#x' $((0x40 + SIZE)))), parameters at +$PARAMS"
