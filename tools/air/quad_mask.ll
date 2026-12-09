; (the K40's, W10 P3.2) Metal's quad-group votes in divergent code -- quad_active_threads_mask (CoreRE's
; fsOverdrawDebug counts a quad's active lanes with it), quad_ballot, quad_is_first and quad_broadcast_first -- run on
; llvmpipe by tools/air/kernelref.py --suite and checked by kernelchecks.py: a quad is four consecutive lanes on every
; machine, so the answer is the same at any SIMD-group width. About one thread in five stays out (a word it leaves
; unwritten keeps the output's 0xFF bytes), scattered so that quads are whole, partial and (rarely) empty.
;
;     kernel void qm(device uint *out [[buffer(0)]], uint t [[thread_position_in_grid]]) {
;         device uint *o = out + 4 * t;
;         if ((t * 7 + 3) % 5 != 0) {
;             o[0] = uint(quad_vote::vote_t(quad_active_threads_mask()));
;             o[1] = uint(quad_vote::vote_t(quad_ballot(t % 3 == 0)));
;             o[2] = quad_is_first();
;             o[3] = quad_broadcast_first(t);
;         }
;     }
source_filename = "qm"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare i16 @air.quad_active_threads_mask() local_unnamed_addr
declare i16 @air.quad_ballot(i1) local_unnamed_addr
declare i1 @air.quad_is_first() local_unnamed_addr
declare i32 @air.quad_broadcast_first.u.i32(i32) local_unnamed_addr

define void @qm(ptr addrspace(1) %0, i32 %t) local_unnamed_addr {
  %m7 = mul i32 %t, 7
  %m73 = add i32 %m7, 3
  %r5 = urem i32 %m73, 5
  %in = icmp ne i32 %r5, 0
  br i1 %in, label %work, label %done

work:
  %b = shl i32 %t, 2
  %bw = zext i32 %b to i64
  %o0 = getelementptr inbounds i32, ptr addrspace(1) %0, i64 %bw
  %am = tail call i16 @air.quad_active_threads_mask()
  %amz = zext i16 %am to i32
  %amm = and i32 %amz, 15
  store i32 %amm, ptr addrspace(1) %o0, align 4
  %t3 = urem i32 %t, 3
  %c = icmp eq i32 %t3, 0
  %bl = tail call i16 @air.quad_ballot(i1 %c)
  %blz = zext i16 %bl to i32
  %blm = and i32 %blz, 15
  %o1 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 1
  store i32 %blm, ptr addrspace(1) %o1, align 4
  %f = tail call i1 @air.quad_is_first()
  %fz = zext i1 %f to i32
  %o2 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 2
  store i32 %fz, ptr addrspace(1) %o2, align 4
  %bf = tail call i32 @air.quad_broadcast_first.u.i32(i32 %t)
  %o3 = getelementptr inbounds i32, ptr addrspace(1) %o0, i64 3
  store i32 %bf, ptr addrspace(1) %o3, align 4
  br label %done

done:
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @qm, !4, !5}
!4 = !{}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!7 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
