; (2026-12-22) System Check's Scene, build 40, "the uber pass's pieces": a fragment function whose texture is at index 0
; and whose sampler is at index 1 (setFragmentSamplerState:atIndex:1, nothing at 0), sampling once at its varying as it
; is -- the sample ir3 turns into a pre-fetch before the shader starts (SP_FS_PREFETCH_CMD) -- and once at an offset
; from it, written to a float attachment unclamped (x 4: above 1 on purpose). Checked by tools/air/sampler_gap.sh.
;
;     fragment float4 sg(float2 uv [[user(locn0)]], sampler s [[sampler(1)]], texture2d<float> t [[texture(0)]]) {
;         return float4(t.sample(s, uv).x, t.sample(s, uv + 0.25).y, 4.0 * t.sample(s, uv).z, 1.0); }
source_filename = "sampler_gap_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) nocapture readonly, ptr addrspace(2) nocapture readonly, <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @sg(<2 x float> %uv, ptr addrspace(2) %s, ptr addrspace(1) %t) local_unnamed_addr {
  %a = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %av = extractvalue { <4 x float>, i8 } %a, 0
  %uv2 = fadd <2 x float> %uv, <float 0.25, float 0.25>
  %b = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv2, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %bv = extractvalue { <4 x float>, i8 } %b, 0
  %x = extractelement <4 x float> %av, i32 0
  %y = extractelement <4 x float> %bv, i32 1
  %z0 = extractelement <4 x float> %av, i32 2
  %z = fmul float %z0, 4.0
  %r0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i32 0
  %r1 = insertelement <4 x float> %r0, float %y, i32 1
  %r2 = insertelement <4 x float> %r1, float %z, i32 2
  ret <4 x float> %r2
}

!llvm.module.flags = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!air.fragment = !{!3}
!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @sg, !4, !6}
!4 = !{!5}
!5 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!6 = !{!7, !8, !9}
!7 = !{i32 0, !"air.fragment_input", !"user(locn0)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!8 = !{i32 1, !"air.sampler", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!9 = !{i32 2, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
