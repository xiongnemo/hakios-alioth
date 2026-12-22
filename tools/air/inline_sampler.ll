; (2026-12-22) Inline `constexpr sampler`s -- the word's address code 0 with an opaque border, and the two-word form --
; sampled inside a texture and outside it. The words are the ones steelbrain/metal2vulkan measured out of Apple's metal
; frontend (metal2vulkan-air src/abi/sampler.rs and its tests, at a9bfbf40), written by hand here:
;   s0  sampler(address::clamp_to_border, border_color::opaque_white)   0x827bff0000080000 (one word, bit 63)
;   s1  the same with border_color::opaque_black and bias(2.0f)         [0x017bff0000080000, 0x4000] (two words)
;   s2  sampler(address::clamp_to_zero)                                  0x807bff0000080000
;   s3  sampler() -- clamp_to_edge, the default                          0x807bff0000080049
; Until 2026-12-22 s0 decoded as clamp_to_zero (transparent black outside) and s1 was refused.
;
;     kernel void is(texture2d<float, access::sample> tk [[texture(k)]] for k = 0..3, (t0 named t)
;                    device float4 *out [[buffer(0)]]) {
;         out[2 * k] = tk.sample(sk, float2(0.5, 0.5), level(0));     // inside: the texel, for every k
;         out[2 * k + 1] = tk.sample(sk, float2(-0.5, 0.5), level(0)); // outside: what sk's address mode reads
;     }                                                                 // for k = 0..3
; Sampler k (the frontend numbers the inline samplers 0..3 in order) samples texture k: softpipe's TGSI TEX takes its
; texture from the sampler's unit (known-limits.tsv "one sampler unit"), so each pair shares an index here.
;
; tools/air/kernelref.py --suite runs it on softpipe through kernelrun (the library's own inline samplers: air_metal.c
; bind_stage, own_sampler_extras) with every texel of four 4x4 RGBA8Unorm textures (0x40, 0x80, 0xc0, 0x20), and
; tools/air/kernelchecks.py checks it (inline_sampler): outside, s0 reads (1, 1, 1, 1), s1 (0, 0, 0, 1),
; s2 (0, 0, 0, 0), s3 the texel. tools/air/inline_sampler.sh checks how air2nir decodes the four (AIR_SAMPLERS=1
; air2nir --interface) and that it refuses words Apple's encoder does not write (this file with s0's word replaced).
source_filename = "inline_sampler"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@__air_sampler_state = internal addrspace(2) constant i64 -9044355051177902080, align 8
@__air_sampler_state.1 = internal addrspace(2) constant [2 x i64] [i64 106959391638945792, i64 16384], align 8
@__air_sampler_state.2 = internal addrspace(2) constant i64 -9188470239253757952, align 8
@__air_sampler_state.3 = internal addrspace(2) constant i64 -9188470239253757879, align 8

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) nocapture readonly, ptr addrspace(2) nocapture readonly, <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define void @is(ptr addrspace(1) %t, ptr addrspace(1) %t1, ptr addrspace(1) %t2, ptr addrspace(1) %t3, ptr addrspace(1) %out) local_unnamed_addr {
  %r0 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float 5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v0 = extractvalue { <4 x float>, i8 } %r0, 0
  store <4 x float> %v0, ptr addrspace(1) %out, align 16
  %r1 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) @__air_sampler_state, <2 x float> <float -5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v1 = extractvalue { <4 x float>, i8 } %r1, 0
  %p1 = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 1
  store <4 x float> %v1, ptr addrspace(1) %p1, align 16
  %r2 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t1, ptr addrspace(2) @__air_sampler_state.1, <2 x float> <float 5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v2 = extractvalue { <4 x float>, i8 } %r2, 0
  %p2 = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 2
  store <4 x float> %v2, ptr addrspace(1) %p2, align 16
  %r3 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t1, ptr addrspace(2) @__air_sampler_state.1, <2 x float> <float -5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v3 = extractvalue { <4 x float>, i8 } %r3, 0
  %p3 = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 3
  store <4 x float> %v3, ptr addrspace(1) %p3, align 16
  %r4 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t2, ptr addrspace(2) @__air_sampler_state.2, <2 x float> <float 5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v4 = extractvalue { <4 x float>, i8 } %r4, 0
  %p4 = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 4
  store <4 x float> %v4, ptr addrspace(1) %p4, align 16
  %r5 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t2, ptr addrspace(2) @__air_sampler_state.2, <2 x float> <float -5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v5 = extractvalue { <4 x float>, i8 } %r5, 0
  %p5 = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 5
  store <4 x float> %v5, ptr addrspace(1) %p5, align 16
  %r6 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t3, ptr addrspace(2) @__air_sampler_state.3, <2 x float> <float 5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v6 = extractvalue { <4 x float>, i8 } %r6, 0
  %p6 = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 6
  store <4 x float> %v6, ptr addrspace(1) %p6, align 16
  %r7 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t3, ptr addrspace(2) @__air_sampler_state.3, <2 x float> <float -5.000000e-01, float 5.000000e-01>, i1 true, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v7 = extractvalue { <4 x float>, i8 } %r7, 0
  %p7 = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 7
  store <4 x float> %v7, ptr addrspace(1) %p7, align 16
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @is, !4, !5}
!4 = !{}
!5 = !{!6, !8, !9, !10, !7}
!6 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!8 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t1"}
!9 = !{i32 2, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t2"}
!10 = !{i32 3, !"air.texture", !"air.location_index", i32 3, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t3"}
!7 = !{i32 4, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
