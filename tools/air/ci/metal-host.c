/* SPDX-License-Identifier: MIT */
/* Compile the same static validation and binding paths as the driver. */
#include "air_metal.c"
#include "air_private.h"
#include <math.h>
#include "freedreno/fdl/freedreno_layout.h"

static const char *
fd650_name(struct pipe_screen *screen)
{
   return "FD650";
}

static int
ssbo_offsets(void)
{
   struct pipe_screen screen = { .get_name = fd650_name };
   struct rwa_device d = { .screen = &screen, .ssbo_offset_align = 64 };
   struct rwa_buffer b = { .device = &d, .size = 87 * 4 };
   struct air_resource r = { .kind = AIR_RESOURCE_DEVICE_BUFFER, .write = true, .index = 2 };
   const uint8_t swizzle[] = { PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W };
   const uint64_t start = 0x1ffffffc0ull;
   unsigned refused = 0, invalid = 0, descriptors = 0;
   char why[256];

   device_switches(&d);
   /* metal.bounds.bytes writes one uint at offset 4*n. Check every low
    * bit in the gaps too. A6XX_TEX_CONST_2.STARTOFFSETTEXELS is [21:16]. */
   for (unsigned off = 0; off < b.size + 8; off++) {
      bool ok = !buffer_offset_ok(&d, &r, &b, off, "kernel", "out", why, sizeof(why));
      if (off % 4 || off > b.size) {
         invalid += ok;
      } else if (off < b.size) {
         refused += !ok;
         uint32_t desc[FDL6_TEX_CONST_DWORDS];
         fdl6_buffer_view_init(desc, PIPE_FORMAT_R32_UINT, swizzle, start + off, b.size - off);
         uint64_t base = (uint64_t)desc[5] << 32 | desc[4];
         unsigned first = (desc[2] >> 16) & 63;
         if ((base & 63) || base + first * 4 != start + off || desc[1] != (b.size - off) / 4)
            descriptors++;
      }
   }
   printf("ssbo: %u/87 refused, %u invalid accepted, %u wrong FDL addresses or sizes\n",
          refused, invalid, descriptors);
   return refused || invalid || descriptors;
}

static int
compute_caps(struct pipe_screen *screen, enum pipe_shader_type stage, enum pipe_shader_cap cap)
{
   return stage == PIPE_SHADER_COMPUTE && cap == PIPE_SHADER_CAP_MAX_SAMPLER_VIEWS ? 31 : 16;
}

static struct pipe_resource storage[31];
static struct pipe_sampler_view views[31];
static unsigned constants, outputs, read_views, reset_views, invalid;

static void
set_cb(struct pipe_context *pipe, enum pipe_shader_type stage, unsigned i, bool take,
       const struct pipe_constant_buffer *cb)
{
   unsigned off = (i % 4) * 256;
   invalid += i >= 30 || cb->buffer != &storage[i] || cb->buffer_offset != off ||
              cb->buffer_size != 1024 - off;
   constants++;
}

static void
set_sb(struct pipe_context *pipe, enum pipe_shader_type stage, unsigned start, unsigned n,
       const struct pipe_shader_buffer *sb, unsigned writable)
{
   invalid += start || n != 31 || sb[30].buffer != &storage[30] || writable != (1u << 30);
   outputs++;
}

static void
set_views(struct pipe_context *pipe, enum pipe_shader_type stage, unsigned start,
          unsigned n, unsigned reset, bool take, struct pipe_sampler_view **v)
{
   invalid += start || stage != PIPE_SHADER_COMPUTE;
   for (unsigned i = 0; i < n; i++)
      invalid += i >= 31 || v[i] != &views[i];
   read_views += n;
   reset_views += reset;
}

static void
set_samplers(struct pipe_context *pipe, enum pipe_shader_type stage,
             unsigned start, unsigned n, void **samplers)
{
   invalid += start || n != 16;
}

static int
slots(void)
{
   struct pipe_screen s = { .get_name = fd650_name, .get_shader_param = compute_caps };
   struct pipe_context p = { .set_constant_buffer = set_cb, .set_shader_buffers = set_sb,
                             .set_sampler_views = set_views, .bind_sampler_states = set_samplers };
   struct rwa_device d = { .screen = &s, .pipe = &p, .default_sampler = &s,
                           .ubo_offset_align = 64, .ssbo_offset_align = 64 };
   struct air_resource resources[62] = { 0 };
   struct air_shader_info info = { .stage = MESA_SHADER_COMPUTE, .resources = resources,
                                   .num_resources = ARRAY_SIZE(resources) };
   struct rwa_buffer bufs[31], *buffers[31];
   struct rwa_buffer_bind table[31];
   struct rwa_texture tex[31], *textures[31];
   struct rwa_bindings binds = { .buffers = buffers, .buffer_count = 31,
                                 .textures = textures, .texture_count = 31 };
   struct rwa_compute cs = { 0 };
   struct rwa_bound bound = { 0 };
   char why[256];

   device_switches(&d);
   for (unsigned i = 0; i < 31; i++) {
      bufs[i] = (struct rwa_buffer){ .device = &d, .size = 1024, .res = &storage[i] };
      buffers[i] = &bufs[i];
      table[i] = (struct rwa_buffer_bind){ .buffer = &bufs[i], .offset = i == 30 ? 0 : (i % 4) * 256 };
      tex[i] = (struct rwa_texture){ .device = &d, .shader_read = true, .view = &views[i] };
      textures[i] = &tex[i];
      resources[i] = (struct air_resource){ .argbuf_set = ~0u, .index = i, .write = i == 30,
         .kind = i == 30 ? AIR_RESOURCE_DEVICE_BUFFER : AIR_RESOURCE_CONSTANT_BUFFER };
      resources[31+i] = (struct air_resource){ .argbuf_set = ~0u, .index = i, .read = true,
                                              .kind = AIR_RESOURCE_TEXTURE };
   }
   if (check_bindings(&d, &info, cs.slots, &binds, table, 31, "slots", why, sizeof(why)) ||
       bind_stage(&d, PIPE_SHADER_COMPUTE, &info, &cs.ssbo_bytes, cs.own_sampler, cs.compare_sampler, NULL,
                  &binds, table, 31, "slots", &bound, false, why, sizeof(why))) {
      printf("slots: %s\n", why);
      return 1;
   }
   unbind_stage(&d, PIPE_SHADER_COMPUTE, &bound);
   textures[30] = NULL;
   invalid += !check_bindings(&d, &info, cs.slots, &binds, table, 31, "slots", why, sizeof(why));
   textures[30] = &tex[30];
   resources[61].kind = AIR_RESOURCE_IMAGE;
   invalid += !check_bindings(&d, &info, cs.slots, &binds, table, 31, "slots", why, sizeof(why));
   resources[61].kind = AIR_RESOURCE_TEXTURE;
   info.stage = MESA_SHADER_FRAGMENT;
   invalid += !check_bindings(&d, &info, cs.slots, &binds, table, 31, "slots", why, sizeof(why));
   info.stage = MESA_SHADER_COMPUTE;
   s.get_shader_param = NULL;
   device_switches(&d);
   invalid += !check_bindings(&d, &info, cs.slots, &binds, table, 31, "slots", why, sizeof(why));
   printf("slots: %u constants, %u output, %u views, %u unbound, %u errors\n",
          constants, outputs, read_views, reset_views, invalid);
   return constants != 30 || outputs != 1 || read_views != 31 || reset_views != 31 || invalid;
}

static int
flat_vertex(void)
{
   struct pipe_screen s = { .get_name = fd650_name };
   struct rwa_device d = { .screen = &s };
   device_switches(&d);
   for (unsigned ms = 1; ms <= 4; ms *= 4) {
      struct pipe_rasterizer_state rs = metal_rasterizer(&d, true, ms, 1);
      /* fd6_rasterizer.cc writes !flatshade_first to PROVOKING_VTX_LAST. */
      if (!rs.flatshade_first || rs.flatshade || rs.multisample != (ms > 1) ||
          !rs.clip_halfz || rs.clip_plane_enable != 1) {
         printf("flat: provoking vertex %u at %ux MSAA, expected first\n",
                rs.flatshade_first ? 0 : 2, ms);
         return 1;
      }
   }
   puts("flat: first vertex at 1x and 4x, interpolation mode unchanged");
   return 0;
}

static const struct air_type i32 = { .kind = AIR_TYPE_INT, .bits = 32 };
static const struct air_type f32 = { .kind = AIR_TYPE_FLOAT };
static const struct air_type f4 = { .kind = AIR_TYPE_VECTOR, .count = 4, .elem = &f32 };

static void
start_kernel(struct air_ctx *c)
{
   static const nir_shader_compiler_options options = { 0 };
   c->b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "metal-host");
   c->nir = c->b.shader;
   c->mem_ctx = c->nir;
   c->values = _mesa_pointer_hash_table_create(c->mem_ctx);
}

static int
pack_curves(bool srgb)
{
   struct air_ctx c = { 0 };
   start_kernel(&c);
   struct air_value value = { 0 };
   struct air_value *ops[] = { NULL, &value };
   struct air_inst call = { .operands = ops, .num_operands = ARRAY_SIZE(ops) };

   /* Preserve the translated value through NIR folding with one store per call. */
   for (unsigned i = 0; i < 256; ++i) {
      float x = i / 255.f;
      uint32_t bits = i | (255 - i) << 8 | (i / 2) << 16 | i << 24;
      for (unsigned u = 0; u < 2; ++u) {
         const char *name = u ? (srgb ? "air.unpack.unorm4x8.srgb.v4f32" : "air.unpack.unorm4x8.v4f32")
                              : (srgb ? "air.pack.unorm4x8.srgb.v4f32" : "air.pack.unorm4x8.v4f32");
         call.base.type = u ? &f4 : &i32;
         value.type = u ? &i32 : &f4;
         nir_def *arg = u ? nir_imm_int(&c.b, bits) : nir_imm_vec4(&c.b, x, 1 - x, x * .5f, x);
         air_set(&c, &value, air_val_ssa(&c, arg));
         if (!air_translate_call(&c, &call, name)) {
            printf("pack: %s\n", c.error);
            ralloc_free(c.nir);
            return 1;
         }
         nir_store_ssbo(&c.b, air_get_ssa(&c, &call.base), nir_imm_int(&c.b, u),
                        nir_imm_int(&c.b, i * 16), .write_mask = u ? 15 : 1, .align_mul = 4);
      }
   }
   while (nir_opt_constant_folding(c.nir)) {}
   unsigned checked = 0, bad = 0;
   nir_foreach_block(block, c.b.impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic) continue;
         nir_intrinsic_instr *st = nir_instr_as_intrinsic(instr);
         if (st->intrinsic != nir_intrinsic_store_ssbo || !nir_src_is_const(st->src[0])) continue;
         unsigned i = nir_src_as_uint(st->src[2]) / 16;
         bool decode = nir_src_as_uint(st->src[1]);
         double x = i / 255.;
         double v[] = { x, 1 - x, decode ? (i / 2) / 255. : x * .5, x };
         for (unsigned k = 0; k < 4; k++) {
            double y = v[k];
            if (srgb && k != 3) {
               if (decode)
                  y = y <= .04045 ? y / 12.92 : pow((y + .055) / 1.055, 2.4);
               else
                  y = y <= .0031308 ? 12.92 * y : 1.055 * pow(y, 1 / 2.4) - .055;
            }
            if (decode) {
               double got = nir_src_comp_as_float(st->src[0], k);
               bad += !isfinite(got) || fabs(got - y) > .002;
            } else {
               unsigned got = (nir_src_as_uint(st->src[0]) >> (8 * k)) & 255;
               bad += k == 3 ? got != i : fabs(got - y * 255.) > 1.01;
            }
            checked++;
         }
      }
   }
   ralloc_free(c.nir);
   printf("pack: %s %u components, %u wrong\n", srgb ? "sRGB" : "linear", checked, bad);
   return checked != 2048 || bad;
}

static int
atomic_sub(void)
{
   static const uint32_t inputs[] = { 0, 1, 7, 0x80000000u, 0xffffffffu };
   struct air_ctx c = { 0 };
   start_kernel(&c);
   struct air_value ptr = { 0 }, value = { .type = &i32 };
   struct air_constant order = { .base = { .kind = AIR_VALUE_CONSTANT, .type = &i32 },
                                 .ckind = AIR_CONST_INT };
   struct air_value *ops[] = { NULL, &ptr, &value, &order.base };
   struct air_inst call = { .base.type = &i32, .operands = ops, .num_operands = ARRAY_SIZE(ops) };
   unsigned bad = 0, checked = 0;
   for (unsigned local = 0; local <= 1; ++local) {
      struct air_ptr p = { .class = local ? AIR_PTR_SHARED : AIR_PTR_SSBO, .binding = 2,
                           .offset = nir_imm_int(&c.b, 4) };
      air_set(&c, &ptr, air_val_ptr(&c, p));
      for (unsigned add = 0; add <= 1; ++add) {
         const char *name = local ? (add ? "air.atomic.local.add.u.i32" : "air.atomic.local.sub.u.i32")
                                  : (add ? "air.atomic.global.add.s.i32" : "air.atomic.global.sub.s.i32");
         for (unsigned k = 0; k < ARRAY_SIZE(inputs); k++) {
            air_set(&c, &value, air_val_ssa(&c, nir_imm_int(&c.b, inputs[k])));
            if (!air_translate_call(&c, &call, name)) {
               printf("atomic: %s\n", c.error);
               ralloc_free(c.nir);
               return 1;
            }
            /* A fetch returns the old value directly from the atomic. */
            nir_def *old = air_get_ssa(&c, &call.base);
            if (!old || old->parent_instr->type != nir_instr_type_intrinsic) {
               bad++;
               continue;
            }
            nir_intrinsic_instr *atom = nir_instr_as_intrinsic(old->parent_instr);
            if (atom->intrinsic != (local ? nir_intrinsic_shared_atomic : nir_intrinsic_ssbo_atomic) ||
                nir_intrinsic_atomic_op(atom) != nir_atomic_op_iadd) {
               bad++;
               continue;
            }
            nir_opt_constant_folding(c.nir);
            nir_src arg = atom->src[local ? 1 : 2];
            uint32_t want = add ? inputs[k] : 0u - inputs[k];
            bad += !nir_src_is_const(arg) || nir_src_as_uint(arg) != want ||
                   nir_src_as_uint(atom->src[local ? 0 : 1]) != 4 ||
                   (!local && nir_src_as_uint(atom->src[0]) != 2);
            checked++;
         }
      }
   }
   order.u = 1;
   bad += air_translate_call(&c, &call, "air.atomic.local.sub.u.i32") ||
          !strstr(c.error, "only relaxed");
   printf("atomic: %u add/sub translations and stronger order check, %u errors\n", checked, bad);
   ralloc_free(c.nir);
   return checked != 20 || bad;
}

/* Exercise the actual stage binder and the FD650 dword descriptor, including
 * descriptor reuse between draws whose only difference is their low bits. */
static struct pipe_shader_buffer byte_sb;
static uint32_t byte_cb[AIR_SSBO_BYTES_WORDS];
static unsigned byte_errors, byte_cb_count;

static void
byte_constant(struct pipe_context *p, enum pipe_shader_type stage, unsigned slot,
              bool take, const struct pipe_constant_buffer *cb)
{
   if (slot || !cb || !cb->user_buffer || cb->buffer_size != sizeof(byte_cb))
      byte_errors++;
   else {
      memcpy(byte_cb, cb->user_buffer, sizeof(byte_cb));
      byte_cb_count++;
   }
}

static void
byte_storage(struct pipe_context *p, enum pipe_shader_type stage, unsigned start, unsigned n,
             const struct pipe_shader_buffer *sb, unsigned writable)
{
   if (start || n != 1 || sb->buffer != &storage[0])
      byte_errors++;
   else
      byte_sb = sb[0];
}

/* Fold the actual address arithmetic after Mesa has expanded the stores
 * to masked atomics and the loads to aligned dword reads. Inject only
 * the UBO and backing words. Every lane inside the binding must be the
 * buffer's own bytes. One outside it is undefined in Metal, and here it is
 * what its address says: a byte of a word the descriptor has, or nothing.
 * So the whole backing (prefix, padding and guard) is compared as well. */
static unsigned read_lanes, write_lanes, checked_pairs;

static void
byte_fold(nir_shader *nir)
{
   bool progress;
   do {
      progress = nir_opt_constant_folding(nir);
      progress |= nir_opt_dead_cf(nir);
      progress |= nir_copy_prop(nir);
      progress |= nir_opt_dce(nir);
   } while (progress);
}

static unsigned
byte_nir(struct rwa_device *d, const struct air_shader_info *info, unsigned len, unsigned off)
{
   unsigned width = info->resources[0].type_align;
   bool write = info->resources[0].write;
   unsigned n = (len - off) / width, first = n > 2 ? n - 2 : 0;
   static const nir_shader_compiler_options options = { 0 };
   nir_builder b = nir_builder_init_simple_shader(info->stage, &options, "device");
   nir_shader *nir = b.shader;
   nir->info.num_ssbos = 2;
   uint8_t bytes[512], expected[512];
   for (unsigned i = 0; i < sizeof(bytes); i++)
      bytes[i] = expected[i] = 0xd0 + i;

   unsigned wanted[2][4] = { 0 }, valid = 0, lost = 0;
   const unsigned access = ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE;
   for (unsigned k = 0; k < 2; k++) {
      const uint32_t start = k ? 0u - width : first * width;
      nir_def *at = nir_imm_int(&b, start);
      nir_def *idx = nir_imm_int(&b, 0);
      if (write) {
         nir_def *v = nir_imm_ivec4_intN(&b, 11, 12, 13, 14, width * 8);
         nir_store_ssbo(&b, v, idx, at, .align_mul = width, .write_mask = 15);
      } else {
         nir_def *v = nir_load_ssbo(&b, 4, width * 8, idx, at, .align_mul = width, .access = access);
         nir_store_ssbo(&b, nir_u2u32(&b, v), nir_imm_int(&b, 1), nir_imm_int(&b, 16 * k),
                        .align_mul = 4, .write_mask = 15);
      }
      for (unsigned i = 0; i < 4; i++) {
         const uint32_t from_word = (off & 3) + start + i * width;
         if (from_word / 4 >= byte_sb.buffer_size / 4) {
            lost++;
            continue;
         }
         const unsigned pos = byte_sb.buffer_offset + from_word;
         const uint32_t value = 11 + i;
         if (write)
            memcpy(expected + pos, &value, width);
         else
            memcpy(&wanted[k][i], bytes + pos, width);
      }
   }
   /* and plainly, the lanes that Metal defines: the last N of the span */
   for (unsigned i = 0; i < 4 && first + i < n; i++) {
      const unsigned pos = off + (first + i) * width;
      uint32_t value = 0;
      memcpy(&value, bytes + pos, width);
      if (!write && wanted[0][i] != value)
         return 1;
      valid++;
   }

   struct air_ssbo_bytes layout;
   char why[128];
   unsigned bad = !prepare_ssbo_bytes(d, nir, info, &layout, why, sizeof(why));
   nir_validate_shader(nir, "device byte addresses");
   nir_lower_mem_access_bit_sizes(nir, &(nir_lower_mem_access_bit_sizes_options){
      .callback = sw_mem_access_size_align, .modes = nir_var_mem_ssbo,
      .may_lower_unaligned_stores_to_atomics = true });
   nir_validate_shader(nir, "device byte dword access");

   for (unsigned round = 0; round < 2; round++) {
      nir_foreach_block(block, b.impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            bool ubo = intr->intrinsic == nir_intrinsic_load_ubo;
            if (round ? intr->intrinsic != nir_intrinsic_load_ssbo : !ubo) continue;
            if (!nir_src_is_const(intr->src[1]) || intr->def.bit_size != 32) {
               bad++;
               continue;
            }
            unsigned offset = nir_src_as_uint(intr->src[1]);
            bad += (offset & 3) || nir_src_as_uint(intr->src[0]) != (ubo ? layout.ubo : 0) ||
                   (!ubo && nir_intrinsic_access(intr) != access);
            b.cursor = nir_before_instr(instr);
            nir_def *v[NIR_MAX_VEC_COMPONENTS];
            for (unsigned i = 0; i < intr->def.num_components; i++) {
               uint32_t x = 0;
               unsigned p = offset + i * 4;
               if (ubo && p < sizeof(byte_cb))
                  x = byte_cb[p / 4];
               else if (!ubo && p < byte_sb.buffer_size)
                  memcpy(&x, bytes + byte_sb.buffer_offset + p, 4);
               else if (ubo)
                  bad++;
               v[i] = nir_imm_int(&b, x);
            }
            nir_def_rewrite_uses(&intr->def, nir_vec(&b, v, intr->def.num_components));
            nir_instr_remove(instr);
         }
      }
      nir_metadata_preserve(b.impl, nir_metadata_none);
      byte_fold(nir);
   }
   unsigned stores = 0, atomics = 0, dropped = 0;
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic) continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_store_ssbo && !write && nir_src_is_const(intr->src[0])) {
            unsigned k = nir_src_as_uint(intr->src[2]) / 16;
            bad += k >= 2 || nir_src_as_uint(intr->src[1]) != 1;
            for (unsigned i = 0; k < 2 && i < 4; i++)
               bad += nir_src_comp_as_uint(intr->src[0], i) != wanted[k][i];
            stores++;
         } else if (intr->intrinsic == nir_intrinsic_ssbo_atomic && write &&
                    nir_src_is_const(intr->src[1]) && nir_src_is_const(intr->src[2])) {
            unsigned p = nir_src_as_uint(intr->src[1]);
            uint32_t x, mask = nir_src_as_uint(intr->src[2]);
            bad += p & 3;
            if (p / 4 >= byte_sb.buffer_size / 4) {
               dropped++;
               continue;
            }
            p += byte_sb.buffer_offset;
            memcpy(&x, bytes + p, 4);
            if (nir_intrinsic_atomic_op(intr) == nir_atomic_op_iand) x &= mask;
            else if (nir_intrinsic_atomic_op(intr) == nir_atomic_op_ior) x |= mask;
            else bad++;
            memcpy(bytes + p, &x, 4);
            atomics++;
         } else {
            bad++;
         }
      }
   }
   bad += write ? atomics != 2 * (8 - lost) || dropped != 2 * lost || (n && !valid) : stores != 2;
   bad += memcmp(bytes, expected, sizeof(bytes)) != 0;
   if (write) write_lanes += 8;
   else read_lanes += 8;
   checked_pairs += atomics / 2;
   if (bad && !byte_errors)
      printf("NIR failure at stage %d width %u write %u len %u off %u: %u\n",
             info->stage, width, write, len, off, bad);
   ralloc_free(nir);
   return bad;
}

/* A byte stream can contain properly aligned atomics, and words read through
 * a byte pointer. Check both atomic forms at slot 30, the packed upper delta
 * word, and a busy UBO slot 0. A load and a store of a uint4 stay one access
 * each. Also check that a uint-only kernel acquires no hidden UBO. */
static int
byte_words(void)
{
   struct rwa_device device = { 0 };
   struct air_resource r[] = {
      { .kind = AIR_RESOURCE_CONSTANT_BUFFER, .argbuf_set = ~0u },
      { .kind = AIR_RESOURCE_DEVICE_BUFFER, .index = 30, .argbuf_set = ~0u },
   };
   struct air_shader_info info = { .resources = r, .num_resources = 2 };
   unsigned bad = 0, checked = 0;
   for (unsigned width = 1; width <= 4; width *= 2) {
      r[1].type_align = width;
      struct air_ctx c = { 0 };
      start_kernel(&c);
      c.nir->info.num_ubos = 1;
      c.nir->info.num_ssbos = 31;
      nir_builder *b = &c.b;
      nir_def *idx = nir_imm_int(b, 30), *x = nir_imm_int(b, 42);
      const unsigned offsets[] = { 4 - width, 8 - width, 16 - width };
      for (unsigned i = 0; i < ARRAY_SIZE(offsets); i++) {
         nir_def *off = nir_imm_int(b, offsets[i]);
         nir_ssbo_atomic(b, 32, idx, off, x, .atomic_op = nir_atomic_op_iadd);
         nir_ssbo_atomic_swap(b, 32, idx, off, x, x, .atomic_op = nir_atomic_op_cmpxchg);
      }
      nir_def *at = nir_imm_int(b, 16 - width);
      nir_def *v = nir_load_ssbo(b, 4, 32, idx, at, .align_mul = 16, .access = ACCESS_NON_WRITEABLE);
      nir_store_ssbo(b, v, idx, at, .align_mul = 16, .write_mask = 15);

      char why[128];
      struct air_ssbo_bytes layout;
      bad += !prepare_ssbo_bytes(&device, c.nir, &info, &layout, why, sizeof(why));
      bad += nir_lower_mem_access_bit_sizes(c.nir, &(nir_lower_mem_access_bit_sizes_options){
         .callback = sw_mem_access_size_align, .modes = nir_var_mem_ssbo,
         .may_lower_unaligned_stores_to_atomics = true });
      nir_validate_shader(c.nir, "words in a device byte stream");
      const bool narrow = width < 4;
      bad += layout.slots != (narrow ? 1u << 30 : 0) || c.nir->info.num_ubos != 1u + narrow ||
             (narrow && layout.ubo != 1);
      uint32_t words[AIR_SSBO_BYTES_WORDS] = { 0 };
      air_set_ssbo_bytes(words, 30, 4 + width);
      unsigned constants = 0;
      nir_foreach_block(block, b->impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_load_ubo) continue;
            unsigned word = nir_src_as_uint(intr->src[1]) / 4;
            bad += nir_src_as_uint(intr->src[0]) != 1 || word >= ARRAY_SIZE(words);
            b->cursor = nir_before_instr(instr);
            nir_def_rewrite_uses(&intr->def, nir_imm_int(b, word < ARRAY_SIZE(words) ? words[word] : 0));
            nir_instr_remove(instr);
            constants++;
         }
      }
      bad += !narrow != !constants;
      nir_metadata_preserve(b->impl, nir_metadata_none);
      byte_fold(c.nir);
      unsigned atomics = 0, loads = 0, stores = 0;
      nir_foreach_block(block, b->impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            const bool store = intr->intrinsic == nir_intrinsic_store_ssbo;
            const nir_src *off = &intr->src[store ? 2 : 1];
            const uint32_t added = narrow ? width : 0;
            if (store || intr->intrinsic == nir_intrinsic_load_ssbo) {
               bad += intr->num_components != 4 || nir_intrinsic_align_mul(intr) != 16 ||
                      (!store && nir_intrinsic_access(intr) != ACCESS_NON_WRITEABLE) ||
                      !nir_src_is_const(*off) || nir_src_as_uint(*off) != 16 - width + added;
               *(store ? &stores : &loads) += 1;
            } else {
               bad += (intr->intrinsic != nir_intrinsic_ssbo_atomic &&
                       intr->intrinsic != nir_intrinsic_ssbo_atomic_swap) || !nir_src_is_const(*off) ||
                      nir_src_as_uint(*off) != offsets[MIN2(atomics / 2, 2)] + added;
               atomics++;
            }
         }
      }
      bad += atomics != 6 || loads != 1 || stores != 1;
      checked += atomics + loads + stores;
      ralloc_free(c.nir);
   }
   printf("NIR: %u atomics and uint4 accesses of byte streams, each still one, uint-only fast path, %u errors\n",
          checked, bad);
   return bad;
}

static int
byte_bindings(void)
{
   struct pipe_screen screen = { .get_name = fd650_name };
   struct pipe_context pipe = { .set_constant_buffer = byte_constant, .set_shader_buffers = byte_storage };
   struct rwa_device d = { .screen = &screen, .pipe = &pipe, .ssbo_offset_align = 64 };
   struct rwa_buffer b = { .device = &d, .res = &storage[0] }, *buffers[] = { &b };
   struct rwa_bindings binds = { .buffers = buffers, .buffer_count = 1 };
   struct rwa_buffer_bind table = { .buffer = &b };
   struct air_resource r = { .argbuf_set = ~0u, .kind = AIR_RESOURCE_DEVICE_BUFFER };
   struct air_shader_info info = { .resources = &r, .num_resources = 1 };
   struct rwa_compute cs = { 0 };
   struct rwa_bound bound = { 0 };
   unsigned refused = 0, accepted = 0, tables = 0, short_views = 0, cases = 0;
   const uint8_t swz[] = { PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W };
   const enum pipe_shader_type stages[] = { PIPE_SHADER_VERTEX, PIPE_SHADER_FRAGMENT, PIPE_SHADER_COMPUTE };
   char why[256];
   device_switches(&d);
   d.bind_filter = true;
   for (unsigned s = 0; s < ARRAY_SIZE(stages); s++)
   for (unsigned width = 1; width <= 2; width++)
   for (unsigned write = 0; write <= 1; write++)
   for (unsigned len = 1; len <= 9; len++)
   for (unsigned off = 0; off <= 7; off++) {
      cases++;
      info.stage = (gl_shader_stage)stages[s];
      table.offset = off;
      b.size = len;
      storage[0].width0 = (len + 3) & ~3u;
      r.type_align = width;
      r.read = !write;
      r.write = write;
      bool ok = !check_bindings(&d, &info, cs.slots, &binds, &table, 1, "bytes", why, sizeof(why));
      if (off > len || off % width) {
         accepted += ok;
         continue;
      }
      byte_cb_count = 0;
      cs.ssbo_bytes.slots = 1;
      if (!ok || bind_stage(&d, stages[s], &info, &cs.ssbo_bytes, cs.own_sampler, cs.compare_sampler, NULL,
                            &binds, &table, 1, "bytes", &bound, true, why, sizeof(why))) {
         refused++;
         continue;
      }
      tables += byte_cb_count != 1 || byte_cb[0] != (off & 3);
      byte_errors += byte_nir(&d, &info, len, off);
      uint32_t desc[FDL6_TEX_CONST_DWORDS];
      fdl6_buffer_view_init(desc, PIPE_FORMAT_R32_UINT, swz, 0x1000 + byte_sb.buffer_offset, byte_sb.buffer_size);
      unsigned base = ((desc[2] >> 16) & 63) * 4;
      short_views += base != (off & ~3u) || base + 4 * desc[1] != storage[0].width0 ||
                     base + byte_sb.buffer_size > storage[0].width0;
   }
   /* The 510-byte ushort stream from metal.read.only, as the member of
    * an argument buffer. Check exact tail reads and masked writes with
    * and without a two-byte slice. Never extend an undersized BO. */
   struct rwa_buffer encoded = { .device = &d, .size = 8 };
   table = (struct rwa_buffer_bind){ .buffer = &encoded };
   b.size = 510;
   storage[0].width0 = 512;
   r.argbuf_set = r.argbuf_id = 0;
   for (unsigned offset = 0; offset <= 2; offset += 2) {
      d.draw_lean = offset != 0;
      byte_errors += !!rwa_argbuf_encode_buffer(&encoded, 0, 0, &b, offset, why, sizeof(why));
      for (unsigned write = 0; write <= 1; write++) {
         r.read = !write;
         r.write = write;
         if (check_bindings(&d, &info, cs.slots, &binds, &table, 1, "member", why, sizeof(why)) ||
             bind_stage(&d, PIPE_SHADER_COMPUTE, &info, &cs.ssbo_bytes, cs.own_sampler, cs.compare_sampler,
                        NULL, &binds, &table, 1, "member", &bound, false, why, sizeof(why))) {
            byte_errors++;
            continue;
         }
         byte_errors += byte_sb.buffer_size != 512 || byte_cb[0] != (offset & 3) ||
                        byte_nir(&d, &info, b.size, offset);
      }
   }
   storage[0].width0 = b.size;
   byte_errors += bind_stage(&d, PIPE_SHADER_COMPUTE, &info, &cs.ssbo_bytes, cs.own_sampler, cs.compare_sampler,
                             NULL, &binds, &table, 1, "member", &bound, false, why, sizeof(why)) ||
                  byte_sb.buffer_offset + byte_sb.buffer_size > storage[0].width0;
   argbuf_forget_all(&encoded);

   printf("device: %u cases, %u legal refused, %u invalid accepted, %u bad ranges, %u short views, %u bind errors\n",
          cases, refused, accepted, tables, short_views, byte_errors);
   printf("NIR: %u read lanes, %u write lanes, %u masked stores\n", read_lanes, write_lanes, checked_pairs);
   return refused || accepted || tables || short_views || byte_errors;
}


int
main(void)
{
   glsl_type_singleton_init_or_ref();
   int rc = ssbo_offsets() | slots() | flat_vertex() | pack_curves(true) | pack_curves(false) | atomic_sub();
   rc |= byte_words();
   rc |= byte_bindings();
   glsl_type_singleton_decref();
   return rc;
}
