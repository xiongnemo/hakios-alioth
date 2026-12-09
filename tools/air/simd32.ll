; (W10 P3.5) Metal's SIMD-group functions, one of each family -- the ids, shuffles by lane / xor / down / up / rotate,
; broadcast and broadcast_first, simd_is_first, reductions, prefix scans, ballots, simd_all / simd_any and a vote's
; all() / any(), some of them in divergent code -- run on llvmpipe by tools/air/kernelref.py --suite twice: with the
; implementation's SIMD-group and with boot-arg metal_simd32=1's model at a cluster of 4 inside llvmpipe's 8
; (HAKIOS_AIR_SIMD32_LANES=4: the phone's 32 inside 64 or 128, scaled). kernelchecks.py checks every word against
; Metal's definition at the width the kernel reports, so the same check holds for both, and for the phone's 32.
;
;     kernel void s32(device uint *out [[buffer(0)]], uint t [[thread_position_in_grid]],
;                     ushort lane [[thread_index_in_simdgroup]], ushort w [[threads_per_simdgroup]],
;                     ushort sg [[simdgroup_index_in_threadgroup]], ushort nsg [[simdgroups_per_threadgroup]]) {
;         uint d = 7 * t + 3, e = (37 * t) % 101;
;         device uint *o = out + 27 * t;
;         o[0] = lane; o[1] = w; o[2] = sg; o[3] = nsg;
;         o[4] = simd_shuffle(d, (3 * lane + 1) & (w - 1));
;         o[5] = simd_shuffle_xor(d, 1);
;         o[6] = simd_shuffle_xor(d, w >> 1);
;         o[7] = simd_shuffle_down(d, 3);
;         o[8] = simd_shuffle_up(d, 2);
;         o[9] = simd_shuffle_rotate_up(d, 1);
;         o[10] = simd_broadcast(d, 1);
;         o[13] = simd_sum(d);
;         o[14] = simd_max(e);
;         o[15] = simd_prefix_exclusive_sum(d);
;         ulong v = simd_vote::vote_t(simd_ballot(t % 3 == 0));
;         o[19] = uint(v); o[20] = uint(v >> 32);
;         o[24] = simd_active_threads_mask().all();
;         o[26] = simd_ballot(t % 7 == 0).any();
;         if (t % 5 != 2) {
;             o[11] = simd_broadcast_first(d);
;             o[12] = simd_is_first();
;             o[16] = simd_prefix_inclusive_sum(d);
;             o[17] = simd_all(t % 3 != 0);
;             o[18] = simd_any(t % 7 == 0);
;             ulong a = simd_vote::vote_t(simd_active_threads_mask());
;             o[21] = uint(a); o[22] = uint(a >> 32);
;             o[23] = simd_sum(d);
;             o[25] = simd_active_threads_mask().all();
;         }
;     }
source_filename = "s32"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare i32 @air.simd_shuffle.u.i32(i32, i16) local_unnamed_addr
declare i32 @air.simd_shuffle_xor.u.i32(i32, i16) local_unnamed_addr
declare i32 @air.simd_shuffle_down.u.i32(i32, i16) local_unnamed_addr
declare i32 @air.simd_shuffle_up.u.i32(i32, i16) local_unnamed_addr
declare i32 @air.simd_shuffle_rotate_up.u.i32(i32, i16) local_unnamed_addr
declare i32 @air.simd_broadcast.u.i32(i32, i16) local_unnamed_addr
declare i32 @air.simd_broadcast_first.u.i32(i32) local_unnamed_addr
declare i1 @air.simd_is_first() local_unnamed_addr
declare i32 @air.simd_sum.u.i32(i32) local_unnamed_addr
declare i32 @air.simd_max.u.i32(i32) local_unnamed_addr
declare i32 @air.simd_prefix_exclusive_sum.u.i32(i32) local_unnamed_addr
declare i32 @air.simd_prefix_inclusive_sum.u.i32(i32) local_unnamed_addr
declare i1 @air.simd_all(i1) local_unnamed_addr
declare i1 @air.simd_any(i1) local_unnamed_addr
declare i64 @air.simd_ballot.i64(i1) local_unnamed_addr
declare i64 @air.simd_active_threads_mask.i64() local_unnamed_addr
declare i1 @air.simd_vote_all.i64(i64) local_unnamed_addr
declare i1 @air.simd_vote_any.i64(i64) local_unnamed_addr

define void @s32(ptr addrspace(1) %0, i32 %t, i16 %lane, i16 %w, i16 %sg, i16 %nsg) local_unnamed_addr {
  %d7 = mul i32 %t, 7
  %d = add i32 %d7, 3
  %e37 = mul i32 %t, 37
  %e = urem i32 %e37, 101
  %b = mul i32 %t, 27
  %bw = zext i32 %b to i64
  %o = getelementptr inbounds i32, ptr addrspace(1) %0, i64 %bw
  %l = zext i16 %lane to i32
  store i32 %l, ptr addrspace(1) %o, align 4
  %p1 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 1
  %wz = zext i16 %w to i32
  store i32 %wz, ptr addrspace(1) %p1, align 4
  %p2 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 2
  %sgz = zext i16 %sg to i32
  store i32 %sgz, ptr addrspace(1) %p2, align 4
  %p3 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 3
  %nsgz = zext i16 %nsg to i32
  store i32 %nsgz, ptr addrspace(1) %p3, align 4
  %l3 = mul i16 %lane, 3
  %l31 = add i16 %l3, 1
  %wm = add i16 %w, -1
  %src = and i16 %l31, %wm
  %r4 = tail call i32 @air.simd_shuffle.u.i32(i32 %d, i16 %src)
  %p4 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 4
  store i32 %r4, ptr addrspace(1) %p4, align 4
  %r5 = tail call i32 @air.simd_shuffle_xor.u.i32(i32 %d, i16 1)
  %p5 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 5
  store i32 %r5, ptr addrspace(1) %p5, align 4
  %wh = lshr i16 %w, 1
  %r6 = tail call i32 @air.simd_shuffle_xor.u.i32(i32 %d, i16 %wh)
  %p6 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 6
  store i32 %r6, ptr addrspace(1) %p6, align 4
  %r7 = tail call i32 @air.simd_shuffle_down.u.i32(i32 %d, i16 3)
  %p7 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 7
  store i32 %r7, ptr addrspace(1) %p7, align 4
  %r8 = tail call i32 @air.simd_shuffle_up.u.i32(i32 %d, i16 2)
  %p8 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 8
  store i32 %r8, ptr addrspace(1) %p8, align 4
  %r9 = tail call i32 @air.simd_shuffle_rotate_up.u.i32(i32 %d, i16 1)
  %p9 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 9
  store i32 %r9, ptr addrspace(1) %p9, align 4
  %r10 = tail call i32 @air.simd_broadcast.u.i32(i32 %d, i16 1)
  %p10 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 10
  store i32 %r10, ptr addrspace(1) %p10, align 4
  %r13 = tail call i32 @air.simd_sum.u.i32(i32 %d)
  %p13 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 13
  store i32 %r13, ptr addrspace(1) %p13, align 4
  %r14 = tail call i32 @air.simd_max.u.i32(i32 %e)
  %p14 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 14
  store i32 %r14, ptr addrspace(1) %p14, align 4
  %r15 = tail call i32 @air.simd_prefix_exclusive_sum.u.i32(i32 %d)
  %p15 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 15
  store i32 %r15, ptr addrspace(1) %p15, align 4
  %t3 = urem i32 %t, 3
  %c3 = icmp eq i32 %t3, 0
  %v = tail call i64 @air.simd_ballot.i64(i1 %c3)
  %vlo = trunc i64 %v to i32
  %vsh = lshr i64 %v, 32
  %vhi = trunc i64 %vsh to i32
  %p19 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 19
  store i32 %vlo, ptr addrspace(1) %p19, align 4
  %p20 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 20
  store i32 %vhi, ptr addrspace(1) %p20, align 4
  %am = tail call i64 @air.simd_active_threads_mask.i64()
  %r24b = tail call i1 @air.simd_vote_all.i64(i64 %am)
  %r24 = zext i1 %r24b to i32
  %p24 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 24
  store i32 %r24, ptr addrspace(1) %p24, align 4
  %t7 = urem i32 %t, 7
  %c7 = icmp eq i32 %t7, 0
  %v7 = tail call i64 @air.simd_ballot.i64(i1 %c7)
  %r26b = tail call i1 @air.simd_vote_any.i64(i64 %v7)
  %r26 = zext i1 %r26b to i32
  %p26 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 26
  store i32 %r26, ptr addrspace(1) %p26, align 4
  %t5 = urem i32 %t, 5
  %in = icmp ne i32 %t5, 2
  br i1 %in, label %act, label %done

act:
  %r11 = tail call i32 @air.simd_broadcast_first.u.i32(i32 %d)
  %p11 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 11
  store i32 %r11, ptr addrspace(1) %p11, align 4
  %r12b = tail call i1 @air.simd_is_first()
  %r12 = zext i1 %r12b to i32
  %p12 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 12
  store i32 %r12, ptr addrspace(1) %p12, align 4
  %r16 = tail call i32 @air.simd_prefix_inclusive_sum.u.i32(i32 %d)
  %p16 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 16
  store i32 %r16, ptr addrspace(1) %p16, align 4
  %n3 = icmp ne i32 %t3, 0
  %r17b = tail call i1 @air.simd_all(i1 %n3)
  %r17 = zext i1 %r17b to i32
  %p17 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 17
  store i32 %r17, ptr addrspace(1) %p17, align 4
  %r18b = tail call i1 @air.simd_any(i1 %c7)
  %r18 = zext i1 %r18b to i32
  %p18 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 18
  store i32 %r18, ptr addrspace(1) %p18, align 4
  %a = tail call i64 @air.simd_active_threads_mask.i64()
  %alo = trunc i64 %a to i32
  %ash = lshr i64 %a, 32
  %ahi = trunc i64 %ash to i32
  %p21 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 21
  store i32 %alo, ptr addrspace(1) %p21, align 4
  %p22 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 22
  store i32 %ahi, ptr addrspace(1) %p22, align 4
  %r23 = tail call i32 @air.simd_sum.u.i32(i32 %d)
  %p23 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 23
  store i32 %r23, ptr addrspace(1) %p23, align 4
  %r25b = tail call i1 @air.simd_vote_all.i64(i64 %a)
  %r25 = zext i1 %r25b to i32
  %p25 = getelementptr inbounds i32, ptr addrspace(1) %o, i64 25
  store i32 %r25, ptr addrspace(1) %p25, align 4
  br label %done

done:
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @s32, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8, !9, !10, !11}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!7 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
!8 = !{i32 2, !"air.thread_index_in_simdgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"lane"}
!9 = !{i32 3, !"air.threads_per_simdgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"w"}
!10 = !{i32 4, !"air.simdgroup_index_in_threadgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"sg"}
!11 = !{i32 5, !"air.simdgroups_per_threadgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"nsg"}
