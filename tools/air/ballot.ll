; (the K40's, W10 P3.2) Metal's 64-bit SIMD-group votes -- simd_ballot, and simd_active_threads_mask in divergent
; code -- run on llvmpipe by tools/air/kernelref.py --suite and checked by kernelchecks.py against the width the
; kernel reports: bit j of the vote is lane j's (j below the width), and no bit at or above the width is set. On the
; Adreno such a shader is held to one 64-lane wave (air_intrinsics.c ballot64, ir3-wavesize-require.patch), so the
; vote holds every lane there.
;
;     kernel void bl(device uint *out [[buffer(0)]], uint t [[thread_position_in_grid]],
;                    ushort lane [[thread_index_in_simdgroup]], ushort w [[threads_per_simdgroup]]) {
;         device uint *o = out + 6 * t;
;         o[0] = lane; o[1] = w;
;         ulong v = simd_vote::vote_t(simd_ballot(t % 3 == 0));
;         o[2] = uint(v); o[3] = uint(v >> 32);
;         if (t % 5 != 2) {
;             ulong a = simd_vote::vote_t(simd_active_threads_mask());
;             o[4] = uint(a); o[5] = uint(a >> 32);
;         }
;     }
source_filename = "bl"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare i64 @air.simd_ballot.i64(i1) local_unnamed_addr
declare i64 @air.simd_active_threads_mask.i64() local_unnamed_addr

define void @bl(ptr addrspace(1) %0, i32 %t, i16 %lane, i16 %w) local_unnamed_addr {
  %b = mul i32 %t, 6
  %bw = zext i32 %b to i64
  %o0 = getelementptr inbounds i32, ptr addrspace(1) %0, i64 %bw
  %l = zext i16 %lane to i32
  store i32 %l, ptr addrspace(1) %o0, align 4
  %o1 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 1
  %wz = zext i16 %w to i32
  store i32 %wz, ptr addrspace(1) %o1, align 4
  %t3 = urem i32 %t, 3
  %c = icmp eq i32 %t3, 0
  %v = tail call i64 @air.simd_ballot.i64(i1 %c)
  %vlo = trunc i64 %v to i32
  %vsh = lshr i64 %v, 32
  %vhi = trunc i64 %vsh to i32
  %o2 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 2
  store i32 %vlo, ptr addrspace(1) %o2, align 4
  %o3 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 3
  store i32 %vhi, ptr addrspace(1) %o3, align 4
  %t5 = urem i32 %t, 5
  %in = icmp ne i32 %t5, 2
  br i1 %in, label %act, label %done

act:
  %a = tail call i64 @air.simd_active_threads_mask.i64()
  %alo = trunc i64 %a to i32
  %ash = lshr i64 %a, 32
  %ahi = trunc i64 %ash to i32
  %o4 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 4
  store i32 %alo, ptr addrspace(1) %o4, align 4
  %o5 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 5
  store i32 %ahi, ptr addrspace(1) %o5, align 4
  br label %done

done:
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @bl, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!7 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.thread_index_in_simdgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"lane"}
!9 = !{i32 3, !"air.threads_per_simdgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"w"}
