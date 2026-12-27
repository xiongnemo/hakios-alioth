/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * The air.* functions. There are 125 distinct declarations in the corpus but
 * their names are <operation>.<type suffix>, so this is a table of about 50
 * operations in four families (docs/metal.md 9.2). The suffix is not trusted
 * for anything: the types come from the call's own LLVM types, and the suffix
 * is only what picks the handler.
 *
 * What each name means is not guessed: it is read off Apple's own compiler.
 * AGXCompilerCore carries the whole vocabulary as a table of names at
 * 0x16d082..0x16d400 of the library in this device's shared cache (the list is
 * in docs/air.md section 3.2), and that table distinguishes exactly the
 * functions the Metal Shading Language Specification defines -- round from
 * rint, exp from exp2, fmod from mod, pow from powr. Two of this file's
 * handlers were guesses before that table was read; one of them was wrong.
 */

#include "air_private.h"

#include <string.h>

#include "nir_builtin_builder.h"
#include "nir_format_convert.h"
#include "util/u_math.h"

/* air.{pack,unpack}.unorm4x8.srgb: the sRGB curve on the three colours of V, its
 * alpha as it is (pack_float_to_srgb_unorm4x8 and unpack_unorm4x8_srgb_to_float) */
static nir_def *
air_srgb_rgb(struct air_ctx *c, nir_def *v, bool encode)
{
   nir_def *rgb = nir_trim_vector(&c->b, v, 3);
   rgb = encode ? nir_format_linear_to_srgb(&c->b, nir_fsat(&c->b, rgb))
                : nir_format_srgb_to_linear(&c->b, rgb);
   return nir_vec4(&c->b, nir_channel(&c->b, rgb, 0), nir_channel(&c->b, rgb, 1),
                   nir_channel(&c->b, rgb, 2), nir_channel(&c->b, v, 3));
}

/* the dot-separated parts of an air.* name, after "air." */
#define AIR_MAX_PARTS 8
/* 48 and not 32: air.normalize_function_constant_predicate's first part is 37
 * characters, and at 32 split_name refused the whole name rather than the
 * operation -- "a name this cannot take apart", which reads like a malformed
 * module and was a buffer. It is the longest part in Apple's own vocabulary
 * list (section 3.2); the longest multi-part name there,
 * air.next_intersection_query.instancing.triangle_data, has no part over 14.
 */
struct air_name {
   unsigned num;
   char part[AIR_MAX_PARTS][48];
};

static bool
split_name(const char *name, struct air_name *out)
{
   out->num = 0;
   out->part[0][0] = 0;
   const char *p = name + 4; /* past "air." */
   /* "air." with nothing after it names no operation. Without this the loop
    * below never runs, split_name returns true all the same, and the
    * dispatcher compares a part[0] nothing wrote -- which gcc points out as
    * soon as the first comparison is made unconditionally.
    */
   if (!*p)
      return false;
   while (*p && out->num < AIR_MAX_PARTS) {
      const char *dot = strchr(p, '.');
      size_t len = dot ? (size_t)(dot - p) : strlen(p);
      if (len >= sizeof(out->part[0]))
         return false;
      memcpy(out->part[out->num], p, len);
      out->part[out->num][len] = 0;
      out->num++;
      if (!dot)
         return true;
      p = dot + 1;
   }
   return out->num < AIR_MAX_PARTS;
}

static bool
is_signed_part(const char *s)
{
   return !strcmp(s, "s");
}

/*
 * (the K40's, 11-16) Metal's SIMD-group and quad arithmetic by name: simd_<r> (the group), quad_<r> (cluster 4),
 * simd_prefix_inclusive_<r> / simd_prefix_exclusive_<r> (scan 1 / 2), <r> one of sum, product, min, max, and, or,
 * xor -- the NIR reduction for the value's type and sign. simd_sum itself is math_op's own case before this one.
 * false: not one of these.
 */
static bool
simd_reduction(const char *op, bool is_float, bool is_signed, nir_op *rop, unsigned *cluster, unsigned *scan)
{
   const char *r;

   *cluster = 0;
   *scan = 0;
   if (!strncmp(op, "simd_prefix_inclusive_", 22)) {
      r = op + 22;
      *scan = 1;
   } else if (!strncmp(op, "simd_prefix_exclusive_", 22)) {
      r = op + 22;
      *scan = 2;
   } else if (!strncmp(op, "quad_", 5)) {
      r = op + 5;
      *cluster = 4;
   } else if (!strncmp(op, "simd_", 5)) {
      r = op + 5;
   } else {
      return false;
   }
   if (!strcmp(r, "sum"))
      *rop = is_float ? nir_op_fadd : nir_op_iadd;
   else if (!strcmp(r, "product"))
      *rop = is_float ? nir_op_fmul : nir_op_imul;
   else if (!strcmp(r, "min"))
      *rop = is_float ? nir_op_fmin : is_signed ? nir_op_imin : nir_op_umin;
   else if (!strcmp(r, "max"))
      *rop = is_float ? nir_op_fmax : is_signed ? nir_op_imax : nir_op_umax;
   else if (!strcmp(r, "and") && !is_float)
      *rop = nir_op_iand;
   else if (!strcmp(r, "or") && !is_float)
      *rop = nir_op_ior;
   else if (!strcmp(r, "xor") && !is_float)
      *rop = nir_op_ixor;
   else
      return false;
   /* (scans exist for sum and product only in Metal; quad scans have no clustered form in NIR) */
   return *scan == 0 || *rop == nir_op_fadd || *rop == nir_op_iadd || *rop == nir_op_fmul || *rop == nir_op_imul;
}

/*
 * -- (W10 P3.5) SIMD32 grouping: METAL'S 32-LANE SIMD-GROUP, EXACTLY ---------------------------------------------
 *
 * Apple's GPUs all have 32-lane SIMD-groups, and Apple's own code has the 32 written in (tools/air/ci/simd-audit.py
 * lists 58 kernels of the corpus: Core Image's _ci_writeSIMD_420, ACT's icp_pass_* -- an xor tree from 16, then
 * simd_is_first, which on a 64-lane wave sums each half and keeps the first). The Adreno 650 has no 32-lane mode: ir3
 * runs a kernel's waves at 64 or 128 lanes (a6xx THREAD64 / THREAD128). With SIMD32 grouping
 * (air_simd32_width) a kernel's SIMD-group is a 32-ALIGNED CLUSTER OF THE WAVE instead -- consecutive threads, as ir3
 * dispatches a kernel's threads linearly and llvmpipe does too -- K = air_ctx.simd_lanes lanes (32; a narrower K
 * only in the software screen's tests), and every SIMD-group function is taken over the lane's own cluster:
 *   - [[thread_index_in_simdgroup]] the thread's index & (K - 1), [[simdgroup_index_in_threadgroup]] its index / K,
 *     [[threads_per_simdgroup]] and air.get_simd_width K, [[simdgroups_per_threadgroup]] the threadgroup's clusters
 *     (air_to_nir.c load_sysval -- the matrix functions' 32-lane ids, the same formulas);
 *   - shuffles inside the cluster: simd_shuffle(x, i) from the cluster's lane i & (K - 1); shuffle_xor by the mask's
 *     low bits (a mask below K never leaves the cluster: the same instruction as off); shuffle_down / _up from the
 *     lane delta away in the cluster, a lane with none keeping its value (Metal's rule, at the cluster's end);
 *     rotate and fill (and_fill) by two shuffles of uniform distance and a select -- ir3's shfl takes a uniform
 *     distance in one instruction, where a shuffle by lane number is a loop over the distinct distances;
 *   - simd_broadcast / simd_broadcast_first: one read_invocation a cluster at a uniform lane (S32_CLUSTERS of them,
 *     the lane's own picked), not a shuffle by lane number;
 *   - reductions and prefix scans: the wave's own, one a cluster, each in a branch only that cluster's lanes take
 *     (a reduction or a scan is over the lanes that are active; NIR has no clustered scan, and its clustered reduce
 *     costs ten times as much on the A650: s32_scan);
 *   - votes from a ballot of the wave (as 4 x 32 bits: ir3's widest wave): the cluster's K bits, shifted down --
 *     simd_ballot and simd_active_threads_mask a 32-bit mask in the low bits of the vote, as Metal's simd_vote on 32
 *     lanes; simd_all / simd_any / simd_vote's all() and any() over those bits; simd_is_first the lane whose bit is the
 *     lowest. No kernel is held to one 64-lane wave for its votes then.
 *   - the quad functions as without it (a quad is four lanes of a cluster either way).
 * A wave holds at most S32_CLUSTERS clusters: 128 lanes at K = 32 (ir3's widest), 16 at a test K of 4 (llvmpipe's
 * widest). Kernels only: a vertex or fragment shader keeps the implementation's SIMD-group (air_simd32_stage_note).
 */
#define S32_CLUSTERS 4

static nir_block *new_block(struct air_ctx *c);

void
air_simd32_stage_note(struct air_ctx *c)
{
   if (air_simd32_width() && !c->simd_clustered && c->nir->info.stage != MESA_SHADER_COMPUTE)
      air_note(c, "SIMD32 grouping applies to kernels only: this %s shader's SIMD-group functions and values are "
                  "taken over the implementation's SIMD-group, as with the switch off (an Adreno 650 vertex or fragment "
                  "shader has no lane number: no getfiberid on an a6xx gen3, and ir3 makes its group one lane)",
               gl_shader_stage_name(c->nir->info.stage));
}

/* the lane's place in its cluster, and the cluster's first lane in the wave */
static nir_def *
s32_pos(struct air_ctx *c)
{
   return nir_iand_imm(&c->b, nir_load_subgroup_invocation(&c->b), c->simd_lanes - 1);
}

static nir_def *
s32_first(struct air_ctx *c)
{
   return nir_iand_imm(&c->b, nir_load_subgroup_invocation(&c->b), ~(uint64_t)(c->simd_lanes - 1));
}

/* the bits of BALLOT (a uvec4 of the wave's 128 lanes at most) of the cluster that begins at wave lane FIRST (the
 * lane's own: s32_first, or a constant), in the low K bits */
static nir_def *
s32_bits(struct air_ctx *c, nir_def *ballot, nir_def *first)
{
   nir_builder *b = &c->b;
   unsigned mask = c->simd_lanes < 32 ? (1u << c->simd_lanes) - 1 : ~0u;
   if (nir_src_is_const(nir_src_for_ssa(first))) {
      unsigned f = nir_src_as_uint(nir_src_for_ssa(first));
      return nir_iand_imm(b, nir_ushr_imm(b, nir_channel(b, ballot, f >> 5), f & 31), mask);
   }
   nir_def *word = nir_vector_extract(b, ballot, nir_ushr_imm(b, first, 5));
   if (c->simd_lanes < 32)
      word = nir_iand_imm(b, nir_ushr(b, word, nir_iand_imm(b, first, 31)), mask);
   return word;
}

/* the lane's cluster's vote of COND, 32 bits */
static nir_def *
s32_vote(struct air_ctx *c, nir_def *cond)
{
   return s32_bits(c, nir_ballot(&c->b, 4, 32, cond), s32_first(c));
}

/* X of lane IDX[k] (uniform, below K) of each cluster k, for each lane its own cluster's: a read_invocation a cluster
 * at a uniform lane -- cheap on ir3, where a shuffle by a lane number is a loop over the distances -- the index kept
 * inside the wave (a wave of fewer than S32_CLUSTERS clusters reads one of its lanes for the rest, unused) */
static nir_def *
s32_read(struct air_ctx *c, nir_def *x, nir_def *const idx[S32_CLUSTERS])
{
   nir_builder *b = &c->b;
   nir_def *last = nir_iadd_imm(b, nir_load_subgroup_size(b), -1);
   nir_def *ci = nir_ushr_imm(b, nir_load_subgroup_invocation(b), util_logbase2(c->simd_lanes));
   nir_def *r = NULL;
   for (int k = S32_CLUSTERS - 1; k >= 0; k--) {
      nir_def *v = nir_read_invocation(b, x, nir_umin(b, nir_iadd_imm(b, idx[k], k * c->simd_lanes), last));
      r = r ? nir_bcsel(b, nir_ieq_imm(b, ci, k), v, r) : v;
   }
   return r;
}

/* simd_broadcast_first: the value of the first active lane of the lane's cluster */
static nir_def *
s32_broadcast_first(struct air_ctx *c, nir_def *x)
{
   nir_builder *b = &c->b;
   nir_def *active = nir_ballot(b, 4, 32, nir_imm_true(b)), *idx[S32_CLUSTERS];
   for (unsigned k = 0; k < S32_CLUSTERS; k++)
      idx[k] = nir_find_lsb(b, s32_bits(c, active, nir_imm_int(b, k * c->simd_lanes)));
   return s32_read(c, x, idx);
}

/* a reduction (SCAN 0) or an inclusive (1) / exclusive (2) scan over the lane's cluster: the wave's own, one a
 * cluster, each in a branch only that cluster's lanes take -- a reduction or a scan is over the lanes that are active.
 * NIR has no clustered scan, and its clustered reduce becomes, on the A650 (no getfiberid), a lowering whose path for
 * a wave not wholly active shuffles by lane number (loops): 677 instructions and 14 loops for a simd_sum in the debug
 * ir3, against about 70 this way (tools/air/ci/simd32-cost.py). As blocks: the function is unstructured until
 * nir_lower_goto_ifs. */
static nir_def *
s32_scan(struct air_ctx *c, nir_def *x, nir_op op, unsigned scan)
{
   nir_builder *b = &c->b;
   nir_builder top = nir_builder_at(nir_before_impl(b->impl));
   nir_def *reg = nir_decl_reg(&top, x->num_components, x->bit_size, 0);
   nir_def *ci = nir_ushr_imm(b, nir_load_subgroup_invocation(b), util_logbase2(c->simd_lanes));
   for (unsigned k = 0; k < S32_CLUSTERS; k++) {
      nir_block *then = new_block(c), *next = new_block(c);
      nir_goto_if(b, then, nir_ieq_imm(b, ci, k), next);
      b->cursor = nir_after_block(then);
      nir_store_reg(b, scan == 1 ? nir_inclusive_scan(b, x, .reduction_op = op)
                       : scan == 2 ? nir_exclusive_scan(b, x, .reduction_op = op)
                                   : nir_reduce(b, x, .reduction_op = op), reg);
      nir_goto(b, next);
      b->cursor = nir_after_block(next);
   }
   return nir_load_reg(b, reg);
}

/* simd_shuffle_down / _up inside the cluster: the lane DELTA above (below) in it, a lane with none keeping X */
static nir_def *
s32_shift(struct air_ctx *c, nir_def *x, nir_def *delta, bool down)
{
   nir_builder *b = &c->b;
   nir_def *pos = s32_pos(c);
   nir_def *moved = down ? nir_shuffle_down(b, x, delta) : nir_shuffle_up(b, x, delta);
   nir_def *inside = down ? nir_ult_imm(b, nir_iadd(b, pos, delta), c->simd_lanes) : nir_uge(b, pos, delta);
   return nir_bcsel(b, inside, moved, x);
}

/* simd_shuffle_rotate_down / _up inside the cluster: (pos +- delta) mod K, as the shuffle DELTA away (uniform) where
 * that stays in the cluster and the one K - DELTA the other way where it wraps */
static nir_def *
s32_rotate(struct air_ctx *c, nir_def *x, nir_def *delta, bool down)
{
   nir_builder *b = &c->b;
   unsigned k = c->simd_lanes;
   nir_def *d = nir_iand_imm(b, delta, k - 1), *back = nir_isub(b, nir_imm_int(b, k), d), *pos = s32_pos(c);
   if (down)
      return nir_bcsel(b, nir_ult_imm(b, nir_iadd(b, pos, d), k), nir_shuffle_down(b, x, d), nir_shuffle_up(b, x, back));
   return nir_bcsel(b, nir_uge(b, pos, d), nir_shuffle_up(b, x, d), nir_shuffle_down(b, x, back));
}

/* simd_shuffle_and_fill_down / _up inside the cluster (shuffle_and_fill below has the definition): vectors of MODULO
 * lanes (at most K), DATA from DELTA away inside the vector, FILL from MODULO - DELTA the other way where it runs
 * past the vector -- both shuffles of a uniform distance (DELTA below MODULO: Metal's definition) */
static nir_def *
s32_fill(struct air_ctx *c, nir_def *data, nir_def *fill, nir_def *delta, nir_def *modulo, bool down)
{
   nir_builder *b = &c->b;
   nir_def *m = nir_umin(b, modulo, nir_imm_int(b, c->simd_lanes));
   nir_def *pos = nir_iand(b, nir_load_subgroup_invocation(b), nir_iadd_imm(b, m, -1));
   nir_def *back = nir_isub(b, m, delta);
   if (down)
      return nir_bcsel(b, nir_ult(b, nir_iadd(b, pos, delta), m), nir_shuffle_down(b, data, delta),
                       nir_shuffle_up(b, fill, back));
   return nir_bcsel(b, nir_uge(b, pos, delta), nir_shuffle_up(b, data, delta), nir_shuffle_down(b, fill, back));
}

/* Metal's fmod: the remainder of x/y, with the SIGN OF x, correctly rounded.
 *
 * nir_frem is not that function. Its constant expression is, literally,
 *
 *     src0 - src1 * truncf(src0 / src1)                (nir_opcodes.py)
 *
 * and ir3 lowers it to the same three instructions (ir3_compiler.c sets
 * .lower_fmod). Two things are wrong with the formula, and
 * tools/air/intrincheck.py counted both: of 264 cases of air.fmod.f32 it
 * reported 47 wrong, 25 of them a sign and 22 of them a number.
 *
 *   - THE SIGN OF A ZERO IS LOST. fmod(-0, 5) is -0 and fmod(-1.5, 0.5) is
 *     -0, and the subtraction gives +0 for both: -0 - (0.5 * -0) is -0 - -0,
 *     which is +0. This is the shape of the air.sign bug recorded further
 *     down this file -- a sign of zero that a formula does not carry -- and
 *     it is the half of this that is not about precision at all.
 *   - THE PRODUCT IS ROUNDED BEFORE THE SUBTRACTION. y * trunc(x/y) needs up
 *     to 48 significant bits and a float has 24, so the subtraction is exact
 *     but of the wrong product: fmod(1.5, 0x1.fffffep-2) came out 1.19e-07
 *     against 8.94e-08, one whole ulp of the dividend, and fmod(1e8, 3) came
 *     out 0 where the answer is 1. A number, not a sign.
 *
 * Whose definition is followed here, and why it is Metal's: the Metal Shading
 * Language Specification's table entry for fmod gives the same subtraction
 * formula, but it inherits OpenCL's accuracy table along with it, where fmod
 * is 0 ULP -- an exactly specified function, not a licensed approximation --
 * and OpenCL's edge cases are C99 Annex F's, which say fmod(+-0, y) is +-0.
 * Two references on this machine agree with that reading and none with the
 * formula: this machine's libm answers -0 for fmodf(-0, 0.5) and for
 * fmodf(-1.5, 0.5), and LLVM's own `frem` -- JIT-executed by lli, which is
 * the second engine and not a reading of a document -- answers -0 for both
 * and for frem(-2.5, -0.5). The corpus itself says nothing either way: not
 * one of its 128 libraries contains a single `frem` instruction, because
 * Apple's compiler always emits the call.
 *
 * So:
 *
 *   q = trunc(x / y)
 *   r = fma(-y, q, x)        one rounding, not two
 *   if (|r| >= |y|)   r -= copysign(|y|, r)      q was one too small
 *   if (sign r != sign x) r += copysign(|y|, x)  q was one too large
 *   if (r == 0)       r  = copysign(0, x)        a zero keeps x's sign
 *
 * The fma is the whole of the precision argument: when q is an exact integer
 * the true remainder x - q*y is itself exactly representable (that is why
 * IEEE 754 can require `remainder` to be exact), so ONE rounding of it is no
 * rounding at all. The two corrections are there because fl(x/y) can round
 * across an integer and move trunc by one either way, and because ir3 does
 * not divide: it lowers fdiv to fmul(a, frcp(b)) and frcp is approximate, so
 * a quotient off by one has to be survivable rather than assumed away.
 *
 * WHAT THIS STILL DOES NOT DO, measured and not guessed: q must be exactly
 * representable, which means |x/y| < 2^24 for a float and 2^11 for a half.
 * Above that no correction of a bounded size can help -- fmod(1e8, 1e-8)
 * wants a quotient of 1e16 -- and the exact answer needs an iterated
 * reduction: scale y up by 2^k so the partial quotient stays under 2^23,
 * subtract, repeat. Each pass removes only 23 - 1 bits of the exponent
 * difference, that difference reaches 253 for two normal floats, so twelve
 * passes of about ten instructions each would be the price, and its exactness
 * ON THE ADRENO could not be established from this machine at all for the
 * frcp reason above. It is not done here; section 4 of docs/air.md carries
 * the condition and the measurement.
 *
 * Over the reference pool this leaves 7 of 264 cases differing, every one of
 * them with |x/y| >= 2^24; over 195 906 random pairs of normal floats every
 * single disagreement with this machine's libm has |x/y| >= 2^24, and over
 * 376 438 random pairs whose quotient IS representable there is none.
 */
static nir_def *
air_fmod(nir_builder *b, nir_def *x, nir_def *y)
{
   uint64_t sign_bit = 1ull << (x->bit_size - 1);
   /* The sign of a float is taken and planted with integer bit operations and
    * never with a multiply by zero or a copysign built out of one: this
    * builder runs with exact off (Metal's fast library), and
    * nir_opt_algebraic's inexact rule (('~fmul', a, 0.0), 0.0) would throw
    * away exactly the bit being carried. iand and ior cannot be rewritten by
    * a float rule because they are not float operations.
    */
   nir_def *sx = nir_iand_imm(b, x, sign_bit);
   nir_def *ay = nir_fabs(b, y);
   nir_def *y_as_x = nir_ior(b, ay, sx);              /* copysign(|y|, x) */

   nir_def *q = nir_ftrunc(b, nir_fdiv(b, x, y));
   nir_def *r = nir_ffma(b, nir_fneg(b, y), q, x);

   /* |r| >= |y|: the quotient was one too small. A NaN fails this comparison
    * (an ordered fge is false for one) and fails the feq against zero at the
    * end; the middle correction may well fire for a NaN, and adding to a NaN
    * gives a NaN, so a NaN comes out of all three unchanged.
    */
   nir_def *y_as_r = nir_ior(b, ay, nir_iand_imm(b, r, sign_bit));
   r = nir_bcsel(b, nir_fge(b, nir_fabs(b, r), ay), nir_fsub(b, r, y_as_r), r);

   /* r's sign is not x's: the quotient was one too large */
   nir_def *wrong_sign = nir_ine(b, nir_iand_imm(b, r, sign_bit), sx);
   r = nir_bcsel(b, nir_iand(b, wrong_sign, nir_fneu_imm(b, r, 0.0)),
                 nir_fadd(b, r, y_as_x), r);

   /* and a zero result is the dividend's zero */
   return nir_bcsel(b, nir_feq_imm(b, r, 0.0), sx, r);
}

/* -- the families ------------------------------------------------------- */

static bool
math_op(struct air_ctx *c, const struct air_inst *in, const struct air_name *n, bool *handled)
{
   const char *op = n->part[0];
   unsigned argc = in->num_operands - 1;

   /* the families this file does not handle are named before the arguments
    * are touched, so that their error says so rather than complaining about
    * a texture handle used as a number
    */
   if (strstr(op, "texture") || strstr(op, "_depth_") || !strncmp(op, "sample", 6) ||
       !strncmp(op, "gather", 6) || !strncmp(op, "read_", 5) || !strncmp(op, "write_", 6) ||
       strstr(op, "_lod_")) {
      *handled = false;
      return true;
   }

   /* (the K40's) sincos: the sine returned, the cosine stored through the pointer that is the
    * second argument -- `float @air.fast_sincos.f32(float, ptr writeonly)`, an alloca of the
    * caller's. SceneKit has it in 15 modules, Core Image's stdlib in one. Before the operands
    * below, which are all numbers and would refuse the pointer.
    */
   if ((!strcmp(op, "sincos") || !strcmp(op, "fast_sincos")) && argc == 2) {
      nir_def *x = air_get_ssa(c, in->operands[1]);
      struct air_val *pv = air_get(c, in->operands[2]);

      if (!x || !pv)
         return false;
      if (pv->kind != AIR_VAL_PTR)
         return air_error(c, "intrinsic: air.%s whose cosine pointer this cannot resolve", op);
      bool exact = c->b.exact;
      c->b.exact = false;
      nir_def *sine = nir_fsin(&c->b, x), *cosine = nir_fcos(&c->b, x);
      c->b.exact = exact;
      if (!air_store_ptr(c, pv->ptr, cosine, 0))
         return false;
      air_set(c, &in->base, air_val_ssa(c, sine));
      *handled = true;
      return true;
   }

   nir_def *a[4] = { 0 };
   for (unsigned i = 0; i < argc && i < 4; i++)
      if (!(a[i] = air_get_ssa(c, in->operands[1 + i])))
         return false;

   bool is_float = air_type_is_float(air_type_scalar(in->base.type));
   /* the sign of an integer operation is the last-but-one part: air.min.s.i32 */
   bool is_signed = n->num >= 3 ? is_signed_part(n->part[1]) : true;
   nir_def *r = NULL;
   nir_op rop = nir_op_iadd;          /* (the K40's, 11-16) simd_reduction()'s answer */
   unsigned cluster = 0, scan = 0;
   *handled = true;

   /* fast math is what every one of these means: Metal's "fast" library */
   bool was_exact = c->b.exact;
   c->b.exact = false;

   if (!strcmp(op, "fast_fabs") || !strcmp(op, "fabs")) {
      r = nir_fabs(&c->b, a[0]);
   } else if (!strcmp(op, "fast_sqrt") || !strcmp(op, "sqrt")) {
      r = nir_fsqrt(&c->b, a[0]);
   } else if (!strcmp(op, "fast_rsqrt") || !strcmp(op, "rsqrt")) {
      r = nir_frsq(&c->b, a[0]);
   } else if (!strcmp(op, "fast_floor") || !strcmp(op, "floor")) {
      r = nir_ffloor(&c->b, a[0]);
   } else if (!strcmp(op, "fast_ceil") || !strcmp(op, "ceil")) {
      r = nir_fceil(&c->b, a[0]);
   } else if (!strcmp(op, "fast_round") || !strcmp(op, "round")) {
      /* round() takes a half away from zero; rint() takes it to even, and
       * Apple's compiler has both air.fast_round and air.fast_rint, so this
       * one is not the even one. (It was nir_fround_even here until the
       * vocabulary table said otherwise.)
       *
       * Truncate, then step one away from zero if the remainder reaches a
       * half. Not trunc(x + copysign(0.5, x)): that addition rounds for an x
       * just under a half and answers 1 where the answer is 0. x - trunc(x)
       * is exact for every float, so this needs no magnitude guard, and it
       * keeps the sign of a negative zero. Checked bit-exact against C's
       * roundf over the halves, the sub-halves, both zeros and 2^24.
       */
      nir_def *t = nir_ftrunc(&c->b, a[0]);
      nir_def *d = nir_fabs(&c->b, nir_fsub(&c->b, a[0], t));
      r = nir_bcsel(&c->b, nir_fge_imm(&c->b, d, 0.5),
                    nir_fadd(&c->b, t, nir_fsign(&c->b, a[0])), t);
   } else if (!strcmp(op, "fast_rint") || !strcmp(op, "rint")) {
      r = nir_fround_even(&c->b, a[0]);
   } else if (!strcmp(op, "fast_trunc") || !strcmp(op, "trunc")) {
      r = nir_ftrunc(&c->b, a[0]);
   } else if (!strcmp(op, "fast_fract") || !strcmp(op, "fract")) {
      r = nir_ffract(&c->b, a[0]);
   } else if (!strcmp(op, "fast_sin") || !strcmp(op, "sin")) {
      r = nir_fsin(&c->b, a[0]);
   } else if (!strcmp(op, "fast_cos") || !strcmp(op, "cos")) {
      r = nir_fcos(&c->b, a[0]);
   } else if (!strcmp(op, "fast_tan") || !strcmp(op, "tan")) {
      r = nir_fdiv(&c->b, nir_fsin(&c->b, a[0]), nir_fcos(&c->b, a[0]));
   } else if (!strcmp(op, "fast_atan2") || !strcmp(op, "atan2")) {
      /* Mesa's nir_atan2 is right everywhere but the origin, where its own
       * comment says it deliberately pretends 0/0 = 1 because GLSL licenses an
       * implementation to deviate from IEEE at (0, 0). That gives
       * atan2(0, 0) = 3*pi/4. Metal's atan2 is OpenCL's, which keeps the IEEE
       * values:
       *
       *    atan2(+-0, x > 0) = +-0        atan2(+-0, +0) = +-0
       *    atan2(+-0, x < 0) = +-pi       atan2(+-0, -0) = +-pi
       *
       * so a shader taking the angle of a vector that happens to be zero gets
       * 135 degrees instead of 0. That is not a precision deviation of the
       * kind the fast_ prefix allows, so the origin is handled here and the
       * rest left to Mesa.
       *
       * The sign of a zero cannot be had from a float comparison -- -0 == 0 --
       * so the sign bit is read as an integer. A NIR value is a bit vector and
       * ilt reinterprets it; nir_atan2 avoids this only to match the GLSL
       * front-end, which is not a constraint here.
       */
      nir_def *y = a[0], *x = a[1];
      nir_def *origin = nir_iand(&c->b, nir_feq_imm(&c->b, y, 0.0),
                                 nir_feq_imm(&c->b, x, 0.0));
      nir_def *mag = nir_fmul_imm(&c->b,
                                  nir_b2fN(&c->b, nir_ilt_imm(&c->b, x, 0),
                                           y->bit_size),
                                  M_PI);
      nir_def *at_origin =
         nir_bcsel(&c->b, nir_ilt_imm(&c->b, y, 0), nir_fneg(&c->b, mag), mag);
      r = nir_bcsel(&c->b, origin, at_origin, nir_atan2(&c->b, y, x));
   } else if (!strcmp(op, "fast_asin") || !strcmp(op, "asin") ||
              !strcmp(op, "fast_acos") || !strcmp(op, "acos")) {
      /* The inverse sine and cosine, reduced to atan2, which this file
       * already has and which Mesa implements:
       *
       *    asin(x) = atan2(x, sqrt(1 - x*x))
       *    acos(x) = atan2(sqrt(1 - x*x), x)
       *
       * The reduction is exact rather than an approximation of its own, which
       * is why it is preferred to the polynomial in Mesa's SPIR-V front end
       * (build_asin in vtn_glsl450.c): that one's own comment says it "isn't
       * precise enough to meet half-float precision requirements" and names
       * this formula as the alternative it rejected for cost. Cost is the
       * right thing to spend here -- air.fast_acos is called by 183 of
       * Resident Evil 4's modules and the shape of a terminator's lighting
       * depends on it.
       *
       * (1 - x)*(1 + x) and not 1 - x*x: the two are the same number in exact
       * arithmetic and not in a float. Near |x| = 1 the subtraction of two
       * close values loses most of the significand -- at x = 1 - 2^-20 the
       * product form keeps the result to a few ulp where 1 - x*x has none of
       * the low bits left -- and |x| near 1 is exactly where a normal dotted
       * with a light direction spends its time.
       *
       * The edges fall out of atan2 rather than needing a case: the second
       * argument is a square root and so never negative, both forms reach
       * atan2(0, +-1) = {0, pi} at x = +-1, |x| > 1 takes the root of a
       * negative and gives NaN as the domain demands, and neither form can
       * reach atan2(0, 0) -- x and 1 - x*x are not both zero -- so the origin
       * this file corrects for plain atan2 is unreachable from here.
       */
      nir_def *x = a[0];
      nir_def *root = nir_fsqrt(&c->b,
         nir_fmul(&c->b, nir_fsub(&c->b, nir_imm_floatN_t(&c->b, 1.0, x->bit_size), x),
                  nir_fadd_imm(&c->b, x, 1.0)));
      bool is_asin = !strcmp(op, "fast_asin") || !strcmp(op, "asin");
      r = is_asin ? nir_atan2(&c->b, x, root) : nir_atan2(&c->b, root, x);
   } else if (!strcmp(op, "fast_atan") || !strcmp(op, "atan")) {
      /* one argument: the arc tangent of a ratio already taken, which is
       * Metal's atan(y_over_x) and GLSL's atan(y_over_x) both
       */
      r = nir_atan(&c->b, a[0]);
   } else if (!strcmp(op, "fast_sinh") || !strcmp(op, "sinh")) {
      /* 0.5 * (e^x - e^-x), which is Mesa's own lowering of GLSL sinh
       * (vtn_glsl450.c), with the small-argument case taken out of it.
       *
       * A DIFFERENCE OF TWO EXPONENTIALS HAS NO LOW BITS LEFT NEAR ZERO: at
       * x = 1e-8 both e^x and e^-x round to 1.0 in a float, so the formula
       * answers 0 where sinh(1e-8) is 1e-8 -- not an imprecise answer but a
       * wrong one, and the first thing tools/air/intrincheck.py said about
       * this lowering. sinh(x) = x + x^3/6, so below the x where x^3/6 falls
       * under the type's own precision the argument IS the answer, exactly;
       * 2^-12 is that point for a float (x^2/6 < 2^-24) and 2^-5 for a half.
       * Above it the formula keeps a few thousand ulp of relative error near
       * the threshold, which is what a difference of exponentials costs and
       * what the fast_ prefix licenses.
       */
      unsigned bits = a[0]->bit_size;
      nir_def *big = nir_fge_imm(&c->b, nir_fabs(&c->b, a[0]),
                                 bits > 16 ? 0x1p-12 : 0x1p-5);
      r = nir_bcsel(&c->b, big,
                    nir_fmul_imm(&c->b,
                                 nir_fsub(&c->b, nir_fexp(&c->b, a[0]),
                                          nir_fexp(&c->b, nir_fneg(&c->b, a[0]))), 0.5),
                    a[0]);
   } else if (!strcmp(op, "fast_cosh") || !strcmp(op, "cosh")) {
      r = nir_fmul_imm(&c->b, nir_fadd(&c->b, nir_fexp(&c->b, a[0]),
                                       nir_fexp(&c->b, nir_fneg(&c->b, a[0]))), 0.5);
   } else if (!strcmp(op, "fast_tanh") || !strcmp(op, "tanh")) {
      /* (e^x - e^-x) / (e^x + e^-x), with the two guards Mesa's own lowering
       * of GLSL tanh carries and for the same reasons (vtn_glsl450.c):
       *
       *  - the argument is clamped to +-10, above which e^x overflows while
       *    the answer has been 1.0 to the last bit of a float since |x| = 9;
       *  - and the clamp would turn a NaN into 10 and so a NaN into 1, so the
       *    result is taken only where the argument is large enough and handed
       *    back otherwise. That also keeps tanh(-0) = -0, which the division
       *    would give as +0... and this one is EXACTLY the shape of the
       *    air.sign bug recorded further up this file: a sign of zero that
       *    NIR's folder keeps and a backend need not.
       *
       * The threshold is 2^-12 (2^-5 for a half) and not zero, which is where
       * this differs from Mesa's: tanh(x) = x - x^3/3, so below that point
       * the argument is the answer to the last bit, and above it the
       * difference of exponentials loses the low bits the same way sinh's
       * does. With Mesa's threshold of zero, tanh(1e-8) came back 0.
       */
      unsigned bits = a[0]->bit_size;
      nir_def *x = nir_fmin(&c->b, nir_fmax(&c->b, a[0],
                                            nir_imm_floatN_t(&c->b, bits > 16 ? -10.0 : -4.2, bits)),
                            nir_imm_floatN_t(&c->b, bits > 16 ? 10.0 : 4.2, bits));
      nir_def *ex = nir_fexp(&c->b, x), *enx = nir_fexp(&c->b, nir_fneg(&c->b, x));
      bool was = c->b.exact;
      c->b.exact = true;
      nir_def *regular = nir_fge_imm(&c->b, nir_fabs(&c->b, a[0]),
                                     bits > 16 ? 0x1p-12 : 0x1p-5);
      c->b.exact = was;
      r = nir_bcsel(&c->b, regular,
                    nir_fdiv(&c->b, nir_fsub(&c->b, ex, enx), nir_fadd(&c->b, ex, enx)),
                    a[0]);
   } else if (!strcmp(op, "fast_asinh") || !strcmp(op, "asinh")) {
      /* (the K40's, 11-17) sign(x) * ln(|x| + sqrt(x^2 + 1)), the argument itself below 2^-12 (2^-5 for a half)
       * where the logarithm of a value next to one has no low bits left (asinh(x) = x - x^3/6) */
      unsigned bits = a[0]->bit_size;
      nir_def *ax = nir_fabs(&c->b, a[0]);
      nir_def *at = nir_fmul_imm(&c->b,
                                 nir_flog2(&c->b, nir_fadd(&c->b, ax,
                                                           nir_fsqrt(&c->b, nir_fadd_imm(&c->b,
                                                                                         nir_fmul(&c->b, ax, ax),
                                                                                         1.0)))),
                                 1.0 / M_LOG2E);
      bool was = c->b.exact;
      c->b.exact = true;
      nir_def *regular = nir_fge_imm(&c->b, ax, bits > 16 ? 0x1p-12 : 0x1p-5);
      nir_def *neg = nir_flt_imm(&c->b, a[0], 0.0);
      c->b.exact = was;
      r = nir_bcsel(&c->b, regular, nir_bcsel(&c->b, neg, nir_fneg(&c->b, at), at), a[0]);
   } else if (!strcmp(op, "fast_acosh") || !strcmp(op, "acosh")) {
      /* (the K40's, 11-17) ln(x + sqrt((x - 1)(x + 1))): the product form for the reason asin's has it; x < 1 takes
       * the root of a negative and gives NaN, as the domain says; acosh(1) = 0 (MLCompute's unary kernels) */
      nir_def *x = a[0];
      nir_def *root = nir_fsqrt(&c->b, nir_fmul(&c->b, nir_fadd_imm(&c->b, x, -1.0), nir_fadd_imm(&c->b, x, 1.0)));
      r = nir_fmul_imm(&c->b, nir_flog2(&c->b, nir_fadd(&c->b, x, root)), 1.0 / M_LOG2E);
   } else if (!strcmp(op, "fast_atanh") || !strcmp(op, "atanh")) {
      /* (the K40's, 11-17) 0.5 * ln((1 + x) / (1 - x)), with tanh's small-argument guard for the same reason: atanh(x)
       * = x + x^3/3, so below 2^-12 (2^-5 for a half) the argument is the answer, where the logarithm of a ratio
       * next to one has no low bits left. |x| = 1 gives +-inf and |x| > 1 the logarithm of a negative, NaN, as the
       * domain says. (iOS 16.5's image: 2 modules refused for it.) */
      unsigned bits = a[0]->bit_size;
      nir_def *one = nir_imm_floatN_t(&c->b, 1.0, bits);
      nir_def *ratio = nir_fdiv(&c->b, nir_fadd(&c->b, one, a[0]), nir_fsub(&c->b, one, a[0]));
      nir_def *at = nir_fmul_imm(&c->b, nir_flog2(&c->b, ratio), 0.5 / M_LOG2E);
      bool was = c->b.exact;
      c->b.exact = true;
      nir_def *regular = nir_fge_imm(&c->b, nir_fabs(&c->b, a[0]), bits > 16 ? 0x1p-12 : 0x1p-5);
      c->b.exact = was;
      r = nir_bcsel(&c->b, regular, at, a[0]);
   } else if (!strcmp(op, "fast_sinpi") || !strcmp(op, "sinpi") ||
              !strcmp(op, "fast_cospi") || !strcmp(op, "cospi") ||
              !strcmp(op, "fast_tanpi") || !strcmp(op, "tanpi")) {
      /* (the K40's, 11-17) the function of pi * x, the argument first reduced to [-1, 1] by its nearest even
       * integer (x - 2 * rint(x / 2), exact in a float) so that a large x does not lose its fraction in the
       * product; then sin / cos / their ratio. (iOS 16.5's image: fast_cospi refused once.) */
      unsigned bits = a[0]->bit_size;
      nir_def *red = nir_fsub(&c->b, a[0],
                              nir_fmul_imm(&c->b, nir_fround_even(&c->b, nir_fmul_imm(&c->b, a[0], 0.5)), 2.0));
      nir_def *ang = nir_fmul(&c->b, red, nir_imm_floatN_t(&c->b, M_PI, bits));
      if (strstr(op, "sinpi"))
         r = nir_fsin(&c->b, ang);
      else if (strstr(op, "cospi"))
         r = nir_fcos(&c->b, ang);
      else
         r = nir_fdiv(&c->b, nir_fsin(&c->b, ang), nir_fcos(&c->b, ang));
   } else if (!strcmp(op, "fast_exp") || !strcmp(op, "exp")) {
      /* the natural one: Apple's compiler names exp and exp2 separately */
      r = nir_fexp2(&c->b, nir_fmul_imm(&c->b, a[0], M_LOG2E));
   } else if (!strcmp(op, "fast_exp2") || !strcmp(op, "exp2")) {
      r = nir_fexp2(&c->b, a[0]);
   } else if (!strcmp(op, "fast_exp10") || !strcmp(op, "exp10")) {
      r = nir_fexp2(&c->b, nir_fmul_imm(&c->b, a[0], 3.321928094887362)); /* log2(10) */
   } else if (!strcmp(op, "fast_log") || !strcmp(op, "log")) {
      r = nir_fmul_imm(&c->b, nir_flog2(&c->b, a[0]), 1.0 / M_LOG2E);
   } else if (!strcmp(op, "fast_log2") || !strcmp(op, "log2")) {
      r = nir_flog2(&c->b, a[0]);
   } else if (!strcmp(op, "fast_log10") || !strcmp(op, "log10")) {
      r = nir_fmul_imm(&c->b, nir_flog2(&c->b, a[0]), 0.30102999566398120); /* 1/log2(10) */
   } else if (!strcmp(op, "fast_pow") || !strcmp(op, "pow") ||
              !strcmp(op, "fast_powr") || !strcmp(op, "powr")) {
      /* powr is pow with x >= 0 promised, which is what nir_fpow computes */
      r = nir_fpow(&c->b, a[0], a[1]);
   } else if (!strcmp(op, "fast_fmod") || !strcmp(op, "fmod") ||
              !strcmp(op, "fast_mod") || !strcmp(op, "mod")) {
      /* One lowering for the fast form as well as the plain one. Metal's
       * fast-math does license a lower-precision fmod and does license
       * ignoring the sign of a zero -- 131 of the corpus's 139 fmod
       * declarations are air.fast_fmod.f32, so the cheap form would be legal
       * for nearly all of them -- but a reference that is right for one
       * spelling and relaxed for another is a reference nobody can read, and
       * the extra instructions are about a dozen. If the cost ever matters,
       * the one-step form is nir_frem plus the zero's sign, and the condition
       * under which the two differ is written in air_fmod.
       */
      r = air_fmod(&c->b, a[0], a[1]);
   } else if (!strcmp(op, "fast_divide") || !strcmp(op, "divide")) {
      r = nir_fdiv(&c->b, a[0], a[1]);
   } else if (!strcmp(op, "saturate") || !strcmp(op, "fast_saturate")) {
      r = nir_fsat(&c->b, a[0]);
   } else if (!strcmp(op, "sign") && is_float) {
      /* Metal's sign is OpenCL's: sign(-0) is -0, sign(+0) is +0, sign(NaN)
       * is +0. nir_fsign will not promise that -- its own documentation says
       * that for a zero source "there is a preference for the result to have
       * the same sign, but this is not required (it is required by OpenCL)",
       * and likewise for NaN. A backend is therefore licensed to lose it, and
       * softpipe does: it answered +0 for -0 where NIR's own constant folder
       * answered -0, so folding the shader could never have shown this.
       *
       * Built from comparisons instead, which promise what Metal needs:
       * +1 where positive, -1 where negative, 0 for NaN because neither
       * comparison holds, and a zero handed back as it came so it keeps its
       * sign. No immediate is replicated, so this is the same for a vector.
       */
      nir_def *x = a[0];
      nir_def *pos = nir_b2fN(&c->b, nir_fgt_imm(&c->b, x, 0.0), x->bit_size);
      nir_def *neg = nir_b2fN(&c->b, nir_flt_imm(&c->b, x, 0.0), x->bit_size);
      r = nir_bcsel(&c->b, nir_feq_imm(&c->b, x, 0.0), x,
                    nir_fsub(&c->b, pos, neg));
   } else if (!strcmp(op, "sign")) {
      r = nir_isign(&c->b, a[0]);   /* the float case is above */
   } else if (!strcmp(op, "mix")) {
      /* mix(x, y, a) = x + a * (y - x), and that is what Metal defines */
      r = nir_fadd(&c->b, a[0],
                   nir_fmul(&c->b, a[2], nir_fsub(&c->b, a[1], a[0])));
   } else if (!strcmp(op, "dot")) {
      r = nir_fdot(&c->b, a[0], a[1]);
   } else if (!strcmp(op, "fast_fmin") || !strcmp(op, "fmin") || !strcmp(op, "min")) {
      r = is_float ? nir_fmin(&c->b, a[0], a[1])
                   : (is_signed ? nir_imin(&c->b, a[0], a[1]) : nir_umin(&c->b, a[0], a[1]));
   } else if (!strcmp(op, "fast_fmax") || !strcmp(op, "fmax") || !strcmp(op, "max")) {
      r = is_float ? nir_fmax(&c->b, a[0], a[1])
                   : (is_signed ? nir_imax(&c->b, a[0], a[1]) : nir_umax(&c->b, a[0], a[1]));
   } else if ((!strcmp(op, "fast_fmin3") || !strcmp(op, "fmin3") || !strcmp(op, "min3") ||
               !strcmp(op, "fast_fmax3") || !strcmp(op, "fmax3") || !strcmp(op, "max3") ||
               !strcmp(op, "fast_fmedian3") || !strcmp(op, "fmedian3") || !strcmp(op, "median3")) &&
              argc >= 3) {
      /* (the K40's) Metal's three-way min, max and median: air.fmax3.f16(half, half, half) and kin
       * in 9 or 10 of VectorKit's modules each. The median is max(min(a, b), min(max(a, b), c)).
       */
      nir_def *lo = is_float ? nir_fmin(&c->b, a[0], a[1])
                             : (is_signed ? nir_imin(&c->b, a[0], a[1]) : nir_umin(&c->b, a[0], a[1]));
      nir_def *hi = is_float ? nir_fmax(&c->b, a[0], a[1])
                             : (is_signed ? nir_imax(&c->b, a[0], a[1]) : nir_umax(&c->b, a[0], a[1]));
      if (strstr(op, "min3"))
         r = is_float ? nir_fmin(&c->b, lo, a[2])
                      : (is_signed ? nir_imin(&c->b, lo, a[2]) : nir_umin(&c->b, lo, a[2]));
      else if (strstr(op, "max3"))
         r = is_float ? nir_fmax(&c->b, hi, a[2])
                      : (is_signed ? nir_imax(&c->b, hi, a[2]) : nir_umax(&c->b, hi, a[2]));
      else {
         nir_def *mid = is_float ? nir_fmin(&c->b, hi, a[2])
                                 : (is_signed ? nir_imin(&c->b, hi, a[2]) : nir_umin(&c->b, hi, a[2]));
         r = is_float ? nir_fmax(&c->b, lo, mid)
                      : (is_signed ? nir_imax(&c->b, lo, mid) : nir_umax(&c->b, lo, mid));
      }
   } else if (!strcmp(op, "is_uniform")) {
      /* (the K40's) whether a value is the same in every thread of the SIMD group. VectorKit asks it
       * of a constant (air.is_uniform.f16(half 0xH2C00)), which is uniform; anything else is answered
       * "not known to be", which only ever sends a shader down the path that does not assume it.
       */
      r = nir_imm_bool(&c->b, a[0]->parent_instr->type == nir_instr_type_load_const);
   } else if (!strcmp(op, "pack") && n->num >= 3 && !strcmp(n->part[1], "unorm") &&
              !strcmp(n->part[2], "rgb10a2") && argc >= 1 && a[0]->num_components == 4) {
      /* (12-06, from oosexgang/hakios-xnu-kernel common 5dc6b008: "Merge remote-tracking branch 'origin/main' into
       * renoir" -- the commit that brought upstream's first-generation air_intrinsics.c its rgb10a2 pack and unpack,
       * as they stand at hxk/common e72c3edd) Metal's pack_float_to_unorm10a2: each channel saturated, times its maximum, rounded
       * to even, at 10, 10, 10 and 2 bits from the low end. RenderBox's three effect shaders on iOS 16.5 were refused
       * on it ("air.pack.unorm (a packing this frontend does not know)"): nothing that translated before changes. */
      nir_def *f = nir_fsat(&c->b, nir_f2f32(&c->b, a[0]));
      static const unsigned width[4] = { 10, 10, 10, 2 }, shift[4] = { 0, 10, 20, 30 };
      r = nir_imm_int(&c->b, 0);
      for (unsigned i = 0; i < 4; i++) {
         nir_def *q = nir_f2u32(&c->b, nir_fround_even(&c->b,
            nir_fmul_imm(&c->b, nir_channel(&c->b, f, i), (1u << width[i]) - 1)));
         r = nir_ior(&c->b, r, nir_ishl_imm(&c->b, q, shift[i]));
      }
   } else if (!strcmp(op, "pack") && n->num >= 3 && !strcmp(n->part[1], "unorm") &&
              !strcmp(n->part[2], "rgb565") && argc >= 1 && a[0]->num_components == 3) {
      /* (12-06, from oosexgang/hakios-xnu-kernel common 5dc6b008: "Merge remote-tracking branch 'origin/main' into
       * renoir", the first-generation rgb565 pack) RenderBox's resolve shaders (uber_resolve_fragment,
       * resolve_color_fragment, resolve_sample_fragment -- iOS 16.5's as Darwin 26's): three channels into one 16-bit
       * word at 5, 6 and 5 bits, component 0 the LOW field as in unorm4x8, each clamped to [0, 1] and rounded to
       * nearest even. Refused before: nothing that translated then changes. */
      nir_def *f = nir_fsat(&c->b, nir_f2f32(&c->b, a[0]));
      static const unsigned width[3] = { 5, 6, 5 }, shift[3] = { 0, 5, 11 };
      r = nir_imm_int(&c->b, 0);
      for (unsigned i = 0; i < 3; i++) {
         nir_def *q = nir_f2u32(&c->b, nir_fround_even(&c->b,
            nir_fmul_imm(&c->b, nir_channel(&c->b, f, i), (1u << width[i]) - 1)));
         r = nir_ior(&c->b, r, nir_ishl_imm(&c->b, q, shift[i]));
      }
      r = nir_u2uN(&c->b, r, air_nir_bit_size(c, in->base.type));
   } else if (!strcmp(op, "pack") && n->num >= 2) {
      /* (the K40's) pack_float_to_unorm2x16, _snorm2x16, _unorm4x8, _snorm4x8 (VectorKit: 18, 9 and 3
       * modules): GLSL's packUnorm2x16 and kin, component 0 in the low bits, so NIR's opcodes are the
       * operations (ir3 lowers them, as it does unpack_unorm_4x8 above); halves widened first.
       */
      nir_def *v = a[0]->bit_size == 16 ? nir_f2f32(&c->b, a[0]) : a[0];

      if (!strcmp(n->part[1], "unorm2x16"))
         r = nir_pack_unorm_2x16(&c->b, v);
      else if (!strcmp(n->part[1], "snorm2x16"))
         r = nir_pack_snorm_2x16(&c->b, v);
      else if (!strcmp(n->part[1], "unorm4x8"))
         r = nir_pack_unorm_4x8(&c->b, n->num >= 3 && !strcmp(n->part[2], "srgb") ? air_srgb_rgb(c, v, true) : v);
      else if (!strcmp(n->part[1], "snorm4x8"))
         r = nir_pack_snorm_4x8(&c->b, v);
      else {
         c->b.exact = was_exact;
         return air_error(c, "intrinsic: air.pack.%s (a packing this frontend does not know)", n->part[1]);
      }
   } else if (!strcmp(op, "fast_clamp") || !strcmp(op, "clamp")) {
      if (is_float)
         r = nir_fmin(&c->b, nir_fmax(&c->b, a[0], a[1]), a[2]);
      else if (is_signed)
         r = nir_imin(&c->b, nir_imax(&c->b, a[0], a[1]), a[2]);
      else
         r = nir_umin(&c->b, nir_umax(&c->b, a[0], a[1]), a[2]);
   } else if (!strcmp(op, "fast_ldexp") || !strcmp(op, "ldexp")) {
      r = nir_ldexp(&c->b, a[0], nir_i2i32(&c->b, a[1]));
   } else if (!strcmp(op, "fast_fma") || !strcmp(op, "fma") || !strcmp(op, "mad")) {
      r = nir_ffma(&c->b, a[0], a[1], a[2]);
   } else if (!strcmp(op, "abs")) {
      r = is_float ? nir_fabs(&c->b, a[0]) : nir_iabs(&c->b, a[0]);
   } else if (!strcmp(op, "abs_diff")) {
      r = is_signed ? nir_iabs(&c->b, nir_isub(&c->b, a[0], a[1]))
                    : nir_isub(&c->b, nir_umax(&c->b, a[0], a[1]),
                               nir_umin(&c->b, a[0], a[1]));
   } else if (!strcmp(op, "add_sat")) {
      r = is_signed ? nir_iadd_sat(&c->b, a[0], a[1]) : nir_uadd_sat(&c->b, a[0], a[1]);
   } else if (!strcmp(op, "sub_sat")) {
      r = is_signed ? nir_isub_sat(&c->b, a[0], a[1]) : nir_usub_sat(&c->b, a[0], a[1]);
   } else if (!strcmp(op, "mul_hi")) {
      r = is_signed ? nir_imul_high(&c->b, a[0], a[1]) : nir_umul_high(&c->b, a[0], a[1]);
   } else if (!strcmp(op, "popcount")) {
      /* (the K40's, 11-18) bit_count's answer is 32 bits whatever its source: of a narrower value, widened first and
       * the count narrowed back to the value's width (as clz and ctz below) */
      unsigned bits = a[0]->bit_size;
      r = nir_bit_count(&c->b, bits < 32 ? nir_u2u32(&c->b, a[0]) : a[0]);
      if (bits != 32)
         r = nir_u2uN(&c->b, r, bits);
   } else if (!strcmp(op, "clz")) {
      /* (the K40's, 11-17) width - 1 - the highest set bit, which is the width for a zero (ufind_msb(0) = -1): ir3
       * has no uclz ("Unhandled ALU op: uclz", SceneKit's depth min/max and debug kernels in the PC's debug ir3) and
       * does find_msb with its own clz instruction. Of the value widened to 32 bits, the answer the input's width. */
      unsigned bits = a[0]->bit_size;
      nir_def *msb = nir_ufind_msb(&c->b, bits < 32 ? nir_u2u32(&c->b, a[0]) : a[0]);
      r = nir_isub(&c->b, nir_imm_int(&c->b, bits - 1), msb);
      if (bits != 32)
         r = nir_u2uN(&c->b, r, bits);
   } else if (!strcmp(op, "ctz")) {
      /* Metal's ctz returns the type's width when the value is zero.
       * (the K40's, 11-18) find_lsb's answer is 32 bits whatever its source, and the width's constant was made at the
       * value's: a 16-bit ctz was a bcsel of a 16- and a 32-bit value (nir_builder's assertion in the PC's debug ir3,
       * MPSMatrix's MatrixSoftMaxGradient; wrong code in a release build). Done at 32 bits, narrowed at the end. */
      unsigned bits = a[0]->bit_size;
      nir_def *v = bits < 32 ? nir_u2u32(&c->b, a[0]) : a[0];
      nir_def *lsb = nir_find_lsb(&c->b, v);
      r = nir_bcsel(&c->b, nir_ieq_imm(&c->b, v, 0), nir_imm_int(&c->b, bits), lsb);
      if (bits != 32)
         r = nir_u2uN(&c->b, r, bits);
   } else if (!strcmp(op, "reverse_bits")) {
      /* (NIR's is of 32 bits: of a narrower number, the high end of it) */
      r = nir_bitfield_reverse(&c->b, nir_u2u32(&c->b, a[0]));
      if (a[0]->bit_size < 32)
         r = nir_u2uN(&c->b, nir_ushr_imm(&c->b, r, 32 - a[0]->bit_size), a[0]->bit_size);
   } else if (!strcmp(op, "rotate")) {
      r = nir_urol(&c->b, a[0], nir_u2u32(&c->b, a[1]));
   } else if (!strcmp(op, "extract_bits")) {
      r = is_signed ? nir_ibitfield_extract(&c->b, a[0], nir_u2u32(&c->b, a[1]),
                                            nir_u2u32(&c->b, a[2]))
                    : nir_ubitfield_extract(&c->b, a[0], nir_u2u32(&c->b, a[1]),
                                            nir_u2u32(&c->b, a[2]));
   } else if (!strcmp(op, "insert_bits")) {
      r = nir_bitfield_insert(&c->b, a[0], a[1], nir_u2u32(&c->b, a[2]),
                              nir_u2u32(&c->b, a[3]));
   } else if (!strcmp(op, "dfdx")) {
      r = nir_ddx(&c->b, a[0]);
   } else if (!strcmp(op, "dfdy")) {
      r = nir_ddy(&c->b, a[0]);
   } else if (!strcmp(op, "fwidth")) {
      r = nir_fadd(&c->b, nir_fabs(&c->b, nir_ddx(&c->b, a[0])),
                   nir_fabs(&c->b, nir_ddy(&c->b, a[0])));
   } else if (!strcmp(op, "get_simd_width") || !strcmp(op, "get_thread_execution_width") ||
              !strcmp(op, "get_simdgroup_size")) {
      /* (W10 P3.2) and get_simdgroup_size -- what the plain simd_shuffle_and_fill_down / _up pass as their modulo
       * (metal_simdgroup: `__metal_get_simdgroup_size(ushort())`), an i16: the width at the call's own */
      /* (W10 P3.3) a simd32 module's group is 32 lanes (air_ctx.simd32); (W10 P3.5) a kernel's with SIMD32 grouping
       * the cluster's K (air_ctx.simd_lanes) */
      r = c->simd_lanes ? nir_imm_int(&c->b, c->simd_lanes) : nir_load_subgroup_size(&c->b);
      if (air_nir_bit_size(c, in->base.type) != r->bit_size)
         r = nir_u2uN(&c->b, r, air_nir_bit_size(c, in->base.type));
   } else if (!strcmp(op, "all")) {
      r = nir_ball(&c->b, a[0]);
   } else if (!strcmp(op, "any")) {
      r = nir_bany(&c->b, a[0]);
   } else if (!strcmp(op, "simd_sum")) {
      /* Metal's simd_sum: the sum over the SIMD group, given to every lane.
       * NIR's reduce with cluster_size 0 is that, and ir3 has it
       * (nir_intrinsic_reduce in ir3_compiler_nir.c) and splits a vector into
       * scalars on the way (nir_lower_subgroups with lower_to_scalar).
       *
       * Only the sum, because only the sum occurs: Apple's vocabulary carries
       * sixteen more air.simd_* names (product, min, max, and, or, ballot,
       * shuffle, the prefix scans) and no module of either corpus calls one,
       * so each would be code with no case behind it. A float reduction has no
       * defined order in Metal or in NIR, so nothing here could be checked
       * bit-exactly even on the phone.
       */
      /* (W10 P3.5) with SIMD32 grouping over the lane's cluster of K (air_ctx.simd_clustered): one a cluster */
      if (c->simd_clustered)
         r = s32_scan(c, a[0], is_float ? nir_op_fadd : nir_op_iadd, 0);
      else
         r = nir_reduce(&c->b, a[0],
                        .reduction_op = is_float ? nir_op_fadd : nir_op_iadd);
   } else if (simd_reduction(op, is_float, is_signed, &rop, &cluster, &scan)) {
      /* (the K40's, 11-16) the rest of Metal's SIMD-group and quad arithmetic, each NIR's own and ir3's (its
       * reduce_op_to_ir3 serves add, mul, min, max -- signed, unsigned, float -- and, or, xor; clustered reduces and
       * the scans are lowered by ir3 itself): simd_product/min/max/and/or/xor over the group, quad_* over the four
       * lanes of a quad (cluster 4, exact on any width), simd_prefix_{inclusive,exclusive}_{sum,product}. The group
       * is this implementation's (64 or 128 lanes), as for simd_sum. (W10 P3.5) With SIMD32 grouping the lane's
       * cluster: the reductions and the scans one a cluster (s32_scan). */
      if (!cluster && c->simd_clustered)
         r = s32_scan(c, a[0], rop, scan);
      else if (scan == 1)
         r = nir_inclusive_scan(&c->b, a[0], .reduction_op = rop);
      else if (scan == 2)
         r = nir_exclusive_scan(&c->b, a[0], .reduction_op = rop);
      else
         r = nir_reduce(&c->b, a[0], .reduction_op = rop, .cluster_size = cluster);
   } else if (!strcmp(op, "simd_broadcast") && argc >= 2) {
      /* (the K40's, 11-16) one lane's value, the lane named by the (uniform) second argument; (W10 P3.5) with
       * SIMD32 grouping that lane of the lane's own cluster (s32_read) */
      if (c->simd_clustered) {
         nir_def *l = nir_iand_imm(&c->b, nir_u2u32(&c->b, a[1]), c->simd_lanes - 1);
         nir_def *const idx[S32_CLUSTERS] = { l, l, l, l };
         r = s32_read(c, a[0], idx);
      } else {
         r = nir_read_invocation(&c->b, a[0], nir_u2u32(&c->b, a[1]));
      }
   } else if (!strcmp(op, "simd_shuffle_xor") && argc >= 2) {
      /* (W10 P3.5) with SIMD32 grouping the mask's low bits: lane ^ mask stays in the cluster (below K, the same) */
      r = nir_shuffle_xor(&c->b, a[0], c->simd_clustered ? nir_iand_imm(&c->b, nir_u2u32(&c->b, a[1]),
                                                                        c->simd_lanes - 1)
                                                         : nir_u2u32(&c->b, a[1]));
   } else if ((!strcmp(op, "quad_broadcast") || !strcmp(op, "quad_shuffle")) && argc >= 2) {
      /* quad_broadcast: one lane of the quad for all four; quad_shuffle: each lane its own source lane in its quad.
       * Both as a shuffle to the quad's first lane plus that one (nir_quad_broadcast gave lane 0's value for every
       * index on the phone: System Check metal.simd, round b4, 11-16). */
      nir_def *base = nir_iand_imm(&c->b, nir_load_subgroup_invocation(&c->b), ~3u);
      r = nir_shuffle(&c->b, a[0], nir_ior(&c->b, base, nir_iand_imm(&c->b, nir_u2u32(&c->b, a[1]), 3)));
   } else if (!strcmp(op, "simd_is_first")) {
      /* (W10 P3.5) with SIMD32 grouping the first active lane of the cluster: its bit the lowest of the cluster's */
      r = c->simd_clustered ? nir_ieq(&c->b, s32_pos(c), nir_find_lsb(&c->b, s32_vote(c, nir_imm_true(&c->b))))
                            : nir_elect(&c->b, 1);
   } else if ((!strcmp(op, "simd_shuffle_down") || !strcmp(op, "simd_shuffle_up")) && argc >= 2 &&
              c->simd_clustered) {
      /* (W10 P3.5) with SIMD32 grouping inside the cluster */
      r = s32_shift(c, a[0], nir_u2u32(&c->b, a[1]), !strcmp(op, "simd_shuffle_down"));
   } else if ((!strcmp(op, "simd_shuffle_down") || !strcmp(op, "simd_shuffle_up")) && argc >= 2) {
      /* (the K40's) Metal's simd_shuffle_down / _up: the value of the lane delta above / below,
       * and -- unlike NIR's, which leaves them undefined -- the lanes with none keep their own
       * value. Core Image's stdlib uses the down form (air.simd_shuffle_down.v2f32(<2 x float>,
       * i16)). ir3 on a6xx has no shuffle instruction; nir_lower_subgroups lowers this one.
       */
      bool down = !strcmp(op, "simd_shuffle_down");
      nir_def *delta = nir_u2u32(&c->b, a[1]);
      nir_def *lane = nir_load_subgroup_invocation(&c->b);
      nir_def *moved = down ? nir_shuffle_down(&c->b, a[0], delta) : nir_shuffle_up(&c->b, a[0], delta);
      nir_def *inside = down ? nir_ult(&c->b, nir_iadd(&c->b, lane, delta), nir_load_subgroup_size(&c->b))
                             : nir_uge(&c->b, lane, delta);
      r = nir_bcsel(&c->b, inside, moved, a[0]);
   } else if ((!strcmp(op, "quad_shuffle_down") || !strcmp(op, "quad_shuffle_up")) && argc >= 2) {
      /* (the K40's, 11-17) the same within a quad: the lane delta above / below in its quad of four, the lanes with
       * none keeping their own value -- as quad_shuffle above, a shuffle to the quad's first lane plus the source's
       * place (iOS 16.5's VideoProcessing: quad_shuffle_down.u.i32 and .v4f32) */
      bool down = !strcmp(op, "quad_shuffle_down");
      nir_def *delta = nir_u2u32(&c->b, a[1]);
      nir_def *lane = nir_load_subgroup_invocation(&c->b);
      nir_def *q = nir_iand_imm(&c->b, lane, 3);
      nir_def *from = down ? nir_iadd(&c->b, q, delta) : nir_isub(&c->b, q, delta);
      nir_def *inside = down ? nir_ult_imm(&c->b, from, 4) : nir_uge(&c->b, q, delta);
      nir_def *src = nir_ior(&c->b, nir_iand_imm(&c->b, lane, ~3u), nir_iand_imm(&c->b, from, 3));
      r = nir_bcsel(&c->b, inside, nir_shuffle(&c->b, a[0], src), a[0]);
   } else if (!strcmp(op, "normalize_function_constant_predicate")) {
      /* Metal's compiler stores the predicates that say whether a dependent
       * function constant applies in `__metal_implicit_fc_pred_N` bytes, and
       * puts every one through this before storing it. The name is in Apple's
       * own vocabulary (it sits between air.nextafter and air.pack.snorm1x8 in
       * AGXCompilerCore's list of operation names, section 3.2), but no string
       * or symbol in that binary says what it computes, so the reading here is
       * C's: a byte is a predicate if it is not zero.
       *
       * THE CORPUS CANNOT TELL THAT APART FROM THE IDENTITY, and saying so is
       * the point: every argument it is given in these modules is a
       * `zext i1 ... to i8`, already 0 or 1, and any function that agrees with
       * the identity on {0, 1} gives the same answer. A byte of 2 would
       * discriminate, and nothing produces one here -- so this is a reading
       * that no measurement available on this machine can confirm or refute,
       * and a shader that fed it a wider byte would be the first test of it.
       */
      r = nir_b2iN(&c->b, nir_ine_imm(&c->b, a[0], 0),
                   air_nir_bit_size(c, in->base.type));
   } else if (!strcmp(op, "unpack") && n->num >= 2 &&
              !strcmp(n->part[1], "unorm4x8")) {
      /* four unsigned bytes of a word, each divided by 255. Component 0 is the
       * LOW byte, which is both GLSL's unpackUnorm4x8 and Metal's
       * unpack_unorm4x8_to_float, so NIR's opcode is the operation and not an
       * approximation of it. ir3 has no instruction for it and does not need
       * one: it sets lower_unpack_unorm_4x8, and nir_opt_algebraic turns it
       * into four extract_u8 and a divide.
       */
      r = nir_unpack_unorm_4x8(&c->b, a[0]);
      if (n->num >= 3 && !strcmp(n->part[2], "srgb"))
         r = air_srgb_rgb(c, r, false);
      if (air_nir_bit_size(c, in->base.type) == 16)
         r = nir_f2f16(&c->b, r);
   } else if (!strcmp(op, "unpack") && n->num >= 2 &&
              (!strcmp(n->part[1], "snorm4x8") || !strcmp(n->part[1], "unorm2x16") ||
               !strcmp(n->part[1], "snorm2x16"))) {
      /* (the K40's, 11-17) the other three, as unorm4x8 above: Metal's unpack_snorm4x8_to_float is
       * max(byte / 127, -1), GLSL's unpackSnorm4x8 clamp(byte / 127, -1, 1) -- the same numbers, a byte being at
       * most 127 -- and the 16-bit ones the same over 65535 / 32767, component 0 the low half. ir3 lowers all
       * three (lower_unpack_*). (iOS 16.5's image: snorm4x8 refused 3 times.) */
      r = !strcmp(n->part[1], "snorm4x8") ? nir_unpack_snorm_4x8(&c->b, a[0]) :
          !strcmp(n->part[1], "unorm2x16") ? nir_unpack_unorm_2x16(&c->b, a[0]) :
                                             nir_unpack_snorm_2x16(&c->b, a[0]);
      if (air_nir_bit_size(c, in->base.type) == 16)
         r = nir_f2f16(&c->b, r);
   } else if (!strcmp(op, "unpack") && n->num >= 3 && !strcmp(n->part[1], "unorm") &&
              !strcmp(n->part[2], "rgb10a2")) {
      /* (12-06, from oosexgang/hakios-xnu-kernel common 5dc6b008: "Merge remote-tracking branch 'origin/main' into
       * renoir", the first-generation rgb10a2 unpack) Metal's unpack_unorm10a2_to_float: 10, 10, 10 and 2 bits from the low end, each over
       * its own maximum (VideoToolbox's VTMTSComputeFunction1x1 and kin; refused before, so nothing changes). */
      nir_def *w = nir_u2u32(&c->b, a[0]);
      static const unsigned width[4] = { 10, 10, 10, 2 }, shift[4] = { 0, 10, 20, 30 };
      nir_def *ch[4];
      for (unsigned i = 0; i < 4; i++)
         ch[i] = nir_fmul_imm(&c->b, nir_u2f32(&c->b, nir_ubitfield_extract(&c->b, w,
                     nir_imm_int(&c->b, shift[i]), nir_imm_int(&c->b, width[i]))),
                     1.0 / ((1u << width[i]) - 1));
      r = nir_vec(&c->b, ch, 4);
      if (air_nir_bit_size(c, in->base.type) == 16)
         r = nir_f2f16(&c->b, r);
   } else if ((!strcmp(op, "hadd") || !strcmp(op, "rhadd")) && n->num >= 2 && argc == 2 &&
              (n->part[1][0] == 's' || n->part[1][0] == 'u')) {
      /* (the K40's, 11-17) air.[r]hadd.<s|u>.<type>: (x + y) >> 1 without the sum's overflow, rhadd rounding up --
       * NIR's [iu][r]hadd exactly, which ir3 lowers (lower_hadd). (iOS 16.5's image: rhadd.u.i16 refused once.) */
      bool s = n->part[1][0] == 's', round = op[0] == 'r';
      r = round ? (s ? nir_irhadd(&c->b, a[0], a[1]) : nir_urhadd(&c->b, a[0], a[1]))
                : (s ? nir_ihadd(&c->b, a[0], a[1]) : nir_uhadd(&c->b, a[0], a[1]));
   } else if (!strcmp(op, "convert")) {
      /* air.convert.<dst sign>.<dst type>.<src sign>.<src type> */
      if (n->num < 5) {
         c->b.exact = was_exact;
         return air_error(c, "intrinsic: %s (a convert without both types)", op);
      }
      const struct air_type *dt = in->base.type;
      const struct air_type *st = in->operands[1]->type;
      unsigned bits = air_nir_bit_size(c, dt);
      bool dst_float = n->part[1][0] == 'f';
      bool src_float = n->part[3][0] == 'f';
      bool src_signed = n->part[3][0] == 's';
      nir_def *x = a[0];
      if (!src_float && air_type_bit_size(air_type_scalar(st)) == 1)
         x = src_signed ? nir_ineg(&c->b, nir_b2i32(&c->b, x)) : nir_b2i32(&c->b, x);
      /* A BOOL DESTINATION IS NOT A CONVERSION. C's rule, which MSL inherits,
       * is `x != 0`, and in NIR a boolean is a 1-bit def -- so asking
       * nir_f2uN for one bit produces f2u1, an opcode ir3 has no instruction
       * for and no lowering of. That is the whole of why
       * variable_blur_frag_{lpf,lph} were the only two modules of QuartzCore's
       * library to reach the backend and die there: "Unhandled ALU op: f2u1",
       * from air.convert.u.i1.f.f32. The comparison is also the right answer
       * rather than a way round the backend: a conversion would have a
       * rounding mode, and bool(0.5) is true, not false.
       */
      if (bits == 1)
         r = src_float ? nir_fneu_imm(&c->b, x, 0.0) : nir_ine_imm(&c->b, x, 0);
      else if (dst_float && src_float)
         r = nir_f2fN(&c->b, x, bits);
      else if (dst_float)
         r = src_signed ? nir_i2fN(&c->b, x, bits) : nir_u2fN(&c->b, x, bits);
      else if (src_float)
         r = n->part[1][0] == 's' ? nir_f2iN(&c->b, x, bits) : nir_f2uN(&c->b, x, bits);
      else
         r = src_signed ? nir_i2iN(&c->b, x, bits) : nir_u2uN(&c->b, x, bits);
   } else {
      *handled = false;
   }

   c->b.exact = was_exact;
   if (!*handled)
      return true;
   if (!r)
      return false;
   air_set(c, &in->base, air_val_ssa(c, r));
   return true;
}

/* -- function constants ------------------------------------------------- */

/* air.is_function_constant_defined(ptr to the constant's global)
 *
 * Metal's companion to `[[function_constant(n)]]`: a shader may ask whether
 * the pipeline supplied a value for a constant, and guard the code that reads
 * it. The answer is known at translation time -- it is exactly whether the
 * caller passed a value for that index in air_to_nir_options -- so this folds
 * to a constant and the guarded branch folds away with it.
 *
 * It is handled here, before math_op, because its argument is a POINTER and
 * math_op resolves every argument as a number: the four fixed_vert_* modules
 * stopped at "a pointer where a number belongs" with no instruction named,
 * because the failure was in reading the arguments and not in the operation.
 */
static bool
fc_defined_op(struct air_ctx *c, const struct air_inst *in)
{
   if (in->num_operands != 2)
      return air_error(c, "intrinsic: air.is_function_constant_defined of %u arguments",
                       in->num_operands - 1);
   struct air_val *p = air_get(c, in->operands[1]);
   if (!p)
      return false;
   if (p->kind != AIR_VAL_PTR || p->ptr.class != AIR_PTR_FUNCTION_CONSTANT)
      return air_error(c, "intrinsic: air.is_function_constant_defined of something "
                          "that is not a function constant");
   bool defined = false;
   for (unsigned i = 0; c->options && i < c->options->num_constants; i++)
      if (c->options->constants[i].index == p->ptr.binding)
         defined = true;
   air_set(c, &in->base, air_val_ssa(c, nir_imm_bool(&c->b, defined)));
   return true;
}

/* -- atomics ------------------------------------------------------------ */

static bool
atomic_op(struct air_ctx *c, const struct air_inst *in, const struct air_name *n)
{
   /* air.atomic.{global,local}.<op>[.<sign>].<type>(ptr, value?, order,
    * scope, volatile)
    */
   if (n->num < 3)
      return air_error(c, "intrinsic: an atomic without a name");
   const char *where = n->part[1];
   const char *op = n->part[2];
   bool is_signed = n->num >= 5 ? is_signed_part(n->part[3]) : true;

   struct air_val *pv = air_get(c, in->operands[1]);
   if (!pv)
      return false;
   if (pv->kind != AIR_VAL_PTR)
      return air_error(c, "intrinsic: an atomic on something that is not a pointer");
   struct air_ptr p = pv->ptr;

   bool shared = !strcmp(where, "local");
   if (shared != (p.class == AIR_PTR_SHARED))
      return air_error(c, "intrinsic: air.atomic.%s on %s memory", where,
                       p.class == AIR_PTR_SHARED ? "threadgroup" : "device");

   nir_def *off = p.offset ? p.offset : nir_imm_int(&c->b, 0);

   /* Compare-exchange, refused before the memory order is read -- because its
    * arguments are in different places and reading them as the others' gave a
    * sentence about the wrong thing. Its signature, decoded from the call
    * sites so that implementing it needs no second reading:
    *
    *   i32 air.atomic.<global|local>.cmpxchg.weak.i32(
    *          ptr object, ptr expected, i32 desired,
    *          i32 success_order, i32 failure_order, i32 scope, i1 volatile)
    *
    * so the order this used to read as argument 3 is the DESIRED VALUE, which
    * is not a constant, and 4 modules of Resident Evil 4 were told "with a
    * memory order that is not a constant" about an operation this does not
    * implement at all.
    *
    * THE RESULT IS THE OBJECT'S OLD VALUE and not a boolean, which is read off
    * what the callers do with it rather than from the name: Metal's
    * atomic_compare_exchange_weak_explicit returns bool, and every call site
    * here instead feeds the result to `icmp ne i32 %expected, %result` and
    * then re-loads *expected -- the weak-CAS retry loop HLSL's
    * InterlockedCompareExchange compiles to. A lowering is three operations
    * (load *expected, nir_atomic_op_cmpxchg, store the old value back through
    * `expected`, whose conditional-on-failure store may be unconditional
    * because on success it writes the value already there), and what stops it
    * is not the operation but the check: nothing in tools/air/atomiccheck.py
    * can make a wrong compare-exchange show, and an atomic that is only
    * compiled is the one kind this project will not claim.
    */
   /* (the K40's, 11-18) ... and now lowered so, with the check the paragraph above asks for: System Check's
    * metal.atomic.cmpxchg (build 27) runs a compare-exchange retry loop over 64 threads on the phone's GPU, and a
    * compare that must fail and one that must succeed, the failed one's `expected` read back. Relaxed orders only, as
    * every other atomic here. The store back through `expected` is unconditional: on success it writes the value
    * that is there already. A result of i1 (a variant that returns the success) is the comparison. */
   if (!strcmp(op, "cmpxchg")) {
      uint64_t success_order, failure_order;
      if (in->num_operands < 6 || !air_const_uint(in->operands[4], &success_order) ||
          !air_const_uint(in->operands[5], &failure_order))
         return air_error(c, "intrinsic: air.atomic.%s.cmpxchg without constant memory orders", where);
      if (success_order != 0 || failure_order != 0)
         return air_error(c, "intrinsic: air.atomic.%s.cmpxchg with memory orders %u/%u; only relaxed (0) is "
                             "translated", where, (unsigned)success_order, (unsigned)failure_order);
      struct air_val *ev = air_get(c, in->operands[2]);
      if (!ev)
         return false;
      if (ev->kind != AIR_VAL_PTR)
         return air_error(c, "intrinsic: air.atomic.%s.cmpxchg whose `expected` is not a pointer", where);
      nir_def *desired = air_get_ssa(c, in->operands[3]);
      if (!desired)
         return false;
      nir_def *expected = air_load_ptr(c, ev->ptr, in->operands[3]->type, 0);
      if (!expected)
         return false;
      if (expected->bit_size != desired->bit_size || expected->num_components != 1 || desired->num_components != 1)
         return air_error(c, "intrinsic: air.atomic.%s.cmpxchg of %u-bit values with a %u-bit `expected`", where,
                          desired->bit_size, expected->bit_size);
      nir_def *old;
      if (shared)
         old = nir_shared_atomic_swap(&c->b, desired->bit_size, off, expected, desired,
                                      .atomic_op = nir_atomic_op_cmpxchg);
      else if (p.class == AIR_PTR_SSBO)
         old = nir_ssbo_atomic_swap(&c->b, desired->bit_size, nir_imm_int(&c->b, p.binding), off, expected,
                                    desired, .atomic_op = nir_atomic_op_cmpxchg);
      else
         return air_error(c, "intrinsic: a compare-exchange on a pointer that is not a buffer");
      if (!air_store_ptr(c, ev->ptr, old, 0))
         return false;
      const struct air_type *rt = in->base.type;
      if (rt && rt->kind == AIR_TYPE_INT && rt->bits == 1)
         air_set(c, &in->base, air_val_ssa(c, nir_ieq(&c->b, old, expected)));
      else if (rt && rt->kind != AIR_TYPE_VOID)
         air_set(c, &in->base, air_val_ssa(c, old));
      return true;
   }

   /* The memory order, which this lowering is right for exactly one value of.
    * That argument is Metal's memory_order, and every atomic in the corpus
    * passes 0 -- memory_order_relaxed. A relaxed load or store of an aligned
    * 32-bit word is a plain load or store, which is what happens below, and a
    * relaxed read-modify-write needs no barrier either. A stronger order would
    * need one that is not emitted, so rather than ignore the argument and be
    * quietly wrong on a shader that asks for more, refuse it by name. Read
    * through air_const_uint because a zero arrives as CST_CODE_NULL about as
    * often as as an integer.
    */
   unsigned iorder = !strcmp(op, "load") ? 2 : 3;
   uint64_t order;
   if (in->num_operands <= iorder ||
       !air_const_uint(in->operands[iorder], &order))
      return air_error(c, "intrinsic: air.atomic.%s.%s with a memory order that is "
                          "not a constant", where, op);
   if (order != 0)
      return air_error(c, "intrinsic: air.atomic.%s.%s with memory_order %u; only "
                          "relaxed (0) is translated, and a stronger one needs a "
                          "barrier this does not emit", where, op, (unsigned)order);

   if (!strcmp(op, "load")) {
      nir_def *r = air_load_ptr(c, p, in->base.type, 0);
      if (!r)
         return false;
      air_set(c, &in->base, air_val_ssa(c, r));
      return true;
   }
   if (!strcmp(op, "store")) {
      nir_def *v = air_get_ssa(c, in->operands[2]);
      return v && air_store_ptr(c, p, v, 0);
   }

   nir_atomic_op aop;
   if (!strcmp(op, "add") || !strcmp(op, "sub")) aop = nir_atomic_op_iadd;
   else if (!strcmp(op, "min")) aop = is_signed ? nir_atomic_op_imin : nir_atomic_op_umin;
   else if (!strcmp(op, "max")) aop = is_signed ? nir_atomic_op_imax : nir_atomic_op_umax;
   else if (!strcmp(op, "and")) aop = nir_atomic_op_iand;
   else if (!strcmp(op, "or")) aop = nir_atomic_op_ior;
   else if (!strcmp(op, "xor")) aop = nir_atomic_op_ixor;
   else if (!strcmp(op, "xchg")) aop = nir_atomic_op_xchg;
   else return air_error(c, "intrinsic: atomic %s", op);

   nir_def *v = air_get_ssa(c, in->operands[2]);
   if (!v)
      return false;
   if (!strcmp(op, "sub"))
      v = nir_ineg(&c->b, v);
   nir_def *r;
   if (shared) {
      r = nir_shared_atomic(&c->b, v->bit_size, off, v, .atomic_op = aop);
   } else if (p.class == AIR_PTR_SSBO) {
      r = nir_ssbo_atomic(&c->b, v->bit_size, nir_imm_int(&c->b, p.binding), off, v,
                          .atomic_op = aop);
   } else {
      return air_error(c, "intrinsic: an atomic on a pointer that is not a buffer");
   }
   if (in->base.type && in->base.type->kind != AIR_TYPE_VOID)
      air_set(c, &in->base, air_val_ssa(c, r));
   return true;
}

/* -- barriers ----------------------------------------------------------- */

static bool
barrier_op(struct air_ctx *c, const struct air_inst *in, mesa_scope scope)
{
   /* air.wg.barrier(i32 flags, i32 scope): the flags say which memory is
    * ordered. 2 is threadgroup memory, 1 device, 4 texture; the corpus only
    * ever passes 2 with scope 1 (the threadgroup). (The K40's) air.simdgroup.barrier
    * takes the same arguments and is the same barrier over the SIMD group
    * (Core Image's stdlib: simdgroup.barrier(2, 1)).
    */
   uint64_t flags = 2;
   if (in->num_operands > 1)
      air_const_uint(in->operands[1], &flags); /* left alone when not readable */

   nir_variable_mode modes = 0;
   if (flags & 1)
      modes |= nir_var_mem_ssbo | nir_var_mem_global;
   if (flags & 2)
      modes |= nir_var_mem_shared;
   if (flags & 4)
      modes |= nir_var_image;
   if (!modes)
      modes = nir_var_mem_shared;

   nir_barrier(&c->b, .execution_scope = scope,
               .memory_scope = scope, .memory_semantics = NIR_MEMORY_ACQ_REL,
               .memory_modes = modes);
   return true;
}

/* -- fragment flow control ---------------------------------------------- */

/* air.discard_fragment()
 *
 * NIR'S `demote` AND NOT NIR'S `terminate`, and that choice is the whole of
 * this function. The two differ in what the thread does afterwards: terminate
 * ends the invocation, so the lane stops contributing to its quad's
 * derivatives and performs no further memory writes, while demote turns it
 * into a HELPER invocation -- it keeps executing, its framebuffer and memory
 * writes are dropped, and it still supplies the neighbour values that a
 * derivative or an implicit-level-of-detail sample in the OTHER three lanes
 * of the quad needs.
 *
 * It is a real distinction in NIR and in every backend that has one: ir3
 * keeps the two apart in its own IR (ir3_compiler_nir.c emits ir3_DEMOTE
 * against ir3_KILL, and they carry different scheduling barriers), and
 * nir_to_tgsi sends them to TGSI's DEMOTE and KILL, which are separate
 * opcodes. ONE PLACE COLLAPSES THEM, AND IT IS WORTH KNOWING ABOUT: the a6xx
 * instruction encoder maps DEMOTE onto the hardware's KILL --
 * `} else if (instr->opc == OPC_DEMOTE) { return OPC_KILL; }` in
 * src/freedreno/isa/encode.c -- and the ISA description has no demote bitset
 * at all (ir3-cat0.xml carries `kill` and nothing beside it). So on this GPU,
 * with this Mesa, both come out as one instruction and the helper lanes Metal
 * promises are not delivered by the hardware path today. That is a gap to
 * name, not a reason to translate this as `terminate`: terminate would lose
 * the same lanes and would be wrong on a backend that does tell them apart.
 * What it costs is measurable only on the phone -- a shader that discards and
 * then takes a derivative -- and that is written as a job rather than assumed.
 *
 * ONE THING IS NOT A DIFFERENCE BETWEEN THE TWO, and saying so is the
 * correction of a sentence that used to stand here: stores. NIR's own
 * definition of demote (nir_intrinsics.py) is "Any stores to memory after
 * this instruction are suppressed and the fragment does not write outputs to
 * the framebuffer. Unlike discard, demote needs to ensure that derivatives
 * will still work for invocations that were not demoted." So demote drops the
 * lane's later writes as well -- it differs from terminate in the derivatives
 * and in the lane going on executing, not in the memory. Whether METAL drops
 * them is a third question, and nothing on this machine answers it: no header
 * on the device says, and a corpus cannot show it. If Metal keeps them, both
 * of NIR's intrinsics are wrong about it by the same amount.
 *
 * Nothing in a corpus COUNT can decide it -- both translate, both validate,
 * both compile -- so it is decided from two independent readings of what
 * Metal means, and both say the thread lives:
 *
 *  1. The shaders themselves. Resident Evil 4's `PS_DrawByTiles` calls
 *     air.discard_fragment at the ninth instruction of a 1 800-line function
 *     and then calls `air.simd_is_helper_thread()` EIGHT TIMES further down
 *     it. A terminated thread cannot be asked whether it is a helper thread;
 *     a demoted one answers yes, which is the only reading under which that
 *     shader means anything. 24 of the library's 1 288 discard-calling modules
 *     call that function.
 *  2. Apple's own declaration of it. `llvm-dis` of that module reads
 *     `declare void @air.discard_fragment() local_unnamed_addr #8` with
 *     `attributes #8 = { nounwind }` -- and NOT `noreturn`. LLVM is entitled
 *     to delete everything after a call it is told does not return, and
 *     Apple's compiler kept the rest of the function; the call is followed by
 *     `br` and not `unreachable` in 73 of 85 call sites sampled. A discard
 *     that killed the thread would be a noreturn call.
 *
 * And the cost of getting it wrong is not hypothetical here: of 85 sampled
 * call sites, 45 are followed in the same function by an air.sample_* with an
 * implicit level of detail and 6 by air.dfdx, both of which read the other
 * lanes of the quad. Under `terminate` those neighbours would read a dead
 * lane.
 *
 * uses_discard is set by hand because nir_shader_gather_info does not run on
 * this path (ir3 calls it only for a binning variant), exactly as the
 * framebuffer-fetch flags are set in air_to_nir.c. It is not bookkeeping: it
 * is what nir_to_tgsi_info turns into `uses_kill`, which is what a Gallium
 * driver reads before it allows an early depth test, and what freedreno reads
 * before it writes LRZ. A discarding shader whose interface says it discards
 * nothing gets its depth written for pixels it threw away.
 */
static bool
discard_op(struct air_ctx *c, const struct air_inst *in)
{
   if (c->nir->info.stage != MESA_SHADER_FRAGMENT)
      return air_error(c, "intrinsic: air.discard_fragment in a %s shader",
                       gl_shader_stage_name(c->nir->info.stage));
   nir_demote(&c->b);
   c->nir->info.fs.uses_discard = true;
   return true;
}

/* -- SIMD groups and quads ----------------------------------------------- */

/* (W10 P3.2) the rest of Metal's SIMD-group and quad-group functions (metal_simdgroup and metal_quadgroup on the
 * device, GPUCompiler.framework's clang headers: the __metal_* builtin each one is), with the AIR names their builtins
 * become. Everything here is either exact on any width -- the quad functions, a quad being four consecutive lanes
 * on every machine -- or taken over this implementation's SIMD-group the way simd_shuffle is, or (the votes)
 * exact because the shader is held to one 64-lane wave. */

/* a 64-bit vote of every lane of the SIMD-group (simd_vote::vote_t is a ulong: __HAVE_SIMDGROUP_BALLOT_VOTE_ULONG__);
 * the shader is held to one wave of 64 so that the mask holds every lane (ir3-wavesize-require.patch) */
static nir_def *
ballot64(struct air_ctx *c, nir_def *cond)
{
   c->nir->info.subgroup_size = SUBGROUP_SIZE_REQUIRE_64;
   return nir_ballot(&c->b, 1, 64, cond);
}

/* the bits of the SIMD-group's lanes in a 64-bit vote: all 64 at 64 lanes (a shift by 0), the low W at W */
static nir_def *
lanes_mask64(struct air_ctx *c)
{
   return nir_ushr(&c->b, nir_imm_int64(&c->b, ~0ull),
                   nir_isub(&c->b, nir_imm_int(&c->b, 64), nir_load_subgroup_size(&c->b)));
}

/* this lane's place in its quad. In a fragment shader from the pixel, (x & 1) | (y & 1) << 1 -- the quad's own
 * layout, which ir3's quad swaps exchange along: the K40's Adreno 650 is an a6xx gen3 without getfiberid, and ir3
 * asserts (has_getfiberid) on a fragment shader's subgroup invocation (metal-check's debug ir3, CoreRE's
 * fsOverdrawDebug). The position is the system-value variable air_to_nir.c's [[position]] makes, for the same
 * reasons (its comment there). */
static nir_def *
quad_lane(struct air_ctx *c)
{
   nir_builder *b = &c->b;
   if (c->nir->info.stage != MESA_SHADER_FRAGMENT)
      return nir_iand_imm(b, nir_load_subgroup_invocation(b), 3);
   nir_variable *var = nir_find_variable_with_location(c->nir, nir_var_system_value, SYSTEM_VALUE_FRAG_COORD);
   if (!var) {
      var = nir_variable_create(c->nir, nir_var_system_value, glsl_vec4_type(), "position");
      var->data.location = SYSTEM_VALUE_FRAG_COORD;
      var->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
      c->nir->info.fs.origin_upper_left = true;
      c->nir->info.fs.pixel_center_integer = false;
      BITSET_SET(c->nir->info.system_values_read, SYSTEM_VALUE_FRAG_COORD);
      c->nir->info.inputs_read |= VARYING_BIT_POS;
   }
   nir_def *pos = nir_load_var(b, var);
   nir_def *x = nir_f2i32(b, nir_ffloor(b, nir_channel(b, pos, 0)));
   nir_def *y = nir_f2i32(b, nir_ffloor(b, nir_channel(b, pos, 1)));
   return nir_ior(b, nir_iand_imm(b, x, 1), nir_ishl_imm(b, nir_iand_imm(b, y, 1), 1));
}

/* the quad's 4-bit vote of COND (NULL: the lanes that are active). A compute lane's bit by its place, ORed over the
 * quad by a clustered reduce (an inactive lane adds nothing, which is what "active" means); in a fragment shader by
 * the quad's three swaps, a helper lane (a pixel the primitive does not cover, or one discarded) voting nothing */
static nir_def *
quad_vote(struct air_ctx *c, nir_def *cond)
{
   nir_builder *b = &c->b;
   nir_def *bit = nir_ishl(b, nir_imm_int(b, 1), quad_lane(c));
   if (c->nir->info.stage == MESA_SHADER_FRAGMENT)
      cond = cond ? nir_iand(b, cond, nir_inot(b, nir_is_helper_invocation(b, 1)))
                  : nir_inot(b, nir_is_helper_invocation(b, 1));
   if (cond)
      bit = nir_bcsel(b, cond, bit, nir_imm_int(b, 0));
   if (c->nir->info.stage != MESA_SHADER_FRAGMENT)
      return nir_reduce(b, bit, .reduction_op = nir_op_ior, .cluster_size = 4);
   return nir_ior(b, nir_ior(b, bit, nir_quad_swap_horizontal(b, bit)),
                  nir_ior(b, nir_quad_swap_vertical(b, bit), nir_quad_swap_diagonal(b, bit)));
}

/* simd_shuffle_and_fill_down / _up(data, filling_data, delta, modulo): the SIMD-group cut into vectors of MODULO
 * lanes (Metal: 2, 4, 8, 16 or 32 -- a power of two; the three-argument form passes the group's width); each lane
 * reads the lane DELTA above (below) it in its vector, and where that runs past the vector's end (start) it reads
 * FILLING_DATA of the lane as far into the vector's start (end) -- "the computed index minus (plus) the vector
 * width". Two shuffles of one source lane and a select by where it fell. */
static nir_def *
shuffle_and_fill(struct air_ctx *c, nir_def *data, nir_def *fill, nir_def *delta, nir_def *modulo, bool down)
{
   nir_builder *b = &c->b;
   nir_def *lane = nir_load_subgroup_invocation(b);
   nir_def *m1 = nir_iadd_imm(b, modulo, -1);
   nir_def *seg = nir_iand(b, lane, nir_inot(b, m1));
   nir_def *pos = nir_iand(b, lane, m1);
   nir_def *inside, *from;
   if (down) {
      nir_def *i = nir_iadd(b, pos, delta);
      inside = nir_ult(b, i, modulo);
      from = nir_iand(b, i, m1);
   } else {
      inside = nir_uge(b, pos, delta);
      from = nir_iand(b, nir_isub(b, pos, delta), m1);
   }
   nir_def *src = nir_ior(b, seg, from);
   return nir_bcsel(b, inside, nir_shuffle(b, data, src), nir_shuffle(b, fill, src));
}

/* quad_prefix_inclusive / _exclusive_{sum,product}: a scan over the four lanes of a quad (NIR has no clustered
 * scan) -- two steps of Hillis and Steele by quad shuffles, and the exclusive one the inclusive one moved up a lane
 * with the operation's identity in the quad's first */
static nir_def *
quad_scan(struct air_ctx *c, nir_def *x, nir_op op, bool inclusive)
{
   nir_builder *b = &c->b;
   nir_def *lane = nir_load_subgroup_invocation(b);
   nir_def *q = nir_iand_imm(b, lane, 3), *base = nir_iand_imm(b, lane, ~3u);
   nir_def *s = x;
   for (unsigned d = 1; d < 4; d *= 2) {
      nir_def *from = nir_shuffle(b, s, nir_ior(b, base, nir_iand_imm(b, nir_iadd_imm(b, q, -(int)d), 3)));
      s = nir_bcsel(b, nir_uge_imm(b, q, d), nir_build_alu2(b, op, s, from), s);
   }
   if (inclusive)
      return s;
   nir_def *prev = nir_shuffle(b, s, nir_ior(b, base, nir_iand_imm(b, nir_iadd_imm(b, q, -1), 3)));
   nir_const_value ids[NIR_MAX_VEC_COMPONENTS];
   for (unsigned k = 0; k < x->num_components; k++)
      ids[k] = nir_alu_binop_identity(op, x->bit_size);
   return nir_bcsel(b, nir_uge_imm(b, q, 1), prev, nir_build_imm(b, x->num_components, x->bit_size, ids));
}

/* the names simd_more_op takes (decided before an argument is read, as simd_op's own rule says) */
static const char *const simd_more_names[] = {
   "simd_shuffle_and_fill_down", "simd_shuffle_and_fill_up", "simd_shuffle_rotate_down", "simd_shuffle_rotate_up",
   "quad_shuffle_rotate_down", "quad_shuffle_rotate_up", "simd_ballot", "simd_active_threads_mask", "simd_vote_all",
   "simd_vote_any", "quad_active_threads_mask", "quad_ballot", "quad_vote_all", "quad_vote_any", "quad_all",
   "quad_any", "quad_is_first", "quad_broadcast_first", "quad_prefix_inclusive_sum", "quad_prefix_inclusive_product",
   "quad_prefix_exclusive_sum", "quad_prefix_exclusive_product",
};

static bool
simd_more_op(struct air_ctx *c, const struct air_inst *in, const struct air_name *n, nir_def *a0,
             bool *handled)
{
   const char *op = n->part[0];
   unsigned argc = in->num_operands - 1;
   nir_builder *b = &c->b;
   bool mine = false;
   for (unsigned i = 0; i < ARRAY_SIZE(simd_more_names) && !mine; i++)
      mine = !strcmp(op, simd_more_names[i]);
   if (!mine) {
      *handled = false;
      return true;
   }
   /* the ones that read lanes by number cannot be had in a fragment shader on the K40's Adreno 650 (a6xx gen3: no
    * getfiberid -- ir3 makes a fragment SIMD-group one lane and asserts on its subgroup invocation); the quad votes
    * are made of the quad swaps there (quad_vote) */
   if (c->nir->info.stage == MESA_SHADER_FRAGMENT &&
       (strstr(op, "shuffle") || !strncmp(op, "quad_prefix_", 12)))
      return air_error(c, "intrinsic: air.%s in a fragment shader, which reads lanes by a number the Adreno 650's "
                          "fragment waves do not give (ir3: no getfiberid on an a6xx gen3)", op);
   nir_def *a[4] = { a0 };
   for (unsigned i = 1; i < argc && i < 4; i++)
      if (!(a[i] = air_get_ssa(c, in->operands[1 + i])))
         return false;
   unsigned bits = in->base.type && in->base.type->kind != AIR_TYPE_VOID ? air_nir_bit_size(c, in->base.type) : 0;
   bool is_float = in->base.type && air_type_is_float(air_type_scalar(in->base.type));
   nir_def *r = NULL;

   /* (W10 P3.5) with SIMD32 grouping over the lane's cluster of K ("SIMD32 grouping" above): the fill and rotate shuffles
    * inside it (the plain fill's modulo the cluster's K), the votes the cluster's K bits in the low bits -- no kernel
    * held to one 64-lane wave for them -- and all() / any() of a vote over those bits */
   if (c->simd_clustered && !strncmp(op, "simd_", 5)) {
      unsigned k = c->simd_lanes;
      uint64_t full = k < 32 ? (1ull << k) - 1 : 0xffffffffull;
      if ((!strcmp(op, "simd_shuffle_and_fill_down") || !strcmp(op, "simd_shuffle_and_fill_up")) && argc >= 3)
         r = s32_fill(c, a[0], a[1], nir_u2u32(b, a[2]), argc >= 4 ? nir_u2u32(b, a[3]) : nir_imm_int(b, k),
                      !strcmp(op, "simd_shuffle_and_fill_down"));
      else if ((!strcmp(op, "simd_shuffle_rotate_down") || !strcmp(op, "simd_shuffle_rotate_up")) && argc >= 2)
         r = s32_rotate(c, a[0], nir_u2u32(b, a[1]), !strcmp(op, "simd_shuffle_rotate_down"));
      else if (!strcmp(op, "simd_ballot") && argc >= 1)
         r = nir_u2u64(b, s32_vote(c, a[0]->bit_size == 1 ? a[0] : nir_ine_imm(b, a[0], 0)));
      else if (!strcmp(op, "simd_active_threads_mask"))
         r = nir_u2u64(b, s32_vote(c, nir_imm_true(b)));
      else if ((!strcmp(op, "simd_vote_all") || !strcmp(op, "simd_vote_any")) && argc >= 1) {
         nir_def *v = nir_iand_imm(b, nir_u2u64(b, a[0]), full);
         r = !strcmp(op, "simd_vote_all") ? nir_ieq_imm(b, v, full) : nir_ine_imm(b, v, 0);
      }
      if (r) {
         if (bits > 1 && r->bit_size != bits && !is_float)
            r = nir_u2uN(b, r, bits);
         air_set(c, &in->base, air_val_ssa(c, r));
         return true;
      }
   }

   if ((!strcmp(op, "simd_shuffle_and_fill_down") || !strcmp(op, "simd_shuffle_and_fill_up")) && argc >= 3) {
      nir_def *modulo = argc >= 4 ? nir_u2u32(b, a[3]) : nir_load_subgroup_size(b);
      r = shuffle_and_fill(c, a[0], a[1], nir_u2u32(b, a[2]), modulo, !strcmp(op, "simd_shuffle_and_fill_down"));
   } else if ((!strcmp(op, "simd_shuffle_rotate_down") || !strcmp(op, "simd_shuffle_rotate_up")) && argc >= 2) {
      /* the lane DELTA above (below), around the group's end: (lane +- delta) mod the width (a power of two) */
      nir_def *lane = nir_load_subgroup_invocation(b), *d = nir_u2u32(b, a[1]);
      nir_def *from = !strcmp(op, "simd_shuffle_rotate_down") ? nir_iadd(b, lane, d) : nir_isub(b, lane, d);
      r = nir_shuffle(b, a[0], nir_iand(b, from, nir_iadd_imm(b, nir_load_subgroup_size(b), -1)));
   } else if ((!strcmp(op, "quad_shuffle_rotate_down") || !strcmp(op, "quad_shuffle_rotate_up")) && argc >= 2) {
      nir_def *lane = nir_load_subgroup_invocation(b), *d = nir_u2u32(b, a[1]);
      nir_def *q = nir_iand_imm(b, lane, 3);
      nir_def *from = !strcmp(op, "quad_shuffle_rotate_down") ? nir_iadd(b, q, d) : nir_isub(b, q, d);
      r = nir_shuffle(b, a[0], nir_ior(b, nir_iand_imm(b, lane, ~3u), nir_iand_imm(b, from, 3)));
   } else if (!strcmp(op, "simd_ballot") && argc >= 1) {
      r = ballot64(c, a[0]->bit_size == 1 ? a[0] : nir_ine_imm(b, a[0], 0));
   } else if (!strcmp(op, "simd_active_threads_mask")) {
      r = ballot64(c, nir_imm_true(b));
   } else if ((!strcmp(op, "simd_vote_all") || !strcmp(op, "simd_vote_any")) && argc >= 1) {
      /* simd_vote::all() / any(): every (some) bit of the group's lanes set -- "you can use all() with the return
       * value of simd_ballot(expr) to determine if all threads are active" */
      c->nir->info.subgroup_size = SUBGROUP_SIZE_REQUIRE_64;
      nir_def *full = lanes_mask64(c), *v = nir_iand(b, nir_u2u64(b, a[0]), full);
      r = !strcmp(op, "simd_vote_all") ? nir_ieq(b, v, full) : nir_ine_imm(b, v, 0);
   } else if (!strcmp(op, "quad_active_threads_mask")) {
      r = quad_vote(c, NULL);
   } else if (!strcmp(op, "quad_ballot") && argc >= 1) {
      r = quad_vote(c, a[0]->bit_size == 1 ? a[0] : nir_ine_imm(b, a[0], 0));
   } else if ((!strcmp(op, "quad_vote_all") || !strcmp(op, "quad_vote_any")) && argc >= 1) {
      nir_def *v = nir_iand_imm(b, nir_u2u32(b, a[0]), 0xf);
      r = !strcmp(op, "quad_vote_all") ? nir_ieq_imm(b, v, 0xf) : nir_ine_imm(b, v, 0);
   } else if ((!strcmp(op, "quad_all") || !strcmp(op, "quad_any")) && argc >= 1) {
      /* every (some) active lane of the quad: its vote of COND against (not) its active lanes */
      nir_def *v = quad_vote(c, a[0]->bit_size == 1 ? a[0] : nir_ine_imm(b, a[0], 0));
      r = !strcmp(op, "quad_all") ? nir_ieq(b, v, quad_vote(c, NULL)) : nir_ine_imm(b, v, 0);
   } else if (!strcmp(op, "quad_is_first")) {
      r = nir_ieq(b, quad_lane(c), nir_find_lsb(b, quad_vote(c, NULL)));
   } else if (!strcmp(op, "quad_broadcast_first") && argc >= 1) {
      nir_def *first = nir_find_lsb(b, quad_vote(c, NULL));
      if (c->nir->info.stage == MESA_SHADER_FRAGMENT) {
         /* the first active lane's value, by the swap that reaches it from here (its place xor this one's) */
         nir_def *d = nir_ixor(b, first, quad_lane(c));
         r = nir_bcsel(b, nir_ieq_imm(b, d, 0), a[0],
                       nir_bcsel(b, nir_ieq_imm(b, d, 1), nir_quad_swap_horizontal(b, a[0]),
                                 nir_bcsel(b, nir_ieq_imm(b, d, 2), nir_quad_swap_vertical(b, a[0]),
                                           nir_quad_swap_diagonal(b, a[0]))));
      } else {
         r = nir_shuffle(b, a[0], nir_ior(b, nir_iand_imm(b, nir_load_subgroup_invocation(b), ~3u), first));
      }
   } else if ((!strncmp(op, "quad_prefix_inclusive_", 22) || !strncmp(op, "quad_prefix_exclusive_", 22)) &&
              argc >= 1 && (!strcmp(op + 22, "sum") || !strcmp(op + 22, "product"))) {
      nir_op sop = !strcmp(op + 22, "sum") ? (is_float ? nir_op_fadd : nir_op_iadd)
                                           : (is_float ? nir_op_fmul : nir_op_imul);
      bool was_exact = b->exact;
      b->exact = false;
      r = quad_scan(c, a[0], sop, !strncmp(op, "quad_prefix_inclusive_", 22));
      b->exact = was_exact;
   } else {
      *handled = false;
      return true;
   }
   /* a vote or a mask is the call's integer width (quad_vote::vote_t is a ushort; simd_vote's a ulong) */
   if (bits > 1 && r->bit_size != bits && !is_float)
      r = nir_u2uN(b, r, bits);
   air_set(c, &in->base, air_val_ssa(c, r));
   return true;
}

/* air.simd_* and air.quad_*: Metal's cross-lane operations.
 *
 * THE SIMD-GROUP HERE IS THE IMPLEMENTATION'S, NOT A 32-LANE ONE, and that is
 * the only way these can be translated honestly. Metal does not fix the width
 * -- a shader asks for it with air.get_simd_width (this file answers with
 * nir_load_subgroup_size) and a host asks MTLComputePipelineState for
 * threadExecutionWidth -- and it is 32 on every Apple GPU, which is why a
 * shader compiled for one may have the number built into it. This hardware's
 * is 64 or 128: `threadsize_base` is 64 for the A635 this port targets and ir3
 * doubles it per variant in the compute and fragment stages
 * (ir3_shader_get_subgroup_size, IR3_SINGLE_OR_DOUBLE).
 *
 * So the width a translated shader is TOLD and the width its votes are taken
 * over are the same number, whatever that number is: a shader that reads
 * air.get_simd_width and works from it is right, and a shader with 32 written
 * into it is wrong -- as it would be on any Metal implementation whose
 * SIMD-group is not 32 wide. Each of these leaves a note saying so, because it
 * is a thing the hardware cannot do exactly rather than a thing this frontend
 * chose.
 *
 * One more thing decides whether that consistency holds, and it is a property
 * of the GPU and not of this file: ir3 declares a fragment or vertex
 * subgroup to be ONE LANE and lowers a vote to its own argument on a device
 * without `has_getfiberid` (ir3_nir.c: `options.subgroup_size = 1`,
 * `lower_vote_trivial`). The A635 has it -- it is an a6xx gen4, and
 * freedreno_devices.py sets the flag for gen4 and above -- so the votes here
 * are real in every stage, and air.get_simd_width answers with the real width
 * in the same stages. On an a6xx below gen4 both would read 1, which is still
 * self-consistent and still not Metal's 32.
 *
 * air.simd_ballot was the one that could not be translated at all: its result
 * is a 64-bit mask with one bit per lane, and a lane count this frontend could
 * not bound at 64 (a popcount of a truncated mask is a smaller number and not
 * a worse one). (W10 P3.2) It is translated now by holding the shader to ONE
 * 64-lane wave: simd_more_op's ballot64 sets SUBGROUP_SIZE_REQUIRE_64, which
 * tools/mesa/metal/ir3-wavesize-require.patch turns into ir3's IR3_SINGLE_ONLY
 * and air_metal.c into a threadExecutionWidth of 64 for that pipeline -- so
 * the mask holds every lane, exactly.
 *
 * The QUAD operations are a different matter and are exact: a quad is four
 * consecutive lanes on both machines -- it is what a fragment derivative is
 * computed over -- so a swap inside one has the same meaning whatever the
 * SIMD-group's width is, and nir_lower_subgroups leaves the quad intrinsics
 * alone for ir3 (no lower_quad, and lower_vote_trivial does not reach them).
 */
static bool
simd_op(struct air_ctx *c, const struct air_inst *in, const struct air_name *n,
        bool *handled)
{
   const char *op = n->part[0];

   /* THE NAME IS DECIDED BEFORE AN ARGUMENT IS TOUCHED, which is the same rule
    * math_op states above it and fc_defined_op exists for -- and getting it
    * wrong here cost 46 modules of the 456 for the length of one commit. This
    * function used to resolve its first argument before asking whether the
    * name was one of its own, and every texture operation passes a texture
    * HANDLE as that argument: air.sample_texture_2d came back "instruction: a
    * pointer where a number belongs", which reads like a broken module and
    * names no operation at all. The count was the only visible symptom and it
    * was briefly attributed to somebody else's commit.
    */
   if (strncmp(op, "simd_", 5) && strncmp(op, "quad_", 5) &&
       strcmp(op, "get_sample_position")) {
      *handled = false;
      return true;
   }
   *handled = true;

   /* (W10 P3.3) in a simd32 module (air_ctx.simd32: it uses simdgroup_matrix / simdgroup_async_copy) the SIMD-group
    * is a 32-lane cluster of ir3's wave; the simd_* functions here are taken over the whole wave and are not
    * clustered to 32 lanes yet -- refused by name rather than answered over the wrong lanes (the quad ones are
    * four lanes either way). None of the corpus's matrix kernels calls one. (W10 P3.5) With SIMD32 grouping they are
    * clustered (air_ctx.simd_clustered), there as in every kernel. */
   if (c->simd32 && !c->simd_clustered && !strncmp(op, "simd_", 5) && strcmp(op, "simd_is_helper_thread"))
      return air_error(c, "intrinsic: air.%s in a module on Metal's 32-lane SIMD-group (it uses simdgroup_matrix "
                          "or simdgroup_async_copy), which only SIMD32 grouping clusters to 32 lanes", op);
   if (!strncmp(op, "simd_", 5) && strcmp(op, "simd_is_helper_thread"))
      air_simd32_stage_note(c);

   if (!strcmp(op, "simd_is_helper_thread")) {
      /* Exact, and width-independent: a helper thread is one whose results
       * are discarded, which is a property of the thread and not of a group.
       * ir3 runs nir_lower_is_helper_invocation itself, and this is the other
       * half of the discard above -- a demoted lane must answer yes here.
       */
      if (c->nir->info.stage != MESA_SHADER_FRAGMENT)
         return air_error(c, "intrinsic: air.simd_is_helper_thread in a %s shader "
                             "(there are no helper threads outside the fragment "
                             "stage)", gl_shader_stage_name(c->nir->info.stage));
      air_set(c, &in->base, air_val_ssa(c, nir_is_helper_invocation(&c->b, 1)));
      return true;
   }

   nir_def *a0 = in->num_operands > 1 ? air_get_ssa(c, in->operands[1]) : NULL;
   if (in->num_operands > 1 && !a0)
      return false;

   /* (W10 P3.5) with SIMD32 grouping over the lane's cluster ("SIMD32 grouping" above): every active lane of it votes
    * true (none votes false), some lane does; its first active lane's value; a lane of it by number */
   if (c->simd_clustered && a0 && (!strcmp(op, "simd_all") || !strcmp(op, "simd_any") ||
                                   !strcmp(op, "simd_broadcast_first") ||
                                   (!strcmp(op, "simd_shuffle") && in->num_operands > 2))) {
      nir_def *r, *cond = a0 && a0->bit_size != 1 ? nir_ine_imm(&c->b, a0, 0) : a0;
      if (!strcmp(op, "simd_all")) {
         r = nir_ieq_imm(&c->b, s32_vote(c, nir_inot(&c->b, cond)), 0);
      } else if (!strcmp(op, "simd_any")) {
         r = nir_ine_imm(&c->b, s32_vote(c, cond), 0);
      } else if (!strcmp(op, "simd_broadcast_first")) {
         r = s32_broadcast_first(c, a0);
      } else {
         nir_def *lane = air_get_ssa(c, in->operands[2]);
         if (!lane)
            return false;
         r = nir_shuffle(&c->b, a0, nir_ior(&c->b, s32_first(c),
                                            nir_iand_imm(&c->b, nir_u2u32(&c->b, lane), c->simd_lanes - 1)));
      }
      air_set(c, &in->base, air_val_ssa(c, r));
      return true;
   }

   if (!strcmp(op, "simd_all") || !strcmp(op, "simd_any")) {
      bool all = !strcmp(op, "simd_all");
      air_note(c, "air.%s is taken over the SIMD group this implementation has, "
                  "which is not Metal's 32 lanes: ir3 runs 64 or 128 of them on this "
                  "hardware. air.get_simd_width answers with the same number, so a "
                  "shader that reads it is right and one with 32 built into it is not",
               n->part[0]);
      air_set(c, &in->base,
              air_val_ssa(c, all ? nir_vote_all(&c->b, 1, a0)
                                 : nir_vote_any(&c->b, 1, a0)));
      return true;
   }

   if (!strcmp(op, "simd_broadcast_first")) {
      air_note(c, "air.%s reads the first active lane of the SIMD group this "
                  "implementation has, which is not Metal's 32 lanes; the value is "
                  "the same one Metal would give wherever it is uniform across the "
                  "group, and another lane's where it is not", n->part[0]);
      air_set(c, &in->base, air_val_ssa(c, nir_read_first_invocation(&c->b, a0)));
      return true;
   }

   if (!strcmp(op, "simd_shuffle")) {
      nir_def *lane = air_get_ssa(c, in->operands[2]);
      if (!lane)
         return false;
      air_note(c, "air.%s takes its lane number in the SIMD group this "
                  "implementation has, which is not Metal's 32 lanes", n->part[0]);
      air_set(c, &in->base,
              air_val_ssa(c, nir_shuffle(&c->b, a0, nir_u2u32(&c->b, lane))));
      return true;
   }

   if (!strcmp(op, "quad_shuffle_xor")) {
      /* quad_shuffle_xor(data, mask) hands each lane the value of the lane
       * whose number is its own exclusive-ored with the mask. Within a quad
       * that is one of three fixed swaps, which is exactly the three NIR has:
       * 1 swaps the two columns, 2 the two rows, 3 the diagonal. A mask of 0
       * is the identity.
       *
       * A mask that is not a constant, or is 4 or more, is refused rather
       * than translated: the first would need a selection over the three
       * swaps, and the second leaves the quad, where Metal's own definition
       * stops. Every call in Resident Evil 4's three modules passes a
       * constant.
       */
      nir_def *mask = air_get_ssa(c, in->operands[2]);
      if (!mask)
         return false;
      if (!nir_src_is_const(nir_src_for_ssa(mask)))
         return air_error(c, "intrinsic: air.%s with a mask that is not a constant",
                          n->part[0]);
      uint64_t m = nir_src_as_uint(nir_src_for_ssa(mask));
      switch (m) {
      case 0: air_set(c, &in->base, air_val_ssa(c, a0)); return true;
      case 1: air_set(c, &in->base,
                      air_val_ssa(c, nir_quad_swap_horizontal(&c->b, a0)));
              return true;
      case 2: air_set(c, &in->base,
                      air_val_ssa(c, nir_quad_swap_vertical(&c->b, a0)));
              return true;
      case 3: air_set(c, &in->base,
                      air_val_ssa(c, nir_quad_swap_diagonal(&c->b, a0)));
              return true;
      default:
         return air_error(c, "intrinsic: air.%s with mask %u, which leaves the quad",
                          n->part[0], (unsigned)m);
      }
   }

   /* air.get_sample_position(index, 0): the position of one sample within the
    * pixel, which the hardware's sample pattern decides.
    *
    * REFUSED BY NAME, and the reason is half a pixel. NIR has the operation
    * and the Adreno has the instruction -- nir_load_sample_pos_from_id, which
    * ir3 emits as RGETPOS -- but that intrinsic's convention is an OFFSET
    * from the pixel's centre, in [-0.5, 0.5]: ir3's own lowering of
    * gl_SamplePosition adds (0.5, 0.5) to it and cites the dEQP case that
    * fixes the difference (ir3_nir_lower_load_barycentric_at_sample.c).
    * Metal's convention is not stated by anything on this machine -- not by
    * the metal_graphics header on the device, which only names the function
    * and its MSL section, and not by any string in the compiler libraries --
    * and the two readings differ by exactly half a pixel, which is the kind
    * of wrongness that looks like a slightly soft image rather than like a
    * bug. 4 of Resident Evil 4's 7 879 modules call it, and the way to settle
    * it is a measurement on the phone (draw one multisampled pixel, read the
    * positions back) rather than a choice made here.
    */
   if (!strcmp(op, "get_sample_position")) {
      /* (W10 P3.2) TRANSLATED NOW, in MTLSamplePosition's convention: the SDK's MTLTypes.h says of it "Identify a
       * sample within a pixel. Origin is top-left with a range [0,1) for both x and y" -- the API's own positions
       * (-getDefaultSamplePositions:count:, programmable sample positions) are given that way, and the shader's
       * function returns the same thing. NIR's load_sample_pos_from_id is ir3's RGETPOS, an offset from the centre
       * in [-0.5, 0.5] (ir3_nir_lower_load_barycentric_at_sample.c adds (0.5, 0.5) for gl_SamplePosition, which is
       * the same [0, 1) convention), so the half pixel is added here. The phone measures it: System Check's
       * metal.samplepos covers half a 4x pixel and compares the covered samples with the positions this returns. */
      if (c->nir->info.stage != MESA_SHADER_FRAGMENT)
         return air_error(c, "intrinsic: air.%s in a %s shader", n->part[0],
                          gl_shader_stage_name(c->nir->info.stage));
      nir_def *pos = nir_load_sample_pos_from_id(&c->b, 32, nir_u2u32(&c->b, a0));
      nir_def *r = nir_fadd_imm(&c->b, pos, 0.5);
      if (air_nir_bit_size(c, in->base.type) != 32)
         r = nir_f2fN(&c->b, r, air_nir_bit_size(c, in->base.type));
      air_set(c, &in->base, air_val_ssa(c, r));
      return true;
   }

   return simd_more_op(c, in, n, a0, handled);
}

/* -- llvm.* ------------------------------------------------------------- */

static bool
llvm_op(struct air_ctx *c, const struct air_inst *in, const char *name)
{
   if (!strncmp(name, "llvm.lifetime.", 14))
      return true; /* scope markers: nothing to emit */
   /* (the K40's, 11-17) a promise to the optimizer that its operand is true, which a translation need not keep:
    * dropping it computes the same values (VectorKit's modules, 4 of the iOS 16.5 image's refused for it) */
   if (!strcmp(name, "llvm.assume"))
      return true;
   if (!strncmp(name, "llvm.memcpy.", 12)) {
      /* a copy between two of our pointers, of a constant length */
      struct air_val *dst = air_get(c, in->operands[1]);
      struct air_val *src = air_get(c, in->operands[2]);
      if (!dst || !src)
         return false;
      if (dst->kind != AIR_VAL_PTR || src->kind != AIR_VAL_PTR)
         return air_error(c, "intrinsic: memcpy that is not between pointers");
      uint64_t bytes;
      if (!air_const_uint(in->operands[3], &bytes))
         return air_error(c, "intrinsic: memcpy of a run-time length");
      /* in 4-byte pieces, which is what every memcpy in the corpus is a
       * multiple of (they copy float vectors out of constant buffers)
       */
      /* (11-27, HAKIOS_AIR_PTR_SLOTS=1) a texture array copied into a local: its handles kept, not loaded */
      if (src->ptr.class == AIR_PTR_TEXTURE_TABLE)
         return air_keep_texture_handles(c, dst->ptr, src->ptr, bytes);
      if (bytes % 4)
         return air_error(c, "intrinsic: memcpy of %u bytes", (unsigned)bytes);
      for (uint64_t off = 0; off < bytes; off += 4) {
         struct air_ptr s = air_ptr_add(c, src->ptr, nir_imm_int(&c->b, off));
         struct air_ptr d = air_ptr_add(c, dst->ptr, nir_imm_int(&c->b, off));
         static const struct air_type u32 = { .kind = AIR_TYPE_INT, .bits = 32 };
         nir_def *v = air_load_ptr(c, s, &u32, 4);
         if (!v || !air_store_ptr(c, d, v, 4))
            return false;
      }
      return true;
   }
   if (!strncmp(name, "llvm.memset.", 12)) {
      struct air_val *dst = air_get(c, in->operands[1]);
      nir_def *byte = air_get_ssa(c, in->operands[2]);
      if (!dst || !byte)
         return false;
      if (dst->kind != AIR_VAL_PTR)
         return air_error(c, "intrinsic: memset of something that is not a pointer");
      uint64_t bytes;
      if (!air_const_uint(in->operands[3], &bytes) || bytes % 4)
         return air_error(c, "intrinsic: memset of a length that is not a multiple of 4");
      if (!nir_src_is_const(nir_src_for_ssa(byte)))
         return air_error(c, "intrinsic: memset of a run-time byte");
      uint32_t b = nir_src_as_uint(nir_src_for_ssa(byte)) & 0xff;
      uint32_t word = b | b << 8 | b << 16 | b << 24;
      for (uint64_t off = 0; off < bytes; off += 4) {
         struct air_ptr d = air_ptr_add(c, dst->ptr, nir_imm_int(&c->b, off));
         if (!air_store_ptr(c, d, nir_imm_int(&c->b, word), 4))
            return false;
      }
      return true;
   }
   /* llvm.fmuladd(a, b, c): a multiply-add that MAY be fused.
    *
    * Translated as a fused one -- nir_ffma, a single rounding -- and the
    * licence for that is the intrinsic's own definition rather than the
    * module's fast-math flag. LLVM's Language Reference says of llvm.fmuladd
    * that the expression "is equivalent to a * b + c, except that it is
    * unspecified whether rounding will be performed between the
    * multiplication and addition steps", and that a caller who needs the
    * fusion guaranteed must use llvm.fma instead. A producer that emitted
    * llvm.fmuladd rather than `fmul` + `fadd` therefore accepted both answers
    * when it chose the name, and the choice between them is the back end's.
    *
    * SO THE ABSENCE OF air.compile.fast_math_enable CHANGES NOTHING HERE, and
    * that is worth saying because the measurement invites the opposite
    * reading: 383 of a 394-module sample of Resident Evil 4 carry the flag, so
    * contraction is permitted under the stricter reading too -- but the eleven
    * that do not are not a different case for THIS intrinsic. A module that
    * wanted two roundings would carry two instructions.
    *
    * Which answer the Adreno gives is then ir3's: nir_ffma is one rounding,
    * and a backend that has no fused multiply-add would lower it. softpipe
    * does not have one -- TGSI's own specification lets MAD round the product
    * first and its interpreter does -- which is why tools/air/intrincheck.py
    * sets air.fma aside on softpipe and leaves it to the phone. The same
    * applies to every llvm.fmuladd this translates.
    */
   if (!strncmp(name, "llvm.fmuladd.", 13)) {
      nir_def *a = air_get_ssa(c, in->operands[1]);
      nir_def *b = air_get_ssa(c, in->operands[2]);
      nir_def *d = air_get_ssa(c, in->operands[3]);
      if (!a || !b || !d)
         return false;
      air_set(c, &in->base, air_val_ssa(c, nir_ffma(&c->b, a, b, d)));
      return true;
   }
   if (!strncmp(name, "llvm.fabs.", 10)) {
      nir_def *a = air_get_ssa(c, in->operands[1]);
      if (!a)
         return false;
      air_set(c, &in->base, air_val_ssa(c, nir_fabs(&c->b, a)));
      return true;
   }
   /* LLVM's minimum and maximum, which a later Metal compiler writes where an earlier wrote a compare
    * and a select (iOS 27.2's stroke_arc_instanced_vert_*: llvm.umax.i32(n, 1)); scalars and vectors alike */
   static const struct { const char *prefix; nir_op op; } minmax[] = {
      { "llvm.umax.", nir_op_umax }, { "llvm.umin.", nir_op_umin },
      { "llvm.smax.", nir_op_imax }, { "llvm.smin.", nir_op_imin },
      { "llvm.maxnum.", nir_op_fmax }, { "llvm.minnum.", nir_op_fmin },
   };
   for (unsigned i = 0; i < sizeof(minmax) / sizeof(minmax[0]); i++) {
      if (!strncmp(name, minmax[i].prefix, strlen(minmax[i].prefix))) {
         nir_def *a = air_get_ssa(c, in->operands[1]);
         nir_def *b = air_get_ssa(c, in->operands[2]);
         if (!a || !b)
            return false;
         air_set(c, &in->base, air_val_ssa(c, nir_build_alu2(&c->b, minmax[i].op, a, b)));
         return true;
      }
   }
   if (!strncmp(name, "llvm.abs.", 9)) {     /* (its second operand: whether INT_MIN is undefined) */
      nir_def *a = air_get_ssa(c, in->operands[1]);
      if (!a)
         return false;
      air_set(c, &in->base, air_val_ssa(c, nir_iabs(&c->b, a)));
      return true;
   }
   if (!strncmp(name, "llvm.bitreverse.", 16)) {
      nir_def *a = air_get_ssa(c, in->operands[1]);
      if (!a)
         return false;
      if (a->bit_size > 32)
         return air_error(c, "intrinsic: %s", name);
      nir_def *r = nir_bitfield_reverse(&c->b, nir_u2u32(&c->b, a));
      if (a->bit_size < 32)
         r = nir_u2uN(&c->b, nir_ushr_imm(&c->b, r, 32 - a->bit_size), a->bit_size);
      air_set(c, &in->base, air_val_ssa(c, r));
      return true;
   }
   /* llvm.usub.sat, llvm.uadd.sat: stop at nought and at all ones */
   if (!strncmp(name, "llvm.usub.sat.", 14) || !strncmp(name, "llvm.uadd.sat.", 14)) {
      nir_def *a = air_get_ssa(c, in->operands[1]);
      nir_def *b = air_get_ssa(c, in->operands[2]);
      if (!a || !b)
         return false;
      nir_def *r;
      if (name[6] == 's') {
         r = nir_isub(&c->b, a, nir_umin(&c->b, a, b));
      } else {
         r = nir_iadd(&c->b, a, nir_umin(&c->b, nir_inot(&c->b, a), b));
      }
      air_set(c, &in->base, air_val_ssa(c, r));
      return true;
   }
   /* llvm.fshl(a, b, n): the high half of a:b shifted left by n modulo the
    * width; llvm.fshr: the low half of it shifted right */
   if (!strncmp(name, "llvm.fshl.", 10) || !strncmp(name, "llvm.fshr.", 10)) {
      nir_def *a = air_get_ssa(c, in->operands[1]);
      nir_def *b = air_get_ssa(c, in->operands[2]);
      nir_def *s = air_get_ssa(c, in->operands[3]);
      if (!a || !b || !s)
         return false;
      if (a->bit_size != 32 && a->bit_size != 16)
         return air_error(c, "intrinsic: %s", name);
      bool left = name[8] == 'l';
      unsigned bits = a->bit_size;
      nir_def *n = nir_iand_imm(&c->b, nir_u2u32(&c->b, s), bits - 1);
      nir_def *m = nir_isub(&c->b, nir_imm_int(&c->b, bits), n);
      nir_def *r = left ? nir_ior(&c->b, nir_ishl(&c->b, a, n), nir_ushr(&c->b, b, m))
                        : nir_ior(&c->b, nir_ishl(&c->b, a, m), nir_ushr(&c->b, b, n));
      /* (NIR's shifts count modulo the width: by all of it is by none) */
      r = nir_bcsel(&c->b, nir_ieq_imm(&c->b, n, 0), left ? a : b, r);
      air_set(c, &in->base, air_val_ssa(c, r));
      return true;
   }
   if (!strcmp(name, "llvm.trap"))
      return air_error(c, "intrinsic: llvm.trap");
   return air_error(c, "intrinsic: %s", name);
}

/* -- textures ------------------------------------------------------------
 *
 * The largest family and the one with the long tail. Its vocabulary is
 * Apple's, read off AGXCompilerCore the same way the arithmetic was
 * (docs/air.md section 3.2): the names there end in an underscore --
 * air.sample_texture_, air.gather_compare_depth_, air.get_num_mip_levels_texture_
 * -- because the dimensionality is appended to them. That is why the earlier
 * survey counted "about 117 get_*_texture_* variants": it is some twenty
 * operations crossed with nine dimensionalities, not a hundred separate
 * things.
 *
 * The signatures are measured from the corpus, not guessed:
 *
 *   sample_<kind>_<dim> (tex, samp, [plane,] coord, [i32 array,]
 *                        [i1 has_offset, offset,]
 *                        i1 lod_is_level, float lod_or_bias, float min_lod,
 *                        i32 flags)                  -> { <4 x T>, i8 }
 *   sample_<kind>_<dim>_grad
 *                       (tex, samp, [plane,] coord, [i32 array,]
 *                        dPdx, dPdy, float min_lod,
 *                        [i1 has_offset, offset,] i32 flags)
 *   gather_<kind>_<dim> (tex, samp, coord, [i32 array,]
 *                        [i1 has_offset, offset,]
 *                        i32 component, i32 flags)   -> { <4 x T>, i8 }
 *   read_<kind>_<dim>   (tex, [plane,] coord, [i32 array,]
 *                        i32 lod_or_sample, i32 flags)
 *   write_<kind>_<dim>  (tex, coord, [i32 array,] value, i32 lod, i32 flags)
 *   get_<what>_<kind>_<dim> (tex[, i32 lod])         -> i32
 *
 * Three things in those brackets, and none of them is a guess. They are read
 * off Apple's own metal_stdlib on this device --
 * GPUCompiler.framework/.../include/metal/metal_texture, where every
 * `texture2d_array<T>::sample` and its fifty neighbours are one-line
 * forwarders to the builtin, so the header states the argument ORDER for all
 * nine dimensionalities and six operations -- and then confirmed against the
 * LLVM declaration in the modules that call them. The two agree everywhere:
 *
 *   AN ARRAY INDEX IS ITS OWN ARGUMENT, straight after the coordinate, in
 *   every one of sample, gather, read and write. It is not inside the
 *   coordinate vector, which is what this file used to require of it:
 *   air.sample_texture_2d_array takes a <2 x float> and an i32, and the
 *   refusal it used to earn said "with a 2-component coordinate, wanting 3".
 *
 *   THE GRADIENT FORM REORDERS WHAT FOLLOWS. dPdx, dPdy and the minimum level
 *   come before the offset pair, where the plain form has the offset pair
 *   first and the level last. A reader that assumed one order for both would
 *   take a gradient for an offset flag.
 *
 *   A CUBE HAS NO OFFSET PAIR AT ALL -- Metal defines no offset for cube
 *   sampling -- so air.sample_texture_cube goes from the coordinate straight
 *   to the level flag. Reading the 2d shape there is what made 621 modules
 *   stop at "argument 5 is not a constant": the float minimum level was being
 *   read as the i1 that says whether the next float is a level.
 *
 * The i1 before the level is read as "the float is a level, not a bias", so
 * (false, 0.0) is a plain sample -- which is what every one of the system
 * corpus's sample calls passes. Resident Evil 4 exercises both: 23 823
 * level-form calls against 5 961 bias-form.
 *
 * The second field of the returned struct is Metal's sparse-residency byte.
 * No module in the corpus reads it (every extractvalue of a texture result
 * takes field 0), so it is produced as zero rather than invented.
 */

struct air_tex_name {
   const char *op;        /* "sample", "gather", "read", "write", "get", "lod" */
   const char *query;     /* for "get": width, height, depth, array_size, ... */
   bool compare;          /* sample_compare / gather_compare */
   bool depth;            /* a depth texture rather than a colour one */
   enum glsl_sampler_dim dim;
   bool is_array, is_ms, is_buffer;
   bool grad;             /* the _grad form: explicit dPdx and dPdy */
   bool no_offset;        /* this dimensionality takes no offset argument */
};

static bool
eat(const char **s, const char *prefix)
{
   size_t n = strlen(prefix);
   if (strncmp(*s, prefix, n))
      return false;
   *s += n;
   return true;
}

/* air.<op>_<kind>_<dim> -> the pieces, or false when it is not a texture name */
static bool
parse_tex_name(const char *name, struct air_tex_name *t)
{
   memset(t, 0, sizeof(*t));
   const char *s = name;

   if (eat(&s, "sample_compare_")) {
      t->op = "sample";
      t->compare = true;
   } else if (eat(&s, "sample_")) {
      t->op = "sample";
   } else if (eat(&s, "gather_compare_")) {
      t->op = "gather";
      t->compare = true;
   } else if (eat(&s, "gather_")) {
      t->op = "gather";
   } else if (eat(&s, "read_")) {
      t->op = "read";
   } else if (eat(&s, "write_")) {
      t->op = "write";
   } else if (eat(&s, "calculate_clamped_lod_") || eat(&s, "calculate_unclamped_lod_")) {
      t->op = "lod";
   } else if (eat(&s, "get_")) {
      t->op = "get";
      static const char *queries[] = {
         "num_mip_levels_", "num_samples_", "array_size_", "width_", "height_", "depth_",
      };
      static const char *names[] = {
         "num_mip_levels", "num_samples", "array_size", "width", "height", "depth",
      };
      for (unsigned i = 0; i < ARRAY_SIZE(queries); i++) {
         if (eat(&s, queries[i])) {
            t->query = names[i];
            break;
         }
      }
      if (!t->query)
         return false;
   } else {
      return false;
   }

   if (eat(&s, "texture_buffer_1d")) {
      t->dim = GLSL_SAMPLER_DIM_BUF;
      t->is_buffer = true;
      return *s == 0;
   }
   if (eat(&s, "depth_"))
      t->depth = true;
   else if (!eat(&s, "texture_"))
      return false;

   /* The gradient form appends _grad to the DIMENSIONALITY and not to the
    * operation: Apple's builtin is __metal_sample_texture_2d_array_t_grad, so
    * the air.* name is air.sample_texture_2d_array_grad. Taking it off here
    * rather than giving the table nine more rows is what keeps one name for
    * one dimensionality -- and the exact comparison below is why 858 modules
    * used to stop at "a texture name this cannot take apart".
    */
   size_t len = strlen(s);
   if (len > 5 && !strcmp(s + len - 5, "_grad")) {
      t->grad = true;
      len -= 5;
   }

   /* the dimensionality, and whether it has an offset argument at all */
   static const struct {
      const char *suffix;
      enum glsl_sampler_dim dim;
      bool array, ms, no_offset;
   } dims[] = {
      { "cube_array", GLSL_SAMPLER_DIM_CUBE, true, false, true },
      { "2d_ms_array", GLSL_SAMPLER_DIM_MS, true, true, false },
      { "2d_array", GLSL_SAMPLER_DIM_2D, true, false, false },
      { "1d_array", GLSL_SAMPLER_DIM_1D, true, false, false },
      { "2d_ms", GLSL_SAMPLER_DIM_MS, false, true, false },
      { "cube", GLSL_SAMPLER_DIM_CUBE, false, false, true },
      { "1d", GLSL_SAMPLER_DIM_1D, false, false, false },
      { "2d", GLSL_SAMPLER_DIM_2D, false, false, false },
      { "3d", GLSL_SAMPLER_DIM_3D, false, false, false },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(dims); i++) {
      if (strlen(dims[i].suffix) == len && !strncmp(s, dims[i].suffix, len)) {
         t->dim = dims[i].dim;
         t->is_array = dims[i].array;
         t->is_ms = dims[i].ms;
         t->no_offset = dims[i].no_offset;
         return true;
      }
   }
   return false;
}

static unsigned
coord_components_of(const struct air_tex_name *t)
{
   unsigned n = t->dim == GLSL_SAMPLER_DIM_1D ? 1 :
                t->dim == GLSL_SAMPLER_DIM_3D ? 3 :
                t->dim == GLSL_SAMPLER_DIM_CUBE ? 3 :
                t->dim == GLSL_SAMPLER_DIM_BUF ? 1 : 2;
   return n + (t->is_array ? 1 : 0);
}

/* the result type of a texture operation, from the LLVM type it returns */
static nir_alu_type
tex_dest_type(struct air_ctx *c, const struct air_type *ret, const struct air_name *n)
{
   const struct air_type *t = ret;
   if (t->kind == AIR_TYPE_STRUCT && t->num_members)
      t = t->members[0];
   const struct air_type *scalar = air_type_scalar(t);
   unsigned bits = air_type_bit_size(scalar);
   if (air_type_is_float(scalar))
      return nir_type_float | bits;
   /* the signedness is in the name, not in the type: .s or .u */
   for (unsigned i = 1; i < n->num; i++) {
      if (!strcmp(n->part[i], "s"))
         return nir_type_int | bits;
      if (!strcmp(n->part[i], "u"))
         return nir_type_uint | bits;
   }
   return nir_type_uint | bits;
}

/* The pointer a texture or sampler argument carries. */
static bool
tex_handle(struct air_ctx *c, const struct air_inst *in, unsigned operand,
           enum air_ptr_class want, struct air_ptr *out)
{
   struct air_val *v = air_get(c, in->operands[operand]);
   if (!v)
      return false;
   if (v->kind != AIR_VAL_PTR || v->ptr.class != want)
      return air_error(c, "intrinsic: argument %u is not a %s", operand - 1,
                       want == AIR_PTR_TEXTURE ? "texture" : "sampler");
   *out = v->ptr;
   return true;
}

/* a constant i1/i32 argument, which these intrinsics use as flags */
static bool
tex_flag(struct air_ctx *c, const struct air_inst *in, unsigned operand, uint64_t *out)
{
   /* (the K40's, 11-18) a call with fewer arguments than its name implies is a refusal, not a read past them */
   if (operand >= in->num_operands)
      return air_error(c, "intrinsic: argument %u missing", operand - 1);
   if (!air_const_uint(in->operands[operand], out))
      return air_error(c, "intrinsic: argument %u is not a constant", operand - 1);
   return true;
}

/* the { value, residency } struct these return */
static void
set_tex_result(struct air_ctx *c, const struct air_inst *in, nir_def *value)
{
   const struct air_type *ret = in->base.type;
   if (ret->kind != AIR_TYPE_STRUCT) {
      air_set(c, &in->base, air_val_ssa(c, value));
      return;
    }
   struct air_val *agg = rzalloc(c->mem_ctx, struct air_val);
   agg->kind = AIR_VAL_AGG;
   agg->num_elems = ret->num_members;
   agg->elems = rzalloc_array(c->mem_ctx, struct air_val *, MAX2(ret->num_members, 1));
   agg->elems[0] = air_val_ssa(c, value);
   for (unsigned i = 1; i < ret->num_members; i++) {
      /* the sparse-residency byte: nothing in the corpus reads it */
      unsigned bits = air_nir_bit_size(c, ret->members[i]);
      agg->elems[i] = air_val_ssa(c, nir_imm_intN_t(&c->b, 0, bits));
   }
   air_set(c, &in->base, agg);
}


/* A query: a size, a level count or a sample count, of a texture or an image. */
static nir_def *
query_texture(struct air_ctx *c, const struct air_ptr *tex, const struct air_tex_name *t,
              nir_texop op, nir_def *lod, unsigned comps)
{
   if (tex->is_image) {
      if (tex->offset)
         return air_error(c, "intrinsic: the size of an image chosen at run time"), NULL;
      nir_def *index = nir_imm_int(&c->b, tex->binding);
      switch (op) {
      case nir_texop_txs: {
         /* an image size has as many components as the image has dimensions;
          * the caller passes 0 for "as many as there are"
          */
         unsigned n = comps ? comps :
            (t->dim == GLSL_SAMPLER_DIM_1D || t->dim == GLSL_SAMPLER_DIM_BUF ? 1 :
             t->dim == GLSL_SAMPLER_DIM_3D ? 3 : 2) + (t->is_array ? 1 : 0);
         return nir_image_size(&c->b, n, 32, index, lod ? lod : nir_imm_int(&c->b, 0),
                               .image_dim = t->dim, .image_array = t->is_array);
      }
      case nir_texop_query_levels:
         return nir_image_levels(&c->b, 32, index, .image_dim = t->dim,
                                 .image_array = t->is_array);
      default:
         return nir_image_samples(&c->b, 32, index, .image_dim = t->dim,
                                  .image_array = t->is_array);
      }
   }

   nir_tex_instr *q = nir_tex_instr_create(c->nir, (lod ? 1 : 0) + (tex->offset ? 1 : 0));
   q->op = op;
   q->sampler_dim = t->dim;
   q->is_array = t->is_array;
   q->dest_type = nir_type_int32;
   q->texture_index = tex->binding;
   q->sampler_index = 0;
   if (lod)
      q->src[0] = (nir_tex_src){ .src_type = nir_tex_src_lod, .src = nir_src_for_ssa(lod) };
   /* (11-27) a texture array's element chosen at run time: the index past texture_index */
   if (tex->offset)
      q->src[lod ? 1 : 0] = (nir_tex_src){ .src_type = nir_tex_src_texture_offset,
                                           .src = nir_src_for_ssa(tex->offset) };
   /* NIR fixes the size of a query's result itself -- txs is two components
    * for a 2D texture whatever the caller asks one of them for -- so it is
    * asked here and the component picked afterwards.
    */
   if (comps == 0)
      comps = nir_tex_instr_dest_size(q);
   nir_def_init(&q->instr, &q->def, comps, 32);
   nir_builder_instr_insert(&c->b, &q->instr);
   return &q->def;
}

/* is every component of this value a constant zero? */
static bool
all_zero(nir_def *def)
{
   if (!nir_src_is_const(nir_src_for_ssa(def)))
      return false;
   for (unsigned i = 0; i < def->num_components; i++)
      if (nir_src_comp_as_int(nir_src_for_ssa(def), i) != 0)
         return false;
   return true;
}

/* The coordinate, with the array index that follows it folded into it.
 *
 * NIR wants one coordinate with the layer as its last component; AIR passes
 * the two separately (see the signatures above). Which way the layer is
 * converted follows the coordinate's own type, which is also the only place
 * the answer can come from: a sample's coordinate is floating point and NIR's
 * array layer is then a float like the rest of it, while a read's is an
 * integer and the layer stays one.
 *
 * The float conversion is exact and not a rounding to be worried about. Metal
 * hands over an integer layer; u2f of an integer below 2^24 is exact in a
 * float, and 2^24 layers is 16 million slices of a texture array whose limit
 * on this hardware is 2 048. What a backend does with a *fractional* layer --
 * Vulkan says round to even, GLSL says nearest -- therefore never arises
 * here, because the value handed to it is always a whole number.
 *
 * An integer coordinate is widened to 32 bits first so that the layer, which
 * arrives as i32, does not have to be narrowed to meet it: air.read_texture_2d
 * has a 16-bit coordinate variant and the layer in those signatures is 32-bit
 * all the same.
 */
static nir_def *
tex_coord_and_layer(struct air_ctx *c, const struct air_inst *in,
                    const struct air_tex_name *t, const struct air_name *n,
                    unsigned *arg, unsigned ncoord)
{
   if (in->num_operands <= *arg) {
      air_error(c, "intrinsic: air.%s without a coordinate", n->part[0]);
      return NULL;
   }
   const struct air_value *cv = in->operands[*arg];
   nir_def *coord = air_get_ssa(c, cv);
   if (!coord)
      return NULL;
   (*arg)++;
   bool is_float = air_type_is_float(air_type_scalar(cv->type));
   if (!is_float)
      coord = nir_u2u32(&c->b, coord);

   if (t->is_array) {
      if (in->num_operands <= *arg) {
         air_error(c, "intrinsic: air.%s without the array index its signature has",
                   n->part[0]);
         return NULL;
      }
      nir_def *layer = air_get_ssa(c, in->operands[(*arg)++]);
      if (!layer)
         return NULL;
      if (layer->num_components != 1) {
         air_error(c, "intrinsic: air.%s with a %u-component array index",
                   n->part[0], layer->num_components);
         return NULL;
      }
      layer = is_float ? nir_u2fN(&c->b, layer, coord->bit_size)
                       : nir_u2u32(&c->b, layer);

      nir_def *comps[4];
      unsigned nc = MIN2(coord->num_components, 3);
      for (unsigned i = 0; i < nc; i++)
         comps[i] = nir_channel(&c->b, coord, i);
      comps[nc] = layer;
      coord = nir_vec(&c->b, comps, nc + 1);
   }

   /* (the K40's, 11-17) a cube texture's write takes the texel's 2-D coordinate and its FACE as an argument of its
    * own (texturecube::write(color, uint2 coord, uint face, uint lod)), as an array index is above; NIR's cube image
    * coordinate is (x, y, face). iOS 16.5's image: 14 modules (ARKitCore, SceneKit, VFX...). The read of one is left
    * refused: a fetch from a cube TEXTURE (not an image) is nothing GLSL or Vulkan has, and ir3 is not known to take it. */
   /* (11-18) and a read of one bound as a read-only image (air_to_nir.c: a texturecube<T, access::read> argument),
    * at the same (x, y, face); texture_op refuses a cube read through a sampler view before this */
   if (t->dim == GLSL_SAMPLER_DIM_CUBE && !t->is_array && !is_float && coord->num_components == 2 && ncoord == 3 &&
       (!strcmp(t->op, "write") || !strcmp(t->op, "read"))) {
      if (in->num_operands <= *arg) {
         air_error(c, "intrinsic: air.%s without the face its signature has", n->part[0]);
         return NULL;
      }
      nir_def *face = air_get_ssa(c, in->operands[(*arg)++]);
      if (!face)
         return NULL;
      if (face->num_components != 1) {
         air_error(c, "intrinsic: air.%s with a %u-component face", n->part[0], face->num_components);
         return NULL;
      }
      coord = nir_vec3(&c->b, nir_channel(&c->b, coord, 0), nir_channel(&c->b, coord, 1), nir_u2u32(&c->b, face));
   }

   if (coord->num_components != ncoord) {
      air_error(c, "intrinsic: air.%s with a %u-component coordinate, wanting %u",
                n->part[0], coord->num_components, ncoord);
      return NULL;
   }
   return coord;
}

static bool
texture_op(struct air_ctx *c, const struct air_inst *in, const struct air_name *n)
{
   struct air_tex_name t;

   /* (the K40's) air.is_null_texture_2d(texture) and kin: whether the argument has a texture
    * bound. Answered "no, it is not null", because that is the one answer the library makes
    * safe -- it refuses, by name, every dispatch and draw whose shader reads a slot nothing is
    * bound to -- so a kernel given its texture works and one given none is refused rather than
    * reading nothing. Core Image's depth-aware applyCoefficients* kernels ask it (6 modules of
    * its default.metallib); refused, the whole pipeline was.
    */
   /* (12-06, W8) ... except of Metal's null texture itself (air.get_null_texture_* below), which is null: the value is
    * looked up as it stands, without translating anything, so no module that asked before is answered otherwise */
   if (!strncmp(n->part[0], "is_null_", 8)) {
      struct hash_entry *e = in->num_operands > 1 ? _mesa_hash_table_search(c->values, in->operands[1]) : NULL;
      const struct air_val *tv = e ? e->data : NULL;
      bool null = tv && tv->kind == AIR_VAL_PTR && tv->ptr.class == AIR_PTR_TEXTURE &&
                  tv->ptr.binding == AIR_NULL_BINDING;
      air_set(c, &in->base, air_val_ssa(c, nir_imm_bool(&c->b, null)));
      return true;
   }
   /* (12-06, W8; from oosexgang/hakios-xnu-kernel common 5dc6b008: "Merge remote-tracking branch 'origin/main' into
    * renoir", the first-generation frontend's null texture, and 3043b50b: "air: a read of the null texture has the
    * result's own width") Metal's null texture: what a shader puts where a texture its function constants leave out
    * would be -- VideoToolbox's VTMTSComputeComposite and VTMTSFragmentToR_RG* sample and read it in code those
    * constants rule out. A texture with no binding (AIR_NULL_BINDING): it is no resource, a read or a sample of it is
    * zero, a query zero, a write goes nowhere (below). Refused before ("a texture name this cannot take apart"): nothing
    * that translated then changes. */
   if (!strncmp(n->part[0], "get_null_texture", 16)) {
      air_set(c, &in->base, air_val_ptr(c, (struct air_ptr){ .class = AIR_PTR_TEXTURE,
                                                             .binding = AIR_NULL_BINDING }));
      return true;
   }
   if (!parse_tex_name(n->part[0], &t))
      return air_error(c, "intrinsic: air.%s (a texture name this cannot take apart)",
                       n->part[0]);
   if (t.is_buffer)
      return air_error(c, "intrinsic: air.%s (texture buffers, not yet)", n->part[0]);
   /* A comparison belongs to a depth texture and to a sample: Apple's header declares
    * sample_compare and gather_compare on depth2d and depth2d_array and on nothing
    * else, so a name claiming either of the other two shapes is a misparse and not a
    * gap. Said by name rather than translated into a plausible instruction.
    */
   if (t.compare && !t.depth)
      return air_error(c, "intrinsic: air.%s (a comparison of a colour texture, which "
                          "Metal declares on depth textures only)", n->part[0]);
   if (t.compare && !strcmp(t.op, "gather"))
      return air_error(c, "intrinsic: air.%s (gather_compare: four comparisons in one "
                          "instruction, which nothing measured here attests -- no module "
                          "of the 456 and none of Resident Evil 4's 7 879 calls one -- so "
                          "there is nothing to check an answer against)", n->part[0]);
   /* Only a sample has a gradient form -- Apple's header has
    * __metal_sample_*_t_grad and no gather, read or write counterpart -- and a
    * name that claimed one would be read by the sample branch's rules below,
    * which is the kind of silent misparse this file refuses instead.
    */
   if (t.grad && strcmp(t.op, "sample"))
      return air_error(c, "intrinsic: air.%s (a gradient form of %s, which Metal has no "
                          "signature for)", n->part[0], t.op);

   struct air_ptr tex;
   if (!tex_handle(c, in, 1, AIR_PTR_TEXTURE, &tex))
      return false;
   if (tex.binding == AIR_NULL_BINDING) {
      /* (12-06, W8: 5dc6b008 and 3043b50b, above) Metal's null texture: every read and sample of it is zero, with as
       * many components as the result has (a depth texture's sample or compare is one), a query is zero, a write goes
       * nowhere */
      if (!strcmp(t.op, "write"))
         return true;
      unsigned zbits = nir_alu_type_get_type_size(tex_dest_type(c, in->base.type, n));
      if (!strcmp(t.op, "get")) {
         air_set(c, &in->base, air_val_ssa(c, nir_imm_intN_t(&c->b, 0, zbits)));
         return true;
      }
      const struct air_type *rt = in->base.type;
      const struct air_type *vt = rt->kind == AIR_TYPE_STRUCT && rt->num_members ? rt->members[0] : rt;
      set_tex_result(c, in, nir_imm_zero(&c->b, MAX2(air_nir_components(vt), 1), zbits));
      return true;
   }

   unsigned arg = 2;   /* operands[0] is the callee, [1] the texture */
   struct air_ptr samp = { 0 };
   bool have_sampler = !strcmp(t.op, "sample") || !strcmp(t.op, "gather") ||
                       !strcmp(t.op, "lod");
   if (have_sampler) {
      if (!tex_handle(c, in, arg, AIR_PTR_SAMPLER, &samp))
         return false;
      arg++;
   }

   /* A depth texture takes a plane or aspect selector before the coordinate,
    * and every call in the corpus passes 1. What else it can be is not known
    * from the data, so anything else is refused rather than assumed.
    */
   /* (the K40's, 11-18) except a depth texture's level or sample count, which takes no selector at all:
    * air.get_num_mip_levels_depth_2d(texture) -- SceneKit's quad_display_depth2D and quad_display_depth_cube, where
    * reading one read past the call's two operands and crashed the translator (signal 11 in the corpus report: on the
    * phone, the app making the pipeline) */
   bool depth_count = t.depth && !strcmp(t.op, "get") &&
                      (!strcmp(t.query, "num_mip_levels") || !strcmp(t.query, "num_samples"));
   if (t.depth && !depth_count) {
      uint64_t plane;
      if (!tex_flag(c, in, arg, &plane))
         return false;
      /* (the K40's, 11-17) except for a size: a depth texture's width and height are its own whichever aspect is
       * named (iOS 16.5's image: get_width / get_height_depth_2d with aspect 0, 3 modules) */
      if (plane != 1 && strcmp(t.op, "get"))
         return air_error(c, "intrinsic: air.%s with aspect %u (only 1 is understood)",
                          n->part[0], (unsigned)plane);
      arg++;
   }

   unsigned ncoord = coord_components_of(&t);
   nir_alu_type dest_type = tex_dest_type(c, in->base.type, n);
   unsigned dest_bits = nir_alu_type_get_type_size(dest_type);

   if (!strcmp(t.op, "get")) {
      /* the queries: a size, a level count or a sample count */
      nir_def *res;
      if (!strcmp(t.query, "num_samples")) {
         res = query_texture(c, &tex, &t, nir_texop_texture_samples, NULL, 1);
      } else if (!strcmp(t.query, "num_mip_levels")) {
         res = query_texture(c, &tex, &t, nir_texop_query_levels, NULL, 1);
      } else {
         nir_def *lod = nir_imm_int(&c->b, 0);
         if (in->num_operands > arg) {
            nir_def *given = air_get_ssa(c, in->operands[arg]);
            if (!given)
               return false;
            lod = nir_u2u32(&c->b, given);
         }
         nir_def *size = query_texture(c, &tex, &t, nir_texop_txs, lod, 0);
         unsigned comp = !strcmp(t.query, "width") ? 0 :
                         !strcmp(t.query, "height") ? 1 :
                         !strcmp(t.query, "depth") ? 2 : size->num_components - 1;
         if (!strcmp(t.query, "array_size") && !t.is_array)
            return air_error(c, "intrinsic: air.%s on a texture that is not an array",
                             n->part[0]);
         if (comp >= size->num_components)
            return air_error(c, "intrinsic: air.%s asks for component %u of %u",
                             n->part[0], comp, size->num_components);
         res = nir_channel(&c->b, size, comp);
      }
      air_set(c, &in->base, air_val_ssa(c, nir_u2uN(&c->b, res, dest_bits)));
      return true;
   }

   if (!strcmp(t.op, "write")) {
      nir_def *coord = tex_coord_and_layer(c, in, &t, n, &arg, ncoord);
      if (!coord)
         return false;
      const struct air_value *stored = in->operands[arg];
      nir_def *value = air_get_ssa(c, in->operands[arg++]);
      if (!value)
         return false;
      uint64_t lod;
      if (!tex_flag(c, in, arg, &lod))
         return false;
      if (lod != 0)
         return air_error(c, "intrinsic: air.%s to mip level %u (only 0 is handled)",
                          n->part[0], (unsigned)lod);
      if (!tex.is_image)
         return air_error(c, "intrinsic: air.%s to a texture the interface says is not "
                             "written", n->part[0]);
      /* The store's type is the VALUE's, not the void the call returns (which made every
       * store a uint one). The Adreno converts a typed store from the instruction's type
       * into the image's format, so a uint store is raw bits: (the K40, 2026-11-09)
       * BlitKernel_Unorm's halves landed in an RGBA8Unorm texture as their low bytes,
       * 0x3105 -> 5 where 40 was meant, while RGBA16Float came out right by the accident
       * of raw halves being halves. A float or half value is a float store now, and the
       * hardware does the conversion Metal promises; an integer one keeps the name's
       * signedness. Halves are widened first: a 32-bit float typed store is the one GL's
       * imageStore makes, the path freedreno's own tests walk.
       */
      bool is_float = air_type_is_float(air_type_scalar(stored->type));
      if (is_float && value->bit_size == 16)
         value = nir_f2f32(&c->b, value);
      nir_alu_type src_type = is_float ? nir_type_float : nir_alu_type_get_base_type(dest_type);
      if (tex.offset)   /* (11-27) */
         return air_error(c, "intrinsic: an image chosen at run time");
      nir_image_store(&c->b, nir_imm_int(&c->b, tex.binding),
                      nir_pad_vector(&c->b, nir_u2u32(&c->b, coord), 4),
                      nir_imm_int(&c->b, 0), nir_pad_vector(&c->b, value, 4),
                      nir_imm_int(&c->b, 0),
                      .image_dim = t.dim, .image_array = t.is_array,
                      .src_type = src_type | value->bit_size);
      return true;
   }

   /* (the K40's, 11-18) a cube's texels are read through a read-only image (air_to_nir.c) and through nothing else:
    * NIR has no texel fetch of a cube sampler */
   if (!strcmp(t.op, "read") && t.dim == GLSL_SAMPLER_DIM_CUBE && !tex.is_image)
      return air_error(c, "intrinsic: air.%s from a cube texture bound for sampling (a cube is read as a read-only "
                          "image only: a texturecube<T, access::read> argument)", n->part[0]);

   /* a level query names no layer: every one has the same levels */
   if (!strcmp(t.op, "lod")) {
      ncoord -= t.is_array;
      t.is_array = false;
   }

   /* sample, gather, read: a texture instruction, or an image load */
   nir_def *coord = tex_coord_and_layer(c, in, &t, n, &arg, ncoord);
   if (!coord)
      return false;

   if (!strcmp(t.op, "read") && tex.is_image) {
      uint64_t extra;
      if (!tex_flag(c, in, arg, &extra))
         return false;
      /* (the K40's, 11-18) an image binds one level, as for the write above: a read of another one would read
       * level 0 without a word */
      if (!t.is_ms && extra != 0)
         return air_error(c, "intrinsic: air.%s of mip level %u through an image (only 0 is handled)",
                          n->part[0], (unsigned)extra);
      if (tex.offset)   /* (11-27) */
         return air_error(c, "intrinsic: an image chosen at run time");
      nir_def *res = nir_image_load(&c->b, 4, dest_bits, nir_imm_int(&c->b, tex.binding),
                                    nir_pad_vector(&c->b, nir_u2u32(&c->b, coord), 4),
                                    nir_imm_int(&c->b, t.is_ms ? extra : 0),
                                    nir_imm_int(&c->b, t.is_ms ? 0 : extra),
                                    .image_dim = t.dim, .image_array = t.is_array,
                                    .dest_type = dest_type);
      set_tex_result(c, in, res);
      return true;
   }

   /* The value a depth texel is compared against, which Metal passes straight after
    * the coordinate AND AFTER THE ARRAY INDEX -- __metal_sample_compare_depth_2d_t
    * takes (tex, samp, coord, compare_value, ...) and the _2d_array form takes (tex,
    * samp, coord, array, compare_value, ...), so the layer comes first in exactly the
    * place tex_coord_and_layer has already consumed it. Read here and not in the
    * branches below because it is before the offset pair in the plain form and before
    * the gradients in the _grad one: one position, not two.
    *
    * At the AIR level there is also the aspect selector the depth branch above ate, as
    * there is in air.sample_depth_2d -- Apple's header has no such argument and the
    * declaration in texturedFragment2DDepth does:
    *   { float, i8 } air.sample_depth_2d.f32(ptr as(1), ptr as(2), i32, <2 x float>,
    *                                         i1, <2 x i32>, i1, float, float, i32)
    * which is where the `i32` between the sampler and the coordinate comes from, and
    * the only reason the compare form's shape could be read off the header at all.
    */
   nir_def *compare = NULL;
   if (t.compare) {
      if (in->num_operands <= arg)
         return air_error(c, "intrinsic: air.%s without the value its signature compares "
                             "against", n->part[0]);
      if (!(compare = air_get_ssa(c, in->operands[arg++])))
         return false;
      if (compare->num_components != 1)
         return air_error(c, "intrinsic: air.%s compares against %u components, and a "
                             "depth comparison takes one", n->part[0],
                          compare->num_components);
      /* The texel and the value compared with it go into one register tuple on the
       * Adreno -- ir3 puts the comparison straight after the coordinates in src0 --
       * so a 16-bit comparison value beside 32-bit coordinates is a half register in a
       * full tuple. Metal's own signature is `float`, so this never fires on anything
       * Apple's compiler emits; it is here so that if something does, it is widened
       * and not mixed.
       */
      if (compare->bit_size != coord->bit_size)
         compare = nir_f2fN(&c->b, compare, coord->bit_size);
   }

   /* Seven and not six: a compare sample in the gradient form carries a coordinate, a
    * comparison value, an offset, two derivatives and a minimum level at once, which is
    * exactly six, and the next source anyone adds should not be the one that overflows
    * this silently.
    */
   nir_tex_src srcs[8];   /* (11-27: one more, a texture array's run-time index) */
   unsigned nsrc = 0;
   srcs[nsrc++] = (nir_tex_src){ .src_type = nir_tex_src_coord,
                                 .src = nir_src_for_ssa(coord) };
   if (compare)
      srcs[nsrc++] = (nir_tex_src){ .src_type = nir_tex_src_comparator,
                                    .src = nir_src_for_ssa(compare) };

   nir_texop op;
   if (!strcmp(t.op, "sample")) {
      /* The offset pair, for the dimensionalities that have one. A cube does
       * not, and reading one there consumed the level flag and the level and
       * left the minimum level to be read as the flags word -- which is the
       * refusal 621 of Resident Evil 4's modules used to earn, "argument 5 is
       * not a constant", from a float that indeed is not an integer constant.
       *
       * In the gradient form this pair comes AFTER the gradients, so the
       * reading is a small state machine over the signature rather than one
       * fixed order: see the table at the head of this section.
       */
      uint64_t has_offset = 0, is_level = 0;
      nir_def *offset = NULL, *ddx = NULL, *ddy = NULL, *min_lod = NULL, *level = NULL;

      if (t.grad) {
         ddx = air_get_ssa(c, in->operands[arg++]);
         ddy = air_get_ssa(c, in->operands[arg++]);
         min_lod = air_get_ssa(c, in->operands[arg++]);
         if (!ddx || !ddy || !min_lod)
            return false;
         if (!t.no_offset) {
            if (!tex_flag(c, in, arg, &has_offset))
               return false;
            arg++;
            if (!(offset = air_get_ssa(c, in->operands[arg++])))
               return false;
         }
      } else {
         if (!t.no_offset) {
            if (!tex_flag(c, in, arg, &has_offset))
               return false;
            arg++;
            if (!(offset = air_get_ssa(c, in->operands[arg++])))
               return false;
         }
         if (!tex_flag(c, in, arg, &is_level))
            return false;
         arg++;
         level = air_get_ssa(c, in->operands[arg++]);
         min_lod = air_get_ssa(c, in->operands[arg++]);
         if (!level || !min_lod)
            return false;
      }

      if (offset && has_offset && !all_zero(offset))
         srcs[nsrc++] = (nir_tex_src){ .src_type = nir_tex_src_offset,
                                       .src = nir_src_for_ssa(nir_u2u32(&c->b, offset)) };

      if (t.grad) {
         /* An explicit pair of derivatives of the coordinate, which is what
          * Metal's sample(..., gradient2d(dPdx, dPdy)) is for: a shader that
          * knows better than the quad's own differences -- a ray-marched or
          * reprojected coordinate, or one sampled inside a branch the quad
          * does not take together. NIR has the operation (txd) and so does
          * the Adreno; ir3 emits it and softpipe's interpreter has TXD, so
          * unlike most of this family it can be both compiled and run here.
          *
          * The gradients carry the coordinate's components WITHOUT the array
          * layer, which is what NIR asks for too (nir_tex_instr_src_size:
          * coord_components minus is_array for ddx and ddy) and what AIR
          * passes -- <2 x float> for a 2d_array whose coordinate is also
          * <2 x float>. So nothing is added or dropped here, and that
          * agreement is the reason this needs no reshaping.
          */
         op = nir_texop_txd;
         srcs[nsrc++] = (nir_tex_src){ .src_type = nir_tex_src_ddx,
                                       .src = nir_src_for_ssa(ddx) };
         srcs[nsrc++] = (nir_tex_src){ .src_type = nir_tex_src_ddy,
                                       .src = nir_src_for_ssa(ddy) };
      } else {
         bool level_is_zero = nir_src_is_const(nir_src_for_ssa(level)) &&
                              nir_src_as_float(nir_src_for_ssa(level)) == 0.0;
         if (is_level) {
            op = nir_texop_txl;
            srcs[nsrc++] = (nir_tex_src){ .src_type = nir_tex_src_lod,
                                          .src = nir_src_for_ssa(level) };
         } else if (!level_is_zero) {
            op = nir_texop_txb;
            srcs[nsrc++] = (nir_tex_src){ .src_type = nir_tex_src_bias,
                                          .src = nir_src_for_ssa(level) };
         } else {
            op = nir_texop_tex;
         }
      }

      if (!(nir_src_is_const(nir_src_for_ssa(min_lod)) &&
            nir_src_as_float(nir_src_for_ssa(min_lod)) == 0.0))
         srcs[nsrc++] = (nir_tex_src){ .src_type = nir_tex_src_min_lod,
                                       .src = nir_src_for_ssa(min_lod) };
   } else if (!strcmp(t.op, "gather")) {
      uint64_t has_offset = 0;
      nir_def *offset = NULL;
      if (!t.no_offset) {
         if (!tex_flag(c, in, arg, &has_offset))
            return false;
         arg++;
         if (!(offset = air_get_ssa(c, in->operands[arg++])))
            return false;
      }
      if (offset && has_offset && !all_zero(offset))
         srcs[nsrc++] = (nir_tex_src){ .src_type = nir_tex_src_offset,
                                       .src = nir_src_for_ssa(nir_u2u32(&c->b, offset)) };
      op = nir_texop_tg4;
   } else if (!strcmp(t.op, "lod")) {
      /* calculate_clamped_lod and calculate_unclamped_lod: the two components
       * of NIR's query, picked below (it was taken for a read, whose picture
       * the shader then used as a level) */
      op = nir_texop_lod;
      dest_type = nir_type_float32;
      dest_bits = 32;
   } else {
      /* read: a fetch by integer coordinate, with a level or a sample. Neither
       * has to be a constant -- read_texture_2d_ms is called with a computed
       * sample index throughout AppleMetalGLRenderer.
       */
      nir_def *which = air_get_ssa(c, in->operands[arg++]);
      if (!which)
         return false;
      which = nir_u2u32(&c->b, which);
      op = t.is_ms ? nir_texop_txf_ms : nir_texop_txf;
      srcs[nsrc++] = (nir_tex_src){
         .src_type = t.is_ms ? nir_tex_src_ms_index : nir_tex_src_lod,
         .src = nir_src_for_ssa(which),
      };
   }

   /* (11-27, HAKIOS_AIR_PTR_SLOTS=1) a texture array's element chosen at run time: the index past texture_index */
   if (tex.offset) {
      if (tex.is_image)
         return air_error(c, "intrinsic: an image chosen at run time");
      srcs[nsrc++] = (nir_tex_src){ .src_type = nir_tex_src_texture_offset, .src = nir_src_for_ssa(tex.offset) };
   }
   nir_tex_instr *tex_instr = nir_tex_instr_create(c->nir, nsrc);
   tex_instr->op = op;
   tex_instr->sampler_dim = t.dim;
   tex_instr->is_array = t.is_array;
   /* is_new_style_shadow because Metal's sample_compare returns ONE value, which the
    * declaration says too -- air.sample_compare_depth_2d.f32 returns { float, i8 }, not
    * { <4 x float>, i8 } the way a colour sample does. NIR's old-style shadow
    * replicates the comparison into four components and would leave the shader reading
    * component 0 of four where the signature has one, which is the same answer by
    * accident; this says what the operation is.
    */
   tex_instr->is_shadow = t.compare;
   tex_instr->is_new_style_shadow = t.compare;
   tex_instr->dest_type = dest_type;
   tex_instr->coord_components = ncoord;
   tex_instr->texture_index = tex.binding;
   tex_instr->sampler_index = have_sampler ? samp.binding : 0;
   if (op == nir_texop_tg4) {
      uint64_t component;
      if (!tex_flag(c, in, arg, &component))
         return false;
      tex_instr->component = component;
   }
   for (unsigned i = 0; i < nsrc; i++)
      tex_instr->src[i] = srcs[i];

   const struct air_type *value_type = in->base.type;
   if (value_type->kind == AIR_TYPE_STRUCT && value_type->num_members)
      value_type = value_type->members[0];

   /* The width of the result is NIR's to decide: a sample is four components
    * whatever the shader does with them. Metal's depth2d.sample() returns one
    * float, which is channel 0 of those four -- the same thing GLSL gets from
    * a depth texture read without a comparison.
    */
   unsigned nir_comps = nir_tex_instr_dest_size(tex_instr);
   nir_def_init(&tex_instr->instr, &tex_instr->def, nir_comps, dest_bits);
   nir_builder_instr_insert(&c->b, &tex_instr->instr);

   nir_def *res = &tex_instr->def;
   if (op == nir_texop_lod) {
      res = nir_channel(&c->b, res, strstr(n->part[0], "unclamped") != NULL);
      if (value_type->kind == AIR_TYPE_HALF)
         res = nir_f2f16(&c->b, res);
      nir_comps = 1;
   }
   unsigned want = air_nir_components(value_type);
   if (want < nir_comps)
      res = nir_trim_vector(&c->b, res, want);
   else if (want > nir_comps)
      return air_error(c, "intrinsic: air.%s gives %u components, the shader wants %u",
                       n->part[0], nir_comps, want);
   set_tex_result(c, in, res);
   return true;
}

/* -- simdgroup_matrix and simdgroup_async_copy (W10 P3.3) ---------------- */

/*
 * APPLE'S 8x8 SIMD-GROUP MATRIX IS SPREAD OVER 32 LANES, TWO ELEMENTS EACH. The AIR type of one is a <64 x T> per
 * thread (metal_simdgroup_matrix: storage_type is vec<T, 64>), but a lane's own elements are the first two of it:
 * MPSMatrix's MatrixMultiplyA14X fills a matrix by `insertelement ... i32 0` / `i32 1` from addresses it computes from
 * [[thread_index_in_simdgroup]], and reads its results back the same way. The layout is the one those addresses
 * encode (and metal-flash-attention's morton_order describes): lane l of the group holds row
 *     ((l >> 1) & 3) | ((l >> 2) & 4)
 * and the columns c, c + 1 for
 *     c = (((l >> 2) & 2) | (l & 1)) << 1,
 * so lane bits 1, 2, 4 are the row and bits 0, 3 the column pair. That layout is 32 lanes wide by definition, and
 * is why a module that uses one is translated on a 32-lane SIMD-group (air_ctx.simd32): the group is a 32-aligned
 * cluster of ir3's wave, and the matrix functions read the other lanes of their cluster by shuffles.
 *
 *  - init_diag(v) / init_filled(v): a lane's two elements of v I / of v everywhere.
 *  - load / store(ptr, elements_per_row, origin, transpose): each lane its own two elements, element (r, c) at
 *    (origin.y + r) * elements_per_row + origin.x + c, transposed (origin.y + c) * elements_per_row + origin.x + r
 *    (the 8x8 block at the origin, transposed). Every element has one owner, so a store needs no election and no
 *    barrier: what another lane reads afterwards is ordered by the program's own barrier, as on Apple's GPU.
 *  - multiply_accumulate(a, b, c) = a b + c: a lane needs row r of a (four lanes, both elements) and columns c, c + 1
 *    of b (eight lanes): 24 shuffles inside the cluster, and an fma chain over k in order, at the widest of the
 *    operands' precisions, rounded to the result's.
 *
 * The other 62 elements of the container are undefined (only elements 0 and 1 are kept: air_simd32_lanes).
 */
/* a lane's place in its 32-lane group: in a kernel the threadgroup's own index (ir3's waves are consecutive threads,
 * so on the GPU this is the wave's lane & 31; on a software screen whose SIMD-group is narrower the layout at least
 * covers the matrix), elsewhere the wave's lane */
static nir_def *
mx_lane32(nir_builder *b)
{
   if (b->shader->info.stage == MESA_SHADER_COMPUTE || b->shader->info.stage == MESA_SHADER_KERNEL)
      return nir_iand_imm(b, nir_load_local_invocation_index(b), 31);
   return nir_iand_imm(b, nir_load_subgroup_invocation(b), 31);
}

static nir_def *
mx_row(nir_builder *b, nir_def *l)
{
   return nir_ior(b, nir_iand_imm(b, nir_ushr_imm(b, l, 1), 3), nir_iand_imm(b, nir_ushr_imm(b, l, 2), 4));
}

static nir_def *
mx_col(nir_builder *b, nir_def *l)
{
   return nir_ishl_imm(b, nir_ior(b, nir_iand_imm(b, nir_ushr_imm(b, l, 2), 2), nir_iand_imm(b, l, 1)), 1);
}

/* a lane's element K (0 or 1) of a matrix value */
static nir_def *
mx_elem(struct air_ctx *c, const struct air_value *v, unsigned k, unsigned *bits)
{
   struct air_val *m = air_get(c, v);
   if (!m)
      return NULL;
   if (v->type->kind != AIR_TYPE_VECTOR || v->type->count != 64 || m->kind != AIR_VAL_AGG) {
      air_error(c, "intrinsic: a simdgroup_matrix operand that is not a <64 x T>");
      return NULL;
   }
   *bits = air_nir_bit_size(c, v->type->elem);
   if (!m->elems[k] || m->elems[k]->kind != AIR_VAL_SSA)
      return nir_undef(&c->b, 1, *bits);
   return m->elems[k]->def;
}

static void
mx_result(struct air_ctx *c, const struct air_inst *in, nir_def *e0, nir_def *e1)
{
   struct air_val *r = air_val_agg(c, 64);
   r->elems[0] = air_val_ssa(c, e0);
   r->elems[1] = air_val_ssa(c, e1);
   air_set(c, &in->base, r);
}

/* the element offset of a lane's element K for a load or store at ELEMENTS_PER_ROW, ORIGIN, TRANSPOSE (32-bit) */
static nir_def *
mx_index(nir_builder *b, nir_def *epr, nir_def *origin, nir_def *tr, unsigned k)
{
   nir_def *l = mx_lane32(b), *r = mx_row(b, l), *col = nir_iadd_imm(b, mx_col(b, l), k);
   nir_def *ox = nir_u2u32(b, nir_channel(b, origin, 0)), *oy = nir_u2u32(b, nir_channel(b, origin, 1));
   nir_def *plain = nir_iadd(b, nir_imul(b, nir_iadd(b, oy, r), epr), nir_iadd(b, ox, col));
   nir_def *trans = nir_iadd(b, nir_imul(b, nir_iadd(b, oy, col), epr), nir_iadd(b, ox, r));
   return nir_bcsel(b, tr, trans, plain);
}

/* a new block of the function being built (the translation is unstructured until nir_lower_goto_ifs) */
static nir_block *
new_block(struct air_ctx *c)
{
   nir_block *n = nir_block_create(c->nir);
   exec_list_push_tail(&c->b.impl->body, &n->cf_node.node);
   n->cf_node.parent = &c->b.impl->cf_node;
   return n;
}

static const struct air_type mx_int_types[4] = {
   { .kind = AIR_TYPE_INT, .bits = 8 }, { .kind = AIR_TYPE_INT, .bits = 16 },
   { .kind = AIR_TYPE_INT, .bits = 32 }, { .kind = AIR_TYPE_INT, .bits = 64 },
};

/*
 * air.simdgroup_async_copy_2d.p3i8.p1i8(elem_size, elem_align, dst, dst_elements_per_row, dst_element_stride,
 * dst_tile, src, src_elements_per_row, src_element_stride, src_tile, src_origin, clamp_mode) -- a 2D tile from device
 * memory into threadgroup memory, by the SIMD-group (the iOS 16.5 header has no declaration of it; MPS's kernels
 * are its users, and metal-flash-attention's metal_simdgroup_event wraps it the same way). What the arguments mean
 * is read off MPSMatrix's own calls: src is the matrix's base, src_tile its extent (columns, rows), src_origin the
 * tile's place in it (signed: the edge kernels start before the matrix), and the dst tile is filled whole --
 * an element whose source falls outside the extent gets zero (clamp_mode 0) or the nearest edge element (1).
 *
 * Done at once, not asynchronously: each of the 32 lanes copies every 32nd element of the tile, then a SIMD-group
 * barrier over threadgroup memory makes the copy whole for the group, and the event handed back (a 64-bit 1; a null
 * event is 0) has nothing left to wait for -- air.wait_simdgroup_events is that barrier again.
 */
static bool
async_copy_op(struct air_ctx *c, const struct air_inst *in, const struct air_name *n)
{
   nir_builder *b = &c->b;
   if (strcmp(n->part[0], "simdgroup_async_copy_2d") || n->num < 3 || strcmp(n->part[1], "p3i8") ||
       strcmp(n->part[2], "p1i8") || in->num_operands != 13)
      return air_error(c, "intrinsic: air.%s.%s%s%s -- only the 2D copy from device into threadgroup memory "
                          "(MPS's) is translated", n->part[0], n->num > 1 ? n->part[1] : "", n->num > 2 ? "." : "",
                       n->num > 2 ? n->part[2] : "");
   uint64_t esz = 0;
   if (!air_const_uint(in->operands[1], &esz) || (esz != 1 && esz != 2 && esz != 4 && esz != 8))
      return air_error(c, "intrinsic: air.simdgroup_async_copy_2d of elements of a size that is not 1, 2, 4 or 8");
   struct air_val *dv = air_get(c, in->operands[3]), *sv = air_get(c, in->operands[7]);
   if (!dv || !sv)
      return false;
   if (dv->kind != AIR_VAL_PTR || dv->ptr.class != AIR_PTR_SHARED || sv->kind != AIR_VAL_PTR ||
       (sv->ptr.class != AIR_PTR_SSBO && sv->ptr.class != AIR_PTR_UBO))
      return air_error(c, "intrinsic: air.simdgroup_async_copy_2d whose destination is not threadgroup memory or "
                          "whose source is not a buffer");
   nir_def *a[13] = { 0 };
   for (unsigned i = 4; i <= 12; i++)
      if (i != 7 && !(a[i] = air_get_ssa(c, in->operands[i])))
         return false;
   const struct air_type *et = &mx_int_types[util_logbase2(esz)];
   nir_def *depr = nir_u2u32(b, a[4]), *dstr = nir_u2u32(b, a[5]);
   nir_def *dtx = nir_u2u32(b, nir_channel(b, a[6], 0)), *dty = nir_u2u32(b, nir_channel(b, a[6], 1));
   nir_def *sepr = nir_u2u32(b, a[8]), *sstr = nir_u2u32(b, a[9]);
   nir_def *stx = nir_u2u32(b, nir_channel(b, a[10], 0)), *sty = nir_u2u32(b, nir_channel(b, a[10], 1));
   nir_def *ox = nir_u2u32(b, nir_channel(b, a[11], 0)), *oy = nir_u2u32(b, nir_channel(b, a[11], 1));
   nir_def *edge = nir_ine_imm(b, a[12], 0);
   nir_def *total = nir_imul(b, dtx, dty);

   /* for (i = lane; i < total; i += 32), as blocks: the function is unstructured until nir_lower_goto_ifs */
   nir_builder top = nir_builder_at(nir_before_impl(b->impl));
   nir_def *reg = nir_decl_reg(&top, 1, 32, 0);
   nir_store_reg(b, mx_lane32(b), reg);
   nir_block *head = new_block(c), *body = new_block(c), *exit = new_block(c);
   nir_goto(b, head);
   b->cursor = nir_after_block(head);
   nir_def *i = nir_load_reg(b, reg);
   nir_goto_if(b, body, nir_ult(b, i, total), exit);
   b->cursor = nir_after_block(body);
   nir_def *x = nir_umod(b, i, dtx), *y = nir_udiv(b, i, dtx);
   nir_def *sx = nir_iadd(b, ox, x), *sy = nir_iadd(b, oy, y);
   /* signed: an origin before the matrix is a negative coordinate */
   nir_def *inside = nir_iand(b, nir_iand(b, nir_ige_imm(b, sx, 0), nir_ilt(b, sx, stx)),
                              nir_iand(b, nir_ige_imm(b, sy, 0), nir_ilt(b, sy, sty)));
   nir_def *cx = nir_imax(b, nir_imin(b, sx, nir_iadd_imm(b, stx, -1)), nir_imm_int(b, 0));
   nir_def *cy = nir_imax(b, nir_imin(b, sy, nir_iadd_imm(b, sty, -1)), nir_imm_int(b, 0));
   nir_def *src_el = nir_iadd(b, nir_imul(b, cy, sepr), nir_imul(b, cx, sstr));
   nir_def *val = air_load_ptr(c, air_ptr_add(c, sv->ptr, nir_imul_imm(b, src_el, esz)), et, esz);
   if (!val)
      return false;
   val = nir_bcsel(b, nir_ior(b, inside, edge), val, nir_imm_intN_t(b, 0, val->bit_size));
   nir_def *dst_el = nir_iadd(b, nir_imul(b, y, depr), nir_imul(b, x, dstr));
   if (!air_store_ptr(c, air_ptr_add(c, dv->ptr, nir_imul_imm(b, dst_el, esz)), val, esz))
      return false;
   nir_store_reg(b, nir_iadd_imm(b, i, 32), reg);
   nir_goto(b, head);
   b->cursor = nir_after_block(exit);
   nir_barrier(b, .execution_scope = SCOPE_SUBGROUP, .memory_scope = SCOPE_SUBGROUP,
               .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
   air_set(c, &in->base, air_val_ssa(c, nir_imm_int64(b, 1)));
   return true;
}

static bool
simdgroup_op(struct air_ctx *c, const struct air_inst *in, const struct air_name *n)
{
   nir_builder *b = &c->b;
   const char *op = n->part[0];

   if (!strncmp(op, "simdgroup_async_copy", 20))
      return async_copy_op(c, in, n);
   if (!strcmp(op, "get_null_simdgroup_event")) {
      air_set(c, &in->base, air_val_ssa(c, nir_imm_int64(b, 0)));
      return true;
   }
   if (!strcmp(op, "is_null_simdgroup_event")) {
      struct air_val *e = air_get(c, in->operands[1]);
      if (!e)
         return false;
      /* a copy's event is a 64-bit 1 and a null one 0 (async_copy_op); a pointer constant -- null -- is null */
      air_set(c, &in->base, air_val_ssa(c, e->kind == AIR_VAL_SSA ? nir_ieq_imm(b, nir_u2u64(b, e->def), 0)
                                                                 : nir_imm_true(b)));
      return true;
   }
   if (!strcmp(op, "wait_simdgroup_events")) {
      nir_barrier(b, .execution_scope = SCOPE_SUBGROUP, .memory_scope = SCOPE_SUBGROUP,
                  .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
      return true;
   }

   if (!c->simd32)
      return air_error(c, "intrinsic: air.%s outside a simd32 module", op);
   const char *what = op + strlen("simdgroup_matrix_8x8_");
   unsigned bits = 0;
   if (!strcmp(what, "init_diag") || !strcmp(what, "init_filled")) {
      nir_def *v = air_get_ssa(c, in->operands[1]);
      if (!v)
         return false;
      if (!strcmp(what, "init_filled")) {
         mx_result(c, in, v, v);
         return true;
      }
      nir_def *l = mx_lane32(b), *r = mx_row(b, l), *col = mx_col(b, l);
      nir_def *zero = nir_imm_intN_t(b, 0, v->bit_size);
      mx_result(c, in, nir_bcsel(b, nir_ieq(b, r, col), v, zero),
                nir_bcsel(b, nir_ieq(b, r, nir_iadd_imm(b, col, 1)), v, zero));
      return true;
   }
   if (!strcmp(what, "load") || !strcmp(what, "store")) {
      bool store = !strcmp(what, "store");
      unsigned at = store ? 2 : 1;
      if (in->num_operands < at + 4)
         return air_error(c, "intrinsic: air.%s with %u operands", op, in->num_operands - 1);
      struct air_val *p = air_get(c, in->operands[at]);
      nir_def *epr = air_get_ssa(c, in->operands[at + 1]), *origin = air_get_ssa(c, in->operands[at + 2]);
      nir_def *tr = air_get_ssa(c, in->operands[at + 3]);
      if (!p || !epr || !origin || !tr)
         return false;
      if (p->kind != AIR_VAL_PTR || origin->num_components != 2)
         return air_error(c, "intrinsic: air.%s through something that is not a pointer", op);
      if (tr->bit_size != 1)
         tr = nir_ine_imm(b, tr, 0);
      epr = nir_u2u32(b, epr);
      const struct air_type *mt = store ? in->operands[1]->type : in->base.type;
      if (mt->kind != AIR_TYPE_VECTOR || mt->count != 64)
         return air_error(c, "intrinsic: air.%s of a matrix that is not a <64 x T>", op);
      unsigned esz = DIV_ROUND_UP(air_type_bit_size(mt->elem), 8);
      nir_def *e[2];
      for (unsigned k = 0; k < 2; k++) {
         struct air_ptr at_k = air_ptr_add(c, p->ptr, nir_imul_imm(b, mx_index(b, epr, origin, tr, k), esz));
         if (store) {
            if (!(e[k] = mx_elem(c, in->operands[1], k, &bits)))
               return false;
            if (!air_store_ptr(c, at_k, e[k], esz))
               return false;
         } else if (!(e[k] = air_load_ptr(c, at_k, mt->elem, esz))) {
            return false;
         }
      }
      if (!store)
         mx_result(c, in, e[0], e[1]);
      return true;
   }
   if (!strcmp(what, "multiply_accumulate") && in->num_operands >= 4) {
      nir_def *av[2], *bv[2], *cv[2];
      unsigned ab = 0, bb = 0, cb = 0;
      for (unsigned k = 0; k < 2; k++)
         if (!(av[k] = mx_elem(c, in->operands[1], k, &ab)) || !(bv[k] = mx_elem(c, in->operands[2], k, &bb)) ||
             !(cv[k] = mx_elem(c, in->operands[3], k, &cb)))
            return false;
      unsigned rb = air_nir_bit_size(c, in->base.type->elem);
      unsigned wb = MAX2(MAX2(ab, bb), MAX2(cb, rb));
      nir_def *l = mx_lane32(b), *base = nir_iand_imm(b, nir_load_subgroup_invocation(b), ~31u);
      nir_def *arow = nir_ior(b, base, nir_iand_imm(b, l, 0x16)), *bcol = nir_ior(b, base, nir_iand_imm(b, l, 0x09));
      nir_def *ak[8], *bk[8][2];
      for (unsigned p = 0; p < 4; p++) {
         nir_def *src = nir_ior_imm(b, arow, (p & 1) | ((p & 2) << 2));
         for (unsigned s = 0; s < 2; s++)
            ak[2 * p + s] = nir_f2fN(b, nir_shuffle(b, av[s], src), wb);
      }
      for (unsigned k = 0; k < 8; k++) {
         nir_def *src = nir_ior_imm(b, bcol, ((k & 1) << 1) | ((k & 2) << 1) | ((k & 4) << 2));
         for (unsigned s = 0; s < 2; s++)
            bk[k][s] = nir_f2fN(b, nir_shuffle(b, bv[s], src), wb);
      }
      nir_def *d[2];
      for (unsigned s = 0; s < 2; s++) {
         d[s] = nir_f2fN(b, cv[s], wb);
         for (unsigned k = 0; k < 8; k++)
            d[s] = nir_ffma(b, ak[k], bk[k][s], d[s]);
         d[s] = nir_f2fN(b, d[s], rb);
      }
      mx_result(c, in, d[0], d[1]);
      return true;
   }
   return air_error(c, "intrinsic: air.%s", op);
}

/* -- the dispatcher ----------------------------------------------------- */

bool
air_translate_call(struct air_ctx *c, const struct air_inst *in, const char *name)
{
   if (!strncmp(name, "llvm.", 5))
      return llvm_op(c, in, name);

   if (strncmp(name, "air.", 4))
      return air_call_in_module(c, in, name);

   struct air_name n;
   if (!split_name(name, &n))
      return air_error(c, "intrinsic: %s (a name this cannot take apart)", name);

   if (!strcmp(n.part[0], "is_function_constant_defined"))
      return fc_defined_op(c, in);
   if (n.num >= 2 && !strcmp(n.part[0], "wg") && !strcmp(n.part[1], "barrier"))
      return barrier_op(c, in, SCOPE_WORKGROUP);
   if (n.num >= 2 && !strcmp(n.part[0], "simdgroup") && !strcmp(n.part[1], "barrier"))
      return barrier_op(c, in, SCOPE_SUBGROUP);
   if (!strcmp(n.part[0], "atomic"))
      return atomic_op(c, in, &n);
   if (!strcmp(n.part[0], "discard_fragment"))
      return discard_op(c, in);
   /* (W10 P3.3) simdgroup_matrix, simdgroup_async_copy and its events */
   if (!strncmp(n.part[0], "simdgroup_matrix_8x8_", 21) || !strncmp(n.part[0], "simdgroup_async_copy", 20) ||
       !strcmp(n.part[0], "wait_simdgroup_events") || !strcmp(n.part[0], "get_null_simdgroup_event") ||
       !strcmp(n.part[0], "is_null_simdgroup_event"))
      return simdgroup_op(c, in, &n);

   bool handled = false;
   /* before math_op, which resolves every argument as a number: these take a
    * lane number or nothing at all, and air.simd_sum falls through to it
    */
   if (!simd_op(c, in, &n, &handled))
      return false;
   if (handled)
      return true;

   if (!math_op(c, in, &n, &handled))
      return false;
   if (handled)
      return true;

   const char *op = n.part[0];
   if (strstr(op, "texture") || strstr(op, "_depth_") || !strncmp(op, "sample", 6) ||
       !strncmp(op, "gather", 6) || !strncmp(op, "read_", 5) || !strncmp(op, "write_", 6) ||
       strstr(op, "_lod_"))
      return texture_op(c, in, &n);

   return air_error(c, "intrinsic: %s", name);
}
