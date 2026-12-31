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
       bind_stage(&d, PIPE_SHADER_COMPUTE, &info, cs.own_sampler, cs.compare_sampler, NULL,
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

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   int rc = ssbo_offsets() | slots() | flat_vertex() | pack_curves(true) | pack_curves(false) | atomic_sub();
   glsl_type_singleton_decref();
   return rc;
}
