; (2026-12-22) the vertex half of a varying of every width and interpolation, for boot-arg metal_vs_out32=1 (on by
; default): a 16-bit output is stored as 32 bits (air_finalize.c widen_vs_outputs16), and the fragment half
; (varyings16_fs.ll) must read each one at the width it was stored -- System Check's Scene test had a [[flat]] half4
; arrive as its 32-bit floats' two halves (0.5 -> R 0, G 1.75). Both stages through the PC's ir3_compiler:
; tools/air/varyings16.sh.
;
;     struct out { float4 p [[position]]; half4 hf [[flat]]; half4 hs; float4 ff [[flat]]; half2 h2 [[flat]];
;                  half3 h3s; half3 h3f [[flat]]; short sf [[flat]]; int i [[flat]]; float2 fs; };
;     vertex out v16(uint vid [[vertex_id]]) { ... constants, one per component ... }
source_filename = "varyings16_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

%out = type <{ <4 x float>, <4 x half>, <4 x half>, <4 x float>, <2 x half>, <3 x half>, <3 x half>, i16, i32, <2 x float> }>

define %out @v16(i32 %vid) local_unnamed_addr {
  %f = uitofp i32 %vid to float
  %p = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %f, i32 0
  %h = fptrunc float %f to half
  %hf = insertelement <4 x half> <half 0xH3800, half 0xH3400, half 0xH3000, half 0xH3C00>, half %h, i32 3
  %hs = insertelement <4 x half> <half 0xH3C00, half 0xH3800, half 0xH3400, half 0xH3000>, half %h, i32 3
  %ff = insertelement <4 x float> <float 0.5, float 0.25, float 0.125, float 1.0>, float %f, i32 3
  %h2 = insertelement <2 x half> <half 0xH4000, half 0xH4200>, half %h, i32 1
  %h3s = insertelement <3 x half> <half 0xH3800, half 0xH3800, half 0xH3800>, half %h, i32 2
  %h3f = insertelement <3 x half> <half 0xH3400, half 0xH3400, half 0xH3400>, half %h, i32 2
  %t = trunc i32 %vid to i16
  %sf = sub i16 -3, %t
  %i = sub i32 -70000, %vid
  %fs = insertelement <2 x float> <float 0.75, float 0.75>, float %f, i32 1
  %r0 = insertvalue %out undef, <4 x float> %p, 0
  %r1 = insertvalue %out %r0, <4 x half> %hf, 1
  %r2 = insertvalue %out %r1, <4 x half> %hs, 2
  %r3 = insertvalue %out %r2, <4 x float> %ff, 3
  %r4 = insertvalue %out %r3, <2 x half> %h2, 4
  %r5 = insertvalue %out %r4, <3 x half> %h3s, 5
  %r6 = insertvalue %out %r5, <3 x half> %h3f, 6
  %r7 = insertvalue %out %r6, i16 %sf, 7
  %r8 = insertvalue %out %r7, i32 %i, 8
  %r9 = insertvalue %out %r8, <2 x float> %fs, 9
  ret %out %r9
}

!llvm.module.flags = !{!0}
!air.version = !{!1}
!air.language_version = !{!2}
!air.vertex = !{!3}
!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @v16, !4, !15}
!4 = !{!5, !6, !7, !8, !9, !10, !11, !12, !13, !14}
!5 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}
!6 = !{!"air.vertex_output", !"user(locn0)", !"air.arg_type_name", !"half4", !"air.arg_name", !"hf"}
!7 = !{!"air.vertex_output", !"user(locn1)", !"air.arg_type_name", !"half4", !"air.arg_name", !"hs"}
!8 = !{!"air.vertex_output", !"user(locn2)", !"air.arg_type_name", !"float4", !"air.arg_name", !"ff"}
!9 = !{!"air.vertex_output", !"user(locn3)", !"air.arg_type_name", !"half2", !"air.arg_name", !"h2"}
!10 = !{!"air.vertex_output", !"user(locn4)", !"air.arg_type_name", !"half3", !"air.arg_name", !"h3s"}
!11 = !{!"air.vertex_output", !"user(locn5)", !"air.arg_type_name", !"half3", !"air.arg_name", !"h3f"}
!12 = !{!"air.vertex_output", !"user(locn6)", !"air.arg_type_name", !"short", !"air.arg_name", !"sf"}
!13 = !{!"air.vertex_output", !"user(locn7)", !"air.arg_type_name", !"int", !"air.arg_name", !"i"}
!14 = !{!"air.vertex_output", !"user(locn8)", !"air.arg_type_name", !"float2", !"air.arg_name", !"fs"}
!15 = !{!16}
!16 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
