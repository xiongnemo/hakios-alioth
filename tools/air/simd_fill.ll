; (the K40's, W10 P3.2) Metal's simd_shuffle_and_fill_down / _up -- with a modulo (the vectors of 4 lanes FRC's
; filter_error_map_SIMD cuts its SIMD-group into) and without one (the plain form passes the SIMD-group's width,
; air.get_simdgroup_size, as FRC's other call does), on a uint and on a half (FRC's type) -- and
; simd_shuffle_rotate_down, run on llvmpipe by tools/air/kernelref.py --suite and checked by kernelchecks.py
; against the width the kernel reports itself: llvmpipe's 8 (or 4) lanes, the Adreno's 64 or 128, Apple's 32 alike.
;
;     kernel void sf(device uint *out [[buffer(0)]], uint t [[thread_position_in_grid]],
;                    ushort lane [[thread_index_in_simdgroup]], ushort w [[threads_per_simdgroup]]) {
;         uint d = 2 * t + 1, f = 1000 + t;
;         device uint *o = out + 8 * t;
;         o[0] = lane; o[1] = w;
;         o[2] = simd_shuffle_and_fill_down(d, f, 3, 4);
;         o[3] = simd_shuffle_and_fill_up(d, f, 1, 4);
;         o[4] = simd_shuffle_and_fill_down(d, f, 5);
;         o[5] = simd_shuffle_and_fill_up(d, f, 2);
;         o[6] = as_type<ushort>(simd_shuffle_and_fill_down(half(t), -half(t), 2, 8));
;         o[7] = simd_shuffle_rotate_down(d, 3);
;     }
source_filename = "sf"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare i32 @air.simd_shuffle_and_fill_down.u.i32(i32, i32, i16, i16) local_unnamed_addr
declare i32 @air.simd_shuffle_and_fill_up.u.i32(i32, i32, i16, i16) local_unnamed_addr
declare half @air.simd_shuffle_and_fill_down.f16(half, half, i16, i16) local_unnamed_addr
declare i32 @air.simd_shuffle_rotate_down.u.i32(i32, i16) local_unnamed_addr
declare i16 @air.get_simdgroup_size.i16() local_unnamed_addr

define void @sf(ptr addrspace(1) %0, i32 %t, i16 %lane, i16 %w) local_unnamed_addr {
  %d0 = shl i32 %t, 1
  %d = or i32 %d0, 1
  %f = add i32 %t, 1000
  %b = shl i32 %t, 3
  %bw = zext i32 %b to i64
  %o0 = getelementptr inbounds i32, ptr addrspace(1) %0, i64 %bw
  %l = zext i16 %lane to i32
  store i32 %l, ptr addrspace(1) %o0, align 4
  %o1 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 1
  %wz = zext i16 %w to i32
  store i32 %wz, ptr addrspace(1) %o1, align 4
  %r2 = tail call i32 @air.simd_shuffle_and_fill_down.u.i32(i32 %d, i32 %f, i16 3, i16 4)
  %o2 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 2
  store i32 %r2, ptr addrspace(1) %o2, align 4
  %r3 = tail call i32 @air.simd_shuffle_and_fill_up.u.i32(i32 %d, i32 %f, i16 1, i16 4)
  %o3 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 3
  store i32 %r3, ptr addrspace(1) %o3, align 4
  %sz = tail call i16 @air.get_simdgroup_size.i16()
  %r4 = tail call i32 @air.simd_shuffle_and_fill_down.u.i32(i32 %d, i32 %f, i16 5, i16 %sz)
  %o4 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 4
  store i32 %r4, ptr addrspace(1) %o4, align 4
  %r5 = tail call i32 @air.simd_shuffle_and_fill_up.u.i32(i32 %d, i32 %f, i16 2, i16 %sz)
  %o5 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 5
  store i32 %r5, ptr addrspace(1) %o5, align 4
  %ht = uitofp i32 %t to half
  %hn = fneg half %ht
  %r6h = tail call fast half @air.simd_shuffle_and_fill_down.f16(half %ht, half %hn, i16 2, i16 8)
  %r6b = bitcast half %r6h to i16
  %r6 = zext i16 %r6b to i32
  %o6 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 6
  store i32 %r6, ptr addrspace(1) %o6, align 4
  %r7 = tail call i32 @air.simd_shuffle_rotate_down.u.i32(i32 %d, i16 3)
  %o7 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 7
  store i32 %r7, ptr addrspace(1) %o7, align 4
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @sf, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8, !9}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!7 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.thread_index_in_simdgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"lane"}
!9 = !{i32 3, !"air.threads_per_simdgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"w"}
