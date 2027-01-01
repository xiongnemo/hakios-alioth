; SPDX-License-Identifier: MIT
; The kernel that writes what isam_read.ll reads next in the same batch.
;
;     kernel void isam_write(device uint *words [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
;         words[gid.x] = gid.x; }
source_filename = "isam_write"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @isam_write(ptr addrspace(1) %words, <2 x i32> %gid) {
  %x = extractelement <2 x i32> %gid, i32 0
  %i = zext i32 %x to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %words, i64 %i
  store i32 %x, ptr addrspace(1) %p, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @isam_write, !3, !4}
!3 = !{}
!4 = !{!5, !6}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"words"}
!6 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
