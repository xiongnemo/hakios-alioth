/* SPDX-License-Identifier: MIT */
#ifndef AIR_SSBO_BYTES_H
#define AIR_SSBO_BYTES_H

#include "nir_builder.h"

/* The R32_UINT descriptor of a device buffer begins at a word, and a Metal
 * binding of bytes or halves need not. The two bits the descriptor loses are
 * added in the shader, out of one private constant block per stage: two bits
 * per slot in words 0 and 1, padded to a vec4.
 *
 * Nothing else about an access changes. AIR's alignment is that of the address
 * in memory, which is what the sum is, so a uint4 read or written through a
 * byte pointer stays one access of four words (with the alignment of the
 * binding it is 16 loads, or 32 atomics that tear against another store). Nor
 * is there a check of each component against the binding's length: what Metal
 * leaves undefined past the end stays inside the descriptor, and the bytes
 * between the buffer's last and the descriptor's are rwa_buffer_create's own.
 */
#define AIR_SSBO_BYTES_WORDS 4

struct air_ssbo_bytes {
   unsigned ubo;
   uint32_t slots;   /* device buffers whose offsets are corrected; 0: no constant block */
};

static inline void
air_set_ssbo_bytes(uint32_t *words, unsigned slot, uint32_t offset)
{
   assert(slot < 32);
   const unsigned shift = 2 * (slot % 16);
   words[slot / 16] = (words[slot / 16] & ~(3u << shift)) | (offset & 3u) << shift;
}

/* AIR resolves direct arguments and argument-buffer members alike to constant
 * SSBO slots. Before the narrow accesses are lowered to words and atomics.
 */
static inline bool
air_ssbo_bytes_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct air_ssbo_bytes *layout = (const struct air_ssbo_bytes *)data;
   const bool store = intr->intrinsic == nir_intrinsic_store_ssbo;
   if (!store && intr->intrinsic != nir_intrinsic_load_ssbo && intr->intrinsic != nir_intrinsic_ssbo_atomic &&
       intr->intrinsic != nir_intrinsic_ssbo_atomic_swap)
      return false;

   const nir_src *index = &intr->src[store ? 1 : 0];
   nir_src *offset = &intr->src[store ? 2 : 1];
   assert(nir_src_is_const(*index));
   const unsigned slot = nir_src_as_uint(*index);
   if (slot >= 32 || !(layout->slots & (1u << slot)))
      return false;

   const unsigned at = slot / 16 * 4;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *word = nir_load_ubo(b, 1, 32, nir_imm_int(b, layout->ubo), nir_imm_int(b, at),
                                .align_mul = 4, .range_base = at, .range = 4);
   nir_def *low = nir_iand_imm(b, nir_ushr_imm(b, word, 2 * (slot % 16)), 3);
   nir_src_rewrite(offset, nir_iadd(b, offset->ssa, low));
   return true;
}

static inline bool
air_lower_ssbo_bytes(nir_shader *nir, unsigned ubo, uint32_t slots)
{
   struct air_ssbo_bytes layout = { ubo, slots };
   if (!slots || !nir_shader_intrinsics_pass(nir, air_ssbo_bytes_instr, nir_metadata_control_flow, &layout))
      return false;
   nir->info.num_ubos = MAX2(nir->info.num_ubos, ubo + 1);
   return true;
}

#endif
