/* SPDX-License-Identifier: MIT */
#ifndef AIR_SSBO_BYTES_H
#define AIR_SSBO_BYTES_H

#include "nir_builder.h"

/* One private constant block per stage. The R32_UINT descriptor starts
 * before the Metal binding and ends after it. Neither the prefix nor the
 * padding belongs to the shader. Store the logical lengths in words 0..31,
 * the two low address bits per slot in words 32..33, and pad to vec4.
 */
#define AIR_SSBO_BYTES_WORDS 36

static inline void
air_set_ssbo_bytes(uint32_t *words, unsigned slot, uint32_t offset, uint32_t length)
{
   assert(slot < 32);
   unsigned shift = 2 * (slot % 16);
   uint32_t *bits = words + 32 + slot / 16;
   *bits = (*bits & ~(3u << shift)) | ((offset & 3u) << shift);
   words[slot] = length;
}

struct air_ssbo_bytes {
   unsigned ubo;
   uint32_t byte_mask, half_mask;
};

static inline nir_def *
air_ssbo_word(nir_builder *b, unsigned ubo, unsigned word)
{
   return nir_load_ubo(b, 1, 32, nir_imm_int(b, ubo), nir_imm_int(b, word * 4),
                       .align_mul = 4, .range_base = word * 4, .range = 4);
}

/* AIR resolves both direct arguments and argument-buffer members to
 * constant SSBO slots. Run before lowering narrow accesses to dword
 * loads or masked atomic stores, while we still know their exact width.
 */
static inline bool
air_ssbo_bytes_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct air_ssbo_bytes *layout = (const struct air_ssbo_bytes *)data;
   bool store = intr->intrinsic == nir_intrinsic_store_ssbo;
   bool load = intr->intrinsic == nir_intrinsic_load_ssbo;
   if (!store && !load && intr->intrinsic != nir_intrinsic_ssbo_atomic &&
       intr->intrinsic != nir_intrinsic_ssbo_atomic_swap)
      return false;

   nir_src index = intr->src[store ? 1 : 0];
   assert(nir_src_is_const(index));
   unsigned slot = nir_src_as_uint(index);
   if (slot >= 32 || !((layout->byte_mask | layout->half_mask) & (1u << slot)))
      return false;

   b->cursor = nir_before_instr(&intr->instr);
   nir_def *off = intr->src[store ? 2 : 1].ssa;
   nir_def *length = air_ssbo_word(b, layout->ubo, slot);
   nir_def *packed = air_ssbo_word(b, layout->ubo, 32 + slot / 16);
   nir_def *delta = nir_iand_imm(b, nir_ushr_imm(b, packed, 2 * (slot % 16)), 3);
   nir_def *addr = nir_iadd(b, off, delta);
   nir_def *left = nir_isub(b, length, off);
   nir_def *inside = nir_uge(b, length, off);  /* also rejects wrapped negative offsets */
   nir_def *value = store ? intr->src[0].ssa : &intr->def;
   unsigned bits = value->bit_size, bytes = bits / 8;
   unsigned align = (layout->byte_mask & (1u << slot)) ? 1 : 2;
   if (load || store)
      align = MIN2(align, MIN2(bytes, nir_intrinsic_align(intr)));
   enum gl_access_qualifier access = nir_intrinsic_access(intr);
   nir_def *result[NIR_MAX_VEC_COMPONENTS];

   for (unsigned i = 0; i < value->num_components; i++) {
      if (store && !(nir_intrinsic_write_mask(intr) & (1u << i)))
         continue;
      /* Test against the original offset, before either addition can
       * wrap. A vector may straddle the last byte of a binding. */
      nir_def *valid = nir_iand(b, inside, nir_uge(b, left, nir_imm_int(b, (i + 1) * bytes)));
      nir_def *at = nir_iadd_imm(b, addr, i * bytes);
      if (load) {
         /* Keep read-only loads straight-line for isam. Never pass a
          * wrapped address to the memory lowering. */
         nir_def *safe = nir_bcsel(b, valid, at, nir_imm_int(b, 0));
         nir_def *x = nir_load_ssbo(b, 1, bits, index.ssa, safe, .access = access, .align_mul = align);
         result[i] = nir_bcsel(b, valid, x, nir_imm_zero(b, 1, bits));
      } else if (store) {
         nir_push_if(b, valid);
         nir_store_ssbo(b, nir_channel(b, value, i), index.ssa, at, .write_mask = 1,
                        .access = access, .align_mul = align);
         nir_pop_if(b, NULL);
      } else {
         /* A cast from a byte pointer cannot relax atomic alignment. */
         valid = nir_iand(b, valid, nir_ieq_imm(b, nir_iand_imm(b, at, bytes - 1), 0));
         nir_def *zero = nir_imm_zero(b, 1, bits);
         nir_push_if(b, valid);
         nir_instr *copy = nir_instr_clone(b->shader, &intr->instr);
         nir_builder_instr_insert(b, copy);
         nir_intrinsic_instr *atomic = nir_instr_as_intrinsic(copy);
         nir_src_rewrite(&atomic->src[1], at);
         nir_pop_if(b, NULL);
         result[i] = nir_if_phi(b, &atomic->def, zero);
      }
   }

   if (!store)
      nir_def_rewrite_uses(value, nir_vec(b, result, value->num_components));
   nir_instr_remove(&intr->instr);
   return true;
}

static inline bool
air_lower_ssbo_bytes(nir_shader *nir, unsigned ubo, uint32_t byte_mask, uint32_t half_mask)
{
   struct air_ssbo_bytes layout = { ubo, byte_mask, half_mask };
   if (!(byte_mask | half_mask) ||
       !nir_shader_intrinsics_pass(nir, air_ssbo_bytes_instr, nir_metadata_none, &layout))
      return false;
   nir->info.num_ubos = MAX2(nir->info.num_ubos, ubo + 1);
   return true;
}

#endif
