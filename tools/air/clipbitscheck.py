#!/usr/bin/env python3
"""Offline SC85 regressions. Supply the build's air2nir and ir3_compiler.
Assemble anonymous LLVM fixtures, check translated output and constant results,
then compile the variable-input paths for A650. No GPU needed.
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

PRELUDE = '''source_filename = "check"
target triple = "air64-apple-ios16.5.0"
'''
CLIP = '''
define <{<4 x float>, float}> @clip(float %cut) {
  %pos = insertvalue <{<4 x float>, float}> undef, <4 x float> <float 1., float 1., float 0., float 1.>, 0
  %d = fsub float 1., %cut
  %r = insertvalue <{<4 x float>, float}> %pos, float %d, 1
  ret <{<4 x float>, float}> %r
}
!air.vertex = !{!0}
!0 = !{ptr @clip, !1, !4}
!1 = !{!2, !3}
!2 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!3 = !{!"air.clip_distance", !"air.arg_type_name", !"float", !"air.arg_name", !"d"}
!4 = !{!5}
!5 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float", !"air.arg_name", !"cut"}
'''
BITS = '''
declare i64 @air.reverse_bits.i64(i64)
declare i64 @air.extract_bits.u.i64(i64, i32, i32)
declare i64 @air.extract_bits.s.i64(i64, i32, i32)
declare i64 @air.insert_bits.i64(i64, i64, i32, i32)
declare i64 @air.abs_diff.s.i64(i64, i64)
declare i64 @air.rotate.i64(i64, i64)
declare i64 @air.clz.i64(i64)
define void @bits(ptr addrspace(1) %in, ptr addrspace(1) %out) {
INPUTS
  %off = trunc i64 %o to i32
  %bits = trunc i64 %b to i32
  %v0 = call i64 @air.reverse_bits.i64(i64 %x)
  %v1 = call i64 @air.extract_bits.u.i64(i64 %x, i32 %off, i32 %bits)
  %v2 = call i64 @air.extract_bits.s.i64(i64 %x, i32 %off, i32 %bits)
  %v3 = call i64 @air.insert_bits.i64(i64 %x, i64 %y, i32 %off, i32 %bits)
  %v4 = call i64 @air.abs_diff.s.i64(i64 %x, i64 %y)
  %v5 = mul i64 %x, %y
  %v6 = shl i64 %x, %n
  %v7 = lshr i64 %x, %n
  %v8 = ashr i64 %x, %n
  %v9 = call i64 @air.rotate.i64(i64 %x, i64 %n)
  %v10 = call i64 @air.clz.i64(i64 %y)
STORES
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @bits, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 40, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"ulong", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 88, !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"ulong", !"air.arg_name", !"out"}
'''
TOP = 1 << 63
MASK = (1 << 64) - 1
CASES = [
    (TOP, TOP - 1, 0, 0, 64),
    (MASK, 0, 1, 64, 0),
    (0x0123456789abcdef, 0xfedcba9876543210, 31, 28, 12),
    (0x9800ffff80000000, 0x0000000100000003, 32, 31, 33),
    (0x8181818181818181, 0x9999999999999999, 33, 32, 32),
    (TOP + 1, TOP + 3, 63, 63, 1),
]


def kernel(values=None):
    args = []
    for i, name in enumerate("xynob"):
        if values:
            args.append(f"  %{name} = add i64 0, {values[i]}")
        else:
            args.append(f"  %a{i} = getelementptr i64, ptr addrspace(1) %in, i64 {i}")
            args.append(f"  %{name} = load i64, ptr addrspace(1) %a{i}")
    stores = [f"  %p{i} = getelementptr i64, ptr addrspace(1) %out, i64 {i}\n"
              f"  store i64 %v{i}, ptr addrspace(1) %p{i}" for i in range(11)]
    return BITS.replace("INPUTS", "\n".join(args)).replace("STORES", "\n".join(stores))


def expected(x, y, n, off, bits):
    sx, sy = (x ^ TOP) - TOP, (y ^ TOP) - TOP
    mask = (1 << bits) - 1
    u = (x >> off) & mask
    s = u - (1 << bits) if u * 2 > mask else u
    values = [int(f"{x:064b}"[::-1], 2), u, s, (x & ~(mask << off)) | ((y & mask) << off),
              abs(sx - sy), x * y, x << n, x >> n, sx >> n, (x << n) | (x >> (64 - n)),
              64 - y.bit_length()]
    return [v & MASK for v in values]


def run(*cmd, data=None):
    return subprocess.run(cmd, input=data, stdout=subprocess.PIPE, text=True,
                          timeout=20, check=True).stdout


def main():
    air, ir3 = sys.argv[1:3]
    tests = sys.argv[3:] or ["clip", "bits"]
    with tempfile.TemporaryDirectory() as tmp:
        bc = Path(tmp) / "shader.bc"

        def assemble(text):
            run("llvm-as", "-o", bc, "-", data=PRELUDE + text)

        if "clip" in tests:
            assemble(CLIP)
            nir = run(air, bc)
            if ("clip_distance_array_size: 1" not in nir or
                    not re.search(r"float\[1\] d .*VARYING_SLOT_CLIP_DIST0.* compact", nir) or
                    nir.count("@store_deref") != 2):
                raise SystemExit("missing compact scalar clip plane")
            run(ir3, "-g", "650", bc)
            print("clip: compact float[1], A650 compiled")
        if "bits" in tests:
            assemble(kernel())
            run(ir3, "-g", "650", bc)
            for i, values in enumerate(CASES):
                assemble(kernel(values))
                text = run(air, "--eval", bc)
                got = [int(v) for v in re.findall(r'buffer1\s+(\d+)', text)]
                if got != expected(*values):
                    raise SystemExit(f"case {i}: expected {expected(*values)}, got {got}\n{text}")
            print("bits: A650 compiled, 66 folded words matched")


if __name__ == "__main__":
    main()
