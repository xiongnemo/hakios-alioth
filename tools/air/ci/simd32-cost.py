#!/usr/bin/env python3
"""(W10 P3.5) What boot-arg metal_simd32=1 costs, operation by operation: one small kernel a SIMD-group function (and
one with none, the baseline), each through the DEBUG ir3_compiler for the Adreno 650 without the model and with it
(HAKIOS_AIR_SIMD32=1), the instructions and loops of the variant ir3 prints last. An operation's cost is its kernel's
instructions minus the baseline's; a static count (ir3's loops -- a shuffle by lane number, a scan -- run longer).
Writes a line an operation, tab-separated: OP, instructions off, with it, loops off, with it (the baseline's first,
named "-"); "-" where ir3 failed.

usage: simd32-cost.py IR3_COMPILER > simd32-cost.tsv     (llvm-as on PATH: tools/air/ci/env.sh)"""
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''source_filename = "c"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare i32 @air.simd_shuffle.u.i32(i32, i16)
declare i32 @air.simd_shuffle_xor.u.i32(i32, i16)
declare i32 @air.simd_shuffle_down.u.i32(i32, i16)
declare i32 @air.simd_shuffle_up.u.i32(i32, i16)
declare i32 @air.simd_shuffle_rotate_down.u.i32(i32, i16)
declare i32 @air.simd_shuffle_and_fill_down.u.i32(i32, i32, i16, i16)
declare i32 @air.simd_broadcast.u.i32(i32, i16)
declare i32 @air.simd_broadcast_first.u.i32(i32)
declare i1 @air.simd_is_first()
declare i32 @air.simd_sum.u.i32(i32)
declare i32 @air.simd_max.u.i32(i32)
declare i32 @air.simd_prefix_inclusive_sum.u.i32(i32)
declare i32 @air.simd_prefix_exclusive_sum.u.i32(i32)
declare i1 @air.simd_all(i1)
declare i1 @air.simd_any(i1)
declare i64 @air.simd_ballot.i64(i1)
declare i64 @air.simd_active_threads_mask.i64()
declare i1 @air.simd_vote_all.i64(i64)

define void @k(ptr addrspace(1) %0, i32 %t, i16 %lane, i16 %w, i16 %sg, i16 %nsg) {
  %d7 = mul i32 %t, 7
  %d = add i32 %d7, 3
  %c = icmp ult i32 %d, 100
'''
TAIL = '''  %tw = zext i32 %t to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %0, i64 %tw
  store i32 %r, ptr addrspace(1) %p, align 4
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @k, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8, !9, !10, !11}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!7 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.thread_index_in_simdgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"lane"}
!9 = !{i32 3, !"air.threads_per_simdgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"w"}
!10 = !{i32 4, !"air.simdgroup_index_in_threadgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"sg"}
!11 = !{i32 5, !"air.simdgroups_per_threadgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"nsg"}
'''
B = '  %b = call i1 @air.simd_'
OPS = [
    ('-', '  %r = add i32 %d, 1\n'),
    ('[[thread_index_in_simdgroup]]', '  %r0 = zext i16 %lane to i32\n  %r = add i32 %r0, %d\n'),
    ('[[simdgroup_index_in_threadgroup]]', '  %r0 = zext i16 %sg to i32\n  %r = add i32 %r0, %d\n'),
    ('[[threads_per_simdgroup]]', '  %r0 = zext i16 %w to i32\n  %r = add i32 %r0, %d\n'),
    ('[[simdgroups_per_threadgroup]]', '  %r0 = zext i16 %nsg to i32\n  %r = add i32 %r0, %d\n'),
    ('simd_shuffle(lane 3t+1)', '  %i0 = mul i32 %t, 3\n  %i1 = add i32 %i0, 1\n  %i = trunc i32 %i1 to i16\n'
                                '  %r = call i32 @air.simd_shuffle.u.i32(i32 %d, i16 %i)\n'),
    ('simd_shuffle_xor(1)', '  %r = call i32 @air.simd_shuffle_xor.u.i32(i32 %d, i16 1)\n'),
    ('simd_shuffle_xor(16)', '  %r = call i32 @air.simd_shuffle_xor.u.i32(i32 %d, i16 16)\n'),
    ('simd_shuffle_down(1)', '  %r = call i32 @air.simd_shuffle_down.u.i32(i32 %d, i16 1)\n'),
    ('simd_shuffle_up(1)', '  %r = call i32 @air.simd_shuffle_up.u.i32(i32 %d, i16 1)\n'),
    ('simd_shuffle_rotate_down(1)', '  %r = call i32 @air.simd_shuffle_rotate_down.u.i32(i32 %d, i16 1)\n'),
    ('simd_shuffle_and_fill_down(1, 4)',
     '  %r = call i32 @air.simd_shuffle_and_fill_down.u.i32(i32 %d, i32 %t, i16 1, i16 4)\n'),
    ('simd_broadcast(0)', '  %r = call i32 @air.simd_broadcast.u.i32(i32 %d, i16 0)\n'),
    ('simd_broadcast_first', '  %r = call i32 @air.simd_broadcast_first.u.i32(i32 %d)\n'),
    ('simd_is_first', B + 'is_first()\n  %r = zext i1 %b to i32\n'),
    ('simd_sum', '  %r = call i32 @air.simd_sum.u.i32(i32 %d)\n'),
    ('simd_max', '  %r = call i32 @air.simd_max.u.i32(i32 %d)\n'),
    ('simd_prefix_inclusive_sum', '  %r = call i32 @air.simd_prefix_inclusive_sum.u.i32(i32 %d)\n'),
    ('simd_prefix_exclusive_sum', '  %r = call i32 @air.simd_prefix_exclusive_sum.u.i32(i32 %d)\n'),
    ('simd_all', B + 'all(i1 %c)\n  %r = zext i1 %b to i32\n'),
    ('simd_any', B + 'any(i1 %c)\n  %r = zext i1 %b to i32\n'),
    ('simd_ballot', '  %v = call i64 @air.simd_ballot.i64(i1 %c)\n  %r = trunc i64 %v to i32\n'),
    ('simd_active_threads_mask', '  %v = call i64 @air.simd_active_threads_mask.i64()\n  %r = trunc i64 %v to i32\n'),
    ('simd_vote(active).all()', '  %v = call i64 @air.simd_active_threads_mask.i64()\n'
                                '  %b = call i1 @air.simd_vote_all.i64(i64 %v)\n  %r = zext i1 %b to i32\n'),
]


def compile_one(ir3, bc, model):
    env = dict(os.environ)
    env.pop("HAKIOS_AIR_SIMD32", None)
    if model:
        env["HAKIOS_AIR_SIMD32"] = "1"
    try:
        r = subprocess.run([ir3, "-g", "650", bc, "k"], capture_output=True, text=True, timeout=300, env=env)
    except subprocess.TimeoutExpired:
        return None, None
    i = l = None
    for line in r.stdout.splitlines() + r.stderr.splitlines():
        m = re.search(r'; .* prog \d+/\d+: (\d+) instr,', line)
        if m:
            i = int(m.group(1))
        m = re.search(r'; .* prog \d+/\d+: .*?(-?\d+) loops', line)
        if m:
            l = int(m.group(1))
    return (i, l) if r.returncode == 0 else (None, None)


def main():
    ir3 = sys.argv[1]
    with tempfile.TemporaryDirectory() as work:
        for n, (op, body) in enumerate(OPS):
            ll, bc = os.path.join(work, "%d.ll" % n), os.path.join(work, "%d.bc" % n)
            with open(ll, "w") as f:
                f.write(HEAD + body + TAIL)
            if subprocess.run(["llvm-as", "-o", bc, ll], capture_output=True).returncode:
                print("%s\t-\t-\t-\t-" % op)
                continue
            (i0, l0), (i1, l1) = compile_one(ir3, bc, False), compile_one(ir3, bc, True)
            s = lambda x: "-" if x is None else str(x)  # noqa: E731
            print("%s\t%s\t%s\t%s\t%s" % (op, s(i0), s(i1), s(l0), s(l1)), flush=True)


if __name__ == "__main__":
    main()
