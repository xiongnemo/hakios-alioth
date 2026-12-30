// Write real fd6 state into a ring in host memory. No GPU or kernel is involved.
#include "fd6_program.cc"
#include "compiler/nir/nir_builder.h"
#include "test_wave.h"
#include <cstdio>

// Fix the BO identities and reservation. Keep SP's actual private-memory
// registers, shader preloads and HLSQ inputs in the comparison.
extern "C" uint32_t fd_bo_size(struct fd_bo *bo) { return bo->size; }
extern "C" void ir3_get_private_mem(struct fd_context *, const struct ir3_shader_variant *) {}
template <chip Chip> void fd6_emit_immediates(const struct ir3_shader_variant *, struct fd_ringbuffer *) {}
static void attached(fd_ringbuffer *, fd_bo *) {}
static void relocate(fd_ringbuffer *ring, const fd_reloc *r) {
   OUT_RING(ring, uint32_t(r->iova));
   OUT_RING(ring, uint32_t(r->iova >> 32));
}

#if WAVE_TRIAL
static void check_proof() {
   for (int i = 0; i <= 10; ++i) {
      nir_shader_compiler_options opt{};
      auto b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &opt, "test");
      switch (i) {
      case 0: nir_load_front_face(&b, 1); break;
      case 1: nir_load_subgroup_size(&b); break;
      case 2: nir_load_subgroup_invocation(&b); break;
      case 3: nir_vote_any(&b, 1, nir_imm_true(&b)); break;
      case 4: nir_shuffle(&b, nir_imm_int(&b, 3), nir_imm_int(&b, 1)); break;
      case 5: nir_quad_swap_horizontal(&b, nir_imm_int(&b, 4)); break;
      case 6: b.shader->info.uses_wide_subgroup_intrinsics = true; break;
      case 7: BITSET_SET(b.shader->info.system_values_read, SYSTEM_VALUE_SUBGROUP_GE_MASK); break;
      case 8: b.shader->info.subgroup_size = SUBGROUP_SIZE_REQUIRE_128; break;
      case 9: nir_elect(&b, 1); break;
      case 10: nir_read_first_invocation(&b, nir_imm_int(&b, 5)); break;
      }
      if (hakios_fs_wave_safe(b.shader) != (i == 0)) abort();
      ralloc_free(b.shader);
   }
}
#endif

template<chip Chip> static void packets(unsigned gpu, unsigned words, unsigned read, unsigned mode)
{
   static struct fd_screen screen{};
   auto *ctx = static_cast<struct fd_context *>(calloc(1, sizeof(struct fd_context)));
   if (!ctx) abort();
   fd_dev_id id{};
   id.chip_id = gpu == 650 ? (2ull << 32 | 0x06050002ull) : gpu == 630 ? 0x06030000ull : 0x07030000ull;
   screen.info = &screen.dev_info;
   screen.dev_info.a6xx.supports_double_threadsize = true;
   screen.dev_info.a6xx.instr_cache_size = 64;
   screen.gpu_id = 0;
   screen.dev_id = &id;
   ctx->screen = &screen;
   fd_bo code{}, storage{};
   code.iova = 0x12340000;
   storage.iova = 0x22340000;
   code.size = 0x100000;
   storage.size = 0x200000;
   ctx->pvtmem[0].per_fiber_size = 512;
   ctx->pvtmem[0].per_sp_size = 65536;
   ctx->pvtmem[0].bo = &storage;
   struct ir3_shader_variant fs{};
   fs.type = mode == 5 ? MESA_SHADER_COMPUTE : mode == 6 ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
   fs.shader_options.api_wavesize = mode == 3 ? IR3_DOUBLE_ONLY : IR3_SINGLE_OR_DOUBLE;
   fs.shader_options.real_wavesize = mode == 4 ? IR3_DOUBLE_ONLY : IR3_SINGLE_OR_DOUBLE;
#if WAVE_TRIAL
   fs.hakios_fs_wave_safe = mode != 2;
#endif
   fs.info.double_threadsize = mode != 1;
   fs.info.max_reg = 5;
   fs.info.max_half_reg = 2;
   fs.instrlen = mode == 7 ? 0 : mode == 8 ? words / 32 + 1 : words / 32;
   fs.info.size = words * 4 + (mode == 9);
   fs.info.sizedwords = mode == 10 ? 250 : uint16_t(words);
   fs.fb_read = read == 1;
   fs.fs.uses_fbfetch_output = read == 2;
   fs.bo = &code;
   fs.pvtmem_size = 512;
   fs.total_in = mode == 11 ? 4 : 0;
   fs.per_samp = mode == 11;
   fs.mergedregs = true;
   fs.early_preamble = true;
   program_builder b{};
   b.ctx = ctx;
   b.fs = &fs;
   uint32_t stream[192]{};
   fd_ringbuffer ring{};
   fd_ringbuffer_funcs funcs{};
   funcs.emit_bo = funcs.assert_attached = attached;
   funcs.emit_reloc = relocate;
   ring.funcs = &funcs;
   ring.cur = ring.start = stream;
   ring.end = stream + ARRAY_SIZE(stream);
   ring.size = sizeof(stream);
   fd6_emit_shader<Chip>(ctx, &ring, &fs);
   if (fs.type == MESA_SHADER_FRAGMENT) emit_fs_inputs<Chip>(&ring, &b);
   if (fs.info.double_threadsize != (mode != 1) || fs.pvtmem_size != 512) abort();
   free(ctx);
   printf("%u %u %u %u", gpu, words, read, mode);
   for (auto p = stream; p < ring.cur; ++p) printf(" %u", *p);
   puts("");
}

int main()
{
   for (const char *a : {"", "metal_fd_fs_wave", "metal_fd_fs_wave=0", "metal_fd_fs_wave=", "metal_fd_fs_wave=03",
                         "xmetal_fd_fs_wave=1", "metal_fd_fs_wave=-1", "metal_fd_fs_wave=1x", "metal_fd_fs_wave=100000",
                         "metal_fd_fs_wave=1 metal_fd_fs_wave=1", "metal_fd_fs_wave=0 metal_fd_fs_wave=3"})
      if (alioth_fs_wave_arg(a)) return 1;
   if (alioth_fs_wave_arg(nullptr) || alioth_fs_wave_arg("x=0\tmetal_fd_fs_wave=256 x=1") != 256 ||
       alioth_fs_wave_arg("metal_fd_fs_wave=99999") != 99999) return 2;
#if WAVE_TRIAL
   check_proof();
#endif
   for (unsigned words : {32u, 256u, 288u, 896u, 65568u})
      for (unsigned read = 0; read < 3; ++read)
         for (unsigned mode = 0; mode < 12; ++mode) {
            packets<A6XX>(650, words, read, mode);
            packets<A6XX>(630, words, read, mode);
            packets<A7XX>(730, words, read, mode);
         }
}
