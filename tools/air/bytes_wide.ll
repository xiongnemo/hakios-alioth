; SPDX-License-Identifier: MIT
; Words read and written through a pointer to bytes: one load and one store of four words, wherever the bytes are bound
; (air_ssbo_bytes.h). Run by tools/air/ci/isam-host.py.
;
;     kernel void bytes_wide(device uchar *p [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
;         device uint4 *w = (device uint4 *)(p + 16 * gid.x); *w = *w + 1; }
source_filename = "bytes_wide"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @bytes_wide(ptr addrspace(1) %p, <2 x i32> %gid) {
  %x = extractelement <2 x i32> %gid, i32 0
  %n = shl i32 %x, 4
  %i = zext i32 %n to i64
  %w = getelementptr inbounds i8, ptr addrspace(1) %p, i64 %i
  %v = load <4 x i32>, ptr addrspace(1) %w, align 16
  %s = add <4 x i32> %v, <i32 1, i32 1, i32 1, i32 1>
  store <4 x i32> %s, ptr addrspace(1) %w, align 16
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @bytes_wide, !3, !4}
!3 = !{}
!4 = !{!5, !6}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 1, !"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"uchar", !"air.arg_name", !"p"}
!6 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
