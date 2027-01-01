; SPDX-License-Identifier: MIT
; isam_read.ll's fragment stage: a read-only device buffer, and the last texture a graphics stage can have.
;
;     fragment float4 isam_read_fs(float4 pos [[position]], device const float2 *words [[buffer(0)]],
;                                  texture2d<float, access::read> in [[texture(15)]]) {
;         return words[uint(pos.x)].xyxy + in.read(uint2(0)); }
source_filename = "isam_read_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, i32, i32)
declare i32 @air.convert.u.i32.f.f32(float)

define <4 x float> @isam_read_fs(<4 x float> %pos, ptr addrspace(1) %words, ptr addrspace(1) %in) {
  %x = extractelement <4 x float> %pos, i32 0
  %n = call i32 @air.convert.u.i32.f.f32(float %x)
  %i = zext i32 %n to i64
  %p = getelementptr inbounds <2 x float>, ptr addrspace(1) %words, i64 %i
  %l = load <2 x float>, ptr addrspace(1) %p, align 8
  %v = shufflevector <2 x float> %l, <2 x float> undef, <4 x i32> <i32 0, i32 1, i32 0, i32 1>
  %r = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %in, <2 x i32> zeroinitializer, i32 0, i32 0)
  %t = extractvalue { <4 x float>, i8 } %r, 0
  %s = fadd <4 x float> %v, %t
  ret <4 x float> %s
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @isam_read_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"float2", !"air.arg_name", !"words"}
!8 = !{i32 2, !"air.texture", !"air.location_index", i32 15, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"in"}
