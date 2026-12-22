; (2026-12-22) the fragment half of tools/air/varyings16_vs.ll: every varying read, at its own width and
; interpolation, and summed per channel into an RGBA32Float attachment so that none of them is dead.
;
;     fragment float4 f16(out in [[stage_in]]) -- hf, h2, h3f, sf, i, ff flat; hs, h3s, fs smooth
source_filename = "varyings16_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

define <4 x float> @f16(<4 x half> %hf, <4 x half> %hs, <4 x float> %ff, <2 x half> %h2, <3 x half> %h3s,
                        <3 x half> %h3f, i16 %sf, i32 %i, <2 x float> %fs) local_unnamed_addr {
  %hf32 = fpext <4 x half> %hf to <4 x float>
  %hs32 = fpext <4 x half> %hs to <4 x float>
  %h232 = fpext <2 x half> %h2 to <2 x float>
  %h3s32 = fpext <3 x half> %h3s to <3 x float>
  %h3f32 = fpext <3 x half> %h3f to <3 x float>
  %sff = sitofp i16 %sf to float
  %iff = sitofp i32 %i to float
  %a0 = extractelement <4 x float> %hf32, i32 0
  %a1 = extractelement <4 x float> %hf32, i32 1
  %a2 = extractelement <4 x float> %hf32, i32 2
  %a3 = extractelement <4 x float> %hf32, i32 3
  %b0 = extractelement <4 x float> %hs32, i32 0
  %b1 = extractelement <4 x float> %hs32, i32 1
  %b2 = extractelement <4 x float> %hs32, i32 2
  %b3 = extractelement <4 x float> %hs32, i32 3
  %c0 = extractelement <4 x float> %ff, i32 0
  %c1 = extractelement <4 x float> %ff, i32 1
  %c2 = extractelement <4 x float> %ff, i32 2
  %c3 = extractelement <4 x float> %ff, i32 3
  %d0 = extractelement <2 x float> %h232, i32 0
  %d1 = extractelement <2 x float> %h232, i32 1
  %e0 = extractelement <3 x float> %h3s32, i32 0
  %e1 = extractelement <3 x float> %h3s32, i32 1
  %e2 = extractelement <3 x float> %h3s32, i32 2
  %g0 = extractelement <3 x float> %h3f32, i32 0
  %g1 = extractelement <3 x float> %h3f32, i32 1
  %g2 = extractelement <3 x float> %h3f32, i32 2
  %k0 = extractelement <2 x float> %fs, i32 0
  %k1 = extractelement <2 x float> %fs, i32 1
  %x1 = fadd float %a0, %b0
  %x2 = fadd float %x1, %c0
  %x3 = fadd float %x2, %d0
  %x4 = fadd float %x3, %e0
  %x5 = fadd float %x4, %g0
  %x = fadd float %x5, %sff
  %y1 = fadd float %a1, %b1
  %y2 = fadd float %y1, %c1
  %y3 = fadd float %y2, %d1
  %y4 = fadd float %y3, %e1
  %y5 = fadd float %y4, %g1
  %y = fadd float %y5, %iff
  %z1 = fadd float %a2, %b2
  %z2 = fadd float %z1, %c2
  %z3 = fadd float %z2, %e2
  %z4 = fadd float %z3, %g2
  %z = fadd float %z4, %k0
  %w1 = fadd float %a3, %b3
  %w2 = fadd float %w1, %c3
  %w = fadd float %w2, %k1
  %r0 = insertelement <4 x float> undef, float %x, i32 0
  %r1 = insertelement <4 x float> %r0, float %y, i32 1
  %r2 = insertelement <4 x float> %r1, float %z, i32 2
  %r3 = insertelement <4 x float> %r2, float %w, i32 3
  ret <4 x float> %r3
}

!llvm.module.flags = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!air.fragment = !{!3}
!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @f16, !4, !6}
!4 = !{!5}
!5 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!6 = !{!7, !8, !9, !10, !11, !12, !13, !14, !15}
!7 = !{i32 0, !"air.fragment_input", !"user(locn0)", !"air.flat", !"air.arg_type_name", !"half4", !"air.arg_name", !"hf"}
!8 = !{i32 1, !"air.fragment_input", !"user(locn1)", !"air.center", !"air.perspective", !"air.arg_type_name", !"half4", !"air.arg_name", !"hs"}
!9 = !{i32 2, !"air.fragment_input", !"user(locn2)", !"air.flat", !"air.arg_type_name", !"float4", !"air.arg_name", !"ff"}
!10 = !{i32 3, !"air.fragment_input", !"user(locn3)", !"air.flat", !"air.arg_type_name", !"half2", !"air.arg_name", !"h2"}
!11 = !{i32 4, !"air.fragment_input", !"user(locn4)", !"air.center", !"air.perspective", !"air.arg_type_name", !"half3", !"air.arg_name", !"h3s"}
!12 = !{i32 5, !"air.fragment_input", !"user(locn5)", !"air.flat", !"air.arg_type_name", !"half3", !"air.arg_name", !"h3f"}
!13 = !{i32 6, !"air.fragment_input", !"user(locn6)", !"air.flat", !"air.arg_type_name", !"short", !"air.arg_name", !"sf"}
!14 = !{i32 7, !"air.fragment_input", !"user(locn7)", !"air.flat", !"air.arg_type_name", !"int", !"air.arg_name", !"i"}
!15 = !{i32 8, !"air.fragment_input", !"user(locn8)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"fs"}
