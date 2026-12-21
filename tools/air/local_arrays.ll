; (2026-12-21) boot-arg metal_split_locals=1 (HAKIOS_AIR_SPLIT_LOCALS=1): allocas as locals of their own
; (air_to_nir.c split_locals), every road of local_access in one kernel, against LLVM on the processor:
;   kernelref.py tools/air/local_arrays.ll la --grid 1,1,1:16,1,1            (scratch, as before)
;   HAKIOS_AIR_SPLIT_LOCALS=1 kernelref.py tools/air/local_arrays.ll la ...  (the locals)
;
;     T0  float4[6], .x alone, constants with undef .yzw (HLSLcc's way)    -> uvec4[] shrunk to uint[], then constant
;     T1  float4[6], .x by load / insertelement / store (HLSLcc's way)     -> uvec4[] shrunk to uint[]
;     W   uint[8], llvm.memset, then a store at a run-time index           -> uint[]
;     V   uint4[4], llvm.memcpy from a constant buffer, a scalar read at a run-time element AND component
;     S   float[4], reached through a select                               -> stays scratch beside the others
;
;     kernel void la(device float4 *out [[buffer(0)]], constant uint *in [[buffer(1)]],
;                    uint t [[thread_position_in_grid]]) {
;         uint r = in[t & 15];
;         uint a = r % 6, b = (r >> 8) % 6, c = (r >> 16) & 7, d = (r >> 24) & 3, e = (r >> 3) & 3;
;         float4 T0[6] = { {0.25}, {1.75}, {3.25}, {4.75}, {6.25}, {7.75} };
;         float4 T1[6]; for (k) T1[k].x = t + k;
;         uint W[8] = {}; W[c] = t;
;         uint4 V[4]; memcpy(V, in, 64);
;         float S[4]; S[0] = t; S[1] = 2; float *s = a < 3 ? &S[0] : &S[1];
;         out[t] = float4(T0[a].x, T1[b].x, W[c ^ 1] + W[c] + *s, V[d][e] & 0xffff); }
source_filename = "la"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-darwin16.5.0"

declare void @llvm.lifetime.start.p0(i64, ptr nocapture)
declare void @llvm.memset.p0.i64(ptr nocapture writeonly, i8, i64, i1 immarg)
declare void @llvm.memcpy.p0.p2.i64(ptr noalias nocapture writeonly, ptr addrspace(2) noalias nocapture readonly, i64, i1 immarg)

define void @la(ptr addrspace(1) %out, ptr addrspace(2) %in, i32 %t) local_unnamed_addr {
entry:
  %T0 = alloca [6 x <4 x float>], align 16
  %T1 = alloca [6 x <4 x float>], align 16
  %W = alloca [8 x i32], align 4
  %V = alloca [4 x <4 x i32>], align 16
  %S = alloca [4 x float], align 4
  call void @llvm.lifetime.start.p0(i64 96, ptr nonnull %T0)
  call void @llvm.lifetime.start.p0(i64 96, ptr nonnull %T1)
  %ti = zext i32 %t to i64
  %t15 = and i64 %ti, 15
  %pin = getelementptr inbounds i32, ptr addrspace(2) %in, i64 %t15
  %r = load i32, ptr addrspace(2) %pin, align 4
  %a = urem i32 %r, 6
  %r8 = lshr i32 %r, 8
  %b = urem i32 %r8, 6
  %r16 = lshr i32 %r, 16
  %c = and i32 %r16, 7
  %r24 = lshr i32 %r, 24
  %d = and i32 %r24, 3
  %r3 = lshr i32 %r, 3
  %e = and i32 %r3, 3
  %tf = uitofp i32 %t to float

  ; T0: a table of constants, .x alone
  %t00 = getelementptr inbounds [6 x <4 x float>], ptr %T0, i64 0, i64 0
  store <4 x float> <float 2.500000e-01, float undef, float undef, float undef>, ptr %t00, align 16
  %t01 = getelementptr inbounds [6 x <4 x float>], ptr %T0, i64 0, i64 1
  store <4 x float> <float 1.750000e+00, float undef, float undef, float undef>, ptr %t01, align 16
  %t02 = getelementptr inbounds [6 x <4 x float>], ptr %T0, i64 0, i64 2
  store <4 x float> <float 3.250000e+00, float undef, float undef, float undef>, ptr %t02, align 16
  %t03 = getelementptr inbounds [6 x <4 x float>], ptr %T0, i64 0, i64 3
  store <4 x float> <float 4.750000e+00, float undef, float undef, float undef>, ptr %t03, align 16
  %t04 = getelementptr inbounds [6 x <4 x float>], ptr %T0, i64 0, i64 4
  store <4 x float> <float 6.250000e+00, float undef, float undef, float undef>, ptr %t04, align 16
  %t05 = getelementptr inbounds [6 x <4 x float>], ptr %T0, i64 0, i64 5
  store <4 x float> <float 7.750000e+00, float undef, float undef, float undef>, ptr %t05, align 16

  ; T1: .x = t + k, by load / insertelement / store
  %t10 = getelementptr inbounds [6 x <4 x float>], ptr %T1, i64 0, i64 0
  %l10 = load <4 x float>, ptr %t10, align 16
  %x10 = fadd float %tf, 0.000000e+00
  %n10 = insertelement <4 x float> %l10, float %x10, i64 0
  store <4 x float> %n10, ptr %t10, align 16
  %t11 = getelementptr inbounds [6 x <4 x float>], ptr %T1, i64 0, i64 1
  %l11 = load <4 x float>, ptr %t11, align 16
  %x11 = fadd float %tf, 1.000000e+00
  %n11 = insertelement <4 x float> %l11, float %x11, i64 0
  store <4 x float> %n11, ptr %t11, align 16
  %t12 = getelementptr inbounds [6 x <4 x float>], ptr %T1, i64 0, i64 2
  %l12 = load <4 x float>, ptr %t12, align 16
  %x12 = fadd float %tf, 2.000000e+00
  %n12 = insertelement <4 x float> %l12, float %x12, i64 0
  store <4 x float> %n12, ptr %t12, align 16
  %t13 = getelementptr inbounds [6 x <4 x float>], ptr %T1, i64 0, i64 3
  %l13 = load <4 x float>, ptr %t13, align 16
  %x13 = fadd float %tf, 3.000000e+00
  %n13 = insertelement <4 x float> %l13, float %x13, i64 0
  store <4 x float> %n13, ptr %t13, align 16
  %t14 = getelementptr inbounds [6 x <4 x float>], ptr %T1, i64 0, i64 4
  %l14 = load <4 x float>, ptr %t14, align 16
  %x14 = fadd float %tf, 4.000000e+00
  %n14 = insertelement <4 x float> %l14, float %x14, i64 0
  store <4 x float> %n14, ptr %t14, align 16
  %t15p = getelementptr inbounds [6 x <4 x float>], ptr %T1, i64 0, i64 5
  %l15 = load <4 x float>, ptr %t15p, align 16
  %x15 = fadd float %tf, 5.000000e+00
  %n15 = insertelement <4 x float> %l15, float %x15, i64 0
  store <4 x float> %n15, ptr %t15p, align 16

  ; W: zeroed, then W[c] = t
  call void @llvm.memset.p0.i64(ptr align 4 %W, i8 0, i64 32, i1 false)
  %ci = zext i32 %c to i64
  %wc = getelementptr inbounds [8 x i32], ptr %W, i64 0, i64 %ci
  store i32 %t, ptr %wc, align 4

  ; V: the constant buffer's first 64 bytes
  call void @llvm.memcpy.p0.p2.i64(ptr align 16 %V, ptr addrspace(2) align 4 %in, i64 64, i1 false)

  ; S: through a select
  %s0 = getelementptr inbounds [4 x float], ptr %S, i64 0, i64 0
  %s1 = getelementptr inbounds [4 x float], ptr %S, i64 0, i64 1
  store float %tf, ptr %s0, align 4
  store float 2.000000e+00, ptr %s1, align 4
  %lt = icmp ult i32 %a, 3
  %sp = select i1 %lt, ptr %s0, ptr %s1
  %sv = load float, ptr %sp, align 4

  ; the reads
  %ai = zext i32 %a to i64
  %pa = getelementptr inbounds [6 x <4 x float>], ptr %T0, i64 0, i64 %ai
  %va = load <4 x float>, ptr %pa, align 16
  %o0 = extractelement <4 x float> %va, i64 0
  %bi = zext i32 %b to i64
  %pb = getelementptr inbounds [6 x <4 x float>], ptr %T1, i64 0, i64 %bi, i64 0
  %o1 = load float, ptr %pb, align 16
  %c1 = xor i32 %c, 1
  %c1i = zext i32 %c1 to i64
  %wo = getelementptr inbounds [8 x i32], ptr %W, i64 0, i64 %c1i
  %w1 = load i32, ptr %wo, align 4
  %w0 = load i32, ptr %wc, align 4
  %ws = add i32 %w1, %w0
  %wf = uitofp i32 %ws to float
  %o2 = fadd float %wf, %sv
  %di = zext i32 %d to i64
  %ei = zext i32 %e to i64
  %pv = getelementptr inbounds [4 x <4 x i32>], ptr %V, i64 0, i64 %di, i64 %ei
  %vv = load i32, ptr %pv, align 4
  %vm = and i32 %vv, 65535
  %o3 = uitofp i32 %vm to float
  %v0 = insertelement <4 x float> undef, float %o0, i64 0
  %v1 = insertelement <4 x float> %v0, float %o1, i64 1
  %v2 = insertelement <4 x float> %v1, float %o2, i64 2
  %v3 = insertelement <4 x float> %v2, float %o3, i64 3
  %po = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %ti
  store <4 x float> %v3, ptr addrspace(1) %po, align 16
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @la, !4, !5}
!4 = !{}
!5 = !{!6, !8, !7}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!8 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 64, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"t"}
