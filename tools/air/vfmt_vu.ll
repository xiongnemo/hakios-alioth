; (the K40's, 2026-12-19, issue #11) tools/air/vfmt_vf.ll with a uint2 [[attribute(1)]], turned into floats in the
; shader: an integer member is fed only by an integer format of its own signedness (UChar2 0..255 yes; Char2 and
; UChar2Normalized refused by name). air_metal_test --vertex-formats.
source_filename = "vfmt_vu"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

define <{ <4 x float>, <2 x float> }> @vfmt_uint2(<4 x float> %position, <2 x i32> %value) local_unnamed_addr {
  %f = uitofp <2 x i32> %value to <2 x float>
  %1 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %position, 0
  %2 = insertvalue <{ <4 x float>, <2 x float> }> %1, <2 x float> %f, 1
  ret <{ <4 x float>, <2 x float> }> %2
}

!llvm.module.flags = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!air.vertex = !{!3}
!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @vfmt_uint2, !4, !7}
!4 = !{!5, !6}
!5 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!6 = !{!"air.vertex_output", !"user(locn0)", !"air.arg_type_name", !"float2", !"air.arg_name", !"value"}
!7 = !{!8, !9}
!8 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!9 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"uint2", !"air.arg_name", !"value"}
