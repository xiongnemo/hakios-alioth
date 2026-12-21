/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * Bitcode records -> struct air_module. The record layouts are those LLVM
 * has written since the 4.0/5.0 days (string table, relative value ids,
 * explicit types on loads, GEPs and calls), which is what Apple's
 * metalfe-31001 emits: typed pointers, MODULE_CODE_VERSION 2. Version 1, which
 * Apple's compiler still writes for old deployment targets (air64-apple-ios11,
 * Flutter's Impeller shaders), is the same but for names: no string table,
 * names in the symbol tables (record_base, read_module_vst).
 * (2026-12-22, issue #17) And the records of LLVM 3.5's time that an older
 * metal compiler writes: METADATA_OLD_NODE and OLD_FN_NODE (read_md_old_node),
 * GEP_OLD, INBOUNDS_GEP_OLD and STORE_OLD (typed pointers giving the types).
 *
 * (12-06) The bounds -- every count against the bits left to read, forward
 * references, metadata ids and kinds, string-table and blob lengths, alignments,
 * types that hold themselves or nest past MAX_TYPE_DEPTH, every allocation
 * checked -- are from oosexgang/hakios-xnu-kernel common e6585602: "metal: the
 * AIR bitcode reader (both copies) bounds every count by the bits left, checks
 * forward references, metadata ids, blob and string lengths and alignments,
 * refuses recursive and too-deep types and caches layouts, and checks .metallib
 * offsets" (135 fuzzed inputs crashed or hung it), merged by hand into our
 * reader (version 1 modules, the linear allocator and the layout memo are ours).
 * Checked by upstream's tools/air/readercheck.c (built with a sanitizer against this reader).
 */

#include "air_module.h"
#include "air_bitcode.h"

#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

#include "util/macros.h"
#include "util/ralloc.h"

/* block ids */
enum {
   MODULE_BLOCK_ID = 8,
   PARAMATTR_BLOCK_ID = 9,
   PARAMATTR_GROUP_BLOCK_ID = 10,
   CONSTANTS_BLOCK_ID = 11,
   FUNCTION_BLOCK_ID = 12,
   IDENTIFICATION_BLOCK_ID = 13,
   VALUE_SYMTAB_BLOCK_ID = 14,
   METADATA_BLOCK_ID = 15,
   METADATA_ATTACHMENT_ID = 16,
   TYPE_BLOCK_ID_NEW = 17,
   USELIST_BLOCK_ID = 18,
   OPERAND_BUNDLE_TAGS_BLOCK_ID = 21,
   METADATA_KIND_BLOCK_ID = 22,
   STRTAB_BLOCK_ID = 23,
   SYMTAB_BLOCK_ID = 25,
   SYNC_SCOPE_NAMES_BLOCK_ID = 26,
};

/* module records */
enum {
   MODULE_CODE_VERSION = 1,
   MODULE_CODE_TRIPLE = 2,
   MODULE_CODE_DATALAYOUT = 3,
   MODULE_CODE_SECTIONNAME = 5,
   MODULE_CODE_GLOBALVAR = 7,
   MODULE_CODE_FUNCTION = 8,
   MODULE_CODE_GCNAME = 11,
   MODULE_CODE_VSTOFFSET = 13,
   MODULE_CODE_SOURCE_FILENAME = 16,
   MODULE_CODE_HASH = 17,
};

/* type records */
enum {
   TYPE_CODE_NUMENTRY = 1,
   TYPE_CODE_VOID = 2,
   TYPE_CODE_FLOAT = 3,
   TYPE_CODE_DOUBLE = 4,
   TYPE_CODE_LABEL = 5,
   TYPE_CODE_OPAQUE = 6,
   TYPE_CODE_INTEGER = 7,
   TYPE_CODE_POINTER = 8,
   TYPE_CODE_HALF = 10,
   TYPE_CODE_ARRAY = 11,
   TYPE_CODE_VECTOR = 12,
   TYPE_CODE_X86_FP80 = 13,
   TYPE_CODE_FP128 = 14,
   TYPE_CODE_PPC_FP128 = 15,
   TYPE_CODE_METADATA = 16,
   TYPE_CODE_X86_MMX = 17,
   TYPE_CODE_STRUCT_ANON = 18,
   TYPE_CODE_STRUCT_NAME = 19,
   TYPE_CODE_STRUCT_NAMED = 20,
   TYPE_CODE_FUNCTION = 21,
   TYPE_CODE_TOKEN = 22,
   TYPE_CODE_BFLOAT = 23,
   TYPE_CODE_OPAQUE_POINTER = 25,
};

/* constants records */
enum {
   CST_CODE_SETTYPE = 1,
   CST_CODE_NULL = 2,
   CST_CODE_UNDEF = 3,
   CST_CODE_INTEGER = 4,
   CST_CODE_WIDE_INTEGER = 5,
   CST_CODE_FLOAT = 6,
   CST_CODE_AGGREGATE = 7,
   CST_CODE_STRING = 8,
   CST_CODE_CSTRING = 9,
   CST_CODE_CE_BINOP = 10,
   CST_CODE_CE_CAST = 11,
   CST_CODE_CE_GEP_OLD = 12,
   CST_CODE_CE_SELECT = 13,
   CST_CODE_CE_EXTRACTELT = 14,
   CST_CODE_CE_INSERTELT = 15,
   CST_CODE_CE_SHUFFLEVEC = 16,
   CST_CODE_CE_CMP = 17,
   CST_CODE_CE_INBOUNDS_GEP = 20,
   CST_CODE_DATA = 22,
   CST_CODE_CE_GEP_WITH_INRANGE_INDEX = 24,
   CST_CODE_CE_UNOP = 25,
   CST_CODE_POISON = 26,
};

/* function records */
enum {
   FUNC_CODE_DECLAREBLOCKS = 1,
   FUNC_CODE_INST_BINOP = 2,
   FUNC_CODE_INST_CAST = 3,
   FUNC_CODE_INST_GEP_OLD = 4,            /* (these _OLDs: LLVM's before 3.7, issue #17) */
   FUNC_CODE_INST_SELECT = 5,
   FUNC_CODE_INST_EXTRACTELT = 6,
   FUNC_CODE_INST_INSERTELT = 7,
   FUNC_CODE_INST_SHUFFLEVEC = 8,
   FUNC_CODE_INST_CMP = 9,
   FUNC_CODE_INST_RET = 10,
   FUNC_CODE_INST_BR = 11,
   FUNC_CODE_INST_SWITCH = 12,
   FUNC_CODE_INST_UNREACHABLE = 15,
   FUNC_CODE_INST_PHI = 16,
   FUNC_CODE_INST_ALLOCA = 19,
   FUNC_CODE_INST_LOAD = 20,
   FUNC_CODE_INST_STORE_OLD = 24,
   FUNC_CODE_INST_EXTRACTVAL = 26,
   FUNC_CODE_INST_INSERTVAL = 27,
   FUNC_CODE_INST_CMP2 = 28,
   FUNC_CODE_INST_VSELECT = 29,
   FUNC_CODE_INST_INBOUNDS_GEP_OLD = 30,
   FUNC_CODE_DEBUG_LOC_AGAIN = 33,
   FUNC_CODE_INST_CALL = 34,
   FUNC_CODE_DEBUG_LOC = 35,
   FUNC_CODE_INST_FENCE = 36,
   FUNC_CODE_INST_GEP = 43,
   FUNC_CODE_INST_STORE = 44,
   FUNC_CODE_INST_CMPXCHG = 46,
   FUNC_CODE_OPERAND_BUNDLE = 55,
   FUNC_CODE_INST_UNOP = 56,
   FUNC_CODE_INST_FREEZE = 58,
   FUNC_CODE_INST_ATOMICRMW = 59,
};

/* metadata records */
enum {
   METADATA_STRING_OLD = 1,
   METADATA_VALUE = 2,
   METADATA_NODE = 3,
   METADATA_NAME = 4,
   METADATA_DISTINCT_NODE = 5,
   METADATA_KIND = 6,
   METADATA_LOCATION = 7,
   METADATA_OLD_NODE = 8,
   METADATA_OLD_FN_NODE = 9,
   METADATA_NAMED_NODE = 10,
   METADATA_ATTACHMENT = 11,
   METADATA_STRINGS = 35,
   METADATA_GLOBAL_DECL_ATTACHMENT = 36,
   METADATA_INDEX_OFFSET = 38,
   METADATA_INDEX = 39,
   METADATA_ARG_LIST = 46,
};

enum { VST_CODE_ENTRY = 1, VST_CODE_BBENTRY = 2, VST_CODE_FNENTRY = 3 };

/* call record CC field */
#define CALL_TAIL_BIT 0
#define CALL_CCONV_SHIFT 1
#define CALL_EXPLICIT_TYPE_BIT 15
#define CALL_FMF_BIT 17

struct reader {
   struct air_module *m;
   struct air_bitstream bs;

   /* values of the function being read, after the module's */
   unsigned num_values, cap_values;
   struct air_value **values;

   /* The types the record gave for operands not yet defined, by value id.
    * An entry is the current function's only when its fn is fn_serial: the
    * table is not cleared between functions, which for a large table and many
    * small functions would cost their product.
    */
   unsigned cap_fwd, fn_serial;
   struct { const struct air_type *type; unsigned fn; } *fwd;

   /* metadata ids: the module's, then the current function's */
   unsigned num_md, cap_md;
   struct air_md **md;
   /* (2026-12-22, issue #17) the value operands of METADATA_OLD_NODE records: metadata of their own, as LLVM makes
    * them (ValueAsMetadata), but without an id of their own, so kept apart from md[] for resolve_md_values */
   unsigned num_md_unlisted, cap_md_unlisted;
   struct air_md **md_unlisted;

   const uint8_t *strtab;
   size_t strtab_size;

   unsigned num_bodies_read;
   struct air_function *cur_fn;
   unsigned cur_inst_id;     /* all instructions, for attachments */
   unsigned num_fn_insts, cap_fn_insts;
   struct air_inst **fn_insts;

   const char *pending_md_name;

   /* (the K40's, 11-17) the instructions, constants and their operand arrays come from here: hundreds a module,
    * each its own malloc and free under ralloc before -- with the frees at the end of a translation, a third of
    * its time went to the allocator (callgrind, Impeller's shaders). None of them is ever grown, freed alone or
    * a ralloc parent (a metadata node is one, air_md_string: those stay ralloc'd). A child of the module. */
   linear_ctx *lin;
};

/* (12-06) NULL when there is no memory, as rzalloc: every caller checks (e6585602's bounds, below). Mesa's linear
 * allocator takes the size as an unsigned and rounds it up: an array of 4 GB or more would come out as a small one,
 * so a large one is ralloc'd on its own (the reader's bounds keep any count far below that for a real module). */
static void *
lin_zalloc(struct reader *r, size_t size, size_t count)
{
   if (r->lin && size && count <= (UINT32_MAX / 2) / size)
      return linear_zalloc_child_array(r->lin, size, count);
   return rzalloc_array_size(r->m, size, count);
}

static bool
fail(struct reader *r, const char *fmt, ...)
{
   if (r->m->error[0])
      return false;
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(r->m->error, sizeof(r->m->error), fmt, ap);
   va_end(ap);
   return false;
}

static bool
check_bs(struct reader *r)
{
   if (r->bs.error[0])
      return fail(r, "bitstream: %s", r->bs.error);
   return true;
}

/* Limits on what one module may ask the reader to allocate or walk. Each is
 * far beyond what Apple's compiler writes for a shader, and each count is
 * also checked against the bits left to read (air_bs_bits_left).
 */
#define MAX_TYPES (1u << 20)
#define MAX_BLOCKS (1u << 20)
/* how far ahead of the values defined an operand may be: the table of their
 * types grows to it, 16 bytes a value
 */
#define MAX_FORWARD (1u << 20)
#define MAX_MD_KINDS 4096
/* struct in array in struct...: the layout functions recurse this deep */
#define MAX_TYPE_DEPTH 256
/* LLVM's own bound (IntegerType::MAX_INT_BITS) */
#define MAX_INT_BITS (1u << 23)

/* -- types -------------------------------------------------------------- */

/* An alignment as the module records give it: log2 + 1, 0 for none. LLVM
 * allows up to 2^32; past 2^31 it is no alignment of a shader's, and
 * 1u << 32 or more is undefined.
 */
static bool
log2_align(struct reader *r, uint64_t v, unsigned *align)
{
   if (v > 32)
      return fail(r, "alignment of 2^%" PRIu64, v - 1);
   *align = v ? 1u << (v - 1) : 0;
   return true;
}

static const struct air_type *
type_by_id(struct reader *r, uint64_t id)
{
   if (id >= r->m->num_types) {
      fail(r, "type id %" PRIu64 " out of range (%u types)", id, r->m->num_types);
      return NULL;
   }
   return &r->m->types[id];
}

/* pointers that the bitcode does not list (to functions, to globals with an
 * explicit type), made on the side
 */
static const struct air_type *
pointer_to(struct reader *r, const struct air_type *elem, unsigned as)
{
   for (unsigned i = 0; i < r->m->num_types; i++) {
      const struct air_type *t = &r->m->types[i];
      if (t->kind == AIR_TYPE_POINTER && t->elem == elem && t->addrspace == as)
         return t;
   }
   struct air_type *t = rzalloc(r->m, struct air_type);
   t->kind = AIR_TYPE_POINTER;
   t->id = ~0u;
   t->elem = elem;
   t->addrspace = as;
   return t;
}

/* A type that a record holds by value (an array's element, a struct's
 * member, a function's return or parameter) must be defined before it, as
 * LLVM's writer orders them, unless it is a named struct, which may be
 * referred to ahead of its body. Otherwise a type could be made to contain
 * itself, and every walk of it would never end. Pointers may refer ahead.
 */
static const struct air_type *
member_type(struct reader *r, uint64_t id, unsigned next, bool *ahead)
{
   const struct air_type *t = type_by_id(r, id);
   if (t && id >= next)
      ahead[id] = true;
   return t;
}

static bool
read_type_block(struct reader *r)
{
   struct air_module *m = r->m;
   unsigned next = 0;
   const char *pending_name = NULL;
   /* the types referred to by value ahead of their definition */
   bool *ahead = NULL;

   for (;;) {
      struct air_bs_entry e = air_bs_next(&r->bs);
      if (e.kind == AIR_BS_END_BLOCK)
         return true;
      if (e.kind == AIR_BS_ENTER_BLOCK) {
         air_bs_skip_block(&r->bs);
         continue;
      }
      if (e.kind != AIR_BS_RECORD)
         return check_bs(r) && fail(r, "type block ends early");

      if (e.id == TYPE_CODE_NUMENTRY) {
         if (e.num_ops < 1)
            return fail(r, "NUMENTRY without a count");
         if (m->types)
            return fail(r, "a second NUMENTRY");
         /* each type is a record of its own, a bit at the very least */
         if (e.ops[0] > MAX_TYPES || e.ops[0] > air_bs_bits_left(&r->bs))
            return fail(r, "NUMENTRY of %" PRIu64 " types", e.ops[0]);
         m->types = rzalloc_array(m, struct air_type, MAX2(e.ops[0], 1));
         ahead = rzalloc_array(m, bool, MAX2(e.ops[0], 1));
         if (!m->types || !ahead)
            return fail(r, "no memory for %" PRIu64 " types", e.ops[0]);
         m->num_types = e.ops[0];
         for (unsigned i = 0; i < m->num_types; i++) {
            m->types[i].id = i;
            m->types[i].kind = AIR_TYPE_UNKNOWN;
         }
         continue;
      }
      if (e.id == TYPE_CODE_STRUCT_NAME) {
         pending_name = air_bs_ops_to_string(m, e.ops, e.num_ops);
         continue;
      }
      if (next >= m->num_types)
         return fail(r, "more types than NUMENTRY said");

      struct air_type *t = &m->types[next];
      switch (e.id) {
      case TYPE_CODE_VOID: t->kind = AIR_TYPE_VOID; break;
      case TYPE_CODE_HALF: t->kind = AIR_TYPE_HALF; break;
      case TYPE_CODE_BFLOAT: t->kind = AIR_TYPE_BFLOAT; break;
      case TYPE_CODE_FLOAT: t->kind = AIR_TYPE_FLOAT; break;
      case TYPE_CODE_DOUBLE: t->kind = AIR_TYPE_DOUBLE; break;
      case TYPE_CODE_LABEL: t->kind = AIR_TYPE_LABEL; break;
      case TYPE_CODE_METADATA: t->kind = AIR_TYPE_METADATA; break;
      case TYPE_CODE_TOKEN: t->kind = AIR_TYPE_TOKEN; break;
      case TYPE_CODE_X86_FP80:
      case TYPE_CODE_FP128:
      case TYPE_CODE_PPC_FP128:
      case TYPE_CODE_X86_MMX:
         t->kind = AIR_TYPE_UNKNOWN;
         break;
      case TYPE_CODE_INTEGER:
         if (e.num_ops < 1)
            return fail(r, "INTEGER type without a width");
         if (e.ops[0] < 1 || e.ops[0] > MAX_INT_BITS)
            return fail(r, "INTEGER type of %" PRIu64 " bits", e.ops[0]);
         t->kind = AIR_TYPE_INT;
         t->bits = e.ops[0];
         break;
      case TYPE_CODE_POINTER:
         if (e.num_ops < 1)
            return fail(r, "POINTER type without a pointee");
         t->kind = AIR_TYPE_POINTER;
         t->elem = type_by_id(r, e.ops[0]);
         t->addrspace = e.num_ops > 1 ? e.ops[1] : 0;
         break;
      case TYPE_CODE_OPAQUE_POINTER:
         t->kind = AIR_TYPE_POINTER;
         t->addrspace = e.num_ops > 0 ? e.ops[0] : 0;
         break;
      case TYPE_CODE_ARRAY:
      case TYPE_CODE_VECTOR:
         if (e.num_ops < 2)
            return fail(r, "ARRAY/VECTOR type without a size and element");
         t->kind = e.id == TYPE_CODE_ARRAY ? AIR_TYPE_ARRAY : AIR_TYPE_VECTOR;
         t->count = e.ops[0];
         t->elem = member_type(r, e.ops[1], next, ahead);
         if (e.id == TYPE_CODE_VECTOR && e.num_ops > 2 && e.ops[2])
            return fail(r, "scalable vector type");
         /* (ours, 12-06) LLVM's element count is an unsigned of 1 or more; a larger one would wrap the layout's
          * sums (air_layout.c's power of two of its size) */
         if (e.id == TYPE_CODE_VECTOR && (t->count == 0 || t->count > UINT32_MAX))
            return fail(r, "vector of %" PRIu64 " elements", t->count);
         /* LLVM's rule, and what air_type_bit_size() and air_type_scalar() take for granted:
          * a vector of vectors would be walked as deep as it was nested
          */
         if (e.id == TYPE_CODE_VECTOR && t->elem && t->elem->kind != AIR_TYPE_INT &&
             !air_type_is_float(t->elem) && t->elem->kind != AIR_TYPE_POINTER)
            return fail(r, "vector of type %u, which is no integer, float or pointer", t->elem->id);
         break;
      case TYPE_CODE_OPAQUE:
         t->kind = AIR_TYPE_STRUCT;
         t->opaque = true;
         t->name = pending_name;
         pending_name = NULL;
         break;
      case TYPE_CODE_STRUCT_ANON:
      case TYPE_CODE_STRUCT_NAMED:
         if (e.num_ops < 1)
            return fail(r, "STRUCT type without the packed flag");
         t->kind = AIR_TYPE_STRUCT;
         t->packed = e.ops[0];
         t->num_members = e.num_ops - 1;
         t->members = ralloc_array(m, const struct air_type *, MAX2(t->num_members, 1));
         if (!t->members)
            return fail(r, "no memory for a struct of %u members", t->num_members);
         for (unsigned i = 0; i < t->num_members; i++)
            t->members[i] = member_type(r, e.ops[1 + i], next, ahead);
         if (e.id == TYPE_CODE_STRUCT_NAMED) {
            t->name = pending_name;
            pending_name = NULL;
         }
         break;
      case TYPE_CODE_FUNCTION:
         if (e.num_ops < 2)
            return fail(r, "FUNCTION type without vararg and return");
         t->kind = AIR_TYPE_FUNCTION;
         t->vararg = e.ops[0];
         t->elem = member_type(r, e.ops[1], next, ahead);
         t->num_members = e.num_ops - 2;
         t->members = ralloc_array(m, const struct air_type *, MAX2(t->num_members, 1));
         if (!t->members)
            return fail(r, "no memory for a function of %u parameters", t->num_members);
         for (unsigned i = 0; i < t->num_members; i++)
            t->members[i] = member_type(r, e.ops[2 + i], next, ahead);
         break;
      default:
         return fail(r, "unknown type record %u", e.id);
      }
      if (m->error[0])
         return false;
      /* (after the record: one that holds its own type is held ahead too) */
      if (ahead[next] && e.id != TYPE_CODE_STRUCT_NAMED && e.id != TYPE_CODE_OPAQUE)
         return fail(r, "type %u is held by value before it is defined, and is no named struct",
                     next);
      next++;
   }
}

/* Named structs may still contain themselves by value (%s = { [1 x %s] }),
 * and a chain of nested types can be made as deep as the module is long; the
 * layout functions, and the translation's walks of a type, recurse through
 * both. So every type's depth is worked out here, once: a type reached again
 * while its own members are being walked contains itself, and one nested
 * deeper than MAX_TYPE_DEPTH is refused. The walk then leaves each type's
 * size and alignment with it (layout_align / layout_size), its members'
 * already known, so that working out a layout later is linear in the type too.
 */
#define DEPTH_ON_PATH UINT32_MAX

static bool
check_type(struct reader *r, struct air_type *t, unsigned *depth, unsigned path)
{
   struct air_module *m = r->m;
   if (depth[t->id] == DEPTH_ON_PATH)
      return fail(r, "type %u contains itself", t->id);
   if (depth[t->id])
      return true;
   /* (a type this far down is nested deeper still: the recursion stops here) */
   if (path > MAX_TYPE_DEPTH)
      return fail(r, "type %u nested more than %u deep", t->id, MAX_TYPE_DEPTH);
   depth[t->id] = DEPTH_ON_PATH;

   unsigned n = 0, deepest = 0;
   const struct air_type *const *held = NULL;
   if (t->kind == AIR_TYPE_ARRAY || t->kind == AIR_TYPE_VECTOR) {
      n = 1;
      held = &t->elem;
   } else if (t->kind == AIR_TYPE_STRUCT) {
      n = t->num_members;
      held = t->members;
   }
   for (unsigned i = 0; i < n; i++) {
      /* (every type held by value is one of the table's: type_by_id) */
      if (held[i]->id >= m->num_types)
         return fail(r, "type %u holds a type outside the table", t->id);
      if (!check_type(r, &m->types[held[i]->id], depth, path + 1))
         return false;
      deepest = MAX2(deepest, depth[held[i]->id]);
   }
   if (deepest + 1 > MAX_TYPE_DEPTH)
      return fail(r, "type %u nested more than %u deep", t->id, MAX_TYPE_DEPTH);

   /* (ours: the two keep their memo in the type themselves, air_layout.c; its members' are already there) */
   (void)air_type_alloc_size(m, t);
   (void)air_type_abi_align(m, t);
   depth[t->id] = deepest + 1;
   return true;
}

static bool
check_types(struct reader *r)
{
   struct air_module *m = r->m;
   unsigned *depth = rzalloc_array(m, unsigned, MAX2(m->num_types, 1));
   if (!depth)
      return fail(r, "no memory to check %u types", m->num_types);
   for (unsigned i = 0; i < m->num_types; i++)
      if (!check_type(r, &m->types[i], depth, 0))
         return false;
   ralloc_free(depth);
   return true;
}

/* -- values ------------------------------------------------------------- */

static bool
push_value(struct reader *r, struct air_value *v)
{
   if (r->num_values == r->cap_values) {
      unsigned cap = r->cap_values < UINT32_MAX / 2 ? MAX2(256, r->cap_values * 2) : 0;
      struct air_value **values = cap ? reralloc(r->m, r->values, struct air_value *, cap) : NULL;
      if (!values)
         return fail(r, "no memory for %u values", r->num_values + 1);
      r->values = values;
      r->cap_values = cap;
   }
   v->id = r->num_values;
   r->values[r->num_values++] = v;
   return true;
}

static struct air_value *
value_by_id(struct reader *r, unsigned id)
{
   if (id >= r->num_values || !r->values[id]) {
      fail(r, "value %u is not defined (%u values)", id, r->num_values);
      return NULL;
   }
   return r->values[id];
}

static int64_t
decode_signed(uint64_t v)
{
   if ((v & 1) == 0)
      return (int64_t)(v >> 1);
   if (v != 1)
      return -(int64_t)(v >> 1);
   return INT64_MIN;
}

static uint64_t
truncate_to(const struct air_type *t, uint64_t v)
{
   const struct air_type *s = air_type_scalar(t);
   if (s->kind == AIR_TYPE_INT && s->bits < 64)
      return v & ((1ull << s->bits) - 1);
   return v;
}

static struct air_constant *
new_constant(struct reader *r, const struct air_type *t, enum air_const_kind k)
{
   struct air_constant *c = lin_zalloc(r, sizeof(struct air_constant), 1);
   if (!c) {
      fail(r, "no memory for a constant");
      return NULL;
   }
   c->base.kind = AIR_VALUE_CONSTANT;
   c->base.type = t;
   c->ckind = k;
   return push_value(r, &c->base) ? c : NULL;
}

static bool
expr_operands(struct reader *r, struct air_constant *c, unsigned n)
{
   c->operands = lin_zalloc(r, sizeof(struct air_value *), MAX2(n, 1));
   c->pending = lin_zalloc(r, sizeof(unsigned), MAX2(n, 1));
   if (!c->operands || !c->pending) {
      c->pending = NULL;
      return fail(r, "no memory for a constant expression of %u operands", n);
   }
   c->num_operands = n;
   return true;
}

static bool
read_constants_block(struct reader *r)
{
   const struct air_type *cur = NULL;
   unsigned first = r->num_values;

   for (;;) {
      struct air_bs_entry e = air_bs_next(&r->bs);
      if (e.kind == AIR_BS_END_BLOCK)
         break;
      if (e.kind == AIR_BS_ENTER_BLOCK) {
         air_bs_skip_block(&r->bs);
         continue;
      }
      if (e.kind != AIR_BS_RECORD)
         return check_bs(r) && fail(r, "constants block ends early");

      if (e.id == CST_CODE_SETTYPE) {
         if (e.num_ops < 1 || !(cur = type_by_id(r, e.ops[0])))
            return fail(r, "SETTYPE without a type");
         continue;
      }
      if (!cur)
         return fail(r, "constant before SETTYPE");

      struct air_constant *c;
      switch (e.id) {
      case CST_CODE_NULL:
         if (!new_constant(r, cur, AIR_CONST_NULL))
            return false;
         break;
      case CST_CODE_UNDEF:
         if (!new_constant(r, cur, AIR_CONST_UNDEF))
            return false;
         break;
      case CST_CODE_POISON:
         if (!new_constant(r, cur, AIR_CONST_POISON))
            return false;
         break;
      case CST_CODE_INTEGER:
         if (e.num_ops < 1)
            return fail(r, "INTEGER constant without a value");
         if (!(c = new_constant(r, cur, AIR_CONST_INT)))
            return false;
         c->u = truncate_to(cur, (uint64_t)decode_signed(e.ops[0]));
         break;
      case CST_CODE_WIDE_INTEGER:
         return fail(r, "integer constant wider than 64 bits");
      case CST_CODE_FLOAT:
         if (e.num_ops < 1)
            return fail(r, "FLOAT constant without a value");
         if (!air_type_is_float(cur))
            return fail(r, "FLOAT constant of a non-float type");
         if (!(c = new_constant(r, cur, AIR_CONST_FLOAT)))
            return false;
         c->u = e.ops[0];
         break;
      case CST_CODE_AGGREGATE:
         if (!(c = new_constant(r, cur, AIR_CONST_AGGREGATE)))
            return false;
         c->elems = lin_zalloc(r, sizeof(struct air_value *), MAX2(e.num_ops, 1));
         c->pending = lin_zalloc(r, sizeof(unsigned), MAX2(e.num_ops, 1));
         if (!c->elems || !c->pending) {
            c->pending = NULL;
            return fail(r, "no memory for an aggregate of %u elements", e.num_ops);
         }
         c->num_elems = e.num_ops;
         for (unsigned i = 0; i < e.num_ops; i++)
            c->pending[i] = e.ops[i];
         break;
      case CST_CODE_STRING:
      case CST_CODE_CSTRING:
      case CST_CODE_DATA: {
         unsigned n = e.num_ops + (e.id == CST_CODE_CSTRING);
         if (!(c = new_constant(r, cur, AIR_CONST_DATA)))
            return false;
         c->data = lin_zalloc(r, sizeof(uint64_t), MAX2(n, 1));
         if (!c->data)
            return fail(r, "no memory for a constant of %u elements", n);
         c->num_elems = n;
         for (unsigned i = 0; i < e.num_ops; i++)
            c->data[i] = e.ops[i];
         break;
      }
      case CST_CODE_CE_CAST:
         if (e.num_ops < 3)
            return fail(r, "CE_CAST too short");
         if (!(c = new_constant(r, cur, AIR_CONST_EXPR)))
            return false;
         c->expr_op = AIR_OP_CAST;
         c->expr_sub = e.ops[0];
         if (!expr_operands(r, c, 1))
            return false;
         c->pending[0] = e.ops[2];
         break;
      case CST_CODE_CE_BINOP:
         if (e.num_ops < 3)
            return fail(r, "CE_BINOP too short");
         if (!(c = new_constant(r, cur, AIR_CONST_EXPR)))
            return false;
         c->expr_op = AIR_OP_BINOP;
         c->expr_sub = e.ops[0];
         if (!expr_operands(r, c, 2))
            return false;
         c->pending[0] = e.ops[1];
         c->pending[1] = e.ops[2];
         break;
      case CST_CODE_CE_UNOP:
         if (e.num_ops < 2)
            return fail(r, "CE_UNOP too short");
         if (!(c = new_constant(r, cur, AIR_CONST_EXPR)))
            return false;
         c->expr_op = AIR_OP_UNOP;
         c->expr_sub = e.ops[0];
         if (!expr_operands(r, c, 1))
            return false;
         c->pending[0] = e.ops[1];
         break;
      case CST_CODE_CE_GEP_OLD:
      case CST_CODE_CE_INBOUNDS_GEP:
      case CST_CODE_CE_GEP_WITH_INRANGE_INDEX: {
         unsigned i = 0;
         /* (the type and flags come first: without them, num_ops - i below wraps) */
         if (e.id == CST_CODE_CE_GEP_WITH_INRANGE_INDEX && e.num_ops < 2)
            return fail(r, "CE_GEP_WITH_INRANGE_INDEX too short");
         if (!(c = new_constant(r, cur, AIR_CONST_EXPR)))
            return false;
         c->expr_op = AIR_OP_GEP;
         if (e.id == CST_CODE_CE_GEP_WITH_INRANGE_INDEX || (e.num_ops & 1))
            c->src_type = type_by_id(r, e.ops[i++]);
         if (e.id == CST_CODE_CE_GEP_WITH_INRANGE_INDEX)
            c->inbounds = e.ops[i++] & 1;
         else
            c->inbounds = e.id == CST_CODE_CE_INBOUNDS_GEP;
         if ((e.num_ops - i) & 1)
            return fail(r, "CE_GEP with an odd operand list");
         if (!expr_operands(r, c, (e.num_ops - i) / 2))
            return false;
         for (unsigned k = 0; i < e.num_ops; i += 2, k++)
            c->pending[k] = e.ops[i + 1]; /* (type, value) pairs */
         break;
      }
      case CST_CODE_CE_SELECT:
         if (e.num_ops < 3)
            return fail(r, "CE_SELECT too short");
         if (!(c = new_constant(r, cur, AIR_CONST_EXPR)))
            return false;
         c->expr_op = AIR_OP_SELECT;
         if (!expr_operands(r, c, 3))
            return false;
         for (unsigned i = 0; i < 3; i++)
            c->pending[i] = e.ops[i];
         break;
      case CST_CODE_CE_EXTRACTELT:
         if (e.num_ops < 3)
            return fail(r, "CE_EXTRACTELT too short");
         if (!(c = new_constant(r, cur, AIR_CONST_EXPR)))
            return false;
         c->expr_op = AIR_OP_EXTRACTELT;
         if (!expr_operands(r, c, 2))
            return false;
         c->pending[0] = e.ops[1];
         c->pending[1] = e.ops[e.num_ops == 4 ? 3 : 2];
         break;
      case CST_CODE_CE_INSERTELT:
         if (e.num_ops < 3)
            return fail(r, "CE_INSERTELT too short");
         if (!(c = new_constant(r, cur, AIR_CONST_EXPR)))
            return false;
         c->expr_op = AIR_OP_INSERTELT;
         if (!expr_operands(r, c, 3))
            return false;
         c->pending[0] = e.ops[0];
         c->pending[1] = e.ops[1];
         c->pending[2] = e.ops[e.num_ops == 4 ? 3 : 2];
         break;
      case CST_CODE_CE_SHUFFLEVEC:
         if (e.num_ops < 3)
            return fail(r, "CE_SHUFFLEVEC too short");
         if (!(c = new_constant(r, cur, AIR_CONST_EXPR)))
            return false;
         c->expr_op = AIR_OP_SHUFFLEVEC;
         if (!expr_operands(r, c, 3))
            return false;
         for (unsigned i = 0; i < 3; i++)
            c->pending[i] = e.ops[i];
         break;
      case CST_CODE_CE_CMP:
         if (e.num_ops < 4)
            return fail(r, "CE_CMP too short");
         if (!(c = new_constant(r, cur, AIR_CONST_EXPR)))
            return false;
         c->expr_op = AIR_OP_CMP;
         c->expr_sub = e.ops[3];
         if (!expr_operands(r, c, 2))
            return false;
         c->pending[0] = e.ops[1];
         c->pending[1] = e.ops[2];
         break;
      default:
         return fail(r, "unknown constant record %u", e.id);
      }
      if (r->m->error[0])
         return false;
   }

   /* aggregates and expressions may name constants that come after them */
   for (unsigned i = first; i < r->num_values; i++) {
      struct air_constant *c = (struct air_constant *)r->values[i];
      if (!c->pending)
         continue;
      if (c->ckind == AIR_CONST_AGGREGATE) {
         for (unsigned k = 0; k < c->num_elems; k++)
            if (!(c->elems[k] = value_by_id(r, c->pending[k])))
               return false;
      } else {
         for (unsigned k = 0; k < c->num_operands; k++)
            if (!(c->operands[k] = value_by_id(r, c->pending[k])))
               return false;
      }
      c->pending = NULL;
   }
   return true;
}

/* -- metadata ----------------------------------------------------------- */

static struct air_md *
new_md(struct reader *r, enum air_md_kind k)
{
   /* (the K40's, 11-17) linear too (lin_zalloc): air_md_string parents its copies on md->mem_ctx, the module */
   struct air_md *md = lin_zalloc(r, sizeof(struct air_md), 1);
   if (!md) {
      fail(r, "no memory for metadata");
      return NULL;
   }
   md->mem_ctx = r->m;
   md->kind = k;
   md->id = r->num_md;
   md->function_local = r->cur_fn != NULL;
   if (r->num_md == r->cap_md) {
      unsigned cap = r->cap_md < UINT32_MAX / 2 ? MAX2(256, r->cap_md * 2) : 0;
      struct air_md **mds = cap ? reralloc(r->m, r->md, struct air_md *, cap) : NULL;
      if (!mds) {
         fail(r, "no memory for %u metadata", r->num_md + 1);
         return NULL;
      }
      r->md = mds;
      r->cap_md = cap;
   }
   r->md[r->num_md++] = md;
   return md;
}

/* (2026-12-22, issue #17) a value operand of a METADATA_OLD_NODE: a VALUE node like METADATA_VALUE's, with no metadata
 * id of its own (LLVM's ValueAsMetadata::get, numbered nowhere), resolved with the listed ones (resolve_md_values) */
static struct air_md *
new_unlisted_value_md(struct reader *r, const struct air_type *type, uint64_t value_id)
{
   struct air_md *md = lin_zalloc(r, sizeof(struct air_md), 1);
   if (!md) {
      fail(r, "no memory for metadata");
      return NULL;
   }
   if (value_id > UINT32_MAX) {
      fail(r, "metadata names value %" PRIu64, value_id);
      return NULL;
   }
   md->mem_ctx = r->m;
   md->kind = AIR_MD_VALUE;
   md->id = ~0u;
   md->function_local = r->cur_fn != NULL;
   md->value_type = type;
   md->value_id = (unsigned)value_id;
   if (r->num_md_unlisted == r->cap_md_unlisted) {
      unsigned cap = r->cap_md_unlisted < UINT32_MAX / 2 ? MAX2(64, r->cap_md_unlisted * 2) : 0;
      struct air_md **mds = cap ? reralloc(r->m, r->md_unlisted, struct air_md *, cap) : NULL;
      if (!mds) {
         fail(r, "no memory for %u metadata values", r->num_md_unlisted + 1);
         return NULL;
      }
      r->md_unlisted = mds;
      r->cap_md_unlisted = cap;
   }
   r->md_unlisted[r->num_md_unlisted++] = md;
   return md;
}

/*
 * (2026-12-22, issue #17: TikTok) METADATA_OLD_NODE [ty, val]* and METADATA_OLD_FN_NODE [ty, val]: metadata as LLVM
 * wrote it before 3.6 split metadata from values, which an older Apple metal compiler still emits -- TikTok's render
 * pipeline was refused at "unsupported metadata record 8", and the app used the nil it got back. Read as LLVM's own
 * MetadataLoader reads them (parseOneMetadata):
 *
 *   OLD_NODE     a node, its operands in (type, value) pairs: a metadata-typed pair names metadata by its id (plain,
 *                not +1 as METADATA_NODE's), a void-typed one is null, any other a value -- a module-level one,
 *                function-local values being OLD_FN_NODE's -- which becomes a VALUE (new_unlisted_value_md);
 *   OLD_FN_NODE  one function-local value (LocalAsMetadata) as a VALUE node; anything else in it LLVM drops to an
 *                empty node, which it still numbers.
 */
static bool
read_md_old_node(struct reader *r, const struct air_bs_entry *e)
{
   if (e->num_ops % 2)
      return fail(r, "METADATA_OLD_%sNODE of %u operands", e->id == METADATA_OLD_FN_NODE ? "FN_" : "", e->num_ops);

   if (e->id == METADATA_OLD_FN_NODE) {
      const struct air_type *t = e->num_ops == 2 ? type_by_id(r, e->ops[0]) : NULL;
      if (e->num_ops == 2 && !t)
         return false;
      if (!t || t->kind == AIR_TYPE_METADATA || t->kind == AIR_TYPE_VOID) {
         struct air_md *md = new_md(r, AIR_MD_NODE);   /* (LLVM's dropRecord: an empty node, numbered) */
         return md != NULL;
      }
      if (e->ops[1] > UINT32_MAX)
         return fail(r, "METADATA_OLD_FN_NODE names value %" PRIu64, e->ops[1]);
      struct air_md *md = new_md(r, AIR_MD_VALUE);
      if (!md)
         return false;
      md->value_type = t;
      md->value_id = (unsigned)e->ops[1];
      return true;
   }

   unsigned n = e->num_ops / 2;
   struct air_md *md = new_md(r, AIR_MD_NODE);
   if (!md)
      return false;
   md->ops = lin_zalloc(r, sizeof(struct air_md *), MAX2(n, 1));
   md->pending = lin_zalloc(r, sizeof(unsigned), MAX2(n, 1));
   if (!md->ops || !md->pending) {
      md->pending = NULL;
      return fail(r, "no memory for a metadata node of %u operands", n);
   }
   md->num_ops = n;
   for (unsigned i = 0; i < n; i++) {
      const struct air_type *t = type_by_id(r, e->ops[2 * i]);
      uint64_t v = e->ops[2 * i + 1];
      if (!t)
         return false;
      if (t->kind == AIR_TYPE_METADATA) {
         if (v >= UINT32_MAX)
            return fail(r, "METADATA_OLD_NODE names !%" PRIu64, v);
         md->pending[i] = (unsigned)v + 1;   /* (read_metadata_block's id + 1, 0 for null) */
      } else if (t->kind != AIR_TYPE_VOID) {
         if (!(md->ops[i] = new_unlisted_value_md(r, t, v)))
            return false;
      }
   }
   return true;
}

static bool
read_md_strings(struct reader *r, const struct air_bs_entry *e)
{
   if (e->num_ops < 2 || !e->blob)
      return fail(r, "METADATA_STRINGS without counts or blob");
   unsigned count = e->ops[0];
   size_t lengths_size = e->ops[1];
   if (lengths_size > e->blob_size)
      return fail(r, "METADATA_STRINGS offsets past the blob");

   /* the lengths are a little bitstream of VBR6 values */
   struct air_bitstream lens = {
      .mem_ctx = r->m,
      .data = e->blob,
      .size_bits = lengths_size * 8,
   };
   const char *chars = (const char *)e->blob + lengths_size;
   size_t avail = e->blob_size - lengths_size;
   size_t off = 0;
   for (unsigned i = 0; i < count; i++) {
      uint64_t len = 0, shift = 0, chunk;
      do {
         if (lens.pos + 6 > lens.size_bits)
            return fail(r, "METADATA_STRINGS lengths run out");
         /* (a shift of 64 or more is undefined, and no string is 2^32 long) */
         if (shift > 30)
            return fail(r, "METADATA_STRINGS length wider than 32 bits");
         chunk = 0;
         for (unsigned b = 0; b < 6; b++, lens.pos++)
            chunk |= (uint64_t)((lens.data[lens.pos >> 3] >> (lens.pos & 7)) & 1) << b;
         len |= (chunk & 31) << shift;
         shift += 5;
      } while (chunk & 32);
      /* (off + len wraps for a length near 2^64; avail - off does not, off <= avail) */
      if (len > avail - off || len > UINT32_MAX)
         return fail(r, "METADATA_STRINGS string past the blob");
      struct air_md *md = new_md(r, AIR_MD_STRING);
      if (!md)
         return false;
      md->str = chars + off;
      md->len = len;
      off += len;
   }
   return true;
}

/* METADATA_KIND [id, name...]: the kind's name, in a table indexed by id */
static bool
set_md_kind(struct reader *r, const struct air_bs_entry *e)
{
   struct air_module *m = r->m;
   /* LLVM numbers the kinds from 0 up, some forty of them; an id of
    * 0xFFFFFFFF made id + 1 wrap to 0 and the table shrink before the write
    */
   if (e->ops[0] >= MAX_MD_KINDS)
      return fail(r, "metadata kind %" PRIu64, e->ops[0]);
   unsigned id = e->ops[0];
   if (id >= m->num_md_kinds) {
      const char **names = rerzalloc(m, m->md_kind_names, const char *, m->num_md_kinds, id + 1);
      if (!names)
         return fail(r, "no memory for metadata kind %u", id);
      m->md_kind_names = names;
      m->num_md_kinds = id + 1;
   }
   m->md_kind_names[id] = air_bs_ops_to_string(m, e->ops + 1, e->num_ops - 1);
   return true;
}

static bool
md_other_code(unsigned code)
{
   /* records that define one metadata node each and that the frontend does
    * not look into: locations and the DI* family
    */
   return code == METADATA_LOCATION || (code >= 12 && code <= 34) || code == 37 ||
          code == 40 || code == 41 || code == 44 || code == 45 || code == 47;
}

static bool
read_metadata_block(struct reader *r)
{
   unsigned first = r->num_md;

   for (;;) {
      struct air_bs_entry e = air_bs_next(&r->bs);
      if (e.kind == AIR_BS_END_BLOCK)
         break;
      if (e.kind == AIR_BS_ENTER_BLOCK) {
         air_bs_skip_block(&r->bs);
         continue;
      }
      if (e.kind != AIR_BS_RECORD)
         return check_bs(r) && fail(r, "metadata block ends early");

      struct air_md *md;
      switch (e.id) {
      case METADATA_STRINGS:
         if (!read_md_strings(r, &e))
            return false;
         break;
      case METADATA_STRING_OLD:
         if (!(md = new_md(r, AIR_MD_STRING)))
            return false;
         md->str = air_bs_ops_to_string(r->m, e.ops, e.num_ops);
         if (!md->str)
            return fail(r, "no memory for a metadata string");
         md->len = e.num_ops;
         break;
      case METADATA_VALUE:
         if (e.num_ops != 2)
            return fail(r, "METADATA_VALUE of %u operands", e.num_ops);
         if (!(md = new_md(r, AIR_MD_VALUE)))
            return false;
         md->value_type = type_by_id(r, e.ops[0]);
         md->value_id = e.ops[1];
         break;
      case METADATA_NODE:
      case METADATA_DISTINCT_NODE:
         if (!(md = new_md(r, AIR_MD_NODE)))
            return false;
         md->distinct = e.id == METADATA_DISTINCT_NODE;
         md->ops = lin_zalloc(r, sizeof(struct air_md *), MAX2(e.num_ops, 1));
         md->pending = lin_zalloc(r, sizeof(unsigned), MAX2(e.num_ops, 1));
         if (!md->ops || !md->pending) {
            md->pending = NULL;
            return fail(r, "no memory for a metadata node of %u operands", e.num_ops);
         }
         md->num_ops = e.num_ops;
         for (unsigned i = 0; i < e.num_ops; i++)
            md->pending[i] = e.ops[i]; /* id + 1, 0 for null */
         break;
      case METADATA_NAME:
         r->pending_md_name = air_bs_ops_to_string(r->m, e.ops, e.num_ops);
         break;
      case METADATA_NAMED_NODE: {
         if (!r->pending_md_name)
            return fail(r, "NAMED_NODE without a NAME");
         /* Named metadata is the module's: one in a function's block would
          * name nodes that are dropped when the function ends.
          */
         if (r->cur_fn)
            return fail(r, "named metadata %s inside a function", r->pending_md_name);
         struct air_module *m = r->m;
         struct air_named_md *named =
            reralloc(m, m->named_md, struct air_named_md, m->num_named_md + 1);
         if (!named)
            return fail(r, "no memory for named metadata");
         m->named_md = named;
         struct air_md **ops = rzalloc_array(m, struct air_md *, MAX2(e.num_ops, 1));
         if (!ops)
            return fail(r, "no memory for named metadata of %u operands", e.num_ops);
         /* Resolved here, against the nodes read so far: LLVM writes named
          * metadata after the nodes it names. A number kept to be resolved
          * later was used as a pointer when nothing came to resolve it.
          */
         for (unsigned i = 0; i < e.num_ops; i++) {
            if (e.ops[i] >= r->num_md)
               return fail(r, "named metadata %s names !%" PRIu64 " of %u", r->pending_md_name,
                           e.ops[i], r->num_md);
            ops[i] = r->md[e.ops[i]];
         }
         struct air_named_md *n = &m->named_md[m->num_named_md++];
         n->name = r->pending_md_name;
         r->pending_md_name = NULL;
         n->num_ops = e.num_ops;
         n->ops = ops;
         break;
      }
      case METADATA_KIND:
         if (e.num_ops < 1)
            return fail(r, "METADATA_KIND without an id");
         if (!set_md_kind(r, &e))
            return false;
         break;
      case METADATA_INDEX_OFFSET:
      case METADATA_INDEX:
      case METADATA_GLOBAL_DECL_ATTACHMENT:
         break; /* for lazy loading and global attachments; nothing AIR needs */
      case METADATA_OLD_NODE:
      case METADATA_OLD_FN_NODE:
         if (!read_md_old_node(r, &e))   /* (2026-12-22, issue #17) */
            return false;
         break;
      case METADATA_ARG_LIST:
         return fail(r, "unsupported metadata record %u", e.id);
      default:
         if (md_other_code(e.id)) {
            if (!(md = new_md(r, AIR_MD_OTHER)))
               return false;
            md->code = e.id;
            break;
         }
         return fail(r, "unknown metadata record %u", e.id);
      }
      if (r->m->error[0])
         return false;
   }

   /* nodes may name later nodes */
   for (unsigned i = first; i < r->num_md; i++) {
      struct air_md *md = r->md[i];
      if (md->kind != AIR_MD_NODE || !md->pending)
         continue;
      for (unsigned k = 0; k < md->num_ops; k++) {
         unsigned id = md->pending[k];
         if (id == 0)
            continue;
         if (id - 1 >= r->num_md)
            return fail(r, "metadata node names !%u of %u", id - 1, r->num_md);
         md->ops[k] = r->md[id - 1];
      }
      md->pending = NULL;
   }
   return true;
}

/* values named by metadata, once the values exist */
static bool
resolve_md_values(struct reader *r, unsigned first)
{
   for (unsigned i = first; i < r->num_md; i++) {
      struct air_md *md = r->md[i];
      if (md->kind == AIR_MD_VALUE && !md->value)
         if (!(md->value = value_by_id(r, md->value_id)))
            return false;
   }
   /* (2026-12-22, issue #17) and the value operands of old nodes, which have no id to be found by in md[] */
   for (unsigned i = 0; i < r->num_md_unlisted; i++) {
      struct air_md *md = r->md_unlisted[i];
      if (!md->value && !(md->value = value_by_id(r, md->value_id)))
         return false;
   }
   return true;
}

static bool
read_metadata_kind_block(struct reader *r)
{
   for (;;) {
      struct air_bs_entry e = air_bs_next(&r->bs);
      if (e.kind == AIR_BS_END_BLOCK)
         return true;
      if (e.kind != AIR_BS_RECORD)
         return check_bs(r) && fail(r, "metadata kind block ends early");
      if (e.id == METADATA_KIND && e.num_ops >= 1 && !set_md_kind(r, &e))
         return false;
   }
}

/* -- module records ----------------------------------------------------- */

/*
 * MODULE_CODE_VERSION 2 begins a global's and a function's records with where the name is in the string table.
 * Version 1 has no string table -- the names come in the module's own symbol table (read_module_vst) -- and the
 * record is the same without those two: Apple's compiler writes it so for old deployment targets (air64-apple-ios11:
 * Flutter's Impeller shaders, 2026-11-10). `b` is where the record proper begins.
 */
static unsigned
record_base(const struct air_module *m)
{
   return m->version >= 2 ? 2 : 0;
}

static bool
read_globalvar(struct reader *r, const struct air_bs_entry *e)
{
   struct air_module *m = r->m;
   const unsigned b = record_base(m);
   if (e->num_ops < b + 6)
      return fail(r, "GLOBALVAR too short");

   struct air_global *g = rzalloc(m, struct air_global);
   g->base.kind = AIR_VALUE_GLOBAL;
   if (b) {
      g->strtab_offset = e->ops[0];
      g->strtab_size = e->ops[1];
   }
   const struct air_type *t = type_by_id(r, e->ops[b]);
   if (!t)
      return false;
   uint64_t flags = e->ops[b + 1];
   g->is_const = flags & 1;
   if (flags & 2) {
      g->value_type = t;
      g->addrspace = flags >> 2;
   } else {
      if (t->kind != AIR_TYPE_POINTER || !t->elem)
         return fail(r, "GLOBALVAR of a non-pointer type");
      g->value_type = t->elem;
      g->addrspace = t->addrspace;
   }
   g->base.type = pointer_to(r, g->value_type, g->addrspace);
   g->init_id = e->ops[b + 2];
   g->linkage = e->ops[b + 3];
   if (!log2_align(r, e->ops[b + 4], &g->align))
      return false;
   if (e->ops[b + 5]) {
      if (e->ops[b + 5] - 1 >= m->num_section_names)
         return fail(r, "GLOBALVAR names section %" PRIu64, e->ops[b + 5] - 1);
      g->section = m->section_names[e->ops[b + 5] - 1];
   }
   if (e->num_ops > b + 8)
      g->unnamed_addr = e->ops[b + 8];
   if (e->num_ops > b + 9)
      g->externally_initialized = e->ops[b + 9];
   if (e->num_ops > b + 7 && e->ops[b + 7])
      return fail(r, "thread-local global");

   struct air_global **globals = reralloc(m, m->globals, struct air_global *, m->num_globals + 1);
   if (!globals)
      return fail(r, "no memory for %u globals", m->num_globals + 1);
   m->globals = globals;
   m->globals[m->num_globals++] = g;
   return push_value(r, &g->base);
}

static bool
read_function_record(struct reader *r, const struct air_bs_entry *e)
{
   struct air_module *m = r->m;
   const unsigned b = record_base(m);
   if (e->num_ops < b + 6)
      return fail(r, "FUNCTION too short");

   struct air_function *f = rzalloc(m, struct air_function);
   f->base.kind = AIR_VALUE_FUNCTION;
   if (b) {
      f->strtab_offset = e->ops[0];
      f->strtab_size = e->ops[1];
   }
   const struct air_type *t = type_by_id(r, e->ops[b]);
   if (!t)
      return false;
   if (t->kind == AIR_TYPE_POINTER && t->elem)
      t = t->elem;
   if (t->kind != AIR_TYPE_FUNCTION)
      return fail(r, "FUNCTION record of a non-function type");
   f->fn_type = t;
   unsigned as = e->num_ops > b + 16 ? e->ops[b + 16] : 0;
   f->base.type = pointer_to(r, t, as);
   f->cc = e->ops[b + 1];
   f->is_declaration = e->ops[b + 2];
   f->linkage = e->ops[b + 3];
   f->paramattr = e->ops[b + 4];
   if (!log2_align(r, e->ops[b + 5], &f->align))
      return false;
   if (e->num_ops > b + 6 && e->ops[b + 6]) {
      if (e->ops[b + 6] - 1 >= m->num_section_names)
         return fail(r, "FUNCTION names section %" PRIu64, e->ops[b + 6] - 1);
      f->section = m->section_names[e->ops[b + 6] - 1];
   }
   if (e->num_ops > b + 9)
      f->unnamed_addr = e->ops[b + 9];
   if (e->num_ops > b + 14 && e->ops[b + 14])
      return fail(r, "function with a personality");

   f->num_args = t->num_members;
   f->args = rzalloc_array(m, struct air_value, MAX2(f->num_args, 1));
   if (!f->args)
      return fail(r, "no memory for %u arguments", f->num_args);
   for (unsigned i = 0; i < f->num_args; i++) {
      f->args[i].kind = AIR_VALUE_ARGUMENT;
      f->args[i].type = t->members[i];
   }

   struct air_function **functions =
      reralloc(m, m->functions, struct air_function *, m->num_functions + 1);
   if (!functions)
      return fail(r, "no memory for %u functions", m->num_functions + 1);
   m->functions = functions;
   m->functions[m->num_functions++] = f;
   return push_value(r, &f->base);
}

/* -- function bodies ---------------------------------------------------- */

struct rec {
   const struct air_bs_entry *e;
   unsigned i;
   bool bad;
};

static uint64_t
take(struct rec *rc)
{
   if (rc->i >= rc->e->num_ops) {
      rc->bad = true;
      return 0;
   }
   return rc->e->ops[rc->i++];
}

static bool
more(const struct rec *rc)
{
   return rc->i < rc->e->num_ops;
}

/* a relative operand without a type (the type is known from context) */
static unsigned
take_value(struct reader *r, struct rec *rc)
{
   return (uint32_t)r->num_values - (uint32_t)take(rc);
}

/* a relative operand that carries its type when it is a forward reference */
static unsigned
take_value_type(struct reader *r, struct rec *rc)
{
   unsigned id = (uint32_t)r->num_values - (uint32_t)take(rc);
   if (id >= r->num_values) {
      /* A forward reference: a value of a later record of this function,
       * each of which takes a bit at least. A relative id of num_values + 1
       * made this 0xFFFFFFFF, its id + 1 a capacity of 0 and the write
       * below one 32 GB past the table.
       */
      unsigned ahead = id - r->num_values;
      if (ahead >= MAX_FORWARD || ahead >= air_bs_bits_left(&r->bs)) {
         fail(r, "operand %u, past the values its function has room for", id);
         rc->bad = true;
         return 0;
      }
      const struct air_type *t = type_by_id(r, take(rc));
      if (id >= r->cap_fwd) {
         uint64_t cap = MAX2((uint64_t)id + 1, MAX2(64, (uint64_t)r->cap_fwd * 2));
         __typeof__(r->fwd) fwd = cap <= UINT32_MAX ?
            rerzalloc(r->m, r->fwd, __typeof__(*r->fwd), r->cap_fwd, cap) : NULL;
         if (!fwd) {
            fail(r, "no memory for forward references to %u values", id + 1);
            rc->bad = true;
            return 0;
         }
         r->fwd = fwd;
         r->cap_fwd = cap;
      }
      r->fwd[id].type = t;
      r->fwd[id].fn = r->fn_serial;
   }
   return id;
}

static struct air_inst *
new_inst(struct reader *r, enum air_opcode op, const struct air_type *type, unsigned num_operands)
{
   struct air_inst *in = lin_zalloc(r, sizeof(struct air_inst), 1);
   if (in) {
      in->operands = lin_zalloc(r, sizeof(struct air_value *), MAX2(num_operands, 1));
      in->operand_ids = lin_zalloc(r, sizeof(unsigned), MAX2(num_operands, 1));
   }
   if (!in || !in->operands || !in->operand_ids) {
      fail(r, "no memory for an instruction of %u operands", num_operands);
      return NULL;
   }
   in->base.kind = AIR_VALUE_INSTRUCTION;
   in->base.type = type;
   in->op = op;
   in->num_operands = num_operands;
   return in;
}

static const struct air_type *
type_of_id(struct reader *r, unsigned id)
{
   if (id < r->num_values && r->values[id])
      return r->values[id]->type;
   if (id < r->cap_fwd && r->fwd[id].fn == r->fn_serial && r->fwd[id].type)
      return r->fwd[id].type;
   fail(r, "operand %u has no type (a forward reference whose record gave none)", id);
   return NULL;
}

static unsigned
decode_align(uint64_t v)
{
   unsigned log2 = v & 31;
   return log2 ? 1u << (log2 - 1) : 0;
}

static const struct air_type *
gep_result_type(struct reader *r, const struct air_type *src, const struct air_type *ptr_type,
                struct air_inst *in, unsigned first_index)
{
   /* the result is a pointer in the base's address space; its element type
    * (for printing typed pointers) is what the indices reach
    */
   /* index 0 steps over the pointer; the ones after it go into the type */
   const struct air_type *t = src;
   for (unsigned i = first_index + 2; i < in->num_operands && t; i++) {
      if (t->kind == AIR_TYPE_STRUCT) {
         unsigned id = in->operand_ids[i];
         uint64_t n;
         if (id >= r->num_values || !r->values[id] || !air_const_uint(r->values[id], &n) ||
             n >= t->num_members)
            return NULL;
         t = t->members[n];
      } else if (t->kind == AIR_TYPE_ARRAY || t->kind == AIR_TYPE_VECTOR) {
         t = t->elem;
      } else {
         return NULL;
      }
   }
   unsigned as = air_type_scalar(ptr_type)->addrspace;
   if (ptr_type->kind == AIR_TYPE_VECTOR)
      return NULL; /* vector GEPs: not in AIR */
   return pointer_to(r, t, as);
}

static bool
add_inst(struct reader *r, struct air_block **block, struct air_inst *in)
{
   struct air_block *b = *block;
   if (!b)
      return fail(r, "instruction after the last block");
   if (b->num_insts == b->cap_insts) {
      unsigned cap = b->cap_insts < UINT32_MAX / 2 ? MAX2(16, b->cap_insts * 2) : 0;
      struct air_inst **insts = cap ? reralloc(r->m, b->insts, struct air_inst *, cap) : NULL;
      if (!insts)
         return fail(r, "no memory for %u instructions", b->num_insts + 1);
      b->insts = insts;
      b->cap_insts = cap;
   }
   if (r->num_fn_insts == r->cap_fn_insts) {
      unsigned cap = r->cap_fn_insts < UINT32_MAX / 2 ? MAX2(64, r->cap_fn_insts * 2) : 0;
      struct air_inst **insts = cap ? reralloc(r->m, r->fn_insts, struct air_inst *, cap) : NULL;
      if (!insts)
         return fail(r, "no memory for %u instructions", r->num_fn_insts + 1);
      r->fn_insts = insts;
      r->cap_fn_insts = cap;
   }
   b->insts[b->num_insts++] = in;
   in->parent = b;
   r->fn_insts[r->num_fn_insts++] = in;

   if (in->base.type && in->base.type->kind != AIR_TYPE_VOID && !push_value(r, &in->base))
      return false;

   /* terminators move on to the next block */
   if (in->op == AIR_OP_RET || in->op == AIR_OP_BR || in->op == AIR_OP_SWITCH ||
       in->op == AIR_OP_UNREACHABLE) {
      struct air_function *f = r->cur_fn;
      unsigned next = b->index + 1;
      *block = next < f->num_blocks ? &f->blocks[next] : NULL;
   }
   return true;
}

static bool
read_instruction(struct reader *r, const struct air_bs_entry *e, struct air_block **block)
{
   struct air_module *m = r->m;
   struct rec rc = { .e = e };
   struct air_inst *in = NULL;
   unsigned a, b, c;

   switch (e->id) {
   case FUNC_CODE_INST_BINOP: {
      a = take_value_type(r, &rc);
      b = take_value(r, &rc);
      unsigned opc = take(&rc);
      const struct air_type *t = type_of_id(r, a);
      if (!t)
         return false;
      in = new_inst(r, AIR_OP_BINOP, t, 2);
      if (!in)
         return false;
      in->operand_ids[0] = a;
      in->operand_ids[1] = b;
      in->sub = opc;
      if (more(&rc))
         in->flags = take(&rc);
      break;
   }
   case FUNC_CODE_INST_UNOP: {
      a = take_value_type(r, &rc);
      unsigned opc = take(&rc);
      const struct air_type *t = type_of_id(r, a);
      if (!t)
         return false;
      in = new_inst(r, AIR_OP_UNOP, t, 1);
      if (!in)
         return false;
      in->operand_ids[0] = a;
      in->sub = opc;
      if (more(&rc))
         in->flags = take(&rc);
      break;
   }
   case FUNC_CODE_INST_CAST: {
      a = take_value_type(r, &rc);
      const struct air_type *t = type_by_id(r, take(&rc));
      unsigned opc = take(&rc);
      if (!t)
         return false;
      in = new_inst(r, AIR_OP_CAST, t, 1);
      if (!in)
         return false;
      in->operand_ids[0] = a;
      in->sub = opc;
      if (more(&rc))
         in->flags = take(&rc);
      break;
   }
   case FUNC_CODE_INST_GEP:
   case FUNC_CODE_INST_GEP_OLD:
   case FUNC_CODE_INST_INBOUNDS_GEP_OLD: {
      /* (2026-12-22, issue #17) the _OLDs, LLVM's before 3.7: no flags, inbounds in the code, and no source element
       * type -- the base pointer's pointee (LLVM's reader: getContainedTypeID of the base), pointers being typed */
      const bool old = e->id != FUNC_CODE_INST_GEP;
      bool inbounds = old ? e->id == FUNC_CODE_INST_INBOUNDS_GEP_OLD : take(&rc) & 1;
      const struct air_type *src = old ? NULL : type_by_id(r, take(&rc));
      unsigned ids[64], n = 0;
      while (more(&rc) && n < ARRAY_SIZE(ids))
         ids[n++] = take_value_type(r, &rc);
      if ((!old && !src) || n == 0 || more(&rc))
         return fail(r, "GEP of %u operands", n);
      const struct air_type *pt = type_of_id(r, ids[0]);
      if (!pt)
         return false;
      if (old && !(src = pt->kind == AIR_TYPE_POINTER ? pt->elem : NULL))
         return fail(r, "an old GEP whose base is no typed pointer");
      in = new_inst(r, AIR_OP_GEP, NULL, n);
      if (!in)
         return false;
      memcpy(in->operand_ids, ids, n * sizeof(unsigned));
      in->inbounds = inbounds;
      in->aux_type = src;
      in->base.type = gep_result_type(r, src, pt, in, 0);
      if (!in->base.type)
         return fail(r, "GEP whose result type cannot be worked out");
      break;
   }
   case FUNC_CODE_INST_SELECT:
   case FUNC_CODE_INST_VSELECT: {
      a = take_value_type(r, &rc);
      b = take_value(r, &rc);
      c = e->id == FUNC_CODE_INST_VSELECT ? take_value_type(r, &rc) : take_value(r, &rc);
      const struct air_type *t = type_of_id(r, a);
      if (!t)
         return false;
      in = new_inst(r, AIR_OP_SELECT, t, 3);
      if (!in)
         return false;
      in->operand_ids[0] = c; /* condition first, like LLVM's operand order */
      in->operand_ids[1] = a;
      in->operand_ids[2] = b;
      if (more(&rc))
         in->flags = take(&rc);
      break;
   }
   case FUNC_CODE_INST_EXTRACTELT: {
      a = take_value_type(r, &rc);
      b = take_value_type(r, &rc);
      const struct air_type *t = type_of_id(r, a);
      if (!t)
         return false;
      if (t->kind != AIR_TYPE_VECTOR)
         return fail(r, "extractelement of a non-vector");
      in = new_inst(r, AIR_OP_EXTRACTELT, t->elem, 2);
      if (!in)
         return false;
      in->operand_ids[0] = a;
      in->operand_ids[1] = b;
      break;
   }
   case FUNC_CODE_INST_INSERTELT: {
      a = take_value_type(r, &rc);
      b = take_value(r, &rc);
      c = take_value_type(r, &rc);
      const struct air_type *t = type_of_id(r, a);
      if (!t)
         return false;
      in = new_inst(r, AIR_OP_INSERTELT, t, 3);
      if (!in)
         return false;
      in->operand_ids[0] = a;
      in->operand_ids[1] = b;
      in->operand_ids[2] = c;
      break;
   }
   case FUNC_CODE_INST_SHUFFLEVEC: {
      a = take_value_type(r, &rc);
      b = take_value(r, &rc);
      c = take_value_type(r, &rc);
      const struct air_type *t = type_of_id(r, a);
      const struct air_type *mt = type_of_id(r, c);
      if (!t || !mt)
         return false;
      if (t->kind != AIR_TYPE_VECTOR || mt->kind != AIR_TYPE_VECTOR)
         return fail(r, "shufflevector of non-vectors");
      /* the result has the mask's length and the inputs' element */
      const struct air_type *rt = NULL;
      for (unsigned i = 0; i < m->num_types; i++) {
         const struct air_type *x = &m->types[i];
         if (x->kind == AIR_TYPE_VECTOR && x->elem == t->elem && x->count == mt->count) {
            rt = x;
            break;
         }
      }
      if (!rt)
         return fail(r, "shufflevector result type not in the type table");
      in = new_inst(r, AIR_OP_SHUFFLEVEC, rt, 3);
      if (!in)
         return false;
      in->operand_ids[0] = a;
      in->operand_ids[1] = b;
      in->operand_ids[2] = c;
      break;
   }
   case FUNC_CODE_INST_CMP:
   case FUNC_CODE_INST_CMP2: {
      a = take_value_type(r, &rc);
      b = take_value(r, &rc);
      unsigned pred = take(&rc);
      const struct air_type *t = type_of_id(r, a);
      if (!t)
         return false;
      /* i1, or a vector of i1 as long as the operands */
      const struct air_type *rt = NULL;
      for (unsigned i = 0; i < m->num_types; i++) {
         const struct air_type *x = &m->types[i];
         if (t->kind == AIR_TYPE_VECTOR) {
            if (x->kind == AIR_TYPE_VECTOR && x->count == t->count && x->elem->kind == AIR_TYPE_INT &&
                x->elem->bits == 1) {
               rt = x;
               break;
            }
         } else if (x->kind == AIR_TYPE_INT && x->bits == 1) {
            rt = x;
            break;
         }
      }
      if (!rt)
         return fail(r, "compare result type not in the type table");
      in = new_inst(r, AIR_OP_CMP, rt, 2);
      if (!in)
         return false;
      in->operand_ids[0] = a;
      in->operand_ids[1] = b;
      in->sub = pred;
      if (more(&rc))
         in->flags = take(&rc);
      break;
   }
   case FUNC_CODE_INST_RET:
      if (e->num_ops == 0) {
         in = new_inst(r, AIR_OP_RET, NULL, 0);
         if (!in)
            return false;
      } else {
         a = take_value_type(r, &rc);
         in = new_inst(r, AIR_OP_RET, NULL, 1);
         if (!in)
            return false;
         in->operand_ids[0] = a;
      }
      break;
   case FUNC_CODE_INST_BR:
      if (e->num_ops == 1) {
         in = new_inst(r, AIR_OP_BR, NULL, 0);
         if (!in)
            return false;
         in->num_targets = 1;
         in->target_ids = ralloc_array(m, unsigned, 1);
         if (!in->target_ids)
            return fail(r, "no memory for a branch");
         in->target_ids[0] = take(&rc);
      } else if (e->num_ops == 3) {
         in = new_inst(r, AIR_OP_BR, NULL, 1);
         if (!in)
            return false;
         in->num_targets = 2;
         in->target_ids = ralloc_array(m, unsigned, 2);
         if (!in->target_ids)
            return fail(r, "no memory for a branch");
         in->target_ids[0] = take(&rc);
         in->target_ids[1] = take(&rc);
         in->operand_ids[0] = take_value(r, &rc);
      } else {
         return fail(r, "br of %u operands", e->num_ops);
      }
      break;
   case FUNC_CODE_INST_SWITCH: {
      /* [ type of the condition, condition, default block,
       *   (case constant, block)* ]
       *
       * The condition is a RELATIVE value number and each case constant is an
       * ABSOLUTE one, because that is what the writer does -- pushValue for
       * the condition, getValueID for each case value. Reading them the same
       * way gives the wrong constant for every case in any function that has
       * more than a handful of values, which is every function here.
       *
       * The blocks are block numbers, as br's are, not value numbers.
       */
      if (e->num_ops < 3 || (e->num_ops - 3) % 2)
         return fail(r, "a switch of %u operands", e->num_ops);
      unsigned ty = take(&rc);
      /* LLVM 3.0 wrote switches over ranges, with the case count and a bit
       * width packed into the first operand under this magic instead of a type
       * id. Nothing Apple's compiler emits uses it, and reading it as a type
       * would silently take the wrong path, so it is named and refused.
       */
      if ((ty >> 16) == 0x4B5)
         return fail(r, "a switch in LLVM 3.0's range form (SWITCH_INST_MAGIC)");
      unsigned cond = take_value(r, &rc);
      unsigned deflt = take(&rc);
      unsigned n = (e->num_ops - 3) / 2;
      in = new_inst(r, AIR_OP_SWITCH, NULL, 1 + n);
      if (!in)
         return false;
      in->num_targets = 1 + n;
      in->target_ids = ralloc_array(m, unsigned, 1 + n);
      if (!in->target_ids)
         return fail(r, "no memory for a switch of %u cases", n);
      /* target 0 and operand 0 are the default edge and the condition; the
       * cases follow, so case k is operand k+1 and target k+1
       */
      in->target_ids[0] = deflt;
      in->operand_ids[0] = cond;
      for (unsigned k = 0; k < n; k++) {
         in->operand_ids[1 + k] = take(&rc);
         in->target_ids[1 + k] = take(&rc);
      }
      break;
   }
   case FUNC_CODE_INST_UNREACHABLE:
      in = new_inst(r, AIR_OP_UNREACHABLE, NULL, 0);
      if (!in)
         return false;
      break;
   case FUNC_CODE_INST_PHI: {
      /* (the type first: without it, num_ops - 1 below wraps) */
      if (e->num_ops < 1)
         return fail(r, "phi without a type");
      const struct air_type *t = type_by_id(r, take(&rc));
      if (!t)
         return false;
      unsigned n = (e->num_ops - 1) / 2;
      in = new_inst(r, AIR_OP_PHI, t, n);
      if (!in)
         return false;
      in->num_targets = n;
      in->target_ids = ralloc_array(m, unsigned, MAX2(n, 1));
      if (!in->target_ids)
         return fail(r, "no memory for a phi of %u incoming values", n);
      for (unsigned i = 0; i < n; i++) {
         int64_t rel = decode_signed(take(&rc));
         in->operand_ids[i] = (uint32_t)((int64_t)r->num_values - rel);
         in->target_ids[i] = take(&rc);
      }
      if (more(&rc))
         in->flags = take(&rc);
      break;
   }
   case FUNC_CODE_INST_ALLOCA: {
      uint64_t ty = take(&rc), opty = take(&rc), size = take(&rc), align = take(&rc);
      (void)opty;
      const struct air_type *t = type_by_id(r, ty);
      if (!t)
         return false;
      bool explicit_type = align & (1u << 6);
      const struct air_type *allocated = explicit_type ? t : t->elem;
      if (!allocated)
         return fail(r, "alloca without an allocated type");
      unsigned as = more(&rc) ? take(&rc) : 0;
      in = new_inst(r, AIR_OP_ALLOCA, pointer_to(r, allocated, as), 1);
      if (!in)
         return false;
      in->aux_type = allocated;
      in->operand_ids[0] = size; /* absolute, unlike other operands */
      if (!log2_align(r, (align & 31) | ((align >> 8) << 5), &in->align))
         return false;
      break;
   }
   case FUNC_CODE_INST_LOAD: {
      a = take_value_type(r, &rc);
      const struct air_type *t;
      if (rc.e->num_ops - rc.i == 3) {
         t = type_by_id(r, take(&rc));
      } else {
         const struct air_type *pt = type_of_id(r, a);
         t = pt ? pt->elem : NULL;
      }
      if (!t)
         return fail(r, "load of unknown type");
      in = new_inst(r, AIR_OP_LOAD, t, 1);
      if (!in)
         return false;
      in->operand_ids[0] = a;
      in->align = decode_align(take(&rc));
      in->is_volatile = take(&rc);
      break;
   }
   case FUNC_CODE_INST_STORE:
   case FUNC_CODE_INST_STORE_OLD: {
      a = take_value_type(r, &rc); /* the pointer */
      /* the value; (2026-12-22, issue #17) STORE_OLD, LLVM's before 3.7, gives it no type even when it is a forward
       * reference (it is the pointer's pointee) */
      b = e->id == FUNC_CODE_INST_STORE ? take_value_type(r, &rc) : take_value(r, &rc);
      in = new_inst(r, AIR_OP_STORE, NULL, 2);
      if (!in)
         return false;
      in->operand_ids[0] = b; /* value first, as LLVM orders them */
      in->operand_ids[1] = a;
      in->align = decode_align(take(&rc));
      in->is_volatile = take(&rc);
      break;
   }
   case FUNC_CODE_INST_EXTRACTVAL: {
      a = take_value_type(r, &rc);
      const struct air_type *t = type_of_id(r, a);
      if (!t)
         return false;
      unsigned n = e->num_ops - rc.i;
      uint32_t *idx = ralloc_array(m, uint32_t, MAX2(n, 1));
      if (!idx)
         return fail(r, "no memory for %u indices", n);
      for (unsigned i = 0; i < n; i++) {
         idx[i] = take(&rc);
         if (t->kind == AIR_TYPE_STRUCT && idx[i] < t->num_members)
            t = t->members[idx[i]];
         else if (t->kind == AIR_TYPE_ARRAY && idx[i] < t->count)
            t = t->elem;
         else
            return fail(r, "extractvalue index out of the aggregate");
      }
      in = new_inst(r, AIR_OP_EXTRACTVAL, t, 1);
      if (!in)
         return false;
      in->operand_ids[0] = a;
      in->num_indices = n;
      in->indices = idx;
      break;
   }
   case FUNC_CODE_INST_INSERTVAL: {
      a = take_value_type(r, &rc);
      b = take_value_type(r, &rc);
      const struct air_type *t = type_of_id(r, a);
      if (!t)
         return false;
      unsigned n = e->num_ops - rc.i;
      in = new_inst(r, AIR_OP_INSERTVAL, t, 2);
      if (!in)
         return false;
      in->operand_ids[0] = a;
      in->operand_ids[1] = b;
      in->num_indices = n;
      in->indices = ralloc_array(m, uint32_t, MAX2(n, 1));
      if (!in->indices)
         return fail(r, "no memory for %u indices", n);
      for (unsigned i = 0; i < n; i++)
         in->indices[i] = take(&rc);
      break;
   }
   case FUNC_CODE_INST_CALL: {
      take(&rc); /* paramattrs: an index into PARAMATTR, nothing the translation uses */
      uint64_t cc = take(&rc);
      unsigned fmf = 0;
      if (cc & (1u << CALL_FMF_BIT))
         fmf = take(&rc);
      const struct air_type *fty = NULL;
      if (cc & (1u << CALL_EXPLICIT_TYPE_BIT))
         fty = type_by_id(r, take(&rc));
      unsigned callee = take_value_type(r, &rc);
      if (!fty) {
         const struct air_type *pt = type_of_id(r, callee);
         fty = pt ? pt->elem : NULL;
      }
      if (!fty || fty->kind != AIR_TYPE_FUNCTION)
         return fail(r, "call without a function type");
      unsigned n = fty->num_members;
      unsigned ids[64];
      if (n >= ARRAY_SIZE(ids))
         return fail(r, "call of %u arguments", n);
      for (unsigned i = 0; i < n; i++) {
         if (fty->members[i]->kind == AIR_TYPE_LABEL)
            return fail(r, "call with a label argument");
         ids[i] = take_value(r, &rc);
      }
      unsigned extra = 0;
      if (fty->vararg) {
         while (more(&rc) && n + extra < ARRAY_SIZE(ids)) {
            ids[n + extra] = take_value_type(r, &rc);
            extra++;
         }
      }
      if (rc.bad || more(&rc))
         return fail(r, "call record does not match its function type");
      in = new_inst(r, AIR_OP_CALL, fty->elem, 1 + n + extra);
      if (!in)
         return false;
      in->operand_ids[0] = callee;
      memcpy(in->operand_ids + 1, ids, (n + extra) * sizeof(unsigned));
      in->aux_type = fty;
      in->tail = cc & (1u << CALL_TAIL_BIT);
      in->flags = fmf;
      in->cc = (cc >> CALL_CCONV_SHIFT) & 0x3ff;
      break;
   }
   case FUNC_CODE_INST_FREEZE: {
      a = take_value_type(r, &rc);
      const struct air_type *t = type_of_id(r, a);
      if (!t)
         return false;
      in = new_inst(r, AIR_OP_FREEZE, t, 1);
      if (!in)
         return false;
      in->operand_ids[0] = a;
      break;
   }
   case FUNC_CODE_DEBUG_LOC:
   case FUNC_CODE_DEBUG_LOC_AGAIN:
      return true; /* not instructions */
   case FUNC_CODE_DECLAREBLOCKS:
      return fail(r, "DECLAREBLOCKS twice");
   case FUNC_CODE_OPERAND_BUNDLE:
      return fail(r, "operand bundles");
   default:
      return fail(r, "unsupported instruction record %u", e->id);
   }

   if (rc.bad)
      return fail(r, "instruction record %u too short", e->id);
   r->cur_inst_id++;
   return add_inst(r, block, in);
}

static bool
read_attachments(struct reader *r)
{
   for (;;) {
      struct air_bs_entry e = air_bs_next(&r->bs);
      if (e.kind == AIR_BS_END_BLOCK)
         return true;
      if (e.kind != AIR_BS_RECORD)
         return check_bs(r) && fail(r, "attachment block ends early");
      if (e.id != METADATA_ATTACHMENT)
         continue;
      if (e.num_ops % 2 == 0)
         continue; /* attachments of the function itself */
      unsigned inst = e.ops[0];
      if (inst >= r->num_fn_insts)
         return fail(r, "attachment to instruction %u of %u", inst, r->num_fn_insts);
      struct air_inst *in = r->fn_insts[inst];
      unsigned n = (e.num_ops - 1) / 2;
      in->attachments = ralloc_array(r->m, __typeof__(*in->attachments), MAX2(n, 1));
      if (!in->attachments)
         return fail(r, "no memory for %u attachments", n);
      in->num_attachments = n;
      for (unsigned i = 0; i < n; i++) {
         unsigned id = e.ops[2 + 2 * i];
         if (id >= r->num_md)
            return fail(r, "attachment of !%u of %u", id, r->num_md);
         in->attachments[i].kind = e.ops[1 + 2 * i];
         in->attachments[i].md = r->md[id];
      }
   }
}

static bool
read_function_vst(struct reader *r, unsigned first_local)
{
   struct air_function *f = r->cur_fn;
   for (;;) {
      struct air_bs_entry e = air_bs_next(&r->bs);
      if (e.kind == AIR_BS_END_BLOCK)
         return true;
      if (e.kind != AIR_BS_RECORD)
         return check_bs(r) && fail(r, "symbol table ends early");
      if (e.num_ops < 1)
         continue;
      const char *name = air_bs_ops_to_string(r->m, e.ops + 1, e.num_ops - 1);
      if (e.id == VST_CODE_ENTRY) {
         if (e.ops[0] < first_local)
            continue;
         struct air_value *v = value_by_id(r, e.ops[0]);
         if (!v)
            return false;
         v->name = name;
      } else if (e.id == VST_CODE_BBENTRY) {
         if (e.ops[0] >= f->num_blocks)
            return fail(r, "name for block %" PRIu64, e.ops[0]);
         f->blocks[e.ops[0]].name = name;
      }
   }
}

static struct air_function *
next_body(struct reader *r)
{
   struct air_module *m = r->m;
   unsigned seen = 0;
   for (unsigned i = 0; i < m->num_functions; i++) {
      if (m->functions[i]->is_declaration)
         continue;
      if (seen++ == r->num_bodies_read) {
         r->num_bodies_read++;
         return m->functions[i];
      }
   }
   return NULL;
}

static bool
read_function_block(struct reader *r)
{
   struct air_function *f = next_body(r);
   if (!f)
      return fail(r, "a function body for no function");

   unsigned module_values = r->num_values;
   unsigned module_md = r->num_md;
   r->cur_fn = f;
   r->cur_inst_id = 0;
   r->num_fn_insts = 0;
   /* (the forward types of earlier functions are no longer this one's) */
   r->fn_serial++;

   for (unsigned i = 0; i < f->num_args; i++)
      if (!push_value(r, &f->args[i]))
         return false;
   unsigned first_local = module_values;

   struct air_block *block = NULL;
   for (;;) {
      struct air_bs_entry e = air_bs_next(&r->bs);
      if (e.kind == AIR_BS_END_BLOCK)
         break;
      if (e.kind == AIR_BS_ENTER_BLOCK) {
         bool ok;
         switch (e.id) {
         case CONSTANTS_BLOCK_ID:
            air_bs_enter(&r->bs, e.id);
            ok = read_constants_block(r);
            break;
         case METADATA_BLOCK_ID:
            air_bs_enter(&r->bs, e.id);
            ok = read_metadata_block(r);
            break;
         case METADATA_ATTACHMENT_ID:
            air_bs_enter(&r->bs, e.id);
            ok = read_attachments(r);
            break;
         case VALUE_SYMTAB_BLOCK_ID:
            air_bs_enter(&r->bs, e.id);
            ok = read_function_vst(r, first_local);
            break;
         default:
            ok = air_bs_skip_block(&r->bs); /* USELIST and the like */
            break;
         }
         if (!ok)
            return false;
         continue;
      }
      if (e.kind != AIR_BS_RECORD)
         return check_bs(r) && fail(r, "function block ends early");

      if (e.id == FUNC_CODE_DECLAREBLOCKS) {
         if (e.num_ops < 1 || f->blocks)
            return fail(r, "bad DECLAREBLOCKS");
         /* every block holds an instruction, a record of a bit at least */
         if (e.ops[0] > MAX_BLOCKS || e.ops[0] > air_bs_bits_left(&r->bs))
            return fail(r, "DECLAREBLOCKS of %" PRIu64 " blocks", e.ops[0]);
         f->blocks = rzalloc_array(r->m, struct air_block, MAX2(e.ops[0], 1));
         if (!f->blocks)
            return fail(r, "no memory for %" PRIu64 " blocks", e.ops[0]);
         f->num_blocks = e.ops[0];
         for (unsigned i = 0; i < f->num_blocks; i++)
            f->blocks[i].index = i;
         block = f->num_blocks ? &f->blocks[0] : NULL;
         continue;
      }
      if (!read_instruction(r, &e, &block))
         return false;
   }

   /* operands, now that every value of the function exists */
   for (unsigned i = 0; i < r->num_fn_insts; i++) {
      struct air_inst *in = r->fn_insts[i];
      for (unsigned k = 0; k < in->num_operands; k++) {
         if (in->op == AIR_OP_CALL && k > 0 && k - 1 < in->aux_type->num_members &&
             in->aux_type->members[k - 1]->kind == AIR_TYPE_METADATA) {
            /* a metadata argument: the id is a metadata id */
            unsigned id = in->operand_ids[k];
            if (id >= r->num_md)
               return fail(r, "metadata argument !%u", id);
            struct air_value *v = lin_zalloc(r, sizeof(struct air_value), 1);
            if (!v)
               return fail(r, "no memory for a metadata argument");
            v->kind = AIR_VALUE_METADATA;
            v->type = in->aux_type->members[k - 1];
            v->id = id;
            in->operands[k] = v;
            continue;
         }
         if (!(in->operands[k] = value_by_id(r, in->operand_ids[k])))
            return fail(r, "instruction %u of %s: operand %u (value %u) undefined", i,
                        f->base.name ? f->base.name : "?", k, in->operand_ids[k]);
      }
      if (in->num_targets) {
         in->targets = ralloc_array(r->m, struct air_block *, in->num_targets);
         if (!in->targets)
            return fail(r, "no memory for %u branch targets", in->num_targets);
         for (unsigned k = 0; k < in->num_targets; k++) {
            if (in->target_ids[k] >= f->num_blocks)
               return fail(r, "branch to block %u of %u", in->target_ids[k], f->num_blocks);
            in->targets[k] = &f->blocks[in->target_ids[k]];
         }
      }
      in->operand_ids = NULL;
      in->target_ids = NULL;
   }
   for (unsigned i = 0; i < f->num_blocks; i++) {
      if (f->blocks[i].num_insts == 0)
         return fail(r, "block %u of a function is empty", i);
   }
   if (!resolve_md_values(r, module_md))
      return false;

   f->num_values = r->num_values - module_values;
   /* the function's values and metadata are its own: the next one starts over */
   r->num_values = module_values;
   r->num_md = module_md;
   r->cur_fn = NULL;
   return true;
}

/* -- the module block --------------------------------------------------- */

/*
 * Version 1's names of globals and functions (record_base): ENTRY [value id, name...] for a global or a declaration,
 * FNENTRY [value id, body offset, name...] for a function with a body -- whose offset this reader does not need, the
 * bodies coming in order. In version 2 the same block holds only FNENTRY [id, offset], and is skipped.
 */
static bool
read_module_vst(struct reader *r)
{
   for (;;) {
      struct air_bs_entry e = air_bs_next(&r->bs);
      if (e.kind == AIR_BS_END_BLOCK)
         return true;
      if (e.kind == AIR_BS_ENTER_BLOCK) {
         if (!air_bs_skip_block(&r->bs))
            return check_bs(r) && fail(r, "a block in the module's symbol table");
         continue;
      }
      if (e.kind != AIR_BS_RECORD)
         return check_bs(r) && fail(r, "the module's symbol table ends early");
      unsigned skip = e.id == VST_CODE_ENTRY ? 1 : e.id == VST_CODE_FNENTRY ? 2 : 0;
      if (!skip || e.num_ops < skip)
         continue;
      struct air_value *v = value_by_id(r, e.ops[0]);
      if (!v)
         return false;
      v->name = air_bs_ops_to_string(r->m, e.ops + skip, e.num_ops - skip);
   }
}

static bool
read_module_block(struct reader *r)
{
   struct air_module *m = r->m;
   bool module_md_resolved = false;

   for (;;) {
      struct air_bs_entry e = air_bs_next(&r->bs);
      if (e.kind == AIR_BS_END_BLOCK)
         break;

      if (e.kind == AIR_BS_ENTER_BLOCK) {
         bool ok = true;
         switch (e.id) {
         case TYPE_BLOCK_ID_NEW:
            /* a second table would redefine types that values already have */
            if (m->types)
               return fail(r, "two type tables");
            air_bs_enter(&r->bs, e.id);
            ok = read_type_block(r);
            break;
         case CONSTANTS_BLOCK_ID:
            air_bs_enter(&r->bs, e.id);
            ok = read_constants_block(r);
            break;
         case METADATA_BLOCK_ID:
            air_bs_enter(&r->bs, e.id);
            ok = read_metadata_block(r);
            break;
         case METADATA_KIND_BLOCK_ID:
            air_bs_enter(&r->bs, e.id);
            ok = read_metadata_kind_block(r);
            break;
         case FUNCTION_BLOCK_ID:
            if (!module_md_resolved) {
               /* module-level values are complete once bodies begin */
               m->num_module_values = r->num_values;
               ok = resolve_md_values(r, 0);
               m->num_md = r->num_md;
               module_md_resolved = true;
            }
            air_bs_enter(&r->bs, e.id);
            ok = ok && read_function_block(r);
            break;
         case VALUE_SYMTAB_BLOCK_ID:
            if (record_base(m)) {
               ok = air_bs_skip_block(&r->bs);
               break;
            }
            air_bs_enter(&r->bs, e.id);
            ok = read_module_vst(r);
            break;
         default:
            /* attributes, symbol table, operand bundle tags, sync scopes,
             * use lists: nothing the translation depends on
             */
            ok = air_bs_skip_block(&r->bs);
            break;
         }
         if (!ok)
            return false;
         continue;
      }
      if (e.kind != AIR_BS_RECORD)
         return check_bs(r) && fail(r, "module block ends early");

      switch (e.id) {
      case MODULE_CODE_VERSION:
         m->version = e.num_ops ? e.ops[0] : 0;
         break;
      case MODULE_CODE_TRIPLE:
         m->triple = air_bs_ops_to_string(m, e.ops, e.num_ops);
         break;
      case MODULE_CODE_DATALAYOUT:
         m->datalayout = air_bs_ops_to_string(m, e.ops, e.num_ops);
         break;
      case MODULE_CODE_SOURCE_FILENAME:
         m->source_filename = air_bs_ops_to_string(m, e.ops, e.num_ops);
         break;
      case MODULE_CODE_SECTIONNAME: {
         const char **names = reralloc(m, m->section_names, const char *, m->num_section_names + 1);
         if (!names)
            return fail(r, "no memory for %u section names", m->num_section_names + 1);
         m->section_names = names;
         m->section_names[m->num_section_names++] = air_bs_ops_to_string(m, e.ops, e.num_ops);
         break;
      }
      case MODULE_CODE_GLOBALVAR:
         if (!read_globalvar(r, &e))
            return false;
         break;
      case MODULE_CODE_FUNCTION:
         if (!read_function_record(r, &e))
            return false;
         break;
      case MODULE_CODE_VSTOFFSET:
      case MODULE_CODE_HASH:
      case MODULE_CODE_GCNAME:
         break;
      default:
         return fail(r, "unsupported module record %u", e.id);
      }
   }

   if (!module_md_resolved) {
      m->num_module_values = r->num_values;
      if (!resolve_md_values(r, 0))
         return false;
      m->num_md = r->num_md;
   }
   /* (the arrays may have moved while function bodies grew them) */
   m->module_values = r->values;
   m->md = r->md;

   /* global initializers name module-level constants */
   for (unsigned i = 0; i < m->num_globals; i++) {
      struct air_global *g = m->globals[i];
      if (g->init_id && !(g->init = value_by_id(r, g->init_id - 1)))
         return false;
   }
   if (r->num_bodies_read != 0) {
      unsigned bodies = 0;
      for (unsigned i = 0; i < m->num_functions; i++)
         bodies += !m->functions[i]->is_declaration;
      if (bodies != r->num_bodies_read)
         return fail(r, "%u function bodies for %u definitions", r->num_bodies_read, bodies);
   }
   return true;
}

static bool
read_strtab_block(struct reader *r)
{
   for (;;) {
      struct air_bs_entry e = air_bs_next(&r->bs);
      if (e.kind == AIR_BS_END_BLOCK)
         return true;
      if (e.kind != AIR_BS_RECORD)
         return check_bs(r) && fail(r, "string table ends early");
      if (e.id == 1 && e.blob) {
         r->strtab = e.blob;
         r->strtab_size = e.blob_size;
      }
   }
}

static bool
read_identification_block(struct reader *r)
{
   for (;;) {
      struct air_bs_entry e = air_bs_next(&r->bs);
      if (e.kind == AIR_BS_END_BLOCK)
         return true;
      if (e.kind != AIR_BS_RECORD)
         return check_bs(r) && fail(r, "identification block ends early");
      if (e.id == 1)
         r->m->identification = air_bs_ops_to_string(r->m, e.ops, e.num_ops);
   }
}

static const char *
strtab_name(struct reader *r, uint64_t off, uint64_t size)
{
   /* (off + size wraps for an offset and size of 2^63 each) */
   if (!r->strtab || off > r->strtab_size || size > r->strtab_size - off) {
      fail(r, "name at %" PRIu64 "+%" PRIu64 " outside the string table", off, size);
      return NULL;
   }
   return ralloc_strndup(r->m, (const char *)r->strtab + off, size);
}

struct air_module *
air_module_read(void *mem_ctx, const void *data, size_t size, const char **error)
{
   struct air_module *m = rzalloc(mem_ctx, struct air_module);
   struct reader r = { .m = m, .lin = m ? linear_context(m) : NULL };
   m->mem_ctx = m;

   const uint8_t *p = data;
   if (size >= 20 && p[0] == 0xde && p[1] == 0xc0 && p[2] == 0x17 && p[3] == 0x0b) {
      uint32_t off = p[8] | p[9] << 8 | p[10] << 16 | (uint32_t)p[11] << 24;
      uint32_t len = p[12] | p[13] << 8 | p[14] << 16 | (uint32_t)p[15] << 24;
      if ((uint64_t)off + len > size) {
         fail(&r, "bitcode wrapper points past the data");
         goto out;
      }
      p += off;
      size = len;
   }

   if (!air_bs_init(&r.bs, m, p, size)) {
      fail(&r, "%s", r.bs.error);
      goto out;
   }

   bool seen_module = false;
   for (;;) {
      struct air_bs_entry e = air_bs_next(&r.bs);
      if (e.kind == AIR_BS_END)
         break;
      if (e.kind != AIR_BS_ENTER_BLOCK) {
         /* (an error whether or not the bitstream has one: what was read of the module so
          * far, its names and types not yet checked, is not a module to return)
          */
         if (check_bs(&r))
            fail(&r, "a record at the top level");
         goto out;
      }
      bool ok;
      switch (e.id) {
      case MODULE_BLOCK_ID:
         if (seen_module) {
            fail(&r, "two modules in one bitcode file");
            goto out;
         }
         seen_module = true;
         air_bs_enter(&r.bs, e.id);
         ok = read_module_block(&r);
         break;
      case STRTAB_BLOCK_ID:
         air_bs_enter(&r.bs, e.id);
         ok = read_strtab_block(&r);
         break;
      case IDENTIFICATION_BLOCK_ID:
         air_bs_enter(&r.bs, e.id);
         ok = read_identification_block(&r);
         break;
      default:
         ok = air_bs_skip_block(&r.bs); /* SYMTAB */
         break;
      }
      if (!ok)
         goto out;
   }
   if (!seen_module) {
      fail(&r, "no module block");
      goto out;
   }
   /* once the datalayout is known: it is a module record, and may follow the types */
   if (!check_types(&r))
      goto out;

   /* the string table comes after the module, so names come last (version 1's came in its symbol table) */
   for (unsigned i = 0; i < m->num_globals && record_base(m); i++)
      if (!(m->globals[i]->base.name =
               strtab_name(&r, m->globals[i]->strtab_offset, m->globals[i]->strtab_size)))
         goto out;
   for (unsigned i = 0; i < m->num_functions && record_base(m); i++)
      if (!(m->functions[i]->base.name =
               strtab_name(&r, m->functions[i]->strtab_offset, m->functions[i]->strtab_size)))
         goto out;

out:
   if (m->error[0]) {
      if (error)
         *error = ralloc_strdup(mem_ctx, m->error);
      ralloc_free(m);
      return NULL;
   }
   if (error)
      *error = NULL;
   return m;
}

const struct air_function *
air_module_find_function(const struct air_module *m, const char *name)
{
   for (unsigned i = 0; i < m->num_functions; i++)
      if (m->functions[i]->base.name && !strcmp(m->functions[i]->base.name, name))
         return m->functions[i];
   return NULL;
}

const char *
air_md_string(const struct air_md *md)
{
   if (!md || md->kind != AIR_MD_STRING)
      return NULL;
   /* strings from METADATA_STRINGS point into the blob and are not terminated. (The K40's, 11-17:) the copy is
    * the module's, as the node is: a node from new_md is linear memory and cannot be a ralloc parent. */
   return ralloc_strndup(md->mem_ctx ? md->mem_ctx : (void *)md, md->str, md->len);
}
