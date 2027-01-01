; SPDX-License-Identifier: MIT
; The fragment stage that writes what isam_read_fs.ll and isam_read_vs.ll read in the next draw of the same pass.
;
;     fragment float4 isam_write_fs(float4 pos [[position]], device float4 *words [[buffer(0)]]) {
;         words[uint(pos.x)] = pos; return pos; }
source_filename = "isam_write_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare i32 @air.convert.u.i32.f.f32(float)

define <4 x float> @isam_write_fs(<4 x float> %pos, ptr addrspace(1) %words) {
  %x = extractelement <4 x float> %pos, i32 0
  %n = call i32 @air.convert.u.i32.f.f32(float %x)
  %i = zext i32 %n to i64
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %words, i64 %i
  store <4 x float> %pos, ptr addrspace(1) %p, align 16
  ret <4 x float> %pos
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}
!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @isam_write_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"words"}
