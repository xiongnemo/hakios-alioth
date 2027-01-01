; SPDX-License-Identifier: MIT
; isam_read.ll's vertex stage: vertices pulled out of a read-only device buffer.
;
;     vertex float4 isam_read_vs(uint vid [[vertex_id]], device const float2 *words [[buffer(0)]]) {
;         return float4(words[vid], 0, 1); }
source_filename = "isam_read_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @isam_read_vs(i32 %vid, ptr addrspace(1) %words) {
  %i = zext i32 %vid to i64
  %p = getelementptr inbounds <2 x float>, ptr addrspace(1) %words, i64 %i
  %l = load <2 x float>, ptr addrspace(1) %p, align 8
  %v = shufflevector <2 x float> %l, <2 x float> <float 0.0, float 1.0>, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  ret <4 x float> %v
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}
!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @isam_read_vs, !3, !5}
!3 = !{!4}
!4 = !{!"air.position", !"air.arg_type_name", !"float4"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"float2", !"air.arg_name", !"words"}
