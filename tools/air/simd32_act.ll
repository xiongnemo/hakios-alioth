; (W10 P3.5) ACT's icp_pass_* pattern -- a SIMD-group sum by an xor tree with the group's width written in, then the
; group's first lane stores it at its SIMD-group's place -- scaled to the cluster metal-check runs boot-arg
; metal_simd32=1's model at: ACT's tree starts at 16 (a 32-lane group), this one at 2 (a 4-lane group:
; HAKIOS_AIR_SIMD32_LANES=4 inside llvmpipe's 8 lanes). With the implementation's SIMD-group, wider than the tree
; (llvmpipe's 8; the Adreno's 64 or 128 for ACT's 32), each group's first lane stores the sum of its first 4 (32) lanes
; and the rest are lost; with the model each 4-lane (32-lane) cluster is a SIMD-group and every sum is whole.
; tools/air/kernelref.py --suite runs it both ways; kernelchecks.py wants the first WRONG (the bug shown) and the
; second right, and its self-test runs ACT's own tree from 16 on a lane-array model at 64 and 128 lanes.
;
;     kernel void act(device uint *part [[buffer(0)]], device uint *ids [[buffer(1)]],
;                     uint t [[thread_position_in_grid]], uint tg [[threadgroup_position_in_grid]],
;                     ushort lane [[thread_index_in_simdgroup]], ushort w [[threads_per_simdgroup]],
;                     ushort sg [[simdgroup_index_in_threadgroup]], ushort nsg [[simdgroups_per_threadgroup]]) {
;         uint v = 3 * t + 1;
;         v += simd_shuffle_xor(v, 2);
;         v += simd_shuffle_xor(v, 1);
;         if (simd_is_first())
;             part[tg * nsg + sg] = v;
;         ids[2 * t] = lane; ids[2 * t + 1] = w;
;     }
source_filename = "act"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare i32 @air.simd_shuffle_xor.u.i32(i32, i16) local_unnamed_addr
declare i1 @air.simd_is_first() local_unnamed_addr

define void @act(ptr addrspace(1) %0, ptr addrspace(1) %1, i32 %t, i32 %tg, i16 %lane, i16 %w, i16 %sg, i16 %nsg) local_unnamed_addr {
  %v3 = mul i32 %t, 3
  %v = add i32 %v3, 1
  %x2 = tail call i32 @air.simd_shuffle_xor.u.i32(i32 %v, i16 2)
  %v2 = add i32 %v, %x2
  %x1 = tail call i32 @air.simd_shuffle_xor.u.i32(i32 %v2, i16 1)
  %v1 = add i32 %v2, %x1
  %first = tail call i1 @air.simd_is_first()
  br i1 %first, label %store, label %ids

store:
  %n = zext i16 %nsg to i32
  %s = zext i16 %sg to i32
  %tn = mul i32 %tg, %n
  %slot = add i32 %tn, %s
  %slotw = zext i32 %slot to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %0, i64 %slotw
  store i32 %v1, ptr addrspace(1) %p, align 4
  br label %ids

ids:
  %b = shl i32 %t, 1
  %bw = zext i32 %b to i64
  %q0 = getelementptr inbounds i32, ptr addrspace(1) %1, i64 %bw
  %l = zext i16 %lane to i32
  store i32 %l, ptr addrspace(1) %q0, align 4
  %q1 = getelementptr inbounds i32, ptr addrspace(1) %q0, i64 1
  %wz = zext i16 %w to i32
  store i32 %wz, ptr addrspace(1) %q1, align 4
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @act, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8, !9, !10, !11, !12, !13}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"part"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"ids"}
!8 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
!9 = !{i32 3, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tg"}
!10 = !{i32 4, !"air.thread_index_in_simdgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"lane"}
!11 = !{i32 5, !"air.threads_per_simdgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"w"}
!12 = !{i32 6, !"air.simdgroup_index_in_threadgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"sg"}
!13 = !{i32 7, !"air.simdgroups_per_threadgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"nsg"}
