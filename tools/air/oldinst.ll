; (2026-12-22, issue #17) For tools/air/oldmeta.sh: a kernel whose every buffer pointer points to a uint, so that
; tools/air/oldmeta.py --typed 1,2 can make them typed pointers (as LLVM 3.5's were) and --insts can write its GEPs,
; loads and stores the way LLVM did before 3.7: GEP_OLD (%o), INBOUNDS_GEP_OLD (%a, %b), loads without their
; explicit type, and STORE_OLD -- whose value, %sum, is a forward reference (%tail comes before the block that
; defines it), which STORE_OLD carries without a type. out[t] = in[t] + in[t + 8].
;
;     kernel void oi(uint t [[thread_position_in_grid]], device uint *out [[buffer(0)]],
;                    constant uint *in [[buffer(1)]]) { out[t] = in[t] + in[t + 8]; }
source_filename = "oi"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

define void @oi(i32 %t, ptr addrspace(1) %out, ptr addrspace(2) %in) local_unnamed_addr {
  %ti = zext i32 %t to i64
  br label %load
tail:
  %o = getelementptr i32, ptr addrspace(1) %out, i64 %ti
  store i32 %sum, ptr addrspace(1) %o, align 4
  ret void
load:
  %a = getelementptr inbounds i32, ptr addrspace(2) %in, i64 %ti
  %x = load i32, ptr addrspace(2) %a, align 4
  %t8 = add i64 %ti, 8
  %b = getelementptr inbounds i32, ptr addrspace(2) %in, i64 %t8
  %y = load i32, ptr addrspace(2) %b, align 4
  %sum = add i32 %x, %y
  br label %tail
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @oi, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!8 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 64, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
