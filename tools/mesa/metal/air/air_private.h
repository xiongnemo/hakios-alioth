/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/* Shared between air_to_nir.c and air_intrinsics.c. */

#ifndef AIR_PRIVATE_H
#define AIR_PRIVATE_H

#include "air_module.h"
#include "nir_air.h"

#include "nir.h"
#include "nir_builder.h"

/* Where a pointer points. AIR's address spaces say which kind of memory;
 * which buffer, and the byte offset into it, the translator tracks itself
 * (docs/air.md section 3): no pointer in the corpus is ever stored to
 * memory or cast to an integer, so a pointer never has to become a number.
 */
enum air_ptr_class {
   AIR_PTR_NONE,
   AIR_PTR_UBO,           /* a constant buffer: .binding is its index */
   AIR_PTR_SSBO,          /* a device buffer */
   AIR_PTR_SHARED,        /* threadgroup memory */
   AIR_PTR_SCRATCH,       /* an alloca, or a program-scope variable */
   AIR_PTR_CONSTANT_DATA, /* a constant global: nir->constant_data */
   AIR_PTR_FUNCTION_CONSTANT, /* a function constant: .binding is its index */
   AIR_PTR_TEXTURE,       /* a texture handle; offset unused -- (11-27, HAKIOS_AIR_PTR_SLOTS=1) or, when set, a
                           * texture index chosen at run time, added to .binding (a texture array's element) */
   AIR_PTR_SAMPLER,       /* a sampler handle */

   /* An ARGUMENT BUFFER (`air.indirect_buffer`): .binding is the set's number
    * in air_ctx.argbufs and .offset the byte offset into it. Nothing is ever
    * loaded from such a pointer as a value -- a load through it RESOLVES to
    * the member that byte offset names (argbuf_load), which is the whole of
    * why argument buffers need no addresses here.
    */
   AIR_PTR_ARGBUF,

   /* An ARRAY OF TEXTURES (`array<texture2d<T>, N>`, a parameter with
    * air.location_index L, N): .binding is L, .offset bytes into it -- each element is one 8-byte handle
    * (struct metal::texture2d { ptr addrspace(1) }). A load out of it is the handle of texture L + offset / 8.
    */
   AIR_PTR_TEXTURE_TABLE,
};

/* (12-06, W8; as upstream's first-generation frontend names it, oosexgang/hakios-xnu-kernel common 5dc6b008: "Merge
 * remote-tracking branch 'origin/main' into renoir") the binding of Metal's null texture, air.get_null_texture_*:
 * an AIR_PTR_TEXTURE with no texture behind it, which reads as zero (air_intrinsics.c texture_op) and never becomes a
 * resource or a NIR texture index */
#define AIR_NULL_BINDING 0xFFFFFFFEu

struct air_ptr {
   enum air_ptr_class class;
   unsigned binding;
   bool is_image;                    /* a texture the shader writes: an image, not a view */
   bool write_array;                 /* direct array of write-only textures */
   uint8_t array_length;             /* direct texture table length */
   nir_def *offset;                  /* bytes, 32-bit; NULL means zero */
   const struct air_type *pointee;   /* for sizes, and for loads without a type */
   /* (2026-12-21, HAKIOS_AIR_SPLIT_LOCALS=1) an AIR_PTR_SCRATCH pointer into an alloca that is a local of its own
    * (air_to_nir.c split_locals): the uint[] its bytes are in, word (offset - local_base) / 4 on. NULL: scratch. */
   nir_variable *local;
   unsigned local_base;
};

/* (2026-12-21) where the addresses of the allocas that are locals of their own begin: far above any scratch (an alloca
 * of such a local is at most 1 MiB, split_look), so that such an address is never mistaken for a place in scratch */
#define AIR_SPLIT_BASE 0x40000000u

enum air_val_kind {
   AIR_VAL_NONE,
   AIR_VAL_SSA,   /* a scalar or vector */
   AIR_VAL_AGG,   /* a struct or array, as a tree of values */
   AIR_VAL_PTR,

   /* A POINTER as a value rather than a resolution. air_ptr is *(where, byte
    * offset)* decided while translating, which is what lets this frontend emit
    * load_ubo at Metal's own index with no descriptor indirection; a pointer
    * CHOSEN at run time has no such resolution, so the choice itself is kept
    * and made where the pointer is used. A pointer STORED to memory is the
    * other half of the same problem and has no form here at all -- see
    * docs/air.md section 3 for what that costs.
    */

   /* `select i1 %c, ptr %a, ptr %b`: .def is the condition and .elems[0..1]
    * are the two pointers. A LOAD through it loads BOTH and selects the
    * values, which is the only form NIR has; that is why it leaves a note.
    */
   AIR_VAL_PTR_SELECT,
};

struct air_val {
   enum air_val_kind kind;
   nir_def *def;
   struct air_ptr ptr;
   unsigned num_elems;
   struct air_val **elems;
};

/* One member of an argument buffer, as `air.struct_type_info` declares it and
 * the module's own struct type confirms it.
 *
 * Keyed on `offset` and not on the member number, which is what makes the
 * three shapes SPIRV-Cross emits one case: a buffer member is the pointer
 * itself, while a texture or sampler member is a one-field
 * `metal::texture2d` / `metal::sampler` wrapper whose field sits at byte 0 of
 * it -- so the extra `getelementptr` into the wrapper adds nothing to the
 * offset and resolves by the same lookup (docs/air.md section 8.2).
 */
struct air_argbuf_member {
   uint64_t offset;        /* bytes from the start of the set: the KEY */
   enum air_resource_kind kind;
   unsigned metal_id;      /* the member's own air.location_index: Metal's [[id(n)]] */
   unsigned index;         /* the flat per-kind index this frontend allocated */

   /* A buffer member: 1 device, 2 constant. The metadata does not say -- not
    * one of the 82 048 members of Resident Evil 4's 7 857 argument buffers
    * carries `air.address_space` -- so this comes from the module's own struct
    * type, and every load through the member checks the pointer it loads
    * against it (argbuf_load). 0 for a texture or a sampler.
    */
   unsigned addrspace;
   bool read, write;
   const char *name, *type_name;
   const struct air_md *node;   /* the member's own air.indirect_argument descriptor */
};

struct air_argbuf {
   unsigned metal_index;   /* the SET's own Metal [[buffer(n)]] */
   unsigned size;          /* air.buffer_size: eight bytes per member */
   unsigned param;         /* the entry point's parameter the set arrives as */
   const char *name, *type_name;
   unsigned num_members;
   struct air_argbuf_member *members;
};

struct air_ctx {
   /* (metal_isam_ssbo=1, air_to_nir.c sample_read_only_buffers) the direct device arguments declared read only, by
    * buffer index; a volatile or atomic access, or a barrier whose flags are not known; a device buffer whose index
    * the function constants compute */
   uint32_t direct_reads;
   bool ordered_ssbo, computed_ssbo;

   void *mem_ctx;
   const struct air_module *m;
   const struct air_function *fn;
   nir_shader *nir;
   nir_builder b;

   const struct air_to_nir_options *options;
   struct air_shader_info *info;

   /* translated values, keyed on const struct air_value * */
   struct hash_table *values;
   /* air_block * -> nir_block * */
   struct hash_table *blocks;
   /* a cursor in each block, before its terminator, where phi stores go */
   struct hash_table *phi_cursors;
   /* phi -> nir register decl */
   struct hash_table *phi_regs;
   /* Where this function's constants are built: the top of its entry block,
    * which dominates every use of them. air_get caches a constant the first
    * time it is asked for, so the def has to be somewhere every later block
    * can see; built at the cursor of the first use, a constant shared by a
    * branch and the block after it is a non-dominating use, and nir_repair_ssa
    * turns that into undef on the path that misses the branch.
    */
   nir_cursor const_cursor;
   /* set while a constant is being built there, so that the elements of an
    * aggregate constant -- which come through air_get too -- keep appending
    * after it instead of each restoring the cursor to where the aggregate
    * itself will go, which put a vec before the components it reads */
   bool in_const;

   /* A call of another function in the module becomes a nir_call, and
    * nir_inline_functions folds it in afterwards. These two carry the state
    * that needs: the functions already translated, so a callee shared by two
    * call sites is translated once, and -- while a callee is being
    * translated -- the deref its `ret` has to store through, since a NIR call
    * returns nothing and the convention is an out-parameter at index 0.
    * ret_deref is NULL while the entry point is being translated, which is how
    * emit_return tells the two apart.
    */
   struct hash_table *fns;
   nir_deref_instr *ret_deref;

   /* ... and, for a callee whose return type is a STRUCT, one out-parameter per
    * member instead of one for the whole value: a NIR function parameter
    * carries a number, and a struct is a tree of values in this translator and
    * never a NIR value at all. ret_fields is indexed by the AIR member number
    * and is NULL for a member that is not a number -- the `[8 x i8]` tail
    * padding that Metal's own vertex-output structs carry, which takes no
    * parameter because nothing may read or write it. num_ret_fields is
    * non-zero only while such a callee is being translated, and that is how
    * emit_return tells this case from the scalar one.
    */
   nir_deref_instr **ret_fields;
   unsigned num_ret_fields;

   /* What each module global resolves to, decided once (plan_globals) and
    * turned into a value in whichever function needs it (materialise_globals).
    * The two are separate because the deciding half has side effects that must
    * happen once -- it appends inline samplers to info->resources and lays out
    * shared and scratch memory -- while the making half emits an nir_def for
    * the byte offset, and a def belongs to the impl that created it. Copying
    * the entry point's values into a callee instead left the callee using the
    * caller's defs, which is a cross-function def/use: nir_repair_ssa then
    * asks the wrong function for its dominance metadata and asserts.
    */
   struct air_global_plan {
      enum air_ptr_class class;
      unsigned binding;
      unsigned offset;      /* bytes, when has_offset */
      bool has_offset;
      bool skip;            /* llvm.* lists, and anything that failed */
   } *global_plan;

   /* what the entry point's parameters are */
   unsigned num_params;
   struct air_val **params;

   /* the argument buffers the entry point declares, in the order its input
    * metadata lists them, which is the order their members are numbered in */
   unsigned num_argbufs;
   struct air_argbuf *argbufs;

   /* outputs, in the order of the returned struct's fields */
   unsigned num_outputs;
   struct {
      unsigned location;      /* gl_varying_slot or gl_frag_result */
      unsigned index;         /* dual-source index */
      nir_variable *var;
      bool absent;            /* (2026-12-14, S2.5) left out by its function-constant predicate (fc_gate) */
   } *outputs;

   /* (2026-12-14, S2.5) air_to_nir_options.specialize: the body's values the pipeline's constants decide
    * (body_known; value -> uint64_t, or the unknown marker), and what that decided: branches and switches, selects,
    * blocks not translated, arguments and result fields left out */
   struct hash_table *known;
   unsigned decided_branches, decided_selects, pruned_blocks, gated_out;
   bool in_static_init;    /* (run_static_initializers translating one in place) */

   unsigned scratch_size;
   unsigned shared_size;

   /* (2026-12-21, HAKIOS_AIR_SPLIT_LOCALS=1) allocas that are locals of their own (air_to_nir.c split_locals): the
    * functions looked at, the allocas found fit (const struct air_inst *), how many were made, and the next address
    * in their own range (AIR_SPLIT_BASE on: none of them takes scratch) */
   struct set *split_looked, *split_fit;
   unsigned split_made;
   unsigned split_next;

   /* (11-27, HAKIOS_AIR_PTR_SLOTS=1) pointers kept in locals: the place in scratch, and where they point */
   struct air_ptr_slot {
      uint32_t offset;         /* bytes into scratch */
      struct air_ptr where;    /* .offset unused: the slot keeps it */
   } *ptr_slots;
   unsigned num_ptr_slots;
   /* (2026-12-22, HAKIOS_AIR_PTR_SLOTS=1) a callee's offset parameter for a pointer into its caller's private memory
    * whose offset the caller knows while translating (translate_callee): nir_def * of the load_param -> the offset,
    * for the pointer slots' places alone (air_to_nir.c known_offset). NULL until one is made. */
   struct hash_table *known_offsets;

   /* module-scope variables, by their air_global */
   struct hash_table *globals;

   /* (12-06, metal_fc_locations=1; the idea of oosexgang/hakios-xnu-kernel common 80dfcc2e "AIR front end: resource
    * indices computed from function constants") what the module's air.static_init leaves in each global, worked out
    * once on the pipeline's function constants (air_to_nir.c fc_evaluate): the resource indices and predicates
    * VideoToolbox's transfer kernels name by a global. fc_failed: a branch the constants did not decide. */
   bool fc_evaluated, fc_failed;
   struct air_fc_global {
      bool known, poisoned;
      uint64_t v;
      /* (2026-12-14, S2.5) its bytes as the static initializers leave them, field by field (CoreAnimation's
       * fc_fragment_shader_config struct), and which of them are known: fc_image */
      uint8_t *img, *img_known;
      unsigned img_size;
      bool no_img;
   } *fc_globals;
   /* (2026-12-14, S2.5) the static initializers did something fc_run could not follow (a store it could not place or
    * value), so they are translated whatever the body reads; and the body read a program-scope variable it could not
    * decide (air_to_nir_options.specialize translates the initializers only then); where those variables end in
    * scratch */
   bool fc_effects_unknown, needs_static_init;
   unsigned globals_scratch_end;

   /* (W10 P3.3) a module that uses simdgroup_matrix or simdgroup_async_copy is translated on METAL'S 32-LANE
    * SIMD-group (air_to_nir.c simd32_module): Apple's 8x8 matrices live two elements a lane on 32 lanes and the
    * kernels address them by [[thread_index_in_simdgroup]], so the group the shader sees is 32 lanes -- a 32-aligned
    * cluster inside ir3's 64- or 128-lane wave -- and a <64 x T> is such a matrix's container, of which a lane's own
    * are elements 0 and 1 (air_simd32_lanes) */
   bool simd32;

   /* (W10 P3.5) the SIMD-group width the shader sees ([[threads_per_simdgroup]], [[thread_index_in_simdgroup]] ...):
    * 32 in a simd32 module, the cluster's width (air_simd32_width) in a kernel with metal_simd32=1, 0 = the
    * implementation's. simd_clustered: metal_simd32=1 in a kernel -- every SIMD-group function is taken over that
    * cluster of the wave (air_intrinsics.c "metal_simd32"); without it a simd32 module refuses them. */
   unsigned simd_lanes;
   bool simd_clustered;

   char error[256];
};

/* (W10 P3.3) how many lanes of a value of type T are kept: all of them, but for a <64 x T> in a simd32 module (a
 * simdgroup_matrix's container, of which only elements 0 and 1 are the lane's: the rest is undefined) */
static inline unsigned
air_simd32_lanes(const struct air_ctx *c, const struct air_type *t)
{
   return c->simd32 && t->kind == AIR_TYPE_VECTOR && t->count == 64 ? 2 : t->count;
}

/* (W10 P3.5) the note a vertex or fragment shader's SIMD-group function or value leaves when metal_simd32=1, which
 * reaches kernels only (air_intrinsics.c) */
void air_simd32_stage_note(struct air_ctx *c);

bool air_error(struct air_ctx *c, const char *fmt, ...) PRINTFLIKE(2, 3);
/* (11-27, HAKIOS_AIR_PTR_SLOTS=1) a memcpy of BYTES out of a texture array into a local: its handles kept in slots */
bool air_keep_texture_handles(struct air_ctx *c, struct air_ptr dst, struct air_ptr table, uint64_t bytes);

/* value bookkeeping */
struct air_val *air_val_ssa(struct air_ctx *c, nir_def *def);
struct air_val *air_val_ptr(struct air_ctx *c, struct air_ptr ptr);
/* (W10 P3.3) an aggregate of N members, each NULL until set (air_intrinsics.c's simdgroup_matrix values) */
struct air_val *air_val_agg(struct air_ctx *c, unsigned n);
struct air_val *air_get(struct air_ctx *c, const struct air_value *v);
void air_set(struct air_ctx *c, const struct air_value *v, struct air_val *val);

/* an SSA value, with aggregates and pointers refused */
nir_def *air_get_ssa(struct air_ctx *c, const struct air_value *v);

/* the NIR type of an AIR type: bit size and components */
unsigned air_nir_bit_size(struct air_ctx *c, const struct air_type *t);
unsigned air_nir_components(const struct air_type *t);

/* Records that the shader was translated with a caveat: what it asked for and
 * what was done instead (air_shader_info.notes). Not an error -- translation
 * continues -- and not a warning about our own code: it is for a thing the
 * hardware or this frontend cannot do exactly, where doing something else is
 * still correct. Refusing is air_error; passing over it in silence is the one
 * option this is here to remove.
 */
void air_note(struct air_ctx *c, const char *fmt, ...) PRINTFLIKE(2, 3);

/* memory, by the pointer's class */
nir_def *air_load_ptr(struct air_ctx *c, struct air_ptr ptr, const struct air_type *type,
                      unsigned align);
bool air_store_ptr(struct air_ctx *c, struct air_ptr ptr, nir_def *value, unsigned align);
struct air_ptr air_ptr_add(struct air_ctx *c, struct air_ptr ptr, nir_def *bytes);

/* air.* and llvm.* calls; the result is set on the instruction by the callee */
bool air_translate_call(struct air_ctx *c, const struct air_inst *in, const char *name);
/* a call of a function defined in this module, folded in by nir_inline_functions */
bool air_call_in_module(struct air_ctx *c, const struct air_inst *in, const char *name);

#endif /* AIR_PRIVATE_H */
