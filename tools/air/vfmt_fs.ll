; (the K40's, 2026-12-19, issue #11) the fragment half of tools/air/vfmt_v*.ll: the flat float2 varying written
; out as (x, y, 0, 1) into an RGBA32Float attachment, so a pixel read back is the attribute as the shader got it.
source_filename = "vfmt_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

define <4 x float> @vfmt_frag(<2 x float> %value) local_unnamed_addr {
  %x = extractelement <2 x float> %value, i32 0
  %y = extractelement <2 x float> %value, i32 1
  %a = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i32 0
  %b = insertelement <4 x float> %a, float %y, i32 1
  ret <4 x float> %b
}

!llvm.module.flags = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!air.fragment = !{!3}
!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @vfmt_frag, !4, !6}
!4 = !{!5}
!5 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!6 = !{!7}
!7 = !{i32 0, !"air.fragment_input", !"user(locn0)", !"air.flat", !"air.arg_type_name", !"float2", !"air.arg_name", !"value"}
