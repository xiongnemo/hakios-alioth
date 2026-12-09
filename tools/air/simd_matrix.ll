; (the K40's, W10 P3.3) Metal's simdgroup_matrix on one 32-lane SIMD-group: load (plain and transposed), init_diag,
; init_filled, multiply_accumulate in float and half, store -- translated on the 32-lane model (air_ctx.simd32) and
; run through libhakios.air by tools/air/kernelref.py --suite. llvmpipe's SIMD-group is 8 lanes, so a 32-lane matrix
; cannot be exact there: the run shows the translation makes a pipeline that runs, kernelchecks.py's model checks the
; layout and the arithmetic the translation uses (ULP bound in float, a tolerance in half), and the phone checks the
; answer (System Check metal.simdmatrix).
;
;     kernel void mm(device float *A [[buffer(0)]], device float *B [[buffer(1)]], device float *C [[buffer(2)]],
;                    device float *D [[buffer(3)]], device half *H [[buffer(4)]]) {
;         simdgroup_float8x8 a, b, c;
;         simdgroup_load(a, A); simdgroup_load(b, B, 8, ulong2(0), true); simdgroup_load(c, C);
;         simdgroup_float8x8 d; simdgroup_multiply_accumulate(d, a, b, c); simdgroup_store(d, D);   // A B^T + C
;         simdgroup_float8x8 e(2.0f), f; simdgroup_multiply_accumulate(f, e, a, c); simdgroup_store(f, D + 64);
;         simdgroup_half8x8 h, g; simdgroup_load(h, H);
;         simdgroup_multiply_accumulate(g, h, h, make_filled_simdgroup_matrix<half, 8>(0.5h));
;         simdgroup_store(g, H + 64);                                                               // H H + 0.5
;     }
source_filename = "mm"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare <64 x float> @air.simdgroup_matrix_8x8_load.v64f32.p1f32(ptr addrspace(1), i64, <2 x i64>, i1) local_unnamed_addr
declare <64 x half> @air.simdgroup_matrix_8x8_load.v64f16.p1f16(ptr addrspace(1), i64, <2 x i64>, i1) local_unnamed_addr
declare void @air.simdgroup_matrix_8x8_store.v64f32.p1f32(<64 x float>, ptr addrspace(1), i64, <2 x i64>, i1) local_unnamed_addr
declare void @air.simdgroup_matrix_8x8_store.v64f16.p1f16(<64 x half>, ptr addrspace(1), i64, <2 x i64>, i1) local_unnamed_addr
declare <64 x float> @air.simdgroup_matrix_8x8_multiply_accumulate.v64f32.v64f32.v64f32.v64f32(<64 x float>, <64 x float>, <64 x float>) local_unnamed_addr
declare <64 x half> @air.simdgroup_matrix_8x8_multiply_accumulate.v64f16.v64f16.v64f16.v64f16(<64 x half>, <64 x half>, <64 x half>) local_unnamed_addr
declare <64 x float> @air.simdgroup_matrix_8x8_init_diag.v64f32.f32(float) local_unnamed_addr
declare <64 x half> @air.simdgroup_matrix_8x8_init_filled.v64f16.f16(half) local_unnamed_addr

define void @mm(ptr addrspace(1) %A, ptr addrspace(1) %B, ptr addrspace(1) %C, ptr addrspace(1) %D, ptr addrspace(1) %H) local_unnamed_addr {
  %a = tail call <64 x float> @air.simdgroup_matrix_8x8_load.v64f32.p1f32(ptr addrspace(1) %A, i64 8, <2 x i64> zeroinitializer, i1 false)
  %b = tail call <64 x float> @air.simdgroup_matrix_8x8_load.v64f32.p1f32(ptr addrspace(1) %B, i64 8, <2 x i64> zeroinitializer, i1 true)
  %c = tail call <64 x float> @air.simdgroup_matrix_8x8_load.v64f32.p1f32(ptr addrspace(1) %C, i64 8, <2 x i64> zeroinitializer, i1 false)
  %d = tail call fast <64 x float> @air.simdgroup_matrix_8x8_multiply_accumulate.v64f32.v64f32.v64f32.v64f32(<64 x float> %a, <64 x float> %b, <64 x float> %c)
  tail call void @air.simdgroup_matrix_8x8_store.v64f32.p1f32(<64 x float> %d, ptr addrspace(1) %D, i64 8, <2 x i64> zeroinitializer, i1 false)
  %e = tail call <64 x float> @air.simdgroup_matrix_8x8_init_diag.v64f32.f32(float 2.0)
  %f = tail call fast <64 x float> @air.simdgroup_matrix_8x8_multiply_accumulate.v64f32.v64f32.v64f32.v64f32(<64 x float> %e, <64 x float> %a, <64 x float> %c)
  %D64 = getelementptr inbounds float, ptr addrspace(1) %D, i64 64
  tail call void @air.simdgroup_matrix_8x8_store.v64f32.p1f32(<64 x float> %f, ptr addrspace(1) %D64, i64 8, <2 x i64> zeroinitializer, i1 false)
  %h = tail call <64 x half> @air.simdgroup_matrix_8x8_load.v64f16.p1f16(ptr addrspace(1) %H, i64 8, <2 x i64> zeroinitializer, i1 false)
  %half = tail call <64 x half> @air.simdgroup_matrix_8x8_init_filled.v64f16.f16(half 0xH3800)
  %g = tail call fast <64 x half> @air.simdgroup_matrix_8x8_multiply_accumulate.v64f16.v64f16.v64f16.v64f16(<64 x half> %h, <64 x half> %h, <64 x half> %half)
  %H64 = getelementptr inbounds half, ptr addrspace(1) %H, i64 64
  tail call void @air.simdgroup_matrix_8x8_store.v64f16.p1f16(<64 x half> %g, ptr addrspace(1) %H64, i64 8, <2 x i64> zeroinitializer, i1 false)
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @mm, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8, !9, !10}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"A"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"B"}
!8 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"C"}
!9 = !{i32 3, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"D"}
!10 = !{i32 4, !"air.buffer", !"air.location_index", i32 4, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"half", !"air.arg_name", !"H"}
