/* SPDX-License-Identifier: MIT */
/*
 * Device buffers through the whole library: tools/air/isam_*.ll and bytes_wide.ll into air_metal.c, ir3 and freedreno
 * for the A650, and what the GPU is handed at the end, with metal_isam_ssbo=1 and without. The kernel driver is the few
 * functions of libdrm below: buffers in one file, and a submission whose command stream is walked as the command
 * processor would, so that a test can ask
 *
 *   - which loads are isam and which ldib in the instructions at SP_CS_OBJ_START,
 *   - what the descriptor they read through says, at every offset from 0 to 60 bytes,
 *   - which events lie between two dispatches or draws of a batch,
 *   - how many textures and samplers the stage is said to have.
 *
 * No shader runs. What each load returns is worked out from ir3's own last NIR and the descriptor in the GPU's memory:
 * a word inside the descriptor's range is the buffer's, one outside is 0. That is how a buffer descriptor is bounded for
 * both instructions (turnip promises robustBufferAccess2 of the same pair on this GPU); the phone has the last word.
 *
 * usage: isam-host DIR, which tools/air/ci/isam-host.py fills with the modules. It runs this with and without
 * HAKIOS_METAL_ISAM_SSBO=1, and with FD_MESA_DEBUG=gmem for tiles.
 */
#include "air_metal.c"

#include <sys/mman.h>

#include "adreno_common.xml.h"
#include "adreno_pm4.xml.h"
#include "a6xx.xml.h"
#include "drm-uapi/msm_drm.h"
#include "freedreno_resource.h"
#include "ir3/ir3_gallium.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"
#include "ir3-isa.h"

static unsigned errors;

#define CHECK(ok, ...)                                                                                       \
   do {                                                                                                      \
      if (!(ok)) {                                                                                           \
         errors++;                                                                                           \
         printf("FAIL %s:%d: ", __func__, __LINE__);                                                         \
         printf(__VA_ARGS__);                                                                                \
         puts("");                                                                                           \
      }                                                                                                      \
   } while (0)

/* -- the kernel driver -------------------------------------------------- */

#define MEMORY  (768u << 20)
#define IOVA    0x100000000ull       /* above 4 GiB, as msm gives out addresses */

static uint8_t *memory;
static uint64_t memory_used = 4096;
static int memory_fd = -1;
static struct { uint64_t at, size; } bos[65536];
static uint32_t num_bos = 1, fence_seqno;

static void *
gpu(uint64_t iova, uint64_t size)
{
   if (iova < IOVA || iova + size > IOVA + memory_used) {
      printf("FAIL the command stream names %#llx, which is no buffer\n", (unsigned long long)iova);
      exit(1);
   }
   return memory + (iova - IOVA);
}

/* what the command processor is told, in order: a dispatch C, a draw D, a cache flush F, a cache invalidate I, a wait
 * for idle W -- and with a dispatch or draw the registers a test asks about, as they are then */
static struct event {
   char kind;
   uint32_t cs_config, fs_config, vs_config, cs_length;
   uint64_t cs, cs_set;
} events[4096];
static unsigned num_events;
static uint32_t regs[1 << 16];

static void
event(char kind)
{
   CHECK(num_events < ARRAY_SIZE(events), "too many events");
   if (num_events == ARRAY_SIZE(events))
      return;
   const unsigned set = REG_A6XX_SP_CS_BINDLESS_BASE(0);
   events[num_events++] = (struct event){
      .kind = kind,
      .cs_config = regs[REG_A6XX_SP_CS_CONFIG],
      .fs_config = regs[REG_A6XX_SP_FS_CONFIG],
      .vs_config = regs[REG_A6XX_SP_VS_CONFIG],
      .cs_length = regs[REG_A6XX_SP_CS_INSTRLEN],
      .cs = regs[REG_A6XX_SP_CS_OBJ_START] | (uint64_t)regs[REG_A6XX_SP_CS_OBJ_START + 1] << 32,
      .cs_set = (regs[set] & ~3u) | (uint64_t)regs[set + 1] << 32,
   };
}

static void
run(uint64_t iova, uint32_t dwords)
{
   const uint32_t *w = gpu(iova, 4ull * dwords);

   for (uint32_t i = 0; i < dwords;) {
      const uint32_t head = w[i], *p = &w[i + 1];
      uint32_t n;

      if (head >> 28 == 4) {
         n = head & 0x7f;
         for (uint32_t k = 0; k < n; k++)
            regs[((head >> 8) + k) & 0xffff] = p[k];
         i += 1 + n;
         continue;
      }
      if (head >> 28 != 7) {
         CHECK(false, "no packet: %#x", head);
         return;
      }
      n = head & 0x7fff;
      switch (head >> 16 & 0x7f) {
      case CP_INDIRECT_BUFFER:
      case CP_INDIRECT_BUFFER_PFD:
         run(p[0] | (uint64_t)p[1] << 32, p[2] & 0xfffff);
         break;
      case CP_SET_DRAW_STATE:
         /* (run where it is given, without the groups of the binning pass alone: only registers are looked at) */
         for (uint32_t g = 0; g + 3 <= n; g += 3) {
            const uint32_t passes = p[g] & (CP_SET_DRAW_STATE__0_BINNING | CP_SET_DRAW_STATE__0_GMEM |
                                            CP_SET_DRAW_STATE__0_SYSMEM);
            const uint32_t size = p[g] & CP_SET_DRAW_STATE__0_COUNT__MASK;
            if (size && !(p[g] & (CP_SET_DRAW_STATE__0_DISABLE | CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS)) &&
                passes != CP_SET_DRAW_STATE__0_BINNING)
               run(p[g + 1] | (uint64_t)p[g + 2] << 32, size);
         }
         break;
      case CP_EVENT_WRITE:
         if (n == 4)   /* a fence or a seqno, which the driver waits for */
            *(uint32_t *)gpu(p[1] | (uint64_t)p[2] << 32, 4) = p[3];
         if ((p[0] & CP_EVENT_WRITE_0_EVENT__MASK) == CACHE_FLUSH_TS)
            event('F');
         else if ((p[0] & CP_EVENT_WRITE_0_EVENT__MASK) == CACHE_INVALIDATE)
            event('I');
         break;
      case CP_WAIT_FOR_IDLE:
         event('W');
         break;
      case CP_EXEC_CS:
         event('C');
         break;
      case CP_DRAW_INDX_OFFSET:
         event('D');
         break;
      default:
         break;
      }
      i += 1 + n;
   }
}

int
drmOpenWithType(const char *name, const char *busid, int type)
{
   return strcmp(name, "msm") ? -1 : dup(memory_fd);
}

drmVersionPtr
drmGetVersion(int fd)
{
   drmVersionPtr v = calloc(1, sizeof(*v));
   /* (the phone's: tools/mesa/hakios-drm) */
   v->version_major = 1;
   v->version_minor = 7;
   v->name = strdup("msm");
   return v;
}

void
drmFreeVersion(drmVersionPtr v)
{
   free(v->name);
   free(v);
}

int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
   *value = 0;
   return 0;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
   return 0;   /* DRM_IOCTL_GEM_CLOSE: nothing is used again */
}

int
drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size)
{
   switch (index) {
   case DRM_MSM_GET_PARAM: {
      struct drm_msm_param *p = data;
      p->value = p->param == MSM_PARAM_CHIP_ID ? 0x06050002 :   /* and no three-digit number, as on the phone */
                 p->param == MSM_PARAM_GMEM_SIZE ? (1u << 20) + (128u << 10) :
                 p->param == MSM_PARAM_GMEM_BASE ? 0x100000 :
                 p->param == MSM_PARAM_NR_RINGS ? 1 :
                 p->param == MSM_PARAM_MAX_FREQ ? 670000000 : 0;
      return 0;
   }
   case DRM_MSM_GEM_NEW: {
      struct drm_msm_gem_new *p = data;
      const uint64_t want = align64(p->size, 4096);
      if (num_bos == ARRAY_SIZE(bos) || memory_used + want > MEMORY)
         return -ENOMEM;
      bos[num_bos].at = memory_used;
      bos[num_bos].size = p->size;
      memory_used += want;
      p->handle = num_bos++;
      return 0;
   }
   case DRM_MSM_GEM_INFO: {
      struct drm_msm_gem_info *p = data;
      if (p->info == MSM_INFO_GET_OFFSET)
         p->value = bos[p->handle].at;
      else if (p->info == MSM_INFO_GET_IOVA)
         p->value = IOVA + bos[p->handle].at;
      return 0;
   }
   case DRM_MSM_GEM_MADVISE:
      ((struct drm_msm_gem_madvise *)data)->retained = 1;
      return 0;
   case DRM_MSM_GEM_SUBMIT: {
      struct drm_msm_gem_submit *p = data;
      const struct drm_msm_gem_submit_bo *b = (const void *)(uintptr_t)p->bos;
      const struct drm_msm_gem_submit_cmd *c = (const void *)(uintptr_t)p->cmds;
      for (unsigned i = 0; i < p->nr_cmds; i++)
         run(IOVA + bos[b[c[i].submit_idx].handle].at + c[i].submit_offset, c[i].size / 4);
      p->fence = ++fence_seqno;
      return 0;
   }
   default:
      return 0;
   }
}

int
drmCommandWrite(int fd, unsigned long index, void *data, unsigned long size)
{
   return drmCommandWriteRead(fd, index, data, size);
}

/* -- the library -------------------------------------------------------- */

static struct rwa_device *device;
static const char *fixtures;
static bool on;            /* HAKIOS_METAL_ISAM_SSBO=1 */
static char why[512];

static void *
bitcode(const char *name, size_t *size)
{
   char path[1024];
   snprintf(path, sizeof(path), "%s/%s.bc", fixtures, name);
   FILE *f = fopen(path, "rb");
   if (!f) {
      printf("FAIL no %s\n", path);
      exit(1);
   }
   fseek(f, 0, SEEK_END);
   *size = ftell(f);
   rewind(f);
   void *data = malloc(*size);
   if (fread(data, 1, *size, f) != *size)
      exit(1);
   fclose(f);
   return data;
}

static struct rwa_compute *
kernel(const char *name)
{
   size_t size;
   void *bc = bitcode(name, &size);
   struct rwa_compute *c = rwa_compute_create(device, bc, size, NULL, NULL, why, sizeof(why));
   free(bc);
   if (!c) {
      printf("FAIL %s: %s\n", name, why);
      exit(1);
   }
   return c;
}

static struct rwa_buffer *
buffer(size_t size)
{
   struct rwa_buffer *b = rwa_buffer_create(device, size, why, sizeof(why));
   if (!b) {
      printf("FAIL a buffer: %s\n", why);
      exit(1);
   }
   uint8_t *p = rwa_buffer_map(b);
   for (size_t i = 0; i < size; i++)
      p[i] = (uint8_t)(0x21 + 7 * i + (i >> 5));
   memset(p + size, 0xee, -size & 3);   /* the library's own: rwa_buffer_create makes whole words */
   return b;
}

static struct rwa_texture *
texture(unsigned format, unsigned usage, unsigned side)
{
   const struct rwa_texture_shape shape = { .pixel_format = format, .type = 2, .width = side, .height = side,
                                            .depth = 1, .array_length = 1, .mip_levels = 1, .sample_count = 1,
                                            .usage = usage };
   struct rwa_texture *t = rwa_texture_create(device, &shape, why, sizeof(why));
   if (!t) {
      printf("FAIL a texture: %s\n", why);
      exit(1);
   }
   return t;
}

static const unsigned one[3] = { 1, 1, 1 }, group[3] = { 8, 8, 1 };
static struct rwa_texture *out_image, *in_texture;

/* isam_read or isam_full: the input texture is at IN. What the application left at the indices after the kernel's own
 * is at odd places, one past the end: no reason to refuse. */
static void
dispatch_read(struct rwa_compute *c, unsigned in, struct rwa_buffer *const *b, const unsigned *offsets)
{
   struct rwa_texture *textures[31] = { out_image };
   struct rwa_buffer *buffers[6] = { b[0], b[1], b[2], b[0], b[1], b[2] };
   struct rwa_buffer_bind table[6];
   textures[in] = in_texture;
   for (unsigned i = 0; i < 6; i++)
      table[i] = (struct rwa_buffer_bind){ .buffer = buffers[i],
                                           .offset = i < 3 ? offsets[i] : i < 5 ? 2 * i + 1 : (1u << 20) + 1 };
   const struct rwa_bindings binds = { .buffers = buffers, .buffer_count = 6, .textures = textures,
                                       .texture_count = in + 1 };
   CHECK(!rwa_dispatch_buffers(c, &binds, table, 6, one, group, why, sizeof(why)), "%s", why);
}

static void
dispatch_write(struct rwa_compute *c, struct rwa_buffer *b)
{
   const struct rwa_bindings binds = { .buffers = &b, .buffer_count = 1 };
   CHECK(!rwa_dispatch_buffers(c, &binds, NULL, 0, one, group, why, sizeof(why)), "%s", why);
}

static void
finish(void)
{
   CHECK(!rwa_finish(device, why, sizeof(why)), "%s", why);
}

/* the N-th dispatch or draw since num_events was 0, and what is between it and the one before in BETWEEN */
static const struct event *
launch(char kind, unsigned n, char *between, size_t size)
{
   size_t len = 0;
   for (unsigned i = 0; i < num_events; i++) {
      if (events[i].kind != kind) {
         if (between && len + 1 < size)
            between[len++] = events[i].kind;
         continue;
      }
      if (between)
         between[len] = '\0';
      if (!n--)
         return &events[i];
      len = 0;
   }
   printf("FAIL no such launch\n");
   exit(1);
}

static unsigned
launches(char kind)
{
   unsigned n = 0;
   for (unsigned i = 0; i < num_events; i++)
      n += events[i].kind == kind;
   return n;
}

static bool
flushed(const char *between)
{
   const char *f = strchr(between, 'F');
   const char *i = f ? strchr(f, 'I') : NULL;
   return i && strchr(i, 'W');
}

/* -- what the loads return ---------------------------------------------- */

/* A buffer descriptor as both instructions see it: FMT6_32_UINT, one component, a count of texels in WIDTH and HEIGHT,
 * a base aligned to 64 bytes and the texels to skip from it (fdl6_buffer_view_init). */
static uint32_t
texel(const uint32_t *d, uint32_t index)
{
   const uint32_t count = d[1] & 0x3fffffff;
   const uint64_t base = d[4] | (uint64_t)(d[5] & A6XX_TEX_CONST_5_BASE_HI__MASK) << 32;
   const uint32_t skip = (d[2] & A6XX_TEX_CONST_2_STARTOFFSETTEXELS__MASK) >> A6XX_TEX_CONST_2_STARTOFFSETTEXELS__SHIFT;
   return index < count ? *(const uint32_t *)gpu(base + 4ull * (skip + index), 4) : 0;
}

static bool
place_thread(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   b->cursor = nir_before_instr(&in->instr);
   nir_def *v;
   switch (in->intrinsic) {
   case nir_intrinsic_load_local_invocation_id:
      v = nir_imm_ivec3(b, *(const int *)data, 0, 0);
      break;
   case nir_intrinsic_load_workgroup_id:
   case nir_intrinsic_load_base_workgroup_id:
      v = nir_imm_ivec3(b, 0, 0, 0);
      break;
   default:
      return false;
   }
   nir_def_replace(&in->def, v);
   return true;
}

struct memory_view {
   const uint32_t *set;      /* the stage's descriptor set */
   const uint32_t *words;    /* the driver's constants of air_ssbo_bytes.h, */
   unsigned ubo;             /* ... bound here */
   unsigned isam, ldib;      /* loads, by the instruction ir3 makes of them */
};

static bool
load_memory(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct memory_view *m = data;
   nir_def *v[4];
   b->cursor = nir_before_instr(&in->instr);
   if (in->intrinsic == nir_intrinsic_load_ubo_vec4) {
      const unsigned at = 4 * (nir_intrinsic_base(in) + nir_src_as_uint(in->src[1])) + nir_intrinsic_component(in);
      CHECK(nir_src_as_uint(in->src[0]) == m->ubo && at + in->num_components <= AIR_SSBO_BYTES_WORDS, "constants");
      for (unsigned i = 0; i < in->num_components; i++)
         v[i] = nir_imm_int(b, m->words[at + i]);
   } else if (in->intrinsic == nir_intrinsic_load_ssbo_ir3) {
      const nir_intrinsic_instr *slot = ir3_bindless_resource(in->src[0]);
      CHECK(slot && nir_intrinsic_desc_set(slot) == 0 && in->def.bit_size == 32, "not a word of a bindless buffer");
      if (!slot || !nir_src_is_const(in->src[2]))
         return false;   /* its address comes from the constants above: the next time round */
      /* (ir3_compiler_nir.c emit_intrinsic_load_ssbo) */
      const bool isam = (nir_intrinsic_access(in) & ACCESS_CAN_REORDER) && in->num_components == 1;
      m->isam += isam;
      m->ldib += !isam;
      const uint32_t *d = m->set + 16 * nir_src_as_uint(slot->src[0]);
      for (unsigned i = 0; i < in->num_components; i++)
         v[i] = nir_imm_int(b, texel(d, nir_src_as_uint(in->src[2]) + i));
   } else {
      return false;
   }
   nir_def_replace(&in->def, nir_vec(b, v, in->num_components));
   return true;
}

/* isam_read at gid.x = X: the three numbers it writes to its image */
static void
evaluate(struct rwa_compute *c, const struct event *e, uint32_t x, struct memory_view *m, uint32_t out[3])
{
   const unsigned none[AIR_TG_BUFFERS] = { 0 }, *ends;
   /* (fd6_compute.h: struct fd6_compute_state's first two) */
   struct { struct ir3_shader_state *hwcso; struct ir3_shader_variant *v; } *state =
      compute_state_for(c, group, none, &ends, why, sizeof(why));
   struct ir3_shader *shader = ir3_get_shader(state->hwcso);
   nir_shader *nir = nir_shader_clone(NULL, shader->nir);
   struct ir3_shader_variant *v = ralloc(nir, struct ir3_shader_variant);

   nir_shader_intrinsics_pass(nir, place_thread, nir_metadata_control_flow, &x);
   *v = *state->v;
   v->const_state = rzalloc(v, struct ir3_const_state);
   const enum ir3_shader_debug debug = ir3_shader_debug;
   ir3_shader_debug |= IR3_DBG_NOPREAMBLE | IR3_DBG_NOUBOOPT;   /* everything in one place, for the folding */
   ir3_nir_lower_variant(v, &shader->options.nir_options, nir);
   ir3_shader_debug = debug;

   m->set = gpu(e->cs_set, 64 * 64);
   m->words = device->ssbo_words[2];
   m->ubo = c->ssbo_bytes.ubo;
   m->isam = m->ldib = 0;
   bool progress;
   do {
      progress = nir_opt_constant_folding(nir) | nir_copy_prop(nir) | nir_opt_dce(nir);
      progress |= nir_shader_intrinsics_pass(nir, load_memory, nir_metadata_control_flow, m);
   } while (progress);

   unsigned stores = 0;
   nir_foreach_block(block, nir_shader_get_entrypoint(nir)) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic != nir_intrinsic_image_store && in->intrinsic != nir_intrinsic_bindless_image_store)
            continue;
         stores++;
         for (unsigned i = 0; i < 3; i++) {
            nir_scalar s = nir_scalar_resolved(in->src[3].ssa, i);
            CHECK(nir_scalar_is_const(s), "component %u did not fold", i);
            out[i] = nir_scalar_is_const(s) ? nir_scalar_as_uint(s) : 0xdeadbeef;
         }
      }
   }
   CHECK(stores == 1, "%u image stores", stores);
   ralloc_free(nir);
}

/* -- the tests ---------------------------------------------------------- */

struct counts {
   unsigned isam, ldib, stib, atomics, textures;
};

/* the instructions of a dispatch, as the GPU gets them: reads of buffers by isam (bindless, so without a texture
 * slot) and by ldib, and its other accesses */
static struct counts
instructions(const struct event *e)
{
   struct counts n = { 0 };
   char *text = NULL;
   size_t size = 0;
   FILE *f = open_memstream(&text, &size);
   const struct isa_decode_options options = { .gpu_id = 650 };
   ir3_isa_disasm(gpu(e->cs, 128 * e->cs_length), 128 * e->cs_length, f, &options);
   fclose(f);
   if (getenv("ISAM_HOST_TEXT"))
      printf("%s\n", text);
   for (char *line = strtok(text, "\n"); line && !strstr(line, "end"); line = strtok(NULL, "\n")) {
      n.isam += strstr(line, "isam.base0") != NULL;
      n.textures += strstr(line, "isam") != NULL && strstr(line, "isam.base0") == NULL;
      n.ldib += strstr(line, "ldib") != NULL;
      n.stib += strstr(line, "stib.b.untyped") != NULL;   /* (an image store is typed) */
      n.atomics += strstr(line, "atomic") != NULL;
   }
   free(text);
   return n;
}

static void
offsets(void)
{
   struct rwa_compute *c = kernel("isam_read");
   /* the last word is whole, the last half and byte are in the middle of a word */
   const unsigned sizes[3] = { 200, 250, 131 };
   struct rwa_buffer *b[3] = { buffer(sizes[0]), buffer(sizes[1]), buffer(sizes[2]) };
   unsigned values = 0, padding = 0, zeros = 0;

   for (unsigned off = 0; off <= 60; off++) {
      const unsigned at[3] = { off & ~3u, off & ~1u, off };
      num_events = 0;
      dispatch_read(c, 1, b, at);
      const struct event *e = launch('C', 0, NULL, 0);

      const struct counts n = instructions(e);
      CHECK(n.isam == (on ? 2 : 0) && n.ldib == (on ? 1 : 3) && n.textures == 1,
            "offset %u: %u isam of a buffer, %u ldib, %u isam of a texture", off, n.isam, n.ldib, n.textures);
      CHECK(!(e->cs_config & A6XX_SP_CS_CONFIG_BINDLESS_TEX) == !on, "SP_CS_CONFIG %#x", e->cs_config);

      const uint32_t *set = gpu(e->cs_set, 64 * 64);
      for (unsigned i = 0; i < 3; i++) {
         const uint32_t *d = set + 16 * i;
         const uint64_t start = fd_bo_get_iova(fd_resource(b[i]->res)->bo) + (at[i] & ~3u);
         const uint64_t base = d[4] | (uint64_t)(d[5] & A6XX_TEX_CONST_5_BASE_HI__MASK) << 32;
         const uint32_t skip = (d[2] & A6XX_TEX_CONST_2_STARTOFFSETTEXELS__MASK) >>
                               A6XX_TEX_CONST_2_STARTOFFSETTEXELS__SHIFT;
         CHECK((d[0] & A6XX_TEX_CONST_0_FMT__MASK) == A6XX_TEX_CONST_0_FMT(FMT6_32_UINT) &&
                  (d[2] & A6XX_TEX_CONST_2_TYPE__MASK) >> A6XX_TEX_CONST_2_TYPE__SHIFT == A6XX_TEX_BUFFER &&
                  !(base & 63) && base + 4 * skip == start &&
                  (d[1] & 0x3fffffff) == (ALIGN_POT(sizes[i], 4) - (at[i] & ~3u)) / 4,
               "offset %u, buffer %u: %08x %08x %08x %08x %08x %08x", off, i, d[0], d[1], d[2], d[3], d[4], d[5]);
      }

      const uint32_t edge[] = { 0, 1, 2, 3, 0x3fffffff, 0x40000000, 0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff };
      for (unsigned i = 0; i < ARRAY_SIZE(edge) + 15; i++) {
         /* the last three of each buffer, and the two after it */
         const unsigned k = (i - ARRAY_SIZE(edge)) / 5, last = (i - ARRAY_SIZE(edge)) % 5;
         const uint32_t x = i < ARRAY_SIZE(edge) ? edge[i] : ((sizes[k] - at[k]) >> (2 - k)) + last - 3;
         uint32_t got[3];
         struct memory_view m = { 0 };
         evaluate(c, e, x, &m, got);
         CHECK(m.isam == n.isam && m.ldib == n.ldib, "the NIR has %u isam and %u ldib", m.isam, m.ldib);
         for (unsigned k = 0; k < 3; k++) {
            const unsigned width = 4 >> k;
            const uint8_t *mem = rwa_buffer_map(b[k]);
            const uint32_t byte = x * width;             /* a 32-bit address, which wraps */
            const uint32_t from = (at[k] & 3) + byte;    /* ... from the descriptor's first word */
            uint32_t want = 0;
            if (from / 4 < (ALIGN_POT(sizes[k], 4) - (at[k] & ~3u)) / 4)
               memcpy(&want, mem + (at[k] & ~3u) + from, width);
            else
               zeros++;
            CHECK(got[k] == want, "offset %u, index %#x, %u-byte: %#x, not %#x", off, x, width, got[k], want);
            /* and plainly: what Metal defines is the buffer's own */
            if (x < (sizes[k] - at[k]) / width) {
               want = 0;
               memcpy(&want, mem + at[k] + x * width, width);
               CHECK(got[k] == want, "offset %u, element %u, %u-byte: %#x, not %#x", off, x, width, got[k], want);
               values++;
            } else if (from / 4 < (ALIGN_POT(sizes[k], 4) - (at[k] & ~3u)) / 4) {
               padding++;
            }
         }
      }
   }
   printf("offsets 0 to 60: %u numbers right, %u past the descriptor zero, %u undefined and inside it, %s\n", values,
          zeros, padding, on ? "words and halves by isam" : "all by ldib");
   for (unsigned i = 0; i < 3; i++)
      rwa_buffer_destroy(b[i]);
   rwa_compute_destroy(c);
}

/* with the last of the 31 textures of a kernel taken, a buffer read through the texture cache needs none of them */
static void
full_table(void)
{
   struct rwa_compute *c = kernel("isam_full");
   struct rwa_buffer *b[3] = { buffer(64), buffer(64), buffer(64) };
   num_events = 0;
   dispatch_read(c, 30, b, (const unsigned[3]){ 0, 2, 1 });
   const struct event *e = launch('C', 0, NULL, 0);
   const struct counts n = instructions(e);
   const unsigned ntex = (e->cs_config & A6XX_SP_CS_CONFIG_NTEX__MASK) >> A6XX_SP_CS_CONFIG_NTEX__SHIFT;
   const unsigned nsamp = (e->cs_config & A6XX_SP_CS_CONFIG_NSAMP__MASK) >> A6XX_SP_CS_CONFIG_NSAMP__SHIFT;
   /* 31 textures and the one image ir3 counts with them, whether buffers are sampled or not */
   CHECK(ntex == 32 && nsamp <= 16, "%u textures, %u samplers", ntex, nsamp);
   CHECK(n.isam == (on ? 2 : 0) && n.ldib == (on ? 1 : 3) && n.textures == 1, "%u isam, %u ldib, %u texture reads",
         n.isam, n.ldib, n.textures);
   printf("a full table: %u textures, %u samplers, %u buffer reads by isam\n", ntex, nsamp, n.isam);
   for (unsigned i = 0; i < 3; i++)
      rwa_buffer_destroy(b[i]);
   rwa_compute_destroy(c);
}

/* four words through a pointer to bytes, wherever they are bound: one load and one store (air_ssbo_bytes.h) */
static void
wide(void)
{
   struct rwa_compute *c = kernel("bytes_wide");
   struct rwa_buffer *b = buffer(1024 + 1);
   const struct rwa_bindings binds = { .buffers = &b, .buffer_count = 1 };
   const struct rwa_buffer_bind table = { .buffer = b, .offset = 16 };
   num_events = 0;
   CHECK(!rwa_dispatch_buffers(c, &binds, &table, 1, one, group, why, sizeof(why)), "%s", why);
   const struct counts n = instructions(launch('C', 0, NULL, 0));
   CHECK(n.isam == 0 && n.ldib == 1 && n.stib == 1 && n.atomics == 0,
         "a uint4 through a uchar pointer: %u isam, %u ldib, %u stib, %u atomics", n.isam, n.ldib, n.stib, n.atomics);
   printf("a uint4 through a uchar pointer: %u ldib, %u stib, %u atomics\n", n.ldib, n.stib, n.atomics);
   rwa_buffer_destroy(b);
   rwa_compute_destroy(c);
}

/* Modules that read one table in different ways (isam-host.py reads_of): with the switch on, the loads are isam where
 * that costs nothing and the whole program is the one made with the switch off where it does (ir3_isam_costs_more).
 * The programs' sums go to isam-host.py, which compares the two runs. */
static void
choices(void)
{
   static const struct { const char *name; bool isam; const char *what; } reads[] = {
      { "isam_loop", true, "one read in a loop" },
      { "isam_few", true, "eight scattered words" },
      { "isam_rows", false, "four words side by side, one ldib" },
      { "isam_waves", false, "36 scattered words, fewer waves" },
      { "isam_spill", false, "64 pairs, private memory" },
   };
   struct rwa_buffer *b = buffer(4096 * 8);
   for (unsigned i = 0; i < ARRAY_SIZE(reads); i++) {
      struct rwa_compute *c = kernel(reads[i].name);
      const struct rwa_bindings binds = { .buffers = &b, .buffer_count = 1, .textures = &out_image, .texture_count = 1 };
      num_events = 0;
      CHECK(!rwa_dispatch_buffers(c, &binds, NULL, 0, one, group, why, sizeof(why)), "%s", why);
      const struct event *e = launch('C', 0, NULL, 0);
      const struct counts n = instructions(e);
      const bool isam = on && reads[i].isam;
      CHECK((n.isam != 0) == isam && (n.ldib != 0) == !isam, "%s: %u isam, %u ldib", reads[i].what, n.isam, n.ldib);
      CHECK(!(e->cs_config & A6XX_SP_CS_CONFIG_BINDLESS_TEX) == !isam, "SP_CS_CONFIG %#x", e->cs_config);
      printf("program %s %08x: %s: %u isam, %u ldib\n", reads[i].name,
             util_hash_crc32(gpu(e->cs, 128 * e->cs_length), 128 * e->cs_length), reads[i].what, n.isam, n.ldib);
      rwa_compute_destroy(c);
   }
   rwa_buffer_destroy(b);
}

/* dispatches of one batch, as a command buffer's are (rwa_device_set_deferred) */
static void
compute_batch(void)
{
   struct rwa_compute *read = kernel("isam_read"), *write = kernel("isam_write");
   struct rwa_buffer *b[3] = { buffer(256), buffer(256), buffer(256) };
   const unsigned zero[3] = { 0 };
   char between[64];

   rwa_device_set_deferred(device, 1);
   num_events = 0;
   dispatch_write(write, b[0]);
   dispatch_write(write, b[0]);
   dispatch_read(read, 1, b, zero);
   dispatch_read(read, 1, b, zero);
   dispatch_write(write, b[0]);
   CHECK(num_events == 0, "the batch went early");
   finish();
   CHECK(launches('C') == 5, "%u dispatches", launches('C'));
   launch('C', 1, between, sizeof(between));
   CHECK(!strpbrk(between, "FI"), "two writers: %s", between);
   launch('C', 2, between, sizeof(between));
   CHECK(flushed(between) == on, "a reader after a writer: '%s'", between);
   /* (the first reader wrote its image, which may be the same memory) */
   launch('C', 3, between, sizeof(between));
   CHECK(flushed(between) == on, "a reader after an image store: '%s'", between);
   launch('C', 4, between, sizeof(between));
   CHECK(!strpbrk(between, "FI"), "a writer after a reader: %s", between);

   /* the first of the next batch: nothing to wait for but what every batch starts with */
   num_events = 0;
   dispatch_read(read, 1, b, zero);
   finish();
   launch('C', 0, between, sizeof(between));
   CHECK(strchr(between, 'I') && !strchr(between, 'F'), "the first of a batch: '%s'", between);
   printf("dispatches: %s\n", on ? "flush, invalidate and wait before a reader, after any shader that writes" :
                                   "no barrier added");
   rwa_device_set_deferred(device, 0);
   for (unsigned i = 0; i < 3; i++)
      rwa_buffer_destroy(b[i]);
   rwa_compute_destroy(read);
   rwa_compute_destroy(write);
}

static struct rwa_render *
pipeline(const char *vertex, const char *fragment)
{
   const struct rwa_render_shape shape = { .color_format = { 70 }, .color_count = 1, .sample_count = 1 };
   size_t vsize = 0, fsize;
   void *vs = vertex ? bitcode(vertex, &vsize) : NULL, *fs = bitcode(fragment, &fsize);
   struct rwa_render *r =
      rwa_render_create(device, vs, vsize, NULL, fs, fsize, NULL, &shape, NULL, why, sizeof(why));
   free(vs);
   free(fs);
   if (!r) {
      printf("FAIL %s: %s\n", fragment, why);
      exit(1);
   }
   return r;
}

static void
draw(struct rwa_render *r, struct rwa_texture *target, struct rwa_buffer *b, bool clear)
{
   static const float black[4];
   struct rwa_texture *textures[16] = { [15] = in_texture };
   /* (and a buffer neither stage declares, at an odd place) */
   struct rwa_buffer *buffers[2] = { b, b };
   const struct rwa_buffer_bind table[2] = { { .buffer = b }, { .buffer = b, .offset = 3 } };
   const struct rwa_draw d = {
      .color = &target, .color_count = 1, .clear_color = clear ? black : NULL,
      .vertex = { .buffers = buffers, .buffer_count = 2 },
      .fragment = { .buffers = buffers, .buffer_count = 2, .textures = textures, .texture_count = 16 },
      .vertex_buffer_table = table, .vertex_buffer_table_count = 2,
      .fragment_buffer_table = table, .fragment_buffer_table_count = 2,
      .primitive = 4, .vertex_count = 4, .keep_bound = 1,
   };
   CHECK(!rwa_render_draw(r, &d, why, sizeof(why)), "%s", why);
}

/* Draws of one pass. Each pass over the target (binning, every tile) runs them all: PAIR draws a pass, and what lies
 * before the last of each must be (or hold no) flush and invalidate. */
static void
check_draws(const char *what, unsigned pass, bool want)
{
   const unsigned n = launches('D');
   char between[256];
   CHECK(n && n % pass == 0, "%s: %u draws", what, n);
   for (unsigned i = pass - 1; i < n; i += pass) {
      launch('D', i, between, sizeof(between));
      CHECK(want ? flushed(between) : !strpbrk(between, "FI"), "%s: '%s'", what, between);
   }
}

static void
render_batch(void)
{
   struct rwa_render *read = pipeline(NULL, "isam_read_fs"), *write = pipeline(NULL, "isam_write_fs"),
                     *pull = pipeline("isam_read_vs", "isam_write_fs"), *both = pipeline("isam_read_vs", "isam_read_fs");
   struct rwa_compute *other = kernel("isam_write");
   struct rwa_buffer *b = buffer(4096), *unrelated = buffer(4096);
   struct rwa_texture *target = texture(70, 1 | 4, 1024);   /* (more than a tile) */

   rwa_device_set_deferred(device, 1);
   num_events = 0;
   draw(read, target, b, true);
   draw(read, target, b, false);
   finish();
   check_draws("two fragment stages that read", 2, false);
   const struct event *e = launch('D', 0, NULL, 0);
   const unsigned ntex = (e->fs_config & A6XX_SP_FS_CONFIG_NTEX__MASK) >> A6XX_SP_FS_CONFIG_NTEX__SHIFT;
   CHECK(ntex == 16 && !(e->fs_config & A6XX_SP_FS_CONFIG_BINDLESS_TEX) == !on, "SP_FS_CONFIG %#x", e->fs_config);

   num_events = 0;
   draw(write, target, b, true);
   draw(read, target, b, false);
   finish();
   check_draws("a fragment stage that reads after one that writes", 2, on);

   num_events = 0;
   draw(write, target, b, true);
   draw(pull, target, b, false);
   finish();
   check_draws("a vertex stage that reads after a fragment stage that writes", 2, on);
   e = launch('D', 1, NULL, 0);
   CHECK(!(e->vs_config & A6XX_SP_VS_CONFIG_BINDLESS_TEX) == !on, "SP_VS_CONFIG %#x", e->vs_config);

   /* Gallium's memory_barrier() would go to the dispatch's batch here (fd6_barrier.cc add_flushes) */
   num_events = 0;
   draw(write, target, b, true);
   dispatch_write(other, unrelated);
   draw(both, target, b, false);
   finish();
   check_draws("a reader after a writer, a dispatch between them", 2, on);

   num_events = 0;
   draw(write, target, b, true);
   draw(write, target, b, false);
   finish();
   check_draws("two fragment stages that write", 2, false);
   printf("draws, %u passes over the target: %s\n", launches('D') / 2,
          on ? "the same between them, for vertex and fragment stages" : "no barrier added");

   rwa_device_set_deferred(device, 0);
   rwa_render_destroy(read);
   rwa_render_destroy(write);
   rwa_render_destroy(pull);
   rwa_render_destroy(both);
   rwa_compute_destroy(other);
   rwa_buffer_destroy(b);
   rwa_buffer_destroy(unrelated);
   rwa_texture_destroy(target);
}

int
main(int argc, char **argv)
{
   if (argc != 2)
      return 2;
   fixtures = argv[1];
   const char *e = getenv("HAKIOS_METAL_ISAM_SSBO");
   on = e && e[0] == '1';

   FILE *f = tmpfile();
   memory_fd = f ? fileno(f) : -1;
   if (memory_fd < 0 || ftruncate(memory_fd, MEMORY) ||
       (memory = mmap(NULL, MEMORY, PROT_READ | PROT_WRITE, MAP_SHARED, memory_fd, 0)) == MAP_FAILED) {
      perror("isam-host: the GPU's memory");
      return 2;
   }

   device = rwa_device_open(why, sizeof(why));
   if (!device) {
      printf("FAIL %s\n", why);
      return 1;
   }
   CHECK(!strcmp(device->screen->get_name(device->screen), "FD650"), "%s", device->screen->get_name(device->screen));
   out_image = texture(123, 1 | 2, 64);   /* MTLPixelFormatRGBA32Uint, ShaderRead | ShaderWrite */
   in_texture = texture(123, 1, 64);

   offsets();
   full_table();
   wide();
   choices();
   compute_batch();
   rwa_texture_destroy(in_texture);
   in_texture = texture(125, 1, 64);      /* MTLPixelFormatRGBA32Float */
   render_batch();

   rwa_texture_destroy(in_texture);
   rwa_texture_destroy(out_image);
   printf("isam-host: metal_isam_ssbo=%d, %u errors\n", on, errors);
   return errors != 0;
}
