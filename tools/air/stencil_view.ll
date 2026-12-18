; (the K40's, 12-18) The stencil aspect of a depth/stencil texture, read through a view as a texture2d<uint>: Unity's
; URP makes an MTLPixelFormatX32_Stencil8 view (261) of every Depth32Float_Stencil8 target, which the library refused
; until 12-18 ("a view as MTLPixelFormat 261, which has no translation here"; Yamanote Rush, the 12-18 night).
; tools/air/kernelref.py --suite runs it on softpipe through kernelrun's z: resource -- a Depth32Float_Stencil8 2D array
; whose slices are cleared to depth 0.25 and a stencil each, one slice viewed as X32_Stencil8 -- and
; tools/air/kernelchecks.py checks it (stencil_view): thread (x, y) writes the four channels it read at (x, y), and
; .r must be the slice's stencil.
;
;     kernel void sv(texture2d<uint, access::read> t [[texture(0)]], device uint *out [[buffer(0)]],
;                    uint2 p [[thread_position_in_grid]]) {
;         uint4 s = t.read(p); uint i = 4 * (p.y * 4 + p.x);
;         out[i] = s.r; out[i + 1] = s.g; out[i + 2] = s.b; out[i + 3] = s.a; }
source_filename = "sv"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @sv(ptr addrspace(1) %t, ptr addrspace(1) %out, <2 x i32> %p) local_unnamed_addr {
  %r = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t, <2 x i32> %p, i32 0, i32 0)
  %v = extractvalue { <4 x i32>, i8 } %r, 0
  %x = extractelement <2 x i32> %p, i32 0
  %y = extractelement <2 x i32> %p, i32 1
  %row = shl i32 %y, 2
  %at = add i32 %row, %x
  %i0 = shl i32 %at, 2
  %w0 = zext i32 %i0 to i64
  %c0 = extractelement <4 x i32> %v, i32 0
  %o0 = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %w0
  store i32 %c0, ptr addrspace(1) %o0, align 4
  %w1 = add i64 %w0, 1
  %c1 = extractelement <4 x i32> %v, i32 1
  %o1 = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %w1
  store i32 %c1, ptr addrspace(1) %o1, align 4
  %w2 = add i64 %w0, 2
  %c2 = extractelement <4 x i32> %v, i32 2
  %o2 = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %w2
  store i32 %c2, ptr addrspace(1) %o2, align 4
  %w3 = add i64 %w0, 3
  %c3 = extractelement <4 x i32> %v, i32 3
  %o3 = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %w3
  store i32 %c3, ptr addrspace(1) %o3, align 4
  ret void
}

declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, i32, i32) local_unnamed_addr

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @sv, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<uint, access::read>", !"air.arg_name", !"t"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!8 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"p"}
