/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * One AIR module -> one nir_shader. The mapping from AIR's named metadata to
 * NIR's variables, bindings and system values is the table in docs/air.md
 * section 3.1; this file is that table in code, and nothing here decides
 * anything the table does not state.
 */

#include "air_private.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "util/hash_table.h"
#include "util/u_math.h"
#include "util/os_time.h"

bool
air_error(struct air_ctx *c, const char *fmt, ...)
{
   if (!c->error[0]) {
      va_list ap;
      va_start(ap, fmt);
      vsnprintf(c->error, sizeof(c->error), fmt, ap);
      va_end(ap);
   }
   return false;
}

void
air_note(struct air_ctx *c, const char *fmt, ...)
{
   struct air_shader_info *info = c->info;
   va_list ap;
   va_start(ap, fmt);
   char *text = ralloc_vasprintf(c->mem_ctx, fmt, ap);
   va_end(ap);
   /* the same note twice says nothing twice: two resources in one group, or a
    * callee translated for two call sites, would each add one */
   for (unsigned i = 0; i < info->num_notes; i++)
      if (!strcmp(info->notes[i], text))
         return;
   info->notes = reralloc(c->mem_ctx, info->notes, const char *, info->num_notes + 1);
   info->notes[info->num_notes++] = text;
}

/* -- values ------------------------------------------------------------- */

struct air_val *
air_val_ssa(struct air_ctx *c, nir_def *def)
{
   struct air_val *v = rzalloc(c->mem_ctx, struct air_val);
   v->kind = AIR_VAL_SSA;
   v->def = def;
   return v;
}

struct air_val *
air_val_ptr(struct air_ctx *c, struct air_ptr ptr)
{
   struct air_val *v = rzalloc(c->mem_ctx, struct air_val);
   v->kind = AIR_VAL_PTR;
   v->ptr = ptr;
   return v;
}

static struct air_val *
air_val_ptr_select(struct air_ctx *c, nir_def *cond,
                   struct air_val *a, struct air_val *b)
{
   struct air_val *v = rzalloc(c->mem_ctx, struct air_val);
   v->kind = AIR_VAL_PTR_SELECT;
   v->def = cond;
   v->num_elems = 2;
   v->elems = rzalloc_array(c->mem_ctx, struct air_val *, 2);
   v->elems[0] = a;
   v->elems[1] = b;
   return v;
}

/* Is this value a pointer in any of the three senses? */
static bool
val_is_pointerish(const struct air_val *v)
{
   return v && (v->kind == AIR_VAL_PTR || v->kind == AIR_VAL_PTR_SELECT);
}

/* Two resolutions that are the same resolution.
 *
 * This is what lets a `phi` or a `select` between pointers be answered without
 * choosing anything at run time, and it is needed rather than merely tidy:
 * LLVM duplicates a `getelementptr` onto two paths and then phis the copies
 * back together, so 207 of the pointer phis in Resident Evil 4's library have
 * two operands that name ONE member of ONE argument buffer. A pointer whose
 * byte offset is not a constant is compared by the def itself -- the same def
 * is the same offset, and two different defs cannot be proved equal here.
 */
static bool
same_ptr(const struct air_ptr *a, const struct air_ptr *b)
{
   if (a->class != b->class || a->binding != b->binding || a->is_image != b->is_image ||
       a->write_array != b->write_array || a->array_length != b->array_length || a->local != b->local)
      return false;
   if (a->offset == b->offset)
      return true;
   if (!a->offset || !b->offset)
      return false;
   if (!nir_src_is_const(nir_src_for_ssa(a->offset)) ||
       !nir_src_is_const(nir_src_for_ssa(b->offset)))
      return false;
   return nir_src_as_uint(nir_src_for_ssa(a->offset)) ==
          nir_src_as_uint(nir_src_for_ssa(b->offset));
}

struct air_val *
air_val_agg(struct air_ctx *c, unsigned n)
{
   struct air_val *v = rzalloc(c->mem_ctx, struct air_val);
   v->kind = AIR_VAL_AGG;
   v->num_elems = n;
   v->elems = rzalloc_array(c->mem_ctx, struct air_val *, MAX2(n, 1));
   return v;
}

void
air_set(struct air_ctx *c, const struct air_value *v, struct air_val *val)
{
   _mesa_hash_table_insert(c->values, v, val);
}

unsigned
air_nir_bit_size(struct air_ctx *c, const struct air_type *t)
{
   unsigned bits = air_type_bit_size(air_type_scalar(t));
   /* NIR has no i1 in SSA: booleans are 1-bit defs, which it does have.
    *
    * It has no 2- or 4-bit integer at all, though, and that is not a
    * hypothetical: an HLSL bit field reaches AIR as `i2` or `i4` through
    * SPIRV-Cross, and every NIR builder handed one ASSERTS instead of
    * refusing -- "Invalid Boolean size", "Invalid bit size" and "Invalid nir
    * alu bit size" between them aborted 495 of Resident Evil 4's modules the
    * first time the argument-buffer interface let them get as far as their
    * bodies. An abort is not a refusal: it says nothing a report can count and
    * it takes the run with it. So the width is named here, once, and 32 is
    * returned so that the instruction under construction stays well formed
    * while the error just set discards the shader.
    */
   /* (the K40's) An odd integer width -- i2, i3, i4 ... i63, which Apple's compiler makes of a
    * value it can prove small (a face index, vid / 6) and SPIRV-Cross of an HLSL bit field -- is
    * CARRIED in the next width NIR has, 32 up to 32 bits and 64 above, zero-extended; the few
    * operations whose result depends on the width wrap or sign-extend it there (odd_width and
    * its helpers, at translate_binop, translate_cast, translate_cmp and the constants). It was
    * refused, and System Check's metal.engine -- a shader written by hand -- met an i3.
    */
   if (t->kind != AIR_TYPE_ARRAY && t->kind != AIR_TYPE_STRUCT && t->kind != AIR_TYPE_POINTER &&
       air_type_scalar(t)->kind == AIR_TYPE_INT && bits > 1 && bits < 64 && bits != 8 &&
       bits != 16 && bits != 32)
      return bits < 32 ? 32 : 64;
   if (bits != 1 && bits != 8 && bits != 16 && bits != 32 && bits != 64) {
      /* Zero is a different fact wearing the same symptom, and saying so in one
       * message made 79 modules read as carrying a 0-bit integer when what they
       * carry is a clip-distance ARRAY as a shader output: air_type_bit_size has
       * no answer for an aggregate, and this used to return it unexamined, so
       * `[4 x float]` became a one-component float output and four clip planes
       * became one with nothing in any log. A width NIR cannot hold and a type
       * that has no single width are both refusals, and they are not the same
       * refusal.
       */
      if (!bits)
         air_error(c, "instruction: %s where a number belongs, which has no single "
                      "NIR width",
                   t->kind == AIR_TYPE_ARRAY ? "an array" :
                   t->kind == AIR_TYPE_STRUCT ? "a struct" :
                   t->kind == AIR_TYPE_POINTER ? "a pointer" : "a value of no size");
      else
         air_error(c, "instruction: a %u-bit integer, which is a width NIR does not have",
                   bits);
      return 32;
   }
   return bits;
}

unsigned
air_nir_components(const struct air_type *t)
{
   return t->kind == AIR_TYPE_VECTOR ? t->count : 1;
}

/*
 * (12-09, W9 A4) A VECTOR OF A WIDTH NIR HAS NO VECTOR FOR -- NIR's are 1 to 5, 8 and 16 lanes
 * (nir_num_components_valid), LLVM's any number: NRFV3's ycc2rgb builds its 3x3 matrix as a <9 x float> of nine
 * insertelements and takes the rows out with three shufflevectors. Built as a nine-lane NIR def it died: nir_op_vec
 * asserts "bad component count" (and a release build, past the assertion, crashed printing the library's NIR).
 * Such a vector is CARRIED as an aggregate of its lanes (AIR_VAL_AGG, one scalar each): a constant, an undef, an
 * insertelement, an extractelement and a shufflevector take it and make it; anything else that meets it is refused
 * by name ("an aggregate where a number belongs", air_get_ssa). No vector of a width NIR has is touched by this.
 */
static bool
odd_vector(const struct air_type *t)
{
   return t && t->kind == AIR_TYPE_VECTOR && !nir_num_components_valid(t->count);
}

/* lane k of a value that is a vector (an SSA def) or an odd-width vector's lanes (above); NULL past its end */
static nir_def *
vector_lane(struct air_ctx *c, struct air_val *v, unsigned k, unsigned bits)
{
   if (v->kind == AIR_VAL_SSA)
      return k < v->def->num_components ? nir_channel(&c->b, v->def, k) : NULL;
   if (v->kind != AIR_VAL_AGG || k >= v->num_elems)
      return NULL;
   if (!v->elems[k] || v->elems[k]->kind != AIR_VAL_SSA)
      return nir_undef(&c->b, 1, bits);
   return v->elems[k]->def;
}

static unsigned
vector_lanes(const struct air_val *v)
{
   return v->kind == AIR_VAL_SSA ? v->def->num_components : v->kind == AIR_VAL_AGG ? v->num_elems : 0;
}

/* The glsl type a NIR function parameter needs to carry a value of this AIR
 * type, matching what air_nir_bit_size and air_nir_components say the def will
 * be. NIR tracks a value's real type by use, so the only thing that has to be
 * right here is the shape.
 */
static const struct glsl_type *
param_glsl_type(struct air_ctx *c, const struct air_type *t)
{
   unsigned bits = air_nir_bit_size(c, t);
   /* (the K40's, 11-17) and 8- and 1-bit ones their own: an i8 or i1 member of a returned struct went through a
    * 32-bit uint local and came back 32 bits wide, into an `and i8` (AppleCV3D's PointWarpVS, CoreRE's fsDebugLod:
    * the PC's debug ir3 asserted src_bit_size == bit_size; a release build would have miscompiled) */
   return glsl_vector_type(bits == 16 ? GLSL_TYPE_FLOAT16 :
                           bits == 64 ? GLSL_TYPE_UINT64 :
                           bits == 8 ? GLSL_TYPE_UINT8 :
                           bits == 1 ? GLSL_TYPE_BOOL : GLSL_TYPE_UINT,
                           air_nir_components(t));
}

/* Whether a struct member is a number this frontend can hand through a
 * function parameter -- a scalar or a vector of one. Everything else takes no
 * parameter: an array, a nested struct, a pointer. In practice the one that
 * occurs is the tail padding Metal's compiler puts on a vertex-output struct
 * (`[8 x i8]`), which the shader never writes and the caller never reads.
 */
static bool
ret_member_is_number(const struct air_type *m)
{
   if (m->kind != AIR_TYPE_VECTOR && m->kind != AIR_TYPE_INT && !air_type_is_float(m))
      return false;
   const struct air_type *sc = air_type_scalar(m);
   return sc->kind == AIR_TYPE_INT || air_type_is_float(sc);
}

static struct air_val *air_constant_val(struct air_ctx *c, const struct air_constant *k);

struct air_val *
air_get(struct air_ctx *c, const struct air_value *v)
{
   struct hash_entry *e = _mesa_hash_table_search(c->values, v);
   if (e)
      return e->data;
   const struct air_constant *k = air_value_as_constant(v);
   if (k) {
      /* A constant is built once and then reused from wherever it is asked
       * for, so it must be somewhere that dominates all of those places. A
       * constant has no operands, so the top of the entry block always will.
       *
       * Built at the cursor of its first use instead, a constant that LLVM
       * shares between a conditional block and a block after it is a use that
       * its def does not dominate -- and nothing complains, because
       * nir_lower_goto_ifs runs nir_repair_ssa, which repairs such a use into
       * a phi whose other edge is undef. That is how `phi i16 [ %30, %27 ],
       * [ -1, %22 ]` in MetalFaceMask_AddSeedPoint became `phi b3: %92,
       * b4: %0 (undefined)`: the -1 was the same constant as the one the
       * compare after the branch uses, so the store on the entry edge pointed
       * at a def inside the branch (docs/air.md section 5).
       */
      bool outer = !c->in_const;
      nir_cursor use = c->b.cursor;
      if (outer) {
         c->in_const = true;
         c->b.cursor = c->const_cursor;
      }
      struct air_val *val = air_constant_val(c, k);
      if (outer) {
         c->const_cursor = c->b.cursor;
         c->b.cursor = use;
         c->in_const = false;
      }
      if (val)
         air_set(c, v, val);
      return val;
   }
   air_error(c, "instruction: a %s value used before it is defined%s%s",
             v->kind == AIR_VALUE_GLOBAL ? "global" :
             v->kind == AIR_VALUE_FUNCTION ? "function" :
             v->kind == AIR_VALUE_ARGUMENT ? "argument" :
             v->kind == AIR_VALUE_INSTRUCTION ? "computed" : "metadata",
             v->name ? " " : "", v->name ? v->name : "");
   return NULL;
}

nir_def *
air_get_ssa(struct air_ctx *c, const struct air_value *v)
{
   struct air_val *val = air_get(c, v);
   if (!val)
      return NULL;
   if (val->kind != AIR_VAL_SSA) {
      air_error(c, "instruction: %s where a number belongs",
                val->kind == AIR_VAL_PTR ? "a pointer" :
                val->kind == AIR_VAL_PTR_SELECT ? "a chosen pointer" : "an aggregate");
      return NULL;
   }
   return val->def;
}

/* -- odd integer widths (the K40's: air_nir_bit_size says how they are carried) -- */

/* an integer type's own width when NIR carries it in a wider one (i3 in 32 bits); else 0 */
static unsigned
odd_width(const struct air_type *t)
{
   if (!t || t->kind == AIR_TYPE_ARRAY || t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_POINTER)
      return 0;
   const struct air_type *s = air_type_scalar(t);
   unsigned n = s->kind == AIR_TYPE_INT ? s->bits : 0;
   return n > 1 && n < 64 && n != 8 && n != 16 && n != 32 ? n : 0;
}

/* the low n bits of x: an odd-width value is kept zero-extended in its container */
static nir_def *
odd_mask(struct air_ctx *c, nir_def *x, unsigned n)
{
   return nir_iand_imm(&c->b, x, (1ull << n) - 1);
}

/* x, an odd-width value kept zero-extended, sign-extended from its bit n-1 across its container */
static nir_def *
odd_sext(struct air_ctx *c, nir_def *x, unsigned n)
{
   unsigned s = x->bit_size - n;
   return nir_ishr_imm(&c->b, nir_ishl_imm(&c->b, x, s), s);
}

/* -- constants ---------------------------------------------------------- */

static nir_def *
scalar_constant(struct air_ctx *c, const struct air_type *t, uint64_t bits)
{
   unsigned n = air_type_bit_size(t);
   if (t->kind == AIR_TYPE_INT && t->bits == 1)
      return nir_imm_bool(&c->b, bits & 1);
   if (odd_width(t))   /* (the K40's: zero-extended in its container, as every odd-width value) */
      return nir_imm_intN_t(&c->b, bits & ((1ull << n) - 1), n < 32 ? 32 : 64);
   if (air_type_is_float(t)) {
      switch (n) {
      case 16: return nir_imm_intN_t(&c->b, bits, 16);
      case 32: return nir_imm_int(&c->b, (uint32_t)bits);
      case 64: return nir_imm_int64(&c->b, bits);
      default: break;
      }
   }
   return nir_imm_intN_t(&c->b, bits, MAX2(n, 1));
}

/* The float bits of a constant have to come through unchanged: a float
 * constant is built as an integer of the same bits and reinterpreted, so
 * that no NaN payload or denormal is rewritten on the way.
 */
static nir_def *
reinterpret_float(struct air_ctx *c, const struct air_type *t, nir_def *bits)
{
   if (!air_type_is_float(t))
      return bits;
   return nir_mov(&c->b, bits); /* same bits, and NIR tracks the type by use */
}

static struct air_val *
air_constant_val(struct air_ctx *c, const struct air_constant *k)
{
   const struct air_type *t = k->base.type;

   switch (k->ckind) {
   case AIR_CONST_INT:
   case AIR_CONST_FLOAT:
      return air_val_ssa(c, reinterpret_float(c, t, scalar_constant(c, air_type_scalar(t), k->u)));

   case AIR_CONST_NULL:
      if (t->kind == AIR_TYPE_POINTER) {
         struct air_ptr p = { .class = AIR_PTR_NONE, .pointee = t->elem };
         return air_val_ptr(c, p);
      }
      if (t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_ARRAY || odd_vector(t)) {
         unsigned n = t->kind == AIR_TYPE_STRUCT ? t->num_members : t->count;
         struct air_val *v = air_val_agg(c, n);
         for (unsigned i = 0; i < n; i++) {
            const struct air_type *et = t->kind == AIR_TYPE_STRUCT ? t->members[i] : t->elem;
            struct air_constant z = { .base = { .kind = AIR_VALUE_CONSTANT, .type = et },
                                      .ckind = AIR_CONST_NULL };
            if (!(v->elems[i] = air_constant_val(c, &z)))
               return NULL;
         }
         return v;
      }
      return air_val_ssa(c, nir_imm_zero(&c->b, air_nir_components(t), air_nir_bit_size(c, t)));

   case AIR_CONST_UNDEF:
   case AIR_CONST_POISON:
      if (t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_ARRAY) {
         unsigned n = t->kind == AIR_TYPE_STRUCT ? t->num_members : t->count;
         struct air_val *v = air_val_agg(c, n);
         /* fields stay NONE until insertvalue puts something there */
         return v;
      }
      if (odd_vector(t)) {   /* (12-09: its lanes, each an undef scalar) */
         struct air_val *v = air_val_agg(c, t->count);
         for (unsigned i = 0; i < t->count; i++)
            v->elems[i] = air_val_ssa(c, nir_undef(&c->b, 1, air_nir_bit_size(c, t->elem)));
         return v;
      }
      if (t->kind == AIR_TYPE_POINTER) {
         struct air_ptr p = { .class = AIR_PTR_NONE, .pointee = t->elem };
         return air_val_ptr(c, p);
      }
      return air_val_ssa(c, nir_undef(&c->b, air_nir_components(t), air_nir_bit_size(c, t)));

   case AIR_CONST_AGGREGATE: {
      if (t->kind == AIR_TYPE_VECTOR && !odd_vector(t)) {   /* (an odd width: its lanes, below) */
         nir_def *comps[NIR_MAX_VEC_COMPONENTS];
         if (k->num_elems > NIR_MAX_VEC_COMPONENTS)
            return air_error(c, "instruction: a vector constant of %u elements", k->num_elems), NULL;
         for (unsigned i = 0; i < k->num_elems; i++)
            if (!(comps[i] = air_get_ssa(c, k->elems[i])))
               return NULL;
         return air_val_ssa(c, nir_vec(&c->b, comps, k->num_elems));
      }
      struct air_val *v = air_val_agg(c, k->num_elems);
      for (unsigned i = 0; i < k->num_elems; i++)
         if (!(v->elems[i] = air_get(c, k->elems[i])))
            return NULL;
      return v;
   }

   case AIR_CONST_DATA: {
      const struct air_type *et = t->kind == AIR_TYPE_STRUCT ? NULL : t->elem;
      if (!et)
         return air_error(c, "instruction: a data constant of a struct type"), NULL;
      if (t->kind == AIR_TYPE_VECTOR && !odd_vector(t)) {   /* (an odd width: its lanes, below) */
         nir_def *comps[NIR_MAX_VEC_COMPONENTS];
         if (k->num_elems > NIR_MAX_VEC_COMPONENTS)
            return air_error(c, "instruction: a vector constant of %u elements", k->num_elems), NULL;
         for (unsigned i = 0; i < k->num_elems; i++)
            comps[i] = reinterpret_float(c, et, scalar_constant(c, et, k->data[i]));
         return air_val_ssa(c, nir_vec(&c->b, comps, k->num_elems));
      }
      struct air_val *v = air_val_agg(c, k->num_elems);
      for (unsigned i = 0; i < k->num_elems; i++)
         v->elems[i] = air_val_ssa(c, reinterpret_float(c, et, scalar_constant(c, et, k->data[i])));
      return v;
   }

   case AIR_CONST_EXPR:
      /* with opaque pointers the only constant expression left in the corpus
       * is a pointer bitcast, which is the pointer itself
       */
      if (k->expr_op == AIR_OP_CAST && k->expr_sub == AIR_CAST_BITCAST &&
          k->base.type->kind == AIR_TYPE_POINTER)
         return air_get(c, k->operands[0]);
      /* ... and a constant getelementptr, which the GL-on-Metal vertex shaders
       * use to name the first element of a module array
       * (`getelementptr inbounds ([2 x <4 x float>], ptr @g, i64 0, i64 0)`).
       * It is the instruction form with every index a constant, so the whole
       * walk is done here in integers and the result is the base pointer with
       * a constant byte offset and a narrowed pointee.
       */
      if (k->expr_op == AIR_OP_GEP) {
         if (k->num_operands < 2 || !k->src_type)
            return air_error(c, "instruction: a constant getelementptr with no base "
                                "or no source type"), NULL;
         struct air_val *base = air_get(c, k->operands[0]);
         if (!base)
            return NULL;
         if (base->kind != AIR_VAL_PTR)
            return air_error(c, "instruction: a constant getelementptr on something "
                                "that is not a pointer"), NULL;
         struct air_ptr p = base->ptr;
         const struct air_type *t = k->src_type;
         uint64_t off = 0, idx = 0;
         if (!air_const_uint(k->operands[1], &idx))
            return air_error(c, "instruction: a constant getelementptr whose first "
                                "index is not a constant"), NULL;
         off += idx * air_type_alloc_size(c->m, t);
         for (unsigned i = 2; i < k->num_operands; i++) {
            if (!air_const_uint(k->operands[i], &idx))
               return air_error(c, "instruction: a constant getelementptr with an index "
                                   "that is not a constant"), NULL;
            if (t->kind == AIR_TYPE_STRUCT) {
               if (idx >= t->num_members)
                  return air_error(c, "instruction: a constant getelementptr to struct "
                                      "field %u of %u", (unsigned)idx,
                                   t->num_members), NULL;
               off += air_struct_member_offset(c->m, t, idx);
               t = t->members[idx];
            } else if (t->kind == AIR_TYPE_ARRAY || t->kind == AIR_TYPE_VECTOR) {
               off += idx * (t->kind == AIR_TYPE_ARRAY
                                ? air_type_alloc_size(c->m, t->elem)
                                : MAX2(air_type_bit_size(t->elem) / 8, 1));
               t = t->elem;
            } else {
               return air_error(c, "instruction: a constant getelementptr into a "
                                   "scalar"), NULL;
            }
         }
         p.pointee = t;
         if (off)
            p = air_ptr_add(c, p, nir_imm_int(&c->b, off));
         return air_val_ptr(c, p);
      }
      return air_error(c, "instruction: constant expression %u", k->expr_op), NULL;
   }
   return air_error(c, "instruction: constant kind %u", k->ckind), NULL;
}

/* -- memory ------------------------------------------------------------- */

struct air_ptr
air_ptr_add(struct air_ctx *c, struct air_ptr ptr, nir_def *bytes)
{
   if (!bytes)
      return ptr;
   if (!ptr.offset) {
      ptr.offset = bytes;
      return ptr;
   }
   /* Two constant offsets become one constant, and that is a correctness fix
    * rather than a tidiness.
    *
    * A cached constant is built in the const region at the top of the entry
    * block (air_get), while a module-scope variable's byte offset is built
    * where materialise_globals runs, which is BELOW that region. A constant
    * `getelementptr` into a threadgroup array -- `load i32, ptr addrspace(3)
    * getelementptr([16 x i32], ptr @tbl, i64 0, i64 9)`, which is how
    * SPIRV-Cross reads a fixed slot of one -- is a constant whose value was
    * therefore `iadd %globaloffset, 36` sitting above the def of
    * %globaloffset: a use its def does not dominate, which nir_validate
    * rejects with "src->_parent & SRC_TAG_SEEN". 115 of Resident Evil 4's
    * modules are that shape, and every one of them ABORTED the translator the
    * first time the argument-buffer interface let their bodies be reached.
    *
    * Folding the pair removes the reference: a global's offset is always a
    * constant here, so the whole chain is one immediate built in the const
    * region with no operand at all. The latent ordering hazard it stands on is
    * written down in docs/air.md rather than left to be rediscovered.
    */
   if (nir_src_is_const(nir_src_for_ssa(ptr.offset)) &&
       nir_src_is_const(nir_src_for_ssa(bytes)) &&
       ptr.offset->bit_size == 32 && bytes->bit_size == 32 &&
       ptr.offset->num_components == 1 && bytes->num_components == 1) {
      uint32_t sum = (uint32_t)nir_src_as_uint(nir_src_for_ssa(ptr.offset)) +
                     (uint32_t)nir_src_as_uint(nir_src_for_ssa(bytes));
      ptr.offset = nir_imm_int(&c->b, sum);
      return ptr;
   }
   ptr.offset = nir_iadd(&c->b, ptr.offset, bytes);
   return ptr;
}

static nir_def *
ptr_offset(struct air_ctx *c, struct air_ptr ptr)
{
   return ptr.offset ? ptr.offset : nir_imm_int(&c->b, 0);
}

static bool split_offset(nir_def *d, uint32_t *k, nir_def **rest, unsigned depth);

/* (2026-12-21) a byte offset known to be a multiple of 16: x * 16n, or x << 4 or more (nir_imul_imm's form) */
static bool
multiple_of_16(nir_def *d)
{
   if (d->num_components != 1 || d->parent_instr->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *alu = nir_instr_as_alu(d->parent_instr);
   if (nir_op_infos[alu->op].num_inputs != 2)
      return false;
   for (unsigned s = 0; s < 2; s++) {
      if (!nir_src_is_const(alu->src[s].src))
         continue;
      uint64_t k = nir_src_comp_as_uint(alu->src[s].src, alu->src[s].swizzle[0]);
      if (alu->op == nir_op_imul && k % 16 == 0)
         return true;
      if (alu->op == nir_op_ishl && s == 1 && (k & 31) >= 4)
         return true;
   }
   return false;
}

/*
 * (2026-12-21, HAKIOS_AIR_SPLIT_LOCALS=1) A LOAD OR A STORE OF AN ALLOCA THAT IS A LOCAL OF ITS OWN (split_locals): the
 * `comps` 32-bit words from byte (off - local_base) on. split_locals lets only 32-bit accesses at an alignment of 4 or
 * more, of an alloca aligned to 4, through, so a word is never split. The local is a uint[] -- word w its element w --
 * or, for an array of 16-byte vectors (Unity's indexable temporaries, a float4[]), a uvec4[]: word w is then component
 * w % 4 of element w / 4, which keeps a vector a vector, so that nir_shrink_vec_array_vars (air_to_nir's end) can drop
 * the components nothing writes -- HLSLcc's temporaries use .x alone, and a uvec4[12] of which only .x is written
 * becomes a uint[12], a quarter of the registers. A word whose component is not known while translating (the offset
 * not a constant plus a multiple of 16) is chosen at run time from its element. Loads: the words, as one value.
 */
static nir_def *
local_access(struct air_ctx *c, struct air_ptr ptr, nir_def *off, unsigned comps, nir_def *store)
{
   nir_deref_instr *var = nir_build_deref_var(&c->b, ptr.local);
   nir_def *rel = nir_iadd_imm(&c->b, off, -(int64_t)ptr.local_base);
   nir_def *words[NIR_MAX_VEC_COMPONENTS];
   /* the words a store actually gives a value: an undef one (`store <4 x float> <float 1.0, float undef, ...>`,
    * HLSLcc's way of writing .x alone) leaves the word as it was, which undef allows, and is no write for
    * nir_shrink_vec_array_vars to keep a component for */
   unsigned defined = 0;
   for (unsigned i = 0; store && i < comps; i++) {
      nir_scalar s = nir_scalar_resolved(store, i);
      if (s.def->parent_instr->type != nir_instr_type_undef)
         defined |= 1u << i;
   }

   if (!glsl_type_is_vector(glsl_get_array_element(ptr.local->type))) {
      nir_def *w = nir_ushr_imm(&c->b, rel, 2);
      for (unsigned i = 0; i < comps; i++) {
         if (store && !(defined & (1u << i)))
            continue;
         nir_deref_instr *e = nir_build_deref_array(&c->b, var, nir_iadd_imm(&c->b, w, i));
         if (store)
            nir_store_deref(&c->b, e, nir_channel(&c->b, store, i), 0x1);
         else
            words[i] = nir_load_deref(&c->b, e);
      }
      return store ? NULL : nir_vec(&c->b, words, comps);
   }

   uint32_t k = 0;
   nir_def *d = NULL;
   if (split_offset(rel, &k, &d, 0) && (!d || multiple_of_16(d)) && k % 4 == 0) {
      /* every word's component known: one access an element. Either part may be negative on its own (`arr[i - 1]`:
       * i * 16 and -16) while their sum, inside the alloca, is not -- so the parts are divided signed, the constant
       * one rounding down */
      nir_def *base = d ? nir_ishr_imm(&c->b, d, 4) : NULL;
      for (unsigned i = 0; i < comps;) {
         int32_t byte = (int32_t)(k + 4 * i);
         int32_t at = byte >= 0 ? byte / 16 : -((15 - byte) / 16);
         unsigned first = ((uint32_t)byte >> 2) & 3;
         unsigned n = MIN2(comps - i, 4 - first);
         unsigned mask = (((defined >> i) & BITFIELD_MASK(n)) << first) & 0xf;
         if (store && !mask) {
            i += n;
            continue;
         }
         nir_def *idx = base ? nir_iadd_imm(&c->b, base, (int64_t)at) : nir_imm_int(&c->b, at);
         nir_deref_instr *e = nir_build_deref_array(&c->b, var, idx);
         if (store) {
            if (first == 0 && n == 4 && store->num_components == 4) {
               nir_store_deref(&c->b, e, store, mask);   /* the value itself: a component it took from a load of
                                                          * this element stays one NIR sees is not written */
            } else {
               nir_def *v[4];
               for (unsigned j = 0; j < 4; j++)
                  v[j] = j >= first && j < first + n ? nir_channel(&c->b, store, i + j - first)
                                                     : nir_undef(&c->b, 1, 32);
               nir_store_deref(&c->b, e, nir_vec(&c->b, v, 4), mask);
            }
         } else {
            nir_def *v = nir_load_deref(&c->b, e);
            for (unsigned j = 0; j < n; j++)
               words[i + j] = nir_channel(&c->b, v, first + j);
         }
         i += n;
      }
      return store ? NULL : nir_vec(&c->b, words, comps);
   }

   /* a component known only at run time */
   for (unsigned i = 0; i < comps; i++) {
      if (store && !(defined & (1u << i)))
         continue;
      nir_def *w = nir_iadd_imm(&c->b, nir_ushr_imm(&c->b, rel, 2), i);
      nir_deref_instr *e = nir_build_deref_array(&c->b, var, nir_ushr_imm(&c->b, w, 2));
      nir_def *v = nir_load_deref(&c->b, e);
      nir_def *comp = nir_iand_imm(&c->b, w, 3);
      if (store)
         nir_store_deref(&c->b, e, nir_vector_insert(&c->b, v, nir_channel(&c->b, store, i), comp), 0xf);
      else
         words[i] = nir_vector_extract(&c->b, v, comp);
   }
   return store ? NULL : nir_vec(&c->b, words, comps);
}

nir_def *
air_load_ptr(struct air_ctx *c, struct air_ptr ptr, const struct air_type *type, unsigned align)
{
   unsigned comps = air_nir_components(type);
   unsigned bits = air_nir_bit_size(c, type);
   if (type->kind == AIR_TYPE_POINTER)
      return air_error(c, "instruction: a pointer loaded from memory (argument buffers)"), NULL;
   if (!align)
      align = MAX2(bits / 8, 1);

   /* a 1-bit load is a byte in memory */
   bool as_bool = bits == 1;
   if (as_bool)
      bits = 8;

   nir_def *off = ptr_offset(c, ptr);
   nir_def *res;
   switch (ptr.class) {
   case AIR_PTR_UBO:
      res = nir_load_ubo(&c->b, comps, bits, nir_imm_int(&c->b, ptr.binding), off,
                         .align_mul = align, .align_offset = 0, .range_base = 0, .range = ~0);
      break;
   case AIR_PTR_SSBO:
      res = nir_load_ssbo(&c->b, comps, bits, nir_imm_int(&c->b, ptr.binding), off,
                          .align_mul = align, .align_offset = 0);
      break;
   case AIR_PTR_SHARED:
      res = nir_load_shared(&c->b, comps, bits, off, .base = 0, .align_mul = align);
      break;
   case AIR_PTR_SCRATCH:
      if (ptr.local) {
         /* (2026-12-21) a local of its own: a word an element */
         if (bits != 32 || comps > 4)
            return air_error(c, "instruction: a %u-bit load from a local of its own", bits), NULL;
         res = local_access(c, ptr, off, comps, NULL);
         break;
      }
      res = nir_load_scratch(&c->b, comps, bits, off, .align_mul = align);
      break;
   case AIR_PTR_CONSTANT_DATA:
      res = nir_load_constant(&c->b, comps, bits, off, .base = 0, .range = c->nir->constant_data_size,
                              .align_mul = align);
      break;
   case AIR_PTR_FUNCTION_CONSTANT: {
      /* its value is known at pipeline creation, so the load is that value */
      const struct air_constant_value *v = NULL;
      for (unsigned i = 0; c->options && i < c->options->num_constants; i++)
         if (c->options->constants[i].index == ptr.binding)
            v = &c->options->constants[i];
      /* (2026-12-14, S2.5) a pipeline's own constants leave an optional one undefined: its global is
       * `externally_initialized constant undef`, and Metal's specialisation reads it as that -- undef, on a path
       * that asks air.is_function_constant_defined first */
      if (!v && c->options && c->options->specialize) {
         res = nir_undef(&c->b, comps, as_bool ? 8 : bits);
         break;
      }
      if (!v)
         return air_error(c, "interface: function constant %u has no value", ptr.binding), NULL;
      if (comps == 1) {
         res = nir_imm_intN_t(&c->b, v->bits, as_bool ? 8 : bits);
         break;
      }
      /* A VECTOR function constant. Metal allows one and the GL-on-Metal
       * fragment shaders use two: `uchar3` opcode triples for the texture
       * combiners (`fc_color_opcodes0/1`, declared `<3 x i8>`).
       *
       * air_constant_value carries one 64-bit word per constant, so the
       * components have to be fields of it, and the packing is this frontend's
       * own interface with the runtime rather than something read out of
       * Apple's: component i sits at bit i*width, which is the word a memcpy
       * of the value would produce on this little-endian target. NOTHING HERE
       * MEASURES THAT -- every harness in tools/air supplies zero for every
       * constant, so all components are zero whatever the packing, and the
       * first thing that would tell a wrong packing from a right one is a
       * pipeline that sets one of these two constants.
       */
      if (comps * bits > 64)
         return air_error(c, "interface: a function constant of %u components of %u bits, "
                             "which does not fit the one word air_constant_value carries",
                          comps, bits), NULL;
      nir_def *fields[NIR_MAX_VEC_COMPONENTS];
      for (unsigned i = 0; i < comps; i++) {
         uint64_t mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
         fields[i] = nir_imm_intN_t(&c->b, (v->bits >> (i * bits)) & mask,
                                    as_bool ? 8 : bits);
      }
      res = nir_vec(&c->b, fields, comps);
      break;
   }
   case AIR_PTR_ARGBUF:
      /* argbuf_load answers a load through an argument buffer before it gets
       * here, so this is a load that resolution could not make: through a
       * pointer CHOSEN at run time between two sets, which load_through_choice
       * would read from both of. There is nothing to read either way -- the
       * bytes in an argument buffer are the runtime's 8-byte handles.
       */
      return air_error(c, "instruction: a load of bytes out of an argument buffer"), NULL;
   default:
      /* (2026-12-14, S2.5) with a pipeline's own constants, null is what they chose for a buffer they left out
       * (`select(fc_has_gamma_luts == 0, null, %luts)`): a read of it is on a path those constants never take --
       * undefined, as in Metal's specialisation, not a refusal */
      if (ptr.class == AIR_PTR_NONE && c->options && c->options->specialize) {
         res = nir_undef(&c->b, comps, bits);
         break;
      }
      return air_error(c, "instruction: a load through a %s pointer",
                       ptr.class == AIR_PTR_NONE ? "null" : "texture or sampler"), NULL;
   }
   return as_bool ? nir_ine_imm(&c->b, res, 0) : res;
}

bool
air_store_ptr(struct air_ctx *c, struct air_ptr ptr, nir_def *value, unsigned align)
{
   unsigned comps = value->num_components;
   if (value->bit_size == 1) {
      value = nir_b2iN(&c->b, value, 8);
   }
   if (!align)
      align = MAX2(value->bit_size / 8, 1);

   nir_def *off = ptr_offset(c, ptr);
   switch (ptr.class) {
   case AIR_PTR_SSBO:
      nir_store_ssbo(&c->b, value, nir_imm_int(&c->b, ptr.binding), off,
                     .write_mask = BITFIELD_MASK(comps), .align_mul = align);
      return true;
   case AIR_PTR_SHARED:
      nir_store_shared(&c->b, value, off, .base = 0, .write_mask = BITFIELD_MASK(comps),
                       .align_mul = align);
      return true;
   case AIR_PTR_SCRATCH:
      if (ptr.local) {
         /* (2026-12-21) a local of its own: a word an element */
         if (value->bit_size != 32 || comps > 4)
            return air_error(c, "instruction: a %u-bit store into a local of its own", value->bit_size);
         local_access(c, ptr, off, comps, value);
         return true;
      }
      nir_store_scratch(&c->b, value, off, .align_mul = align,
                        .write_mask = BITFIELD_MASK(comps));
      return true;
   case AIR_PTR_UBO:
   case AIR_PTR_CONSTANT_DATA:
      return air_error(c, "instruction: a store into constant memory");
   case AIR_PTR_ARGBUF:
      /* Writing a descriptor from inside the shader. The handle it would write
       * is the runtime's, and this frontend has resolved the set's members to
       * bindings rather than to addresses, so there is nothing to write.
       */
      return air_error(c, "instruction: a store into an argument buffer");
   default:
      if (ptr.class == AIR_PTR_NONE && c->options && c->options->specialize)
         return true;   /* (2026-12-14, S2.5: as a load through null above -- a path never taken) */
      return air_error(c, "instruction: a store through a %s pointer",
                       ptr.class == AIR_PTR_NONE ? "null" : "texture or sampler");
   }
}

/*
 * (the K40's, 11-27; HAKIOS_AIR_PTR_SLOTS=1, boot-arg metal_ptr_slots=1, off by default) A POINTER KEPT IN A LOCAL.
 * Photos' grid renderer (PhotosUICore fragment_main) keeps its opcode stream's pointer in a private struct
 * (PXGShaderOpcodeContext), and VFX's particle / pbr shaders and QuartzCore's fixed_frag_lph_* do alike: a store of
 * a pointer into an alloca, at a place known while translating -- 21 of the corpus's modules were refused for it.
 * A pointer here is (where, byte offset), so the slot keeps the 32-bit byte offset and the translator remembers the
 * where, the same for every store into that slot (a texture or sampler handle is its where alone: nothing is kept
 * at run time). Refused as before: a slot whose place is not known while translating, one slot given pointers to
 * two places, an argument-buffer or function-constant pointer, a load from a
 * slot nothing was kept in before it in the translation's order, and a slot read back as a number.
 * (2026-12-22) A place is known too when it is a function's pointer argument whose call site knows the offset
 * (known_offset; translate_callee specialises a callee that keeps pointers there to the call site).
 */
bool
air_pointer_slots_enabled(void)
{
   static int on = -1;

   if (on < 0) {
      const char *e = getenv("HAKIOS_AIR_PTR_SLOTS");
      on = e && e[0] == '1';
   }
   return on;
}

/*
 * (2026-12-22) A slot's byte offset as it is known while translating: a constant, or a sum with a callee's offset
 * parameter whose value its call site knows (air_ctx.known_offsets, translate_callee) -- MPS's kernels build a struct
 * of device pointers in a local and hand its address to a function of the module, which reads the pointers back (or
 * keeps them) there: the address is a parameter of the callee's nir_function, so the slot's place was "not known
 * while translating" for every pointer the callee touched -- 388 of the corpus's functions refused with the phone's
 * switches, MPSNDArray, MPSImage, MPSNeuralNetwork, AvatarKit. The emitted code goes on using the parameter, which
 * nir_inline_functions replaces by that same constant; only the slot -- where the translator remembers the pointer
 * -- is found by the value.
 */
static bool
known_offset(struct air_ctx *c, nir_def *d, uint32_t *v, unsigned depth)
{
   if (nir_src_is_const(nir_src_for_ssa(d))) {
      *v = (uint32_t)nir_src_as_uint(nir_src_for_ssa(d));
      return true;
   }
   struct hash_entry *e = c->known_offsets ? _mesa_hash_table_search(c->known_offsets, d) : NULL;
   if (e) {
      *v = (uint32_t)(uintptr_t)e->data;
      return true;
   }
   nir_instr *ins = d->parent_instr;
   if (depth < 8 && d->num_components == 1 && ins->type == nir_instr_type_alu &&
       nir_instr_as_alu(ins)->op == nir_op_iadd) {
      nir_alu_instr *add = nir_instr_as_alu(ins);
      uint32_t a, b;
      if (add->src[0].swizzle[0] == 0 && add->src[1].swizzle[0] == 0 &&
          add->src[0].src.ssa->num_components == 1 && add->src[1].src.ssa->num_components == 1 &&
          known_offset(c, add->src[0].src.ssa, &a, depth + 1) && known_offset(c, add->src[1].src.ssa, &b, depth + 1)) {
         *v = a + b;
         return true;
      }
   }
   return false;
}

static bool
pointer_slot_place(struct air_ctx *c, struct air_ptr slot, uint32_t *place)
{
   *place = 0;
   if (slot.offset && !known_offset(c, slot.offset, place, 0))
      return air_error(c, "instruction: a pointer kept in a local at a place not known while translating (a "
                          "store)");
   return true;
}

static struct air_ptr_slot *
pointer_slot_at(struct air_ctx *c, uint32_t place)
{
   for (unsigned i = 0; i < c->num_ptr_slots; i++)
      if (c->ptr_slots[i].offset == place)
         return &c->ptr_slots[i];
   return NULL;
}

static bool
store_pointer_slot(struct air_ctx *c, struct air_ptr slot, struct air_ptr value, unsigned align)
{
   uint32_t place;

   if (!pointer_slot_place(c, slot, &place))
      return false;
   switch (value.class) {
   case AIR_PTR_UBO:
   case AIR_PTR_SSBO:
   case AIR_PTR_SHARED:
   case AIR_PTR_SCRATCH:
   case AIR_PTR_CONSTANT_DATA:
   case AIR_PTR_TEXTURE:      /* a handle: its where is all of it (VFX's and QuartzCore's wrapped textures) */
   case AIR_PTR_SAMPLER:
      break;
   default:
      return air_error(c, "instruction: a store of a pointer into memory, which this frontend has no address to "
                          "write (a pointer of class %u kept in a local)", value.class);
   }
   struct air_ptr_slot *s = pointer_slot_at(c, place);
   if (s) {
      if (s->where.class != value.class || s->where.binding != value.binding || s->where.is_image != value.is_image)
         return air_error(c, "instruction: one local keeps pointers to two places");
   } else {
      c->ptr_slots = reralloc(c->mem_ctx, c->ptr_slots, struct air_ptr_slot, c->num_ptr_slots + 1);
      s = &c->ptr_slots[c->num_ptr_slots++];
      s->offset = place;
      s->where = value;
      s->where.offset = NULL;
   }
   if (value.class == AIR_PTR_TEXTURE || value.class == AIR_PTR_SAMPLER)
      return true;            /* nothing of it to keep at run time */
   nir_store_scratch(&c->b, ptr_offset(c, value), nir_imm_int(&c->b, place), .align_mul = MAX2(align, 4),
                     .write_mask = 0x1);
   return true;
}

/* a byte offset as a constant part and at most one part known at run time: (C + D), D NULL when constant */
static bool
split_offset(nir_def *d, uint32_t *k, nir_def **rest, unsigned depth)
{
   if (nir_src_is_const(nir_src_for_ssa(d))) {
      *k += (uint32_t)nir_src_as_uint(nir_src_for_ssa(d));
      return true;
   }
   nir_instr *ins = d->parent_instr;
   if (depth < 8 && ins->type == nir_instr_type_alu && nir_instr_as_alu(ins)->op == nir_op_iadd &&
       d->num_components == 1) {
      nir_alu_instr *add = nir_instr_as_alu(ins);
      if (add->src[0].swizzle[0] == 0 && add->src[1].swizzle[0] == 0 &&
          add->src[0].src.ssa->num_components == 1 && add->src[1].src.ssa->num_components == 1)
         return split_offset(add->src[0].src.ssa, k, rest, depth + 1) &&
                split_offset(add->src[1].src.ssa, k, rest, depth + 1);
   }
   if (*rest)
      return false;   /* two parts known at run time */
   *rest = d;
   return true;
}

/* A HANDLE out of a local at a place known only at run time: Photos' grid renderer copies its texture arrays into a
 * struct and reads element %i of them. The place is C + D, C known here; the slots from C on hold consecutive
 * textures of one kind, so D / 8 is the index into them, added to the first one's binding at run time.
 */
static struct air_val *
load_handle_slot_dynamic(struct air_ctx *c, struct air_ptr slot)
{
   uint32_t k = 0;
   nir_def *d = NULL;

   /* (2026-12-22) the refusals say which of the three it is: the corpus's 388 were one sentence */
   if (!slot.offset || !split_offset(slot.offset, &k, &d, 0) || !d)
      return air_error(c, "instruction: a pointer loaded from a local at a place known only at run time, in more "
                          "than one part"), NULL;
   struct air_ptr_slot *first = pointer_slot_at(c, k);
   if (!first)
      return air_error(c, "instruction: a pointer loaded from a local at a place known only at run time, from "
                          "slots none of which keeps a pointer at their start"), NULL;
   if (first->where.class != AIR_PTR_TEXTURE || first->where.offset)
      return air_error(c, "instruction: a pointer loaded from a local at a place known only at run time, from "
                          "slots of pointers of class %u (only a run of textures is chosen at run time)",
                       first->where.class), NULL;
   /* every later slot of the run: the next binding, 8 bytes on */
   for (unsigned n = 1;; n++) {
      struct air_ptr_slot *s = pointer_slot_at(c, k + 8 * n);
      if (!s)
         break;
      if (s->where.class != AIR_PTR_TEXTURE || s->where.is_image != first->where.is_image ||
          s->where.binding != first->where.binding + n)
         break;
   }
   if (first->where.is_image)
      return air_error(c, "instruction: an image chosen at run time"), NULL;
   struct air_ptr q = first->where;
   q.offset = nir_ushr_imm(&c->b, nir_u2u32(&c->b, d), 3);
   return air_val_ptr(c, q);
}

static struct air_val *
load_pointer_slot(struct air_ctx *c, struct air_ptr slot, unsigned align)
{
   uint32_t place = 0;

   /* (2026-12-22: a place known through a caller's offset too, known_offset) */
   if (slot.offset && !known_offset(c, slot.offset, &place, 0))
      return load_handle_slot_dynamic(c, slot);
   struct air_ptr_slot *s = pointer_slot_at(c, place);
   if (!s)
      return air_error(c, "instruction: a pointer loaded from a local no pointer was kept in before it"), NULL;
   struct air_ptr q = s->where;
   if (q.class != AIR_PTR_TEXTURE && q.class != AIR_PTR_SAMPLER)
      q.offset = nir_load_scratch(&c->b, 1, 32, nir_imm_int(&c->b, place), .align_mul = MAX2(align, 4));
   return air_val_ptr(c, q);
}

/* A handle out of a texture array: texture L + offset / 8 -- a binding when the offset is known here, the
 * first one's binding and an index at run time when not. */
static struct air_val *
load_texture_table(struct air_ctx *c, struct air_ptr table)
{
   struct air_ptr q = { .class = AIR_PTR_TEXTURE, .binding = table.binding, .is_image = table.is_image };
   if (!table.offset || nir_src_is_const(nir_src_for_ssa(table.offset))) {
      uint32_t off = table.offset ? (uint32_t)nir_src_as_uint(nir_src_for_ssa(table.offset)) : 0;
      if (off % 8 || off / 8 >= table.array_length)
         return air_error(c, "instruction: a load %u bytes into a texture array", off), NULL;
      q.binding += off / 8;
      return air_val_ptr(c, q);
   }
   if (table.is_image)
      return air_error(c, "instruction: an image chosen at run time"), NULL;
   q.offset = nir_ushr_imm(&c->b, nir_u2u32(&c->b, table.offset), 3);
   return air_val_ptr(c, q);
}

bool
air_keep_texture_handles(struct air_ctx *c, struct air_ptr dst, struct air_ptr table, uint64_t bytes)
{
   if (!air_pointer_slots_enabled() || dst.class != AIR_PTR_SCRATCH || table.class != AIR_PTR_TEXTURE_TABLE)
      return air_error(c, "instruction: a load through a texture or sampler pointer");
   /* (2026-12-21) a local of its own is never read back as a pointer (split_locals refuses such a load), so the
    * handles copied into it would never be asked for: nothing to keep */
   if (dst.local)
      return true;
   if (table.offset && !nir_src_is_const(nir_src_for_ssa(table.offset)))
      return air_error(c, "intrinsic: memcpy out of a texture array at a place not known while translating");
   uint32_t from = table.offset ? (uint32_t)nir_src_as_uint(nir_src_for_ssa(table.offset)) : 0;
   if (from % 8 || bytes % 8 || from > table.array_length * 8u || bytes > table.array_length * 8u - from)
      return air_error(c, "intrinsic: memcpy of %u bytes out of a texture array", (unsigned)bytes);
   for (uint64_t off = 0; off < bytes; off += 8) {
      struct air_ptr h = { .class = AIR_PTR_TEXTURE, .binding = table.binding + (from + (uint32_t)off) / 8,
                           .is_image = table.is_image };
      struct air_ptr d = air_ptr_add(c, dst, nir_imm_int(&c->b, (int)off));
      if (!store_pointer_slot(c, d, h, 8))
         return false;
   }
   return true;
}

/* a load of a number that would read a pointer's slot: the slot holds a byte offset, not an address */
static bool
reads_pointer_slot(struct air_ctx *c, struct air_ptr from, const struct air_type *type)
{
   if (!c->num_ptr_slots || from.class != AIR_PTR_SCRATCH)
      return false;
   uint32_t at = 0;
   /* (2026-12-22: or known through a caller's offset, known_offset) */
   if (from.offset && !known_offset(c, from.offset, &at, 0))
      return false;   /* (not known here: a local indexed at run time; such a read is not in the corpus) */
   uint32_t size = MAX2(air_nir_components(type) * MAX2(air_nir_bit_size(c, type), 8) / 8, 1);
   for (unsigned i = 0; i < c->num_ptr_slots; i++)
      if (at < c->ptr_slots[i].offset + 8 && c->ptr_slots[i].offset < at + size)
         return true;
   return false;
}

/* -- metadata helpers --------------------------------------------------- */

static const char *
md_str(const struct air_md *node, unsigned i)
{
   if (!node || i >= node->num_ops || !node->ops[i] || node->ops[i]->kind != AIR_MD_STRING)
      return NULL;
   return air_md_string(node->ops[i]);
}

static bool
md_int(const struct air_md *node, unsigned i, uint64_t *out)
{
   if (!node || i >= node->num_ops || !node->ops[i] || node->ops[i]->kind != AIR_MD_VALUE)
      return false;
   /* zero is written as a null constant, as everywhere else in the bitcode */
   return air_const_uint(node->ops[i]->value, out);
}

/* (the K40's, 11-17) whether metadata operand MD is the string KEY, compared in place: md_key used to take a copy
 * of every operand it looked at (air_md_string), ~590 allocations a translation (callgrind over Impeller's
 * shaders) for strings it only compared. As the copy did, the string ends at its length or its first NUL. */
static bool
md_is(const struct air_md *md, const char *key)
{
   if (!md || md->kind != AIR_MD_STRING || !md->str)
      return false;
   size_t n = strnlen(md->str, md->len);
   return n == strlen(key) && !memcmp(md->str, key, n);
}

/* the index of the operand after the key, or -1 */
static int
md_key(const struct air_md *node, const char *key)
{
   for (unsigned i = 0; i < (node ? node->num_ops : 0); i++) {
      if (md_is(node->ops[i], key))
         return i;
   }
   return -1;
}

static bool
md_key_int(const struct air_md *node, const char *key, uint64_t *out)
{
   int i = md_key(node, key);
   return i >= 0 && md_int(node, i + 1, out);
}

/* the operand after the key, when it is a nested node: the shape Apple uses for
 * a key whose value is itself a list, as `air.function_constant` is
 * (`!{ptr @__metal_implicit_fc_pred_6, !"bool", !"vtx_attr_has_texcoords"}`)
 */
static const struct air_md *
md_key_node(const struct air_md *node, const char *key)
{
   int i = md_key(node, key);
   if (i < 0 || (unsigned)(i + 1) >= node->num_ops || !node->ops[i + 1] ||
       node->ops[i + 1]->kind != AIR_MD_NODE)
      return NULL;
   return node->ops[i + 1];
}

static const char *
md_key_str(const struct air_md *node, const char *key)
{
   int i = md_key(node, key);
   return i >= 0 ? md_str(node, i + 1) : NULL;
}

static const struct air_named_md *
named_md(const struct air_module *m, const char *name)
{
   for (unsigned i = 0; i < m->num_named_md; i++)
      if (!strcmp(m->named_md[i].name, name))
         return &m->named_md[i];
   return NULL;
}

/* -- stage -------------------------------------------------------------- */

struct stage_md {
   gl_shader_stage stage;
   const char *md_name;
};

static const struct stage_md stages[] = {
   { MESA_SHADER_VERTEX, "air.vertex" },
   { MESA_SHADER_FRAGMENT, "air.fragment" },
   { MESA_SHADER_COMPUTE, "air.kernel" },
   { MESA_SHADER_NONE, "air.visible" },
};

static int
module_stage(const struct air_module *m, const struct air_md **entry)
{
   for (unsigned i = 0; i < ARRAY_SIZE(stages); i++) {
      const struct air_named_md *n = named_md(m, stages[i].md_name);
      if (n && n->num_ops >= 1 && n->ops[0] && n->ops[0]->kind == AIR_MD_NODE) {
         if (entry)
            *entry = n->ops[0];
         return stages[i].stage;
      }
   }
   return -2; /* no entry point at all */
}

int
air_module_stage(void *mem_ctx, const void *bitcode, size_t size, const char **calls,
                 const char **error)
{
   void *ctx = ralloc_context(mem_ctx);
   struct air_module *m = air_module_read(ctx, bitcode, size, error);
   if (!m) {
      ralloc_free(ctx);
      return -1;
   }

   if (calls) {
      size_t len = 1;
      for (unsigned i = 0; i < m->num_functions; i++) {
         const char *n = m->functions[i]->base.name;
         if (m->functions[i]->is_declaration && n && !strncmp(n, "air.", 4))
            len += strlen(n) + 1;
      }
      char *buf = rzalloc_size(mem_ctx, len), *p = buf;
      for (unsigned i = 0; i < m->num_functions; i++) {
         const char *n = m->functions[i]->base.name;
         if (m->functions[i]->is_declaration && n && !strncmp(n, "air.", 4)) {
            memcpy(p, n, strlen(n) + 1);
            p += strlen(n) + 1;
         }
      }
      *calls = buf;
   }

   int stage = module_stage(m, NULL);
   ralloc_free(ctx);
   return stage;
}

unsigned
air_module_function_constants(void *mem_ctx, const void *bitcode, size_t size,
                              struct air_constant_value **out)
{
   void *ctx = ralloc_context(mem_ctx);
   const char *err;
   struct air_module *m = air_module_read(ctx, bitcode, size, &err);
   *out = NULL;
   if (!m) {
      ralloc_free(ctx);
      return 0;
   }
   const struct air_named_md *n = named_md(m, "air.function_constants");
   unsigned num = 0;
   if (n && n->num_ops) {
      *out = rzalloc_array(mem_ctx, struct air_constant_value, n->num_ops);
      for (unsigned i = 0; i < n->num_ops; i++) {
         const struct air_md *node = n->ops[i];
         for (unsigned k = 1; k < (node ? node->num_ops : 0); k++) {
            uint64_t idx;
            if (md_int(node, k, &idx)) {
               (*out)[num++].index = idx;
               break;
            }
         }
      }
   }
   ralloc_free(ctx);
   return num;
}

/* -- the interface ------------------------------------------------------ */

/* AIR's names for what NIR calls system values */
enum air_sysval {
   AIR_SV_VERTEX_ID, AIR_SV_INSTANCE_ID, AIR_SV_BASE_VERTEX, AIR_SV_BASE_INSTANCE,
   AIR_SV_FRONT_FACING, AIR_SV_SAMPLE_ID, AIR_SV_SAMPLE_MASK_IN, AIR_SV_POINT_COORD,
   AIR_SV_THREAD_POS_GRID, AIR_SV_THREAD_POS_TG, AIR_SV_TG_POS_GRID,
   AIR_SV_THREADS_PER_TG, AIR_SV_TGS_PER_GRID, AIR_SV_THREAD_INDEX_TG,
   AIR_SV_THREADS_PER_GRID, AIR_SV_SIMD_LANE, AIR_SV_SIMD_INDEX, AIR_SV_SIMD_WIDTH,
   AIR_SV_SIMDS_PER_TG,
   AIR_SV_QUAD_LANE, AIR_SV_QUAD_INDEX, AIR_SV_QUADS_PER_TG,
   AIR_SV_AMPLIFICATION_ID, AIR_SV_AMPLIFICATION_COUNT, AIR_SV_VIEWPORT_INDEX,
};

static const struct { const char *key; enum air_sysval sv; } sysvals[] = {
   { "air.vertex_id", AIR_SV_VERTEX_ID },
   { "air.instance_id", AIR_SV_INSTANCE_ID },
   { "air.base_vertex", AIR_SV_BASE_VERTEX },
   { "air.base_instance", AIR_SV_BASE_INSTANCE },
   { "air.front_facing", AIR_SV_FRONT_FACING },
   { "air.sample_id", AIR_SV_SAMPLE_ID },
   { "air.sample_mask_in", AIR_SV_SAMPLE_MASK_IN },
   { "air.point_coord", AIR_SV_POINT_COORD },
   { "air.thread_position_in_grid", AIR_SV_THREAD_POS_GRID },
   { "air.thread_position_in_threadgroup", AIR_SV_THREAD_POS_TG },
   { "air.threadgroup_position_in_grid", AIR_SV_TG_POS_GRID },
   { "air.threads_per_threadgroup", AIR_SV_THREADS_PER_TG },
   { "air.threadgroups_per_grid", AIR_SV_TGS_PER_GRID },
   { "air.thread_index_in_threadgroup", AIR_SV_THREAD_INDEX_TG },
   { "air.threads_per_grid", AIR_SV_THREADS_PER_GRID },
   { "air.thread_index_in_simdgroup", AIR_SV_SIMD_LANE },
   { "air.simdgroup_index_in_threadgroup", AIR_SV_SIMD_INDEX },
   { "air.threads_per_simdgroup", AIR_SV_SIMD_WIDTH },
   { "air.simdgroups_per_threadgroup", AIR_SV_SIMDS_PER_TG },
   /* (the K40's, 11-17) a quadgroup is four consecutive threads of a SIMD-group (the quad_* functions' unit) */
   { "air.thread_index_in_quadgroup", AIR_SV_QUAD_LANE },
   { "air.quadgroup_index_in_threadgroup", AIR_SV_QUAD_INDEX },
   { "air.quadgroups_per_threadgroup", AIR_SV_QUADS_PER_TG },
   /* (12-06) from oosexgang/hakios-xnu-kernel common e0366c91: "air: amplification id and count, and a fragment's
    * viewport index" -- load_sysval says why they are constants here */
   { "air.amplification_id", AIR_SV_AMPLIFICATION_ID },
   { "air.amplification_count", AIR_SV_AMPLIFICATION_COUNT },
   { "air.viewport_array_index", AIR_SV_VIEWPORT_INDEX },
};

/* (the K40's, 11-17) three 32-bit kernel inputs from byte offset `at` (grid_inputs): one word a load, as ir3 takes
 * them (emit_intrinsic_load_kernel_input writes one component) */
static nir_def *
grid_input(struct air_ctx *c, unsigned at)
{
   nir_def *w[3];
   for (unsigned i = 0; i < 3; i++)
      w[i] = nir_load_kernel_input(&c->b, 1, 32, nir_imm_int(&c->b, 0), .base = at + 4 * i, .range = 4,
                                   .align_mul = 4, .align_offset = 0);
   return nir_vec(&c->b, w, 3);
}

static nir_def *
load_sysval(struct air_ctx *c, enum air_sysval sv)
{
   switch (sv) {
   case AIR_SV_VERTEX_ID: return nir_load_vertex_id(&c->b);
   /* Metal's instance id counts from the base instance, GL's does not */
   case AIR_SV_INSTANCE_ID:
      return nir_iadd(&c->b, nir_load_instance_id(&c->b), nir_load_base_instance(&c->b));
   case AIR_SV_BASE_VERTEX: return nir_load_first_vertex(&c->b);
   case AIR_SV_BASE_INSTANCE: return nir_load_base_instance(&c->b);
   case AIR_SV_FRONT_FACING: return nir_load_front_face(&c->b, 1);
   case AIR_SV_SAMPLE_ID: return nir_load_sample_id(&c->b);
   case AIR_SV_SAMPLE_MASK_IN: return nir_load_sample_mask_in(&c->b);
   case AIR_SV_POINT_COORD: return nir_load_point_coord(&c->b);
   /*
    * (the K40's, 11-17) The group's first thread plus the thread's place in it, plus load_base_workgroup_id read as a
    * THREAD offset: a dispatch whose threads do not divide into its threadgroups (Metal's non-uniform threadgroups,
    * -dispatchThreads:) is run as a launch per region -- the whole groups, then the edges with groups as wide as
    * what is left over -- each launch's base the region's first thread (rwa_dispatch_base, Gallium's grid_base,
    * ir3's base_group driver param). Every other dispatch has a base of zero; softpipe's lowering makes it zero too
    * (finalize_for_gallium). Not load_global_invocation_id, whose lowering multiplies a base by the group size.
    */
   case AIR_SV_THREAD_POS_GRID:
      return nir_iadd(&c->b,
                      nir_iadd(&c->b, nir_imul(&c->b, nir_load_workgroup_id(&c->b), nir_load_workgroup_size(&c->b)),
                               nir_load_local_invocation_id(&c->b)),
                      nir_load_base_workgroup_id(&c->b, 32));
   case AIR_SV_THREAD_POS_TG: return nir_load_local_invocation_id(&c->b);
   /* (the K40's, 11-17) with grid_inputs (nir_air.h): the whole grid's shape from the launch's kernel inputs, which
    * for a launch of the whole grid are what the launch's own values would be */
   case AIR_SV_TG_POS_GRID:
      if (c->options && c->options->grid_inputs)
         return nir_iadd(&c->b, nir_load_workgroup_id(&c->b), grid_input(c, AIR_GRID_INPUT_GROUP_BASE));
      return nir_load_workgroup_id(&c->b);
   case AIR_SV_THREADS_PER_TG: return nir_load_workgroup_size(&c->b);
   case AIR_SV_TGS_PER_GRID:
      if (c->options && c->options->grid_inputs)
         return grid_input(c, AIR_GRID_INPUT_GROUPS);
      return nir_load_num_workgroups(&c->b);
   case AIR_SV_THREAD_INDEX_TG: return nir_load_local_invocation_index(&c->b);
   case AIR_SV_THREADS_PER_GRID:
      if (c->options && c->options->grid_inputs)
         return grid_input(c, AIR_GRID_INPUT_THREADS);
      return nir_imul(&c->b, nir_load_num_workgroups(&c->b), nir_load_workgroup_size(&c->b));
   /* (W10 P3.3) in a simd32 module (air_ctx.simd32) the SIMD-group is Metal's 32 lanes: a 32-aligned cluster of
    * ir3's 64- or 128-lane wave (a wave is consecutive threads: ir3_nir_lower_subgroup_id_cs forces linear
    * dispatch), its lane the low 5 bits of the wave's, its index the clusters before it */
   /* (W10 P3.5) and in a kernel with metal_simd32=1 (air_ctx.simd_lanes: the cluster's width K, 32 on the phone) the
    * same at K: a vertex or fragment shader keeps the implementation's group then (air_simd32_stage_note) */
   case AIR_SV_SIMD_LANE:
      if (c->simd_lanes && c->nir->info.stage == MESA_SHADER_COMPUTE)   /* (= the wave's lane & 31 on ir3) */
         return nir_iand_imm(&c->b, nir_load_local_invocation_index(&c->b), c->simd_lanes - 1);
      if (c->simd_lanes)
         return nir_iand_imm(&c->b, nir_load_subgroup_invocation(&c->b), c->simd_lanes - 1);
      air_simd32_stage_note(c);
      return nir_load_subgroup_invocation(&c->b);
   case AIR_SV_SIMD_INDEX:
      if (c->simd_lanes && c->nir->info.stage == MESA_SHADER_COMPUTE)
         return nir_ushr_imm(&c->b, nir_load_local_invocation_index(&c->b), util_logbase2(c->simd_lanes));
      if (c->simd_lanes)
         return nir_iadd(&c->b, nir_imul(&c->b, nir_load_subgroup_id(&c->b),
                                         nir_ushr_imm(&c->b, nir_load_subgroup_size(&c->b),
                                                      util_logbase2(c->simd_lanes))),
                         nir_ushr_imm(&c->b, nir_load_subgroup_invocation(&c->b), util_logbase2(c->simd_lanes)));
      air_simd32_stage_note(c);
      return nir_load_subgroup_id(&c->b);
   case AIR_SV_SIMD_WIDTH:
      if (c->simd_lanes)
         return nir_imm_int(&c->b, c->simd_lanes);
      air_simd32_stage_note(c);
      return nir_load_subgroup_size(&c->b);
   /* ir3 has this one and computes it rather than reading a register:
    * ir3_nir_lower_subgroup_id_cs turns load_num_subgroups into
    * 1 + ((threads_per_threadgroup - 1) >> the SIMD-width shift), which folds
    * to a constant whenever the workgroup size is one (ir3_nir.c).
    */
   case AIR_SV_SIMDS_PER_TG:
      if (c->simd_lanes) {   /* (W10 P3.3) the threadgroup's 32-lane groups, the last maybe partly empty */
         nir_def *size = nir_load_workgroup_size(&c->b);
         nir_def *threads = nir_imul(&c->b, nir_imul(&c->b, nir_channel(&c->b, size, 0), nir_channel(&c->b, size, 1)),
                                     nir_channel(&c->b, size, 2));
         return nir_ushr_imm(&c->b, nir_iadd_imm(&c->b, threads, c->simd_lanes - 1), util_logbase2(c->simd_lanes));
      }
      air_simd32_stage_note(c);
      return nir_load_num_subgroups(&c->b);
   /* (the K40's, 11-17) the lane's place in its quad, the quad's in the threadgroup, and the threadgroup's quads
    * (rounded up: the last may be partly empty) -- iOS 16.5's VideoProcessing kernels read the first */
   case AIR_SV_QUAD_LANE: return nir_iand_imm(&c->b, nir_load_subgroup_invocation(&c->b), 3);
   case AIR_SV_QUAD_INDEX: return nir_ushr_imm(&c->b, nir_load_local_invocation_index(&c->b), 2);
   case AIR_SV_QUADS_PER_TG: {
      nir_def *size = nir_load_workgroup_size(&c->b);
      nir_def *threads = nir_imul(&c->b, nir_imul(&c->b, nir_channel(&c->b, size, 0), nir_channel(&c->b, size, 1)),
                                  nir_channel(&c->b, size, 2));
      return nir_ushr_imm(&c->b, nir_iadd_imm(&c->b, threads, 3), 2);
   }
   /* (12-06, from oosexgang/hakios-xnu-kernel common e0366c91: "air: amplification id and count, and a fragment's
    * viewport index") Which of the amplified views this vertex is, and which viewport a fragment was rasterised for:
    * our device answers count <= 1 to -supportsVertexAmplificationCount: and draws through one viewport
    * (alioth_metal.m -setViewports:count: takes the first), so the view is 0 of 1 and the viewport 0. RealityKit's
    * (CoreRE) and VFX's shaders read them behind the constants that turn stereo and layered rendering on, and read
    * them all the same when those are off. Before, such a module was refused ("interface: input air.amplification_id"):
    * nothing that translated before changes. */
   case AIR_SV_AMPLIFICATION_ID:
   case AIR_SV_VIEWPORT_INDEX:
      return nir_imm_int(&c->b, 0);
   case AIR_SV_AMPLIFICATION_COUNT:
      return nir_imm_int(&c->b, 1);
   }
   return NULL;
}

/* a system value cut or widened to the type the shader declared */
static nir_def *
fit(struct air_ctx *c, nir_def *def, const struct air_type *t)
{
   unsigned want = air_nir_components(t);
   unsigned bits = air_nir_bit_size(c, t);
   if (def->num_components > want)
      def = nir_trim_vector(&c->b, def, want);
   else if (def->num_components < want)
      def = nir_pad_vector(&c->b, def, want);
   if (def->bit_size != bits)
      def = air_type_is_float(air_type_scalar(t))
               ? nir_u2fN(&c->b, def, bits)
               : nir_u2uN(&c->b, def, bits);
   return def;
}

/* Returns the resource it added, so that a caller with more to say about it --
 * an argument-buffer member, which carries the Metal (set, id) it came from --
 * can fill the rest in; NULL when the node was refused.
 */
static struct air_resource *
add_resource(struct air_ctx *c, enum air_resource_kind kind, unsigned index, unsigned size,
             bool read, bool write, unsigned param, const struct air_md *node)
{
   struct air_shader_info *info = c->info;
   info->resources = reralloc(c->mem_ctx, info->resources, struct air_resource,
                              info->num_resources + 1);
   /* Metal's `[[raster_order_group(n)]]`. Until this was read it was DROPPED IN
    * SILENCE, and that is worth naming rather than just fixing: the branches of
    * translate_input match on the resource's kind and return, so the loop that
    * refuses an `air.*` key nobody handled never runs over a node whose kind is
    * recognised. Every key in such a node is therefore invisible unless
    * something looks for it by name -- which is how a shader could ask for
    * ordering between overlapping fragments and get none, with nothing in any
    * log saying so. `inplace_copy_{lpf,lph}` of QuartzCore's library ask for it
    * on the texture they write.
    */
   const char *name = md_key_str(node, "air.arg_name");
   uint64_t group = 0;
   bool has_group = md_key_int(node, "air.raster_order_group", &group);
   if (has_group) {
      if (group >= 32) {
         /* the bitmask has 32 bits; a group number past them would be recorded
          * as a different group, which is worse than not being recorded */
         air_error(c, "interface: raster order group %u", (unsigned)group);
         return NULL;
      }
      info->raster_order_groups |= 1u << group;
      /* What the hardware can do is not what was asked. The ask is per
       * resource; a6xx's GRAS_SC_CNTL.SINGLE_PRIM_MODE is per draw, and
       * freedreno drives it from pipe_blend_state.blend_coherent
       * (fd6_emit.cc, build_prim_mode). Setting that bit orders the whole draw,
       * which is MORE than the shader asked for -- safe, and slower. There is
       * no way to give exactly the ask and no way to give less, so the shader
       * is translated and the difference is said out loud here instead of being
       * left to a document.
       */
      air_note(c, "raster order group %u on %s %u (%s): a6xx orders a whole draw or "
                  "nothing (GRAS_SC_CNTL.SINGLE_PRIM_MODE), never one resource, so the "
                  "runtime must set pipe_blend_state.blend_coherent and the ordering "
                  "given is coarser than the shader asked for",
               (unsigned)group,
               kind == AIR_RESOURCE_IMAGE ? "image" :
               kind == AIR_RESOURCE_TEXTURE ? "texture" :
               kind == AIR_RESOURCE_SAMPLER ? "sampler" : "buffer",
               index, name ? name : "unnamed");
   }

   /* (the K40's) what Metal's pipeline reflection reports, struct air_resource says why */
   uint64_t span = 1, type_size = 0, type_align = 0;
   int li = md_key(node, "air.location_index");
   if (li >= 0 && (!md_int(node, li + 2, &span) || span == 0))
      span = 1;
   md_key_int(node, "air.arg_type_size", &type_size);
   md_key_int(node, "air.arg_type_align_size", &type_align);

   struct air_struct_member *members = NULL;
   unsigned num_members = 0;
   const struct air_md *sti = (kind == AIR_RESOURCE_CONSTANT_BUFFER ||
                               kind == AIR_RESOURCE_DEVICE_BUFFER)
                                 ? md_key_node(node, "air.struct_type_info") : NULL;
   for (unsigned i = 0; sti && i < sti->num_ops;) {
      /* a member that is a struct itself comes key first: the key, its own table,
       * then the five fields (argbuf_members says the same of a set's members)
       */
      bool nested = false;
      const char *key = md_str(sti, i);
      if (key && !strcmp(key, "air.struct_type_info")) {
         nested = true;
         i += 2;
      }
      uint64_t off = 0, msize = 0, flag = 0;
      const char *mtype = md_str(sti, i + 3), *mname = md_str(sti, i + 4);
      if (!md_int(sti, i, &off) || !md_int(sti, i + 1, &msize) ||
          !md_int(sti, i + 2, &flag) || !mtype || !mname)
         break;   /* a shape not read yet: the members so far are what is reported */
      members = reralloc(c->mem_ctx, members, struct air_struct_member, num_members + 1);
      members[num_members++] = (struct air_struct_member) {
         .name = mname, .type_name = mtype, .offset = (unsigned)off,
         .size = (unsigned)msize, .is_struct = nested,
      };
      i += 5;
   }

   info->resources[info->num_resources] = (struct air_resource) {
      .kind = kind, .index = index, .size = size, .read = read, .write = write,
      .param = param,
      .name = name,
      .type_name = md_key_str(node, "air.arg_type_name"),
      .raster_order_group = has_group ? (int)group : -1,
      /* a direct argument: Metal names it by .index and there is no set */
      .argbuf_set = ~0u, .argbuf_id = ~0u,
      .unused = md_key(node, "air.arg_unused") >= 0,
      .array_length = (unsigned)span,
      .type_size = (unsigned)type_size, .type_align = (unsigned)type_align,
      .num_members = num_members, .members = members,
   };
   return &info->resources[info->num_resources++];
}

static nir_variable *
make_io_var(struct air_ctx *c, nir_variable_mode mode, const struct air_type *t,
            unsigned location, const char *name)
{
   const struct glsl_type *gt;
   unsigned comps = air_nir_components(t);
   unsigned bits = air_nir_bit_size(c, t);
   if (air_type_is_float(air_type_scalar(t)))
      gt = bits == 16 ? glsl_f16vec_type(comps) : glsl_vec_type(comps);
   else
      gt = glsl_vector_type(bits == 16 ? GLSL_TYPE_INT16 : GLSL_TYPE_INT, comps);

   nir_variable *var = nir_variable_create(c->nir, mode, gt, name ? name : "io");
   var->data.location = location;
   return var;
}

/* fragment inputs and vertex outputs take the slots in the order they appear;
 * the runtime links the two sides by name (docs/air.md section 7.5)
 */
static void
add_varying(struct air_ctx *c, const char *name, const char *link, unsigned slot, unsigned comps,
            const struct air_md *node)
{
   struct air_shader_info *info = c->info;
   info->varyings = reralloc(c->mem_ctx, info->varyings, struct air_varying,
                             info->num_varyings + 1);
   info->varyings[info->num_varyings++] = (struct air_varying) {
      .name = name, .slot = slot, .components = comps,
      .link = link,   /* (2026-12-14, S2.5) */
      .flat = md_key(node, "air.flat") >= 0,
      .centroid = md_key(node, "air.centroid") >= 0,
      .sample = md_key(node, "air.sample") >= 0,
      .no_perspective = md_key(node, "air.no_perspective") >= 0,
   };
}

/* Metal's `[[stage_in]]` / `[[attribute(n)]]`: a vertex attribute, read out of
 * a vertex buffer by the fetch hardware rather than computed by the shader.
 *
 * AIR HAS NO STAGE-IN STRUCT. Apple's compiler flattens it: each member is an
 * ordinary parameter of the entry point carrying its own node, and the struct
 * type does not appear in the module at all. QuartzCore's std_vert0_lpf is the
 * shape, read out of the real library and not inferred:
 *
 *   define <{ <4 x float>, <4 x float>, <2 x float> }> @std_vert0_lpf(
 *       <4 x float> %0, <2 x float> %1, <4 x float> %2, ptr addrspace(2) %3, ...)
 *   !19 = !{!20, !21, !22, !23, !24}
 *   !20 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1,
 *           !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
 *   !21 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1,
 *           !"air.arg_type_name", !"float2", !"air.arg_name", !"texcoord0",
 *           !"air.arg_unused"}
 *   !22 = !{i32 2, !"air.vertex_input", !"air.location_index", i32 3, i32 1,
 *           !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
 *
 * Three things in that are worth saying out loud, because each one would be
 * guessed wrong:
 *
 *   - the index is Metal's `[[attribute(n)]]` and NOT a position in the list.
 *     These three are 0, 1 and 3, so a translator that numbered them in order
 *     would feed `color` from attribute 2 -- a wrong vertex, drawn, with
 *     nothing to say so.
 *   - `air.arg_unused` occurs ON an attribute, and eight of QuartzCore's
 *     fourteen such shaders have one. Nothing reads it, so no NIR input is made:
 *     an input costs a VFD fetch slot and makes the pipeline demand a binding
 *     that the application's MTLVertexDescriptor may legally not have for an
 *     attribute the shader does not read.
 *   - the format, offset, stride and buffer of the attribute are NOWHERE in
 *     the module. They are the MTLVertexDescriptor's, which is API state. What
 *     this builds is the shader's half of the match, recorded in
 *     air_shader_info.vertex_attributes for the runtime to check against it.
 *
 * The NIR input is always 32 bits wide and the value narrowed afterwards, which
 * is a decision with a measurement behind it rather than a convention copied
 * from GL: ir3 is perfectly willing to put a 16-bit vertex input in the half
 * register file -- a `half4` attribute compiles to `@in(hr0.x)` and a
 * `cov.f16f32` -- but `ir3_shader_variant.inputs[]` has no half flag (only
 * `outputs[]` does), prints that input as `r0.x`, and
 * `fd6_program.cc:emit_vfd_dest` programs VFD_DEST_CNTL_INSTR_REGID straight
 * out of that field. The fetch would write the full register while the shader
 * read the half one. 32 bits in and a narrowing instruction keeps this in the
 * regime both freedreno drivers use, and the VFD converts the format either way.
 */
static void
add_vertex_attribute(struct air_ctx *c, const struct air_md *node, unsigned index,
                     unsigned comps, unsigned bits, bool is_float, bool used,
                     unsigned driver_location, bool decided)
{
   (void)decided;   /* (S2.5: the predicate stays named either way -- below) */
   struct air_shader_info *info = c->info;
   const char *tn = md_key_str(node, "air.arg_type_name");

   /* `int4` and `uint4` are the same `<4 x i32>`, so the sign is in Apple's
    * reflection string and in nothing the translator can see. `packed_uchar4`
    * is the same question with a prefix.
    */
   const char *base = tn;
   if (base && !strncmp(base, "packed_", 7))
      base += 7;
   enum air_attribute_base_type bt =
      is_float ? AIR_ATTRIB_FLOAT :
      (base && base[0] == 'u') ? AIR_ATTRIB_UINT : AIR_ATTRIB_INT;

   const struct air_md *fc = md_key_node(node, "air.function_constant");

   info->vertex_attributes = reralloc(c->mem_ctx, info->vertex_attributes,
                                      struct air_vertex_attribute,
                                      info->num_vertex_attributes + 1);
   info->vertex_attributes[info->num_vertex_attributes++] =
      (struct air_vertex_attribute) {
         .index = index,
         .location = VERT_ATTRIB_GENERIC0 + index,
         .driver_location = driver_location,
         .components = comps,
         .bit_size = bits,
         .base_type = bt,
         .name = md_key_str(node, "air.arg_name"),
         .type_name = tn,
         .used = used,
         /* operand 2 of the predicate node is its name; 0 is the global and 1
          * its type (`!"bool"`) -- (2026-12-14, S2.5) kept when a pipeline's own constants decided it true
          * (`decided`): the attribute is fetched although the body may no longer read it (Metal's specialised
          * module marks such a one unused), and a pipeline may configure nothing there, as before */
         .function_constant = md_str(fc, 2),
      };
   if (used)
      info->vertex_attributes_read |= 1u << index;
}

static bool
translate_vertex_attribute(struct air_ctx *c, const struct air_md *node, unsigned param,
                           const struct air_type *t, int gate)
{
   /* (2026-12-14, S2.5) its predicate decided by a pipeline's own constants (fc_gate): left out, it is an attribute
    * nothing reads (as air.arg_unused, below -- the form Metal's specialised modules give it); kept, it is read with
    * no predicate to say */
   bool decided = gate >= 0 && c->options && c->options->specialize && md_key_node(node, "air.function_constant");
   const char *tn = md_key_str(node, "air.arg_type_name");
   const char *name = md_key_str(node, "air.arg_name");

   int li = md_key(node, "air.location_index");
   uint64_t index = 0, span = 1;
   if (li < 0 || !md_int(node, li + 1, &index))
      return air_error(c, "interface: a vertex input (%s) with no air.location_index",
                       name ? name : "unnamed");

   /* The second integer after the key. What it MEANS is inferred -- Apple's own
    * form for an array of resources, where it is the number of consecutive
    * indices the argument takes -- and nothing in reach can exercise another
    * value: all 974 air.location_index nodes of the five system libraries and
    * all 4 764 on Resident Evil 4's vertex inputs carry 1. An attribute
    * spanning several indices (a matrix member of a stage-in struct is the case
    * that would) is therefore refused by name rather than silently read from
    * the first of them.
    */
   if (md_int(node, li + 2, &span) && span != 1)
      return air_error(c, "interface: a vertex input (%s) spanning %u attribute indices",
                       name ? name : "unnamed", (unsigned)span);

   /* Metal has 31 attribute slots, and NIR's gl_vert_attrib names 16 generic
    * ones: index 16 has the number of VERT_ATTRIB_EDGEFLAG and those above it
    * lie past the end of the enum. The number is all that matters here (until
    * 2027-01-01 they were refused): inputs_read has 64 bits, ir3 has 34
    * inputs, the vertex fetch 32, and the one pass that gives the edge flag a
    * meaning (nir_lower_passthrough_edgeflags) is the OpenGL state tracker's.
    */
   if (index >= AIR_MAX_VERTEX_ATTRIBUTES)
      return air_error(c, "interface: vertex attribute %u (%s), and Metal has %u",
                       (unsigned)index, name ? name : "unnamed",
                       AIR_MAX_VERTEX_ATTRIBUTES);

   /* Two members at one index would make two NIR inputs at one location, two
    * VFD fetches into the same register, and a pipeline whose element array is
    * longer than the attribute set it describes. Metal forbids it; refusing is
    * what keeps a malformed module from being drawn.
    */
   for (unsigned i = 0; i < c->info->num_vertex_attributes; i++)
      if (c->info->vertex_attributes[i].index == index)
         return air_error(c, "interface: two vertex inputs at attribute %u (%s and %s)",
                          (unsigned)index,
                          c->info->vertex_attributes[i].name
                             ? c->info->vertex_attributes[i].name : "unnamed",
                          name ? name : "unnamed");

   if (!ret_member_is_number(t))
      return air_error(c, "interface: a vertex input (%s) of type %s, which is neither a "
                          "scalar nor a vector",
                       name ? name : "unnamed", tn ? tn : "?");

   unsigned comps = air_nir_components(t);
   unsigned bits = air_nir_bit_size(c, t);
   bool is_float = air_type_is_float(air_type_scalar(t));
   /* A vertex attribute is one fetch of at most four components; `double` has
    * no place in MSL at all, and an `i1` or an `i64` attribute has no
    * MTLVertexFormat to come from.
    */
   if (comps > 4 || (is_float ? (bits != 16 && bits != 32)
                              : (bits != 8 && bits != 16 && bits != 32)))
      return air_error(c, "interface: a vertex input (%s) of type %s",
                       name ? name : "unnamed", tn ? tn : "?");

   if (md_key(node, "air.arg_unused") >= 0 || gate == 0) {
      add_vertex_attribute(c, node, index, comps, bits, is_float, false, ~0u, decided);
      c->params[param] = air_val_ssa(c, nir_undef(&c->b, comps, bits));
      return true;
   }

   unsigned location = VERT_ATTRIB_GENERIC0 + index;
   const struct glsl_type *gt = is_float ? glsl_vec_type(comps)
                                         : glsl_vector_type(GLSL_TYPE_INT, comps);
   nir_variable *var = nir_variable_create(c->nir, nir_var_shader_in, gt,
                                           name ? name : "attr");
   var->data.location = location;
   unsigned driver_location = c->nir->num_inputs++;
   var->data.driver_location = driver_location;
   /* An interpolation mode is a fragment-stage word and INTERP_MODE_SMOOTH on a
    * vertex attribute would be a claim about something that does not happen.
    */
   var->data.interpolation = INTERP_MODE_NONE;

   /* nir_shader_gather_info does not run on this path (ir3 calls it only for a
    * binning variant), so what it would have set is set here, as for the
    * fragment position above. A runtime matching an MTLVertexDescriptor can
    * read either this or air_shader_info.vertex_attributes_read.
    */
   c->nir->info.inputs_read |= BITFIELD64_BIT(location);

   nir_def *v = nir_load_var(&c->b, var);
   if (bits != 32) {
      /* The fetch delivered a full register; the shader asked for a narrower
       * type. For an integer this is a truncation and the same instruction for
       * either sign -- which of the two the HARDWARE must do when it widens an
       * 8- or 16-bit component to 32 bits is the format's business, and the
       * format is the MTLVertexDescriptor's.
       */
      v = is_float ? nir_f2f16(&c->b, v) : nir_u2uN(&c->b, v, bits);
   }
   add_vertex_attribute(c, node, index, comps, bits, is_float, true, driver_location, decided);

   /* An attribute the module reads only when a function-constant predicate is
    * true is still a fetch here, and that is a caveat rather than an error: the
    * parameter exists whatever the predicate says, so the input is built and
    * vertex_attributes_read gets its bit. A runtime that required a binding for
    * every bit of that mask would refuse a perfectly legal pipeline -- one
    * whose function constants say the attribute is absent and whose
    * MTLVertexDescriptor therefore configures nothing at that index. Which it
    * is cannot be decided here, because the value of the predicate is the
    * pipeline's: these globals are written by the module's air.static_init
    * constructor from the constants the API supplies. So the condition goes in
    * the log at translation time rather than only in a document.
    */
   const struct air_md *fc = md_key_node(node, "air.function_constant");
   if (fc && !decided) {
      const char *pred = md_str(fc, 2);
      air_note(c, "vertex attribute %u (%s) is gated by the function-constant predicate "
                  "%s: the parameter exists either way, so the attribute is fetched and "
                  "its bit is in vertex_attributes_read, and a pipeline whose constants "
                  "make the predicate false may legally configure nothing at that index "
                  "-- the runtime must read air_vertex_attribute.function_constant before "
                  "demanding a binding",
               (unsigned)index, name ? name : "unnamed", pred ? pred : "(unnamed)");
   }

   c->params[param] = air_val_ssa(c, v);
   return true;
}

/* -- argument buffers ---------------------------------------------------- */

/* The module's own declaration of a named struct type, by that name.
 *
 * This is the SECOND statement of what an argument buffer holds. Apple's
 * metadata is the first; it names every member's kind, index and access but
 * not its address space -- not one of the 82 048 members of Resident Evil 4's
 * 7 857 argument buffers carries `air.address_space` -- and a constant buffer
 * bound as a device buffer is a shader reading the wrong descriptor with
 * nothing to say so. The struct type says it, member by member, and the two
 * descriptions are checked against each other before anything is bound: the
 * member count, every member's byte offset and every member's size. They
 * agree on all 7 857 sets of that library, which is what makes using it a
 * reading rather than a guess.
 */
static const struct air_type *
named_struct(const struct air_module *m, const char *name)
{
   for (unsigned i = 0; i < m->num_types; i++)
      if (m->types[i].kind == AIR_TYPE_STRUCT && !m->types[i].opaque &&
          m->types[i].name && !strcmp(m->types[i].name, name))
         return &m->types[i];
   return NULL;
}

/* The `air.*` key of a descriptor this frontend does not bind, for the refusal
 * to name -- `air.command_buffer` and `air.render_pipeline_state` are the two
 * in reach, both in the one kernel of Resident Evil 4 that encodes draws on
 * the GPU. The housekeeping keys every descriptor carries are skipped so that
 * the message names the kind and not the first word in the node.
 */
static const char *
descriptor_kind_key(const struct air_md *desc)
{
   static const char *const plumbing[] = {
      "air.location_index", "air.arg_name", "air.arg_type_name", "air.arg_type_size",
      "air.arg_type_align_size", "air.struct_type_info", "air.address_space",
      "air.buffer_size", "air.read", "air.write", "air.read_write", "air.sample",
      "air.arg_unused", "air.raster_order_group", "air.indirect_argument",
   };
   for (unsigned i = 0; i < (desc ? desc->num_ops : 0); i++) {
      const char *s = md_str(desc, i);
      if (!s || strncmp(s, "air.", 4))
         continue;
      bool known = false;
      for (unsigned k = 0; k < ARRAY_SIZE(plumbing); k++)
         known |= !strcmp(s, plumbing[k]);
      if (!known)
         return s;
   }
   return NULL;
}

/* `air.struct_type_info` of an argument buffer, into a member table.
 *
 * The shape, read off Apple's own output: five fixed fields -- byte offset,
 * size, a flag, the type name, the member name -- and then the key
 * `air.indirect_argument` and a node, which is an ORDINARY resource
 * descriptor. It differs from a direct `air.buffer` / `air.texture` /
 * `air.sampler` argument in one operand, the leading integer, which is the
 * member's number in the set where a direct argument's is its parameter
 * number. So everything needed to bind it is in the vocabulary
 * translate_input has read since the beginning.
 *
 * A member whose key comes BEFORE the five fields is how Apple writes one
 * whose own type is a struct (`!"air.struct_type_info", !N, i32 off, ...`),
 * which in an argument buffer is inline constant data rather than a resource;
 * that falls into the first refusal below, as it must -- the runtime's half of
 * this feature records descriptors against (buffer, offset) and has no bytes
 * to record for a member that is not one.
 */
static bool
argbuf_members(struct air_ctx *c, const struct air_md *sti, const struct air_type *st,
               struct air_argbuf *ab)
{
   unsigned n = 0;
   for (unsigned i = 0; i < sti->num_ops; n++) {
      uint64_t off = 0, msize = 0, flag = 0;
      const char *mtype = md_str(sti, i + 3), *mname = md_str(sti, i + 4);
      if (!md_int(sti, i, &off) || !md_int(sti, i + 1, &msize) ||
          !md_int(sti, i + 2, &flag) || !mtype || !mname) {
         const char *key = md_str(sti, i);
         return air_error(c, "interface: member %u of the argument buffer %s is "
                             "described by %s and not by five fields and a descriptor",
                          n, ab->name ? ab->name : "unnamed",
                          key ? key : "something this translator cannot read");
      }

      const char *key = md_str(sti, i + 5);
      const struct air_md *desc = NULL;
      if (key && !strcmp(key, "air.indirect_argument") && i + 6 < sti->num_ops &&
          sti->ops[i + 6] && sti->ops[i + 6]->kind == AIR_MD_NODE)
         desc = sti->ops[i + 6];
      if (!desc)
         return air_error(c, "interface: member %s of the argument buffer %s is followed "
                             "by %s and not by an air.indirect_argument descriptor",
                          mname, ab->name ? ab->name : "unnamed", key ? key : "nothing");
      i += 7;

      /* A set inside a set. The member's descriptor would have a member table
       * of its own, reached through a pointer LOADED out of this one and then
       * walked -- which is the general pointer model and not this one.
       */
      if (md_key(desc, "air.indirect_buffer") >= 0)
         return air_error(c, "interface: member %s of the argument buffer %s is itself an "
                             "argument buffer", mname, ab->name ? ab->name : "unnamed");

      bool is_buffer = md_key(desc, "air.buffer") >= 0;
      bool is_texture = md_key(desc, "air.texture") >= 0;
      bool is_sampler = md_key(desc, "air.sampler") >= 0;
      if (is_buffer + is_texture + is_sampler != 1) {
         const char *what = descriptor_kind_key(desc);
         return air_error(c, "interface: member %s of the argument buffer %s is %s, and "
                             "this frontend binds a buffer, a texture or a sampler",
                          mname, ab->name ? ab->name : "unnamed",
                          is_buffer + is_texture + is_sampler > 1
                             ? "more than one kind at once"
                             : what ? what : "a kind this translator does not know");
      }

      int mli = md_key(desc, "air.location_index");
      uint64_t mid = 0, mspan = 1;
      if (mli < 0 || !md_int(desc, mli + 1, &mid))
         return air_error(c, "interface: member %s of the argument buffer %s has no "
                             "air.location_index", mname,
                          ab->name ? ab->name : "unnamed");
      /* An ARRAY of descriptors in one member: the shader could then pick one
       * at run time, which no resolution can do. Every one of Resident Evil
       * 4's 82 048 members spans exactly one index, so this is a guard on a
       * shape not yet seen rather than a gap with modules behind it.
       */
      if (md_int(desc, mli + 2, &mspan) && mspan != 1)
         return air_error(c, "interface: member %s of the argument buffer %s spans %u "
                             "descriptor indices", mname,
                          ab->name ? ab->name : "unnamed", (unsigned)mspan);

      /* against the module's own struct type */
      if (n >= st->num_members)
         return air_error(c, "interface: the argument buffer %s declares more members "
                             "than the %u its struct type has",
                          ab->name ? ab->name : "unnamed", st->num_members);
      const struct air_type *mt = st->members[n];
      uint64_t tyoff = air_struct_member_offset(c->m, st, n);
      uint64_t tysize = air_type_alloc_size(c->m, mt);
      if (tyoff != off || tysize != msize)
         return air_error(c, "interface: member %s of the argument buffer %s is %u bytes "
                             "at byte %u, and the module's struct type puts %u bytes "
                             "there at %u", mname, ab->name ? ab->name : "unnamed",
                          (unsigned)msize, (unsigned)off, (unsigned)tysize,
                          (unsigned)tyoff);

      enum air_resource_kind rk;
      unsigned addrspace;
      bool read = md_key(desc, "air.read") >= 0 || md_key(desc, "air.read_write") >= 0 ||
                  md_key(desc, "air.sample") >= 0;
      bool write = md_key(desc, "air.write") >= 0 || md_key(desc, "air.read_write") >= 0;

      if (is_buffer) {
         /* The member IS the pointer, and its address space is the only thing
          * that says whether the descriptor is a constant buffer or a device
          * one. A frontend that reused the direct-argument path unchanged
          * would read air.address_space, find none, and refuse at "a buffer in
          * address space 0" -- which is the better of the two ways to be
          * wrong.
          */
         if (mt->kind != AIR_TYPE_POINTER || (mt->addrspace != 1 && mt->addrspace != 2))
            return air_error(c, "interface: the buffer member %s of the argument buffer "
                                "%s is not a device or constant pointer in the module's "
                                "struct type", mname, ab->name ? ab->name : "unnamed");
         addrspace = mt->addrspace;
         rk = mt->addrspace == 1 ? AIR_RESOURCE_DEVICE_BUFFER : AIR_RESOURCE_CONSTANT_BUFFER;
      } else {
         /* A texture or a sampler arrives as the one-field `metal::texture2d`
          * / `metal::sampler` wrapper the CoreImage stitched functions take
          * (section 7.8), here as a struct member instead of a parameter and
          * with the handle LOADED rather than passed. Keyed on Apple's own
          * name, as the library wrapper is: "a struct with one pointer in it"
          * would quietly accept anything shaped alike.
          */
         if (mt->kind != AIR_TYPE_STRUCT || !mt->name ||
             strncmp(mt->name, "struct.metal::", 14) || mt->num_members != 1 ||
             mt->members[0]->kind != AIR_TYPE_POINTER)
            return air_error(c, "interface: the %s member %s of the argument buffer %s is "
                                "not one of Apple's one-field metal:: wrappers in the "
                                "module's struct type", is_sampler ? "sampler" : "texture",
                             mname, ab->name ? ab->name : "unnamed");
         addrspace = mt->members[0]->addrspace;
         rk = is_sampler ? AIR_RESOURCE_SAMPLER
                         : write ? AIR_RESOURCE_IMAGE : AIR_RESOURCE_TEXTURE;
      }

      ab->members = reralloc(c->mem_ctx, ab->members, struct air_argbuf_member, n + 1);
      ab->members[n] = (struct air_argbuf_member) {
         .offset = off, .kind = rk, .metal_id = (unsigned)mid, .index = ~0u,
         .addrspace = addrspace, .read = read, .write = write,
         .name = mname, .type_name = mtype, .node = desc,
      };
      ab->num_members = n + 1;
   }

   if (n != st->num_members)
      return air_error(c, "interface: the argument buffer %s declares %u members and its "
                          "struct type has %u", ab->name ? ab->name : "unnamed", n,
                       st->num_members);
   return true;
}

/* Metal's argument buffer: `air.indirect_buffer`, one struct of descriptors
 * bound at one buffer index, which is how a Vulkan descriptor set reaches
 * Metal through SPIRV-Cross and how an MSL `[[id(n)]]` struct reaches it from
 * Metal itself. 7 620 of Resident Evil 4's 7 879 modules have one and 0 of
 * iOS 16.5's 671 do, so this is the one interface word that is invisible from
 * Apple's own libraries and is 97% of a game (docs/air.md section 8.2).
 *
 * The parameter does not become a buffer to read: it becomes a pointer of its
 * own class, and the member table built here is what a load through it
 * resolves against (argbuf_load). No address, no descriptor indirection, and
 * nothing of the `32bit_index_offset` model the rest of the frontend is built
 * on changes.
 */
static bool
translate_argument_buffer(struct air_ctx *c, const struct air_md *node, unsigned param)
{
   const char *name = md_key_str(node, "air.arg_name");
   const char *tn = md_key_str(node, "air.arg_type_name");

   int li = md_key(node, "air.location_index");
   uint64_t set_index = 0, span = 1, size = 0;
   if (li < 0 || !md_int(node, li + 1, &set_index))
      return air_error(c, "interface: an argument buffer (%s) with no air.location_index",
                       name ? name : "unnamed");
   if (md_int(node, li + 2, &span) && span != 1)
      return air_error(c, "interface: an argument buffer (%s) spanning %u buffer indices",
                       name ? name : "unnamed", (unsigned)span);
   md_key_int(node, "air.buffer_size", &size);

   const struct air_md *sti = md_key_node(node, "air.struct_type_info");
   if (!sti)
      return air_error(c, "interface: an argument buffer (%s) with no "
                          "air.struct_type_info, so nothing says what is in it",
                       name ? name : "unnamed");

   const struct air_type *st = NULL;
   if (tn) {
      char *sname = ralloc_asprintf(c->mem_ctx, "struct.%s", tn);
      st = named_struct(c->m, sname);
   }
   if (!st)
      return air_error(c, "interface: an argument buffer (%s) whose struct type %s the "
                          "module does not declare, so its members' address spaces "
                          "cannot be read", name ? name : "unnamed", tn ? tn : "(unnamed)");

   /* Two sets at one Metal buffer index would have one record at draw time and
    * two sets of members wanting it. */
   for (unsigned i = 0; i < c->num_argbufs; i++)
      if (c->argbufs[i].metal_index == set_index)
         return air_error(c, "interface: two argument buffers at buffer index %u (%s and "
                             "%s)", (unsigned)set_index,
                          c->argbufs[i].name ? c->argbufs[i].name : "unnamed",
                          name ? name : "unnamed");

   c->argbufs = reralloc(c->mem_ctx, c->argbufs, struct air_argbuf, c->num_argbufs + 1);
   struct air_argbuf *ab = &c->argbufs[c->num_argbufs];
   *ab = (struct air_argbuf) {
      .metal_index = (unsigned)set_index, .size = (unsigned)size, .param = param,
      .name = name, .type_name = tn,
   };
   if (!argbuf_members(c, sti, st, ab))
      return false;
   /* eight bytes per member is what MTLArgumentEncoder writes and what the
    * runtime's encodedLength has to answer; a set whose declared size is not
    * that is a layout this frontend has not seen */
   if (size != 8ull * ab->num_members)
      return air_error(c, "interface: the argument buffer %s is %u bytes with %u members, "
                          "and this frontend knows the eight-bytes-per-member layout "
                          "only", name ? name : "unnamed", (unsigned)size,
                       ab->num_members);

   struct air_ptr p = { .class = AIR_PTR_ARGBUF, .binding = c->num_argbufs++ };
   c->params[param] = air_val_ptr(c, p);
   return true;
}

/* The flat per-kind index of every member of every argument buffer, and one
 * air_resource each.
 *
 * Why this is a decision and not a transcription: a member's own
 * `air.location_index` is Metal's `[[id(n)]]`, which is per set, so set 0's
 * member 0 and set 1's member 0 both say 0 and 237 of Resident Evil 4's
 * modules have two sets. One counter per kind in (set, member) order gives
 * each member a binding of its own, and `argbuf_set` / `argbuf_id` on the
 * resource keep the Metal name the application uses -- the runtime binds by
 * the first and the application names by the second.
 *
 * The counters start above the highest index a DIRECT argument of that kind
 * already took, so a member and an argument cannot land in one Gallium slot.
 * None of Resident Evil 4's 7 620 modules mixes the two -- those shaders have
 * no direct resources at all -- so this is the part of the allocation nothing
 * in reach exercises, and it is here because the collision it prevents would
 * be a draw over the wrong resource rather than an error.
 *
 * Called after every input is translated, so that the direct arguments are all
 * known, and before plan_globals, so that a shader's own `constexpr sampler`
 * still lands after the samplers the API binds.
 */
static void
allocate_argbuf_indices(struct air_ctx *c)
{
   unsigned next_buffer = 0, next_texture = 0, next_sampler = 0;
   for (unsigned i = 0; i < c->info->num_resources; i++) {
      const struct air_resource *r = &c->info->resources[i];
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER:
         next_buffer = MAX2(next_buffer, r->index + 1);
         break;
      case AIR_RESOURCE_TEXTURE:
      case AIR_RESOURCE_IMAGE:
         next_texture = MAX2(next_texture, r->index + 1);
         break;
      case AIR_RESOURCE_SAMPLER:
         next_sampler = MAX2(next_sampler, r->index + 1);
         break;
      default:
         break;
      }
   }

   for (unsigned s = 0; s < c->num_argbufs; s++) {
      struct air_argbuf *ab = &c->argbufs[s];
      for (unsigned k = 0; k < ab->num_members; k++) {
         struct air_argbuf_member *m = &ab->members[k];
         switch (m->kind) {
         case AIR_RESOURCE_CONSTANT_BUFFER:
         case AIR_RESOURCE_DEVICE_BUFFER:
            m->index = next_buffer++;
            break;
         case AIR_RESOURCE_TEXTURE:
         case AIR_RESOURCE_IMAGE:
            m->index = next_texture++;
            break;
         default:
            m->index = next_sampler++;
            break;
         }
         struct air_resource *r = add_resource(c, m->kind, m->index, 0, m->read, m->write,
                                               ab->param, m->node);
         if (!r)
            return;   /* add_resource has said why */
         r->argbuf_set = ab->metal_index;
         r->argbuf_id = m->metal_id;
      }
   }
}

/* A load through an argument-buffer pointer RESOLVES instead of loading: the
 * byte offset names a member, and the member's descriptor names a binding.
 *
 * Keying on the byte offset rather than on the member number is what makes the
 * three shapes SPIRV-Cross emits one case. A buffer member is the pointer
 * itself; a texture or sampler member is a one-field wrapper, and the
 * `getelementptr` into that wrapper adds zero bytes -- so the texture shape
 * resolves by the same lookup as the buffer shape, with nothing special about
 * it and no second path to keep right.
 */
static struct air_val *
argbuf_load(struct air_ctx *c, struct air_ptr ptr, const struct air_type *type)
{
   const struct air_argbuf *ab = &c->argbufs[ptr.binding];
   const char *abname = ab->name ? ab->name : "unnamed";

   uint64_t off = 0;
   if (ptr.offset) {
      if (!nir_src_is_const(nir_src_for_ssa(ptr.offset))) {
         air_error(c, "instruction: a load through the argument buffer %s at an offset "
                      "that is not constant, which is a descriptor chosen at run time",
                   abname);
         return NULL;
      }
      off = nir_src_as_uint(nir_src_for_ssa(ptr.offset));
   }

   const struct air_argbuf_member *m = NULL;
   for (unsigned i = 0; i < ab->num_members; i++)
      if (ab->members[i].offset == off)
         m = &ab->members[i];
   if (!m) {
      air_error(c, "instruction: a load from byte %u of the argument buffer %s, which "
                   "declares no member there", (unsigned)off, abname);
      return NULL;
   }

   /* A number read out of the set rather than a descriptor: Metal's
    * `constantDataAtIndex:`. Every member of this set is a resource -- that is
    * what argbuf_members checked -- so this is a load of a descriptor's bytes,
    * which are the runtime's 8-byte handle and mean nothing to a driver that
    * binds by index.
    */
   if (type->kind != AIR_TYPE_POINTER) {
      air_error(c, "instruction: a load of a value out of the argument buffer %s, whose "
                   "member %s at byte %u is a resource and has no bytes to read",
                abname, m->name ? m->name : "unnamed", (unsigned)off);
      return NULL;
   }

   /* The address space of the pointer the shader LOADS, against the one the
    * module's struct type declares for that member. The two come from
    * different records -- the load instruction's own result type and the
    * module's type table -- and either one alone would bind a constant buffer
    * as a device buffer without a word if it were wrong.
    */
   if (type->addrspace != m->addrspace) {
      air_error(c, "instruction: a pointer in address space %u loaded from member %s of "
                   "the argument buffer %s, which the module's struct type puts in "
                   "address space %u", type->addrspace, m->name ? m->name : "unnamed",
                abname, m->addrspace);
      return NULL;
   }

   struct air_ptr p = { .binding = m->index, .pointee = type->elem };
   switch (m->kind) {
   case AIR_RESOURCE_CONSTANT_BUFFER: p.class = AIR_PTR_UBO; break;
   case AIR_RESOURCE_DEVICE_BUFFER:   p.class = AIR_PTR_SSBO; break;
   case AIR_RESOURCE_SAMPLER:         p.class = AIR_PTR_SAMPLER; break;
   case AIR_RESOURCE_IMAGE:
      p.class = AIR_PTR_TEXTURE;
      p.is_image = true;
      break;
   default:
      p.class = AIR_PTR_TEXTURE;
      break;
   }
   return air_val_ptr(c, p);
}

/*
 * (12-06, W8) RESOURCE INDICES COMPUTED FROM FUNCTION CONSTANTS -- the idea of oosexgang/hakios-xnu-kernel common
 * 80dfcc2e: "AIR front end: resource indices computed from function constants" (written there for the plug-in's copy
 * of the frontend, which folds the globals as it translates; ours has no such folding, so this works them out on the
 * AIR instead). VideoToolbox's VTMTSComputeFunction1x1 and kin name each of their textures by
 * `!"air.location_index", ptr addrspace(2) @__metal_implicit_attr_int_expr_N`: a program-scope variable the module's
 * air.static_init computes from the pipeline's function constants, not a number. md_key_int read no number there,
 * so every such texture was bound at index 0 IN SILENCE -- harmless only while every module that does it was
 * refused for something else (all 15 of the iOS 16.5 image's were), and wrong the moment one was not.
 *
 * Boot-arg metal_fc_locations=1 (HAKIOS_AIR_FC_LOCATIONS=1 in a host build) works the index out: the static
 * initializers are run on the constants here (fc_evaluate, a small interpreter of their integer arithmetic,
 * compares, selects, branches, switches and phis), and the resource takes the value the global is left with; one
 * whose argument's air.function_constant predicate comes out false is no resource at all (VideoToolbox gives ~0 to
 * every texture a transfer does not use). An index the initializers do not decide is refused by name. Off (the
 * default): such a resource is refused by name instead of bound at 0 -- nothing that translated before has one in
 * the corpus, and a module that would newly translate is never misbound. Asked once.
 */
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
bool
air_fc_locations_enabled(void)
{
   static int on = -1;
   if (on < 0) {
      const char *e = getenv("HAKIOS_AIR_FC_LOCATIONS");
      on = e != NULL && e[0] == '1';
#ifdef __APPLE__
      char args[1100] = "";
      size_t len = sizeof(args) - 1;
      if (!on && sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0)
         on = strstr(args, "metal_fc_locations=1") != NULL;
#endif
   }
   return on != 0;
}

/*
 * (W10 P3.5) Boot-arg metal_simd32=1 (HAKIOS_AIR_SIMD32=1 in a host build), off by default: METAL'S 32-LANE
 * SIMD-GROUP IN EVERY KERNEL, exactly -- the group a 32-lane cluster of the Adreno's 64- or 128-lane wave, every
 * SIMD-group function taken over that cluster (air_intrinsics.c "metal_simd32"), so that a kernel with 32 written
 * into it (Core Image's _ci_writeSIMD_420, ACT's icp_pass_*: tools/air/ci/simd-audit.py) is right, and
 * threadExecutionWidth says 32 and is true. Off, a kernel's SIMD-group is the wave (air.get_simd_width reads 64 or
 * 128). HAKIOS_AIR_SIMD32_LANES=4, 8 or 16 (tests) makes the cluster that wide: llvmpipe's SIMD-group is 4 to 16
 * lanes, and the model's arithmetic is the same at any power of two (tools/air/kernelchecks.py runs it at 4 inside
 * llvmpipe's 8). The cluster's width, 0 when off. Asked once.
 */
unsigned
air_simd32_width(void)
{
   static int width = -1;
   if (width < 0) {
      const char *e = getenv("HAKIOS_AIR_SIMD32");
      bool on = e != NULL && e[0] == '1';
#ifdef __APPLE__
      char args[1100] = "";
      size_t len = sizeof(args) - 1;
      /* (12-10) on the phone a DEFAULT now (metal.simd2 passes at width 32 everywhere): metal_simd32=0 turns it off;
       * HAKIOS_AIR_SIMD32 set decides either way (the host builds CI runs keep their env-only behaviour) */
      if (e == NULL) {
         on = true;
         if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0)
            for (const char *at = strstr(args, "metal_simd32=0"); at; at = strstr(at + 1, "metal_simd32=0"))
               if ((at == args || at[-1] == ' ') && (at[14] == '\0' || at[14] == ' '))
                  on = false;
      }
#endif
      const char *l = getenv("HAKIOS_AIR_SIMD32_LANES");
      unsigned w = l && (!strcmp(l, "4") || !strcmp(l, "8") || !strcmp(l, "16")) ? (unsigned)atoi(l) : 32;
      width = on ? (int)w : 0;
   }
   return (unsigned)width;
}

static int function_constant_index(struct air_ctx *c, const struct air_global *g);

/* the global a value is, through constant casts (a bitcast or addrspacecast of it), as its index; or -1 */
static int
fc_global_of(const struct air_module *m, const struct air_value *v)
{
   for (unsigned depth = 0; v && depth < 8; depth++) {
      if (v->kind == AIR_VALUE_GLOBAL) {
         for (unsigned g = 0; g < m->num_globals; g++)
            if (&m->globals[g]->base == v)
               return (int)g;
         return -1;
      }
      const struct air_constant *k = air_value_as_constant(v);
      if (!k || k->ckind != AIR_CONST_EXPR || k->expr_op != AIR_OP_CAST || k->num_operands != 1)
         return -1;
      v = k->operands[0];
   }
   return -1;
}

/* the global metadata operand I names (`ptr addrspace(2) @g`), as its index; or -1 */
static int
md_op_global(const struct air_module *m, const struct air_md *node, unsigned i)
{
   if (!node || i >= node->num_ops || !node->ops[i] || node->ops[i]->kind != AIR_MD_VALUE)
      return -1;
   return fc_global_of(m, node->ops[i]->value);
}

static unsigned
fc_bits(const struct air_type *t)
{
   unsigned b = t && t->kind == AIR_TYPE_INT ? t->bits : 0;
   return b >= 1 && b <= 64 ? b : 0;
}

static uint64_t
fc_mask(unsigned bits, uint64_t v)
{
   return bits >= 64 ? v : v & ((1ull << bits) - 1);
}

static int64_t
fc_sext(unsigned bits, uint64_t v)
{
   return bits >= 64 ? (int64_t)v : (int64_t)(v << (64 - bits)) >> (64 - bits);
}

/* (2026-12-14, S2.5) the bits a value of type t takes when it is carried as one word: an integer's, or a vector of
 * integers of at most 64 bits in all, component i at bit i x its width (the memcpy of it, as a vector function
 * constant is packed); 0 for anything else. Loads, stores, selects and phis carry such words; arithmetic stays on
 * integers (fc_bits) */
static unsigned
fc_vbits(const struct air_type *t)
{
   if (t && t->kind == AIR_TYPE_VECTOR && t->elem && t->elem->kind == AIR_TYPE_INT && t->elem->bits >= 8 &&
       t->count * t->elem->bits <= 64)
      return (unsigned)(t->count * t->elem->bits);
   return fc_bits(t);
}

/* (S2.5) a constant as such a word: an integer, zeroinitializer, or a vector of integers */
static bool
fc_const_word(const struct air_value *v, uint64_t *out)
{
   uint64_t u;
   if (air_const_uint(v, &u)) {
      unsigned bits = fc_bits(v->type);
      *out = bits ? fc_mask(bits, u) : u;
      return true;
   }
   unsigned vb = fc_vbits(v ? v->type : NULL);
   const struct air_constant *k = vb ? air_value_as_constant(v) : NULL;
   if (!k)
      return false;
   if (k->ckind == AIR_CONST_NULL) {
      *out = 0;
      return true;
   }
   unsigned eb = v->type->kind == AIR_TYPE_VECTOR ? v->type->elem->bits : 0;
   if (eb && k->ckind == AIR_CONST_DATA && k->data && k->num_elems == v->type->count) {
      uint64_t w = 0;
      for (unsigned i = 0; i < k->num_elems; i++)
         w |= fc_mask(eb, k->data[i]) << (i * eb);
      *out = w;
      return true;
   }
   if (eb && k->ckind == AIR_CONST_AGGREGATE && k->num_elems == v->type->count) {
      uint64_t w = 0, e;
      for (unsigned i = 0; i < k->num_elems; i++) {
         if (!air_const_uint(k->elems[i], &e))
            return false;
         w |= fc_mask(eb, e) << (i * eb);
      }
      *out = w;
      return true;
   }
   return false;
}

/* (S2.5) the byte offset a GEP of constant indices over `src` moves its base by; false when an index is not a
 * constant or a type is not one walked here */
static bool
gep_const_offset(struct air_ctx *c, const struct air_type *src, struct air_value *const *idx, unsigned n,
                 uint64_t *off)
{
   uint64_t o = 0, x;
   const struct air_type *t = src;
   if (!src)
      return false;
   for (unsigned i = 0; i < n; i++) {
      if (!air_const_uint(idx[i], &x))
         return false;
      if (i == 0) {
         o += x * air_type_alloc_size(c->m, src);
         continue;
      }
      if (t && t->kind == AIR_TYPE_STRUCT && x < t->num_members) {
         o += air_struct_member_offset(c->m, t, (unsigned)x);
         t = t->members[x];
      } else if (t && t->kind == AIR_TYPE_ARRAY && t->elem) {
         o += x * air_type_alloc_size(c->m, t->elem);
         t = t->elem;
      } else if (t && t->kind == AIR_TYPE_VECTOR && t->elem) {
         o += x * DIV_ROUND_UP(air_type_bit_size(t->elem), 8);
         t = t->elem;
      } else {
         return false;
      }
   }
   *off = o;
   return true;
}

static bool body_known(struct air_ctx *c, const struct air_value *v, uint64_t *out, unsigned depth);

/* (S2.5) the global (its index) and the byte offset in it an address names: the global, or one through pointer
 * casts and GEPs of constant indices -- constant expressions, and with `body` instructions too (a select the
 * pipeline's constants decide taken: body_known); false otherwise */
static bool
fc_place(struct air_ctx *c, const struct air_value *v, bool body, int *g, uint64_t *off)
{
   uint64_t total = 0, o, s;
   for (unsigned depth = 0; v && depth < 12; depth++) {
      if (v->kind == AIR_VALUE_GLOBAL) {
         *g = fc_global_of(c->m, v);
         *off = total;
         return *g >= 0;
      }
      const struct air_constant *k = air_value_as_constant(v);
      if (k && k->ckind == AIR_CONST_EXPR && k->expr_op == AIR_OP_CAST && k->num_operands == 1) {
         v = k->operands[0];
         continue;
      }
      if (k && k->ckind == AIR_CONST_EXPR && k->expr_op == AIR_OP_GEP && k->num_operands >= 1) {
         if (!gep_const_offset(c, k->src_type, k->operands + 1, k->num_operands - 1, &o))
            return false;
         total += o;
         v = k->operands[0];
         continue;
      }
      if (!body || v->kind != AIR_VALUE_INSTRUCTION)
         return false;
      const struct air_inst *in = (const struct air_inst *)v;
      if (in->op == AIR_OP_CAST && in->num_operands == 1 && in->operands[0]->type &&
          in->operands[0]->type->kind == AIR_TYPE_POINTER) {
         v = in->operands[0];
      } else if (in->op == AIR_OP_SELECT && in->num_operands == 3 && body_known(c, in->operands[0], &s, 0)) {
         v = in->operands[s & 1 ? 1 : 2];
      } else if (in->op == AIR_OP_GEP && in->num_operands >= 1) {
         if (!gep_const_offset(c, in->aux_type, in->operands + 1, in->num_operands - 1, &o))
            return false;
         total += o;
         v = in->operands[0];
      } else {
         return false;
      }
   }
   return false;
}

/* (S2.5) a global's bytes as the static initializers leave them (made the first time: from its initializer when that
 * is zeroinitializer or an integer, otherwise none known); NULL for one too large to keep (4 KiB) */
static struct air_fc_global *
fc_image(struct air_ctx *c, int g)
{
   struct air_fc_global *fg = &c->fc_globals[g];
   if (fg->img)
      return fg;
   if (fg->no_img)
      return NULL;
   const struct air_global *gl = c->m->globals[g];
   uint64_t size = air_type_alloc_size(c->m, gl->value_type), u;
   if (!size || size > 4096) {
      fg->no_img = true;
      return NULL;
   }
   fg->img = rzalloc_array(c->mem_ctx, uint8_t, size);
   fg->img_known = rzalloc_array(c->mem_ctx, uint8_t, size);
   fg->img_size = (unsigned)size;
   const struct air_constant *k = gl->init ? air_value_as_constant(gl->init) : NULL;
   if (k && k->ckind == AIR_CONST_NULL) {
      memset(fg->img_known, 1, size);
   } else if (gl->init && size <= 8 && air_const_uint(gl->init, &u)) {
      memcpy(fg->img, &u, size);
      memset(fg->img_known, 1, size);
   }
   return fg;
}

/* what a global holds after the static initializers: a function constant's value, what they stored, or its
 * initializer; false when that is not known */
static bool
fc_global_value(struct air_ctx *c, int g, uint64_t *out)
{
   const struct air_global *gl = c->m->globals[g];
   unsigned bits = fc_vbits(gl->value_type);   /* (S2.5: a vector function constant too) */
   if (!bits)
      return false;
   if (gl->externally_initialized) {
      int idx = function_constant_index(c, gl);
      for (unsigned i = 0; idx >= 0 && c->options && i < c->options->num_constants; i++) {
         if (c->options->constants[i].index == (unsigned)idx) {
            *out = fc_mask(bits, c->options->constants[i].bits);
            return true;
         }
      }
      return false;
   }
   if (!c->fc_globals || c->fc_failed || c->fc_globals[g].poisoned)
      return false;
   if (c->fc_globals[g].known) {
      *out = c->fc_globals[g].v;
      return true;
   }
   uint64_t u;
   if (gl->init && air_const_uint(gl->init, &u)) {
      *out = fc_mask(bits, u);
      return true;
   }
   return false;
}

/* a value of the static initializer being run: a constant, or one it computed (vals); false when not known */
static bool
fc_value(struct air_ctx *c, struct hash_table *vals, const struct air_value *v, uint64_t *out)
{
   if (fc_const_word(v, out))   /* (S2.5: zeroinitializer and small integer vectors too) */
      return true;
   struct hash_entry *e = _mesa_hash_table_search(vals, v);
   if (!e)
      return false;
   *out = *(const uint64_t *)e->data;
   return true;
}

static void
fc_set(struct hash_table *vals, const struct air_inst *in, uint64_t v)
{
   uint64_t *slot = ralloc(vals, uint64_t);
   *slot = fc_mask(fc_bits(in->base.type) ? fc_bits(in->base.type) : 64, v);
   _mesa_hash_table_insert(vals, in, slot);
}

/* one air.static_init function, run on the constants; false when a branch it takes is not known */
static bool
fc_run(struct air_ctx *c, const struct air_function *f)
{
   struct hash_table *vals = _mesa_pointer_hash_table_create(NULL);
   const struct air_block *b = f->num_blocks ? &f->blocks[0] : NULL, *prev = NULL;
   unsigned steps = 0;
   bool ok = false;

   while (b) {
      const struct air_block *next = NULL;
      bool leave = false;
      for (unsigned k = 0; k < b->num_insts && !leave; k++) {
         const struct air_inst *in = b->insts[k];
         uint64_t x = 0, y = 0, z = 0;
         unsigned bits = fc_bits(in->base.type);
         if (++steps > (1u << 16))
            goto out;   /* (a loop the constants do not end: nothing in an initializer seen is one) */
         switch (in->op) {
         case AIR_OP_PHI:
            for (unsigned i = 0; i < in->num_operands && i < in->num_targets; i++) {
               if (in->targets[i] == prev) {
                  if (fc_value(c, vals, in->operands[i], &x))
                     fc_set(vals, in, x);
                  break;
               }
            }
            break;
         case AIR_OP_BINOP: {
            if (!bits || in->num_operands != 2)
               break;
            bool kx = fc_value(c, vals, in->operands[0], &x), ky = fc_value(c, vals, in->operands[1], &y);
            /* (2026-12-14, S2.5) one side decides an and / an or alone: `defined(fc) && fc != 0` with fc undefined
             * (CoreAnimation's vry_has_texcoord0A), `fc_generic || ...` with fc_generic set */
            if (kx != ky && (in->sub == AIR_BINOP_AND || in->sub == AIR_BINOP_OR)) {
               uint64_t k = kx ? x : y, all = fc_mask(bits, ~0ull);
               if (in->sub == AIR_BINOP_AND && fc_mask(bits, k) == 0)
                  fc_set(vals, in, 0);
               else if (in->sub == AIR_BINOP_OR && fc_mask(bits, k) == all)
                  fc_set(vals, in, all);
               break;
            }
            if (!kx || !ky)
               break;
            int64_t sx = fc_sext(bits, x), sy = fc_sext(bits, y);
            bool have = true;
            switch (in->sub) {
            case AIR_BINOP_ADD: z = x + y; break;
            case AIR_BINOP_SUB: z = x - y; break;
            case AIR_BINOP_MUL: z = x * y; break;
            case AIR_BINOP_UDIV: have = y != 0; z = have ? x / y : 0; break;
            case AIR_BINOP_UREM: have = y != 0; z = have ? x % y : 0; break;
            case AIR_BINOP_SDIV: have = sy != 0 && !(sy == -1 && sx == INT64_MIN); z = have ? (uint64_t)(sx / sy) : 0; break;
            case AIR_BINOP_SREM: have = sy != 0 && !(sy == -1 && sx == INT64_MIN); z = have ? (uint64_t)(sx % sy) : 0; break;
            case AIR_BINOP_SHL: have = y < bits; z = have ? x << y : 0; break;
            case AIR_BINOP_LSHR: have = y < bits; z = have ? x >> y : 0; break;
            case AIR_BINOP_ASHR: have = y < bits; z = have ? (uint64_t)(sx >> y) : 0; break;
            case AIR_BINOP_AND: z = x & y; break;
            case AIR_BINOP_OR: z = x | y; break;
            case AIR_BINOP_XOR: z = x ^ y; break;
            default: have = false; break;
            }
            if (have)
               fc_set(vals, in, z);
            break;
         }
         case AIR_OP_CAST: {
            unsigned from = in->num_operands == 1 ? fc_bits(in->operands[0]->type) : 0;
            if (!bits || !from || !fc_value(c, vals, in->operands[0], &x))
               break;
            if (in->sub == AIR_CAST_TRUNC || in->sub == AIR_CAST_ZEXT || (in->sub == AIR_CAST_BITCAST && from == bits))
               fc_set(vals, in, x);
            else if (in->sub == AIR_CAST_SEXT)
               fc_set(vals, in, (uint64_t)fc_sext(from, x));
            break;
         }
         case AIR_OP_CMP: {
            unsigned w = in->num_operands == 2 ? fc_bits(in->operands[0]->type) : 0;
            if (!w || !fc_value(c, vals, in->operands[0], &x) || !fc_value(c, vals, in->operands[1], &y))
               break;
            int64_t sx = fc_sext(w, x), sy = fc_sext(w, y);
            bool r, have = true;
            switch (in->sub) {
            case AIR_ICMP_EQ: r = x == y; break;
            case AIR_ICMP_NE: r = x != y; break;
            case AIR_ICMP_UGT: r = x > y; break;
            case AIR_ICMP_UGE: r = x >= y; break;
            case AIR_ICMP_ULT: r = x < y; break;
            case AIR_ICMP_ULE: r = x <= y; break;
            case AIR_ICMP_SGT: r = sx > sy; break;
            case AIR_ICMP_SGE: r = sx >= sy; break;
            case AIR_ICMP_SLT: r = sx < sy; break;
            case AIR_ICMP_SLE: r = sx <= sy; break;
            default: r = false; have = false; break;
            }
            if (have)
               fc_set(vals, in, r);
            break;
         }
         case AIR_OP_SELECT:
            /* condition first (the reader's order) */
            if (in->num_operands == 3 && fc_value(c, vals, in->operands[0], &x) &&
                fc_value(c, vals, in->operands[x & 1 ? 1 : 2], &y))
               fc_set(vals, in, y);
            break;
         case AIR_OP_FREEZE:
            if (in->num_operands == 1 && fc_value(c, vals, in->operands[0], &x))
               fc_set(vals, in, x);
            break;
         case AIR_OP_LOAD: {
            int g = in->num_operands == 1 ? fc_global_of(c->m, in->operands[0]) : -1;
            /* (S2.5: a vector function constant too, as one word: fc_vbits) */
            if (fc_vbits(in->base.type) && g >= 0 && fc_global_value(c, g, &x))
               fc_set(vals, in, x);
            break;
         }
         case AIR_OP_STORE: {
            /* (2026-12-14, S2.5) and into the global's bytes (fc_image), at the place a constant GEP names: what the
             * body reads of it then is known (body_known), as Metal's specialisation evaluates the initializer.
             * Anything not followed here -- a place or a value not known -- is said in fc_effects_unknown */
            if (in->num_operands == 2) {
               int ig;
               uint64_t ioff, iv;
               unsigned vb = fc_vbits(in->operands[0]->type), nb = DIV_ROUND_UP(vb, 8);
               bool vk = vb && fc_value(c, vals, in->operands[0], &iv);
               struct air_fc_global *fg = vb && fc_place(c, in->operands[1], false, &ig, &ioff) ? fc_image(c, ig)
                                                                                               : NULL;
               if (fg && ioff + nb <= fg->img_size) {
                  if (vk)
                     memcpy(fg->img + ioff, &iv, nb);
                  memset(fg->img_known + ioff, vk, nb);
               }
               if (!fg || ioff + nb > fg->img_size || !vk)
                  c->fc_effects_unknown = true;
            }
            /* value first, then the place; a store anywhere but a global is nothing the indices read */
            int g = in->num_operands == 2 ? fc_global_of(c->m, in->operands[1]) : -1;
            if (g < 0)
               break;
            unsigned gbits = fc_bits(c->m->globals[g]->value_type);
            if (gbits && fc_value(c, vals, in->operands[0], &x)) {
               c->fc_globals[g].known = true;
               c->fc_globals[g].v = fc_mask(gbits, x);
            } else {
               c->fc_globals[g].poisoned = true;
            }
            break;
         }
         case AIR_OP_CALL: {
            const struct air_value *callee = in->num_operands ? in->operands[0] : NULL;
            const char *name = callee && callee->kind == AIR_VALUE_FUNCTION ? callee->name : NULL;
            if (!name) {
               c->fc_effects_unknown = true;   /* (S2.5) */
               break;
            }
            if (!strcmp(name, "air.is_function_constant_defined") && in->num_operands == 2) {
               int g = fc_global_of(c->m, in->operands[1]);
               uint64_t at;
               /* (S2.5) a vector constant is named by a GEP to its first element: `getelementptr (<3 x i8>, ptr
                * @fc_color_opcodes0, i64 0, i64 0)` */
               if (g < 0 && !(fc_place(c, in->operands[1], false, &g, &at) && at == 0))
                  g = -1;
               int idx = g >= 0 && c->m->globals[g]->externally_initialized
                            ? function_constant_index(c, c->m->globals[g]) : -1;
               if (idx < 0)
                  break;
               bool defined = false;
               for (unsigned i = 0; c->options && i < c->options->num_constants; i++)
                  defined |= c->options->constants[i].index == (unsigned)idx;
               fc_set(vals, in, defined);
            } else if (!strncmp(name, "air.normalize_function_constant_predicate", 41) && in->num_operands == 2) {
               if (fc_value(c, vals, in->operands[1], &x))
                  fc_set(vals, in, x != 0);   /* as air_intrinsics.c reads it */
            } else {
               /* (S2.5) a call fc_run does not follow may write what the body reads */
               c->fc_effects_unknown = true;
            }
            break;
         }
         case AIR_OP_BR:
            if (in->num_targets == 1) {
               next = in->targets[0];
            } else if (in->num_targets == 2 && in->num_operands == 1 && fc_value(c, vals, in->operands[0], &x)) {
               next = in->targets[x & 1 ? 0 : 1];
            } else {
               goto out;
            }
            leave = true;
            break;
         case AIR_OP_SWITCH:
            if (!in->num_operands || !in->num_targets || !fc_value(c, vals, in->operands[0], &x))
               goto out;
            next = in->targets[0];
            for (unsigned i = 1; i < in->num_operands && i < in->num_targets; i++) {
               if (fc_value(c, vals, in->operands[i], &y) && y == x) {
                  next = in->targets[i];
                  break;
               }
            }
            leave = true;
            break;
         case AIR_OP_RET:
            ok = true;
            goto out;
         case AIR_OP_UNREACHABLE:
            goto out;
         default:
            break;   /* a value nothing here needs: left unknown */
         }
      }
      if (!leave)
         goto out;   /* (a block without its terminator: not one the reader returns) */
      prev = b;
      b = next;
   }
out:
   ralloc_free(vals);
   return ok;
}

/* the module's static initializers, run once on the pipeline's constants (into c->fc_globals) */
static void
fc_evaluate(struct air_ctx *c)
{
   if (c->fc_evaluated)
      return;
   c->fc_evaluated = true;
   c->fc_globals = rzalloc_array(c->mem_ctx, struct air_fc_global, MAX2(c->m->num_globals, 1));
   for (unsigned i = 0; i < c->m->num_functions && !c->fc_failed; i++) {
      const struct air_function *f = c->m->functions[i];
      if (f->is_declaration || !f->section || strcmp(f->section, "air.static_init") || f->num_args)
         continue;
      if (!fc_run(c, f))
         c->fc_failed = true;
   }
}

/*
 * The index of a resource whose air.location_index names a global (above), into *index; *absent when its argument's
 * air.function_constant predicate comes out false (then it is no resource). True with nothing changed for a resource
 * whose index is a number, as every other module's is; false, with the error said, when the index is computed and
 * cannot be had.
 */
static bool
fc_location(struct air_ctx *c, const struct air_md *node, uint64_t *index, bool *absent)
{
   *absent = false;
   int li = md_key(node, "air.location_index");
   int g = li >= 0 ? md_op_global(c->m, node, (unsigned)li + 1) : -1;
   if (g < 0)
      return true;
   const char *arg = md_key_str(node, "air.arg_name");
   const char *gname = c->m->globals[g]->base.name;
   /* (2026-12-14, S2.5) with a pipeline's own constants (specialize: a fold, metal_fnconst_fold) worked out whatever
    * metal_fc_locations says -- the index is what Metal's specialisation would have made a number; one the static
    * initializers do not decide is refused below, and the fold goes Metal's own way */
   if (!air_fc_locations_enabled() && !(c->options && c->options->specialize))
      return air_error(c, "interface: %s's air.location_index is the value of %s, which the module's "
                          "air.static_init computes from function constants (metal_fc_locations=1 works it out)",
                       arg ? arg : "a resource", gname ? gname : "a global");
   fc_evaluate(c);
   const struct air_md *pn = md_key_node(node, "air.function_constant");
   int pg = pn ? md_op_global(c->m, pn, 0) : -1;
   uint64_t v;
   if (pg >= 0 && fc_global_value(c, pg, &v) && v == 0) {
      *absent = true;
      return true;
   }
   if (!fc_global_value(c, g, &v))
      return air_error(c, "interface: %s's air.location_index is the value of %s, which the module's "
                          "air.static_init does not decide on these function constants",
                       arg ? arg : "a resource", gname ? gname : "a global");
   if (v >= 128)
      return air_error(c, "interface: %s's air.location_index comes to %llu, past the 128 resources of a kind "
                          "Metal has", arg ? arg : "a resource", (unsigned long long)v);
   *index = v;
   return true;
}

/*
 * (2026-12-14, S2.5) A PIPELINE'S OWN CONSTANTS (air_to_nir_options.specialize): whether an argument or a result field
 * that carries an air.function_constant predicate is THERE. Metal's specialisation removes one whose predicate comes
 * out false -- CoreAnimation's uber shaders gate most of theirs (fixed_vert_lph_spc: four varyings, two attributes,
 * two buffers; fixed_frag_lph_cph: its inputs, render targets, buffers, textures and samplers) -- and the stages are
 * linked by the slots of what is left, so a translation that kept them would read buffers nothing binds and put its
 * varyings where the other stage does not look (the phone, 2026-12-14 01:27: icons left out, colours wrong). 1: there
 * (no predicate, or not specialize); 0: left out; -1, with the error said: the module's air.static_init does not decide
 * the predicate on these constants.
 */
static int
fc_gate(struct air_ctx *c, const struct air_md *node)
{
   if (!c->options || !c->options->specialize)
      return 1;
   const struct air_md *pn = md_key_node(node, "air.function_constant");
   if (!pn)
      return 1;
   int pg = md_op_global(c->m, pn, 0);
   uint64_t v;
   fc_evaluate(c);
   if (pg < 0 || !fc_global_value(c, pg, &v)) {
      const char *arg = md_key_str(node, "air.arg_name"), *pred = md_str(pn, 2);
      air_error(c, "interface: %s is there only when %s, which the module's air.static_init does not decide on "
                   "these function constants", arg ? arg : "an argument", pred ? pred : "its predicate");
      return -1;
   }
   if (v == 0)
      c->gated_out++;
   return v != 0;
}

/*
 * (2026-12-14, S2.5) A VALUE OF THE BODY THE PIPELINE'S CONSTANTS DECIDE (air_to_nir_options.specialize): an integer
 * constant; a load of a global the static initializers decided (fc_evaluate) and the body cannot write -- one in the
 * constant address space, declared constant, or a function constant; a function constant's defined-ness; and integer
 * casts, compares, arithmetic, selects and freezes of those. What Metal's specialisation folds before anything else
 * runs. translate_body decides branches and switches by it and AIR_OP_SELECT selects, so that code the constants rule
 * out -- which may use what fc_gate left out, or a form this frontend refuses (fixed_frag_lph_cph's sampler kept in a
 * local) -- is not translated at all. Memoized in c->known; false when not known.
 */
static const uint64_t body_unknown;

static bool
body_known(struct air_ctx *c, const struct air_value *v, uint64_t *out, unsigned depth)
{
   uint64_t u;

   if (!c->options || !c->options->specialize || !v || depth > 64)
      return false;
   if (air_const_uint(v, &u)) {
      unsigned bits = fc_bits(v->type);
      *out = bits ? fc_mask(bits, u) : u;
      return true;
   }
   if (v->kind != AIR_VALUE_INSTRUCTION)
      return false;
   if (!c->known)
      c->known = _mesa_pointer_hash_table_create(c->mem_ctx);
   struct hash_entry *e = _mesa_hash_table_search(c->known, v);
   if (e) {
      if (e->data == &body_unknown)
         return false;
      *out = *(const uint64_t *)e->data;
      return true;
   }

   const struct air_inst *in = (const struct air_inst *)v;
   unsigned bits = fc_bits(in->base.type);
   uint64_t x = 0, y = 0, z = 0;
   bool have = false;

   switch (in->op) {
   case AIR_OP_LOAD: {
      /* (not inside a static initializer, which may read a global before its last store: fc_evaluate knows only
       * the value it is left with) */
      if (c->in_static_init || (c->fn && c->fn->section && !strcmp(c->fn->section, "air.static_init")))
         break;
      /* (S2.5) a whole global, or a field of one at a place a constant GEP names (fc_place): from what the static
       * initializers left in its bytes (fc_image) -- an integer or a vector of them as one word (fc_vbits) */
      unsigned vb = fc_vbits(in->base.type), nb = DIV_ROUND_UP(vb, 8);
      int g;
      uint64_t off;
      if (vb && in->num_operands == 1 && fc_place(c, in->operands[0], true, &g, &off)) {
         const struct air_global *gl = c->m->globals[g];
         if (gl->addrspace == 2 || gl->is_const || gl->externally_initialized) {
            fc_evaluate(c);
            /* (not a variable when the initializers did something fc_run could not follow: fc_effects_unknown) */
            bool trusted = gl->externally_initialized || !c->fc_effects_unknown;
            if (trusted && off == 0 && fc_vbits(gl->value_type) == vb && fc_global_value(c, g, &z)) {
               have = true;
            } else if (trusted && !gl->externally_initialized && !c->fc_failed) {
               struct air_fc_global *fg = fc_image(c, g);
               bool all = fg && off + nb <= fg->img_size;
               for (unsigned i = 0; all && i < nb; i++)
                  all = fg->img_known[off + i];
               if (all) {
                  z = 0;
                  memcpy(&z, fg->img + off, nb);
                  have = true;
               }
            }
         }
      }
      break;
   }
   case AIR_OP_CAST: {
      unsigned from = in->num_operands == 1 ? fc_bits(in->operands[0]->type) : 0;
      if (!bits || !from || !body_known(c, in->operands[0], &x, depth + 1))
         break;
      if (in->sub == AIR_CAST_TRUNC || in->sub == AIR_CAST_ZEXT || (in->sub == AIR_CAST_BITCAST && from == bits)) {
         z = x;
         have = true;
      } else if (in->sub == AIR_CAST_SEXT) {
         z = (uint64_t)fc_sext(from, x);
         have = true;
      }
      break;
   }
   case AIR_OP_CMP: {
      unsigned w = in->num_operands == 2 ? fc_bits(in->operands[0]->type) : 0;
      if (!w || !body_known(c, in->operands[0], &x, depth + 1) || !body_known(c, in->operands[1], &y, depth + 1))
         break;
      int64_t sx = fc_sext(w, x), sy = fc_sext(w, y);
      have = true;
      switch (in->sub) {
      case AIR_ICMP_EQ: z = x == y; break;
      case AIR_ICMP_NE: z = x != y; break;
      case AIR_ICMP_UGT: z = x > y; break;
      case AIR_ICMP_UGE: z = x >= y; break;
      case AIR_ICMP_ULT: z = x < y; break;
      case AIR_ICMP_ULE: z = x <= y; break;
      case AIR_ICMP_SGT: z = sx > sy; break;
      case AIR_ICMP_SGE: z = sx >= sy; break;
      case AIR_ICMP_SLT: z = sx < sy; break;
      case AIR_ICMP_SLE: z = sx <= sy; break;
      default: have = false; break;
      }
      break;
   }
   case AIR_OP_BINOP: {
      if (!bits || in->num_operands != 2)
         break;
      bool kx = body_known(c, in->operands[0], &x, depth + 1), ky = body_known(c, in->operands[1], &y, depth + 1);
      if (kx != ky && (in->sub == AIR_BINOP_AND || in->sub == AIR_BINOP_OR)) {   /* (one side decides it: fc_run) */
         uint64_t k = fc_mask(bits, kx ? x : y), all = fc_mask(bits, ~0ull);
         if (in->sub == AIR_BINOP_AND && k == 0) {
            z = 0;
            have = true;
         } else if (in->sub == AIR_BINOP_OR && k == all) {
            z = all;
            have = true;
         }
         break;
      }
      if (!kx || !ky)
         break;
      have = true;
      switch (in->sub) {
      case AIR_BINOP_ADD: z = x + y; break;
      case AIR_BINOP_SUB: z = x - y; break;
      case AIR_BINOP_MUL: z = x * y; break;
      case AIR_BINOP_AND: z = x & y; break;
      case AIR_BINOP_OR: z = x | y; break;
      case AIR_BINOP_XOR: z = x ^ y; break;
      case AIR_BINOP_SHL: have = y < bits; z = have ? x << y : 0; break;
      case AIR_BINOP_LSHR: have = y < bits; z = have ? x >> y : 0; break;
      default: have = false; break;
      }
      break;
   }
   case AIR_OP_SELECT:
      if (in->num_operands == 3 && bits && body_known(c, in->operands[0], &x, depth + 1))
         have = body_known(c, in->operands[x & 1 ? 1 : 2], &z, depth + 1);
      break;
   case AIR_OP_FREEZE:
      have = in->num_operands == 1 && bits && body_known(c, in->operands[0], &z, depth + 1);
      break;
   case AIR_OP_CALL: {
      const struct air_value *callee = in->num_operands ? in->operands[0] : NULL;
      const char *name = callee && callee->kind == AIR_VALUE_FUNCTION ? callee->name : NULL;
      if (name && !strcmp(name, "air.is_function_constant_defined") && in->num_operands == 2) {
         int g = fc_global_of(c->m, in->operands[1]);
         uint64_t at;
         if (g < 0 && !(fc_place(c, in->operands[1], false, &g, &at) && at == 0))   /* (a vector's: fc_run) */
            g = -1;
         int idx = g >= 0 && c->m->globals[g]->externally_initialized
                      ? function_constant_index(c, c->m->globals[g]) : -1;
         if (idx >= 0) {
            z = 0;
            for (unsigned i = 0; c->options && i < c->options->num_constants; i++)
               z |= c->options->constants[i].index == (unsigned)idx;
            have = true;
         }
      } else if (name && !strncmp(name, "air.normalize_function_constant_predicate", 41) && in->num_operands == 2 &&
                 body_known(c, in->operands[1], &x, depth + 1)) {
         z = x != 0;
         have = true;
      }
      break;
   }
   default:
      break;
   }
   if (have && bits)
      z = fc_mask(bits, z);
   uint64_t *slot = have ? ralloc(c->known, uint64_t) : NULL;
   if (slot)
      *slot = z;
   _mesa_hash_table_insert(c->known, v, slot ? (void *)slot : (void *)&body_unknown);
   if (slot)
      *out = z;
   return slot != NULL;
}

/*
 * (2026-12-14, S2.5) A POINTER LOADED OUT OF A MODULE CONSTANT, with a pipeline's own constants (specialize): the
 * pointer the constant's initializer holds at that place. CoreAnimation's fixed_frag_lph_cph reads its samplers
 * through `select(fc_has_image_0A == 0, @unused_sampler, <a local holding the argument>)`; once the constants decide
 * the select, the `unused_sampler` side is a struct constant holding the address of an inline sampler state, which is
 * what Metal's specialisation folds it to. The address may go through pointer casts, decided selects and one GEP of
 * constant indices whose first is 0. NULL when it is not such a place (the load is translated as before).
 */
static const struct air_value *
pointer_in_constant(struct air_ctx *c, const struct air_value *addr)
{
   const struct air_value *v = addr;
   struct air_value *const *idx = NULL;
   unsigned nidx = 0;
   uint64_t s;

   for (unsigned depth = 0; v && v->kind != AIR_VALUE_GLOBAL; depth++) {
      if (depth >= 8)
         return NULL;
      const struct air_constant *k = air_value_as_constant(v);
      if (k && k->ckind == AIR_CONST_EXPR && k->expr_op == AIR_OP_CAST && k->num_operands == 1) {
         v = k->operands[0];
      } else if (k && k->ckind == AIR_CONST_EXPR && k->expr_op == AIR_OP_GEP && !idx && k->num_operands >= 1) {
         idx = k->operands + 1;
         nidx = k->num_operands - 1;
         v = k->operands[0];
      } else if (v->kind == AIR_VALUE_INSTRUCTION) {
         const struct air_inst *in = (const struct air_inst *)v;
         if (in->op == AIR_OP_CAST && in->num_operands == 1 && in->operands[0]->type &&
             in->operands[0]->type->kind == AIR_TYPE_POINTER) {
            v = in->operands[0];
         } else if (in->op == AIR_OP_SELECT && in->num_operands == 3 && body_known(c, in->operands[0], &s, 0)) {
            v = in->operands[s & 1 ? 1 : 2];
         } else if (in->op == AIR_OP_GEP && !idx && in->num_operands >= 1) {
            idx = in->operands + 1;
            nidx = in->num_operands - 1;
            v = in->operands[0];
         } else {
            return NULL;
         }
      } else {
         return NULL;
      }
   }
   int g = v ? fc_global_of(c->m, v) : -1;
   if (g < 0)
      return NULL;
   const struct air_global *gl = c->m->globals[g];
   if (!gl->is_const || !gl->init)
      return NULL;
   const struct air_value *e = gl->init;
   for (unsigned i = 0; i < nidx; i++) {
      uint64_t x;
      if (!air_const_uint(idx[i], &x))
         return NULL;
      if (i == 0) {
         if (x != 0)
            return NULL;   /* (a step over the whole constant: not a place in it) */
         continue;
      }
      const struct air_constant *k = air_value_as_constant(e);
      if (!k || k->ckind != AIR_CONST_AGGREGATE || x >= k->num_elems)
         return NULL;
      e = k->elems[x];
   }
   return e && e->type && e->type->kind == AIR_TYPE_POINTER ? e : NULL;
}

/* A writable handle must name a storage texture. In particular depth
 * textures and a read/sample declaration never become writable because
 * the surrounding parameter happens to carry air.write. */
static bool
write_texture_element(const char *name)
{
   if (strncmp(name, "texture2d<", 10) && strncmp(name, "texture3d<", 10) &&
       strncmp(name, "texturecube<", 12))
      return false;
   const char *scalar = strchr(name, '<') + 1;
   static const char *const types[] = { "half", "float", "int", "uint", "short", "ushort" };
   for (unsigned i = 0; i < ARRAY_SIZE(types); i++) {
      size_t len = strlen(types[i]);
      if (!strncmp(scalar, types[i], len) && scalar[len] == ',') {
         const char *access = scalar + len + 1;
         while (*access == ' ') ++access;
         return !strcmp(access, "write>");
      }
   }
   return false;
}

/* air.location_index and the declared array length have to agree.
 * Each storage image gets its own element type for view validation. */
static const char *
write_array_element(struct air_ctx *c, const char *name, uint64_t count)
{
   if (!name || strncmp(name, "array<", 6))
      return NULL;
   const char *element = name + 6;
   const char *comma = strrchr(element, ',');
   if (!comma)
      return NULL;
   const char *p = comma + 1;
   while (*p == ' ') ++p;
   unsigned n = 0;
   while (*p >= '0' && *p <= '9' && n <= count) n = 10 * n + (*p++ - '0');
   if (n != count || strcmp(p, ">"))
      return NULL;
   const char *tn = ralloc_strndup(c->mem_ctx, element, comma - element);
   return write_texture_element(tn) ? tn : NULL;
}

static bool
translate_input(struct air_ctx *c, const struct air_md *node, unsigned *next_varying)
{
   uint64_t param;
   if (!md_int(node, 0, &param))
      return air_error(c, "interface: an input without a parameter number");
   if (param >= c->fn->num_args)
      return air_error(c, "interface: input for parameter %u of %u", (unsigned)param,
                       c->fn->num_args);
   const struct air_type *t = c->fn->args[param].type;

   /* (2026-12-14, S2.5) left out by its function-constant predicate on a pipeline's own constants (fc_gate): a value
    * is undef -- no varying slot, attribute, position or framebuffer fetch --, and a resource below is no resource
    * (its pointer stays, for code the same constants rule out); an argument buffer is not folded */
   int gate = fc_gate(c, node);
   if (gate < 0)
      return false;
   bool gated_out = gate == 0;
   bool vertex_attribute = c->nir->info.stage == MESA_SHADER_VERTEX &&
                           (md_key(node, "air.vertex_input") >= 0 || md_key(node, "air.stage_in") >= 0);
   if (gated_out && !vertex_attribute && t && t->kind != AIR_TYPE_POINTER && ret_member_is_number(t)) {
      c->params[param] = air_val_ssa(c, nir_undef(&c->b, air_nir_components(t), air_nir_bit_size(c, t)));
      return true;
   }
   if (gated_out && md_key(node, "air.indirect_buffer") >= 0)
      return air_error(c, "interface: an argument buffer its function-constant predicate leaves out (not folded)");

   /* resources */
   if (md_key(node, "air.buffer") >= 0) {
      uint64_t as = 0, index = 0, size = 0;
      /* (the K40's) and with no air.address_space at all, the space of the argument's own
       * pointer type: VectorKit's AlloyCommonLibrary.metallib (Metal 2.3) declares its
       * Clear::clear_vertex constants as `ptr addrspace(2)` with a buffer node that names no
       * address space, and five of MapKit's pipelines were refused for "address space 0"
       */
      if (!md_key_int(node, "air.address_space", &as) && t && t->kind == AIR_TYPE_POINTER)
         as = t->addrspace;
      md_key_int(node, "air.location_index", &index);
      /* (12-06, metal_fc_locations) an index computed from function constants: fc_location */
      bool absent = false;
      int li = md_key(node, "air.location_index");
      if (li >= 0 && md_op_global(c->m, node, (unsigned)li + 1) >= 0 && as == 3)
         return air_error(c, "interface: a threadgroup buffer whose air.location_index is computed");
      if (!fc_location(c, node, &index, &absent))
         return false;
      absent |= gated_out;      /* (2026-12-14, S2.5) */
      md_key_int(node, "air.buffer_size", &size);
      bool read = md_key(node, "air.read") >= 0 || md_key(node, "air.read_write") >= 0;
      bool write = md_key(node, "air.write") >= 0 || md_key(node, "air.read_write") >= 0;

      struct air_ptr p = { .binding = index, .pointee = t->elem };
      enum air_resource_kind rk;
      switch (as) {
      case 1:
         p.class = AIR_PTR_SSBO;
         rk = AIR_RESOURCE_DEVICE_BUFFER;
         if (!absent && li >= 0 && md_op_global(c->m, node, (unsigned)li + 1) >= 0)
            c->computed_ssbo = true;
         else if (!absent && read && !write && index < 32 && md_key(node, "air.coherent") < 0 &&
                  md_key(node, "air.volatile") < 0)
            c->direct_reads |= 1u << index;
         break;
      case 2: p.class = AIR_PTR_UBO; rk = AIR_RESOURCE_CONSTANT_BUFFER; break;
      case 3:
         p.class = AIR_PTR_SHARED;
         rk = AIR_RESOURCE_THREADGROUP_BUFFER;
         /* a threadgroup argument is sized at dispatch; its base is where the
          * previous ones end, which only the runtime knows.
          *
          * (the K40's, 11-18) So its base is a marker -- a kernel input at AIR_TG_BASE_INPUT + 4 * index, which
          * the runtime REPLACES with the constant when it makes the compute state for a dispatch's lengths
          * (air_metal.c tg_bases), as it already bakes the block size and the length in: the static threadgroup
          * memory first, then each buffer in index order. One buffer at offset 0 was all this took until now, and a
          * second (MPSMatrix, CoreRE, ACT, TSReading: 7 kernels of the iOS 16.5 image) was refused.
          */
         if (index >= AIR_TG_BUFFERS)
            return air_error(c, "interface: threadgroup buffer %u (this takes %u)", (unsigned)index,
                             AIR_TG_BUFFERS);
         p.offset = nir_load_kernel_input(&c->b, 1, 32, nir_imm_int(&c->b, 0),
                                          .base = AIR_TG_BASE_INPUT + 4 * (unsigned)index, .range = 4,
                                          .align_mul = 4, .align_offset = 0);
         break;
      default:
         return air_error(c, "interface: a buffer in address space %u", (unsigned)as);
      }
      /* (12-06) an argument its function-constant predicate leaves out: no resource; its uses are dead under the
       * same constant */
      if (!absent)
         add_resource(c, rk, index, size, read, write, param, node);
      c->params[param] = air_val_ptr(c, p);
      return true;
   }

   if (md_key(node, "air.indirect_buffer") >= 0)
      return translate_argument_buffer(c, node, param);

   if (md_key(node, "air.texture") >= 0) {
      uint64_t index = 0;
      bool fixed_index = md_key_int(node, "air.location_index", &index);
      /* (12-06, metal_fc_locations) an index computed from function constants: fc_location */
      bool absent = false;
      if (!fc_location(c, node, &index, &absent))
         return false;
      absent |= gated_out;      /* (2026-12-14, S2.5) */
      bool sample = md_key(node, "air.sample") >= 0;
      bool read = md_key(node, "air.read") >= 0;
      bool write = md_key(node, "air.write") >= 0 || md_key(node, "air.read_write") >= 0;
      /* A texture the shader writes is an image to Gallium, with its own
       * binding space; one it only samples or reads is a sampler view.
       *
       * (the K40's, 11-18) And a CUBE it only reads (texturecube<T, access::read>): a texel fetch from a cube
       * sampler is nothing NIR or ir3 has (GLSL has no texelFetch of a samplerCube), while a cube IMAGE is read at
       * (x, y, face) like the cube image a kernel writes (ab1b032). So it is bound as a read-only image -- freedreno
       * takes a sampler-only texture as one, uncompressing a UBWC one first (fd6_set_shader_images). SceneKit's
       * texturecube_copy_kernel, CoreRE's probe-mip and specular-map kernels and ARKit's cube histograms were refused
       * for it.
       */
      const char *tname = md_key_str(node, "air.arg_type_name");
      bool cube_read = read && !sample && !write && tname && !strncmp(tname, "texturecube<", 12);
      struct air_ptr p = {
         .class = AIR_PTR_TEXTURE,
         .binding = index,
         .is_image = write || cube_read,
      };
      /* A write array with fixed handle indices needs no local pointer
       * storage. Sampled tables retain their pointer-slots switch. */
      uint64_t count = 1;
      int li = md_key(node, "air.location_index");
      bool has_count = li >= 0 && md_int(node, li + 2, &count);
      if (!has_count)
         count = 1;
      bool write_array = write && (count > 1 || (tname && !strncmp(tname, "array<", 6)));
      if (write_array || (count > 1 && air_pointer_slots_enabled())) {
         const char *element = NULL;
         if (write_array) {
            if (t->kind != AIR_TYPE_POINTER || read || sample || md_key(node, "air.read_write") >= 0 ||
                md_key(node, "air.sampler") >= 0 || !fixed_index || !has_count || !count ||
                index >= AIR_MAX_IMAGES || count > AIR_MAX_IMAGES - index ||
                !(element = write_array_element(c, tname, count)))
               return air_error(c, "interface: invalid direct write texture array");
         } else if (count > 32) {
            return air_error(c, "interface: an array of %u textures", (unsigned)count);
         }
         for (unsigned k = 0; k < count && !absent; k++) {
            struct air_resource *r = add_resource(c, p.is_image ? AIR_RESOURCE_IMAGE : AIR_RESOURCE_TEXTURE,
                                                  index + k, 0, sample || read, write, param, node);
            if (!r)
               return false;
            if (write_array)
               r->type_name = element;
         }
         p.class = AIR_PTR_TEXTURE_TABLE;
         p.array_length = count;
         p.write_array = write_array;
         c->params[param] = air_val_ptr(c, p);
         return true;
      }
      /* (12-06) left out by its function-constant predicate: no resource (as for a buffer above) */
      if (!absent)
         add_resource(c, write || cube_read ? AIR_RESOURCE_IMAGE : AIR_RESOURCE_TEXTURE, index, 0,
                      sample || read, write, param, node);
      c->params[param] = air_val_ptr(c, p);
      return true;
   }

   if (md_key(node, "air.sampler") >= 0) {
      uint64_t index = 0;
      md_key_int(node, "air.location_index", &index);
      /* (12-06, metal_fc_locations) an index computed from function constants: fc_location */
      bool absent = false;
      if (!fc_location(c, node, &index, &absent))
         return false;
      absent |= gated_out;      /* (2026-12-14, S2.5) */
      struct air_ptr p = { .class = AIR_PTR_SAMPLER, .binding = index };
      if (!absent)
         add_resource(c, AIR_RESOURCE_SAMPLER, index, 0, true, false, param, node);
      c->params[param] = air_val_ptr(c, p);
      return true;
   }

   /* system values */
   for (unsigned i = 0; i < ARRAY_SIZE(sysvals); i++) {
      if (md_key(node, sysvals[i].key) < 0)
         continue;
      /* (12-06) an UNUSED viewport index or amplification id/count (air.arg_unused) goes on to the undef the
       * paths below give it, as before e0366c91's three were known here: a module that translated then keeps its
       * NIR to the instruction (58 of CoreRE's and SceneKit's fragment shaders declare one so) */
      if ((sysvals[i].sv == AIR_SV_AMPLIFICATION_ID || sysvals[i].sv == AIR_SV_AMPLIFICATION_COUNT ||
           sysvals[i].sv == AIR_SV_VIEWPORT_INDEX) && md_key(node, "air.arg_unused") >= 0)
         break;
      nir_def *def = load_sysval(c, sysvals[i].sv);
      if (!def)
         return air_error(c, "interface: %s", sysvals[i].key);
      /* (the K40's, 11-17) the grid's shape in threadgroups: air_shader_info.reads_group_grid says why */
      if (sysvals[i].sv == AIR_SV_TG_POS_GRID || sysvals[i].sv == AIR_SV_TGS_PER_GRID ||
          sysvals[i].sv == AIR_SV_THREADS_PER_GRID)
         c->info->reads_group_grid = true;
      c->params[param] = air_val_ssa(c, fit(c, def, t));
      return true;
   }

   /* interpolated inputs of a fragment shader, and vertex attributes */
   if (md_key(node, "air.position") >= 0) {
      if (c->nir->info.stage == MESA_SHADER_FRAGMENT) {
         /* A position the shader does not read gets no input at all, and the order of
          * these two tests is the whole reason the test is here: every one of Apple's
          * seventeen texturedFragment* declares `float4 pos [[position]]` and marks it
          * air.arg_unused, so putting the position machinery before this check would
          * give all seventeen a dead varying slot and a dead FS_COORD property -- a
          * change to 17 shaders already compared pixel by pixel, bought for nothing.
          */
         if (md_key(node, "air.arg_unused") >= 0) {
            c->params[param] = air_val_ssa(c, nir_undef(&c->b, air_nir_components(t),
                                                        air_nir_bit_size(c, t)));
            return true;
         }
         /*
          * Metal's [[position]] in a fragment function is the window coordinate with
          * the origin at the TOP left, y down, and the pixel centre at a half-integer
          * -- which is what origin_upper_left plus !pixel_center_integer says in NIR.
          * NIR's default is OpenGL's bottom-left origin, so leaving these unset would
          * give every position-dependent Metal shader a y counted from the wrong edge.
          *
          * And the value is a SYSTEM-VALUE VARIABLE, not a bare nir_load_frag_coord,
          * because the two Gallium drivers this frontend feeds want opposite forms and
          * only one direction has a pass:
          *
          *   - freedreno sets pipe_caps.fs_position_is_sysval, and ir3 compile_asserts
          *     `slot != VARYING_SLOT_POS` in its fragment-input setup
          *     (ir3_compiler_nir.c): it will only take the intrinsic, which is what
          *     nir_lower_system_values turns this variable into;
          *   - softpipe does NOT set that cap, and nir_to_tgsi turns the intrinsic into
          *     ureg_DECL_system_value(TGSI_SEMANTIC_POSITION), which softpipe fills only
          *     for compute (sp_compute.c is the one writer of machine->SystemValue). A
          *     fragment shader therefore read (0,0,0,0) -- measured, not reasoned: a
          *     hand-written module returning its own position printed four zeros while
          *     the same module returning a constant printed the constant. Softpipe wants
          *     the position as an input varying, which only
          *     nir_lower_sysvals_to_varyings produces, and only from a variable.
          *
          * So the frontend emits the form spirv_to_nir emits, for the same reason, and
          * the consumer lowers it per its screen's cap (finalize_for_gallium).
          */
         nir_variable *var = nir_variable_create(c->nir, nir_var_system_value,
                                                 glsl_vec4_type(), "position");
         var->data.location = SYSTEM_VALUE_FRAG_COORD;
         var->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
         nir_def *pos = nir_load_var(&c->b, var);
         c->params[param] = air_val_ssa(c, fit(c, pos, t));
         c->nir->info.fs.origin_upper_left = true;
         c->nir->info.fs.pixel_center_integer = false;
         /* nothing in this path calls nir_shader_gather_info, and nir_to_tgsi emits the
          * FS_COORD_ORIGIN property only for a shader whose info says it reads the
          * position -- without this the property is absent and softpipe falls back on
          * TGSI_FS_COORD_ORIGIN_UPPER_LEFT (0), which is the right answer by accident.
          */
         BITSET_SET(c->nir->info.system_values_read, SYSTEM_VALUE_FRAG_COORD);
         c->nir->info.inputs_read |= VARYING_BIT_POS;
         return true;
      }
      return air_error(c, "interface: air.position as an input of a %s shader",
                       gl_shader_stage_name(c->nir->info.stage));
   }

   /* Metal's `[[color(n)]]` argument to a fragment function: the value render target n
    * holds NOW, read inside the shader. That is framebuffer fetch, and Metal's name for
    * it is programmable blending.
    *
    * The modules say which feature it is rather than this being inferred from the name:
    * every one of the twenty in QuartzCore's library carries
    * `!"air.compile.framebuffer_fetch_enable"` among its `air.compile_options`, the
    * option Apple's compiler sets exactly when a fragment argument is `[[color(n)]]`.
    *
    * The shape is ONE integer after the key -- the target -- where the output form has
    * two, the second being the dual-source index:
    *
    *   output  !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", ...}
    *   input   !{i32 1, !"air.render_target", i32 2, !"air.arg_type_name", !"float", ...}
    *
    * so the two are read here and in translate_output at their own offsets, not through
    * one shared helper that would read a dual-source index out of an argument name.
    *
    * NIR's form of a framebuffer fetch is a READ OF THE OUTPUT: load_output carrying
    * io_semantics.fb_fetch_output, which is what nir_lower_io makes of a GLSL `inout`
    * colour and what nir_lower_blend emits for a blend it has to lower in software. The
    * intrinsic is built here directly instead of as a second nir_var_shader_out variable
    * at the same location, because both consumers of this frontend lower IO before the
    * backend sees it and two output variables at one location would take two driver
    * locations and two entries in ir3's output table for one attachment.
    *
    * It is read as FOUR 32-BIT FLOATS whatever the argument's type, and narrowed after:
    * nir_lower_fb_read -- the pass ir3 runs in ir3_nir_post_finalize -- rewrites
    * load_output into a txf_ms_fb whose destination is fixed at 4 x f32 and rewrites the
    * intrinsic's uses with it. So `float` (path_blit_frag's coverage mask) loses three
    * channels and `half4` (every _lph build) loses precision here, where the conversion
    * is visible, rather than silently inside the lowering.
    */
   int rt_in = md_key(node, "air.render_target");
   if (rt_in >= 0) {
      if (c->nir->info.stage != MESA_SHADER_FRAGMENT)
         return air_error(c, "interface: air.render_target as an input of a %s shader",
                          gl_shader_stage_name(c->nir->info.stage));
      /* An argument nothing reads must not turn the shader into a framebuffer-fetch
       * shader: info.fs.uses_fbfetch_output alone makes a6xx flush the pipeline per
       * overlapping primitive (fd6_emit.cc, build_prim_mode), and an unused argument
       * needs no value at all. None of the corpus's twenty is marked this way; the
       * order is here so that one would cost nothing rather than a flush.
       */
      if (md_key(node, "air.arg_unused") >= 0) {
         c->params[param] = air_val_ssa(c, nir_undef(&c->b, air_nir_components(t),
                                                     air_nir_bit_size(c, t)));
         return true;
      }
      uint64_t n = 0;
      if (!md_int(node, rt_in + 1, &n))
         return air_error(c, "interface: an air.render_target input without a target");
      if (n >= MAX_DRAW_BUFFERS)
         return air_error(c, "interface: air.render_target input %u", (unsigned)n);
      /* Only a float target. The lowering hands back floats converted from the
       * attachment's format, so an int4 or uint4 `[[color(n)]]` would arrive as the
       * wrong value rather than the wrong type -- and nothing would say so. The corpus
       * declares float4, half4 and float and nothing else, so the refusal is a guard on
       * a case not yet seen rather than a gap with modules behind it.
       */
      unsigned bits = air_nir_bit_size(c, t);
      if (!air_type_is_float(air_type_scalar(t)) || (bits != 16 && bits != 32)) {
         const char *tn = md_key_str(node, "air.arg_type_name");
         return air_error(c, "interface: an air.render_target input of type %s",
                          tn ? tn : "?");
      }

      nir_io_semantics sem = {
         .location = FRAG_RESULT_DATA0 + n,
         .num_slots = 1,
         .fb_fetch_output = true,
         /* Coherent, which is Metal's guarantee and not a safe default picked here: a
          * `[[color(n)]]` read sees what the primitives already drawn left behind, which
          * is the whole of how CoreAnimation blends a layer in place. On a6xx the flag
          * is what makes the GMEM path flush per overlap instead of not at all
          * (fd6_emit.cc); the sysmem path flushes either way.
          */
         .fb_fetch_output_coherent = true,
      };
      nir_def *fetched = nir_load_output(&c->b, 4, 32, nir_imm_int(&c->b, 0),
                                         .dest_type = nir_type_float32,
                                         .io_semantics = sem);
      unsigned want = air_nir_components(t);
      if (want < 4)
         fetched = nir_trim_vector(&c->b, fetched, want);
      if (bits == 16)
         fetched = nir_f2f16(&c->b, fetched);

      /* nir_shader_gather_info does not run on this path -- ir3 calls it only for a
       * binning variant -- so what it would have set from the intrinsic
       * (nir_gather_info.c) is set here. Without uses_fbfetch_output the draw gets no
       * flush at all and the read returns whatever the tile buffer happened to hold.
       */
      c->nir->info.outputs_read |= BITFIELD64_BIT(sem.location);
      c->nir->info.fs.uses_fbfetch_output = true;
      c->nir->info.fs.fbfetch_coherent = true;
      c->info->fbfetch_targets |= 1u << n;

      /* The layer the fetch reads is not this frontend's to choose, and it is
       * not safe by default, so it goes in the log rather than only in a
       * document. nir_lower_fb_read builds the coordinate as (x, y, layer)
       * with the layer from nir_load_layer_id, which ir3_nir_lower_layer_id
       * turns into a flat varying read of VARYING_SLOT_LAYER. If the pipeline's
       * vertex stage writes air.render_target_array_index, ir3_link_shaders
       * finds it by slot and the fetch reads the right layer; if nothing wrote
       * it, ir3_link_add skips the entry (regid(63, 0)) and the varying holds
       * whatever the VPC location held. Which of the two it is cannot be known
       * from this module -- the fragment shader is identical either way -- so
       * the condition is stated for whoever builds the pipeline.
       */
      air_note(c, "the framebuffer fetch reads its layer from VARYING_SLOT_LAYER, which "
                  "nir_lower_fb_read asks for and this module cannot write: for a LAYERED "
                  "render target the pipeline's vertex stage must write "
                  "air.render_target_array_index, or the fetch reads an undefined layer. "
                  "A single-layer target is unaffected -- there is no second layer in the "
                  "descriptor to reach");

      c->params[param] = air_val_ssa(c, fetched);
      return true;
   }

   if (md_key(node, "air.fragment_input") >= 0 || md_key(node, "air.vertex_input") >= 0 ||
       md_key(node, "air.stage_in") >= 0) {
      /* A vertex attribute and an interpolated varying are two different things
       * that AIR spells with keys in the same family, and only the one below is
       * a varying: it is linked to the stage before it, interpolated, and takes
       * its slot from the order it appears in. An attribute is fetched from a
       * vertex buffer at Metal's own index and has nothing to interpolate.
       */
      if (c->nir->info.stage == MESA_SHADER_VERTEX)
         return translate_vertex_attribute(c, node, param, t, gate);
      /* (the K40's, 11-18) A KERNEL's [[stage_in]]: Metal's compute vertex fetch, laid out by the compute pipeline's
       * stageInputDescriptor (a format, an offset, a buffer index and a step function per attribute -- the
       * pipeline's, not the module's), which nothing here fetches yet. Made an input variable as below, it reached
       * ir3, which has no inputs for a compute shader: setup_input's assertion, ir3_context_error, and in a release
       * build a trap that takes the whole app (SceneKit's skinning and copy kernels -- skin_LBS, copy_generic and
       * eight more -- in the PC's debug ir3). Refused by name, so the pipeline fails with an error the app can take. */
      if (c->nir->info.stage == MESA_SHADER_COMPUTE) {
         if (md_key(node, "air.arg_unused") >= 0) {
            c->params[param] = air_val_ssa(c, nir_undef(&c->b, air_nir_components(t),
                                                        air_nir_bit_size(c, t)));
            return true;
         }
         return air_error(c, "interface: a kernel's [[stage_in]] (the compute pipeline's stageInputDescriptor "
                             "vertex fetch) is not supported");
      }
      unsigned slot = VARYING_SLOT_VAR0 + (*next_varying)++;
      const char *name = md_key_str(node, "air.arg_name");
      nir_variable *var = make_io_var(c, nir_var_shader_in, t, slot, name);
      var->data.driver_location = c->nir->num_inputs++;
      if (md_key(node, "air.flat") >= 0)
         var->data.interpolation = INTERP_MODE_FLAT;
      else if (md_key(node, "air.no_perspective") >= 0)
         var->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
      else
         var->data.interpolation = INTERP_MODE_SMOOTH;
      var->data.centroid = md_key(node, "air.centroid") >= 0;
      var->data.sample = md_key(node, "air.sample") >= 0;
      if (c->nir->info.stage == MESA_SHADER_FRAGMENT)
         add_varying(c, name, md_key(node, "air.fragment_input") >= 0
                                 ? md_str(node, md_key(node, "air.fragment_input") + 1) : NULL,
                     slot, air_nir_components(t), node);
      c->params[param] = air_val_ssa(c, nir_load_var(&c->b, var));
      return true;
   }

   /* the one thing left that is not an error: an argument nothing reads */
   if (md_key(node, "air.arg_unused") >= 0) {
      c->params[param] = air_val_ssa(c, nir_undef(&c->b, air_nir_components(t),
                                                  air_nir_bit_size(c, t)));
      return true;
   }

   for (unsigned i = 0; i < node->num_ops; i++) {
      const char *s = md_str(node, i);
      if (s && !strncmp(s, "air.", 4) && strcmp(s, "air.arg_name") &&
          strcmp(s, "air.arg_type_name"))
         return air_error(c, "interface: input %s", s);
   }
   return air_error(c, "interface: an input with no key this translator knows");
}

static bool
translate_output(struct air_ctx *c, const struct air_md *node, unsigned field,
                 const struct air_type *t, unsigned *next_varying)
{
   unsigned location = ~0u, index = 0;
   const char *name = md_key_str(node, "air.arg_name");

   /* (2026-12-14, S2.5) left out by its function-constant predicate (fc_gate): no output, no varying slot, no render
    * target -- emit_return stores nothing for it */
   int gate = fc_gate(c, node);
   if (gate < 0)
      return false;
   if (gate == 0) {
      c->outputs[field].absent = true;
      return true;
   }

   int rt = md_key(node, "air.render_target");
   if (rt >= 0) {
      uint64_t n = 0, dual = 0;
      md_int(node, rt + 1, &n);
      md_int(node, rt + 2, &dual);
      location = FRAG_RESULT_DATA0 + n;
      index = dual;
      c->info->num_render_targets = MAX2(c->info->num_render_targets, n + 1);
   } else if (md_key(node, "air.depth") >= 0) {
      location = FRAG_RESULT_DEPTH;
      const char *q = md_key_str(node, "air.depth_qualifier");
      c->nir->info.fs.depth_layout =
         !q || !strcmp(q, "air.any") ? FRAG_DEPTH_LAYOUT_ANY :
         !strcmp(q, "air.greater") ? FRAG_DEPTH_LAYOUT_GREATER :
         !strcmp(q, "air.less") ? FRAG_DEPTH_LAYOUT_LESS : FRAG_DEPTH_LAYOUT_UNCHANGED;
   } else if (md_key(node, "air.sample_mask") >= 0) {
      location = FRAG_RESULT_SAMPLE_MASK;
   } else if (md_key(node, "air.stencil") >= 0) {
      location = FRAG_RESULT_STENCIL;
   } else if (md_key(node, "air.position") >= 0) {
      location = VARYING_SLOT_POS;
   } else if (md_key(node, "air.point_size") >= 0) {
      location = VARYING_SLOT_PSIZ;
   } else if (md_key(node, "air.clip_distance") >= 0) {
      location = VARYING_SLOT_CLIP_DIST0;
   } else if (md_key(node, "air.render_target_array_index") >= 0) {
      location = VARYING_SLOT_LAYER;
   } else if (md_key(node, "air.viewport_array_index") >= 0) {
      location = VARYING_SLOT_VIEWPORT;
   } else if (md_key(node, "air.vertex_output") >= 0) {
      location = VARYING_SLOT_VAR0 + (*next_varying)++;
      const char *link = md_str(node, md_key(node, "air.vertex_output") + 1);
      add_varying(c, link, link, location, air_nir_components(t), node);
   } else {
      for (unsigned i = 0; i < node->num_ops; i++) {
         const char *s = md_str(node, i);
         if (s && !strncmp(s, "air.", 4) && strcmp(s, "air.arg_name") &&
             strcmp(s, "air.arg_type_name"))
            return air_error(c, "interface: output %s", s);
      }
      return air_error(c, "interface: an output with no key this translator knows");
   }

   /* An output whose type is not a number has no varying here, and until this
    * was checked it got one anyway: an `air.clip_distance` output arrives as
    * an ARRAY of float, and air_type_scalar has no answer for an array, so the
    * varying was declared with whatever air_nir_bit_size made of that. NIR's
    * own form is an output of several slots, which this frontend does not
    * build, so it is refused by name instead.
    *
    * The length is in the message because it decides how much work closing
    * this is, and the measured length is not the one the general case
    * suggests: over all 86 of Resident Evil 4's modules that stop here --
    * every one a vertex shader -- the member is `[1 x float]`, an array of
    * exactly ONE, and Metal's own `air.arg_type_name` on the node says
    * `float`. So there is no module in reach that declares two clip planes,
    * and the shape that is actually in the way is an array of one, which is a
    * scalar wearing a bracket. Closing that is two things and not one: this
    * declaration would take the element type, and emit_return would have to
    * store elems[0] of a one-element aggregate instead of skipping a field
    * that is not an AIR_VAL_SSA -- which is what silently drops the plane
    * today. It is left refused rather than half built, because a clip distance
    * that is written to nothing is a shader that draws without the clipping it
    * asked for, and nothing in this tree can check a vertex clip distance
    * numerically.
    *
    * (The K40's) CLIP DISTANCES ARE BUILT NOW, as NIR's own form: a compact float[N] at
    * CLIP_DIST0 (CLIP_DIST1 holds 4 to 7), N from the array, which is what Metal's
    * air.clip_distance_array_size says too. VectorKit has them -- [1 x float] in its route
    * and transit-line vertex shaders, [2 x float] for elevated roads, [6 x float] in
    * Flyover -- and emit_return stores every element of the aggregate. shader_info is
    * filled here because nothing on this path gathers it: ir3 sizes its clip mask from
    * clip_distance_array_size, and nir_lower_clip_vs looks for CLIP_DIST in
    * outputs_written before it would add planes of its own; the library enables the
    * planes in the rasterizer (clip_plane_enable), without which fd6 ignores them.
    */
   /* A single plane may be a bare float in AIR. Keep NIR's compact
    * float[1] representation in both cases: emit_return already stores the
    * SSA scalar into element zero, and the rasterizer needs the count. */
   if (location == VARYING_SLOT_CLIP_DIST0 &&
       ((t->kind == AIR_TYPE_FLOAT && air_scalar_clip_enabled()) ||
        (t->kind == AIR_TYPE_ARRAY && t->elem && t->elem->kind == AIR_TYPE_FLOAT && t->count >= 1 && t->count <= 8))) {
      unsigned n = t->kind == AIR_TYPE_FLOAT ? 1 : (unsigned)t->count;
      nir_variable *var = nir_variable_create(c->nir, nir_var_shader_out,
                                              glsl_array_type(glsl_float_type(), n, 0),
                                              name ? name : "clip_distance");
      var->data.location = VARYING_SLOT_CLIP_DIST0;
      var->data.compact = true;
      var->data.driver_location = c->nir->num_outputs;
      c->nir->num_outputs += DIV_ROUND_UP(n, 4);
      c->nir->info.clip_distance_array_size = n;
      c->nir->info.outputs_written |= VARYING_BIT_CLIP_DIST0 | (n > 4 ? VARYING_BIT_CLIP_DIST1 : 0);
      c->outputs[field].location = location;
      c->outputs[field].index = 0;
      c->outputs[field].var = var;
      return true;
   }
   if (t->kind == AIR_TYPE_ARRAY || t->kind == AIR_TYPE_STRUCT) {
      const char *tn = md_key_str(node, "air.arg_type_name");
      if (t->kind == AIR_TYPE_ARRAY)
         return air_error(c, "interface: an output (%s), declared %s, that arrives as an "
                             "array of %u, which this frontend has no varying for",
                          name ? name : "unnamed", tn ? tn : "an aggregate",
                          (unsigned)t->count);
      return air_error(c, "interface: an output (%s), declared %s, that arrives as a "
                          "struct of %u members, which this frontend has no varying for",
                       name ? name : "unnamed", tn ? tn : "an aggregate", t->num_members);
   }

   nir_variable *var = make_io_var(c, nir_var_shader_out, t, location, name);
   var->data.index = index;
   var->data.driver_location = c->nir->num_outputs++;
   c->outputs[field].location = location;
   c->outputs[field].index = index;
   c->outputs[field].var = var;
   return true;
}

/* -- instructions ------------------------------------------------------- */

/* A load through a pointer this frontend could not resolve: load through BOTH
 * sides of the choice and select the values. That is the only form NIR has --
 * there is no select of pointers in the 32bit_index_offset model -- and it is
 * not free of consequence, so it is said out loud: both sides are read, so a
 * side that is not a valid place to read from is read anyway. In the shaders
 * that need this one side is a module constant array and the other a buffer
 * the pipeline binds, so both are readable; a pipeline that bound neither
 * would read a descriptor it did not set up.
 */
static nir_def *
load_through_choice(struct air_ctx *c, struct air_val *v, const struct air_type *t,
                    unsigned align)
{
   if (v->kind == AIR_VAL_PTR)
      return air_load_ptr(c, v->ptr, t, align);
   if (v->kind != AIR_VAL_PTR_SELECT) {
      air_error(c, "instruction: a load through something that is not a pointer");
      return NULL;
   }
   nir_def *a = load_through_choice(c, v->elems[0], t, align);
   nir_def *b = load_through_choice(c, v->elems[1], t, align);
   if (!a || !b)
      return NULL;
   air_note(c, "a pointer chosen at run time (`select` between two buffers): both sides "
               "are LOADED and the values selected, because NIR has no select of "
               "pointers -- so a side the pipeline left unbound is read anyway, and its "
               "value discarded");
   return nir_bcsel(&c->b, v->def, a, b);
}

static bool store_through_choice(struct air_ctx *c, const struct air_val *p, nir_def *v, unsigned align);

/* Resolve a write-array GEP before narrowing the index to 32 bits.
 * A dynamic index or a wrapped byte offset must never alias output zero. */
static bool
write_array_step(struct air_ctx *c, struct air_ptr *p, const struct air_value *idx, uint64_t stride)
{
   uint64_t i;
   if (!air_const_uint(idx, &i))
      return air_error(c, "instruction: write texture array indexed at run time");
   if (!i)
      return true;
   if (!stride || i > (8u * p->array_length - 1) / stride)
      return air_error(c, "instruction: write texture array index out of range");
   *p = air_ptr_add(c, *p, nir_imm_int(&c->b, i * stride));
   return true;
}

static bool
gep_into(struct air_ctx *c, struct air_val *base, const struct air_inst *in,
         struct air_val **out)
{
   /* A getelementptr on a pointer CHOSEN at run time: the index goes into both
    * sides and the choice stays. Both sides have the same pointee type -- the
    * select that made the choice required it -- so this is one walk per side
    * and not a different offset on each.
    */
   if (base->kind == AIR_VAL_PTR_SELECT) {
      struct air_val *a = NULL, *b = NULL;
      if (!gep_into(c, base->elems[0], in, &a) ||
          !gep_into(c, base->elems[1], in, &b))
         return false;
      *out = air_val_ptr_select(c, base->def, a, b);
      return true;
   }
   if (base->kind != AIR_VAL_PTR)
      return air_error(c, "instruction: getelementptr on something that is not a "
                          "pointer");

   struct air_ptr p = base->ptr;
   const struct air_type *t = in->aux_type;

   /* index 0 steps over objects of the source type */
   uint64_t stride = air_type_alloc_size(c->m, t);
   uint64_t first_const;
   if (p.write_array) {
      if (!write_array_step(c, &p, in->operands[1], stride))
         return false;
   } else if (!air_const_uint(in->operands[1], &first_const) || first_const != 0) {
      nir_def *first = air_get_ssa(c, in->operands[1]);
      if (!first)
         return false;
      p = air_ptr_add(c, p, nir_imul_imm(&c->b, nir_u2u32(&c->b, first), stride));
   }

   for (unsigned i = 2; i < in->num_operands; i++) {
      nir_def *idx = air_get_ssa(c, in->operands[i]);
      if (!idx)
         return false;
      if (t->kind == AIR_TYPE_STRUCT) {
         uint64_t field;
         if (!air_const_uint(in->operands[i], &field))
            return air_error(c, "instruction: a struct field chosen at run time");
         unsigned n = field;
         if (n >= t->num_members)
            return air_error(c, "instruction: struct field %u of %u", n, t->num_members);
         uint64_t off = air_struct_member_offset(c->m, t, n);
         if (p.write_array && off >= 8u * p.array_length)
            return air_error(c, "instruction: write texture array field out of range");
         if (off)
            p = air_ptr_add(c, p, nir_imm_int(&c->b, off));
         t = t->members[n];
      } else if (t->kind == AIR_TYPE_ARRAY || t->kind == AIR_TYPE_VECTOR) {
         uint64_t es = t->kind == AIR_TYPE_ARRAY ? air_type_alloc_size(c->m, t->elem)
                                                 : MAX2(air_type_bit_size(t->elem) / 8, 1);
         if (p.write_array) {
            if (!write_array_step(c, &p, in->operands[i], es))
               return false;
         } else {
            p = air_ptr_add(c, p, nir_imul_imm(&c->b, nir_u2u32(&c->b, idx), es));
         }
         t = t->elem;
      } else {
         return air_error(c, "instruction: getelementptr into a scalar");
      }
   }
   p.pointee = t;
   *out = air_val_ptr(c, p);
   return true;
}

static bool
translate_gep(struct air_ctx *c, const struct air_inst *in)
{
   struct air_val *base = air_get(c, in->operands[0]);
   if (!base)
      return false;
   struct air_val *res = NULL;
   if (!gep_into(c, base, in, &res))
      return false;
   air_set(c, &in->base, res);
   return true;
}

static const char *air_value_kind_name(const struct air_value *v);

bool
air_scalar_clip_enabled(void)
{
   const char *e = getenv("HAKIOS_AIR_SCALAR_CLIP");
   return !e || strcmp(e, "0");
}

bool
air_integer_bits_enabled(void)
{
   const char *e = getenv("HAKIOS_AIR_INTEGER_BITS");
   return !e || strcmp(e, "0");
}

/*
 * (2026-12-22; HAKIOS_AIR_FP_CONTRACT=1, boot-arg metal_fp_contract=1, off by default) A FLOAT ADD, SUBTRACT, MULTIPLY
 * OR DIVIDE THAT NIR MAY CONTRACT. Metal's fast math marks every one of them nnan ninf nsz arcp afn -- Yamanote Rush's
 * 67 modules, 6,835 of their 6,850 float binary operators -- but neither `contract` nor `reassoc`, so translate_binop keeps
 * each `exact`, and NIR then never fuses a multiply into the add after it (nir_opt_algebraic_late's ffma, ir3's mad)
 * nor reassociates. With the switch, an operator Metal compiled in its fast mode (nnan, ninf and nsz all three) is
 * left inexact: one rounding instead of two where a product feeds a sum, constants gathered -- a different last bit,
 * which is why it is a switch. NIR has one bit for both, so contraction cannot be had without reassociation.
 * The PC (ir3, a650): YR/Toon's fragment stage 6,807 -> 6,579 instructions that are not nops, the 67 modules -3.4 %.
 */
bool
air_fp_contract_enabled(void)
{
   static int on = -1;

   if (on < 0) {
      const char *e = getenv("HAKIOS_AIR_FP_CONTRACT");
      on = e && e[0] == '1';
   }
   return on;
}

static bool
fp_contract_licensed(unsigned flags)
{
   const unsigned fast = AIR_FMF_NNAN | AIR_FMF_NINF | AIR_FMF_NSZ;
   return air_fp_contract_enabled() && (flags & fast) == fast;
}

static bool
translate_binop(struct air_ctx *c, const struct air_inst *in)
{
   nir_def *x = air_get_ssa(c, in->operands[0]);
   nir_def *y = air_get_ssa(c, in->operands[1]);
   if (!x || !y)
      return false;
   bool is_float = air_type_is_float(air_type_scalar(in->base.type));
   nir_def *res;

   /* (the K40's, 11-17) both operands the instruction's own width, which LLVM guarantees and a release build of
    * NIR's builder does not check (src_bit_size == bit_size): an operand that arrives otherwise is named here
    * rather than built into an ALU instruction a debug build asserts on and a release one miscompiles */
   unsigned want = air_nir_bit_size(c, in->base.type);
   bool shift = in->sub == AIR_BINOP_SHL || in->sub == AIR_BINOP_LSHR || in->sub == AIR_BINOP_ASHR;
   if (x->bit_size != want || (!shift && y->bit_size != want))
      return air_error(c, "instruction: a binary operator %u of %u-bit %s whose operands are %u and %u bits "
                          "(%s, %s)", in->sub, want, is_float ? "floats" : "integers", x->bit_size, y->bit_size,
                       air_value_kind_name(in->operands[0]), air_value_kind_name(in->operands[1]));

   /* Metal compiles with fast math on, and the modules say so per
    * instruction. Without the flags the arithmetic must not be reassociated,
    * so the builder is told to keep it exact.
    */
   bool was_exact = c->b.exact;
   if (is_float)
      c->b.exact = !(in->flags & (AIR_FMF_UNSAFE_ALGEBRA | AIR_FMF_REASSOC)) && !fp_contract_licensed(in->flags);

   /* (the K40's) an odd width: the signed operations see the value sign-extended from its own
    * top bit, and every result is wrapped back to the width below */
   unsigned odd = is_float ? 0 : odd_width(in->base.type);
   if (odd && (in->sub == AIR_BINOP_SDIV || in->sub == AIR_BINOP_SREM)) {
      x = odd_sext(c, x, odd);
      y = odd_sext(c, y, odd);
   }
   if (odd && in->sub == AIR_BINOP_ASHR)
      x = odd_sext(c, x, odd);

   switch (in->sub) {
   case AIR_BINOP_ADD: res = is_float ? nir_fadd(&c->b, x, y) : nir_iadd(&c->b, x, y); break;
   case AIR_BINOP_SUB: res = is_float ? nir_fsub(&c->b, x, y) : nir_isub(&c->b, x, y); break;
   case AIR_BINOP_MUL: res = is_float ? nir_fmul(&c->b, x, y) : nir_imul(&c->b, x, y); break;
   case AIR_BINOP_UDIV: res = is_float ? nir_fdiv(&c->b, x, y) : nir_udiv(&c->b, x, y); break;
   case AIR_BINOP_SDIV: res = is_float ? nir_fdiv(&c->b, x, y) : nir_idiv(&c->b, x, y); break;
   case AIR_BINOP_UREM: res = is_float ? nir_frem(&c->b, x, y) : nir_umod(&c->b, x, y); break;
   case AIR_BINOP_SREM: res = is_float ? nir_frem(&c->b, x, y) : nir_irem(&c->b, x, y); break;
   case AIR_BINOP_SHL: res = nir_ishl(&c->b, x, nir_u2u32(&c->b, y)); break;
   case AIR_BINOP_LSHR: res = nir_ushr(&c->b, x, nir_u2u32(&c->b, y)); break;
   case AIR_BINOP_ASHR: res = nir_ishr(&c->b, x, nir_u2u32(&c->b, y)); break;
   case AIR_BINOP_AND: res = nir_iand(&c->b, x, y); break;
   case AIR_BINOP_OR: res = nir_ior(&c->b, x, y); break;
   case AIR_BINOP_XOR: res = nir_ixor(&c->b, x, y); break;
   default:
      c->b.exact = was_exact;
      return air_error(c, "instruction: binary operator %u", in->sub);
   }
   c->b.exact = was_exact;
   if (odd)
      res = odd_mask(c, res, odd);
   air_set(c, &in->base, air_val_ssa(c, res));
   return true;
}

static bool
translate_cast(struct air_ctx *c, const struct air_inst *in)
{
   const struct air_type *dt = in->base.type;
   const struct air_type *st = in->operands[0]->type;

   if (in->sub == AIR_CAST_BITCAST && dt->kind == AIR_TYPE_POINTER) {
      struct air_val *v = air_get(c, in->operands[0]);
      if (!v || v->kind != AIR_VAL_PTR)
         return air_error(c, "instruction: a bitcast of something that is not a pointer");
      struct air_ptr p = v->ptr;
      p.pointee = dt->elem;
      air_set(c, &in->base, air_val_ptr(c, p));
      return true;
   }

   nir_def *x = air_get_ssa(c, in->operands[0]);
   if (!x)
      return false;
   unsigned bits = air_nir_bit_size(c, dt);
   nir_def *res;
   /* (the K40's) odd widths: a signed reading of one sign-extends it from its own top bit first,
    * and a result of one is wrapped to its width after (zero-extension needs neither) */
   unsigned src_odd = odd_width(st), dst_odd = odd_width(dt);
   if (src_odd && x->bit_size > 1 && (in->sub == AIR_CAST_SEXT || in->sub == AIR_CAST_SITOFP))
      x = odd_sext(c, x, src_odd);
   switch (in->sub) {
   case AIR_CAST_TRUNC:
      res = bits == 1 ? nir_i2b(&c->b, nir_iand_imm(&c->b, x, 1)) : nir_u2uN(&c->b, x, bits);
      break;
   case AIR_CAST_ZEXT:
      res = x->bit_size == 1 ? nir_b2iN(&c->b, x, bits) : nir_u2uN(&c->b, x, bits);
      break;
   case AIR_CAST_SEXT:
      res = x->bit_size == 1 ? nir_ineg(&c->b, nir_b2iN(&c->b, x, bits))
                             : nir_i2iN(&c->b, x, bits);
      break;
   case AIR_CAST_FPTOUI: res = nir_f2uN(&c->b, x, bits); break;
   case AIR_CAST_FPTOSI: res = nir_f2iN(&c->b, x, bits); break;
   case AIR_CAST_UITOFP:
      res = x->bit_size == 1 ? nir_b2fN(&c->b, x, bits) : nir_u2fN(&c->b, x, bits);
      break;
   case AIR_CAST_SITOFP:
      res = x->bit_size == 1 ? nir_fneg(&c->b, nir_b2fN(&c->b, x, bits))
                             : nir_i2fN(&c->b, x, bits);
      break;
   case AIR_CAST_FPTRUNC: res = nir_f2fN(&c->b, x, bits); break;
   case AIR_CAST_FPEXT: res = nir_f2fN(&c->b, x, bits); break;
   /* A bitcast moves no bits: it renames them. When the two types have the
    * same shape -- the same component count and the same component width --
    * the rename is a NIR `mov`, because a NIR def carries a width and a
    * component count and no notion of float or integer, so `i32 -> float` and
    * `<4 x i32> -> <4 x float>` are already the same def.
    *
    * When the shape differs the bits have to be redistributed between
    * components, and NIR has an operation for exactly one redistribution of
    * exactly one width: pack_32_2x16 and unpack_32_2x16. That is the whole of
    * what this corpus asks for, and the number is the reason this is two cases
    * and not a general repacker -- `tools/air/typecensus.py` over all 7 879 of
    * Resident Evil 4's modules, reading the types out of llvm-dis rather than
    * out of our own reader, finds 111 657 bitcasts of 14 distinct type pairs,
    * and the ONLY two that change shape are:
    *
    *     i32        -> <2 x half>    44 136 of them, in 2 927 modules
    *     <2 x half> -> i32            4 333 of them, in   688 modules
    *
    * with 0 shape-changing bitcasts in the whole 456-module system corpus.
    * There is no third shape to be found behind these, so the pair below is
    * not a sample of a family: it is the family. Anything else keeps a refusal
    * -- and one that names the two shapes, so that a third, if some other
    * library has one, arrives as an arithmetic fact instead of a mystery.
    *
    * The half/half-pair of an `i32` is how an HLSL `min16float2` reaches here
    * through SPIRV-Cross: the pair travels through the shader packed in one
    * 32-bit register and is unpacked where it is used.
    *
    * Keyed on the SHAPE and not on the AIR type names, deliberately. NIR's
    * SSA has no float at 32 bits that is distinct from an integer at 32 bits,
    * so `float -> <2 x half>` -- which this corpus does not contain -- is the
    * same bit movement as `i32 -> <2 x half>` and is right for the same
    * reason. What a case keyed on the names would buy is a refusal for a
    * module whose bits are being moved correctly.
    *
    * Which half goes where is little-endian, which is not a choice: LLVM lays
    * element 0 of a vector at the lowest address, so element 0 of the
    * `<2 x half>` is bits 0..15 of the `i32`, and `unpack_32_2x16` is defined
    * `dst.x = src0.x; dst.y = src0.x >> 16` -- the same halves in the same
    * order. Getting that backwards would not crash and would not look wrong:
    * both halves are still finite halves, so the shader would draw with every
    * pair of 16-bit values transposed. tools/air/loweringcheck.py gives the
    * two halves values that cannot be confused for each other (13 and 113, 1
    * and -2) and checks them twice -- against LLVM running the same module on
    * this processor, and against the four numbers written out in the case
    * list, which come from Python's own binary16 codec and so are not LLVM's
    * endianness restated. It also says what the transposed answer would have
    * been. The drawn reference is NOT available for these: softpipe's
    * nir_to_tgsi has no 16-bit arithmetic at all, with or without a bitcast.
    */
   case AIR_CAST_BITCAST: {
      unsigned dn = air_nir_components(dt), sn = air_nir_components(st);
      unsigned db = bits, sb = air_nir_bit_size(c, st);
      if (dn == sn && db == sb)
         res = nir_mov(&c->b, x);
      else if (sn == 1 && sb == 32 && dn == 2 && db == 16)
         res = nir_unpack_32_2x16(&c->b, x);
      else if (sn == 2 && sb == 16 && dn == 1 && db == 32)
         res = nir_pack_32_2x16(&c->b, x);
      /* (the K40's, 11-17) any other repacking of the same bits between 8-, 16-, 32- and 64-bit lanes, with the
       * same little-endian rule as the two above (lane 0 the lowest bits): nir_extract_bits, which NIR's own
       * passes use for the same thing. iOS 16.5's image: i32 -> <4 x i8> (25 modules), <4 x i16> <-> <2 x i32>,
       * i16 <-> <2 x i8>, <4 x i8> -> i32. */
      else if (dn * db == sn * sb && db >= 8 && sb >= 8 && util_is_power_of_two_nonzero(db) &&
               util_is_power_of_two_nonzero(sb) && db <= 64 && sb <= 64 && dn <= NIR_MAX_VEC_COMPONENTS)
         res = nir_extract_bits(&c->b, &x, 1, 0, dn, db);
      else
         return air_error(c, "instruction: a bitcast from %u x %u bits to %u x %u bits, "
                             "which is a repacking this frontend does not do",
                          sn, sb, dn, db);
      break;
   }
   default:
      return air_error(c, "instruction: cast %u", in->sub);
   }
   if (dst_odd && res->bit_size > 1)
      res = odd_mask(c, res, dst_odd);
   air_set(c, &in->base, air_val_ssa(c, res));
   return true;
}

static bool
translate_cmp(struct air_ctx *c, const struct air_inst *in)
{
   nir_def *x = air_get_ssa(c, in->operands[0]);
   nir_def *y = air_get_ssa(c, in->operands[1]);
   if (!x || !y)
      return false;
   /* (the K40's) an odd width compared as signed: both sides sign-extended from its top bit */
   unsigned odd = odd_width(in->operands[0]->type);
   if (odd && x->bit_size > 1 && (in->sub == AIR_ICMP_SGT || in->sub == AIR_ICMP_SGE ||
                                  in->sub == AIR_ICMP_SLT || in->sub == AIR_ICMP_SLE)) {
      x = odd_sext(c, x, odd);
      y = odd_sext(c, y, odd);
   }
   nir_def *res;
   switch (in->sub) {
   /* NaN never appears in these shaders (nnan is set on every one), so the
    * ordered and unordered forms of a comparison are the same comparison;
    * what differs is only the answer when an operand is NaN.
    */
   case AIR_FCMP_OEQ: case AIR_FCMP_UEQ: res = nir_feq(&c->b, x, y); break;
   case AIR_FCMP_ONE: case AIR_FCMP_UNE: res = nir_fneu(&c->b, x, y); break;
   case AIR_FCMP_OGT: case AIR_FCMP_UGT: res = nir_flt(&c->b, y, x); break;
   case AIR_FCMP_OGE: case AIR_FCMP_UGE: res = nir_fge(&c->b, x, y); break;
   case AIR_FCMP_OLT: case AIR_FCMP_ULT: res = nir_flt(&c->b, x, y); break;
   case AIR_FCMP_OLE: case AIR_FCMP_ULE: res = nir_fge(&c->b, y, x); break;
   case AIR_FCMP_ORD: res = nir_iand(&c->b, nir_feq(&c->b, x, x), nir_feq(&c->b, y, y)); break;
   case AIR_FCMP_UNO: res = nir_ior(&c->b, nir_fneu(&c->b, x, x), nir_fneu(&c->b, y, y)); break;
   case AIR_FCMP_FALSE: res = nir_imm_false(&c->b); break;
   case AIR_FCMP_TRUE: res = nir_imm_true(&c->b); break;
   case AIR_ICMP_EQ: res = nir_ieq(&c->b, x, y); break;
   case AIR_ICMP_NE: res = nir_ine(&c->b, x, y); break;
   case AIR_ICMP_UGT: res = nir_ult(&c->b, y, x); break;
   case AIR_ICMP_UGE: res = nir_uge(&c->b, x, y); break;
   case AIR_ICMP_ULT: res = nir_ult(&c->b, x, y); break;
   case AIR_ICMP_ULE: res = nir_uge(&c->b, y, x); break;
   case AIR_ICMP_SGT: res = nir_ilt(&c->b, y, x); break;
   case AIR_ICMP_SGE: res = nir_ige(&c->b, x, y); break;
   case AIR_ICMP_SLT: res = nir_ilt(&c->b, x, y); break;
   case AIR_ICMP_SLE: res = nir_ige(&c->b, y, x); break;
   default:
      return air_error(c, "instruction: comparison %u", in->sub);
   }
   air_set(c, &in->base, air_val_ssa(c, res));
   return true;
}

/* an aggregate value's field, by the index path of extract/insertvalue */
static struct air_val **
agg_slot(struct air_ctx *c, struct air_val *agg, const uint32_t *idx, unsigned n)
{
   /* extractvalue and insertvalue always carry at least one index. Without this
    * the loop below never runs and the function returns the address of its own
    * parameter -- which gcc points out (-Wreturn-local-addr) and which would be
    * a write through a dead stack slot if anything ever took the path.
    */
   if (!n) {
      air_error(c, "instruction: an aggregate access with no index");
      return NULL;
   }
   struct air_val **slot = &agg;
   for (unsigned i = 0; i < n; i++) {
      if (!*slot || (*slot)->kind != AIR_VAL_AGG || idx[i] >= (*slot)->num_elems) {
         air_error(c, "instruction: an aggregate index out of its value");
         return NULL;
      }
      slot = &(*slot)->elems[idx[i]];
   }
   return slot;
}

/* (the K40's, 11-17) the type of an aggregate's member `i` */
static const struct air_type *
agg_member_type(const struct air_type *t, uint32_t i)
{
   if (!t)
      return NULL;
   if (t->kind == AIR_TYPE_STRUCT)
      return i < t->num_members ? t->members[i] : NULL;
   if (t->kind == AIR_TYPE_ARRAY)
      return t->elem;
   return NULL;
}

/*
 * (the K40's, 11-17) agg_slot for a path deeper than one level into a value that is partly undef: an undef
 * aggregate is an AGG whose fields stay NULL until insertvalue puts something there (air_constant_val), so
 * `insertvalue %S undef, float %x, 0, 0, 0` -- RenderBox's fragment shaders, CoreRE's debug ones, SceneKit's
 * standard_frag: 26 of the iOS 16.5 image's entry points -- met a NULL field at its second index. With `create`,
 * a NULL field on the path that is itself a struct or an array becomes an AGG of its own; without, a NULL field
 * on the path makes *undef true (a field of an undef aggregate) and returns NULL.
 */
static struct air_val **
agg_slot_typed(struct air_ctx *c, struct air_val *agg, const struct air_type *t, const uint32_t *idx,
               unsigned n, bool create, bool *undef)
{
   if (!n) {
      air_error(c, "instruction: an aggregate access with no index");
      return NULL;
   }
   struct air_val **slot = &agg;
   for (unsigned i = 0; i < n; i++) {
      if (!*slot && i > 0) {
         if (!create) {
            *undef = true;
            return NULL;
         }
         if (t && (t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_ARRAY))
            *slot = air_val_agg(c, t->kind == AIR_TYPE_STRUCT ? t->num_members : (unsigned)t->count);
      }
      if (!*slot || (*slot)->kind != AIR_VAL_AGG || idx[i] >= (*slot)->num_elems) {
         air_error(c, "instruction: an aggregate index out of its value");
         return NULL;
      }
      slot = &(*slot)->elems[idx[i]];
      t = agg_member_type(t, idx[i]);
   }
   return slot;
}

static struct air_val *
clone_val(struct air_ctx *c, const struct air_val *v)
{
   if (!v)
      return NULL;
   struct air_val *n = rzalloc(c->mem_ctx, struct air_val);
   *n = *v;
   if (v->kind == AIR_VAL_AGG) {
      n->elems = rzalloc_array(c->mem_ctx, struct air_val *, MAX2(v->num_elems, 1));
      for (unsigned i = 0; i < v->num_elems; i++)
         n->elems[i] = clone_val(c, v->elems[i]);
   }
   return n;
}

/* What a value turned out to be, for a message that has to be read without the
 * module in hand. A refusal that only says "not constant" sends the reader to
 * llvm-dis to find out which of six things it was, and the three kernels that
 * stopped on a shuffle mask cost exactly that detour.
 */
static const char *
air_value_kind_name(const struct air_value *v)
{
   if (!v)
      return "nothing";
   const struct air_constant *c = air_value_as_constant(v);
   if (!c) {
      switch (v->kind) {
      case AIR_VALUE_GLOBAL:      return "a global";
      case AIR_VALUE_FUNCTION:    return "a function";
      case AIR_VALUE_ARGUMENT:    return "a function argument";
      case AIR_VALUE_INSTRUCTION: return "an instruction";
      case AIR_VALUE_METADATA:    return "metadata";
      default:                    return "a value of an unknown kind";
      }
   }
   switch (c->ckind) {
   case AIR_CONST_INT:       return "an integer";
   case AIR_CONST_FLOAT:     return "a float";
   case AIR_CONST_NULL:      return "zeroinitializer";
   case AIR_CONST_UNDEF:     return "undef";
   case AIR_CONST_POISON:    return "poison";
   case AIR_CONST_AGGREGATE: return "an aggregate of constants";
   case AIR_CONST_DATA:      return "a vector of plain integers";
   case AIR_CONST_EXPR:      return "a constant expression";
   }
   return "a constant of an unknown kind";
}

/*
 * (2026-12-21; HAKIOS_AIR_SPLIT_LOCALS=1, boot-arg metal_split_locals=1, off by default) AN ALLOCA AS A LOCAL OF ITS
 * OWN. Every alloca is bytes of one scratch block here (AIR_OP_ALLOCA below), which ir3 makes private memory: an ldp or
 * stp through the caches for every access, by every pixel. Mesa's own frontends hand ir3 each local array as a
 * function_temp variable instead, and ir3 then keeps it in registers when it is at most 256 bytes (an indirect register
 * array, nir_lower_locals_to_regs), takes one that is only filled with constants as constant data
 * (nir_opt_large_constants), and gives private memory only to a bigger one (nir_lower_vars_to_scratch's threshold in
 * ir3_nir.c). air_finalize.c scratch_to_local_array did that for a shader's WHOLE scratch when it is 256 bytes or
 * less, so a shader with many small arrays kept them all in private memory: Unity's HLSLcc writes D3D's indexable
 * temporaries as one `alloca [12 x <4 x float>]` each, and Yamanote Rush's cab LCD fragment shader has 19 of them,
 * 3648 bytes of scratch -- 249 stp and 284 ldp a pixel (ir3: 5044 instructions), the draws that took its 4x MSAA
 * scene pass from ~42 to ~120 ms a frame (gputrace, 12-21).
 *
 * So an alloca whose address is only ever (through getelementptrs and pointer bitcasts of it) the address of loads
 * and stores of 32-bit numbers (float, i32 and vectors of them, aligned to 4), of llvm.memcpy / llvm.memset and of
 * llvm.lifetime markers, becomes a uint[size / 4] of its own, and its accesses that array's words. Anything else
 * that touches it -- a phi or select of its address, a call that takes it, a store of the address itself, a 8-, 16-
 * or 64-bit access, ptrtoint, an atomic -- keeps it in scratch as before, which is decided from the whole function
 * before its first instruction is translated (split_look), so a pointer into such a local is never merged with
 * another one. A shader none of whose allocas is split translates exactly as before.
 */
bool
air_split_locals_enabled(void)
{
   static int on = -1;

   if (on < 0) {
      const char *e = getenv("HAKIOS_AIR_SPLIT_LOCALS");
      on = e && e[0] == '1';
   }
   return on;
}

/* a load or store of this type: 32-bit numbers, one to four of them */
static bool
split_word_type(const struct air_type *t)
{
   if (t && t->kind == AIR_TYPE_VECTOR) {
      if (t->count < 1 || t->count > 4)
         return false;
      t = t->elem;
   }
   return t && (t->kind == AIR_TYPE_FLOAT || (t->kind == AIR_TYPE_INT && t->bits == 32));
}

static const struct air_inst *
split_root(struct hash_table *root, const struct air_value *v)
{
   struct hash_entry *e = v ? _mesa_hash_table_search(root, v) : NULL;
   return e ? e->data : NULL;
}

/* the byte offset of v from its alloca when every getelementptr on the way has constant indices (gep_into's walk);
 * false otherwise. For llvm.memcpy / llvm.memset, which carry no alignment the reader keeps: their 4-byte pieces
 * (air_intrinsics.c) must start on a word of the local. */
static bool
split_const_offset(struct air_ctx *c, struct hash_table *root, const struct air_value *v, uint64_t *off,
                   unsigned depth)
{
   const struct air_inst *in = air_value_as_inst(v);
   if (!in || depth > 64)
      return false;
   if (in->op == AIR_OP_ALLOCA) {
      *off = 0;
      return true;
   }
   if (in->op == AIR_OP_CAST)
      return split_const_offset(c, root, in->operands[0], off, depth + 1);
   if (in->op != AIR_OP_GEP || in->num_operands < 2 || !split_root(root, in->operands[0]) ||
       !split_const_offset(c, root, in->operands[0], off, depth + 1))
      return false;
   const struct air_type *t = in->aux_type;
   uint64_t idx;
   if (!air_const_uint(in->operands[1], &idx))
      return false;
   *off += idx * air_type_alloc_size(c->m, t);
   for (unsigned i = 2; i < in->num_operands; i++) {
      if (!air_const_uint(in->operands[i], &idx))
         return false;
      if (t->kind == AIR_TYPE_STRUCT) {
         if (idx >= t->num_members)
            return false;
         *off += air_struct_member_offset(c->m, t, (unsigned)idx);
         t = t->members[idx];
      } else if (t->kind == AIR_TYPE_ARRAY || t->kind == AIR_TYPE_VECTOR) {
         *off += idx * (t->kind == AIR_TYPE_ARRAY ? air_type_alloc_size(c->m, t->elem)
                                                  : MAX2(air_type_bit_size(t->elem) / 8, 1));
         t = t->elem;
      } else {
         return false;
      }
   }
   return true;
}

/* which allocas of f split_locals takes (above): into c->split_fit */
static void
split_look(struct air_ctx *c, const struct air_function *f)
{
   _mesa_set_add(c->split_looked, f);
   /* value -> the alloca it is the address of, or an address into */
   struct hash_table *root = _mesa_pointer_hash_table_create(NULL);
   struct set *unfit = _mesa_pointer_set_create(NULL);
   bool any = false;

   for (unsigned bi = 0; bi < f->num_blocks; bi++)
      for (unsigned i = 0; i < f->blocks[bi].num_insts; i++) {
         const struct air_inst *in = f->blocks[bi].insts[i];
         if (in->op == AIR_OP_ALLOCA) {
            _mesa_hash_table_insert(root, &in->base, (void *)in);
            any = true;
         }
      }
   /* the getelementptrs and pointer bitcasts of them, to a fixed point (the blocks' order is not the order of
    * definition across a back edge) */
   for (bool grew = any; grew;) {
      grew = false;
      for (unsigned bi = 0; bi < f->num_blocks; bi++)
         for (unsigned i = 0; i < f->blocks[bi].num_insts; i++) {
            const struct air_inst *in = f->blocks[bi].insts[i];
            bool derives = in->op == AIR_OP_GEP ||
                           (in->op == AIR_OP_CAST && in->sub == AIR_CAST_BITCAST && in->base.type &&
                            in->base.type->kind == AIR_TYPE_POINTER);
            if (!derives || !in->num_operands || _mesa_hash_table_search(root, &in->base))
               continue;
            const struct air_inst *r = split_root(root, in->operands[0]);
            if (r) {
               _mesa_hash_table_insert(root, &in->base, (void *)r);
               grew = true;
            }
         }
   }
   /* every use of every such address */
   for (unsigned bi = 0; any && bi < f->num_blocks; bi++)
      for (unsigned i = 0; i < f->blocks[bi].num_insts; i++) {
         const struct air_inst *in = f->blocks[bi].insts[i];
         for (unsigned k = 0; k < in->num_operands; k++) {
            const struct air_inst *r = split_root(root, in->operands[k]);
            if (!r)
               continue;
            bool fit = false;
            switch (in->op) {
            case AIR_OP_GEP:
               fit = k == 0;
               break;
            case AIR_OP_CAST:
               fit = k == 0 && in->sub == AIR_CAST_BITCAST && in->base.type &&
                     in->base.type->kind == AIR_TYPE_POINTER;
               break;
            case AIR_OP_LOAD:
               fit = k == 0 && !in->is_volatile && split_word_type(in->base.type) && (!in->align || in->align >= 4);
               break;
            case AIR_OP_STORE:
               fit = k == 1 && !in->is_volatile && split_word_type(in->operands[0]->type) &&
                     (!in->align || in->align >= 4);
               break;
            case AIR_OP_CALL: {
               const char *name = in->operands[0] ? in->operands[0]->name : NULL;
               uint64_t at;
               fit = k > 0 && name && !strncmp(name, "llvm.lifetime.", 14);
               if (k > 0 && name && ((!strncmp(name, "llvm.memset.", 12) && k == 1) ||
                                     (!strncmp(name, "llvm.memcpy.", 12) && (k == 1 || k == 2))))
                  fit = split_const_offset(c, root, in->operands[k], &at, 0) && at % 4 == 0;
               break;
            }
            default:
               break;
            }
            if (!fit)
               _mesa_set_add(unfit, r);
         }
      }
   for (unsigned bi = 0; any && bi < f->num_blocks; bi++)
      for (unsigned i = 0; i < f->blocks[bi].num_insts; i++) {
         const struct air_inst *in = f->blocks[bi].insts[i];
         uint64_t count;
         if (in->op != AIR_OP_ALLOCA || _mesa_set_search(unfit, in) || !air_const_uint(in->operands[0], &count))
            continue;
         uint64_t size = air_type_alloc_size(c->m, in->aux_type) * count;
         unsigned align = MAX2(in->align, air_type_abi_align(c->m, in->aux_type));
         if (size && size % 4 == 0 && size <= (1u << 20) && align >= 4)
            _mesa_set_add(c->split_fit, in);
      }
   _mesa_hash_table_destroy(root, NULL);
   _mesa_set_destroy(unfit, NULL);
}

/* (2026-12-21) the local of its own an alloca becomes (split_locals above), or NULL: scratch */
static nir_variable *
split_local(struct air_ctx *c, const struct air_inst *in, uint64_t size)
{
   if (!air_split_locals_enabled() || !c->fn)
      return NULL;
   if (!c->split_looked) {
      c->split_looked = _mesa_pointer_set_create(c->mem_ctx);
      c->split_fit = _mesa_pointer_set_create(c->mem_ctx);
   }
   if (!_mesa_set_search(c->split_looked, c->fn))
      split_look(c, c->fn);
   if (!_mesa_set_search(c->split_fit, in) ||
       (uint64_t)MAX2(c->split_next, AIR_SPLIT_BASE) + size + 64 > 0xf0000000ull)   /* (its range is not endless) */
      return NULL;
   /* a uvec4[] for an array of 16-byte vectors of 32-bit numbers, a uint[] otherwise (local_access says why) */
   const struct air_type *t = in->aux_type, *e = t && t->kind == AIR_TYPE_ARRAY ? t->elem : NULL;
   unsigned align = MAX2(in->align, air_type_abi_align(c->m, in->aux_type));
   bool vec4 = e && e->kind == AIR_TYPE_VECTOR && (e->count == 3 || e->count == 4) && split_word_type(e) &&
               air_type_alloc_size(c->m, e) == 16 && size % 16 == 0 && align >= 16;
   const struct glsl_type *type =
      vec4 ? glsl_array_type(glsl_vector_type(GLSL_TYPE_UINT, 4), (unsigned)(size / 16), 16)
           : glsl_array_type(glsl_uint_type(), (unsigned)(size / 4), 4);
   /* shader_temp and not a function's local: a callee may be handed the address (the caller's resolution), and it
    * is a function of its own until nir_inline_functions; nir_lower_global_vars_to_local makes it the entry point's
    * local after that (air_to_nir's end) */
   c->split_made++;
   return nir_variable_create(c->nir, nir_var_shader_temp, type, in->base.name ? in->base.name : "air_local");
}

static bool
translate_instruction(struct air_ctx *c, const struct air_inst *in)
{
   switch (in->op) {
   case AIR_OP_BINOP:
      return translate_binop(c, in);
   case AIR_OP_UNOP: {
      nir_def *x = air_get_ssa(c, in->operands[0]);
      if (!x)
         return false;
      air_set(c, &in->base, air_val_ssa(c, nir_fneg(&c->b, x)));
      return true;
   }
   case AIR_OP_CAST:
      return translate_cast(c, in);
   case AIR_OP_CMP:
      return translate_cmp(c, in);
   case AIR_OP_GEP:
      return translate_gep(c, in);
   case AIR_OP_SELECT: {
      /* (2026-12-14, S2.5) a select the pipeline's constants decide (body_known) is the side it takes and nothing
       * else: no load through the other side, which may be a buffer they left out (fc_gate) */
      uint64_t decided;
      if (in->num_operands == 3 && body_known(c, in->operands[0], &decided, 0)) {
         struct air_val *taken = air_get(c, in->operands[decided & 1 ? 1 : 2]);
         if (!taken)
            return false;
         c->decided_selects++;
         air_set(c, &in->base, taken);
         return true;
      }
      /* A select between two POINTERS, which the GL-on-Metal uber shaders use
       * to fall back on a module constant array when the pipeline bound no
       * buffer. It is not a number, so it cannot be a bcsel here; the choice
       * is kept and made where the pointer is loaded through.
       */
      struct air_val *pa = air_get(c, in->operands[1]);
      struct air_val *pb = air_get(c, in->operands[2]);
      if (!pa || !pb)
         return false;
      if (val_is_pointerish(pa) || val_is_pointerish(pb)) {
         if (!val_is_pointerish(pa) || !val_is_pointerish(pb))
            return air_error(c, "instruction: a select between a pointer and "
                                "something that is not one");
         /* A choice between two members of an argument buffer cannot be kept
          * the way a choice between two buffers can: AIR_VAL_PTR_SELECT loads
          * both sides and selects the values, and a texture or a sampler is
          * not a value to load. Two names for ONE member is no choice at all
          * and is answered; anything else is refused rather than drawn over
          * whichever of the two the code happened to take.
          */
         if ((pa->kind == AIR_VAL_PTR && pa->ptr.class == AIR_PTR_ARGBUF) ||
             (pb->kind == AIR_VAL_PTR && pb->ptr.class == AIR_PTR_ARGBUF)) {
            if (pa->kind == AIR_VAL_PTR && pb->kind == AIR_VAL_PTR &&
                same_ptr(&pa->ptr, &pb->ptr)) {
               air_set(c, &in->base, pa);
               return true;
            }
            return air_error(c, "instruction: a select between two different places in "
                                "an argument buffer");
         }
         nir_def *pc = air_get_ssa(c, in->operands[0]);
         if (!pc)
            return false;
         if (pc->num_components != 1)
            return air_error(c, "instruction: a vector select between pointers");
         air_set(c, &in->base, air_val_ptr_select(c, pc, pa, pb));
         return true;
      }
      nir_def *cond = air_get_ssa(c, in->operands[0]);
      nir_def *x = air_get_ssa(c, in->operands[1]);
      nir_def *y = air_get_ssa(c, in->operands[2]);
      if (!cond || !x || !y)
         return false;
      if (cond->num_components > 1 && cond->num_components != x->num_components)
         return air_error(c, "instruction: a select whose condition does not match its values");
      air_set(c, &in->base, air_val_ssa(c, nir_bcsel(&c->b, cond, x, y)));
      return true;
   }
   case AIR_OP_EXTRACTELT: {
      if (odd_vector(in->operands[0]->type)) {
         /* (12-09) a lane of an odd-width vector (odd_vector): the lane, or at a run-time index the lane it names */
         struct air_val *agg = air_get(c, in->operands[0]);
         nir_def *i = air_get_ssa(c, in->operands[1]);
         if (!agg || !i)
            return false;
         unsigned bits = air_nir_bit_size(c, in->base.type), n = vector_lanes(agg);
         if (agg->kind != AIR_VAL_AGG)
            return air_error(c, "instruction: an extractelement of a %u-lane vector that is not its lanes", n);
         if (i->bit_size == 1)
            i = nir_b2i32(&c->b, i);
         nir_def *r;
         if (nir_src_is_const(nir_src_for_ssa(i))) {
            uint64_t k = nir_src_as_uint(nir_src_for_ssa(i));
            r = k < n ? vector_lane(c, agg, k, bits) : nir_undef(&c->b, 1, bits);
         } else {
            r = vector_lane(c, agg, 0, bits);
            for (unsigned k = 1; k < n; k++)
               r = nir_bcsel(&c->b, nir_ieq_imm(&c->b, i, k), vector_lane(c, agg, k, bits), r);
         }
         air_set(c, &in->base, air_val_ssa(c, r));
         return true;
      }
      nir_def *v = air_get_ssa(c, in->operands[0]);
      nir_def *i = air_get_ssa(c, in->operands[1]);
      if (!v || !i)
         return false;
      /* (the K40's, 11-17) an i1 index -- `extractelement <2 x T> %v, i1 %c`, which LLVM makes of a select between
       * two lanes (RenderBox's stroke fragment shaders) -- is a boolean in NIR and has no u2u32: b2i32 */
      air_set(c, &in->base, air_val_ssa(c, nir_vector_extract(&c->b, v, i->bit_size == 1 ? nir_b2i32(&c->b, i)
                                                                                       : nir_u2u32(&c->b, i))));
      return true;
   }
   case AIR_OP_INSERTELT: {
      if (odd_vector(in->base.type)) {
         /* (12-09) a lane of an odd-width vector (odd_vector) replaced: new lanes, the one named the value -- at a
          * run-time index each lane chosen by a compare, as nir_vector_insert does it */
         struct air_val *agg = air_get(c, in->operands[0]);
         nir_def *x = air_get_ssa(c, in->operands[1]);
         nir_def *i = air_get_ssa(c, in->operands[2]);
         if (!agg || !x || !i)
            return false;
         unsigned bits = air_nir_bit_size(c, in->base.type->elem), n = in->base.type->count;
         if (agg->kind != AIR_VAL_AGG || agg->num_elems != n)
            return air_error(c, "instruction: an insertelement into a %u-lane vector that is not its lanes", n);
         if (i->bit_size == 1)
            i = nir_b2i32(&c->b, i);
         struct air_val *r = air_val_agg(c, n);
         bool imm = nir_src_is_const(nir_src_for_ssa(i));
         uint64_t at = imm ? nir_src_as_uint(nir_src_for_ssa(i)) : 0;
         for (unsigned k = 0; k < n; k++) {
            nir_def *lane = vector_lane(c, agg, k, bits);
            if (imm)
               r->elems[k] = air_val_ssa(c, k == at ? x : lane);
            else
               r->elems[k] = air_val_ssa(c, nir_bcsel(&c->b, nir_ieq_imm(&c->b, i, k), x, lane));
         }
         air_set(c, &in->base, r);
         return true;
      }
      nir_def *v = air_get_ssa(c, in->operands[0]);
      nir_def *x = air_get_ssa(c, in->operands[1]);
      nir_def *i = air_get_ssa(c, in->operands[2]);
      if (!v || !x || !i)
         return false;
      if (!nir_src_is_const(nir_src_for_ssa(i))) {
         /* (the K40's) at a run-time index: each lane takes the new value where the index names it
          * (nir_vector_insert's compare and select) -- Impeller's sRGB/linear filters write a
          * colour's lanes in a loop (refused until 2026-11-10: LinearToSrgbFilter,
          * SrgbToLinearFilter) */
         air_set(c, &in->base, air_val_ssa(c, nir_vector_insert(&c->b, v, x, i->bit_size == 1 ? nir_b2i32(&c->b, i)
                                                                                             : nir_u2u32(&c->b, i))));
         return true;
      }
      air_set(c, &in->base,
              air_val_ssa(c, nir_vector_insert_imm(&c->b, v, x,
                                                   nir_src_as_uint(nir_src_for_ssa(i)))));
      return true;
   }
   case AIR_OP_SHUFFLEVEC: {
      /* (12-09) an odd-width vector (odd_vector) on either side, or as the result, is its lanes: the operands as
       * values, a lane taken from either by vector_lane, the result built as lanes when it is one */
      struct air_val *xv = NULL, *yv = NULL;
      const bool lanes = odd_vector(in->operands[0]->type) || odd_vector(in->operands[1]->type) ||
                         odd_vector(in->base.type);
      nir_def *x = NULL, *y = NULL;
      if (lanes) {
         xv = air_get(c, in->operands[0]);
         yv = air_get(c, in->operands[1]);
         if (!xv || !yv)
            return false;
      } else {
         x = air_get_ssa(c, in->operands[0]);
         y = air_get_ssa(c, in->operands[1]);
      }
      struct air_val *mv = air_get(c, in->operands[2]);
      if ((!lanes && (!x || !y)) || !mv)
         return false;
      unsigned n = air_nir_components(in->base.type);
      /* (W10 P3.3) an odd-width result (odd_vector) may be wider than a NIR vector: MPSNeuralNetwork's
       * MatrixFullyConnected kernels make a <64 x float> simdgroup_matrix container by a shufflevector */
      nir_def *comps_vec[NIR_MAX_VEC_COMPONENTS];
      nir_def **comps = n > NIR_MAX_VEC_COMPONENTS && odd_vector(in->base.type) ?
                        ralloc_array(c->mem_ctx, nir_def *, n) : comps_vec;
      if (n > NIR_MAX_VEC_COMPONENTS && !odd_vector(in->base.type))
         return air_error(c, "instruction: a shuffle of %u components", n);
      /* the mask is a constant vector, or zeroinitializer, or undef */
      const struct air_constant *mk = air_value_as_constant(in->operands[2]);
      for (unsigned i = 0; i < n; i++) {
         int64_t sel = 0;
         bool undef = false;
         if (mk && mk->ckind == AIR_CONST_DATA && i < mk->num_elems) {
            sel = (int32_t)mk->data[i];
         } else if (mk && mk->ckind == AIR_CONST_AGGREGATE && i < mk->num_elems) {
            const struct air_constant *e = air_value_as_constant(mk->elems[i]);
            /* The mask is an aggregate rather than plain data whenever a lane
             * is poison, so <i32 0, i32 poison, ...> -- what a Metal
             * half2-to-half4 widening compiles to -- mixes LLVM's two
             * spellings of a constant integer. air_const_uint reads both; this
             * code used to test ckind == AIR_CONST_INT by hand instead, which
             * is the whole bug.
             */
            uint64_t lane = 0;
            bool have = air_const_uint(mk->elems[i], &lane);
            if (!e || (!have && e->ckind != AIR_CONST_UNDEF &&
                       e->ckind != AIR_CONST_POISON))
               return air_error(c, "instruction: element %u of a shuffle mask is %s",
                                i, air_value_kind_name(mk->elems[i]));
            undef = !have;
            sel = have ? (int32_t)lane : 0;
         } else if (mk && (mk->ckind == AIR_CONST_NULL)) {
            sel = 0;
         } else if (mk && (mk->ckind == AIR_CONST_UNDEF || mk->ckind == AIR_CONST_POISON)) {
            undef = true;
         } else {
            return air_error(c, "instruction: a shuffle mask that is %s, with %u of the "
                                "%u elements it needs",
                             air_value_kind_name(in->operands[2]),
                             mk ? mk->num_elems : 0, n);
         }
         if (lanes) {
            unsigned bits = air_nir_bit_size(c, air_type_scalar(in->base.type));
            unsigned nx = vector_lanes(xv), ny = vector_lanes(yv);
            if (undef)
               comps[i] = nir_undef(&c->b, 1, bits);
            else if (sel < nx)
               comps[i] = vector_lane(c, xv, sel, bits);
            else if (sel - nx < ny)
               comps[i] = vector_lane(c, yv, sel - nx, bits);
            else
               return air_error(c, "instruction: a shuffle index past its inputs");
            continue;
         }
         if (undef) {
            comps[i] = nir_undef(&c->b, 1, x->bit_size);
         } else if (sel < x->num_components) {
            comps[i] = nir_channel(&c->b, x, sel);
         } else if (sel - x->num_components < y->num_components) {
            comps[i] = nir_channel(&c->b, y, sel - x->num_components);
         } else {
            return air_error(c, "instruction: a shuffle index past its inputs");
         }
      }
      if (odd_vector(in->base.type)) {
         struct air_val *r = air_val_agg(c, n);
         for (unsigned i = 0; i < n; i++)
            r->elems[i] = air_val_ssa(c, comps[i]);
         air_set(c, &in->base, r);
         return true;
      }
      air_set(c, &in->base, air_val_ssa(c, nir_vec(&c->b, comps, n)));
      return true;
   }
   case AIR_OP_EXTRACTVAL: {
      struct air_val *agg = air_get(c, in->operands[0]);
      if (!agg)
         return false;
      bool undef = false;
      struct air_val **slot = agg_slot_typed(c, agg, in->operands[0]->type, in->indices, in->num_indices,
                                             false, &undef);
      if (!slot && !undef)
         return false;
      if (undef || !*slot) {
         /* a field of an undef aggregate -- (the K40's, 11-17) itself an undef aggregate when it is a struct or an
          * array (fields NULL, as air_constant_val makes one), not a number of no width */
         const struct air_type *rt = in->base.type;
         if (rt->kind == AIR_TYPE_STRUCT || rt->kind == AIR_TYPE_ARRAY) {
            air_set(c, &in->base,
                    air_val_agg(c, rt->kind == AIR_TYPE_STRUCT ? rt->num_members : (unsigned)rt->count));
            return true;
         }
         air_set(c, &in->base,
                 air_val_ssa(c, nir_undef(&c->b, air_nir_components(in->base.type),
                                          air_nir_bit_size(c, in->base.type))));
         return true;
      }
      air_set(c, &in->base, *slot);
      return true;
   }
   case AIR_OP_INSERTVAL: {
      struct air_val *agg = air_get(c, in->operands[0]);
      struct air_val *val = air_get(c, in->operands[1]);
      if (!agg || !val)
         return false;
      struct air_val *copy = clone_val(c, agg);
      bool undef = false;
      struct air_val **slot = agg_slot_typed(c, copy, in->operands[0]->type, in->indices, in->num_indices,
                                             true, &undef);
      if (!slot)
         return false;
      *slot = val;
      air_set(c, &in->base, copy);
      return true;
   }
   case AIR_OP_FREEZE:
      air_set(c, &in->base, air_get(c, in->operands[0]));
      return c->error[0] == 0;
   case AIR_OP_ALLOCA: {
      uint64_t count;
      if (!air_const_uint(in->operands[0], &count))
         return air_error(c, "instruction: an alloca of a run-time size");
      /* A local holding a POINTER. Scratch memory cannot hold one -- a pointer
       * here is a resolution and not bytes -- so it becomes a translation-time
       * slot instead, when and only when that is sound: see AIR_VAL_SLOT. The
       * two GL-on-Metal fragment shaders store their last two buffer arguments
       * into such a local and never read them back, which LLVM left behind and
       * which used to stop the module at "a pointer where a number belongs".
       */
      uint64_t size = air_type_alloc_size(c->m, in->aux_type) * count;
      unsigned align = MAX2(in->align, air_type_abi_align(c->m, in->aux_type));
      /* (2026-12-21, HAKIOS_AIR_SPLIT_LOCALS=1) or a local of its own (split_locals): no scratch, and an address in
       * a range of its own (AIR_SPLIT_BASE on) that no scratch access, pointer slot or program-scope variable can
       * name -- such an address is only ever compared and offset, and local_access takes the base off again */
      nir_variable *local = split_local(c, in, size);
      if (local) {
         c->split_next = ALIGN_POT(MAX2(c->split_next, AIR_SPLIT_BASE), MAX2(align, 1));
         struct air_ptr p = {
            .class = AIR_PTR_SCRATCH,
            .offset = nir_imm_int(&c->b, c->split_next),
            .pointee = in->aux_type,
            .local = local,
            .local_base = c->split_next,
         };
         c->split_next += size;
         air_set(c, &in->base, air_val_ptr(c, p));
         return true;
      }
      c->scratch_size = ALIGN_POT(c->scratch_size, MAX2(align, 1));
      struct air_ptr p = {
         .class = AIR_PTR_SCRATCH,
         .offset = nir_imm_int(&c->b, c->scratch_size),
         .pointee = in->aux_type,
      };
      c->scratch_size += size;
      air_set(c, &in->base, air_val_ptr(c, p));
      return true;
   }
   case AIR_OP_LOAD: {
      if (in->is_volatile)
         c->ordered_ssbo = true;
      /* (2026-12-14, S2.5) a pointer a module constant holds, with a pipeline's own constants: pointer_in_constant */
      if (c->options && c->options->specialize && in->base.type && in->base.type->kind == AIR_TYPE_POINTER) {
         const struct air_value *held = pointer_in_constant(c, in->operands[0]);
         if (held) {
            struct air_val *hv = air_get(c, held);
            if (!hv)
               return false;
            air_set(c, &in->base, hv);
            return true;
         }
      }
      /* (2026-12-14, S2.5) a value the pipeline's constants decide (body_known: a function constant, a program-scope
       * variable the static initializers set, a field of one) is that number here, so that NIR folds what follows
       * as Metal's specialisation does; and a read of such a variable this cannot decide is why the initializers
       * are translated after all (needs_static_init) */
      bool specialized_body = c->options && c->options->specialize && !c->in_static_init &&
                              !(c->fn && c->fn->section && !strcmp(c->fn->section, "air.static_init"));
      uint64_t word;
      if (specialized_body && fc_vbits(in->base.type) && body_known(c, &in->base, &word, 0)) {
         const struct air_type *lt = in->base.type;
         nir_def *imm;
         if (lt->kind == AIR_TYPE_VECTOR) {
            unsigned eb = lt->elem->bits, nb = air_nir_bit_size(c, lt);
            nir_def *comp[NIR_MAX_VEC_COMPONENTS];
            if (lt->count > NIR_MAX_VEC_COMPONENTS)
               return air_error(c, "instruction: a load of a %u-wide vector", (unsigned)lt->count);
            for (unsigned k = 0; k < lt->count; k++)
               comp[k] = nir_imm_intN_t(&c->b, (word >> (k * eb)) & ((1ull << eb) - 1), nb);
            imm = nir_vec(&c->b, comp, (unsigned)lt->count);
         } else if (lt->bits == 1) {
            imm = nir_imm_bool(&c->b, word & 1);
         } else {
            imm = nir_imm_intN_t(&c->b, word, air_nir_bit_size(c, lt));
         }
         air_set(c, &in->base, air_val_ssa(c, imm));
         return true;
      }
      struct air_val *p = air_get(c, in->operands[0]);
      if (!p)
         return false;
      if (specialized_body && p->kind == AIR_VAL_PTR_SELECT)
         c->needs_static_init = true;
      /* (a local of its own, split_locals, is an alloca and never a program-scope variable) */
      if (specialized_body && p->kind == AIR_VAL_PTR && p->ptr.class == AIR_PTR_SCRATCH && !p->ptr.local) {
         /* (scratch below globals_scratch_end is the program-scope variables'; a place not known here may be) */
         if (p->ptr.offset && !nir_src_is_const(nir_src_for_ssa(p->ptr.offset)))
            c->needs_static_init = true;
         else if ((p->ptr.offset ? nir_src_as_uint(nir_src_for_ssa(p->ptr.offset)) : 0) < c->globals_scratch_end)
            c->needs_static_init = true;
      }
      if (p->kind == AIR_VAL_PTR_SELECT) {
         nir_def *res = load_through_choice(c, p, in->base.type, in->align);
         if (!res)
            return false;
         air_set(c, &in->base, air_val_ssa(c, res));
         return true;
      }
      if (p->kind != AIR_VAL_PTR)
         return air_error(c, "instruction: a load from something that is not a pointer");
      /* An argument buffer resolves before it loads: the byte offset names a
       * member and the member's descriptor names a binding, so this load
       * becomes a pointer and not an instruction.
       */
      if (p->ptr.class == AIR_PTR_ARGBUF) {
         struct air_val *res = argbuf_load(c, p->ptr, in->base.type);
         if (!res)
            return false;
         air_set(c, &in->base, res);
         return true;
      }
      if (p->ptr.class == AIR_PTR_TEXTURE_TABLE && in->base.type && in->base.type->kind == AIR_TYPE_POINTER) {
         if (p->ptr.write_array && in->base.type->addrspace != 1)
            return air_error(c, "instruction: write texture array load is not a texture handle");
         struct air_val *res = load_texture_table(c, p->ptr);
         if (!res)
            return false;
         air_set(c, &in->base, res);
         return true;
      }
      /* (11-27, HAKIOS_AIR_PTR_SLOTS=1) a pointer kept in a local, back: store_pointer_slot */
      if (air_pointer_slots_enabled() && p->ptr.class == AIR_PTR_SCRATCH && in->base.type &&
          in->base.type->kind == AIR_TYPE_POINTER) {
         struct air_val *res = load_pointer_slot(c, p->ptr, in->align);
         if (!res)
            return false;
         air_set(c, &in->base, res);
         return true;
      }
      if (reads_pointer_slot(c, p->ptr, in->base.type))
         return air_error(c, "instruction: a local that keeps a pointer read as a number");
      if (odd_vector(in->base.type)) {
         /* (W10 P3.3) an odd-width vector loaded lane by lane, each at its place in the vector's layout (the
          * elements' store size apart, as LLVM lays a vector out) -- the lanes kept only (air_simd32_lanes: a
          * simdgroup_matrix container's two) */
         const struct air_type *et = in->base.type->elem;
         unsigned esz = DIV_ROUND_UP(air_type_bit_size(et), 8);
         struct air_val *v = air_val_agg(c, in->base.type->count);
         for (unsigned k = 0; k < air_simd32_lanes(c, in->base.type); k++) {
            nir_def *e = air_load_ptr(c, air_ptr_add(c, p->ptr, nir_imm_int(&c->b, k * esz)), et,
                                      k ? MIN2(esz, MAX2(in->align, 1)) : in->align);
            if (!e)
               return false;
            v->elems[k] = air_val_ssa(c, e);
         }
         air_set(c, &in->base, v);
         return true;
      }
      nir_def *res = air_load_ptr(c, p->ptr, in->base.type, in->align);
      if (!res)
         return false;
      air_set(c, &in->base, air_val_ssa(c, res));
      return true;
   }
   case AIR_OP_STORE: {
      struct air_val *p = air_get(c, in->operands[1]);
      if (!p)
         return false;
      /* A POINTER stored into memory. There is nothing to write: a pointer in
       * this frontend is a resolution -- a binding and a byte offset decided
       * while translating -- and not an address, so it has no bytes. Naming
       * that here rather than letting air_get_ssa say "a pointer where a
       * number belongs" is the difference between a wall with a reason and a
       * wall with a symptom; the reason is in docs/air.md section 3.
       */
      struct air_val *sv = air_get(c, in->operands[0]);
      if (!sv)
         return false;
      if (val_is_pointerish(sv) && air_pointer_slots_enabled() && sv->kind == AIR_VAL_PTR &&
          p->kind == AIR_VAL_PTR && p->ptr.class == AIR_PTR_SCRATCH)
         return store_pointer_slot(c, p->ptr, sv->ptr, in->align);
      if (val_is_pointerish(sv))
         return air_error(c, "instruction: a store of a pointer into memory, which this "
                             "frontend has no address to write");
      if (p->kind == AIR_VAL_PTR_SELECT) {
         /* (2026-12-22) both sides in one place: a store at the offset chosen (store_through_choice) */
         nir_def *v = air_get_ssa(c, in->operands[0]);
         return v && store_through_choice(c, p, v, in->align);
      }
      if (odd_vector(in->operands[0]->type) && sv->kind == AIR_VAL_AGG && p->kind == AIR_VAL_PTR) {
         /* (W10 P3.3) lane by lane, as the load above; a lane that is undefined is not written */
         const struct air_type *et = in->operands[0]->type->elem;
         unsigned esz = DIV_ROUND_UP(air_type_bit_size(et), 8), bits = air_nir_bit_size(c, et);
         for (unsigned k = 0; k < air_simd32_lanes(c, in->operands[0]->type); k++) {
            nir_def *e = vector_lane(c, sv, k, bits);
            if (!e)
               return false;
            if (e->parent_instr->type == nir_instr_type_undef)
               continue;
            if (!air_store_ptr(c, air_ptr_add(c, p->ptr, nir_imm_int(&c->b, k * esz)), e,
                               k ? MIN2(esz, MAX2(in->align, 1)) : in->align))
               return false;
         }
         return true;
      }
      nir_def *v = air_get_ssa(c, in->operands[0]);
      if (!v)
         return false;
      if (p->kind != AIR_VAL_PTR)
         return air_error(c, "instruction: a store to something that is not a pointer");
      return air_store_ptr(c, p->ptr, v, in->align);
   }
   case AIR_OP_CALL: {
      const struct air_value *callee = in->operands[0];
      if (callee->kind != AIR_VALUE_FUNCTION || !callee->name)
         return air_error(c, "instruction: a call through a pointer");
      /* (2026-12-14, S2.5) a copy may read a program-scope variable: the static initializers are translated then */
      if (c->options && c->options->specialize && !c->in_static_init &&
          (!strncmp(callee->name, "llvm.memcpy", 11) || !strncmp(callee->name, "llvm.memmove", 12)))
         c->needs_static_init = true;
      return air_translate_call(c, in, callee->name);
   }
   case AIR_OP_RET:
   case AIR_OP_BR:
   case AIR_OP_SWITCH:
   case AIR_OP_UNREACHABLE:
   case AIR_OP_PHI:
      return true; /* handled by the CFG walk */
   default:
      return air_error(c, "instruction: opcode %u", in->op);
   }
}

/* -- the CFG ------------------------------------------------------------ */

static nir_block *
nir_block_of(struct air_ctx *c, const struct air_block *b)
{
   struct hash_entry *e = _mesa_hash_table_search(c->blocks, b);
   if (e)
      return e->data;
   nir_block *n = nir_block_create(c->nir);
   exec_list_push_tail(&c->b.impl->body, &n->cf_node.node);
   n->cf_node.parent = &c->b.impl->cf_node;
   _mesa_hash_table_insert(c->blocks, b, n);
   return n;
}

/* (the K40's, 11-17) a value as wide as the output variable it is stored into: a bool or an 8-bit member of the
 * returned struct goes into an int output (no output is narrower), and storing it as it is was invalid NIR --
 * which a release build let through (AppleCV3D's and RoomPlan's vertex shaders' `is_valid`, the PC's debug ir3).
 * A bool becomes 0 / 1 (or 0.0 / 1.0), a narrower integer is extended by the variable's own signedness, a
 * narrower float widened. */
static nir_def *
fit_output(struct air_ctx *c, const nir_variable *var, nir_def *d)
{
   const struct glsl_type *t = glsl_without_array(var->type);
   unsigned want = glsl_base_type_get_bit_size(glsl_get_base_type(t));
   if (d->bit_size == want || !glsl_type_is_numeric(t))
      return d;
   enum glsl_base_type base = glsl_get_base_type(t);
   bool is_float = base == GLSL_TYPE_FLOAT || base == GLSL_TYPE_FLOAT16 || base == GLSL_TYPE_DOUBLE;
   bool is_signed = base == GLSL_TYPE_INT || base == GLSL_TYPE_INT16 || base == GLSL_TYPE_INT8 ||
                    base == GLSL_TYPE_INT64;
   if (d->bit_size == 1)
      return is_float ? nir_b2fN(&c->b, d, want) : nir_b2iN(&c->b, d, want);
   if (is_float)
      return nir_f2fN(&c->b, d, want);
   return is_signed ? nir_i2iN(&c->b, d, want) : nir_u2uN(&c->b, d, want);
}

static bool
emit_return(struct air_ctx *c, const struct air_inst *in)
{
   if (in->num_operands == 0)
      return true;
   struct air_val *v = air_get(c, in->operands[0]);
   if (!v)
      return false;

   /* Inside a callee the return value goes through the out-parameter the
    * caller passed, because a NIR call has no destination. The entry point
    * has no such parameter and its return is its render targets, below.
    */
   if (c->num_ret_fields) {
      /* A callee returning a struct: one out-parameter per member, because a
       * NIR parameter carries a number and a struct here is a tree of values.
       * The members with no parameter are the ones nothing can read (see
       * ret_fields in air_private.h), and a member the callee left out of its
       * insertvalue chain is undef -- Metal's own vertex-output structs leave
       * their padding field exactly that way, so this is the normal case and
       * not a defect.
       */
      if (v->kind != AIR_VAL_AGG || v->num_elems != c->num_ret_fields)
         return air_error(c, "instruction: a returned struct that was never built, "
                             "from a function called in the module");
      for (unsigned i = 0; i < v->num_elems; i++) {
         if (!c->ret_fields[i] || !v->elems[i])
            continue;
         if (v->elems[i]->kind != AIR_VAL_SSA)
            return air_error(c, "instruction: field %u of a returned struct is not a "
                                "number, from a function called in the module", i);
         nir_def *d = v->elems[i]->def;
         nir_store_deref(&c->b, c->ret_fields[i], d,
                         nir_component_mask(d->num_components));
      }
      return true;
   }
   if (c->ret_deref) {
      nir_def *d = air_get_ssa(c, in->operands[0]);
      if (!d)
         return air_error(c, "instruction: a return of a value this cannot put in a "
                             "register, from a function called in the module");
      nir_store_deref(&c->b, c->ret_deref, d, nir_component_mask(d->num_components));
      return true;
   }

   const struct air_type *rt = in->operands[0]->type;
   if (rt->kind == AIR_TYPE_STRUCT) {
      if (v->kind != AIR_VAL_AGG || v->num_elems != rt->num_members)
         return air_error(c, "instruction: a returned struct that was never built");
      for (unsigned i = 0; i < v->num_elems; i++) {
         if (c->outputs[i].absent)
            continue;   /* (2026-12-14, S2.5: left out by its predicate, fc_gate) */
         if (!c->outputs[i].var)
            return air_error(c, "interface: field %u of the result has no output", i);
         /* (the K40's) an array output -- the clip distances, the one kind declared as an
          * array (translate_output) -- element by element, each a component of the compact
          * variable; an element left undef is one nothing writes
          */
         if (v->elems[i] && glsl_type_is_array(c->outputs[i].var->type)) {
            nir_variable *var = c->outputs[i].var;
            unsigned n = glsl_get_length(var->type);
            struct air_val *e = v->elems[i];

            for (unsigned j = 0; j < n; j++) {
               nir_def *d = NULL;

               if (e->kind == AIR_VAL_AGG && j < e->num_elems && e->elems[j] &&
                   e->elems[j]->kind == AIR_VAL_SSA)
                  d = e->elems[j]->def;
               else if (e->kind == AIR_VAL_SSA && j < e->def->num_components)
                  d = nir_channel(&c->b, e->def, j);
               if (!d)
                  continue;
               d = nir_channel(&c->b, d, 0);
               if (d->bit_size != 32)
                  d = nir_f2f32(&c->b, d);
               nir_store_deref(&c->b, nir_build_deref_array_imm(&c->b, nir_build_deref_var(&c->b, var), j),
                               d, 1);
            }
            continue;
         }
         if (!v->elems[i] || v->elems[i]->kind != AIR_VAL_SSA)
            continue; /* a field left undef is a target nothing writes */
         nir_def *d = fit_output(c, c->outputs[i].var, v->elems[i]->def);
         nir_store_var(&c->b, c->outputs[i].var, d, BITFIELD_MASK(d->num_components));
      }
      return true;
   }
   if (c->num_outputs && c->outputs[0].absent)
      return true;      /* (2026-12-14, S2.5: left out by its predicate, fc_gate) */
   if (v->kind != AIR_VAL_SSA)
      return air_error(c, "instruction: a returned value that is not a number");
   if (!c->num_outputs || !c->outputs[0].var)
      return air_error(c, "interface: a returned value with no output");
   nir_def *d = fit_output(c, c->outputs[0].var, v->def);
   nir_store_var(&c->b, c->outputs[0].var, d, BITFIELD_MASK(d->num_components));
   return true;
}

/* The blocks in reverse post-order, so that every value is translated before
 * it is used: LLVM lays blocks out in its own order, and a block whose only
 * predecessor comes after it in that order is ordinary (a loop's exit, say).
 * Reverse post-order respects dominance, which is exactly the guarantee the
 * translation needs. Blocks the entry cannot reach are left out, and the phi
 * pass below ignores edges from them.
 */
static unsigned
reverse_post_order(struct air_ctx *c, const struct air_function *f, unsigned *order)
{
   unsigned n = f->num_blocks;
   uint8_t *state = rzalloc_array(c->mem_ctx, uint8_t, MAX2(n, 1)); /* 0 new, 1 open, 2 done */
   unsigned *stack = rzalloc_array(c->mem_ctx, unsigned, MAX2(n, 1));
   unsigned *next_succ = rzalloc_array(c->mem_ctx, unsigned, MAX2(n, 1));
   unsigned sp = 0, num_post = 0;

   stack[sp++] = 0;
   state[0] = 1;
   while (sp) {
      unsigned bi = stack[sp - 1];
      const struct air_block *blk = &f->blocks[bi];
      const struct air_inst *term = blk->insts[blk->num_insts - 1];
      if (next_succ[bi] < term->num_targets) {
         unsigned to = term->targets[next_succ[bi]++]->index;
         if (state[to] == 0) {
            state[to] = 1;
            next_succ[to] = 0;
            stack[sp++] = to;
         }
         continue;
      }
      state[bi] = 2;
      order[num_post++] = bi; /* post-order */
      sp--;
   }
   /* reverse it in place */
   for (unsigned i = 0; i < num_post / 2; i++) {
      unsigned t = order[i];
      order[i] = order[num_post - 1 - i];
      order[num_post - 1 - i] = t;
   }
   return num_post;
}

static bool translate_body(struct air_ctx *c);
static void materialise_globals(struct air_ctx *c);

/* Does this value hold a pointer anywhere inside it? */
static bool
val_holds_ptr(const struct air_val *v)
{
   if (!v)
      return false;
   if (val_is_pointerish(v))
      return true;
   if (v->kind != AIR_VAL_AGG)
      return false;
   for (unsigned i = 0; i < v->num_elems; i++)
      if (val_holds_ptr(v->elems[i]))
         return true;
   return false;
}

/*
 * (the K40's, 11-17) A STRUCT OR AN ARRAY PASSED BY VALUE to a function of the module: a tree of values here, never
 * a NIR value, so it had no parameter to go through -- "a struct where a number belongs" at the callee's first
 * extractvalue, 26 of the iOS 16.5 image's entry points (RenderBox, CoreRE, SceneKit's standard_frag). It goes as
 * its number leaves, one parameter each in the tree's order, and the callee rebuilds the same tree from them
 * (undef fields stay NULL, as an undef aggregate's do). Only a tree of numbers: one holding a pointer is still
 * bound from the caller's resolution, as before.
 */
static bool
agg_is_numbers(const struct air_val *v)
{
   if (!v)
      return true;
   if (v->kind == AIR_VAL_SSA)
      return v->def != NULL;
   if (v->kind != AIR_VAL_AGG)
      return false;
   for (unsigned i = 0; i < v->num_elems; i++)
      if (!agg_is_numbers(v->elems[i]))
         return false;
   return true;
}

static void
agg_leaf_params(nir_function *fn, unsigned *idx, const struct air_val *v)
{
   if (!v)
      return;
   if (v->kind == AIR_VAL_SSA) {
      fn->params[(*idx)++] = (nir_parameter){ .num_components = (uint8_t)v->def->num_components,
                                              .bit_size = (uint8_t)v->def->bit_size };
      return;
   }
   for (unsigned i = 0; i < v->num_elems; i++)
      agg_leaf_params(fn, idx, v->elems[i]);
}

static unsigned
agg_leaf_count(const struct air_val *v)
{
   if (!v)
      return 0;
   if (v->kind == AIR_VAL_SSA)
      return 1;
   unsigned n = 0;
   for (unsigned i = 0; i < v->num_elems; i++)
      n += agg_leaf_count(v->elems[i]);
   return n;
}

static struct air_val *
agg_from_params(struct air_ctx *c, const struct air_val *shape, unsigned *pidx)
{
   if (!shape)
      return NULL;
   if (shape->kind == AIR_VAL_SSA)
      return air_val_ssa(c, nir_load_param(&c->b, (*pidx)++));
   struct air_val *v = air_val_agg(c, shape->num_elems);
   for (unsigned i = 0; i < shape->num_elems; i++)
      v->elems[i] = agg_from_params(c, shape->elems[i], pidx);
   return v;
}

static void
agg_call_srcs(nir_call_instr *call, unsigned *idx, const struct air_val *v)
{
   if (!v)
      return;
   if (v->kind == AIR_VAL_SSA) {
      call->params[(*idx)++] = nir_src_for_ssa(v->def);
      return;
   }
   for (unsigned i = 0; i < v->num_elems; i++)
      agg_call_srcs(call, idx, v->elems[i]);
}

/* A function of the module, translated as a nir_function so that
 * nir_inline_functions can fold it into its callers afterwards.
 *
 * Translating it in place at the call site was the other option and is worse:
 * the callees here are not straight-line code -- FilmGrainLuma has 17 blocks
 * and 24 branches -- so inlining by hand would mean reproducing a CFG inside
 * another one, with its own block map and phis. NIR already has that pass.
 *
 * The return goes through an out-parameter at index 0, with is_return set,
 * because a NIR call has no destination; this is the convention spirv_to_nir
 * uses (vtn_cfg.c) and the one nir_inline_functions expects.
 *
 * The per-function tables are swapped rather than shared: values, blocks and
 * phis are all keyed on this function's own objects, and leaving the caller's
 * entries in place would let a callee resolve a value it cannot see.
 */
/* (2026-12-22, HAKIOS_AIR_PTR_SLOTS=1) whether function F loads or stores a POINTER through its argument ARG -- the
 * argument as it is, or a getelementptr, a cast, a phi or a select of it -- or hands such an address to a call (which
 * may): the one case where the argument's offset known at the call site (known_offset) is worth a callee of that call
 * site's own. A callee that keeps no pointer there is translated and shared as before. */
static bool
callee_keeps_pointers_at(const struct air_function *f, unsigned arg)
{
   struct set *derived = _mesa_pointer_set_create(NULL);
   _mesa_set_add(derived, &f->args[arg]);
   bool found = false;
   /* the addresses derived from it, to a fixed point (a getelementptr may come after its use in block order: a loop) */
   for (bool grew = true; grew && !found;) {
      grew = false;
      for (unsigned b = 0; b < f->num_blocks && !found; b++) {
         for (unsigned k = 0; k < f->blocks[b].num_insts && !found; k++) {
            const struct air_inst *in = f->blocks[b].insts[k];
            bool from = false;
            for (unsigned o = 0; o < in->num_operands && !from; o++)
               from = in->operands[o] && _mesa_set_search(derived, in->operands[o]);
            if (!from)
               continue;
            switch (in->op) {
            case AIR_OP_GEP:
            case AIR_OP_CAST:
            case AIR_OP_PHI:
            case AIR_OP_SELECT:
               if (in->base.type && in->base.type->kind == AIR_TYPE_POINTER && !_mesa_set_search(derived, in)) {
                  _mesa_set_add(derived, in);
                  grew = true;
               }
               break;
            case AIR_OP_LOAD:
               found = in->base.type && in->base.type->kind == AIR_TYPE_POINTER;
               break;
            case AIR_OP_STORE:
               found = in->num_operands == 2 && in->operands[0] && in->operands[0]->type &&
                       in->operands[0]->type->kind == AIR_TYPE_POINTER;
               break;
            case AIR_OP_CALL:
               found = true;
               break;
            default:
               break;
            }
         }
      }
   }
   _mesa_set_destroy(derived, NULL);
   return found;
}

static nir_function *
translate_callee(struct air_ctx *c, const struct air_function *f,
                 struct air_val **argv, bool *is_param, bool *off_param, bool *agg_param)
{
   /* A texture, sampler or buffer argument is not a value in this frontend: it
    * is resolved at translation time into a binding, and tex_handle wants an
    * AIR_VAL_PTR rather than an SSA def. Such an argument is bound from the
    * caller's own resolution and takes no NIR parameter, which specialises the
    * callee to its call site -- so it is not cached. Each of the four modules
    * that needs this has exactly one call site, counted beforehand.
    *
    * A pointer carrying a byte offset: that offset is an nir_def of the CALLER's
    * impl, and using it here would be the same cross-function def/use that the
    * globals used to cause. (The K40's, 11-17:) so the offset is passed as a
    * parameter of its own (off_param, after the others), and the callee's
    * pointer is the caller's resolution at that parameter -- 145 entry points of
    * the iOS 16.5 image were refused here (ACT, CMImaging, MLCompute, Video-
    * Processing...). A caller passing no off_param gets the old refusal.
    */
   bool specialised = false;
   /* (2026-12-22, HAKIOS_AIR_PTR_SLOTS=1) the offsets of the pointers into the caller's private memory that the
    * caller knows while translating (known_offset): the callee's offset parameter of such a pointer is known as that
    * value for its pointer slots, so the callee is this call site's own (specialised, not cached) */
   uint32_t *known = NULL;
   bool *is_known = NULL;
   if (air_pointer_slots_enabled() && argv && f->num_args) {
      known = rzalloc_array(c->mem_ctx, uint32_t, f->num_args);
      is_known = rzalloc_array(c->mem_ctx, bool, f->num_args);
   }
   for (unsigned i = 0; i < f->num_args; i++) {
      /* A struct holding a pointer counts as one too: CoreImage passes a
       * texture and a sampler as metal::texture2d and metal::sampler, which
       * are one-field structs wrapping the address-space-1 and -2 pointers.
       * Passing such a struct as a NIR value would hand the callee something
       * it then takes extractvalue of, and extractvalue of a value that is not
       * an aggregate here is exactly the error this used to produce.
       */
      bool ptr = argv && argv[i] && (argv[i]->kind == AIR_VAL_PTR ||
                                     val_holds_ptr(argv[i]));
      bool off = ptr && argv[i]->kind == AIR_VAL_PTR && argv[i]->ptr.offset;
      if (off && !off_param) {
         air_error(c, "intrinsic: a call passing a pointer at a computed offset as "
                      "argument %u, which would use the caller's own value here", i);
         return NULL;
      }
      if (off_param)
         off_param[i] = off;
      if (off && off_param && is_known && argv[i]->ptr.class == AIR_PTR_SCRATCH && !argv[i]->ptr.local &&
          known_offset(c, argv[i]->ptr.offset, &known[i], 0) && callee_keeps_pointers_at(f, i)) {
         is_known[i] = true;
         specialised = true;
      }
      /* (the K40's, 11-17) a struct or an array of numbers, by value: its leaves as parameters (agg_is_numbers) */
      bool agg = agg_param && argv && argv[i] && !ptr && argv[i]->kind == AIR_VAL_AGG && agg_is_numbers(argv[i]);
      if (agg_param)
         agg_param[i] = agg;
      if (agg) {
         is_param[i] = false;
         specialised = true;
         continue;
      }
      /* The same reason, for the two pointers that are values: a chosen
       * pointer's condition is a def of the CALLER's impl, and a slot's
       * soundness rests on every use being in one block of one function.
       */
      if (argv && argv[i] && argv[i]->kind == AIR_VAL_PTR_SELECT) {
         air_error(c, "intrinsic: a call passing a pointer chosen at run time as "
                      "argument %u", i);
         return NULL;
      }
      is_param[i] = !ptr;
      specialised |= ptr;
   }

   struct hash_entry *e = specialised ? NULL : _mesa_hash_table_search(c->fns, f);
   if (e)
      return e->data;

   if (f->is_declaration || !f->num_blocks) {
      air_error(c, "intrinsic: a call of %s, which the module only declares",
                f->base.name ? f->base.name : "a function");
      return NULL;
   }

   const struct air_type *rt = f->fn_type->elem;   /* FUNCTION: the return type */
   bool has_ret = rt && rt->kind != AIR_TYPE_VOID;
   /* A struct return takes one out-parameter per member rather than one for the
    * whole value. Four of QuartzCore's vertex shaders are nothing but a wrapper
    * around such a function -- `tail call fastcc`, then extractvalue of each
    * field -- and before this they stopped at the call with "an aggregate where
    * a number belongs", which was emit_return inside the callee asking for the
    * returned struct as a register.
    */
   bool ret_struct = has_ret && rt->kind == AIR_TYPE_STRUCT;
   unsigned nret = 0;
   if (ret_struct) {
      for (unsigned i = 0; i < rt->num_members; i++)
         nret += ret_member_is_number(rt->members[i]);
   } else if (has_ret) {
      nret = 1;
   }
   unsigned nparams = f->num_args + nret;
   for (unsigned i = 0; agg_param && i < f->num_args; i++)
      if (agg_param[i])
         nparams += agg_leaf_count(argv[i]);   /* (the K40's, 11-17) a by-value aggregate's leaves */
   nir_function *fn = nir_function_create(c->nir, f->base.name ? f->base.name : "callee");
   fn->num_params = nparams;
   fn->params = rzalloc_array(c->nir, nir_parameter, MAX2(nparams, 1));
   fn->should_inline = true;

   unsigned idx = 0;
   const struct glsl_type *ret_glsl = NULL;
   if (ret_struct) {
      for (unsigned i = 0; i < rt->num_members; i++) {
         if (!ret_member_is_number(rt->members[i]))
            continue;
         fn->params[idx++] = (nir_parameter){
            .num_components = 1, .bit_size = 32,
            .is_return = true,
            .mode = nir_var_function_temp,
            .type = param_glsl_type(c, rt->members[i]),
         };
      }
   } else if (has_ret) {
      ret_glsl = param_glsl_type(c, rt);
      fn->params[idx++] = (nir_parameter){
         .num_components = 1, .bit_size = 32,
         .is_return = true,
         .mode = nir_var_function_temp,
         .type = ret_glsl,
      };
   }
   for (unsigned i = 0; i < f->num_args; i++) {
      if (!is_param[i])
         continue;
      const struct air_type *at = f->args[i].type;
      fn->params[idx++] = (nir_parameter){
         .num_components = (uint8_t)air_nir_components(at),
         .bit_size = (uint8_t)air_nir_bit_size(c, at),
      };
   }
   /* (the K40's, 11-17) and the byte offsets of the pointers that have one: 32-bit, as air_ptr.offset is */
   unsigned off_first = idx;
   for (unsigned i = 0; off_param && i < f->num_args; i++) {
      if (off_param[i])
         fn->params[idx++] = (nir_parameter){ .num_components = 1, .bit_size = 32 };
   }
   /* (the K40's, 11-17) and the number leaves of the aggregates passed by value, after the offsets */
   unsigned agg_first = idx;
   for (unsigned i = 0; agg_param && i < f->num_args; i++) {
      if (agg_param[i])
         agg_leaf_params(fn, &idx, argv[i]);
   }
   fn->num_params = idx;   /* the pointers took no parameter (their offsets did) */

   /* cached before the body is translated, so that a callee which calls itself
    * meets its own declaration rather than being translated for ever */
   if (!specialised)
      _mesa_hash_table_insert(c->fns, f, fn);
   else
      _mesa_hash_table_insert(c->fns, fn, fn);

   nir_builder saved_b = c->b;
   const struct air_function *saved_fn = c->fn;
   struct hash_table *sv = c->values, *sb = c->blocks,
                     *sp = c->phi_cursors, *sr = c->phi_regs;
   nir_deref_instr *saved_ret = c->ret_deref;
   nir_deref_instr **saved_ret_fields = c->ret_fields;
   unsigned saved_num_ret_fields = c->num_ret_fields;
   /* a constant of the caller is a def of the caller's impl, so the place
    * constants are built belongs to the function being translated, like the
    * values table above */
   nir_cursor saved_consts = c->const_cursor;

   c->fn = f;
   c->values = _mesa_pointer_hash_table_create(c->mem_ctx);
   c->blocks = _mesa_pointer_hash_table_create(c->mem_ctx);
   c->phi_cursors = _mesa_pointer_hash_table_create(c->mem_ctx);
   c->phi_regs = _mesa_pointer_hash_table_create(c->mem_ctx);
   c->b = nir_builder_at(nir_before_impl(nir_function_impl_create(fn)));
   /* as for the entry point: this translator emits an unstructured CFG with
    * nir_goto, and nir_goto_if asserts on a structured impl. A new impl is
    * structured by default, so a callee crashed on its first branch -- which
    * is what the corpus's reader count caught, 456 falling to 454. */
   c->b.impl->structured = false;
   c->const_cursor = nir_before_impl(c->b.impl);
   c->ret_deref = NULL;
   c->ret_fields = NULL;
   c->num_ret_fields = 0;

   /* this function's own globals, built in its own builder */
   materialise_globals(c);

   bool ok = true;
   /* The caller passes each deref's own def and the callee casts it back, which
    * is the convention nir_functions.c documents: load_param is replaced by the
    * call's source at inline time and nir_opt_deref removes the cast afterwards.
    */
   if (ret_struct) {
      c->ret_fields = rzalloc_array(c->mem_ctx, nir_deref_instr *,
                                    MAX2(rt->num_members, 1));
      c->num_ret_fields = rt->num_members;
      unsigned p = 0;
      for (unsigned i = 0; i < rt->num_members; i++) {
         if (!ret_member_is_number(rt->members[i]))
            continue;
         c->ret_fields[i] =
            nir_build_deref_cast(&c->b, nir_load_param(&c->b, p++),
                                 nir_var_function_temp,
                                 param_glsl_type(c, rt->members[i]), 0);
      }
   } else if (has_ret) {
      c->ret_deref = nir_build_deref_cast(&c->b, nir_load_param(&c->b, 0),
                                          nir_var_function_temp, ret_glsl, 0);
   }
   unsigned pidx = nret, oidx = off_first, aidx = agg_first;
   for (unsigned i = 0; i < f->num_args && ok; i++) {
      if (!is_param[i] && agg_param && agg_param[i]) {
         /* (the K40's, 11-17) the aggregate rebuilt from its leaves' parameters */
         air_set(c, &f->args[i], agg_from_params(c, argv[i], &aidx));
         continue;
      }
      if (!is_param[i] && off_param && off_param[i]) {
         /* (the K40's, 11-17) the caller's resolution at the offset it passed */
         struct air_ptr p = argv[i]->ptr;
         p.offset = nir_load_param(&c->b, oidx++);
         if (is_known && is_known[i]) {   /* (2026-12-22) its value, for the pointer slots (known_offset) */
            if (!c->known_offsets)
               c->known_offsets = _mesa_pointer_hash_table_create(c->mem_ctx);
            _mesa_hash_table_insert(c->known_offsets, p.offset, (void *)(uintptr_t)known[i]);
         }
         air_set(c, &f->args[i], air_val_ptr(c, p));
         continue;
      }
      if (!is_param[i]) {
         air_set(c, &f->args[i], argv[i]);   /* the caller's own resolution */
         continue;
      }
      air_set(c, &f->args[i], air_val_ssa(c, nir_load_param(&c->b, pidx++)));
   }
   if (ok)
      ok = translate_body(c);

   c->b = saved_b;
   c->fn = saved_fn;
   c->values = sv;
   c->blocks = sb;
   c->phi_cursors = sp;
   c->phi_regs = sr;
   c->const_cursor = saved_consts;
   c->ret_deref = saved_ret;
   c->ret_fields = saved_ret_fields;
   c->num_ret_fields = saved_num_ret_fields;
   return ok ? fn : NULL;
}

/* A call of a function this module defines. The callee is translated as a
 * nir_function (above) and the call becomes a nir_call, which
 * nir_inline_functions folds in after the whole shader is translated.
 *
 * This used to be refused outright, with a comment saying no system shader
 * needed it because Apple's own inliner had already flattened every one. That
 * was not true: six entry points of the corpus call a function in their module
 * and five of them are compute kernels, which is how the claim went unnoticed
 * -- nothing dispatched a kernel until there was something to dispatch it with.
 */
bool
air_call_in_module(struct air_ctx *c, const struct air_inst *in, const char *name)
{
   const struct air_function *f = NULL;
   for (unsigned i = 0; i < c->m->num_functions; i++) {
      const char *fname = c->m->functions[i]->base.name;
      if (fname && !strcmp(fname, name)) {
         f = c->m->functions[i];
         break;
      }
   }
   if (!f)
      return air_error(c, "intrinsic: a call of %s, which is not a function of this "
                          "module", name);

   if (in->num_operands - 1 != f->num_args)
      return air_error(c, "intrinsic: a call of %s with %u arguments, wanting %u", name,
                       in->num_operands - 1, f->num_args);

   /* resolved in the CALLER's value map, which is the live one here */
   struct air_val **argv = rzalloc_array(c->mem_ctx, struct air_val *,
                                         MAX2(f->num_args, 1));
   bool *is_param = rzalloc_array(c->mem_ctx, bool, MAX2(f->num_args, 1));
   bool *off_param = rzalloc_array(c->mem_ctx, bool, MAX2(f->num_args, 1));
   bool *agg_param = rzalloc_array(c->mem_ctx, bool, MAX2(f->num_args, 1));
   for (unsigned i = 0; i < f->num_args; i++) {
      argv[i] = air_get(c, in->operands[i + 1]);
      if (!argv[i])
         return false;
   }

   nir_function *fn = translate_callee(c, f, argv, is_param, off_param, agg_param);
   if (!fn)
      return false;   /* translate_callee has said why */

   const struct air_type *rt = f->fn_type->elem;   /* FUNCTION: the return type */
   bool has_ret = rt && rt->kind != AIR_TYPE_VOID;
   bool ret_struct = has_ret && rt->kind == AIR_TYPE_STRUCT;

   nir_variable *tmp = NULL;
   /* One local per member for a struct return, in the member order
    * translate_callee made its parameters from; the ones with no parameter stay
    * NULL and the aggregate's element for them stays NULL too, which is the
    * same thing an extractvalue of an undef field already reads.
    */
   nir_variable **fields = ret_struct ?
      rzalloc_array(c->mem_ctx, nir_variable *, MAX2(rt->num_members, 1)) : NULL;
   nir_call_instr *call = nir_call_instr_create(c->nir, fn);
   unsigned idx = 0;
   if (ret_struct) {
      for (unsigned i = 0; i < rt->num_members; i++) {
         if (!ret_member_is_number(rt->members[i]))
            continue;
         fields[i] = nir_local_variable_create(c->b.impl,
                                               param_glsl_type(c, rt->members[i]),
                                               "callret");
         call->params[idx++] =
            nir_src_for_ssa(&nir_build_deref_var(&c->b, fields[i])->def);
      }
   } else if (has_ret) {
      tmp = nir_local_variable_create(c->b.impl, param_glsl_type(c, rt), "callret");
      call->params[idx++] = nir_src_for_ssa(&nir_build_deref_var(&c->b, tmp)->def);
   }
   /* operand 0 is the callee; the arguments follow it */
   for (unsigned i = 0; i < f->num_args; i++) {
      if (!is_param[i])
         continue;
      nir_def *a = air_get_ssa(c, in->operands[i + 1]);
      if (!a)
         return air_error(c, "intrinsic: argument %u of %s is not a value this can pass",
                          i, name);
      call->params[idx++] = nir_src_for_ssa(a);
   }
   /* (the K40's, 11-17) then the offsets of the pointers passed at one, in translate_callee's order */
   for (unsigned i = 0; i < f->num_args; i++)
      if (off_param[i])
         call->params[idx++] = nir_src_for_ssa(argv[i]->ptr.offset);
   /* (the K40's, 11-17) then the leaves of the aggregates passed by value */
   for (unsigned i = 0; i < f->num_args; i++)
      if (agg_param[i])
         agg_call_srcs(call, &idx, argv[i]);
   nir_builder_instr_insert(&c->b, &call->instr);

   if (ret_struct) {
      struct air_val *agg = air_val_agg(c, rt->num_members);
      for (unsigned i = 0; i < rt->num_members; i++)
         if (fields[i])
            agg->elems[i] = air_val_ssa(c, nir_load_var(&c->b, fields[i]));
      air_set(c, &in->base, agg);
   } else if (has_ret) {
      air_set(c, &in->base, air_val_ssa(c, nir_load_var(&c->b, tmp)));
   }
   return true;
}

/* The air.visible_input node for argument i, or NULL. The nodes carry a
 * parameter number as their first operand rather than being in order, so they
 * are searched by it.
 */
static const struct air_md *
arg_md(const struct air_md *inputs, unsigned i)
{
   for (unsigned k = 0; k < (inputs ? inputs->num_ops : 0); k++) {
      const struct air_md *n = inputs->ops[k];
      uint64_t which;
      if (n && md_int(n, 0, &which) && which == i)
         return n;
   }
   return NULL;
}

/* An air.visible library function, inside an entry point we generate for it.
 *
 * A library function is not a shader. Metal links one into a caller at
 * pipeline time through the ABI its own metadata describes -- air.stitching_info
 * names the four functions that do it (load_argument, copy_from_buffer,
 * store_return_value, destroy) and gives each argument's size and alignment --
 * and none of that is implemented here: it belongs to the runtime, not to the
 * compiler. So 135 modules of the corpus, a third of it, had nothing that
 * could be dispatched and were counted only as refused.
 *
 * This wraps one instead: argument i is read from device buffer 0 at byte
 * 16*i, the function is called, and the return value is written to device
 * buffer 1 at offset 0, by a single thread. The 16-byte slot is Apple's own
 * size and alignment for a float4 (the air.vector_type node beside each
 * stitching argument says 16 and 16), and a fixed slot makes the layout
 * derivable from the signature alone -- which is what lets a harness on this
 * machine fill the same bytes and compare the result.
 *
 * What that measures is the body: its arithmetic, its control flow, its calls.
 * What it does not touch is the stitching ABI, so a wrapped function is
 * reported in a row of its own and never counted among the corpus's entry
 * points.
 */
static bool
wrap_library_function(struct air_ctx *c, const struct air_md *out_md,
                      const struct air_md *in_md)
{
   const struct air_function *f = c->fn;

   /* The result buffer carries the function's own air.arg_type_name ("float4"
    * and the like, from air.visible_output): a harness that fills the argument
    * buffer has to know how to read the bytes that come back, and Apple's name
    * for the type is a better source for that than our reading of the LLVM
    * type -- the two can then be checked against each other.
    */
   add_resource(c, AIR_RESOURCE_DEVICE_BUFFER, 0, 16 * MAX2(f->num_args, 1),
                true, false, ~0u, NULL);
   add_resource(c, AIR_RESOURCE_DEVICE_BUFFER, 1, 16, false, true, ~0u, out_md);

   struct air_val **argv = rzalloc_array(c->mem_ctx, struct air_val *,
                                         MAX2(f->num_args, 1));
   bool *is_param = rzalloc_array(c->mem_ctx, bool, MAX2(f->num_args, 1));

   /* Eleven of the corpus's library functions are CoreImage's sampling helpers,
    * and they take what CoreImage hands a stitched function: a texture, a
    * sampler and a transform. Apple passes the first two as one-field structs
    * named metal::texture2d and metal::sampler -- the field being exactly the
    * address-space-1 or -2 pointer an entry point's texture or sampler
    * argument is -- and the transform as a bare constant-space pointer. Those
    * three shapes are bound rather than loaded: a texture is not a value in
    * this frontend (section 7.4), so the wrapper resolves each to a binding
    * and the harness binds its own texture, sampler and constant buffer there.
    *
    * Keyed on the struct's name, which is Apple's and is in these modules, and
    * not on "a struct with one pointer in it": the second would quietly accept
    * anything shaped alike.
    */
   unsigned next_tex = 0, next_samp = 0, next_ubo = 0;
   for (unsigned i = 0; i < f->num_args; i++) {
      const struct air_type *t = f->args[i].type;
      const char *sname = t->kind == AIR_TYPE_STRUCT ? t->name : NULL;
      bool is_tex = sname && !strncmp(sname, "struct.metal::texture", 21);
      bool is_samp = sname && !strcmp(sname, "struct.metal::sampler");

      if (is_tex || is_samp) {
         if (t->num_members != 1)
            return air_error(c, "library: %s has %u members, not the one pointer this "
                                "expects", sname, t->num_members);
         struct air_ptr p = {
            .class = is_tex ? AIR_PTR_TEXTURE : AIR_PTR_SAMPLER,
            .binding = is_tex ? next_tex : next_samp,
         };
         add_resource(c, is_tex ? AIR_RESOURCE_TEXTURE : AIR_RESOURCE_SAMPLER,
                      p.binding, 0, true, false, i, arg_md(in_md, i));
         if (is_tex)
            next_tex++;
         else
            next_samp++;
         /* the value is the struct, so the pointer goes inside an aggregate of
          * one: the body reaches it with extractvalue
          */
         struct air_val *agg = air_val_agg(c, 1);
         agg->elems[0] = air_val_ptr(c, p);
         argv[i] = agg;
         is_param[i] = false;
         continue;
      }

      if (t->kind == AIR_TYPE_POINTER && t->addrspace == 2) {
         /* the transform, as a constant buffer the harness fills */
         struct air_ptr p = { .class = AIR_PTR_UBO, .binding = next_ubo,
                              .pointee = t->elem };
         /* with the argument's own metadata, so the resource carries Apple's
          * name for it -- "float4x4" for the transform these functions take,
          * which is what lets the harness put something meaningful there
          * rather than the byte pattern
          */
         add_resource(c, AIR_RESOURCE_CONSTANT_BUFFER, next_ubo++, 256, true, false,
                      i, arg_md(in_md, i));
         argv[i] = air_val_ptr(c, p);
         is_param[i] = false;
         continue;
      }

      const struct air_type *e = t->kind == AIR_TYPE_VECTOR ? t->elem : t;
      bool numeric = e && (e->kind == AIR_TYPE_FLOAT || e->kind == AIR_TYPE_HALF ||
                           e->kind == AIR_TYPE_INT);
      if (!numeric || (t->kind != AIR_TYPE_VECTOR && t->kind != AIR_TYPE_FLOAT &&
                       t->kind != AIR_TYPE_HALF && t->kind != AIR_TYPE_INT))
         return air_error(c, "library: argument %u is none of a scalar, a vector, a "
                             "metal::texture, a metal::sampler or a constant pointer, "
                             "which is all this wrapper can supply", i);
      if (air_nir_components(t) * air_nir_bit_size(c, t) > 16 * 8)
         return air_error(c, "library: argument %u does not fit the wrapper's 16-byte "
                             "slot", i);

      struct air_ptr p = { .class = AIR_PTR_SSBO, .binding = 0, .pointee = t };
      nir_def *v = air_load_ptr(c, air_ptr_add(c, p, nir_imm_int(&c->b, 16 * i)), t, 16);
      if (!v)
         return false;
      argv[i] = air_val_ssa(c, v);
      is_param[i] = true;
   }

   const struct air_type *rt = f->fn_type->elem;
   const struct air_type *re = rt && rt->kind == AIR_TYPE_VECTOR ? rt->elem : rt;
   if (!rt || rt->kind == AIR_TYPE_VOID)
      return air_error(c, "library: the function returns nothing, so a wrapper would "
                          "have nothing to write");
   if (!re || (re->kind != AIR_TYPE_FLOAT && re->kind != AIR_TYPE_HALF &&
               re->kind != AIR_TYPE_INT))
      return air_error(c, "library: the return value is neither a scalar nor a vector");

   nir_function *fn = translate_callee(c, f, argv, is_param, NULL, NULL);
   if (!fn)
      return false;   /* translate_callee has said why */

   unsigned bits = air_nir_bit_size(c, rt);
   unsigned comps = air_nir_components(rt);
   const struct glsl_type *gt =
      glsl_vector_type(bits == 16 ? GLSL_TYPE_FLOAT16 :
                       bits == 64 ? GLSL_TYPE_UINT64 : GLSL_TYPE_UINT, comps);
   nir_variable *tmp = nir_local_variable_create(c->b.impl, gt, "libret");

   nir_call_instr *call = nir_call_instr_create(c->nir, fn);
   unsigned idx = 0;
   call->params[idx++] = nir_src_for_ssa(&nir_build_deref_var(&c->b, tmp)->def);
   for (unsigned i = 0; i < f->num_args; i++) {
      /* only the arguments translate_callee made parameters: a texture, a
       * sampler or a constant pointer was bound into the callee instead, and
       * has no SSA def to pass. Passing one anyway inserts a call whose source
       * has no value, which NIR dereferences while adding uses -- a segfault
       * inside nir_instr_insert rather than a message.
       */
      if (!is_param[i])
         continue;
      nir_def *a = argv[i] ? argv[i]->def : NULL;
      if (!a)
         return air_error(c, "library: argument %u has no value to pass", i);
      call->params[idx++] = nir_src_for_ssa(a);
   }
   nir_builder_instr_insert(&c->b, &call->instr);

   struct air_ptr out = { .class = AIR_PTR_SSBO, .binding = 1, .pointee = rt };
   if (!air_store_ptr(c, out, nir_load_var(&c->b, tmp), 16))
      return false;

   /* the generated block ends the way a translated one does: this impl is
    * unstructured until nir_lower_goto_ifs runs over it
    */
   nir_goto(&c->b, c->b.impl->end_block);
   return true;
}

/* A phi of POINTERS, resolved rather than carried in a register.
 *
 * A pointer here is *(which resource, which byte offset)* decided while
 * translating, so it has no bits to put in a register and a phi of two of them
 * is not a value NIR can hold. It need not be: LLVM duplicates a
 * `getelementptr` onto two paths and phis the copies back, so both operands
 * name the same member -- 207 of the pointer phis in Resident Evil 4's library
 * are exactly that, and not one names two different members.
 *
 * Refused when they differ. This COULD go through the AIR_VAL_PTR_SELECT
 * machinery that already loads both sides and selects the values, but nothing
 * in reach needs it, a texture or a sampler is not a value that path can load,
 * and an untested path is worse than a refusal.
 *
 * `reachable` is why this is sound rather than optimistic: the blocks are
 * walked in reverse post order, so an operand coming in over a BACK edge has
 * not been translated yet. Skipping an operand merely because it is missing
 * would accept a loop-carried pointer by ignoring the edge that changes it, so
 * a missing operand from a reachable block is a refusal and only an edge the
 * entry cannot reach at all is passed over.
 */
/* (the K40's, 11-17) the resource two pointers are in, offsets aside */
static bool
same_place(const struct air_ptr *a, const struct air_ptr *b)
{
   return a->class == b->class && a->binding == b->binding && a->is_image == b->is_image &&
          a->write_array == b->write_array && a->array_length == b->array_length && a->local == b->local;
}

/* (the K40's, 11-17) the classes whose offset is a run-time byte offset that a load or a store takes as it is */
static bool
ptr_offset_is_runtime(enum air_ptr_class k)
{
   return k == AIR_PTR_UBO || k == AIR_PTR_SSBO || k == AIR_PTR_SHARED || k == AIR_PTR_SCRATCH ||
          k == AIR_PTR_CONSTANT_DATA;
}

/* (2026-12-22) a pointer chosen at run time (AIR_VAL_PTR_SELECT, nested or not) whose every side is in one place: that
 * place, at the byte offset chosen between theirs (a bcsel, as a pointer phi's offset register is chosen by its edge);
 * false when two sides are in different places or one is not a run-time byte offset (a texture, an argument buffer) */
static bool
choice_in_one_place(struct air_ctx *c, const struct air_val *p, struct air_ptr *out)
{
   if (p->kind == AIR_VAL_PTR) {
      *out = p->ptr;
      return ptr_offset_is_runtime(p->ptr.class);
   }
   struct air_ptr a, b;
   if (p->kind != AIR_VAL_PTR_SELECT || !choice_in_one_place(c, p->elems[0], &a) ||
       !choice_in_one_place(c, p->elems[1], &b) || !same_place(&a, &b))
      return false;
   *out = a;
   if (!same_ptr(&a, &b))
      out->offset = nir_bcsel(&c->b, p->def, ptr_offset(c, a), ptr_offset(c, b));
   return true;
}

/*
 * (2026-12-22) A STORE THROUGH A POINTER CHOSEN AT RUN TIME (`store %v, select(%c, %p, %q)`): 144 of the corpus's
 * functions (Espresso's conv_* kernels the most of them) were refused for one, "which would have to write both of
 * them". A load through such a pointer loads both sides and selects the values (load_through_choice); a store cannot
 * write both. It need not when both sides are in ONE place -- one device buffer, one threadgroup block, the scratch
 * every alloca shares -- at two offsets: the store goes there, at the offset chosen between the two, which is the
 * store the program made and nothing more. Two places (two buffers, a buffer and threadgroup memory) are refused as
 * before, named: writing the side not chosen would be a write the program did not make, of memory another invocation
 * may be writing. Only a function that was refused before reaches this, so no translation made before changes.
 */
static bool
store_through_choice(struct air_ctx *c, const struct air_val *p, nir_def *v, unsigned align)
{
   static const char *const kind[] = {
      [AIR_PTR_NONE] = "null", [AIR_PTR_UBO] = "constant buffer", [AIR_PTR_SSBO] = "device buffer",
      [AIR_PTR_SHARED] = "threadgroup memory", [AIR_PTR_SCRATCH] = "private memory",
      [AIR_PTR_CONSTANT_DATA] = "constant data", [AIR_PTR_FUNCTION_CONSTANT] = "function constant",
      [AIR_PTR_TEXTURE] = "texture", [AIR_PTR_SAMPLER] = "sampler", [AIR_PTR_ARGBUF] = "argument buffer",
      [AIR_PTR_TEXTURE_TABLE] = "texture array",
   };
   struct air_ptr one;
   if (choice_in_one_place(c, p, &one))
      return air_store_ptr(c, one, v, align);
   /* the two sides of the outermost choice, for the message (a nested choice says "chosen") */
   const struct air_val *s[2] = { p->elems[0], p->elems[1] };
   const char *what[2];
   unsigned bind[2];
   for (unsigned i = 0; i < 2; i++) {
      bool plain = s[i]->kind == AIR_VAL_PTR && s[i]->ptr.class < ARRAY_SIZE(kind);
      what[i] = s[i]->kind != AIR_VAL_PTR ? "a chosen pointer" : plain ? kind[s[i]->ptr.class] : "a pointer";
      bind[i] = s[i]->kind == AIR_VAL_PTR ? s[i]->ptr.binding : 0;
   }
   return air_error(c, "instruction: a store through a pointer chosen between two places (%s %u, %s %u), which "
                       "would have to write both of them", what[0], bind[0], what[1], bind[1]);
}

/*
 * (the K40's, 11-17) AND A LOOP-CARRIED POINTER: `%p = phi [%base, %pre], [%p.next, %latch]`, %p.next a GEP of %p --
 * a pointer walked through a buffer, the most common refusal of the iOS 16.5 image's entry points after calls (81:
 * ACT, CameraColorProcessing, CoreRE, MLCompute, MPSMatrix...). Its operand over the back edge has not been
 * translated when the phi is, so the phi cannot be resolved to it; but when every operand that HAS been names the
 * same buffer, the phi is that buffer at an offset carried like any other phi's value: a 32-bit register, loaded
 * here and stored at the end of each predecessor (translate_body's phi stores), where the back edge's operand --
 * translated by then -- is checked to name the same buffer too. The same register serves two operands of one
 * buffer at different offsets ("pointers that name different places" before). Not for a texture, a sampler, a
 * function constant or an argument buffer, whose offset is not a run-time number.
 */
static bool
resolve_pointer_phi(struct air_ctx *c, const struct air_inst *in, const bool *reachable,
                    const struct air_block *const *taken_only, const struct air_block *here)
{
   struct air_val *first = NULL, *null_texture = NULL;
   bool missing = false, differ = false;
   for (unsigned k = 0; k < in->num_operands; k++) {
      if (!in->targets[k] || !reachable[in->targets[k]->index])
         continue;
      /* (2026-12-14, S2.5) an edge the pipeline's constants ruled out (translate_body's taken_only) brings nothing:
       * Metal's null texture on the edge taken is the texture then, not the real one beside it */
      if (taken_only && taken_only[in->targets[k]->index] && taken_only[in->targets[k]->index] != here)
         continue;
      struct hash_entry *e = _mesa_hash_table_search(c->values, in->operands[k]);
      if (!e) {
         missing = true;
         continue;
      }
      struct air_val *v = e->data;
      if (!v || v->kind != AIR_VAL_PTR)
         return air_error(c, "instruction: a phi of pointers one of whose operands is "
                             "%s", v && v->kind == AIR_VAL_PTR_SELECT
                                      ? "itself a pointer chosen at run time"
                                      : "not a resolved pointer");
      /* (12-06, W8; as upstream's first-generation resolve_pointer_phi, 5dc6b008) Metal's null texture beside a real
       * one: the real one. Where the null one is the side taken, the function constant that chose it also guards
       * every use, so what is bound there is never read. (No phi had a null texture before: nothing changes.) */
      if (v->ptr.class == AIR_PTR_TEXTURE && v->ptr.binding == AIR_NULL_BINDING) {
         null_texture = v;
         continue;
      }
      if (!first)
         first = v;
      else if (!same_ptr(&first->ptr, &v->ptr)) {
         if (!same_place(&first->ptr, &v->ptr))
            return air_error(c, "instruction: a phi between pointers that name different "
                                "places, which would have to be chosen at run time");
         differ = true;
      }
   }
   if (!first && !missing)
      first = null_texture;
   if (!first)
      return air_error(c, missing ? "instruction: a phi of pointers whose every operand comes in over a loop "
                                    "edge"
                                  : "instruction: a phi of pointers with no reachable operand");
   if (!missing && !differ) {
      air_set(c, &in->base, first);
      return true;
   }
   if (!ptr_offset_is_runtime(first->ptr.class))
      return air_error(c, missing ? "instruction: a phi of pointers whose operand comes in over "
                                    "a loop edge, so which resource it is depends on the "
                                    "iteration"
                                  : "instruction: a phi between pointers that name different "
                                    "places, which would have to be chosen at run time");
   nir_builder entry = nir_builder_at(nir_before_impl(c->b.impl));
   nir_def *reg = nir_decl_reg(&entry, 1, 32, 0);
   _mesa_hash_table_insert(c->phi_regs, in, reg);
   struct air_ptr p = first->ptr;
   p.offset = nir_load_reg(&c->b, reg);
   air_set(c, &in->base, air_val_ptr(c, p));
   return true;
}

static bool
translate_body(struct air_ctx *c)
{
   const struct air_function *f = c->fn;

   /* phis first: each becomes a register, loaded where the phi is and stored
    * at the end of every predecessor (docs/air.md: NIR's own
    * nir_lower_goto_ifs does the same to make an unstructured CFG safe) --
    * except a phi of POINTERS, which has no bits and is resolved where it
    * stands (resolve_pointer_phi). It gets no register, and the store loop at
    * the end skips a phi that has none.
    */
   nir_builder entry = nir_builder_at(nir_before_impl(c->b.impl));
   for (unsigned bi = 0; bi < f->num_blocks; bi++) {
      const struct air_block *blk = &f->blocks[bi];
      for (unsigned i = 0; i < blk->num_insts; i++) {
         const struct air_inst *in = blk->insts[i];
         if (in->op != AIR_OP_PHI || in->base.type->kind == AIR_TYPE_POINTER)
            continue;
         /* A phi of an AGGREGATE, named here rather than by whatever notices
          * the consequence further down. A struct is a tree of values in this
          * translator and never a NIR value, so there is no register to carry
          * one across an edge; the honest form would be one phi per member,
          * which this does not build. Until it was named, a register of ZERO
          * bits was declared for it and the module failed later with
          * "a returned struct that was never built" -- true of the module, and
          * not what is wrong with it.
          */
         if (in->base.type->kind == AIR_TYPE_STRUCT ||
             in->base.type->kind == AIR_TYPE_ARRAY)
            return air_error(c, "instruction: a phi of %s, which NIR has no register for",
                             in->base.type->kind == AIR_TYPE_STRUCT ? "a struct"
                                                                    : "an array");
         if (odd_vector(in->base.type)) {
            /* (W10 P3.3) a phi of an odd-width vector (odd_vector: carried as its lanes) -- simdgroup_matrix
             * accumulators in the MPS kernels' loops -- is a register per lane kept (air_simd32_lanes) */
            unsigned n = air_simd32_lanes(c, in->base.type);
            nir_def **regs = ralloc_array(c->mem_ctx, nir_def *, n);
            for (unsigned k = 0; k < n; k++)
               regs[k] = nir_decl_reg(&entry, 1, air_nir_bit_size(c, in->base.type->elem), 0);
            _mesa_hash_table_insert(c->phi_regs, in, regs);
            continue;
         }
         nir_def *reg = nir_decl_reg(&entry, air_nir_components(in->base.type),
                                     air_nir_bit_size(c, in->base.type), 0);
         _mesa_hash_table_insert(c->phi_regs, in, reg);
      }
   }

   /* NIR's first block is the function's first; the rest are made as they
    * are reached, and nir_lower_goto_ifs puts them in order afterwards
    */
   _mesa_hash_table_insert(c->blocks, &f->blocks[0], nir_start_block(c->b.impl));

   unsigned *order = rzalloc_array(c->mem_ctx, unsigned, MAX2(f->num_blocks, 1));
   unsigned num_order = reverse_post_order(c, f, order);
   bool *reachable = rzalloc_array(c->mem_ctx, bool, MAX2(f->num_blocks, 1));
   for (unsigned oi = 0; oi < num_order; oi++)
      reachable[order[oi]] = true;

   /*
    * (2026-12-14, S2.5) With a pipeline's own constants (specialize), a branch or a switch they decide goes one way
    * only (body_known): `taken_only[b]` is the one successor block b goes to then, and `live[b]` whether any edge
    * taken reaches b. Reverse post-order visits a block after every predecessor but those over a back edge, so a block
    * no taken edge has reached by its turn is never reached and is not translated -- its code may use what the same
    * constants left out (fc_gate). Without specialize every block is live, as before.
    */
   const bool specialize = c->options && c->options->specialize;
   bool *live = rzalloc_array(c->mem_ctx, bool, MAX2(f->num_blocks, 1));
   const struct air_block **taken_only = rzalloc_array(c->mem_ctx, const struct air_block *, MAX2(f->num_blocks, 1));
   live[0] = true;

   for (unsigned oi = 0; oi < num_order; oi++) {
      unsigned bi = order[oi];
      const struct air_block *blk = &f->blocks[bi];
      if (specialize && !live[bi]) {
         reachable[bi] = false;  /* (resolve_pointer_phi and the phi stores pass over its edges) */
         c->pruned_blocks++;
         continue;
      }
      nir_block *nb = nir_block_of(c, blk);
      c->b.cursor = nir_after_block(nb);

      /* the phis of this block are its first instructions */
      for (unsigned i = 0; i < blk->num_insts; i++) {
         const struct air_inst *in = blk->insts[i];
         if (in->op != AIR_OP_PHI)
            continue;
         if (in->base.type->kind == AIR_TYPE_POINTER) {
            if (!resolve_pointer_phi(c, in, reachable, specialize ? taken_only : NULL, blk))
               return false;
            continue;
         }
         struct hash_entry *e = _mesa_hash_table_search(c->phi_regs, in);
         if (odd_vector(in->base.type)) {   /* (W10 P3.3) its lanes, a register each */
            nir_def **regs = e->data;
            struct air_val *v = air_val_agg(c, in->base.type->count);
            for (unsigned k = 0; k < air_simd32_lanes(c, in->base.type); k++)
               v->elems[k] = air_val_ssa(c, nir_load_reg(&c->b, regs[k]));
            air_set(c, &in->base, v);
            continue;
         }
         air_set(c, &in->base,
                 air_val_ssa(c, nir_load_reg(&c->b, e->data)));
      }

      for (unsigned i = 0; i < blk->num_insts; i++) {
         const struct air_inst *in = blk->insts[i];
         if (in->op == AIR_OP_PHI)
            continue;
         /* c->error as well as the return value: a refusal raised by something
          * that cannot report one upwards -- air_nir_bit_size, handed a width
          * NIR does not have -- must stop the walk here rather than let the
          * next instruction be built on top of it.
          */
         if (!translate_instruction(c, in) || c->error[0]) {
            /* say where, so the corpus report points at a line of the module */
            char where[64];
            snprintf(where, sizeof(where), " (block %u, instruction %u, opcode %u)",
                     bi, i, in->op);
            if (strlen(c->error) + strlen(where) < sizeof(c->error))
               strcat(c->error, where);
            return false;
         }
      }

      /* Where the phi stores of this block's successors go. A nop marks the
       * spot: without it, a block whose only instruction is its terminator
       * leaves the cursor at the end of the block, and a store put there
       * lands after the jump -- which NIR asserts on. vtn marks its blocks
       * the same way (vtn_cfg.c's end_nop).
       */
      nir_instr *end = &nir_nop(&c->b)->instr;
      nir_cursor at_end = nir_after_instr(end);
      _mesa_hash_table_insert(c->phi_cursors, blk,
                              ralloc_memdup(c->mem_ctx, &at_end, sizeof(at_end)));

      const struct air_inst *term = blk->insts[blk->num_insts - 1];
      /* (2026-12-14, S2.5) the successors this block goes to: all of them, or the one its decided branch takes */
      uint64_t decided;
      if (specialize && ((term->op == AIR_OP_BR && term->num_targets == 2 && term->num_operands == 1) ||
                         (term->op == AIR_OP_SWITCH && term->num_operands && term->num_targets)) &&
          body_known(c, term->operands[0], &decided, 0)) {
         const struct air_block *to = NULL;
         if (term->op == AIR_OP_BR) {
            to = term->targets[decided & 1 ? 0 : 1];
         } else {
            to = term->targets[0];
            for (unsigned k = 1; k < term->num_operands && k < term->num_targets; k++) {
               uint64_t val;
               if (!body_known(c, term->operands[k], &val, 0)) {
                  to = NULL;     /* (a case value not a number: the switch is left as it is) */
                  break;
               }
               if (val == decided) {
                  to = term->targets[k];
                  break;
               }
            }
         }
         if (to) {
            taken_only[bi] = to;
            live[to->index] = true;
            c->decided_branches++;
            nir_goto(&c->b, nir_block_of(c, to));
            continue;
         }
      }
      for (unsigned k = 0; k < term->num_targets; k++)
         if (term->targets[k] && (term->op == AIR_OP_BR || term->op == AIR_OP_SWITCH))
            live[term->targets[k]->index] = true;

      switch (term->op) {
      case AIR_OP_RET:
         if (!emit_return(c, term))
            return false;
         nir_goto(&c->b, c->b.impl->end_block);
         break;
      case AIR_OP_BR:
         if (term->num_targets == 1) {
            nir_goto(&c->b, nir_block_of(c, term->targets[0]));
         } else {
            nir_def *cond = air_get_ssa(c, term->operands[0]);
            if (!cond)
               return false;
            if (term->targets[0] == term->targets[1])
               nir_goto(&c->b, nir_block_of(c, term->targets[0]));
            else
               nir_goto_if(&c->b, nir_block_of(c, term->targets[0]), cond,
                           nir_block_of(c, term->targets[1]));
         }
         break;
      case AIR_OP_SWITCH: {
         /* NIR has no switch, so the cases become a chain of nir_goto_if:
          * each test gets its own block, and the last one falls to the
          * default. nir_lower_goto_ifs structures the result like every other
          * branch this translator emits.
          *
          * What makes the chain safe is where the phi stores already are: all
          * of this block's successors' stores sit at phi_cursors[blk], above
          * the chain, and each successor's phis have registers of their own --
          * so storing on an edge the chain does not take writes a register
          * that the block actually entered never reads. That is the same
          * property the conditional br above relies on, and the reason a
          * switch needs no per-edge bookkeeping.
          */
         nir_def *cond = air_get_ssa(c, term->operands[0]);
         if (!cond)
            return false;
         nir_block *deflt = nir_block_of(c, term->targets[0]);
         unsigned n = term->num_targets - 1;
         for (unsigned k = 0; k < n; k++) {
            nir_def *val = air_get_ssa(c, term->operands[1 + k]);
            if (!val)
               return false;
            nir_block *dest = nir_block_of(c, term->targets[1 + k]);
            bool last = k + 1 == n;
            nir_block *next = deflt;
            if (!last) {
               next = nir_block_create(c->nir);
               exec_list_push_tail(&c->b.impl->body, &next->cf_node.node);
               next->cf_node.parent = &c->b.impl->cf_node;
            }
            /* a last case that goes where the default goes is not a branch at
             * all, and nir_goto_if with one block on both sides is what the
             * conditional br above refuses for the same reason
             */
            if (dest == next)
               nir_goto(&c->b, dest);
            else
               nir_goto_if(&c->b, dest, nir_ieq(&c->b, cond, val), next);
            if (!last)
               c->b.cursor = nir_after_block(next);
         }
         if (n == 0)
            nir_goto(&c->b, deflt);
         break;
      }
      case AIR_OP_UNREACHABLE:
         nir_goto(&c->b, c->b.impl->end_block);
         break;
      default:
         return air_error(c, "instruction: block %u ends with opcode %u", bi, term->op);
      }
   }

   /* the phi stores, now that every value exists */
   for (unsigned bi = 0; bi < f->num_blocks; bi++) {
      const struct air_block *blk = &f->blocks[bi];
      for (unsigned i = 0; i < blk->num_insts; i++) {
         const struct air_inst *in = blk->insts[i];
         if (in->op != AIR_OP_PHI)
            continue;
         struct hash_entry *re = _mesa_hash_table_search(c->phi_regs, in);
         if (!re)
            continue; /* a phi in an unreachable block, or one of pointers */
         for (unsigned k = 0; k < in->num_operands; k++) {
            struct hash_entry *ce = _mesa_hash_table_search(c->phi_cursors, in->targets[k]);
            if (!ce)
               continue; /* an edge from a block the entry cannot reach */
            if (specialize && taken_only[in->targets[k]->index] && taken_only[in->targets[k]->index] != blk)
               continue; /* (2026-12-14, S2.5) an edge the pipeline's constants ruled out */
            c->b.cursor = *(nir_cursor *)ce->data;
            nir_def *val;
            if (odd_vector(in->base.type)) {   /* (W10 P3.3) lane by lane into the phi's registers */
               struct air_val *v = air_get(c, in->operands[k]);
               if (!v)
                  return false;
               if (v->kind != AIR_VAL_AGG)
                  return air_error(c, "instruction: a phi operand of a %u-lane vector that is not its lanes",
                                   (unsigned)in->base.type->count);
               nir_def **regs = re->data;
               unsigned bits = air_nir_bit_size(c, in->base.type->elem);
               for (unsigned l = 0; l < air_simd32_lanes(c, in->base.type); l++)
                  nir_store_reg(&c->b, vector_lane(c, v, l, bits), regs[l]);
               *(nir_cursor *)ce->data = c->b.cursor;
               continue;
            }
            if (in->base.type->kind == AIR_TYPE_POINTER) {
               /* (the K40's, 11-17) a pointer phi's offset register (resolve_pointer_phi): this operand's
                * offset, and the operand must name the phi's own buffer -- the back edge's is checked here */
               struct air_val *self = air_get(c, &in->base);
               struct air_val *v = air_get(c, in->operands[k]);
               if (!self || !v)
                  return false;
               if (v->kind != AIR_VAL_PTR || self->kind != AIR_VAL_PTR || !same_place(&self->ptr, &v->ptr))
                  return air_error(c, "instruction: a phi of pointers whose operand over a loop edge names "
                                      "another place than the others");
               val = v->ptr.offset ? v->ptr.offset : nir_imm_int(&c->b, 0);
            } else {
               val = air_get_ssa(c, in->operands[k]);
            }
            if (!val)
               return false;
            nir_store_reg(&c->b, val, re->data);
            /* later stores into the same block go after this one */
            *(nir_cursor *)ce->data = c->b.cursor;
         }
      }
   }
   return true;
}

/* -- module-scope variables --------------------------------------------- */

/* the index !air.function_constants gives this global, or -1 */
static int
function_constant_index(struct air_ctx *c, const struct air_global *g)
{
   const struct air_named_md *n = named_md(c->m, "air.function_constants");
   for (unsigned i = 0; i < (n ? n->num_ops : 0); i++) {
      const struct air_md *node = n->ops[i];
      if (!node || node->kind != AIR_MD_NODE || !node->num_ops)
         continue;
      if (!node->ops[0] || node->ops[0]->kind != AIR_MD_VALUE ||
          node->ops[0]->value != &g->base)
         continue;
      /* !{ptr @g, !"uint", !"name", i32 index, i1 true} */
      for (unsigned k = 1; k < node->num_ops; k++) {
         uint64_t idx;
         if (md_int(node, k, &idx))
            return (int)idx;
      }
      return -1;
   }
   return -1;
}

/* Decide what every global is: once per shader, because this appends inline
 * samplers to info->resources and lays out the shared and scratch memory. It
 * records rather than builds -- making the value needs a builder, and which
 * function's builder matters (see materialise_globals).
 */
/* The 64-bit `constexpr sampler` word, field by field (nir_air.h has where the
 * layout comes from and why it took three sources, and (2026-12-22) a fourth).
 * Bit 63 marks the one-word form and carries nothing; the two-word form's
 * second word carries the LOD bias, a half, in its bits 0-15. Address code 0 is
 * clamp-to-border: clamp_to_zero with a transparent black border, the border
 * colour otherwise; codes 4-7 are not the word's (AIR_SAMPLER_ADDRESS_INVALID,
 * refused by check_sampler_words). Every other field as it stands, a value the
 * word does not hold included: check_sampler_words says which.
 */
struct air_sampler_state
air_decode_sampler_words(uint64_t w, uint64_t w1)
{
#define FIELD(lo, n) ((unsigned)((w >> (lo)) & ((1ull << (n)) - 1)))
   struct air_sampler_state s = {
      .mag_filter = FIELD(9, 2),
      .min_filter = FIELD(11, 2),
      .mip_filter = FIELD(13, 2),
      .pixel_coord = FIELD(15, 1) != 0,
      .compare_func = FIELD(16, 4),
      .max_anisotropy = FIELD(20, 4) + 1,
      .lod_min = FIELD(24, 16),
      .lod_max = FIELD(40, 16),
      .border_color = FIELD(56, 2),
      .reduction = FIELD(58, 2),
      .lod_bias = (uint16_t)(w1 & 0xffff),
   };
   for (unsigned i = 0; i < 3; i++) {
      unsigned code = FIELD(3 * i, 3);
      s.address[i] = code >= 4 ? AIR_SAMPLER_ADDRESS_INVALID
                   : code == 0 && s.border_color != 0 ? AIR_SAMPLER_CLAMP_TO_BORDER
                   : (enum air_sampler_address)code;
   }
#undef FIELD
   return s;
}

struct air_sampler_state
air_decode_sampler_state(uint64_t w)
{
   return air_decode_sampler_words(w, 0);
}

/*
 * (2026-12-22) A `constexpr sampler`'s words that Apple's encoder would not have written, refused by name rather than
 * sampled as something else (metal2vulkan's from_words refuses the same): an address code of 4 to 7, a filter or mip
 * filter of 3, a compare function past 8 never, a border colour or reduction of 3, a set bit among 60-62 of the first
 * word or 16-63 of the second. Bit 63 of the first marks the one-word form and is not looked at.
 */
static bool
check_sampler_words(struct air_ctx *c, const char *name, uint64_t w, uint64_t w1)
{
   static const char *const axis[3] = { "an s address code", "a t address code", "an r address code" };
   const struct air_sampler_state s = air_decode_sampler_words(w, w1);
   const char *what = NULL;
   unsigned v = 0;

   for (unsigned i = 0; i < 3 && !what; i++) {
      if (s.address[i] == AIR_SAMPLER_ADDRESS_INVALID) {
         what = axis[i];
         v = (unsigned)(w >> (3 * i)) & 7;
      }
   }
   if (what) {
      /* said above */
   } else if (s.mag_filter > AIR_SAMPLER_BICUBIC || s.min_filter > AIR_SAMPLER_BICUBIC) {
      what = "a filter";
      v = MAX2(s.mag_filter, s.min_filter);
   } else if (s.mip_filter > AIR_SAMPLER_MIP_LINEAR) {
      what = "a mip filter";
      v = s.mip_filter;
   } else if (s.compare_func > 8) {
      what = "a compare function";
      v = s.compare_func;
   } else if (s.border_color > 2) {
      what = "a border colour";
      v = s.border_color;
   } else if (s.reduction > 2) {
      what = "a reduction";
      v = s.reduction;
   }
   if (what)
      return air_error(c, "interface: the inline sampler %s holds %s of %u, which a sampler's word does not hold "
                          "(0x%016llx)", name, what, v, (unsigned long long)w);
   if ((w >> 60) & 7)
      return air_error(c, "interface: the inline sampler %s sets bits %#x of 60-62, which a sampler's word keeps "
                          "zero (0x%016llx)", name, (unsigned)((w >> 60) & 7), (unsigned long long)w);
   if (w1 >> 16)
      return air_error(c, "interface: the inline sampler %s's second word is 0x%016llx: past its LOD bias in bits "
                          "0-15 it is zero", name, (unsigned long long)w1);
   return true;
}

/* (2026-12-22) A `constexpr sampler` global's words: an i64 is the one-word form (*w1 = 0), a [2 x i64] the two-word
 * form (AIR 2.7 on; nir_air.h) -- the global's type says which, as in metal2vulkan. A zeroinitializer is zeros. False
 * for anything else. */
static bool
inline_sampler_words(const struct air_global *g, uint64_t *w0, uint64_t *w1)
{
   const struct air_type *t = g->value_type;
   const struct air_constant *k = air_value_as_constant(g->init);

   *w0 = *w1 = 0;
   if (!g->init)
      return true;   /* (a declaration: as before, the zero word) */
   if (t && t->kind == AIR_TYPE_INT && t->bits == 64)
      return air_const_uint(g->init, w0);
   if (!k || !t || t->kind != AIR_TYPE_ARRAY || t->count != 2 || !t->elem || t->elem->kind != AIR_TYPE_INT ||
       t->elem->bits != 64)
      return false;
   if (k->ckind == AIR_CONST_NULL)
      return true;
   if (k->ckind == AIR_CONST_DATA && k->data && k->num_elems == 2) {
      *w0 = k->data[0];
      *w1 = k->data[1];
      return true;
   }
   return k->ckind == AIR_CONST_AGGREGATE && k->num_elems == 2 && air_const_uint(k->elems[0], w0) &&
          air_const_uint(k->elems[1], w1);
}

/*
 * (the K40's, 11-18) A constant's bytes as the module's data layout puts them in memory (little-endian), into buf at
 * off (buf zeroed beforehand: a zeroinitializer, an undef or a poison writes nothing). False for what this cannot lay
 * out -- a constant expression (a pointer), a vector of i1 (bit-packed) -- and the global stays where it was.
 */
static bool
write_constant_bytes(struct air_ctx *c, const struct air_value *v, const struct air_type *t, uint8_t *buf,
                     uint64_t off, uint64_t size)
{
   if (!v || v->kind != AIR_VALUE_CONSTANT || !t)
      return false;
   const struct air_constant *k = (const struct air_constant *)v;
   switch (k->ckind) {
   case AIR_CONST_NULL:
   case AIR_CONST_UNDEF:
   case AIR_CONST_POISON:
      return true;
   case AIR_CONST_INT:
   case AIR_CONST_FLOAT: {
      if (t->kind == AIR_TYPE_POINTER)
         return false;
      uint64_t bytes = air_type_alloc_size(c->m, t);
      if (!bytes || bytes > 8 || off + bytes > size)
         return false;
      uint64_t u = t->kind == AIR_TYPE_INT && t->bits == 1 ? (k->u & 1) : k->u;
      for (unsigned i = 0; i < bytes; i++)
         buf[off + i] = (uint8_t)(u >> (8 * i));
      return true;
   }
   case AIR_CONST_DATA:
   case AIR_CONST_AGGREGATE: {
      if (t->kind != AIR_TYPE_ARRAY && t->kind != AIR_TYPE_VECTOR && t->kind != AIR_TYPE_STRUCT)
         return false;
      if (t->kind == AIR_TYPE_VECTOR && t->elem && t->elem->kind == AIR_TYPE_INT && t->elem->bits == 1)
         return false;
      if (k->ckind == AIR_CONST_DATA && t->kind == AIR_TYPE_STRUCT)
         return false;
      for (unsigned i = 0; i < k->num_elems; i++) {
         const struct air_type *et = t->kind == AIR_TYPE_STRUCT ? (i < t->num_members ? t->members[i] : NULL) : t->elem;
         if (!et)
            return false;
         uint64_t eo = t->kind == AIR_TYPE_STRUCT ? air_struct_member_offset(c->m, t, i)
                                                  : i * air_type_alloc_size(c->m, et);
         if (k->ckind == AIR_CONST_DATA) {
            uint64_t bytes = air_type_alloc_size(c->m, et);
            if (!bytes || bytes > 8 || off + eo + bytes > size)
               return false;
            for (unsigned b = 0; b < bytes; b++)
               buf[off + eo + b] = (uint8_t)(k->data[i] >> (8 * b));
         } else if (!write_constant_bytes(c, k->elems[i], et, buf, off + eo, size)) {
            return false;
         }
      }
      return true;
   }
   default:
      return false;
   }
}

/*
 * (the K40's, 11-18) A CONSTANT GLOBAL WITH AN INITIALIZER into the shader's constant data -- `constant float W[7] =
 * {...}` at program scope (addrspace 2), or a `const` private one -- read with load_constant, which freedreno serves
 * from the shader's own constant buffer. Until 11-18 such a global fell to the private-variable road below: scratch
 * space, and nothing ever wrote the initializer into it, so every load of it at a run-time index read uninitialised
 * private memory. Nagram's camera and call-screen Gaussian blurs index their BLUR_WEIGHTS / BLUR_OFFSETS that way
 * (gaussianBlurVertical: 14 ldp of p[], no stp, in the PC's a650 code). False when the initializer cannot be laid
 * out; the global then stays on the old road.
 */
static bool
plan_constant_data(struct air_ctx *c, const struct air_global *g, struct air_global_plan *pl)
{
   if (!g->is_const || !g->init || (g->addrspace != 0 && g->addrspace != 2))
      return false;
   uint64_t size = air_type_alloc_size(c->m, g->value_type);
   if (!size || size > 64 * 1024)
      return false;
   unsigned align = MAX2(MAX2(g->align, air_type_abi_align(c->m, g->value_type)), 4);
   uint64_t at = ALIGN_POT((uint64_t)c->nir->constant_data_size, align);
   uint8_t *bytes = rzalloc_size(c->mem_ctx, size);
   if (!write_constant_bytes(c, g->init, g->value_type, bytes, 0, size))
      return false;
   uint8_t *data = reralloc_size(c->nir, c->nir->constant_data, at + size);
   if (!data)
      return false;
   memset(data + c->nir->constant_data_size, 0, at - c->nir->constant_data_size);
   memcpy(data + at, bytes, size);
   c->nir->constant_data = data;
   c->nir->constant_data_size = at + size;
   pl->class = AIR_PTR_CONSTANT_DATA;
   pl->offset = at;
   pl->has_offset = true;
   return true;
}

static void
plan_globals(struct air_ctx *c)
{
   c->global_plan = rzalloc_array(c->mem_ctx, struct air_global_plan,
                                  MAX2(c->m->num_globals, 1));
   for (unsigned i = 0; i < c->m->num_globals; i++) {
      struct air_global_plan *pl = &c->global_plan[i];
      const struct air_global *g = c->m->globals[i];
      const char *name = g->base.name ? g->base.name : "";

      /* llvm.compiler.used and llvm.global_ctors are lists for the linker,
       * not memory the shader reads
       */
      if (!strncmp(name, "llvm.", 5)) {
         pl->skip = true;
         continue;
      }

      if (g->externally_initialized) {
         int idx = function_constant_index(c, g);
         if (idx < 0) {
            air_error(c, "interface: an externally initialized variable that is not a "
                         "function constant");
            return;
         }
         pl->class = AIR_PTR_FUNCTION_CONSTANT;
         pl->binding = idx;
      } else if (!strncmp(name, "__air_sampler_state", 19)) {
         /* A sampler the shader declares itself. It needs a real index, not a
          * sentinel: the Adreno's texture instruction holds the sampler in a
          * four-bit field, and ~0u there asserts in ir3's encoder. The index
          * goes after the API's samplers, and the runtime creates the sampler
          * from the state word (docs/air.md section 7.7).
          */
         unsigned next = 0;
         for (unsigned k = 0; k < c->info->num_resources; k++)
            if (c->info->resources[k].kind == AIR_RESOURCE_SAMPLER)
               next = MAX2(next, c->info->resources[k].index + 1);
         pl->class = AIR_PTR_SAMPLER;
         pl->binding = next;

         /* (2026-12-22) one word or two (inline_sampler_words), and refused when a field holds what Apple's encoder
          * does not write (check_sampler_words) -- it was decoded as it stood before, address code 4 as
          * clamp_to_border and code 0 with an opaque border as clamp_to_zero, and the two-word form refused */
         uint64_t word = 0, word1 = 0;
         if (!inline_sampler_words(g, &word, &word1)) {
            air_error(c, "interface: an inline sampler whose state is not a constant i64 or [2 x i64]");
            return;
         }
         if (!check_sampler_words(c, name, word, word1))
            return;
         struct air_shader_info *info = c->info;
         info->resources = reralloc(c->mem_ctx, info->resources, struct air_resource,
                                    info->num_resources + 1);
         info->resources[info->num_resources++] = (struct air_resource) {
            .kind = AIR_RESOURCE_SAMPLER, .index = next, .read = true,
            .param = ~0u, .name = name,
            .inline_sampler = true, .sampler_state = word,
            .sampler = air_decode_sampler_words(word, word1),
            /* not through add_resource, so the "no group" value has to be
             * written here: a zeroed field would read as group 0, and a zeroed
             * argbuf_set as "member 0 of the set at Metal index 0" */
            .raster_order_group = -1,
            .argbuf_set = ~0u, .argbuf_id = ~0u,
         };
      } else if (g->addrspace == 3) {
         /* a static threadgroup array */
         unsigned align = MAX2(g->align, air_type_abi_align(c->m, g->value_type));
         c->shared_size = ALIGN_POT(c->shared_size, MAX2(align, 1));
         pl->class = AIR_PTR_SHARED;
         pl->offset = c->shared_size;
         pl->has_offset = true;
         c->shared_size += air_type_alloc_size(c->m, g->value_type);
      } else if (plan_constant_data(c, g, pl)) {
         /* a constant with an initializer: the shader's constant data (plan_constant_data) */
      } else {
         /* a program-scope variable: private to the invocation, written by
          * the static initializers below
          */
         unsigned align = MAX2(g->align, air_type_abi_align(c->m, g->value_type));
         c->scratch_size = ALIGN_POT(c->scratch_size, MAX2(align, 1));
         pl->class = AIR_PTR_SCRATCH;
         pl->offset = c->scratch_size;
         pl->has_offset = true;
         c->scratch_size += air_type_alloc_size(c->m, g->value_type);
      }
   }
}

/* Build the globals as values of the function being translated now. Called for
 * the entry point and again for every callee, because the byte offset is an
 * nir_def and a def belongs to one impl: handing a callee the entry point's
 * defs is what crashed nir_repair_ssa. Module-level constants need no such
 * care -- air_get materialises one on demand in whatever builder asks.
 */
static void
materialise_globals(struct air_ctx *c)
{
   for (unsigned i = 0; i < c->m->num_globals; i++) {
      const struct air_global_plan *pl = &c->global_plan[i];
      if (pl->skip)
         continue;
      const struct air_global *g = c->m->globals[i];
      struct air_ptr p = {
         .pointee = g->value_type,
         .class = pl->class,
         .binding = pl->binding,
         .offset = pl->has_offset ? nir_imm_int(&c->b, pl->offset) : NULL,
      };
      air_set(c, &g->base, air_val_ptr(c, p));
   }
}

/* The functions of @llvm.global_ctors, inlined at the top of the entry point:
 * this is where a function constant turns into the program-scope variable the
 * body reads (AV1SW computes kPixelShift from kBitDepth that way).
 */
static void
run_static_initializers(struct air_ctx *c)
{
   for (unsigned i = 0; i < c->m->num_functions; i++) {
      const struct air_function *f = c->m->functions[i];
      if (f->is_declaration || !f->section || strcmp(f->section, "air.static_init"))
         continue;
      if (f->num_args) {
         air_error(c, "interface: a static initializer with arguments");
         return;
      }
      if (f->num_blocks != 1) {
         /* A static initializer with branches cannot be translated in place:
          * the CFG walk owns the impl's start block, so running it a second
          * time in the same impl would map two AIR blocks onto it. It becomes
          * a nir_function instead and the entry point calls it, which is the
          * machinery a call of another function in the module already uses,
          * and nir_inline_functions folds it back in afterwards. The globals
          * it writes are at the offsets plan_globals decided, which is one
          * plan for the whole module, so the callee's stores and the entry
          * point's loads reach the same scratch.
          *
          * These are the GL-on-Metal fragment shaders, whose initializer
          * decides 58 function constants and has a switch in it -- which is
          * also why this could not be reached before the reader learnt to read
          * one.
          */
         nir_function *fn = translate_callee(c, f, NULL, NULL, NULL, NULL);
         if (!fn)
            return;   /* translate_callee has said why */
         nir_builder_instr_insert(&c->b, &nir_call_instr_create(c->nir, fn)->instr);
         continue;
      }
      /* its instructions, in place, without its ret */
      const struct air_block *blk = &f->blocks[0];
      c->in_static_init = true;         /* (2026-12-14, S2.5: body_known) */
      for (unsigned k = 0; k < blk->num_insts; k++) {
         const struct air_inst *in = blk->insts[k];
         if (in->op == AIR_OP_RET)
            continue;
         if (!translate_instruction(c, in)) {
            c->in_static_init = false;
            return;
         }
      }
      c->in_static_init = false;
   }
}

/* (the K40's, 11-17) Every array and string of an air_shader_info into mem_ctx: the translator's own last step (what
 * it hands back must not point into the module, which it frees), and a translation cache's (rwa_render_create: an
 * info kept, then copied out for each pipeline). dst may be src -- copied in place -- or another struct, which then
 * gets src's fields first. */
void
air_shader_info_copy(void *mem_ctx, struct air_shader_info *info, const struct air_shader_info *src)
{
   if (info != src)
      *info = *src;
   if (info->num_resources) {
      info->resources = ralloc_memdup(mem_ctx, info->resources,
                                      info->num_resources * sizeof(*info->resources));
      for (unsigned i = 0; i < info->num_resources; i++) {
         struct air_resource *r = &info->resources[i];
         r->name = ralloc_strdup(mem_ctx, r->name);
         r->type_name = ralloc_strdup(mem_ctx, r->type_name);
         /* (the K40's) the struct members, for reflection: out of ctx too */
         if (r->num_members) {
            r->members = ralloc_memdup(mem_ctx, r->members,
                                       r->num_members * sizeof(*r->members));
            for (unsigned m = 0; m < r->num_members; m++) {
               r->members[m].name = ralloc_strdup(mem_ctx, r->members[m].name);
               r->members[m].type_name = ralloc_strdup(mem_ctx, r->members[m].type_name);
            }
         } else {
            r->members = NULL;
         }
      }
   }
   if (info->num_varyings) {
      info->varyings = ralloc_memdup(mem_ctx, info->varyings,
                                     info->num_varyings * sizeof(*info->varyings));
      for (unsigned i = 0; i < info->num_varyings; i++) {
         info->varyings[i].name = ralloc_strdup(mem_ctx, info->varyings[i].name);
         info->varyings[i].link = ralloc_strdup(mem_ctx, info->varyings[i].link);   /* (S2.5) */
      }
   }
   if (info->num_vertex_attributes) {
      info->vertex_attributes =
         ralloc_memdup(mem_ctx, info->vertex_attributes,
                       info->num_vertex_attributes * sizeof(*info->vertex_attributes));
      for (unsigned i = 0; i < info->num_vertex_attributes; i++) {
         struct air_vertex_attribute *a = &info->vertex_attributes[i];
         a->name = ralloc_strdup(mem_ctx, a->name);
         a->type_name = ralloc_strdup(mem_ctx, a->type_name);
         a->function_constant = ralloc_strdup(mem_ctx, a->function_constant);
      }
   }
   if (info->num_notes) {
      info->notes = ralloc_memdup(mem_ctx, info->notes,
                                  info->num_notes * sizeof(*info->notes));
      for (unsigned i = 0; i < info->num_notes; i++)
         info->notes[i] = ralloc_strdup(mem_ctx, info->notes[i]);
   }
   info->entry_point = ralloc_strdup(mem_ctx, info->entry_point);
}

/* (the K40's, 11-17) where a translation's time goes, summed over every successful one until air_translation_times
 * takes it: [0] translations, [1] ns reading the module (air_module_read), [2] ns translating its body, [3] ns
 * structurizing, inlining and copying the info out */
static uint64_t air_times[4];

void
air_translation_times(uint64_t out[4])
{
   for (unsigned i = 0; i < 4; i++)
      out[i] = __atomic_exchange_n(&air_times[i], 0, __ATOMIC_RELAXED);
}

/* -- device buffers through the texture cache ----------------------------- */

bool
air_isam_ssbo_enabled(void)
{
   static int on = -1;

   if (on < 0) {
      const char *e = getenv("HAKIOS_METAL_ISAM_SSBO");
      on = e && e[0] == '1';
   }
   return on;
}

/*
 * (metal_isam_ssbo=1) ir3 reads an SSBO with ldib, which goes past the texture cache, unless the load may be moved
 * freely (ACCESS_CAN_REORDER): then it is an isam from the same descriptor (ir3_compiler_nir.c emit_intrinsic_load_ssbo;
 * freedreno's a6xx shader buffers are bindless, so the isam takes no texture or sampler slot). A scattered read of a
 * `device const` table costs several times less that way. The rules are the iOS 27 port's.
 *
 * `device const T *` says only that nothing is written through that argument. Another argument, or an image, may name
 * the same memory, and Metal's buffer indices say nothing of it. So the whole stage has to be free of anything that
 * writes a device buffer or orders accesses to one; and every device buffer has to be an argument of its own with an
 * index of its own, not a member of an argument buffer or an index the function constants compute. An image the stage
 * writes may be the same memory too, which a barrier makes visible to the loads after it: with both, nothing is marked.
 *
 * Only 16- and 32-bit loads: a byte keeps its ldib, as isam has no 8-bit read. The descriptor holds 32-bit words either
 * way; ir3 makes the word load and takes the half out of it, and keeps these flags. And only loads of one or two
 * components: the A650's isam reads one word (it has no isam.v), so a float4 is one ldib but four isam, with a
 * coordinate pair each. ir3 then keeps the variant without isam where the other one still costs registers
 * (tools/mesa/metal/ir3-without-isam.patch).
 */
static void
sample_read_only_buffers(struct air_ctx *c)
{
   const struct air_shader_info *si = c->info;
   nir_shader *s = c->nir;

   if (!air_isam_ssbo_enabled() || !c->direct_reads || c->ordered_ssbo || c->computed_ssbo || si->fbfetch_targets ||
       (s->info.stage != MESA_SHADER_COMPUTE && s->info.stage != MESA_SHADER_VERTEX &&
        s->info.stage != MESA_SHADER_FRAGMENT))
      return;

   bool image_written = false;
   uint32_t seen = 0;
   for (unsigned i = 0; i < si->num_resources; i++) {
      const struct air_resource *r = &si->resources[i];
      if (r->kind == AIR_RESOURCE_IMAGE && r->write)
         image_written = true;
      if (r->kind != AIR_RESOURCE_DEVICE_BUFFER)
         continue;
      if (!r->read || r->write || r->argbuf_set != ~0u || r->raster_order_group >= 0 || r->index >= 32 ||
          (seen & (1u << r->index)))
         return;
      seen |= 1u << r->index;
   }

   /* what the code does, whatever the declarations say -- all of it before the first load is marked */
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic == nir_intrinsic_store_ssbo || in->intrinsic == nir_intrinsic_ssbo_atomic ||
                in->intrinsic == nir_intrinsic_ssbo_atomic_swap)
               return;
            if (image_written && in->intrinsic == nir_intrinsic_barrier &&
                (nir_intrinsic_memory_modes(in) & (nir_var_mem_ssbo | nir_var_mem_global | nir_var_image)))
               return;
         }
      }
   }

   unsigned loads = 0;
   uint32_t buffers = 0;
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *ld = nir_instr_as_intrinsic(instr);
            if (ld->intrinsic != nir_intrinsic_load_ssbo || (ld->def.bit_size != 32 && ld->def.bit_size != 16) ||
                ld->def.num_components > 2 || !nir_src_is_const(ld->src[0]) ||
                (nir_intrinsic_access(ld) & (ACCESS_VOLATILE | ACCESS_COHERENT)))
               continue;
            unsigned slot = nir_src_as_uint(ld->src[0]);
            if (slot >= 32 || !(c->direct_reads & seen & (1u << slot)))
               continue;
            nir_intrinsic_set_access(ld, nir_intrinsic_access(ld) | ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
            loads++;
            buffers |= 1u << slot;
         }
      }
   }
   if (loads)
      air_note(c, "metal_isam_ssbo=1: %u loads may go through the texture cache, device buffers 0x%x", loads, buffers);
}

/* -- the entry point ---------------------------------------------------- */

nir_shader *
air_to_nir(void *mem_ctx, const void *bitcode, size_t size, const char *entry_point,
           const struct air_to_nir_options *options,
           const nir_shader_compiler_options *nir_options,
           struct air_shader_info *info, const char **error)
{
   uint64_t t_begin = os_time_get_nano(), t_read = 0, t_body = 0;   /* (air_translation_times) */
   void *ctx = ralloc_context(mem_ctx);
   struct air_shader_info local_info = { 0 };
   struct air_ctx c = {
      .mem_ctx = ctx,
      .options = options,
      .info = info ? info : &local_info,
   };
   memset(c.info, 0, sizeof(*c.info));

   const char *read_error = NULL;
   c.m = air_module_read(ctx, bitcode, size, &read_error);
   if (!c.m) {
      if (error)
         *error = ralloc_asprintf(mem_ctx, "reader: %s", read_error);
      ralloc_free(ctx);
      return NULL;
   }
   t_read = os_time_get_nano();
   /* (the K40's, 11-17) the module's own constants, as air_module_function_constants reads them, from this parse
    * (air_to_nir_options.module_constants) */
   struct air_to_nir_options own;
   if (options && options->module_constants) {
      own = *options;
      own.constants = NULL;
      own.num_constants = 0;
      const struct air_named_md *n = named_md(c.m, "air.function_constants");
      if (n && n->num_ops) {
         struct air_constant_value *v = rzalloc_array(ctx, struct air_constant_value, n->num_ops);
         for (unsigned i = 0; i < n->num_ops; i++) {
            const struct air_md *node = n->ops[i];
            for (unsigned k = 1; k < (node ? node->num_ops : 0); k++) {
               uint64_t idx;
               if (md_int(node, k, &idx)) {
                  v[own.num_constants++].index = idx;
                  break;
               }
            }
         }
         own.constants = v;
      }
      c.options = &own;
   }

   const struct air_md *entry = NULL;
   int stage = module_stage(c.m, &entry);
   if (stage == -2) {
      if (error)
         *error = ralloc_strdup(mem_ctx, "stage: no entry point metadata");
      ralloc_free(ctx);
      return NULL;
   }
   /* air.visible: a library function, linked into its caller at pipeline time
    * (docs/air.md section 7.5). Not an entry point, so not a shader -- unless
    * the caller asks for the generated wrapper, which makes one compute shader
    * whose only job is to call it (wrap_library_function).
    */
   bool wrap = false;
   if (stage == MESA_SHADER_NONE) {
      if (!options || !options->library_wrapper) {
         if (error)
            *error = ralloc_strdup(mem_ctx,
                                   "stage: air.visible, a library function (not yet)");
         ralloc_free(ctx);
         return NULL;
      }
      stage = MESA_SHADER_COMPUTE;
      wrap = true;
   }

   if (!entry->num_ops || !entry->ops[0] || entry->ops[0]->kind != AIR_MD_VALUE ||
       entry->ops[0]->value->kind != AIR_VALUE_FUNCTION) {
      if (error)
         *error = ralloc_strdup(mem_ctx, "stage: entry point metadata without a function");
      ralloc_free(ctx);
      return NULL;
   }
   const struct air_function *fn = (const struct air_function *)entry->ops[0]->value;
   if (entry_point && strcmp(entry_point, fn->base.name ? fn->base.name : "")) {
      if (error)
         *error = ralloc_asprintf(mem_ctx, "stage: this module's entry point is %s",
                                  fn->base.name);
      ralloc_free(ctx);
      return NULL;
   }
   if (fn->is_declaration) {
      if (error)
         *error = ralloc_strdup(mem_ctx, "stage: the entry point has no body");
      ralloc_free(ctx);
      return NULL;
   }
   c.fn = fn;
   /* (W10 P3.3) a module that calls a simdgroup_matrix or simdgroup_async_copy function is translated on Metal's
    * 32-lane SIMD-group (air_ctx.simd32): every one of them was refused before this, so nothing that translated
    * changes */
   for (unsigned i = 0; i < c.m->num_functions; i++) {
      const char *nm = c.m->functions[i]->base.name;
      if (c.m->functions[i]->is_declaration && nm &&
          (!strncmp(nm, "air.simdgroup_matrix_8x8_", 25) || !strncmp(nm, "air.simdgroup_async_copy_", 25)))
         c.simd32 = true;
   }
   /* (W10 P3.5) metal_simd32=1: a kernel on Metal's 32-lane SIMD-group, every SIMD-group function clustered to it
    * (air_intrinsics.c "metal_simd32"); a simd32 module's group is 32 lanes either way. The width is the info's
    * (simd_width), which the pipeline's threadExecutionWidth reports. */
   if (air_simd32_width() && stage == MESA_SHADER_COMPUTE) {
      c.simd_lanes = c.simd32 ? 32 : air_simd32_width();
      c.simd_clustered = true;
      c.info->simd_width = c.simd_lanes;
   } else if (c.simd32) {
      c.simd_lanes = 32;
   }
   /* ... and one with more copies than a shader can carry is refused by name: each copy is a loop of its own here
    * (air_intrinsics.c async_copy_op), and MPSMatrix's MatrixMultiplyNNA14_M32_N128_singlebuffer_all_types --
    * 3 136 copies over every type its function constants choose between -- ran past metal-check's 300 s of debug
    * ir3 and past llvmpipe's nesting limit (LP_MAX_TGSI_NESTING) the day it first translated */
   unsigned copies = 0;
   for (unsigned i = 0; c.simd32 && i < c.m->num_functions; i++) {
      const struct air_function *f = c.m->functions[i];
      for (unsigned bi = 0; !f->is_declaration && bi < f->num_blocks; bi++)
         for (unsigned k = 0; k < f->blocks[bi].num_insts; k++) {
            const struct air_inst *ci = f->blocks[bi].insts[k];
            copies += ci->op == AIR_OP_CALL && ci->num_operands && ci->operands[0]->name &&
                      !strncmp(ci->operands[0]->name, "air.simdgroup_async_copy_", 25);
         }
   }
   if (copies > 256) {
      if (error)
         *error = ralloc_asprintf(mem_ctx, "simd: %u simdgroup_async_copy calls, each a loop of its own here: more "
                                  "than a shader carries (256)", copies);
      ralloc_free(ctx);
      return NULL;
   }

   c.nir = nir_shader_create(mem_ctx, stage, nir_options, NULL);
   c.nir->info.name = ralloc_strdup(c.nir, fn->base.name ? fn->base.name : "air");
   c.nir->info.internal = false;
   c.fns = _mesa_pointer_hash_table_create(ctx);
   nir_function *main = nir_function_create(c.nir, "main");
   main->is_entrypoint = true;
   c.b = nir_builder_at(nir_before_impl(nir_function_impl_create(main)));
   c.b.impl->structured = false;
   c.const_cursor = nir_before_impl(c.b.impl);

   c.values = _mesa_pointer_hash_table_create(ctx);
   c.globals = _mesa_pointer_hash_table_create(ctx);
   c.blocks = _mesa_pointer_hash_table_create(ctx);
   c.phi_cursors = _mesa_pointer_hash_table_create(ctx);
   c.phi_regs = _mesa_pointer_hash_table_create(ctx);
   c.num_params = fn->num_args;
   c.params = rzalloc_array(ctx, struct air_val *, MAX2(c.num_params, 1));

   c.info->stage = stage;
   c.info->entry_point = fn->base.name;

   /* the outputs: fields of the returned struct, in order. A wrapped library
    * function has none of this: its result is a value the wrapper stores to a
    * buffer, not a shader output, and its own metadata uses air.visible_input
    * and air.visible_output rather than the keys translate_input reads.
    */
   const struct air_md *out_node = (!wrap && entry->num_ops > 1) ? entry->ops[1] : NULL;
   const struct air_type *rt = fn->fn_type->elem;
   unsigned num_fields = wrap ? 0 :
                         rt->kind == AIR_TYPE_STRUCT ? rt->num_members :
                         rt->kind == AIR_TYPE_VOID ? 0 : 1;
   c.num_outputs = num_fields;
   c.outputs = rzalloc_array(ctx, __typeof__(*c.outputs), MAX2(num_fields, 1));

   unsigned next_out_varying = 0, next_in_varying = 0;
   if (out_node && out_node->num_ops != num_fields && num_fields) {
      air_error(&c, "interface: %u outputs for %u result fields", out_node->num_ops,
                num_fields);
   } else {
      for (unsigned i = 0; i < num_fields && !c.error[0]; i++) {
         const struct air_type *ft = rt->kind == AIR_TYPE_STRUCT ? rt->members[i] : rt;
         if (!out_node || i >= out_node->num_ops || !out_node->ops[i]) {
            air_error(&c, "interface: result field %u has no metadata", i);
            break;
         }
         translate_output(&c, out_node->ops[i], i, ft, &next_out_varying);
      }
   }

   /* the inputs */
   const struct air_md *in_node = (!wrap && entry->num_ops > 2) ? entry->ops[2] : NULL;
   for (unsigned i = 0; i < (in_node ? in_node->num_ops : 0) && !c.error[0]; i++)
      translate_input(&c, in_node->ops[i], &next_in_varying);

   /* Now that every direct argument's Metal index is known, the members of the
    * argument buffers can be given bindings that cannot collide with them --
    * and before plan_globals, so that a shader's own `constexpr sampler` still
    * comes after every sampler the API binds.
    */
   if (!c.error[0] && c.num_argbufs)
      allocate_argbuf_indices(&c);

   /* the entry point's parameters, as the body will read them */
   for (unsigned i = 0; i < (wrap ? 0 : c.num_params) && !c.error[0]; i++) {
      if (c.params[i])
         air_set(&c, &fn->args[i], c.params[i]);
      else
         air_error(&c, "interface: parameter %u has no metadata", i);
   }

   if (!c.error[0])
      plan_globals(&c);
   c.globals_scratch_end = c.scratch_size;   /* (2026-12-14, S2.5: the program-scope variables' part of scratch) */
   if (!c.error[0])
      materialise_globals(&c);
   /* (2026-12-14, S2.5) with a pipeline's own constants the static initializers are translated only when the body
    * read a variable they set that body_known could not decide, or they did something fc_run could not follow: their
    * values are numbers in the body otherwise (a fragment of CoreAnimation's uber shader ran its whole 58-constant
    * initializer into scratch, ~100 stores, in front of every pixel). Their place is kept in front of the body. */
   bool defer_static_init = !wrap && c.options && c.options->specialize;
   nir_instr *static_init_at = NULL;
   if (!c.error[0] && defer_static_init)
      static_init_at = &nir_nop(&c.b)->instr;
   else if (!c.error[0])
      run_static_initializers(&c);

   if (!c.error[0]) {
      if (wrap) {
         /* air.visible's second operand is the result node, whose one entry
          * carries air.visible_output and the type's name
          */
         const struct air_md *rn = entry->num_ops > 1 ? entry->ops[1] : NULL;
         wrap_library_function(&c, rn && rn->num_ops ? rn->ops[0] : NULL,
                               entry->num_ops > 2 ? entry->ops[2] : NULL);
      }
      else
         translate_body(&c);
   }
   if (!c.error[0] && static_init_at) {
      fc_evaluate(&c);
      if (c.needs_static_init || c.fc_effects_unknown || c.fc_failed) {
         c.b.cursor = nir_after_instr(static_init_at);
         run_static_initializers(&c);
      }
   }
   /* (2026-12-14, S2.5) what a pipeline's own constants decided (air_to_nir_options.specialize) */
   if (!c.error[0] && c.options && c.options->specialize)
      air_note(&c, "specialized on %u function constants: %u arguments and result fields left out by their "
                   "predicates, %u branches and %u selects decided, %u blocks not translated, the static "
                   "initializers %s",
               c.options->num_constants, c.gated_out, c.decided_branches, c.decided_selects, c.pruned_blocks,
               !static_init_at ? "translated first"
               : c.needs_static_init || c.fc_effects_unknown || c.fc_failed ? "translated (needed)" : "folded away");

   if (c.error[0]) {
      if (error)
         *error = ralloc_strdup(mem_ctx, c.error);
      ralloc_free(c.nir);
      ralloc_free(ctx);
      return NULL;
   }

   /* What the shader expects to be bound, as NIR counts it: Metal's indices
    * are the binding numbers, so a shader using [[buffer(14)]] alone still
    * declares fifteen UBOs. ir3 and NIR's own passes read these.
    */
   for (unsigned i = 0; i < c.info->num_resources; i++) {
      const struct air_resource *r = &c.info->resources[i];
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
         c.nir->info.num_ubos = MAX2(c.nir->info.num_ubos, r->index + 1);
         break;
      case AIR_RESOURCE_DEVICE_BUFFER:
         c.nir->info.num_ssbos = MAX2(c.nir->info.num_ssbos, r->index + 1);
         break;
      case AIR_RESOURCE_TEXTURE:
         c.nir->info.num_textures = MAX2(c.nir->info.num_textures, r->index + 1);
         BITSET_SET(c.nir->info.textures_used, r->index);
         break;
      case AIR_RESOURCE_IMAGE:
         c.nir->info.num_images = MAX2(c.nir->info.num_images, r->index + 1);
         BITSET_SET(c.nir->info.images_used, r->index);
         break;
      default:
         break;
      }
   }

   c.nir->scratch_size = c.scratch_size;
   c.nir->info.shared_size = c.shared_size;
   c.info->threadgroup_bytes = c.shared_size;
   c.nir->info.io_lowered = false;
   if (stage == MESA_SHADER_COMPUTE) {
      /* the threadgroup size is a dispatch argument, not a shader constant */
      c.nir->info.workgroup_size_variable = true;
   }

   t_body = os_time_get_nano();
   nir_lower_goto_ifs(c.nir);

   /* Fold in any function of the module the shader called, and then drop the
    * callees. This has to come after nir_lower_goto_ifs and not before: this
    * translator emits an unstructured CFG, and nir_inline_functions walks the
    * control-flow tree, which asserts on one. The pass order inside is the one
    * nir_functions.c prescribes -- inline, then nir_opt_deref to undo the cast
    * a pointer parameter leaves behind, then delete everything but the entry
    * point, which every consumer of this NIR assumes.
    */
   /* (the K40's, 11-17) the RETURNS first: nir_lower_goto_ifs turns a goto to a function's end block into a return
    * jump wherever it is not the last thing. In a callee nir_inline_function_impl asserts there is none ("type !=
    * nir_jump_return"; spirv_to_nir lowers them first for the same reason) -- a release build skipped the assertion
    * and the inlined CFG was wrong: ir3's register allocator crashed on RenderBox's filter_blur_fragment and four of
    * its neighbours (wsl/ir3-debug-one.sh, the PC's debug ir3_compiler). In the entry point ir3's divergence
    * analysis has no return either ("Unsupported return instruction": MLCompute's concat_channels_forward). */
   NIR_PASS(_, c.nir, nir_lower_returns);
   if (_mesa_hash_table_num_entries(c.fns)) {
      NIR_PASS(_, c.nir, nir_inline_functions);
      NIR_PASS(_, c.nir, nir_opt_deref);
      nir_remove_non_entrypoints(c.nir);
      NIR_PASS(_, c.nir, nir_lower_variable_initializers, nir_var_function_temp);
      NIR_PASS(_, c.nir, nir_split_var_copies);
      NIR_PASS(_, c.nir, nir_lower_var_copies);
      NIR_PASS(_, c.nir, nir_lower_vars_to_ssa);
      NIR_PASS(_, c.nir, nir_opt_dce);
   }

   /* (2026-12-21, HAKIOS_AIR_SPLIT_LOCALS=1) the allocas that are locals of their own (split_locals): the entry
    * point's own locals now that it is the only function; and no scratch at all when nothing loads or stores it any
    * more (the program-scope variables' place, say, that every access of was folded away) */
   if (c.split_made) {
      NIR_PASS(_, c.nir, nir_lower_global_vars_to_local);
      /* the components of a uvec4[] local nothing writes, dropped (local_access): what nir_shrink_vec_array_vars
       * reads -- a store's value straight from a load of the same element, which is the same deref once CSE has made
       * the two one -- needs the copies and the twins gone first */
      NIR_PASS(_, c.nir, nir_copy_prop);
      NIR_PASS(_, c.nir, nir_opt_cse);
      NIR_PASS(_, c.nir, nir_opt_dce);
      NIR_PASS(_, c.nir, nir_shrink_vec_array_vars, nir_var_function_temp);
      NIR_PASS(_, c.nir, nir_opt_dce);
      NIR_PASS(_, c.nir, nir_remove_dead_variables, nir_var_shader_temp | nir_var_function_temp, NULL);
      bool raw = false;
      nir_foreach_function_impl(impl, c.nir) {
         nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
               if (instr->type == nir_instr_type_intrinsic &&
                   (nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_scratch ||
                    nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_store_scratch))
                  raw = true;
            }
         }
      }
      if (!raw)
         c.nir->scratch_size = 0;
   }

   sample_read_only_buffers(&c);
   nir_index_ssa_defs(nir_shader_get_entrypoint(c.nir));

   if (info) {
      /* The info's arrays live under mem_ctx, not under the scratch context --
       * and so must every STRING in them, which is the part this used to get
       * wrong. `air_md_string` returns a NUL-terminated copy allocated as a
       * child of the metadata node it came from, so every `air.arg_name` and
       * `air.arg_type_name` in here pointed into the module, which is under
       * `ctx`, which is freed three lines below. The caller was handed
       * pointers into freed memory and mostly got away with it, because the
       * bytes usually survive; what it looks like when they do not is
       * `--interface` printing `name=on=1` for an attribute whose name is
       * `texcoord1`, which is how this was found -- vattrcheck.py counted four
       * attributes in a three-attribute shader because two garbled lines each
       * carried a stray tab.
       *
       * vertex_attributes was not copied at all, which was the same bug with
       * no bytes left to get away with.
       */
      air_shader_info_copy(mem_ctx, info, info);   /* (the K40's, 11-17: the copy, a function of its own) */
   }
   ralloc_free(ctx);
   if (error)
      *error = NULL;
   {
      uint64_t t_end = os_time_get_nano();   /* (air_translation_times) */

      __atomic_fetch_add(&air_times[0], 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&air_times[1], t_read - t_begin, __ATOMIC_RELAXED);
      __atomic_fetch_add(&air_times[2], t_body - t_read, __ATOMIC_RELAXED);
      __atomic_fetch_add(&air_times[3], t_end - t_body, __ATOMIC_RELAXED);
   }
   return c.nir;
}
