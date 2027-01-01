/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * libredwoodair: air_run's compute path, as a library a Metal driver calls.
 *
 * The contract is air_metal.h and nothing else -- no NIR, no Gallium, no ir3 in the
 * caller's view -- because the Metal side (userland/src/redwoodmetal.m) must not grow a
 * dependency on Mesa's headers and this side must stay free to change how it compiles.
 *
 * Almost everything here is lifted from air_run.c (tools/mesa/air/air_run.c), which has
 * done all of it as a test program since the GPU first took work: the screen, the
 * translation, the compute state, the grid and the fence. The comments that say *why*
 * came with the code and are kept, because every one of them is a mistake someone
 * already made. What stayed in air_run is what makes it a harness and not a driver:
 * filling buffers with a pattern so a wrong offset shows, binding a texture to every
 * slot, printing the result, --zero/--ones, drawing a quad.
 *
 * What a driver gets that air_run does not: failure as a sentence rather than a line on
 * stdout. A library in another process's address space must not print; it also must not
 * return a code nobody can read out loud, because the caller's next move is to put the
 * reason in an NSError that an application will show a person.
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

#include "nir.h"
#include "nir_builder.h"
#include "nir_air.h"
#include "air_ssbo_bytes.h"

#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/blend.h"
#include "target-helpers/inline_sw_helper.h"
#include "null/null_sw_winsys.h"
#ifdef GALLIUM_FREEDRENO
#include "freedreno/drm/freedreno_drm_public.h"
/* Private freedreno helpers for split Z/S; the resource owns the returned plane. */
struct pipe_resource *fd_resource_stencil_blit_plane(struct pipe_resource *prsc);
bool fd_blit(struct pipe_context *pipe, const struct pipe_blit_info *blit);
#ifdef __APPLE__
#include "freedreno/freedreno_fence.h"  /* (2026-12-22: rwa_fence_wait_times reads the kernel's fence number) */
#endif
/* (11-18) freedreno's ir3_gallium.h's, declared here (its header wants src/freedreno on the include path): a shader
 * state's initial-variant compile waited for, on its fence; the threaded context calls it from the app's thread */
struct ir3_shader;
struct ir3_shader_state;
struct ir3_shader *ir3_get_shader(struct ir3_shader_state *hwcso);
/* for rwa_texture_from_surface: a resource over memory somebody else allocated is a
 * winsys_handle, and the one modifier an IOSurface of this port's kernel can carry is
 * linear (MINISURF has no tiling and no compression at all). */
#include "frontend/winsys_handle.h"
#include "drm-uapi/drm_fourcc.h"
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include <xf86drm.h>
#endif
#include "util/format/u_format.h"
#include "util/half_float.h"
#include "util/u_inlines.h"
#include "util/u_surface.h"
#include "util/u_sampler.h"
#include "util/u_debug.h"
#include "util/os_time.h"
#include "util/blob.h"
#include "util/crc32.h"
#include "util/disk_cache.h"
#include "util/mesa-sha1.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include "util/u_gen_mipmap.h"

/* Two seconds, the same wait air_run uses, and for the same reason: a dispatch nobody
 * waited for is not a result, and on this GPU one timeout wedges the core for the rest
 * of the boot, so every later dispatch would be vacuous too (docs/air.md section 5).
 */
#define RWA_FENCE_TIMEOUT_NS 2000000000ull

/* FD650 compute may use 31 sampler views. Sampler states, image
 * bindings and graphics stages retain the existing 16-slot limit. */
#define RWA_MAX_TEXTURES AIR_MAX_IMAGES
#define RWA_COMPUTE_VIEWS 31

struct rwa_device {
   struct pipe_screen *screen;
   struct pipe_context *pipe;

   /* NIR's options for this screen, asked once: the translator needs them to know what
    * the consumer can be handed (what it may leave for the backend to lower).
    */
   const struct nir_shader_compiler_options *nir_options;

   /* what the screen says about dispatching, read once (see rwa_device_open) */
   unsigned max_threads_per_group;
   unsigned thread_execution_width;

   /* (the K40's) rwa_device_set_deferred: a dispatch is not waited for; the caller's
    * rwa_flush / rwa_fence_wait or rwa_finish says when it is done
    */
   bool deferred;

   /* (the K40's) rwa_device_set_index_walk: an indexed draw's indices walked on the processor
    * for their smallest and largest (index_range) -- off by default since 2026-11-13, see there
    */
   bool index_walk;

   /* (the K40's) the blend colour last given to the context: set again only when a draw's
    * differs, since freedreno builds a state object for every change (fd6 build_blend_color)
    */
   float blend_color[4];
   bool blend_color_set;

   /* (the K40's, 11-16) what rwa_render_draw bound last, so that a draw binds only what differs: freedreno marks a
    * state dirty at EVERY bind (fd_*_state_bind), and each draw re-emitted program, blend, depth/stencil, rasterizer,
    * vertex state, viewport and stencil reference although a pass's draws mostly share them. Cleared (all rebound at
    * the next draw) whenever a pipeline or a depth/stencil state is destroyed -- a freed state's address may come back
    * as a new one. freedreno re-emits everything at the start of a batch by itself, so a skipped bind never leaves a
    * new batch without its state.
    */
   struct {
      void *blend, *dsa, *rast, *vs, *fs, *velem;
      struct pipe_viewport_state viewport;
      struct pipe_stencil_ref stencil_ref;
      bool viewport_set, stencil_ref_set;
   } bound;

   /* (the K40's, 11-16) the sampler views and sampler states left bound by keep_bound draws, fragment stage [0] and
    * vertex stage [1]: a draw that binds the same ones binds nothing, where every draw bound them and unbound them
    * again (freedreno re-emitting the stage's textures each time). What is left bound here is taken out of the context
    * before any of it can be destroyed -- rwa_texture_destroy, rwa_texture_swizzle, rwa_sampler_destroy,
    * rwa_render_destroy, rwa_device_close (kept_drop): a sampler state is not reference-counted and a view's
    * destruction under a bound context is the trap unbind_stage was written against. */
   struct {
      struct pipe_sampler_view *views[RWA_MAX_TEXTURES];
      void *samplers[RWA_MAX_TEXTURES];
      unsigned num_views, num_samplers;
      /* (2026-12-10, W11 A2) HAKIOS_METAL_DRAW_LEAN=1: the images too (the context holds a reference on each one's
       * resource, so a destroyed texture's resource cannot come back at the same address while it is kept) */
      struct pipe_image_view images[RWA_MAX_TEXTURES];
      unsigned num_images;
   } kept[2];

   /* (12-09) SOFTWARE SCREENS ONLY: the samplers bind_stage last bound for a fragment stage, which a draw's
    * framebuffer-fetch copies bind again from unit 0 with theirs after them -- the draw module's polygon-stipple
    * stage wraps softpipe's bind_sampler_states and asserts that every bind starts at 0 */
   void *sw_frag_samplers[RWA_MAX_TEXTURES];

   /* (the K40's, 11-16) rwa_device_set_lock: the caller's lock around every call into this library, let go while a
    * module is translated (AIR -> NIR touches no Gallium state and keeps none of its own) and, from 11-17, while a render
    * pipeline's two shader stages are made (rwa_render_create says why that is safe); taken again before its other
    * states are made */
   void (*lock)(void *);
   void (*unlock)(void *);
   void *lock_context;

   /* (the K40's, 11-17) where a render pipeline's making goes, summed until rwa_device_pipeline_times takes them:
    * [0] pipelines, [1] AIR -> NIR of both stages, [2] the two stages made (NIR passes, create_*_state), [3] the rest
    * (blend, depth, rasterizer, vertex states, reflection), in ns; atomics: part of it runs without the lock */
   uint64_t pipeline_times[4];
   /* (the K40's, 11-17) the stage modules render pipelines were made of, by a hash of their bitcode and entry point:
    * how often a pipeline translates a module another pipeline translated already (rwa_device_pipeline_modules);
    * counted under the caller's lock, at most 1024 of each kind */
   uint64_t seen_vertex[1024], seen_fragment[1024];
   unsigned seen_vertex_count, seen_fragment_count;
   uint64_t seen_pipelines;
   /* (2026-12-12, S2.0 d) render pipelines made, by kind (RWA_RK_*: framebuffer fetch, colour attachments), since the
    * device was opened (rwa_device_render_kinds) */
   uint64_t render_kinds[RWA_RK_N];

   /* (the K40's, 11-17) THE TRANSLATION CACHE (translate_cached): each render pipeline stage module translated once
    * per process -- the bitcode kept for an exact match, the NIR and its air_shader_info under xlat_ctx, a copy handed
    * out for every pipeline that names the module again. Its own lock: translations run without the caller's. */
   pthread_mutex_t xlat_lock;
   void *xlat_ctx;
   struct rwa_translated {
      uint64_t hash;
      size_t size;
      const void *bitcode;
      const char *entry;
      /* (2026-12-14, S2.5) the constants it was translated with: the module's own zeros, or a caller's values
       * (rwa_render_create_fc), sorted by index */
      bool module_constants;
      unsigned num_constants;
      struct air_constant_value *constants;
      nir_shader *nir;
      struct air_shader_info info;
   } *xlat;
   unsigned xlat_count, xlat_cap;
   uint64_t xlat_hits;

   /* One sampler for the slots nothing was bound to, made when a dispatch first needs
    * it. See rwa_dispatch: a kernel's read() is a texture fetch and ignores the
    * sampler, but softpipe dereferences the state of every unit a shader touches.
    */
   void *default_sampler;

   /* (the K40's) What an API sampler slot nobody bound holds: MTLSamplerDescriptor as it is made
    * (nearest, clamp to edge, normalized coordinates, no mipmaps). A GPU reads whatever state its
    * slot has, and Core Image's Metal kernels count on that: ciKernelMain declares a sampler that
    * Core Image binds none for, and its dispatch was refused here -- SpriteKit's texture read back
    * through Core Image came out black (System Check spritekit.texture with metal_profile=1,
    * 2026-11-09). Made when a draw or dispatch first needs it.
    */
   void *metal_default_sampler;

   /* Whether this is the rasterizer in plain C rather than the Adreno. Kept because one
    * refusal has to name it: a software screen HAS a resource_from_handle, and it is the
    * winsys under it that imports nothing, so a failed import there would otherwise come
    * back wearing the GPU's sentence about pitch alignment -- which is not what went
    * wrong (rwa_texture_from_surface).
    */
   bool software;

   /* Direct bindings and argument-buffer members use the same checks.
    * See device_switches for the FD650 descriptor's element offset. */
   unsigned ubo_offset_align, ssbo_offset_align;
   uint32_t ssbo_words[3][AIR_SSBO_BYTES_WORDS]; /* fragment, vertex, compute */
   unsigned compute_views;
   bool flat_first;

   /* Every buffer that holds an argument-buffer encoding, so that destroying a texture,
    * a sampler or a buffer can scrub it out of the records that name it. Short by
    * construction: a buffer joins only when something is encoded into it.
    */
   struct rwa_buffer *encoded;

   /* (2026-12-09, W10 P0.3) what draws and dispatches bound, RWA_BC_* (air_metal.h rwa_device_bind_counts) */
   uint64_t bind_counts[RWA_BIND_COUNTS];

   /* (2026-12-09, W10 P0.3) WHAT THE CONTEXT HOLDS for a draw's fragment [0] and vertex [1] stage, as this library
    * last bound it: each constant buffer slot's resource, offset and size (res NULL: not known, or a copy -- a copy is
    * never the same twice), the shader buffers, and the vertex buffers. A bind can then be told to be the same as
    * what is there: counted (bind_counts), and with HAKIOS_METAL_BIND_FILTER=1 not made again (P2c).
    *
    * Why a pointer here cannot be a NEW resource at an old one's address: Gallium holds a reference on whatever is
    * bound (util_copy_constant_buffer, fd_set_shader_buffers, util_set_vertex_buffers_mask), and this library never
    * unbinds a buffer slot after a draw (struct rwa_bound), so a resource named here is alive for as long as it is
    * named. Forgotten -- every entry unknown again -- wherever anything else binds or unbinds those slots
    * (held_forget: a pipeline destroyed, a software screen's constant data, the device closed). freedreno's own
    * blitter puts back what it saved (fd_blitter_pipe_end), and a new batch makes freedreno track every binding
    * again by itself (fd_context_batch: fd_context_all_dirty), so neither leaves this record wrong. */
   struct {
      struct rwa_held_cb {
         struct pipe_resource *res;
         unsigned offset, size;
      } cb[PIPE_MAX_CONSTANT_BUFFERS];
      struct pipe_shader_buffer sb[PIPE_MAX_SHADER_BUFFERS];
      unsigned num_ssbo, sb_writable;
      bool sb_known;
   } held[2];
   struct pipe_vertex_buffer held_vb[PIPE_MAX_ATTRIBS];
   unsigned held_nvb;
   bool held_vb_known;

   /* (2026-12-09, W10 P2b) HAKIOS_METAL_UBO_RANGE=1: a constant buffer served by a copy is copied only up to the
    * stage's last read of it (ubo_read_ends), where the stage's loads say how far that is (device_switches) */
   bool ubo_range;

   /* (2026-12-09, W10 P2c) HAKIOS_METAL_BIND_FILTER=1: a draw's constant, shader and vertex buffer binds that are the
    * same as what the context holds (rwa_device.held) are not made again -- each made freedreno mark its state dirty,
    * re-emit it and track the buffer in the batch again (fd_set_constant_buffer, fd_set_shader_buffers,
    * fd_set_vertex_buffers). The views and samplers are filtered already (rwa_device.kept, 11-16). */
   bool bind_filter;

   /* (2026-12-10, W11 A2) HAKIOS_METAL_DRAW_LEAN=1: a draw does again only what can differ from the draw before it.
    *   - lean_att: the attachments' checks (rwa_render_draw), skipped for the same pipeline, attachments, tile mask
    *     and lean_gen as the last draw that passed them;
    *   - lean_check[stage]: check_bindings, skipped when every resource the stage declares is bound to the same object
    *     (an argument buffer's member: the same set buffer at the same offset) as at the last pass with the same
    *     lean_gen -- the direct buffers' offsets, which change from draw to draw, checked again each time
    *     (check_direct_buffer);
    *   - lean_scissor: the scissor set only when it differs from what was set (freedreno marks it dirty at every set
    *     and rebuilds its state group);
    *   - kept[].images: a keep_bound draw's images left bound like its views and bound only where they differ;
    *   - argbuf_member: one lookup of the encoding instead of two, moved to the front of its buffer's list (the next
    *     draw finds it first), and the message's name formatted only when a check fails.
    * lean_gen: what a skipped check saw may only change through a destroy (an address may come back as a new object)
    * or an argument-buffer encoding (a record changes), and each of those adds one -- unconditionally, it is cheap. */
   bool draw_lean;
   uint64_t lean_gen;
   struct {
      uint64_t gen;               /* lean_gen when stored; 0: nothing stored */
      const struct rwa_render *render;
      struct rwa_texture *color[PIPE_MAX_COLOR_BUFS], *depth;
      unsigned color_count, tile_mask, w, h;
   } lean_att;
   struct rwa_lean_check {
      uint64_t gen;
      const struct air_shader_info *info;
      unsigned n;
      const void *key[3 * 32];    /* per resource: the object(s) it resolved to (lean_check_key) */
   } lean_check[2];
   struct pipe_scissor_state lean_scissor;
   bool lean_scissor_set;

   /* (2026-12-12, S2.1) HAKIOS_METAL_MIXED_SIZES=1 (alioth_metal.m metal_mixed_sizes=1): a render pass whose
    * attachments differ in size is drawn, as Metal draws it, over the smallest of them -- MTLRenderPass.h's
    * renderTargetWidth "must be smaller than or equal to the minimum width of all attachments", so attachments of
    * different sizes are Metal's own -- or over rwa_draw.render_width x render_height when those are given and smaller.
    * Every attachment is bound as it is: Gallium's framebuffer is the pass's area and a surface larger than it is
    * Gallium's own case too (st/mesa makes it for an OpenGL framebuffer of mixed sizes). CoreAnimation's variable blur
    * downsamples into 192x320 .. 6x10 with a 384x640 second attachment bound (ca_metal_probe --effects, 2026-12-12).
    * freedreno's tiles reach past an area that is not a multiple of 16 x 4 pixels into a larger attachment; that is
    * tools/mesa/metal/fd-mixed-sysmem.patch's (HAKIOS_FDM_MIXED_SYSMEM). Off: such a pass refused by name, as before. */
   bool mixed_sizes;
   /* (2026-12-22, Yamanote Rush) every multisample texture made without UBWC compression (PIPE_BIND_CONST_BW: still
    * tiled; rwa_texture_create says why). The default since 2026-12-23 (owner: what is fixed is the default);
    * HAKIOS_METAL_MSAA_UBWC=1 (alioth_metal.m metal_msaa_ubwc=1): compressed, as before */
   bool msaa_no_ubwc;

   /* (2026-12-22, issue #11) HAKIOS_METAL_STENCIL_CLAMP=0 (alioth_metal.m metal_stencil_clamp=0): a stencil
    * reference above 255 masked to its low byte, as until 12-22. By default it is clamped to 255, as Apple's Metal
    * does (measured, metal2vulkan; System Check metal.stencil.ref): 259 tests and writes as 255, not 3. */
   bool stencil_ref_mask;
   /* (2026-12-22, issue #11) the back face's stencil state enabled whenever the stencil is (rwa_depth_stencil_create),
    * so that back-facing triangles always test against the draw's BACK reference
    * (-setStencilFrontReferenceValue:backReferenceValue:) -- what turnip and the other Metal layers program. The
    * default since 2026-12-23 (System Check 47 metal.stencil.ref and metal.apple.stencil.refs passed with it on the
    * phone); HAKIOS_METAL_STENCIL_TWOFACE=0 (alioth_metal.m metal_stencil_twoface=0): only when the two faces'
    * descriptors differ, as before. */
   bool stencil_twoface;
   /* (2026-12-23, Yamanote Rush's missing UI) the vertex outputs moved to the slots the fragment stage reads them at,
    * by the name both stages give them (link_varyings_by_name). The default since 2026-12-23 (the phone: the UI came
    * back); HAKIOS_METAL_LINK_NAMES=0 (alioth_metal.m metal_link_names=0): each stage's own numbering, as before,
    * and the pipelines that disagree said */
   bool link_names;
   /* (2026-12-23, Yamanote Rush's frame rate) HAKIOS_METAL_DRAW_PHASES=1 (alioth_metal.m metal_draw_phases=1): a
    * draw's processor time inside rwa_render_draw summed by phase, RWA_DP_* (air_metal.h; [RWA_DP_DRAWS] a count, the
    * rest ns), until rwa_device_draw_phases takes them. metal_stats=1 says 55-85 us a draw "in the library" in its
    * scenes, and 60 frames a second leave ~20 us: this says which part. Off, a phase costs one branch (phase_mark).
    * The clock is the one this file's other times read (os_time_get_nano: CLOCK_MONOTONIC, which Darwin's libc
    * counts in whole microseconds) -- so a phase shorter than that is right as an average over many draws only, and
    * an average over thousands is what the K40's line says. */
   bool draw_phases;
   uint64_t draw_phase[RWA_DP_N];
};

/* (2026-12-23) HAKIOS_METAL_DRAW_PHASES=1: the time since *mark added to phase `which` and the mark moved to now -- the
 * caller tests rwa_device.draw_phases first, so that with the switch off a phase is one branch and no clock read */
static inline void
phase_mark(struct rwa_device *device, unsigned which, uint64_t *mark)
{
   uint64_t now = os_time_get_nano();

   device->draw_phase[which] += now - *mark;
   *mark = now;
}

/* (2026-12-09, W10 P0.3) every entry of rwa_device.held unknown: the next bind of each slot is made, and not the same */
static void
held_forget(struct rwa_device *device)
{
   memset(device->held, 0, sizeof(device->held));
   memset(device->held_vb, 0, sizeof(device->held_vb));
   device->held_nvb = 0;
   device->held_vb_known = false;
}

/*
 * WHAT AN MTLArgumentEncoder LEAVES BEHIND, which is a record and not bytes.
 *
 * Metal's encoder writes an 8-byte handle per member into the destination buffer; this
 * library binds by index and the frontend has already resolved every member to one, so
 * there is nothing to write and the handles would say nothing if there were (air_metal.h,
 * docs/air.md 8.2). So a -setTexture:atIndex: lands here: one slot per Metal `[[id(n)]]`,
 * in one encoding, in the DESTINATION BUFFER -- because Metal's object model allows one
 * buffer to hold several encodings at several offsets and to reuse each across many
 * draws, so neither the encoder nor the pipeline is a place a record could live.
 *
 * `destroyed` is the one thing here that Metal does not have. An argument buffer there
 * holds raw handles and keeping the resources alive is the application's business, which
 * is what -useResource: is for; a raw pointer in a record would be a read of freed memory
 * at the next draw instead. So the three destroy calls scrub themselves out of every
 * record that names them and leave this flag, and the draw then refuses BY NAME -- the
 * same answer, one frame earlier, with the resource's own number in it.
 */
struct rwa_argbuf_slot {
   bool set;                      /* this member was encoded at all */
   bool destroyed;                /* ... and the resource it named has been destroyed */
   unsigned kind;                 /* enum rwa_argbuf_kind: which call set it */
   struct rwa_buffer *buffer;     /* RWA_ARGBUF_BUFFER, with Metal's own offset */
   size_t offset;
   struct rwa_texture *texture;   /* RWA_ARGBUF_TEXTURE */
   struct rwa_sampler *sampler;   /* RWA_ARGBUF_SAMPLER */
};

/* One encoding: everything -setArgumentBuffer:offset: named as a destination, until the
 * buffer is destroyed. The slot array grows to the highest id encoded rather than being
 * RWA_MAX_ARGBUF_MEMBERS long, because an application re-encodes a two-member set
 * thousands of times in a frame and sixty-four slots of each would be memory nothing
 * reads. The list is walked linearly: a draw looks an offset up once per set, which is
 * cheap beside the draw itself, and an application with thousands of encodings in one
 * buffer would be the thing to measure before making this a table.
 */
struct rwa_argbuf_encoding {
   struct rwa_argbuf_encoding *next;
   size_t offset;
   unsigned slots;                /* how many the array holds */
   unsigned members;              /* how many of them have been set */
   struct rwa_argbuf_slot *slot;
};

struct rwa_buffer {
   struct rwa_device *device;
   struct pipe_resource *res;
   struct pipe_transfer *xfer;
   void *map;
   size_t size;

   /* The encodings an MTLArgumentEncoder recorded into this buffer, and this buffer's
    * place in the device's list of buffers that hold any -- joined when the first member
    * is encoded, so a buffer that is only ever a buffer costs nothing.
    */
   struct rwa_argbuf_encoding *encodings;
   struct rwa_buffer *next_encoded;
   bool listed;
};

/* A texture, with the shape Metal asked for kept as it was given rather than as it was
 * translated: every sentence this file writes about a texture has to be one a Metal
 * programmer recognises, so a refusal names MTLPixelFormatRGBA32Float and not
 * R32G32B32A32_FLOAT.
 */
struct rwa_texture {
   struct rwa_device *device;
   struct pipe_resource *res;
   struct pipe_sampler_view *view;  /* made when a dispatch first samples it, then kept */
   struct rwa_texture_shape shape;
   const char *format_name;         /* the MTLPixelFormat, spelled out */
   unsigned layers;                 /* array slices, or the six faces of a cube */

   /* (the K40's) the format its sampler views, image views and render surfaces are made
    * in: the resource's own, or a texture view's (rwa_texture_view: an sRGB twin, a cast
    * between formats of one texel size) over the same resource
    */
   enum pipe_format view_format;

   /* (the K40's) where it lies in the resource: its level 0 is the resource's base_level and its
    * slice 0 the resource's base_layer, and it has `levels` levels (and `layers` slices above).
    * 0, 0 and every level for a texture of its own; a range of them for a view of a texture's
    * levels or slices (rwa_texture_subview), whose sampler views are made as view_target
    */
   unsigned base_level, base_layer, levels;
   enum pipe_texture_target view_target;

   /* (the K40's) Metal's MTLTextureSwizzle for each channel its sampler views read
    * (rwa_texture_swizzle), when `swizzled`; else the format's channels as they are
    */
   bool swizzled;
   unsigned char swizzle[4];

   /* (the K40's) its render surface, made when it is first an attachment and kept: the same
    * surface for every draw into it is what lets freedreno see one framebuffer and batch the
    * draws into one pass (texture_surface)
    */
   struct pipe_surface *surface;
   /* (the K40's, 11-16) ... and, for a one-sample texture a multisample pass resolves into in the tiles
    * (rwa_draw.tile_resolve_mask), its surface of that many samples, kept the same way */
   struct pipe_surface *tile_surface;
   /* (the K40's, 11-17) a multisample depth/stencil texture that lives only in the tiles (rwa_texture_create_tile_only:
    * Metal's memoryless): its resource has ONE sample, and it is an attachment only through tile_surface at this
    * many; 0 for every other texture */
   unsigned tile_only_samples;
   bool split_zs;                    /* transient combined attachment for a split pass */
   bool private_depth_plane;         /* backing depth of a logically stencil-only allocation */

   /* what MTLTextureUsage allowed, which is checked at every dispatch: a kernel that
    * writes a texture the application declared read-only is an application's mistake,
    * and Metal itself catches it -- so this library has to as well, or it is the
    * lenient one.
    */
   bool shader_read, shader_write;

   /* (the K40's, 11-16) over memory somebody else allocated (rwa_texture_from_surface, and views of such a
    * texture): never discarded (rwa_texture_discard), someone else shows or reads it */
   bool imported;
};

/* A sampler is a Gallium state object and nothing more. The state it was built from is
 * not kept: a refusal about a sampler happens while it is being created, where the
 * caller's struct is still in hand.
 *
 * TWO state objects, because Metal and Gallium disagree about who decides that a
 * comparison happens. In Metal the INSTRUCTION decides -- sample() and sample_compare()
 * read the same MTLSamplerState, and the sampler only says WHICH comparison -- while in
 * Gallium the sampler decides, through pipe_sampler_state.compare_mode, and softpipe
 * compares on every sample of a sampler that has it set. One state object cannot serve
 * both, so each sampler carries the pair and a stage binds `cso_compare` into exactly
 * the slots a shadow texture instruction reads (compare_sampled_slots below). Both are
 * built at create time: a sampler state is cheap, and building the second one lazily
 * would mean keeping the caller's struct alive for it, which is the thing the comment
 * above says this does not do.
 *
 * This struct is private to this file -- air_metal.h declares `struct rwa_sampler`
 * without a body -- so growing it is not an ABI change and no driver reads it.
 */
struct rwa_sampler {
   struct rwa_device *device;
   void *cso;           /* no comparison: what a plain sample() wants */
   void *cso_compare;   /* the same state with the comparison switched on */
};

/* What a kernel does with texture slot n, from both of the frontend's answers.
 *
 * air_shader_info says whether the slot is sampled or stored and whether the kernel
 * reads or writes it; the instructions themselves say what shape and what element type
 * it expects there, and that is the half air_run reads too (image_shapes(),
 * texture_shapes()). The Metal type name in the metadata is a string, and the
 * instruction is what the GPU will execute.
 */
struct rwa_slot {
   bool sampled;                 /* AIR_RESOURCE_TEXTURE: wants a sampler view */
   bool stored;                  /* AIR_RESOURCE_IMAGE: wants an image view */
   bool read, write;
   bool shape_known;             /* an instruction with a constant binding was found */
   bool shadow;                  /* a shadow instruction reads it, so Metal's depth2d */
   nir_alu_type type;            /* its base type: float, int or uint */
   bool type_known;              /* ... and whether that type means anything: see below */
   enum glsl_sampler_dim dim;
   bool is_array;

   /* The element type Apple's own metadata declares, out of air.arg_type_name, and the
    * word it wrote it in. This is what a binding is checked against where it exists,
    * because it is the only statement of the element type that did not come through our
    * translation -- and the translation does not always carry one (declared_element).
    */
   nir_alu_type declared_type;
   const char *declared_element;   /* "half", "uint", ...; NULL when none was read */
   unsigned declared_bits;         /* 16 for half/short/ushort, 32 for the rest */
};

struct rwa_compute {
   struct rwa_device *device;
   void *mem_ctx;                 /* the translation: NIR, info, and the strings in it */
   nir_shader *nir;               /* prepared once; a dispatch compiles a clone */
   struct air_shader_info info;
   struct rwa_compute_info caps;
   struct air_ssbo_bytes ssbo_bytes;

   bool dynamic_threadgroup;      /* a threadgroup buffer sized by the dispatch */
   /* (the K40's) their sizes, rwa_compute_set_threadgroup_bytes(_at), by [[threadgroup(n)]]; 0: none given -- and
    * (11-18) which n the shader declares (up to AIR_TG_BUFFERS: air_place_threadgroup_buffers lays them out) */
   unsigned dynamic_bytes[AIR_TG_BUFFERS];
   unsigned dynamic_mask;
   /* (the K40's, 11-17) the shader reads the grid's shape from its launch's kernel inputs (nir_air.h grid_inputs):
    * every launch passes them (dispatch_from), and the compute states take AIR_GRID_INPUT_BYTES of input */
   bool grid_inputs;

   /* the texture slots, as above, and the states built for the samplers the shader
    * declares for itself: those are nothing for a driver to create (rwa_compute_info
    * does not count them), so this library creates them, once, and keeps them with the
    * pipeline whose shader asked for them.
    */
   struct rwa_slot slots[RWA_COMPUTE_VIEWS];
   void *own_sampler[RWA_MAX_TEXTURES];

   /* and which sampler slots a shadow instruction reads, so a stage binds the
    * comparing state object into those and the plain one everywhere else: struct
    * rwa_sampler says why there are two of each. Read off the NIR by slot_shapes,
    * once, with everything else that comes from the instructions.
    */
   bool compare_sampler[RWA_MAX_TEXTURES];

   /* The compiled states, one a threadgroup size. The size is a dispatch argument in Metal and a shader constant to
    * both Gallium drivers here, so a state belongs to a size. (The K40's, 11-17:) a few kept, not one: a dispatch
    * whose threads do not divide into its threadgroups runs as pieces of up to four sizes in two dimensions (eight in
    * three), and with one state each piece compiled the kernel again, every dispatch (round b72's perf log: k_nu2d
    * waited for its variants four times in one dispatch). RWA_COMPUTE_STATES of them, the oldest made replaced.
    */
#define RWA_COMPUTE_STATES 8
   struct {
      void *cso;
      unsigned block[3];
      unsigned shared[AIR_TG_BUFFERS];  /* the threadgroup buffers' lengths it was compiled with */
      /* (2026-12-09, W10 P2b) how far this state reads each constant buffer slot (ubo_read_ends, with
       * HAKIOS_METAL_UBO_RANGE): its own, as the block size baked in may fold an offset */
      unsigned ubo_end[PIPE_MAX_CONSTANT_BUFFERS];
   } states[RWA_COMPUTE_STATES];
   unsigned next_state;           /* the entry made next once all are taken */
};

/* The argument-buffer recorder, whose own block is further down beside the encode calls
 * but which the three destroy functions above it have to reach: a resource destroyed
 * after it was encoded has to be scrubbed out of the records that name it.
 */
static void argbuf_scrub(struct rwa_device *device, const struct rwa_buffer *buffer,
                         const struct rwa_texture *texture,
                         const struct rwa_sampler *sampler);
static void argbuf_forget_all(struct rwa_buffer *dest);
/* and the mask of Metal buffer indices a module's sets are bound at, which both
 * pipeline-creating calls report and whose definition sits beside check_bindings */
static int argbuf_mask_of(const struct air_shader_info *info, const char *name,
                          unsigned *mask, char *why, size_t why_size);

/* PRINTFLIKE, so that a sentence whose arguments do not match it is a build error.
 * These strings are edited often -- they are the product -- and nothing else checks them.
 */
static void say(char *why, size_t why_size, const char *fmt, ...) PRINTFLIKE(3, 4);

static void
say(char *why, size_t why_size, const char *fmt, ...)
{
   if (!why || !why_size)
      return;
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(why, why_size, fmt, ap);
   va_end(ap);
}

/* What the screen answers about compute, as one number. Returns false when it declines,
 * which softpipe does for most of them.
 *
 * The scratch is four words wide and not one: get_compute_param writes before it
 * returns the width, and some of these caps are a vector of three (the maximum block
 * size), so a one-word buffer would be written past by a cap nobody here asks for yet.
 */
static bool
compute_cap(struct pipe_screen *screen, enum pipe_compute_cap cap, uint64_t *out)
{
   uint64_t v[4] = { 0 };

   if (!screen->get_compute_param)
      return false;

   int bytes = screen->get_compute_param(screen, PIPE_SHADER_IR_NIR, cap, v);
   if (bytes == sizeof(uint64_t)) {
      *out = v[0];
   } else if (bytes == sizeof(uint32_t)) {
      /* memcpy and not a cast: some of these caps are 32 bits wide and some 64, and
       * reading a word of one through a pointer to the other is what the compiler is
       * allowed to assume never happens.
       */
      uint32_t narrow;
      memcpy(&narrow, v, sizeof(narrow));
      *out = narrow;
   } else {
      return false;
   }
   return true;
}

/* ---------------------------------------------------------------------------------------
 * SOFTPIPE ONLY (12-09, W9 A1a: the PC's test bench, work/wsl/metal-softpipe-check.sh).
 *
 * softpipe takes NIR through nir_to_tgsi, and TGSI lacks several things the frontend emits: 8- and
 * 16-bit values, irem, ffma, demote, framebuffer fetch, load_constant and scratch. Each of these
 * killed the process making or running the pipeline -- 542 of the bench's 674 functions on 12-09 --
 * and none of them is a fault of the translation. The passes below take them out on a SOFTWARE
 * screen only: finalize_for_gallium runs them when the screen is softpipe and never on freedreno,
 * so the phone's NIR and everything ir3 is handed are what they were. Ported from upstream and
 * adapted to Mesa 25.0's NIR (def->parent_instr for nir_def_instr, nir_metadata_preserve for
 * nir_progress, nir_def_rewrite_uses_after's third argument).
 */

/* the constant buffer a load of the shader's constant data becomes (constant_data_to_ubo): past
 * Metal's 31 buffer indices (upstream's nir_air.h AIR_CONSTANT_DATA_UBO) -- softpipe's */
#define RWA_SW_CONSTANT_UBO 31
/* (12-09, W9 A4) llvmpipe keeps 16 constant buffers (LP_MAX_TGSI_CONST_BUFFERS) and asserts at 31
 * (llvmpipe_set_constant_buffer): there the constant data goes just past the shader's own (sw_constant_ubo) */
#define RWA_LP_CONSTANT_UBOS 16

/* (12-09, W9 A4) which software screen: softpipe takes NIR through nir_to_tgsi (TGSI), llvmpipe -- the sweep's
 * renderer for subgroup code, which TGSI has no instructions for -- through its own NIR backend (gallivm) */
static bool
screen_is_softpipe(struct pipe_screen *screen)
{
   return !strcmp(screen->get_name(screen), "softpipe");
}

static bool
screen_is_llvmpipe(struct pipe_screen *screen)
{
   return !strncmp(screen->get_name(screen), "llvmpipe", 8);   /* "llvmpipe (LLVM 19.1.7, 256 bits)" */
}

/* the constant buffer index a shader's constant data is read from on a software screen: softpipe's 31, or on
 * llvmpipe the first index past the shader's own constant buffers (Metal's [[buffer(n)]] are the indices, so
 * num_ubos is one past the highest), at most its last. The same answer for a translated shader and for the clone
 * the driver is given, which is lowered before anything changes its num_ubos (finalize_for_gallium). */
static unsigned
sw_constant_ubo(struct pipe_screen *screen, const nir_shader *nir)
{
   if (!screen_is_llvmpipe(screen))
      return RWA_SW_CONSTANT_UBO;
   return MIN2(nir->info.num_ubos, RWA_LP_CONSTANT_UBOS - 1);
}
/* the units a framebuffer fetch's copies are read from (sw_fbfetch_instr), past the textures this
 * library binds */
#define RWA_FBFETCH_UNIT RWA_MAX_TEXTURES

static bool
sw_progress(nir_function_impl *impl, bool progress, nir_metadata preserved)
{
   nir_metadata_preserve(impl, progress ? preserved : nir_metadata_all);
   return progress;
}

/* from oosexgang/hakios-xnu-kernel common e72c3edd: lp_split_ffma (components/metal/tools/mesa/air/air_metal.c
 * 401-416). TGSI's MAD is not a fused multiply-add, and nir_to_tgsi has no case for ffma ("Unknown NIR opcode:
 * ffma"): split. The fused and the unfused results differ by a rounding. */
static bool
lp_split_ffma(nir_builder *b, nir_alu_instr *alu, void *data)
{
   (void)data;
   if (alu->op != nir_op_ffma)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   unsigned n = alu->def.num_components;
   nir_def *r = nir_fadd(b, nir_fmul(b, nir_mov_alu(b, alu->src[0], n), nir_mov_alu(b, alu->src[1], n)),
                         nir_mov_alu(b, alu->src[2], n));
   nir_def_replace(&alu->def, r);
   return true;
}

/* from oosexgang/hakios-xnu-kernel common e72c3edd: sw_lower_irem (air_metal.c 418-432). TGSI has IDIV and a MOD
 * nir_to_tgsi gives imod, and no case for irem ("Unknown NIR opcode: irem"). a - (a / b) * b, the quotient truncated
 * toward zero as IDIV's is, is irem's own definition (the sign of the dividend). */
static bool
sw_lower_irem(nir_builder *b, nir_alu_instr *alu, void *data)
{
   (void)data;
   if (alu->op != nir_op_irem)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   unsigned n = alu->def.num_components;
   nir_def *x = nir_mov_alu(b, alu->src[0], n), *y = nir_mov_alu(b, alu->src[1], n);
   nir_def_replace(&alu->def, nir_isub(b, x, nir_imul(b, nir_idiv(b, x, y), y)));
   return true;
}

/* from oosexgang/hakios-xnu-kernel common e72c3edd: widen_16bit and its helpers w16_read_as_int, w16_is_int,
 * w16_quantize, w16_sext, w16_load, w16_type32 (air_metal.c 434-808).
 *
 * TGSI has no 8- or 16-bit registers: a half that reaches it is "Unknown NIR opcode: f2f16" and an abort, a byte
 * loaded from a constant buffer an assertion in ntt_emit_load_ubo, a 16-bit texture result "unknown texture type".
 * So every narrow value is widened:
 *
 *   a half becomes the float32 holding the same number, and f2f16 rounds to half exactly (through
 *   pack_half_2x16 and back, which TGSI has as PK2H and UP2H);
 *   an 8- or 16-bit integer becomes the 32-bit one zero-extended, masked again after the operations that
 *   can carry past its width, and sign-extended for the operations that read a sign;
 *   a narrow load from a constant or device buffer becomes the 32-bit words around it, the bytes or
 *   halves taken out of them;
 *   textures and images say float32 or (u)int32 where they said the 16-bit type (I/O variables are
 *   software_widen_io's, which runs first).
 *
 * Whether a 16-bit value is a half or an integer is what made it (an ALU op's output type) or, for a
 * load, a constant, a phi or a select, what reads it; an 8-bit one is an integer.
 */
static int w16_made_kind(nir_def *def, unsigned depth);

static bool
w16_read_as_int(nir_def *def, unsigned depth)
{
   nir_foreach_use(src, def) {
      nir_instr *use = nir_src_parent_instr(src);
      if (use->type == nir_instr_type_alu) {
         nir_alu_instr *alu = nir_instr_as_alu(use);
         const nir_op_info *info = &nir_op_infos[alu->op];
         for (unsigned i = 0; i < info->num_inputs; i++) {
            if (&alu->src[i].src != src)
               continue;
            /* (the K40's) mov, vecN and bcsel's two values first: in Mesa 25.0 their inputs are typed uint,
             * so the test below called every half they gather an integer -- k_gradient16's 0.5h and 1.0h
             * in its half4 store were stored as the integers 0x3800 and 0x3c00 */
            /* (12-09, W9 A4) and what the other values they gather are, first: a constant beside a half is a
             * half (w16_made_kind) */
            if (nir_op_is_vec_or_mov(alu->op) || (alu->op == nir_op_bcsel && i > 0)) {
               int k = depth < 4 && alu->def.bit_size == def->bit_size ? w16_made_kind(&alu->def, depth + 1) : -1;
               if (k >= 0)
                  return k;
               return depth < 4 && alu->def.bit_size == def->bit_size && w16_read_as_int(&alu->def, depth + 1);
            }
            nir_alu_type base = nir_alu_type_get_base_type(info->input_types[i]);
            if (base == nir_type_int || base == nir_type_uint)
               return true;
            if (base == nir_type_float)
               return false;
            /* mov, vecN, bcsel's two values: what reads those decides */
            if (depth < 4 && alu->def.bit_size == def->bit_size)
               return w16_read_as_int(&alu->def, depth + 1);
         }
      } else if (use->type == nir_instr_type_phi && depth < 4) {
         int k = w16_made_kind(&nir_instr_as_phi(use)->def, depth + 1);   /* (12-09: its other values, first) */
         if (k >= 0)
            return k;
         return w16_read_as_int(&nir_instr_as_phi(use)->def, depth + 1);
      } else if (use->type == nir_instr_type_intrinsic) {
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(use);
         if (nir_intrinsic_has_src_type(intr)) {
            nir_alu_type base = nir_alu_type_get_base_type(nir_intrinsic_src_type(intr));
            return base == nir_type_int || base == nir_type_uint;
         }
      }
   }
   return false;
}

/* (12-09, W9 A4) what MADE a 16-bit value, when that says its kind: 1 an integer, 0 a half, -1 nothing typed --
 * looking through mov, vecN, bcsel's two values and phis to what they gather (Mesa 25.0 types mov's and vecN's
 * output uint, so read directly every vector of halves was an "integer": Espresso's half4 store packed the float32
 * of each half's number as its bits, and wrote zeros) */
static int
w16_made_kind(nir_def *def, unsigned depth)
{
   nir_instr *p = def->parent_instr;
   if (p->type == nir_instr_type_alu) {
      nir_alu_instr *alu = nir_instr_as_alu(p);
      if (nir_op_is_vec_or_mov(alu->op) || alu->op == nir_op_bcsel) {
         for (unsigned i = alu->op == nir_op_bcsel ? 1 : 0; depth < 4 && i < nir_op_infos[alu->op].num_inputs; i++) {
            int k = w16_made_kind(alu->src[i].src.ssa, depth + 1);
            if (k >= 0)
               return k;
         }
         return -1;
      }
      /* a half of a word (unpack_32_2x16_split_*): its bits or the half they are, as its readers say -- widen_16bit
       * makes it whichever they read, and its uint16 output type says nothing */
      if (alu->op == nir_op_unpack_32_2x16_split_x || alu->op == nir_op_unpack_32_2x16_split_y)
         return -1;
      nir_alu_type base = nir_alu_type_get_base_type(nir_op_infos[alu->op].output_type);
      return base == nir_type_int || base == nir_type_uint ? 1 : base == nir_type_float ? 0 : -1;
   }
   if (p->type == nir_instr_type_tex) {
      nir_alu_type base = nir_alu_type_get_base_type(nir_instr_as_tex(p)->dest_type);
      return base == nir_type_int || base == nir_type_uint ? 1 : 0;
   }
   if (p->type == nir_instr_type_phi && depth < 4) {
      nir_foreach_phi_src(src, nir_instr_as_phi(p)) {
         int k = w16_made_kind(src->src.ssa, depth + 1);
         if (k >= 0)
            return k;
      }
   }
   return -1;
}

static bool
w16_is_int(nir_def *def)
{
   if (def->bit_size == 8)
      return true;
   /* what made it, where that is typed; else what reads it (a load, a constant, a phi of those) */
   int k = w16_made_kind(def, 0);
   if (k >= 0)
      return k;
   return w16_read_as_int(def, 0);
}

/* x (a float32) rounded to the nearest half and back, per component */
static nir_def *
w16_quantize(nir_builder *b, nir_def *x)
{
   nir_def *c[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < x->num_components; i++) {
      nir_def *packed = nir_pack_half_2x16(b, nir_vec2(b, nir_channel(b, x, i), nir_imm_float(b, 0)));
      c[i] = nir_channel(b, nir_unpack_half_2x16(b, packed), 0);
   }
   return nir_vec(b, c, x->num_components);
}

/* (12-09, W9 A4) a widened half (the float32 of its number) as the 16 bits of the half, zero-extended, per
 * component -- and the other way, a widened 16-bit integer's bits as the half they are */
static nir_def *
w16_half_bits(nir_builder *b, nir_def *x)
{
   nir_def *c[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < x->num_components; i++)
      c[i] = nir_iand_imm(b, nir_pack_half_2x16(b, nir_vec2(b, nir_channel(b, x, i), nir_imm_float(b, 0))), 0xffff);
   return nir_vec(b, c, x->num_components);
}

static nir_def *
w16_bits_half(nir_builder *b, nir_def *x)
{
   nir_def *c[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < x->num_components; i++)
      c[i] = nir_channel(b, nir_unpack_half_2x16(b, nir_iand_imm(b, nir_channel(b, x, i), 0xffff)), 0);
   return nir_vec(b, c, x->num_components);
}

/* a widened BITS-bit integer, sign-extended to 32 */
static nir_def *
w16_sext(nir_builder *b, nir_def *x, unsigned bits)
{
   return nir_ishr_imm(b, nir_ishl_imm(b, x, 32 - bits), 32 - bits);
}

/* a narrow load of N components from a constant or device buffer, as 32-bit words */
static nir_def *
w16_load(nir_builder *b, nir_intrinsic_instr *intr, bool as_int)
{
   nir_def *c[NIR_MAX_VEC_COMPONENTS];
   nir_def *index = intr->src[0].ssa, *offset = intr->src[1].ssa;
   unsigned bytes = intr->def.bit_size / 8;
   for (unsigned i = 0; i < intr->def.num_components; i++) {
      nir_def *byte = nir_iadd_imm(b, offset, bytes * i);
      nir_def *at = nir_iand_imm(b, byte, ~3u);
      nir_def *word = intr->intrinsic == nir_intrinsic_load_ubo
                         ? nir_load_ubo(b, 1, 32, index, at, .align_mul = 4, .range = ~0u)
                         : nir_load_ssbo(b, 1, 32, index, at, .align_mul = 4);
      nir_def *shift = nir_imul_imm(b, nir_iand_imm(b, byte, bytes == 1 ? 3 : 2), 8);
      nir_def *v = nir_iand_imm(b, nir_ushr(b, word, shift), BITFIELD_MASK(intr->def.bit_size));
      c[i] = as_int ? v : nir_channel(b, nir_unpack_half_2x16(b, v), 0);
   }
   return nir_vec(b, c, intr->def.num_components);
}

/* (12-09) widen_16bit's record of a def it put in place of a narrow one: width | 0x100 for an integer, 0 for none */
static unsigned
w16_carried(struct hash_table *t, nir_def *d)
{
   struct hash_entry *e = _mesa_hash_table_search(t, d);
   return e ? (unsigned)(uintptr_t)e->data : 0;
}

static nir_alu_type
w16_type32(nir_alu_type t)
{
   unsigned size = nir_alu_type_get_type_size(t);
   return size == 8 || size == 16 ? nir_alu_type_get_base_type(t) | 32 : t;
}

static bool
widen_16bit(nir_shader *nir)
{
   bool any = false;

   nir_foreach_function_impl(impl, nir) {
      bool progress = false;
      nir_index_ssa_defs(impl);
      /* what everything was, before anything changes: the narrow width (0 for none), and whether
       * the value is an integer (indexed by the defs there were: what this pass makes is 32 bits
       * and past the end) */
      unsigned known = impl->ssa_alloc;
      uint8_t *width = rzalloc_array(NULL, uint8_t, known + 1);
      BITSET_WORD *is_int = rzalloc_array(NULL, BITSET_WORD, BITSET_WORDS(impl->ssa_alloc));
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            nir_def *def = nir_instr_def(instr);
            if (def && (def->bit_size == 8 || def->bit_size == 16)) {
               width[def->index] = def->bit_size;
               if (w16_is_int(def))
                  BITSET_SET(is_int, def->index);
            }
         }
      }
      nir_builder b = nir_builder_create(impl);
#define WIDTH(s) ((s)->index < known ? width[(s)->index] : 0)
      /* (12-09, W9 A4) and for the reinterpretation below only: the width and kind of a def this pass put in
       * place of a narrow one (an f2f16 rounded through pack_half_2x16, a narrow load as its word's bits, a
       * constant, a sum masked again) -- the uses of the narrow def read that one now. (WIDTH stays what it
       * was, 0 for those: the rest of the pass is unchanged.) */
      struct hash_table *carried = _mesa_pointer_hash_table_create(NULL);
#define CARRY(d, w, i) _mesa_hash_table_insert(carried, (d), (void *)(uintptr_t)((w) | ((i) ? 0x100u : 0)))
#define NARROW(s) ((s)->index < known ? width[(s)->index] | (BITSET_TEST(is_int, (s)->index) ? 0x100u : 0) \
                                      : w16_carried(carried, (s)))

      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            nir_def *def = nir_instr_def(instr);
            unsigned dw = def && (def->bit_size == 8 || def->bit_size == 16) ? def->bit_size : 0;

            switch (instr->type) {
            case nir_instr_type_alu: {
               nir_alu_instr *alu = nir_instr_as_alu(instr);
               const nir_op_info *info = &nir_op_infos[alu->op];
               /* (12-09, W9 A4) a 16-bit value read as the OTHER kind of number -- a half's bits read by an
                * integer operation (u2u32, a shift, a mask: what nir_lower_mem_access_bit_sizes makes of a half
                * stored into a dword, and LLVM's bitcast of a half to an i16), or an integer's bits read as a
                * half -- converted to what the reader takes: widened, a half is the float32 of its number and an
                * integer its value, which are not the same 32 bits. Espresso's float-to-half converts and the
                * tessellation-factor kernels stored the float32's own bits (0xC0600000 for -3.5h) over both halves
                * of the word. (Not for mov, vecN and bcsel's values, which carry either kind and whose readers
                * decide, nor for pack_32_2x16_split, which takes each half by its kind below.) */
               if (!nir_op_is_vec_or_mov(alu->op) && alu->op != nir_op_pack_32_2x16_split) {
                  b.cursor = nir_before_instr(instr);
                  for (unsigned i = 0; i < info->num_inputs; i++) {
                     nir_def *s = alu->src[i].src.ssa;
                     unsigned k = NARROW(s);
                     if ((k & 0xff) != 16 || (alu->op == nir_op_bcsel && i > 0))
                        continue;
                     nir_alu_type base = nir_alu_type_get_base_type(info->input_types[i]);
                     bool src_int = k & 0x100;
                     if ((base == nir_type_int || base == nir_type_uint) && !src_int)
                        nir_src_rewrite(&alu->src[i].src, w16_half_bits(&b, s));
                     else if (base == nir_type_float && src_int)
                        nir_src_rewrite(&alu->src[i].src, w16_bits_half(&b, s));
                     else
                        continue;
                     progress = true;
                  }
               }
               unsigned sw = info->num_inputs ? WIDTH(alu->src[0].src.ssa) : 0;
               nir_def *r = NULL, *x = NULL;
               int r_int = -1;
               b.cursor = nir_before_instr(instr);
               if (info->num_inputs)
                  x = nir_ssa_for_alu_src(&b, alu, 0);
               switch (alu->op) {
               case nir_op_f2f16:
                  r = sw ? x : w16_quantize(&b, x);
                  break;
               case nir_op_f2f32:
                  if (sw)
                     r = x;
                  break;
               case nir_op_u2u8: case nir_op_u2u16: case nir_op_i2i8: case nir_op_i2i16:
                  /* to a narrower or the same width: the low bits; to a wider one: as it is */
                  r = sw && sw <= dw ? x
                                     : nir_iand_imm(&b, sw ? x : nir_u2u32(&b, x), BITFIELD_MASK(dw));
                  if (sw && sw < dw && (alu->op == nir_op_i2i8 || alu->op == nir_op_i2i16))
                     r = nir_iand_imm(&b, w16_sext(&b, x, sw), BITFIELD_MASK(dw));
                  break;
               case nir_op_u2u32:
                  if (sw)
                     r = x;
                  break;
               /* a half of a word (what nir_lower_pack makes of a narrow load out of a wider
                * one): its bits, or the half they are where what reads it reads a float */
               case nir_op_unpack_32_2x16_split_x:
               case nir_op_unpack_32_2x16_split_y: {
                  nir_def *bits = alu->op == nir_op_unpack_32_2x16_split_x
                                     ? nir_iand_imm(&b, x, 0xffff) : nir_ushr_imm(&b, x, 16);
                  r_int = w16_read_as_int(&alu->def, 0);
                  r = r_int ? bits : nir_channel(&b, nir_unpack_half_2x16(&b, bits), 0);
                  break;
               }
               /* and two halves into a word: each the bits it is, a float as its half */
               case nir_op_pack_32_2x16_split: {
                  nir_def *h[2];
                  for (unsigned i = 0; i < 2; i++) {
                     nir_def *s = nir_ssa_for_alu_src(&b, alu, i);
                     /* (12-09, W9 A4: NARROW, which knows a half this pass already rounded -- f2f16's
                      * replacement -- as a half: WIDTH called it a 32-bit integer and packed its float32's low
                      * bits, zero, as lane 0 of Espresso's half4 store) */
                     unsigned k = NARROW(alu->src[i].src.ssa);
                     bool int_src = !(k & 0xff) || (k & 0x100);
                     h[i] = int_src ? nir_iand_imm(&b, nir_u2u32(&b, s), 0xffff)
                                    : nir_pack_half_2x16(&b, nir_vec2(&b, s, nir_imm_float(&b, 0)));
                  }
                  r = nir_ior(&b, h[0], nir_ishl_imm(&b, h[1], 16));
                  break;
               }
               case nir_op_i2i32:
                  if (sw)
                     r = w16_sext(&b, x, sw);
                  break;
               case nir_op_u2f16: case nir_op_u2f32:
                  if (alu->op == nir_op_u2f16 || sw)
                     r = nir_u2f32(&b, sw ? x : nir_u2u32(&b, x));
                  break;
               case nir_op_i2f16: case nir_op_i2f32:
                  if (alu->op == nir_op_i2f16 || sw)
                     r = nir_i2f32(&b, sw ? w16_sext(&b, x, sw) : nir_i2i32(&b, x));
                  break;
               case nir_op_f2u8: case nir_op_f2u16: case nir_op_f2i8: case nir_op_f2i16:
                  r = nir_iand_imm(&b, alu->op == nir_op_f2u8 || alu->op == nir_op_f2u16 ? nir_f2u32(&b, x)
                                                                                         : nir_f2i32(&b, x),
                                   BITFIELD_MASK(dw));
                  break;
               case nir_op_b2f16:
                  r = nir_b2f32(&b, x);
                  break;
               case nir_op_b2i8: case nir_op_b2i16:
                  r = nir_b2i32(&b, x);
                  break;
               /* the packed normalised conversions: TGSI has none of them ("Unknown NIR opcode:
                * unpack_unorm_4x8"), so they are the arithmetic GLSL's specification gives them */
               case nir_op_unpack_unorm_4x8: case nir_op_unpack_snorm_4x8:
               case nir_op_unpack_unorm_2x16: case nir_op_unpack_snorm_2x16: {
                  bool snorm = alu->op == nir_op_unpack_snorm_4x8 || alu->op == nir_op_unpack_snorm_2x16;
                  unsigned n = alu->op == nir_op_unpack_unorm_4x8 || alu->op == nir_op_unpack_snorm_4x8 ? 4 : 2;
                  unsigned bits = 32 / n;
                  float max = (float)((1u << (snorm ? bits - 1 : bits)) - 1);
                  nir_def *c[4];
                  for (unsigned i = 0; i < n; i++) {
                     nir_def *f = snorm ? nir_i2f32(&b, nir_ishr_imm(&b, nir_ishl_imm(&b, x, 32 - bits * (i + 1)), 32 - bits))
                                        : nir_u2f32(&b, nir_iand_imm(&b, nir_ushr_imm(&b, x, bits * i), BITFIELD_MASK(bits)));
                     f = nir_fmul_imm(&b, f, 1.0 / max);
                     c[i] = snorm ? nir_fmax(&b, f, nir_imm_float(&b, -1.0)) : f;
                  }
                  r = nir_vec(&b, c, n);
                  break;
               }
               case nir_op_pack_unorm_4x8: case nir_op_pack_snorm_4x8:
               case nir_op_pack_unorm_2x16: case nir_op_pack_snorm_2x16: {
                  bool snorm = alu->op == nir_op_pack_snorm_4x8 || alu->op == nir_op_pack_snorm_2x16;
                  unsigned n = alu->op == nir_op_pack_unorm_4x8 || alu->op == nir_op_pack_snorm_4x8 ? 4 : 2;
                  unsigned bits = 32 / n;
                  float max = (float)((1u << (snorm ? bits - 1 : bits)) - 1);
                  r = nir_imm_int(&b, 0);
                  for (unsigned i = 0; i < n; i++) {
                     nir_def *f = nir_channel(&b, x, i);
                     f = snorm ? nir_fmin(&b, nir_fmax(&b, f, nir_imm_float(&b, -1.0)), nir_imm_float(&b, 1.0))
                               : nir_fsat(&b, f);
                     nir_def *q = nir_f2i32(&b, nir_fround_even(&b, nir_fmul_imm(&b, f, max)));
                     q = nir_ishl_imm(&b, nir_iand_imm(&b, q, BITFIELD_MASK(bits)), bits * i);
                     r = nir_ior(&b, r, q);
                  }
                  break;
               }
               default:
                  break;
               }
               if (r) {
                  /* (its kind: what it was, or for a half of a word what it was made, its bits or the half) */
                  if (dw && def->index < known)
                     CARRY(r, dw, r_int >= 0 ? r_int : BITSET_TEST(is_int, def->index));
                  nir_def_replace(&alu->def, r);
                  progress = true;
                  break;
               }
               /* an operation that reads a sign: the narrow integers it reads, sign-extended */
               switch (alu->op) {
               case nir_op_ilt: case nir_op_ige: case nir_op_imin: case nir_op_imax:
               case nir_op_ishr: case nir_op_idiv: case nir_op_irem: case nir_op_imod:
               case nir_op_isign: case nir_op_iabs:
                  for (unsigned i = 0; i < info->num_inputs; i++) {
                     nir_def *s = alu->src[i].src.ssa;
                     if (WIDTH(s) && !(alu->op == nir_op_ishr && i == 1)) {
                        nir_src_rewrite(&alu->src[i].src, w16_sext(&b, s, WIDTH(s)));
                        progress = true;
                     }
                  }
                  break;
               default:
                  break;
               }
               if (dw) {
                  alu->def.bit_size = 32;
                  progress = true;
                  /* what can carry past the width, masked again */
                  switch (alu->op) {
                  case nir_op_iadd: case nir_op_isub: case nir_op_imul: case nir_op_ishl:
                  case nir_op_ineg: case nir_op_inot: case nir_op_ishr: case nir_op_isign:
                  case nir_op_iabs: case nir_op_idiv: case nir_op_irem: case nir_op_imod:
                  case nir_op_imin: case nir_op_imax: {
                     b.cursor = nir_after_instr(instr);
                     nir_def *m = nir_iand_imm(&b, &alu->def, BITFIELD_MASK(dw));
                     nir_def_rewrite_uses_after(&alu->def, m, m->parent_instr);
                     if (def->index < known)
                        CARRY(m, dw, BITSET_TEST(is_int, def->index));
                     break;
                  }
                  default:
                     break;
                  }
               }
               break;
            }
            case nir_instr_type_load_const: {
               if (!dw)
                  break;
               nir_load_const_instr *lc = nir_instr_as_load_const(instr);
               nir_const_value v[NIR_MAX_VEC_COMPONENTS];
               bool as_int = BITSET_TEST(is_int, def->index);
               for (unsigned i = 0; i < def->num_components; i++)
                  v[i] = dw == 8 ? nir_const_value_for_uint(lc->value[i].u8, 32)
                         : as_int ? nir_const_value_for_uint(lc->value[i].u16, 32)
                                  : nir_const_value_for_float(_mesa_half_to_float(lc->value[i].u16), 32);
               b.cursor = nir_before_instr(instr);
               nir_def *k = nir_build_imm(&b, def->num_components, 32, v);
               CARRY(k, dw, as_int);
               nir_def_replace(def, k);
               progress = true;
               break;
            }
            case nir_instr_type_undef:
            case nir_instr_type_phi:
               if (dw) {
                  def->bit_size = 32;
                  progress = true;
               }
               break;
            case nir_instr_type_tex: {
               nir_tex_instr *tex = nir_instr_as_tex(instr);
               if (dw) {
                  tex->def.bit_size = 32;
                  tex->dest_type = w16_type32(tex->dest_type);
                  progress = true;
               }
               break;
            }
            case nir_instr_type_intrinsic: {
               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
               if (dw && (intr->intrinsic == nir_intrinsic_load_ubo ||
                          intr->intrinsic == nir_intrinsic_load_ssbo)) {
                  b.cursor = nir_before_instr(instr);
                  nir_def *l = w16_load(&b, intr, BITSET_TEST(is_int, def->index));
                  CARRY(l, dw, BITSET_TEST(is_int, def->index));
                  nir_def_replace(def, l);
                  progress = true;
                  break;
               }
               if (dw) {
                  def->bit_size = 32;
                  progress = true;
               }
               if (nir_intrinsic_has_dest_type(intr) && w16_type32(nir_intrinsic_dest_type(intr)) !=
                                                           nir_intrinsic_dest_type(intr)) {
                  nir_intrinsic_set_dest_type(intr, w16_type32(nir_intrinsic_dest_type(intr)));
                  progress = true;
               }
               if (nir_intrinsic_has_src_type(intr) && w16_type32(nir_intrinsic_src_type(intr)) !=
                                                          nir_intrinsic_src_type(intr)) {
                  nir_intrinsic_set_src_type(intr, w16_type32(nir_intrinsic_src_type(intr)));
                  progress = true;
               }
               break;
            }
            default:
               break;
            }
         }
      }
#undef WIDTH
#undef CARRY
#undef NARROW
      _mesa_hash_table_destroy(carried, NULL);
      ralloc_free(width);
      ralloc_free(is_int);
      any |= sw_progress(impl, progress, nir_metadata_none);
   }
   return any;
}

/* from oosexgang/hakios-xnu-kernel common e72c3edd: software_widen_outputs (air_metal.c 7268-7318), and the
 * K40's extension to INPUTS: upstream's frontend makes every varying 32 bits (its make_io_var), ours keeps a
 * half varying 16-bit, as the phone's ir3 takes it -- so on a software screen every 16-bit vector or scalar
 * input and output variable (a vertex attribute, a varying on either side, a colour output) is made its 32-bit
 * kind here, before widen_16bit: a load of one converted down to the 16 bits the shader computes in (which
 * widen_16bit then widens), a store converted up. softpipe has no 16-bit arithmetic at all. */
static void
software_widen_io(nir_shader *nir)
{
   bool any = false;
   nir_foreach_variable_with_modes(var, nir, nir_var_shader_in | nir_var_shader_out) {
      const struct glsl_type *t = var->type;
      if (!glsl_type_is_vector_or_scalar(t))
         continue;
      unsigned n = glsl_get_vector_elements(t);
      if (glsl_get_base_type(t) == GLSL_TYPE_FLOAT16)
         var->type = glsl_vec_type(n);
      else if (glsl_get_base_type(t) == GLSL_TYPE_INT16)
         var->type = glsl_vector_type(GLSL_TYPE_INT, n);
      else if (glsl_get_base_type(t) == GLSL_TYPE_UINT16)
         var->type = glsl_vector_type(GLSL_TYPE_UINT, n);
      else
         continue;
      any = true;
   }
   if (!any)
      return;
   nir_foreach_function_impl(impl, nir) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_deref) {
               nir_deref_instr *d = nir_instr_as_deref(instr);
               if (d->deref_type == nir_deref_type_var &&
                   (d->var->data.mode & (nir_var_shader_in | nir_var_shader_out)))
                  d->type = d->var->type;
               continue;
            }
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *io = nir_instr_as_intrinsic(instr);
            if (io->intrinsic != nir_intrinsic_load_deref && io->intrinsic != nir_intrinsic_store_deref)
               continue;
            nir_deref_instr *d = nir_src_as_deref(io->src[0]);
            if (d->deref_type != nir_deref_type_var ||
                !(d->var->data.mode & (nir_var_shader_in | nir_var_shader_out)))
               continue;
            enum glsl_base_type base = glsl_get_base_type(d->var->type);
            if (io->intrinsic == nir_intrinsic_store_deref) {
               if (io->src[1].ssa->bit_size != 16 || glsl_get_bit_size(d->type) != 32)
                  continue;
               b.cursor = nir_before_instr(instr);
               nir_def *v = base == GLSL_TYPE_FLOAT ? nir_f2f32(&b, io->src[1].ssa)
                          : base == GLSL_TYPE_INT   ? nir_i2i32(&b, io->src[1].ssa)
                                                    : nir_u2u32(&b, io->src[1].ssa);
               nir_src_rewrite(&io->src[1], v);
            } else {
               if (io->def.bit_size != 16 || glsl_get_bit_size(d->type) != 32)
                  continue;
               io->def.bit_size = 32;
               b.cursor = nir_after_instr(instr);
               nir_def *v = base == GLSL_TYPE_FLOAT ? nir_f2f16(&b, &io->def) : nir_i2i16(&b, &io->def);
               nir_def_rewrite_uses_after(&io->def, v, v->parent_instr);
            }
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
}

/* from oosexgang/hakios-xnu-kernel common e72c3edd: constant_data_to_ubo (air_metal.c 820-848). The shader's
 * constant data read as the constant buffer at index UBO (sw_constant_ubo: RWA_SW_CONSTANT_UBO on softpipe):
 * nir_to_tgsi has no load_constant ("Unknown intrinsic" and then an assertion in ureg_swizzle), nor has llvmpipe's
 * NIR backend; sw_bind_constant_data binds the data there. */
static bool
constant_data_to_ubo_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const unsigned *ubo = data;
   if (intr->intrinsic != nir_intrinsic_load_constant)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *off = nir_iadd_imm(b, intr->src[0].ssa, nir_intrinsic_base(intr));
   nir_def *v = nir_load_ubo(b, intr->def.num_components, intr->def.bit_size,
                             nir_imm_int(b, *ubo), off,
                             .align_mul = nir_intrinsic_align_mul(intr),
                             .align_offset = nir_intrinsic_align_offset(intr),
                             .range_base = 0, .range = ~0u);
   nir_def_replace(&intr->def, v);
   return true;
}

static bool
constant_data_to_ubo(nir_shader *nir, unsigned ubo)
{
   if (!nir->constant_data_size)
      return false;
   bool progress = nir_shader_intrinsics_pass(nir, constant_data_to_ubo_instr,
                                              nir_metadata_control_flow, &ubo);
   nir->info.num_ubos = MAX2(nir->info.num_ubos, ubo + 1);
   return progress;
}

/* from oosexgang/hakios-xnu-kernel common e72c3edd: scratch_to_temp_array (air_metal.c 810-819, 850-920).
 * Private memory as a local array of words, for a screen without scratch: nir_to_tgsi has no case for
 * load_scratch and store_scratch ("Unknown intrinsic", then an assertion in ureg_swizzle). A local array is what
 * TGSI has, so each scratch access becomes an access to word offset/4 of one. The accesses are 32-bit words
 * (widen_16bit has run) or 64-bit ones as two words, low first; anything else is left alone, and nir_to_tgsi
 * says so as before. (air_finalize.c's scratch_to_local_array does this for ir3 only within 256 bytes.) */
static bool
scratch_to_temp_array(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   if (!impl || !nir->scratch_size)
      return false;
   unsigned words = DIV_ROUND_UP(nir->scratch_size, 4);
   nir_variable *arr = nir_local_variable_create(impl, glsl_array_type(glsl_uint_type(), words, 4),
                                                 "scratch_words");
   bool progress = false;
   nir_builder b = nir_builder_create(impl);
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         bool load = intr->intrinsic == nir_intrinsic_load_scratch;
         if (!load && intr->intrinsic != nir_intrinsic_store_scratch)
            continue;
         nir_def *value = load ? NULL : intr->src[0].ssa;
         unsigned bits = load ? intr->def.bit_size : value->bit_size;
         if (bits != 32 && bits != 64)
            continue;
         b.cursor = nir_before_instr(instr);
         nir_def *word = nir_ushr_imm(&b, intr->src[load ? 0 : 1].ssa, 2);
         nir_deref_instr *base = nir_build_deref_var(&b, arr);
         if (bits == 64) {
            /* a 64-bit value as two words, low first */
            unsigned n = load ? intr->def.num_components : value->num_components;
            unsigned mask = load ? 0 : nir_intrinsic_write_mask(intr);
            nir_def *comps[4];
            for (unsigned k = 0; k < n; k++) {
               nir_deref_instr *lo = nir_build_deref_array(&b, base, nir_iadd_imm(&b, word, 2 * k));
               nir_deref_instr *hi = nir_build_deref_array(&b, base, nir_iadd_imm(&b, word, 2 * k + 1));
               if (load) {
                  comps[k] = nir_pack_64_2x32_split(&b, nir_load_deref(&b, lo), nir_load_deref(&b, hi));
               } else if (mask & (1u << k)) {
                  nir_def *v = nir_channel(&b, value, k);
                  nir_store_deref(&b, lo, nir_unpack_64_2x32_split_x(&b, v), 1);
                  nir_store_deref(&b, hi, nir_unpack_64_2x32_split_y(&b, v), 1);
               }
            }
            if (load)
               nir_def_replace(&intr->def, nir_vec(&b, comps, n));
            else
               nir_instr_remove(instr);
            progress = true;
            continue;
         }
         if (load) {
            nir_def *comps[4];
            for (unsigned k = 0; k < intr->def.num_components; k++)
               comps[k] = nir_load_deref(&b, nir_build_deref_array(&b, base,
                                                                    nir_iadd_imm(&b, word, k)));
            nir_def_replace(&intr->def, nir_vec(&b, comps, intr->def.num_components));
         } else {
            unsigned mask = nir_intrinsic_write_mask(intr);
            for (unsigned k = 0; k < value->num_components; k++)
               if (mask & (1u << k))
                  nir_store_deref(&b, nir_build_deref_array(&b, base, nir_iadd_imm(&b, word, k)),
                                  nir_channel(&b, value, k), 1);
            nir_instr_remove(instr);
         }
         progress = true;
      }
   }
   if (progress)
      nir->scratch_size = 0;
   return sw_progress(impl, progress, nir_metadata_none);
}

/* from oosexgang/hakios-xnu-kernel common e72c3edd: demote_to_terminate (air_metal.c 922-937). demote(_if) as
 * terminate(_if): tgsi_exec has no case for DEMOTE and asserts. A discarded fragment that keeps running only
 * matters to the derivatives of its quad after the discard; softpipe's KILL ends it, which is what it can do. */
static bool
demote_to_terminate(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   if (intr->intrinsic == nir_intrinsic_demote) {
      b->cursor = nir_before_instr(&intr->instr);
      nir_terminate(b);
   } else if (intr->intrinsic == nir_intrinsic_demote_if) {
      b->cursor = nir_before_instr(&intr->instr);
      nir_terminate_if(b, intr->src[0].ssa);
   } else {
      return false;
   }
   nir_instr_remove(&intr->instr);
   return true;
}

/* from oosexgang/hakios-xnu-kernel common e72c3edd: sw_mem_access_size_align (air_metal.c 1049-1066).
 * softpipe's buffers are dwords: nir_to_tgsi stores a byte or a half of a buffer as a whole word, which zeroes
 * the bytes beside it. So a narrow buffer access is made of dwords before widen_16bit sees it -- a load with a
 * shift, a store as the pair of atomics NIR keeps for this -- which is what ir3 does for the phone. */
static nir_mem_access_size_align
sw_mem_access_size_align(nir_intrinsic_op intrin, uint8_t bytes, uint8_t bit_size,
                         uint32_t align_mul, uint32_t align_offset, bool offset_is_const,
                         enum gl_access_qualifier access, const void *cb_data)
{
   (void)intrin; (void)offset_is_const; (void)access; (void)cb_data;
   uint32_t align = nir_combined_align(align_mul, align_offset);
   if (bit_size >= 32 && align >= 4 && !(bytes & 3))
      return (nir_mem_access_size_align){ .num_components = MIN2(bytes / 4, 4),
                                          .bit_size = 32, .align = 4,
                                          .shift = nir_mem_access_shift_method_scalar };
   return (nir_mem_access_size_align){ .num_components = 1, .bit_size = 32, .align = 4,
                                       .shift = nir_mem_access_shift_method_scalar };
}

/* from oosexgang/hakios-xnu-kernel common e72c3edd: sw_fbfetch_instr and fbfetch_mask (air_metal.c 1092-1157).
 * A framebuffer fetch (`[[color(n)]]`, load_output with fb_fetch_output) as a texel fetch from a copy of the
 * attachment taken before the draw (rwa_render_draw), at the fragment's own pixel, from unit
 * RWA_FBFETCH_UNIT + n. TGSI's interpreter has no FBFETCH -- an assertion in the host's tgsi_exec. A copy before
 * the draw is what one draw sees of the draws before it. (The K40's: the pixel is read off the shader's frag
 * coord VARIABLE, which air_finalize.c turns into the position varying softpipe fills; the intrinsic upstream
 * uses reads zeros there.) */
static bool
sw_fbfetch_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   if (intr->intrinsic != nir_intrinsic_load_output || !nir_intrinsic_io_semantics(intr).fb_fetch_output)
      return false;
   unsigned rt = nir_intrinsic_io_semantics(intr).location - FRAG_RESULT_DATA0;
   if (rt >= 8)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_variable *coord = nir_get_variable_with_location(b->shader, nir_var_system_value,
                                                        SYSTEM_VALUE_FRAG_COORD, glsl_vec4_type());
   nir_def *pos = nir_f2i32(b, nir_trim_vector(b, nir_load_var(b, coord), 2));
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, 2);
   tex->op = nir_texop_txf;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->dest_type = nir_type_float32;
   tex->texture_index = RWA_FBFETCH_UNIT + rt;
   tex->sampler_index = RWA_FBFETCH_UNIT + rt;
   tex->coord_components = 2;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, pos);
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   BITSET_SET(b->shader->info.textures_used, RWA_FBFETCH_UNIT + rt);
   BITSET_SET(b->shader->info.textures_used_by_txf, RWA_FBFETCH_UNIT + rt);
   nir_def *v = nir_channels(b, &tex->def,
                             BITFIELD_MASK(intr->def.num_components) << nir_intrinsic_component(intr));
   if (intr->def.bit_size != 32)
      v = nir_f2fN(b, v, intr->def.bit_size);
   nir_def_replace(&intr->def, v);
   return true;
}

/* which attachments a fragment stage reads with a framebuffer fetch, one bit each */
static unsigned
fbfetch_mask(nir_shader *nir)
{
   unsigned mask = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic == nir_intrinsic_load_output &&
                nir_intrinsic_io_semantics(intr).fb_fetch_output) {
               unsigned rt = nir_intrinsic_io_semantics(intr).location - FRAG_RESULT_DATA0;
               if (rt < 8)
                  mask |= 1u << rt;
            }
         }
      }
   }
   return mask;
}

/* from oosexgang/hakios-xnu-kernel common e72c3edd: sw_samplerless_units (air_metal.c 1159-1177). A texture
 * instruction that takes no sampler -- a fetch, a size or level query -- finds its view by the unit TGSI names
 * for the sampler, and that number was 0 for every one of them: a kernel reading two textures read the first
 * twice. Its unit is its texture's. (Compute stages only, as upstream.) */
static void
sw_samplerless_units(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            if (!nir_tex_instr_need_sampler(tex))
               tex->sampler_index = tex->texture_index;
         }
      }
   }
}

/* The software screen's passes, in upstream's order (its finalize_for_gallium, air_metal.c 1194-1229), before
 * the frontend's own finalize: software_widen_io first (the K40's), then the rest. */
static void
software_lowering(nir_shader *nir)
{
   if (nir->info.stage == MESA_SHADER_COMPUTE)
      sw_samplerless_units(nir);
   /* (12-09, W9 A4) a compact clip- or cull-distance array (the translator's float[N] at CLIP_DIST0) as the vec4s
    * TGSI has: nir_lower_io's type_size_vec4 counts a float[6] as six slots, and nir_to_tgsi -- softpipe has no
    * compact arrays, which Gallium's GL frontend lowers exactly so for such a screen -- made each of them a CLIPDIST
    * register: semantic index 2 and up, and draw_create_vertex_shader's assertion (VectorKit's four Flyover vertex
    * functions, six clip planes). freedreno takes the compact array as it is. (The pass knows the arrays by GLSL's
    * names; the translator names them after the Metal member, so they are given GLSL's here, by location.) */
   if (nir->info.stage != MESA_SHADER_COMPUTE) {
      nir_foreach_variable_with_modes(var, nir, nir_var_shader_in | nir_var_shader_out) {
         if (!var->data.compact || !glsl_type_is_array(var->type))
            continue;
         if (var->data.location == VARYING_SLOT_CLIP_DIST0)
            var->name = ralloc_strdup(var, "gl_ClipDistance");
         else if (var->data.location == VARYING_SLOT_CULL_DIST0)
            var->name = ralloc_strdup(var, "gl_CullDistance");
      }
      bool vec4s = false;
      NIR_PASS(vec4s, nir, nir_lower_clip_cull_distance_to_vec4s);
      if (vec4s) {
         /* (the old array is a shader_temp now, its stores left for dead code -- GL's linker's next two steps,
          * or nir_to_tgsi meets them as "Unknown intrinsic: store_deref") */
         nir_fixup_deref_modes(nir);
         NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_shader_temp, NULL);
      }
   }
   software_widen_io(nir);
   NIR_PASS(_, nir, constant_data_to_ubo, RWA_SW_CONSTANT_UBO);
   NIR_PASS(_, nir, nir_lower_mem_access_bit_sizes,
            &(nir_lower_mem_access_bit_sizes_options){
               .callback = sw_mem_access_size_align, .modes = nir_var_mem_ssbo,
               .may_lower_unaligned_stores_to_atomics = true });
   /* (its byte of a dword comes out as unpack_32_4x8, which widen_16bit does not take apart: to shifts and
    * masks first) */
   NIR_PASS(_, nir, nir_lower_pack);
   NIR_PASS(_, nir, nir_copy_prop);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, widen_16bit);
   NIR_PASS(_, nir, nir_shader_alu_pass, lp_split_ffma, nir_metadata_control_flow, NULL);
   NIR_PASS(_, nir, nir_shader_alu_pass, sw_lower_irem, nir_metadata_control_flow, NULL);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, demote_to_terminate, nir_metadata_control_flow, NULL);
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      bool fetched = false;
      NIR_PASS(fetched, nir, nir_shader_intrinsics_pass, sw_fbfetch_instr, nir_metadata_control_flow, NULL);
      if (fetched) {
         nir->info.fs.uses_fbfetch_output = false;
         nir->info.outputs_read = 0;
      }
   }
   NIR_PASS(_, nir, scratch_to_temp_array);
   NIR_PASS(_, nir, nir_opt_dce);
}

/* (12-09, W9 A4) LLVMPIPE ONLY (the PC's bench: the sweep runs subgroup code there, which TGSI cannot express).
 * llvmpipe takes NIR through gallivm's own backend and none of softpipe's TGSI gaps are its gaps -- it has 8- and
 * 16-bit arithmetic, ffma, irem, scratch -- so software_lowering is not for it. What it lacks of what the frontend
 * hands a Gallium driver, before air_finalize_for_gallium: load_constant (the constant data as a constant buffer it
 * has, sw_constant_ubo), demote (terminate), a framebuffer fetch as load_output (sw_fbfetch_instr, as on softpipe:
 * rwa_render_draw binds the copies for every software screen). */
static void
llvmpipe_lowering(nir_shader *nir, struct pipe_screen *screen)
{
   NIR_PASS(_, nir, constant_data_to_ubo, sw_constant_ubo(screen, nir));
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, demote_to_terminate, nir_metadata_control_flow, NULL);
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      bool fetched = false;
      NIR_PASS(fetched, nir, nir_shader_intrinsics_pass, sw_fbfetch_instr, nir_metadata_control_flow, NULL);
      if (fetched) {
         nir->info.fs.uses_fbfetch_output = false;
         nir->info.outputs_read = 0;
      }
   }
}

/* ... and after it what a GL or Vulkan frontend does for llvmpipe and this library did not (12-09: 96 of the sweep's
 * 418 llvmpipe functions died making or running the pipeline -- comparisons as 1-bit booleans its do_alu_action has
 * no case for, a 1-bit local its register lowering declares 32 bits wide, quad operations its visit_intrinsic does
 * not take): the subgroup operations it has no case for rewritten into the ones it has (quad and rotate into
 * shuffles, first_invocation into a ballot -- nir_lower_subgroups, with llvmpipe's own options plus those), the
 * samplers and textures the code uses named in the info -- llvmpipe compiles the bound samplers' states into the
 * variant for
 * those, and nothing else sets samplers_used (upstream's, "glassref, 28 Oct") -- and screen->finalize_nir, which is
 * llvmpipe's lp_build_opt_nir: its texture, ALU and subgroup lowering and nir_lower_bool_to_int32. (Mesa 25.0's
 * llvmpipe has an ffma of its own: upstream's lp_split_ffma is not needed here.) */
static void
llvmpipe_finalize(nir_shader *nir, struct pipe_screen *screen)
{
   uint64_t width = 0;
   compute_cap(screen, PIPE_COMPUTE_CAP_SUBGROUP_SIZES, &width);   /* lp_native_vector_width / 32 */
   const nir_lower_subgroups_options subgroups = {
      .subgroup_size = width ? (uint8_t)width : 8,
      .ballot_bit_size = 32,
      .ballot_components = 1,
      .lower_to_scalar = true,
      .lower_subgroup_masks = true,
      .lower_relative_shuffle = true,
      .lower_inverse_ballot = true,
      .lower_vote_bool_eq = true,
      .lower_first_invocation_to_ballot = true,
      .lower_quad = true,
      .lower_quad_broadcast_dynamic = true,
      .lower_quad_vote = true,
      .lower_rotate_to_shuffle = true,
      .lower_rotate_clustered_to_shuffle = true,
   };
   NIR_PASS(_, nir, nir_lower_subgroups, &subgroups);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            if (tex->texture_index < ARRAY_SIZE(nir->info.textures_used) * BITSET_WORDBITS)
               BITSET_SET(nir->info.textures_used, tex->texture_index);
            if (nir_tex_instr_need_sampler(tex) &&
                tex->sampler_index < ARRAY_SIZE(nir->info.samplers_used) * BITSET_WORDBITS)
               BITSET_SET(nir->info.samplers_used, tex->sampler_index);
         }
      }
   }
   /* (W10 P3.2) and is_helper_invocation, which llvmpipe has no case for either (it has load_helper_invocation):
    * a fragment quad vote's helper lanes (air_intrinsics.c quad_vote; CoreRE's fsOverdrawDebug) -- NIR's own
    * lowering, a variable demotes clear, into SSA again */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      bool helpers = false;
      NIR_PASS(helpers, nir, nir_lower_is_helper_invocation);
      if (helpers) {
         NIR_PASS(_, nir, nir_lower_vars_to_ssa);
         NIR_PASS(_, nir, nir_opt_dce);
      }
   }
   /* (W10 P3.2) the translator's block-end markers (air_to_nir.c: a nop where a block's phi stores go), which
    * llvmpipe's visit_intrinsic has no case for: CoreRE's fsOverdrawDebug, a fragment function of one block whose
    * quad vote is its only work, kept one to here ("Unsupported intrinsic: @nop" in the sweep) */
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_nop)
               nir_instr_remove(instr);
         }
      }
   }
   if (screen->finalize_nir)
      free(screen->finalize_nir(screen, nir));
}

/* What a Gallium driver expects of a shader it is handed -- (the K40's, 11-18) one function of the frontend now,
 * air_finalize_for_gallium (air_finalize.c), the road the PC's ir3_compiler takes too (air-ir3.patch): until 11-18
 * the PC did its own passes, and a lowering that lived only here was never exercised there (round b84).
 * (12-09) On softpipe -- the PC's test bench, never the phone -- software_lowering first.
 * (12-09, W9 A4) On llvmpipe -- the bench's renderer for subgroup code -- llvmpipe_lowering first, the I/O left as
 * variables, llvmpipe_finalize last. Any other screen (freedreno) gets exactly air_finalize_for_gallium. */
static void
finalize_for_gallium(nir_shader *nir, struct pipe_screen *screen, bool base_group)
{
   if (screen_is_softpipe(screen)) {
      software_lowering(nir);
   } else if (screen_is_llvmpipe(screen)) {
      llvmpipe_lowering(nir, screen);
      air_finalize_for_gallium_io(nir, screen->caps.fs_position_is_sysval, base_group, false);
      llvmpipe_finalize(nir, screen);
      return;
   }
   air_finalize_for_gallium(nir, screen->caps.fs_position_is_sysval, base_group);
}

/* The descriptor has dword granularity. Reserve a constant binding only
 * for a stage that needs sub-dword addressing. Include narrow members of
 * otherwise dword-aligned structs, without relaxing those structs' own
 * offset validation. Native uint/float-only shaders keep their old NIR.
 * This operates on the pipeline's private translation after both caches.
 */
static bool
prepare_ssbo_bytes(struct rwa_device *device, nir_shader *nir, const struct air_shader_info *info,
                   struct air_ssbo_bytes *layout, char *why, size_t why_size)
{
   *layout = (struct air_ssbo_bytes){ 0 };
   uint32_t used = 0, device_mask = 0;
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      if (r->index >= 32 || (r->unused && r->argbuf_set == ~0u))
         continue;
      uint32_t bit = 1u << r->index;
      if (r->kind == AIR_RESOURCE_CONSTANT_BUFFER)
         used |= bit;
      if (r->kind != AIR_RESOURCE_DEVICE_BUFFER)
         continue;
      device_mask |= bit;
      if (r->type_align == 1)
         layout->byte_mask |= bit;
      else if (r->type_align == 2)
         layout->half_mask |= bit;
   }
   if (!device_mask)
      return true;

   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            bool store = intr->intrinsic == nir_intrinsic_store_ssbo;
            if (!store && intr->intrinsic != nir_intrinsic_load_ssbo)
               continue;
            unsigned bits = store ? intr->src[0].ssa->bit_size : intr->def.bit_size;
            if (bits >= 32 && nir_intrinsic_align(intr) >= 4)
               continue;
            unsigned slot = nir_src_as_uint(intr->src[store ? 1 : 0]);
            if (slot < 32 && (device_mask & (1u << slot)) && !(layout->half_mask & (1u << slot)))
               layout->byte_mask |= 1u << slot;
         }
      }
   }
   if (!(layout->byte_mask | layout->half_mask))
      return true;

   /* Preserve the software renderer's separate constant data. FD650
    * handles Metal slots 0..30 (the same range as normal UBOs). */
   unsigned limit = device->software && screen_is_llvmpipe(device->screen) ?
                    RWA_LP_CONSTANT_UBOS - !!nir->constant_data_size : RWA_SW_CONSTANT_UBO;
   uint32_t free_slots = BITFIELD_MASK(limit) & ~used;
   if (!free_slots) {
      say(why, why_size, "no free constant buffer for device byte ranges");
      return false;
   }
   layout->ubo = __builtin_ctz(free_slots);
   air_lower_ssbo_bytes(nir, layout->ubo, layout->byte_mask, layout->half_mask);
   return true;
}

/* the shader's constant data where constant_data_to_ubo made it read from (software screens) */
static void
sw_bind_constant_data(struct rwa_device *device, enum pipe_shader_type stage, const nir_shader *nir)
{
   struct pipe_context *pipe = device->pipe;

   if (!nir || !nir->constant_data_size)
      return;
   struct pipe_constant_buffer cdata = {
      .user_buffer = nir->constant_data, .buffer_size = nir->constant_data_size,
   };
   unsigned slot = sw_constant_ubo(pipe->screen, nir);
   pipe->set_constant_buffer(pipe, stage, slot, false, &cdata);
   /* (2026-12-09, W10 P0.3) a copy of another kind (rwa_device.bind_counts), and the slot no longer what it held */
   device->bind_counts[RWA_BC_COPY_OTHER]++;
   device->bind_counts[RWA_BC_COPY_OTHER_BYTES] += nir->constant_data_size;
   int k = stage == PIPE_SHADER_FRAGMENT ? 0 : stage == PIPE_SHADER_VERTEX ? 1 : -1;
   if (k >= 0 && slot < PIPE_MAX_CONSTANT_BUFFERS)
      device->held[k].cb[slot].res = NULL;
}

/*
 * (2026-12-09, W10 P2b) The device's switches, from the environment (the K40's driver sets them from boot-args,
 * alioth_metal.m).
 *
 * HAKIOS_METAL_UBO_ALIGN=16 (or 32): a constant buffer at an offset of that multiple is bound where it is instead of
 * being copied (bind_stage). freedreno's 64 (freedreno_screen.c: constant_buffer_offset_alignment = 64, with no
 * reason given; turnip's minUniformBufferOffsetAlignment is 64 the same way) is not what its own code needs of the
 * address, as far as the code and the register database show:
 *   - the UBO descriptor is a byte address (a6xx.xml A6XX_UBO: BASE_LO 0-31, BASE_HI 0-16, no shr), and
 *     fd6_emit_ubos writes the binding's offset into it as it is: an ldc through it has no alignment of its own;
 *   - the ranges ir3 pushes into the constant file go through CP_LOAD_STATE6 SS6_INDIRECT, whose EXT_SRC_ADDR is
 *     dword-granular (adreno_pm4.xml: low 2, shr 2); ir3_emit_user_consts asserts only (offset % 16) == 0 of the
 *     source (the binding's offset plus the range's start), and fd6_emit_const_bo asserts dst_off % 4 and
 *     num_unit % 4 -- the destination and the size in units of four vec4s, 64 bytes, which is ir3's
 *     const_upload_unit (4 from a4xx on, ir3_compiler.c); ir3_nir_analyze_ubo_ranges rounds each range to that
 *     unit RELATIVE TO THE BINDING (get_ubo_load_range), so a 16-byte binding offset keeps the source 16-aligned.
 * So 64 is the granularity of what is pushed, and 16 is what freedreno itself checks. Whether the A650's command
 * processor reads a 16-aligned source correctly is not in any of that: System Check's pix.draw.ubo_offsets is the
 * test (work/out/w10/pix-ubo-offsets.md). A diagnostic: it only ever lowers the screen's number, never below 16
 * (Metal's 4 would put a binding inside a vec4).
 *
 * HAKIOS_METAL_UBO_RANGE=1: rwa_device.ubo_range. HAKIOS_METAL_BIND_FILTER=1: rwa_device.bind_filter (P2c).
 */
static void
device_switches(struct rwa_device *device)
{
   const char *e = getenv("HAKIOS_METAL_UBO_ALIGN");

   if (e) {
      unsigned want = (unsigned)atoi(e);

      if ((want == 16 || want == 32) && want < device->ubo_offset_align)
         device->ubo_offset_align = want;
   }
   /* The FD650 Gallium cap is the base alignment. fd6_ssbo_descriptor
    * uses fdl6_buffer_view_init(R32_UINT), which puts the low six bits
    * into STARTOFFSETTEXELS in dwords. The binding keeps its exact offset
    * and remaining size. Never round a writable offset or stage a copy. */
   e = getenv("HAKIOS_METAL_SSBO_DWORD");
   if (!device->software && device->ssbo_offset_align == 64 &&
       strcmp(device->screen->get_name(device->screen), "FD650") == 0 &&
       !(e && e[0] == '0'))
      device->ssbo_offset_align = 4;
   /* fd6-compute-views.patch advertises this only with the enlarged
    * texture cache. Older backends have 16-element sequence arrays. */
   device->compute_views = RWA_MAX_TEXTURES;
   e = getenv("HAKIOS_METAL_COMPUTE_VIEWS");
   if (!device->software && !(e && e[0] == '0') &&
       device->screen->get_shader_param &&
       device->screen->get_shader_param(device->screen, PIPE_SHADER_COMPUTE,
                                         PIPE_SHADER_CAP_MAX_SAMPLER_VIEWS) >= RWA_COMPUTE_VIEWS)
      device->compute_views = RWA_COMPUTE_VIEWS;
   e = getenv("HAKIOS_METAL_FLAT_FIRST");
   device->flat_first = !(e && e[0] == '0');
   e = getenv("HAKIOS_METAL_UBO_RANGE");
   device->ubo_range = e && e[0] == '1';
   e = getenv("HAKIOS_METAL_BIND_FILTER");   /* (W10 P2c: rwa_device.bind_filter) */
   device->bind_filter = e && e[0] == '1';
   e = getenv("HAKIOS_METAL_DRAW_LEAN");     /* (W11 A2: rwa_device.draw_lean) */
   device->draw_lean = e && e[0] == '1';
   device->lean_gen = 1;                     /* (0 is a cache's "nothing stored") */
   e = getenv("HAKIOS_METAL_MIXED_SIZES");   /* (S2.1: rwa_device.mixed_sizes) */
   device->mixed_sizes = e && e[0] == '1';
   e = getenv("HAKIOS_METAL_MSAA_UBWC");     /* (2026-12-23: rwa_device.msaa_no_ubwc, off with "1" only) */
   device->msaa_no_ubwc = !(e && e[0] == '1');
   e = getenv("HAKIOS_METAL_STENCIL_CLAMP");     /* (2026-12-22: rwa_device.stencil_ref_mask, on with "0" only) */
   device->stencil_ref_mask = e && e[0] == '0';
   e = getenv("HAKIOS_METAL_STENCIL_TWOFACE");   /* (rwa_device.stencil_twoface; 2026-12-23: off with "0" only) */
   device->stencil_twoface = !(e && e[0] == '0');
   e = getenv("HAKIOS_METAL_LINK_NAMES");     /* (2026-12-23: rwa_device.link_names) */
   device->link_names = !(e && e[0] == '0');   /* (12-23: on unless "0") */
   e = getenv("HAKIOS_METAL_DRAW_PHASES");    /* (2026-12-23: rwa_device.draw_phases, a diagnostic) */
   device->draw_phases = e && e[0] == '1';
}

struct rwa_device *
rwa_device_open(char *why, size_t why_size)
{
   struct rwa_device *device = calloc(1, sizeof(*device));
   if (!device) {
      say(why, why_size, "out of memory making a device");
      return NULL;
   }

   /* NIR's type system is a process-wide singleton with a reference count; the
    * translator builds types, so it has to be up before air_to_nir and may go down
    * again when the last device closes.
    */
   glsl_type_singleton_init_or_ref();

   /* RWA_SOFTWARE=1 asks for softpipe -- a rasterizer in plain C that needs nothing of
    * the machine but its processor. It is how this library is tested without the phone
    * (tools/mesa/air/air_metal_test.c) and it is air_run's AIR_RUN_SOFTWARE under
    * another name. A driver never sets it: on the device the only screen worth opening
    * is the Adreno's, and if there is none, saying so is more use than quietly
    * computing the answer on the processor at a thousandth of the speed.
    */
   bool software = debug_get_bool_option("RWA_SOFTWARE", false);
   device->software = software;
   /* (the K40's, 11-17) the translation cache (translate_cached) */
   pthread_mutex_init(&device->xlat_lock, NULL);
   device->xlat_ctx = ralloc_context(NULL);

#ifdef GALLIUM_FREEDRENO
   if (!software) {
      int fd = drmOpenWithType("msm", NULL, DRM_NODE_RENDER);
      if (fd < 0) {
         /* The ordinary case on this port, and not an error anybody should be
          * surprised by: without gpu=1 the kernel starts no RedwoodGPU service, so
          * there is no msm device for the shim to open (tools/mesa/redwood-drm).
          */
         say(why, why_size, "there is no GPU here: no msm device to open, which is what "
                            "a kernel booted without gpu=1 looks like");
         goto fail;
      }

      /* The driver option cache has to be real, not a zeroed struct: fd_screen_create
       * passes it straight to driParseConfigFiles, which dereferences it. A zeroed one
       * died at address 0x10 on the phone -- the first thing air_run ever did on a
       * machine that has a GPU, and invisible on any machine that has not. This is the
       * sequence osmesa_create_gpu_screen() uses in tools/mesa/freedreno-darwin.patch,
       * which is the one CoreAnimation goes through on this device daily.
       *
       * static, because fd_screen keeps the cache it was given rather than copying it.
       * One screen per process is what a Metal device amounts to; a second device would
       * share these, which is why the parse below is done once.
       */
      static const driOptionDescription freedreno_options[] = {
#include "freedreno/driinfo_freedreno.h"
      };
      static driOptionCache info, cache;
      static struct pipe_screen_config config;
      static bool options_parsed = false;

      if (!options_parsed) {
         driParseOptionInfo(&info, freedreno_options, ARRAY_SIZE(freedreno_options));
         driParseConfigFiles(&cache, &info, 0, "msm", NULL, NULL, NULL, 0, NULL, 0);
         config.options = &cache;
         config.options_info = &info;
         options_parsed = true;
      }

      device->screen = fd_drm_screen_create_renderonly(fd, NULL, &config);
      if (!device->screen) {
         say(why, why_size, "the kernel's msm device opened but freedreno made no screen "
                            "for it, so this GPU is present and unusable");
         goto fail;
      }
   }
#else
   if (!software) {
      say(why, why_size, "this build of the library has no GPU driver in it, only "
                         "software rasterisation");
      goto fail;
   }
#endif

   if (!device->screen)
      device->screen = sw_screen_create(null_sw_create());
   if (!device->screen) {
      say(why, why_size, "no Gallium screen could be created at all");
      goto fail;
   }

   device->nir_options =
      device->screen->get_compiler_options(device->screen, PIPE_SHADER_IR_NIR,
                                           PIPE_SHADER_COMPUTE);
   if (!device->nir_options) {
      say(why, why_size, "%s takes no NIR, so no Metal shader can be given to it",
          device->screen->get_name(device->screen));
      goto fail;
   }

   /* The context, one per device: it is what compiles a shader, binds buffers, launches
    * a grid and hands out fences. Flags zero on purpose -- not PIPE_CONTEXT_PREFER_THREADED,
    * so there is no Gallium worker thread between this library and the driver. A map held
    * across a dispatch (rwa_buffer_map) is a direct mapping of the kernel's buffer only
    * while that is true.
    */
   device->pipe = device->screen->context_create(device->screen, NULL, 0);
   if (!device->pipe) {
      say(why, why_size, "%s gave no context, so nothing can be dispatched on it",
          device->screen->get_name(device->screen));
      goto fail;
   }

   /* The two numbers Metal requires of every pipeline and its own base class answers
    * with nothing (docs/metal.md 10.8). They are properties of the screen, asked once.
    *
    * max_threads_per_group: freedreno answers 1024, which is threadsize_base (64) times
    * max_waves (16) for the a635, and softpipe answers 1024 as well.
    *
    * thread_execution_width: freedreno answers 32 and Mesa's own comment beside that
    * number is a TODO. The a635's wave is 64 threads, doubled to 128 for a variant ir3
    * compiles double-wide -- fd6_get_compute_state_info reads exactly that, but only
    * off a compiled state object, which needs the threadgroup size a pipeline has not
    * been given yet. So what a driver reports as -threadExecutionWidth here is Mesa's
    * belief about the chip rather than the chip; it is a hint for choosing a
    * threadgroup size, and the dispatch below checks the size it is actually given
    * against the compiled variant, where the number is the hardware's.
    */
   uint64_t v;
   device->max_threads_per_group =
      compute_cap(device->screen, PIPE_COMPUTE_CAP_MAX_THREADS_PER_BLOCK, &v) ? v : 0;
   device->thread_execution_width =
      compute_cap(device->screen, PIPE_COMPUTE_CAP_SUBGROUP_SIZES, &v) ? v : 1;

   /* Start with the screen's alignment. Zero means no constraint. */
   device->ubo_offset_align = MAX2(device->screen->caps.constant_buffer_offset_alignment, 1);
   device->ssbo_offset_align = MAX2(device->screen->caps.shader_buffer_offset_alignment, 1);
   device_switches(device);   /* (2026-12-09, W10) */

   return device;

fail:
   if (device->pipe)
      device->pipe->destroy(device->pipe);
   if (device->screen)
      device->screen->destroy(device->screen);
   free(device);
   glsl_type_singleton_decref();
   return NULL;
}

/* (the K40's, 11-16) rwa_device.kept: a stage's kept views and samplers out of the context, and forgotten */
static void
kept_drop_stage(struct rwa_device *device, unsigned k)
{
   struct pipe_context *pipe = device->pipe;
   enum pipe_shader_type stage = k ? PIPE_SHADER_VERTEX : PIPE_SHADER_FRAGMENT;

   if (device->kept[k].num_views)
      pipe->set_sampler_views(pipe, stage, 0, 0, device->kept[k].num_views, false, NULL);
   if (device->kept[k].num_samplers) {
      void *none[RWA_MAX_TEXTURES] = { 0 };
      pipe->bind_sampler_states(pipe, stage, 0, device->kept[k].num_samplers, none);
   }
   if (device->kept[k].num_images)   /* (W11 A2: HAKIOS_METAL_DRAW_LEAN=1 only) */
      pipe->set_shader_images(pipe, stage, 0, 0, device->kept[k].num_images, NULL);
   memset(&device->kept[k], 0, sizeof(device->kept[k]));
}

static void
kept_drop(struct rwa_device *device)
{
   kept_drop_stage(device, 0);
   kept_drop_stage(device, 1);
}

/* (2026-12-10, W11 A2) whether a kept image is of this resource (then kept_drop as the texture goes, so that the
 * context lets go of its reference now and not at the stage's next image bind) */
static bool
kept_holds_image(const struct rwa_device *device, const struct pipe_resource *res)
{
   for (unsigned k = 0; res && k < 2; k++)
      for (unsigned i = 0; i < device->kept[k].num_images; i++)
         if (device->kept[k].images[i].resource == res)
            return true;
   return false;
}

/* whether a view or a sampler state is among what is kept bound (then kept_drop before it goes) */
static bool
kept_holds(const struct rwa_device *device, const void *view, const void *sampler)
{
   for (unsigned k = 0; k < 2; k++) {
      for (unsigned i = 0; view && i < device->kept[k].num_views; i++)
         if (device->kept[k].views[i] == view)
            return true;
      for (unsigned i = 0; sampler && i < device->kept[k].num_samplers; i++)
         if (device->kept[k].samplers[i] == sampler)
            return true;
   }
   return false;
}

void
rwa_device_close(struct rwa_device *device)
{
   if (!device)
      return;
   kept_drop(device);
   if (device->default_sampler)
      device->pipe->delete_sampler_state(device->pipe, device->default_sampler);
   if (device->metal_default_sampler)
      device->pipe->delete_sampler_state(device->pipe, device->metal_default_sampler);
   device->pipe->destroy(device->pipe);
   device->screen->destroy(device->screen);
   ralloc_free(device->xlat_ctx);   /* (the K40's, 11-17: the translation cache) */
   pthread_mutex_destroy(&device->xlat_lock);
   free(device);
   glsl_type_singleton_decref();
}

const char *
rwa_device_name(struct rwa_device *device)
{
   /* Mesa's own name for the chip it opened ("Adreno 7c+ Gen 3"), which is where
    * -[RedwoodMetalDevice name] gets the half it does not read out of the kernel.
    */
   const char *name = device->screen->get_name(device->screen);
   return name ? name : "unknown GPU";
}

struct rwa_buffer *
rwa_buffer_create(struct rwa_device *device, size_t size, char *why, size_t why_size)
{
   /* Keep the API length exact and back the last descriptor dword in
    * full. A rounded length must itself fit Gallium's 32-bit width0. */
   if (size == 0 || size > UINT32_MAX - 3u) {
      say(why, why_size, "a buffer of %zu bytes: the dword-rounded backing must fit in 32 bits and "
                         "zero is not a buffer", size);
      return NULL;
   }

   struct rwa_buffer *buffer = calloc(1, sizeof(*buffer));
   if (!buffer) {
      say(why, why_size, "out of memory making a buffer");
      return NULL;
   }
   buffer->device = device;
   buffer->size = size;

   /* All three bindings, because which one this buffer is cannot be known yet: Metal's
    * [[buffer(n)]] is one index space and the shader decides whether the parameter at n
    * is `device` (an SSBO) or `constant` (a UBO), and rwa_dispatch binds whichever the
    * module declared. A driver allocating a buffer has no shader in hand at all.
    *
    * PIPE_BIND_INDEX_BUFFER for the same reason one step further out: an application's
    * MTLBuffer becomes an index buffer at the draw that names it one
    * (-drawIndexedPrimitives:...indexBuffer:), not at the allocation, so the bind this
    * resource was created with has to allow it. Neither back end here places a buffer
    * differently for it -- freedreno's buffers are linear whatever the bind is -- but a
    * resource that does not declare what it is used for is a resource the next driver
    * is entitled to put somewhere a draw cannot read.
    *
    * PIPE_USAGE_STAGING: this is memory the processor reads and writes as much as the
    * GPU does, which is what a Metal buffer is, and it is what air_run asks for the
    * buffers it fills and reads back.
    */
   buffer->res = pipe_buffer_create(device->screen,
                                    PIPE_BIND_SHADER_BUFFER | PIPE_BIND_CONSTANT_BUFFER |
                                    PIPE_BIND_INDEX_BUFFER,
                                    PIPE_USAGE_STAGING, (size + 3) & ~(size_t)3);
   if (!buffer->res) {
      say(why, why_size, "the GPU driver would not allocate %zu bytes. After a few dozen "
                         "allocations in one boot this driver starts refusing outright "
                         "(docs/air.md section 4)", size);
      free(buffer);
      return NULL;
   }

   /* Mapped once, for the buffer's whole life, because the contract has no unmap: the
    * driver holds one pointer and writes through it whenever it likes. That is cheap
    * rather than clever here -- for a linear buffer freedreno's map is the kernel's own
    * mapping of the GEM object, write combined, with no cache of this processor between
    * the program and what the GPU reads (docs/metal.md 10.11), so there is nothing to
    * flush and nothing to copy, and -[MTLBuffer didModifyRange:] has nothing to do.
    *
    * READ as well as WRITE: it is what tells the driver this mapping must be the real
    * buffer and not a write-only staging copy it would upload later.
    */
   buffer->map = pipe_buffer_map(device->pipe, buffer->res,
                                 PIPE_MAP_READ | PIPE_MAP_WRITE, &buffer->xfer);
   if (!buffer->map) {
      say(why, why_size, "%zu bytes were allocated but could not be mapped for the "
                         "processor", size);
      pipe_resource_reference(&buffer->res, NULL);
      free(buffer);
      return NULL;
   }
   return buffer;
}

void *
rwa_buffer_map(struct rwa_buffer *buffer)
{
   return buffer->map;
}

/*
 * (the K40's) A blit encoder's buffer copy and fill by the GPU. The driver did both by the
 * processor, after waiting for everything before them on the GPU -- and VectorKit's command
 * buffers carry six or seven blits each, so that was 1242 waits in 2.1 s (metal_stats=1,
 * logs/101521). freedreno does both on the 2D engine in a batch of their own (fd6_blitter.cc:
 * emit_blit_buffer through resource_copy_region, fd6_clear_buffer), ordered against the batches
 * that write what they read by its resource tracking and flushed without a wait, so they take
 * their place in the work and nobody stands still for them.
 */
int
rwa_buffer_copy(struct rwa_buffer *dst, size_t dst_offset, struct rwa_buffer *src,
                size_t src_offset, size_t size, char *why, size_t why_size)
{
   if (!dst || !src || dst->device != src->device) {
      say(why, why_size, "a buffer copy needs two buffers of one device");
      return -1;
   }
   if (dst_offset > dst->size || size > dst->size - dst_offset ||
       src_offset > src->size || size > src->size - src_offset) {
      say(why, why_size, "a buffer copy of %zu bytes from %zu of a %zu-byte buffer to %zu of a "
                         "%zu-byte one runs past an end", size, src_offset, src->size,
          dst_offset, dst->size);
      return -1;
   }
   if (size == 0)
      return 0;
   struct pipe_box box;
   u_box_1d((int)src_offset, (int)size, &box);
   dst->device->pipe->resource_copy_region(dst->device->pipe, dst->res, 0, (unsigned)dst_offset,
                                           0, 0, src->res, 0, &box);
   return 0;
}

int
rwa_buffer_fill(struct rwa_buffer *buffer, size_t offset, size_t size, unsigned char value,
                char *why, size_t why_size)
{
   if (!buffer) {
      say(why, why_size, "a fill needs a buffer");
      return -1;
   }
   if (offset > buffer->size || size > buffer->size - offset) {
      say(why, why_size, "a fill of %zu bytes from %zu of a %zu-byte buffer runs past its end",
          size, offset, buffer->size);
      return -1;
   }
   if (size == 0)
      return 0;
   buffer->device->pipe->clear_buffer(buffer->device->pipe, buffer->res, (unsigned)offset,
                                      (unsigned)size, &value, 1);
   return 0;
}

size_t
rwa_buffer_size(struct rwa_buffer *buffer)
{
   return buffer->size;
}

void
rwa_buffer_destroy(struct rwa_buffer *buffer)
{
   if (!buffer)
      return;
   /* Out of every argument-buffer record that named it, and then its own records go:
    * see argbuf_scrub -- a pointer left in a record is memory this library would
    * dereference at the next draw, where Metal's own stale handle would at worst be
    * read by the GPU.
    */
   argbuf_scrub(buffer->device, buffer, NULL, NULL);
   argbuf_forget_all(buffer);
   buffer->device->lean_gen++;   /* (W11 A2: its address may come back as a new buffer; rwa_device.draw_lean) */
   pipe_buffer_unmap(buffer->device->pipe, buffer->xfer);
   pipe_resource_reference(&buffer->res, NULL);
   free(buffer);
}

/* Metal's own numbers, which the contract hands over raw (air_metal.h) and which this
 * file is the only one to have to know. Spelled out rather than compared as literals,
 * because a refusal that says "type 9" helps nobody and the names are the vocabulary
 * the caller used.
 */
enum {
   RWA_TYPE_1D = 0, RWA_TYPE_1D_ARRAY = 1,
   RWA_TYPE_2D = 2, RWA_TYPE_2D_ARRAY = 3, RWA_TYPE_2D_MULTISAMPLE = 4,
   RWA_TYPE_CUBE = 5, RWA_TYPE_CUBE_ARRAY = 6,
   RWA_TYPE_3D = 7, RWA_TYPE_2D_MULTISAMPLE_ARRAY = 8, RWA_TYPE_TEXTURE_BUFFER = 9,
};

enum {   /* MTLTextureUsage, a mask */
   RWA_USAGE_SHADER_READ = 0x1, RWA_USAGE_SHADER_WRITE = 0x2,
   RWA_USAGE_RENDER_TARGET = 0x4, RWA_USAGE_PIXEL_FORMAT_VIEW = 0x10,
   RWA_USAGE_SHADER_ATOMIC = 0x20,
};

/*
 * (the K40's, 2026-12-06; from oosexgang/hakios-xnu-kernel common 6ed22de7 "texture usage bits past Metal's
 * published ones are hints" and the idea of 22e6af71 "a texture read whatever its usage") Boot-arg
 * metal_usage_relax=1 (or RWA_USAGE_RELAX=1 in a host build): usage bits past the published ones are hints, not a
 * refusal; ShaderAtomic counts as a write; and a colour texture made without ShaderRead is still made sampleable where
 * the GPU allows it, as Apple's driver samples it (only Metal's validation layer holds a draw to the usage). Off: as
 * before. Asked once.
 */
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
static bool
rwa_usage_relax(void)
{
   static int relax = -1;
   if (relax < 0) {
      const char *e = getenv("RWA_USAGE_RELAX");
      relax = e != NULL && e[0] == '1';
#ifdef __APPLE__
      char args[1100] = "";
      size_t len = sizeof(args) - 1;
      if (!relax && sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0)
         relax = strstr(args, "metal_usage_relax=1") != NULL;
#endif
   }
   return relax != 0;
}

enum {   /* MTLSamplerAddressMode -- and see sampler_state_from_air about its numbering */
   RWA_ADDRESS_CLAMP_TO_EDGE = 0, RWA_ADDRESS_MIRROR_CLAMP_TO_EDGE = 1,
   RWA_ADDRESS_REPEAT = 2, RWA_ADDRESS_MIRROR_REPEAT = 3,
   RWA_ADDRESS_CLAMP_TO_ZERO = 4, RWA_ADDRESS_CLAMP_TO_BORDER = 5,
};

enum {   /* MTLSamplerMinMagFilter, MTLSamplerMipFilter */
   RWA_FILTER_NEAREST = 0, RWA_FILTER_LINEAR = 1,
   RWA_MIP_NOT_MIPMAPPED = 0, RWA_MIP_NEAREST = 1, RWA_MIP_LINEAR = 2,
};

static const char *
texture_type_name(unsigned type)
{
   static const char *const names[] = {
      "MTLTextureType1D", "MTLTextureType1DArray", "MTLTextureType2D",
      "MTLTextureType2DArray", "MTLTextureType2DMultisample", "MTLTextureTypeCube",
      "MTLTextureTypeCubeArray", "MTLTextureType3D", "MTLTextureType2DMultisampleArray",
      "MTLTextureTypeTextureBuffer",
   };
   return type < ARRAY_SIZE(names) ? names[type] : NULL;
}

/*
 * MTLPixelFormat in Gallium's terms, and only where the two name the same bytes.
 *
 * Every entry is a format whose channels are whole bytes or whole 16- or 32-bit words,
 * so the translation is the identity on memory and there is nothing in it to get subtly
 * wrong.
 *
 * What is deliberately absent is everything packed into a 32-bit word -- RGB10A2Unorm,
 * RG11B10Float, RGB9E5, the XR formats. Those names order their channels by one
 * convention and Gallium's by another, and a mistake there does not fail: it shifts a
 * channel by two bits in a texture that still looks like a texture. docs/air.md has
 * both shapes of that already -- zero printed as clamp_to_border by one of Apple's own
 * binaries while it means clamp_to_zero (3.3), and three shaders that "passed" against
 * a 2D texture bound where they sample a 3D one (5). A declined format is one sentence;
 * an almost-right one is a wrong picture nobody reports.
 *
 * THE FOUR PACKED 16-BIT FORMATS ARE HERE, and they were the same refusal until the
 * convention on each side was read rather than assumed. The window server asks for one
 * of them -- MTLPixelFormatBGR5A1Unorm, 43 -- twice a boot, for the home screen.
 *
 * Gallium's side is mechanical: the generated unpackers in u_format_table.c say which
 * bits each name means, and on a little-endian host the FIRST channel of a packed name
 * is at the LEAST significant bits. PIPE_FORMAT_B5G6R5_UNORM reads blue out of bits
 * 0-4, green out of 5-10 and red out of 11-15; PIPE_FORMAT_B5G5R5A1_UNORM reads blue
 * 0-4, green 5-9, red 10-14 and alpha at bit 15.
 *
 * Metal's side is one bit of information: does MTLPixelFormat list a packed format's
 * COLOUR channels from the least significant end or the most? Gallium happens to carry
 * both spellings of every one of these, so the two readings are both expressible and
 * they EXCHANGE RED AND BLUE, leaving the alpha where the name puts it:
 *
 *    Metal                 colours from the LOW end   colours from the HIGH end
 *    40 B5G6R5Unorm        B5G6R5_UNORM               R5G6B5_UNORM
 *    41 A1BGR5Unorm        A1B5G5R5_UNORM             A1R5G5B5_UNORM
 *    42 ABGR4Unorm         A4B4G4R4_UNORM             A4R4G4B4_UNORM
 *    43 BGR5A1Unorm        B5G5R5A1_UNORM             R5G5B5A1_UNORM
 *
 * A THIRD reading -- the whole name from the high end, alpha included, so that 43 would
 * be A1R5G5B5_UNORM -- is the one a reader reaches for next and it is REFUTED, not
 * merely unchosen: moving the one-bit alpha from one end to the other shifts the three
 * five-bit fields by a bit, and re-rendering the measured screen through it puts
 * horizontal striping across every icon. The real screen has none.
 *
 * (2026-12-22, issue #11) THE LEFT COLUMN IS THE ONE TAKEN: colours from the LOW end,
 * which is also Gallium's rule, so Metal's name and Gallium's are the same letters in the
 * same order. Until then the right column was served, chosen from one boot of the port
 * this library came from; packed16_served below has the evidence for each, and what the
 * right column is still there for (HAKIOS_METAL_PACKED16_HIGH=1).
 *
 * The half that is decidable HERE is still measured, and still worth measuring, because
 * it is the half that catches a typo rather than a convention: `air_metal_test
 * --pixel-formats` writes a word with exactly one field set, draws a shader that samples
 * it, and reads which channel came back 1, then renders it back and compares the word.
 * And since 12-22 it samples the words an Apple GPU itself wrote for four clears
 * (metal2vulkan's measurement, packed16_served) and asks for the clear colours back:
 * that half is Apple's end of the question, and the right column fails it.
 */
struct rwa_pixel_format {
   unsigned mtl;
   const char *name;
   enum pipe_format pipe;
};

static const struct rwa_pixel_format rwa_pixel_formats[] = {
   {   1, "MTLPixelFormatA8Unorm",         PIPE_FORMAT_A8_UNORM },
   {  10, "MTLPixelFormatR8Unorm",         PIPE_FORMAT_R8_UNORM },
   {  11, "MTLPixelFormatR8Unorm_sRGB",    PIPE_FORMAT_R8_SRGB },
   {  12, "MTLPixelFormatR8Snorm",         PIPE_FORMAT_R8_SNORM },
   {  13, "MTLPixelFormatR8Uint",          PIPE_FORMAT_R8_UINT },
   {  14, "MTLPixelFormatR8Sint",          PIPE_FORMAT_R8_SINT },
   {  20, "MTLPixelFormatR16Unorm",        PIPE_FORMAT_R16_UNORM },
   {  22, "MTLPixelFormatR16Snorm",        PIPE_FORMAT_R16_SNORM },
   {  23, "MTLPixelFormatR16Uint",         PIPE_FORMAT_R16_UINT },
   {  24, "MTLPixelFormatR16Sint",         PIPE_FORMAT_R16_SINT },
   {  25, "MTLPixelFormatR16Float",        PIPE_FORMAT_R16_FLOAT },
   {  30, "MTLPixelFormatRG8Unorm",        PIPE_FORMAT_R8G8_UNORM },
   {  31, "MTLPixelFormatRG8Unorm_sRGB",   PIPE_FORMAT_R8G8_SRGB },
   {  32, "MTLPixelFormatRG8Snorm",        PIPE_FORMAT_R8G8_SNORM },
   {  33, "MTLPixelFormatRG8Uint",         PIPE_FORMAT_R8G8_UINT },
   {  34, "MTLPixelFormatRG8Sint",         PIPE_FORMAT_R8G8_SINT },

   /* The packed 16-bit four, by the reading argued above: the first channel of the
    * Metal name is at the least significant bits, which is also Gallium's rule, so the
    * two names are the same letters in the same order. (2026-12-22, issue #11: this is
    * now true of the table again; it was the mirror, rwa_packed16_high below, from the
    * boot packed16_served describes until then.)
    */
   {  40, "MTLPixelFormatB5G6R5Unorm",     PIPE_FORMAT_B5G6R5_UNORM },
   {  41, "MTLPixelFormatA1BGR5Unorm",     PIPE_FORMAT_A1B5G5R5_UNORM },
   {  42, "MTLPixelFormatABGR4Unorm",      PIPE_FORMAT_A4B4G4R4_UNORM },
   {  43, "MTLPixelFormatBGR5A1Unorm",     PIPE_FORMAT_B5G5R5A1_UNORM },
   {  53, "MTLPixelFormatR32Uint",         PIPE_FORMAT_R32_UINT },
   {  54, "MTLPixelFormatR32Sint",         PIPE_FORMAT_R32_SINT },
   {  55, "MTLPixelFormatR32Float",        PIPE_FORMAT_R32_FLOAT },
   {  60, "MTLPixelFormatRG16Unorm",       PIPE_FORMAT_R16G16_UNORM },
   {  62, "MTLPixelFormatRG16Snorm",       PIPE_FORMAT_R16G16_SNORM },
   {  63, "MTLPixelFormatRG16Uint",        PIPE_FORMAT_R16G16_UINT },
   {  64, "MTLPixelFormatRG16Sint",        PIPE_FORMAT_R16G16_SINT },
   {  65, "MTLPixelFormatRG16Float",       PIPE_FORMAT_R16G16_FLOAT },
   {  70, "MTLPixelFormatRGBA8Unorm",      PIPE_FORMAT_R8G8B8A8_UNORM },
   {  71, "MTLPixelFormatRGBA8Unorm_sRGB", PIPE_FORMAT_R8G8B8A8_SRGB },
   {  72, "MTLPixelFormatRGBA8Snorm",      PIPE_FORMAT_R8G8B8A8_SNORM },
   {  73, "MTLPixelFormatRGBA8Uint",       PIPE_FORMAT_R8G8B8A8_UINT },
   {  74, "MTLPixelFormatRGBA8Sint",       PIPE_FORMAT_R8G8B8A8_SINT },
   {  80, "MTLPixelFormatBGRA8Unorm",      PIPE_FORMAT_B8G8R8A8_UNORM },
   {  81, "MTLPixelFormatBGRA8Unorm_sRGB", PIPE_FORMAT_B8G8R8A8_SRGB },
   { 103, "MTLPixelFormatRG32Uint",        PIPE_FORMAT_R32G32_UINT },
   { 104, "MTLPixelFormatRG32Sint",        PIPE_FORMAT_R32G32_SINT },
   { 105, "MTLPixelFormatRG32Float",       PIPE_FORMAT_R32G32_FLOAT },
   { 110, "MTLPixelFormatRGBA16Unorm",     PIPE_FORMAT_R16G16B16A16_UNORM },
   { 112, "MTLPixelFormatRGBA16Snorm",     PIPE_FORMAT_R16G16B16A16_SNORM },
   { 113, "MTLPixelFormatRGBA16Uint",      PIPE_FORMAT_R16G16B16A16_UINT },
   { 114, "MTLPixelFormatRGBA16Sint",      PIPE_FORMAT_R16G16B16A16_SINT },
   { 115, "MTLPixelFormatRGBA16Float",     PIPE_FORMAT_R16G16B16A16_FLOAT },
   { 123, "MTLPixelFormatRGBA32Uint",      PIPE_FORMAT_R32G32B32A32_UINT },
   { 124, "MTLPixelFormatRGBA32Sint",      PIPE_FORMAT_R32G32B32A32_SINT },
   { 125, "MTLPixelFormatRGBA32Float",     PIPE_FORMAT_R32G32B32A32_FLOAT },

   /* Depth and stencil. These are in the same table because a depth texture is a
    * texture (air_metal.h) and every caller asks for one the same way; what the format
    * changes is which binding it can have and how its texels are read, and both of
    * those are decided from the format itself below, never from a second list.
    *
    * The four are the ones iOS has and Gallium names the same bytes for. The depth
    * aspect of each is the identity on memory -- 16-bit normalised, 32-bit float -- and
    * Z32_FLOAT_S8X24_UINT is Gallium's spelling of "32-bit depth, 8-bit stencil, the
    * rest padding", which is Metal's Depth32Float_Stencil8 exactly. What this library
    * never does is pack or unpack those by hand: rwa_depth_read goes through
    * util_format's own unpackers, because the one thing worse than declining a depth
    * format is returning a depth that is nearly right.
    */
   { 250, "MTLPixelFormatDepth16Unorm",    PIPE_FORMAT_Z16_UNORM },
   { 252, "MTLPixelFormatDepth32Float",    PIPE_FORMAT_Z32_FLOAT },
   { 253, "MTLPixelFormatStencil8",        PIPE_FORMAT_S8_UINT },
   { 260, "MTLPixelFormatDepth32Float_Stencil8", PIPE_FORMAT_Z32_FLOAT_S8X24_UINT },

   /*
    * (the K40's) The compressed formats an iPhone's games ship their textures in. ETC2/EAC and
    * ASTC (LDR) the Adreno 650 samples itself: blocks in, blocks stored, regions in texels of
    * whole blocks (texture_box) and the caller's rows rows of blocks (caller_stride). Until
    * 11-09 every one of them was refused and a game's textures came back nil.
    *
    * PVRTC no Adreno samples: stored as RGBA8, and the caller -- the driver, which has the
    * decoder the GL library uses (pvrtc.h) -- writes decoded texels into it. Read back, it
    * gives RGBA8, not blocks.
    */
   /*
    * (the K40's) The packed 32-bit formats, first-named channel in the low bits: the layout
    * Vulkan fixes for the formats MoltenVK maps onto these (A2B10G10R10 -> RGB10A2Unorm,
    * B10G11R11_UFLOAT -> RG11B10Float, E5B9G9R9_UFLOAT -> RGB9E5Float, A2R10G10B10 ->
    * BGR10A2Unorm), and Gallium's names for the same words. Unity's URP takes RG11B10Float
    * for an HDR camera on iOS from a table of its own, so a refusal was a nil target there.
    * System Check's metal.packed32 writes one word of each and samples it.
    */
   {  90, "MTLPixelFormatRGB10A2Unorm",         PIPE_FORMAT_R10G10B10A2_UNORM },
   {  91, "MTLPixelFormatRGB10A2Uint",          PIPE_FORMAT_R10G10B10A2_UINT },
   {  92, "MTLPixelFormatRG11B10Float",         PIPE_FORMAT_R11G11B10_FLOAT },
   {  93, "MTLPixelFormatRGB9E5Float",          PIPE_FORMAT_R9G9B9E5_FLOAT },
   {  94, "MTLPixelFormatBGR10A2Unorm",         PIPE_FORMAT_B10G10R10A2_UNORM },
   { 160, "MTLPixelFormatPVRTC_RGB_2BPP",       PIPE_FORMAT_R8G8B8A8_UNORM },
   { 161, "MTLPixelFormatPVRTC_RGB_2BPP_sRGB",  PIPE_FORMAT_R8G8B8A8_SRGB },
   { 162, "MTLPixelFormatPVRTC_RGB_4BPP",       PIPE_FORMAT_R8G8B8A8_UNORM },
   { 163, "MTLPixelFormatPVRTC_RGB_4BPP_sRGB",  PIPE_FORMAT_R8G8B8A8_SRGB },
   { 164, "MTLPixelFormatPVRTC_RGBA_2BPP",      PIPE_FORMAT_R8G8B8A8_UNORM },
   { 165, "MTLPixelFormatPVRTC_RGBA_2BPP_sRGB", PIPE_FORMAT_R8G8B8A8_SRGB },
   { 166, "MTLPixelFormatPVRTC_RGBA_4BPP",      PIPE_FORMAT_R8G8B8A8_UNORM },
   { 167, "MTLPixelFormatPVRTC_RGBA_4BPP_sRGB", PIPE_FORMAT_R8G8B8A8_SRGB },
   { 170, "MTLPixelFormatEAC_R11Unorm",         PIPE_FORMAT_ETC2_R11_UNORM },
   { 172, "MTLPixelFormatEAC_R11Snorm",         PIPE_FORMAT_ETC2_R11_SNORM },
   { 174, "MTLPixelFormatEAC_RG11Unorm",        PIPE_FORMAT_ETC2_RG11_UNORM },
   { 176, "MTLPixelFormatEAC_RG11Snorm",        PIPE_FORMAT_ETC2_RG11_SNORM },
   { 178, "MTLPixelFormatEAC_RGBA8",            PIPE_FORMAT_ETC2_RGBA8 },
   { 179, "MTLPixelFormatEAC_RGBA8_sRGB",       PIPE_FORMAT_ETC2_SRGBA8 },
   { 180, "MTLPixelFormatETC2_RGB8",            PIPE_FORMAT_ETC2_RGB8 },
   { 181, "MTLPixelFormatETC2_RGB8_sRGB",       PIPE_FORMAT_ETC2_SRGB8 },
   { 182, "MTLPixelFormatETC2_RGB8A1",          PIPE_FORMAT_ETC2_RGB8A1 },
   { 183, "MTLPixelFormatETC2_RGB8A1_sRGB",     PIPE_FORMAT_ETC2_SRGB8A1 },
   { 186, "MTLPixelFormatASTC_4x4_sRGB",        PIPE_FORMAT_ASTC_4x4_SRGB },
   { 187, "MTLPixelFormatASTC_5x4_sRGB",        PIPE_FORMAT_ASTC_5x4_SRGB },
   { 188, "MTLPixelFormatASTC_5x5_sRGB",        PIPE_FORMAT_ASTC_5x5_SRGB },
   { 189, "MTLPixelFormatASTC_6x5_sRGB",        PIPE_FORMAT_ASTC_6x5_SRGB },
   { 190, "MTLPixelFormatASTC_6x6_sRGB",        PIPE_FORMAT_ASTC_6x6_SRGB },
   { 192, "MTLPixelFormatASTC_8x5_sRGB",        PIPE_FORMAT_ASTC_8x5_SRGB },
   { 193, "MTLPixelFormatASTC_8x6_sRGB",        PIPE_FORMAT_ASTC_8x6_SRGB },
   { 194, "MTLPixelFormatASTC_8x8_sRGB",        PIPE_FORMAT_ASTC_8x8_SRGB },
   { 195, "MTLPixelFormatASTC_10x5_sRGB",       PIPE_FORMAT_ASTC_10x5_SRGB },
   { 196, "MTLPixelFormatASTC_10x6_sRGB",       PIPE_FORMAT_ASTC_10x6_SRGB },
   { 197, "MTLPixelFormatASTC_10x8_sRGB",       PIPE_FORMAT_ASTC_10x8_SRGB },
   { 198, "MTLPixelFormatASTC_10x10_sRGB",      PIPE_FORMAT_ASTC_10x10_SRGB },
   { 199, "MTLPixelFormatASTC_12x10_sRGB",      PIPE_FORMAT_ASTC_12x10_SRGB },
   { 200, "MTLPixelFormatASTC_12x12_sRGB",      PIPE_FORMAT_ASTC_12x12_SRGB },
   { 204, "MTLPixelFormatASTC_4x4_LDR",         PIPE_FORMAT_ASTC_4x4 },
   { 205, "MTLPixelFormatASTC_5x4_LDR",         PIPE_FORMAT_ASTC_5x4 },
   { 206, "MTLPixelFormatASTC_5x5_LDR",         PIPE_FORMAT_ASTC_5x5 },
   { 207, "MTLPixelFormatASTC_6x5_LDR",         PIPE_FORMAT_ASTC_6x5 },
   { 208, "MTLPixelFormatASTC_6x6_LDR",         PIPE_FORMAT_ASTC_6x6 },
   { 210, "MTLPixelFormatASTC_8x5_LDR",         PIPE_FORMAT_ASTC_8x5 },
   { 211, "MTLPixelFormatASTC_8x6_LDR",         PIPE_FORMAT_ASTC_8x6 },
   { 212, "MTLPixelFormatASTC_8x8_LDR",         PIPE_FORMAT_ASTC_8x8 },
   { 213, "MTLPixelFormatASTC_10x5_LDR",        PIPE_FORMAT_ASTC_10x5 },
   { 214, "MTLPixelFormatASTC_10x6_LDR",        PIPE_FORMAT_ASTC_10x6 },
   { 215, "MTLPixelFormatASTC_10x8_LDR",        PIPE_FORMAT_ASTC_10x8 },
   { 216, "MTLPixelFormatASTC_10x10_LDR",       PIPE_FORMAT_ASTC_10x10 },
   { 217, "MTLPixelFormatASTC_12x10_LDR",       PIPE_FORMAT_ASTC_12x10 },
   { 218, "MTLPixelFormatASTC_12x12_LDR",       PIPE_FORMAT_ASTC_12x12 },
};

/* Whether a format carries each aspect, asked of Mesa's own description rather than of
 * the MTLPixelFormat number: one reader for "has this a depth?" means a format added to
 * the table above cannot be half-handled.
 */
static bool
format_has_depth(enum pipe_format f)
{
   return util_format_has_depth(util_format_description(f));
}

#define METAL_DEPTH32_FLOAT 252
#define METAL_STENCIL8 253
#define METAL_DEPTH32_FLOAT_STENCIL8 260

static bool
split_zs_formats(unsigned depth, unsigned stencil)
{
   return depth == METAL_DEPTH32_FLOAT && stencil == METAL_STENCIL8;
}

static bool
format_has_stencil(enum pipe_format f)
{
   return util_format_has_stencil(util_format_description(f));
}

static bool
format_is_depth_stencil(enum pipe_format f)
{
   return format_has_depth(f) || format_has_stencil(f);
}

/*
 * (the K40's, 12-18) THE STENCIL ASPECT AS A TEXTURE OF ITS OWN. Metal reads the stencil of a depth/stencil texture
 * through a view: -newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8 (261) of a Depth32Float_Stencil8 one --
 * X24_Stencil8 (262) is the same for Depth24Unorm_Stencil8, which iOS has not got -- sampled as texture2d<uint>, the
 * stencil value in .r. Stencil8 (253) is a stencil-only format too, and a Stencil8 render target is a
 * Depth32Float_Stencil8 underneath (texture_of_shape). Until 12-18 a view as 261 was refused ("no translation here",
 * nil): Unity's URP asks for one of every depth/stencil target it makes (Yamanote Rush, 12-18 night).
 *
 * Such a view keeps the RESOURCE's format as its view_format (rwa_texture_subview), so that everything that is not
 * sampling -- a clear, rwa_depth_read, the attachment checks -- sees the texture it is; what a sampler view is made in
 * is sample_format's, below.
 */
static bool
metal_stencil_only(unsigned mtl)
{
   return mtl == METAL_STENCIL8 || mtl == 261 || mtl == 262;
}

static const char *
metal_stencil_only_name(unsigned mtl)
{
   return mtl == 261 ? "MTLPixelFormatX32_Stencil8" : mtl == 262 ? "MTLPixelFormatX24_Stencil8"
                                                                 : "MTLPixelFormatStencil8";
}

/*
 * (the K40's, 12-18) The format a texture is SAMPLED in: its view_format, except where its Metal format is a
 * stencil-only one over a resource that has a depth aspect too -- a stencil view (above), or a Stencil8 render target
 * sampled itself, which until 12-18 was refused as "a floating-point or normalised format" for a texture2d<uint>.
 * Those are sampled as Gallium's stencil-only twin of the resource's format (util_format_stencil_only:
 * Z32_FLOAT_S8X24_UINT -> X32_S8X24_UINT), the way Mesa's own GL samples a stencil: freedreno reads that out of the
 * resource's separate stencil plane (a6xx fd6_sampler_view_update) and softpipe out of each texel's stencil byte
 * (u_tile.c), the value in .r both. A stencil-only resource (S8_UINT) is its own.
 */
static enum pipe_format
sample_format(const struct rwa_texture *t)
{
   if (metal_stencil_only(t->shape.pixel_format) && util_format_is_depth_and_stencil(t->view_format))
      return util_format_stencil_only(t->view_format);
   return t->view_format;
}

/*
 * (the K40's, 12-09) A colour attachment's clear value as Gallium reads it. MTLClearColor is four doubles whatever the
 * attachment's format, and the driver hands them over as floats; Gallium's union is read as .ui of a pure unsigned
 * format and .i of a pure signed one (freedreno packs the GMEM clear and the 2D engine's solid colour from those), so
 * the floats' BITS were taken for the integers: System Check's Pixels tab (pix.fmt.*int.clear) cleared R8Uint to 3
 * and read 255 (3.0f is 0x40400000, saturated to the channel), R32Sint to -3 and read -1069547520. Now the value
 * itself, as a cast takes it: NaN 0, saturated at the 32-bit ends (the format's own range is freedreno's to clamp to,
 * as it did with the bits). A float holds every integer up to 2^24 exactly; past that the driver's floats already
 * rounded the double.
 */
static void
clear_value(enum pipe_format format, const float *rgba, union pipe_color_union *out)
{
   for (unsigned c = 0; c < 4; c++) {
      double v = rgba ? rgba[c] : 0.0;

      if (util_format_is_pure_uint(format))
         out->ui[c] = !(v > 0.0) ? 0u : v >= 4294967295.0 ? UINT32_MAX : (uint32_t)v;
      else if (util_format_is_pure_sint(format))
         out->i[c] = v != v ? 0 : v <= -2147483648.0 ? INT32_MIN : v >= 2147483647.0 ? INT32_MAX : (int32_t)v;
      else
         out->f[c] = (float)v;
   }
}

/*
 * THE FOUR PACKED 16-BIT FORMATS, AND WHAT SAYS WHICH COLUMN IS APPLE'S. What decides it
 * is where Apple's own GPU puts each field of the word, because the bytes a program
 * hands -replaceRegion: are laid out for that GPU. Nothing on the device states it
 * (MTLPixelFormat.h has no comment on the bit positions, Metal.framework carries the
 * names and the values and no layout), so the evidence is from outside, and it is of
 * four kinds, which do not all point one way:
 *
 *  1. MoltenVK, Vulkan on Apple's GPUs (github.com/KhronosGroup/MoltenVK, file
 *     MoltenVK/MoltenVK/GPUObjects/MVKPixelFormats.mm, lines 754-764 at commit
 *     5189f8de): VK_FORMAT_R5G6B5_UNORM_PACK16 is B5G6R5Unorm, R5G5B5A1_UNORM_PACK16 is
 *     A1BGR5Unorm, R4G4B4A4_UNORM_PACK16 is ABGR4Unorm and A1R5G5B5_UNORM_PACK16 is
 *     BGR5A1Unorm, each with NO swizzle (the B-first and A-first Vulkan spellings of each
 *     are the same Metal format through a swizzle). Vulkan's PACK16 names put the first
 *     component in the MOST significant bits, so those four are Gallium's B5G6R5_UNORM,
 *     A1B5G5R5_UNORM, A4B4G4R4_UNORM and B5G5R5A1_UNORM: the LEFT column. A mapping, and
 *     one every Vulkan program on an Apple GPU goes through.
 *  2. metal2vulkan (github.com/steelbrain/metal2vulkan, commit f6a96b7): the words an
 *     Apple M4 under macOS 27.0.1 wrote for four clears, its runtime's test
 *     metal_clears_are_reproduced (crates/metal2vulkan-runtime/src/clear_value.rs, lines
 *     1006-1010), and the field table its probes measured (crates/metal2vulkan/src/metal/
 *     format/word.rs, lines 109-113). A clear of (0.5, 0.25, 0.75, a) stored
 *        B5G6R5Unorm 0x8217   blue 23 in bits 0-4, green 16 in 5-10, red 16 in 11-15
 *        A1BGR5Unorm 0x822e   alpha 0 in bit 0, blue 23 in 1-5, green 8 in 6-10, red 16 in 11-15
 *        ABGR4Unorm  0x84b1   alpha 1 in 0-3, blue 11 in 4-7, green 4 in 8-11, red 8 in 12-15
 *        BGR5A1Unorm 0xc117   blue 23 in 0-4, green 8 in 5-9, red 16 in 10-14, alpha 1 in 15
 *     A MEASUREMENT of Apple's GPU, and the LEFT column for all four. air_metal_test
 *     --pixel-formats samples those four words and wants the clear colours back.
 *  3. This port, issue #11 (2026-12-22): Apple Maps' satellite tiles -- plain
 *     MTLPixelFormatB5G6R5Unorm textures, 256x256, ShaderRead, the identity swizzle,
 *     filled by -replaceRegion: -- came out with red and blue exchanged under the right
 *     column (the reporter exchanged them in a screenshot and got ordinary imagery, while
 *     the labels and controls, drawn from other textures, came out wrong by it). A
 *     processor's bytes in Apple's layout read through ours: the LEFT column, for 40.
 *  4. AGAINST: one boot of the port this library came from served the left column and
 *     drew the home screen's wallpaper layer -- flat, unblended, the bottom of the stack,
 *     8 004 sampled pixels -- as (255, 12, 12) where the wallpaper is blue; only the pure
 *     exchange of red and blue made the picture right (logs/packed.png there), and the
 *     right column was taken for all four from it. That texture was NOT over an
 *     IOSurface: no import here or there pairs 40-43 with a FourCC (alioth_drawable.m's
 *     rwd_formats; a 43 asked for over a surface is refused). It was a texture
 *     CoreAnimation's compositor draws into and samples -- on this port, with ca_metal=1,
 *     backboardd's BGR5A1Unorm 565x1221 and 776x24 textures, usage ShaderRead |
 *     RenderTarget, drawn by pipelines labelled com.apple.coreanimation.draw.PL555Xm_*,
 *     never written by the processor. A texture only this GPU writes and reads comes out
 *     the same under either column as long as the write and the read agree, so that
 *     boot's exchange came from something else in its path, which is not known; it does
 *     not say where Apple's bytes put red.
 *
 * So the table is the left column (2026-12-22), behind nothing: 1-3 are about bytes
 * Apple's code lays out, and they agree. What 4 leaves open is a render-then-sample path
 * of this GPU that disagrees with itself for these formats (freedreno applies a format's
 * swap in some places and not others: "CCU ignores swap and always uses WZYX when
 * tiled", fd6_format_table.c fd6_pipe2swap); if a home screen drawn with ca_metal=1
 * comes out with red and blue exchanged, HAKIOS_METAL_PACKED16_HIGH=1 (boot-arg
 * metal_packed16_high=1, alioth_metal.m) serves the right column again, all four, for
 * the comparison -- and Maps' tiles exchanged with it.
 *
 * `RWA_PACKED16=0` declines all four, as before; it wins over the other switch.
 *
 * Read once, because a texture is created per frame and getenv is not free.
 */
static bool
packed16_served(void)
{
   static int on = -1;
   if (on < 0) {
      const char *v = getenv("RWA_PACKED16");
      on = !(v && *v == '0');
   }
   return on != 0;
}

/* (2026-12-22) The right column, as served until then: HAKIOS_METAL_PACKED16_HIGH=1. */
static const struct rwa_pixel_format rwa_packed16_high[] = {
   {  40, "MTLPixelFormatB5G6R5Unorm",     PIPE_FORMAT_R5G6B5_UNORM },
   {  41, "MTLPixelFormatA1BGR5Unorm",     PIPE_FORMAT_A1R5G5B5_UNORM },
   {  42, "MTLPixelFormatABGR4Unorm",      PIPE_FORMAT_A4R4G4B4_UNORM },
   {  43, "MTLPixelFormatBGR5A1Unorm",     PIPE_FORMAT_R5G5B5A1_UNORM },
};

static bool
packed16_high(void)
{
   static int on = -1;
   if (on < 0) {
      const char *v = getenv("HAKIOS_METAL_PACKED16_HIGH");
      on = v && *v == '1';
   }
   return on != 0;
}

static const struct rwa_pixel_format *
pixel_format(unsigned mtl)
{
   if (mtl >= 40 && mtl <= 43) {
      if (!packed16_served())
         return NULL;
      if (packed16_high())
         return &rwa_packed16_high[mtl - 40];
   }
   for (unsigned i = 0; i < ARRAY_SIZE(rwa_pixel_formats); i++)
      if (rwa_pixel_formats[i].mtl == mtl)
         return &rwa_pixel_formats[i];
   return NULL;
}

/* What a format this library declines is, so the refusal can say it instead of
 * printing a number. The ranges are Metal's own enumeration, grouped the way Metal
 * groups them, and each carries the reason it is not in the table above -- the reason
 * differs per family, and "unsupported" would hide which of them it is.
 */
static const char *
pixel_format_refusal(unsigned f)
{
   if (f == 0)
      return "MTLPixelFormatInvalid, which is what a descriptor nobody filled in holds";
   if (f >= 40 && f <= 43)
      return "one of Metal's 16-bit packed colour formats (B5G6R5, A1BGR5, ABGR4, BGR5A1), "
             "which this library serves by default and RWA_PACKED16=0 has taken out of the "
             "picture. Declining them costs the home screen its icons, so this is a "
             "measurement switch and not a setting";
   if (f == 44)
      return "MTLPixelFormatBGRA4Unorm, which Metal.framework's own enumeration carries at "
             "44 and this device's MTLPixelFormat.h does not declare at all: a format no "
             "public header names is one whose layout nothing here can read";
   if (f >= 130 && f <= 153)
      return "one of the BC compressed formats, whose texels come in blocks this library "
             "cannot make and whose rows are not rows of pixels";
   if (f >= 222 && f <= 236)
      return "one of the ASTC HDR formats, which this GPU's texture unit does not decode "
             "(its ASTC is LDR, served)";
   if (f == 240 || f == 241)
      return "one of Metal's packed 4:2:2 video formats (GBGR422, BGRG422), where one block "
             "holds two texels and a region in texels is not a region in bytes";
   /* The four depth and stencil formats iOS has are in the table above; these are the
    * rest of Metal's enumeration between them, and each is declined for its own reason
    * rather than for being a depth format.
    */
   if (f == 255)
      return "MTLPixelFormatDepth24Unorm_Stencil8, which Metal's own header marks "
             "API_UNAVAILABLE(ios) -- this device answers NO to "
             "-isDepth24Stencil8PixelFormatSupported, and a format the device says it "
             "does not have must not be allocatable through it";
   if (f == 261 || f == 262)
      return "one of the X*_Stencil8 formats, which is not a texture but a view of the "
             "stencil aspect of one made as Depth32Float_Stencil8: it is served as the "
             "format of -newTextureViewWithPixelFormat: (rwa_texture_subview) and only there";
   if (f >= 250 && f <= 262)
      return "a depth or stencil format of Metal's enumeration that this library has no "
             "Gallium equivalent for by name";
   if (f >= 552 && f <= 555)
      return "one of Apple's extended-range XR formats, which has no Gallium equivalent at "
             "all";
   return "not a value of MTLPixelFormat this library knows: either a format newer than the "
          "iOS 16.5 SDK's or none at all";
}

/* Where an imported texture's memory comes from: an IOSurface by its ID, with the offset
 * and the row length the kernel reported about it. NULL everywhere below means "allocate",
 * which is rwa_texture_create's whole difference from rwa_texture_from_surface.
 */
struct rwa_surface_import {
   int id;
   unsigned offset, row_bytes;
};

static struct rwa_texture *
texture_of_shape(struct rwa_device *device, const struct rwa_texture_shape *shape,
                 const struct rwa_surface_import *import, char *why, size_t why_size)
{
   if (!shape) {
      say(why, why_size, "a texture with no descriptor");
      return NULL;
   }

   const struct rwa_pixel_format *fmt = pixel_format(shape->pixel_format);
   if (!fmt) {
      say(why, why_size, "pixel format %u is %s", shape->pixel_format,
          pixel_format_refusal(shape->pixel_format));
      return NULL;
   }

   /* Metal's descriptor defaults these to 1 and never to 0, so a zero is a caller's
    * struct that was filled in only as far as it cared about. Taken as one rather than
    * refused: a texture with no texels at all is still refused below, on the width,
    * which is the field no descriptor leaves out.
    */
   unsigned width = shape->width;
   unsigned height = shape->height ? shape->height : 1;
   unsigned depth = shape->depth ? shape->depth : 1;
   unsigned layers = shape->array_length ? shape->array_length : 1;
   unsigned mips = shape->mip_levels ? shape->mip_levels : 1;
   unsigned samples = shape->sample_count ? shape->sample_count : 1;

   const char *type_name = texture_type_name(shape->type);
   if (!type_name) {
      say(why, why_size, "texture type %u is not one of MTLTextureType's ten", shape->type);
      return NULL;
   }
   /* Multisample is a property of the TYPE in Metal and of the sample count in Gallium,
    * and the two have to be made to agree in both directions (below, and in
    * attachment_shape_fits for a pass). This is the Metal side of that.
    */
   bool multisample = shape->type == RWA_TYPE_2D_MULTISAMPLE ||
                      shape->type == RWA_TYPE_2D_MULTISAMPLE_ARRAY;

   /*
    * What an imported surface can be, and every one of these is a refusal rather than a
    * silent adjustment. The surface is row-major memory somebody else laid out, and all
    * freedreno is told about that layout is one pitch (fd_resource_from_handle sets
    * layout.pitch0 = handle->stride and slice 0's offset, and nothing else). So a mip
    * chain, an array, a cube or a second sample would need this side and the allocator to
    * have agreed on where the extra levels live -- and no such agreement exists. A
    * drawable is none of those things: -[CAMetalLayer nextDrawable] asks for a plain 2D
    * texture, mipmapped: NO, one slice (docs/metal.md 10.46).
    */
   if (import) {
      if (shape->type != RWA_TYPE_2D) {
         say(why, why_size, "a %s over an IOSurface: an imported surface is row-major "
                            "memory with one pitch, and only a MTLTextureType2D can be laid "
                            "over it without an agreement about where further levels live",
             type_name);
         return NULL;
      }
      if (mips != 1) {
         say(why, why_size, "%u mip levels over an IOSurface: the import is told one pitch "
                            "and nothing about smaller levels, so there is nowhere for them "
                            "to be", mips);
         return NULL;
      }
      if (layers != 1 || depth != 1) {
         say(why, why_size, "%u slices and a depth of %u over an IOSurface: the import is "
                            "one plane of one image", layers, depth);
         return NULL;
      }
      if (import->row_bytes == 0) {
         say(why, why_size, "an IOSurface with no bytes a row: the import takes the pitch "
                            "from the caller and cannot guess it");
         return NULL;
      }
   }

   enum pipe_texture_target target;
   unsigned array_size = 1;
   switch (shape->type) {
   case RWA_TYPE_1D:
   case RWA_TYPE_1D_ARRAY:
      if (height != 1 || depth != 1) {
         say(why, why_size, "a %s of %ux%ux%u: a 1D texture has one row and one slice",
             type_name, width, height, depth);
         return NULL;
      }
      target = shape->type == RWA_TYPE_1D ? PIPE_TEXTURE_1D : PIPE_TEXTURE_1D_ARRAY;
      array_size = shape->type == RWA_TYPE_1D ? 1 : layers;
      break;
   case RWA_TYPE_2D:
   case RWA_TYPE_2D_ARRAY:
      if (depth != 1) {
         say(why, why_size, "a %s with a depth of %u: a 2D texture has one slice, and an "
                            "array of them is arrayLength and not depth", type_name, depth);
         return NULL;
      }
      target = shape->type == RWA_TYPE_2D ? PIPE_TEXTURE_2D : PIPE_TEXTURE_2D_ARRAY;
      array_size = shape->type == RWA_TYPE_2D ? 1 : layers;
      break;
   case RWA_TYPE_CUBE:
   case RWA_TYPE_CUBE_ARRAY:
      if (width != height || depth != 1) {
         say(why, why_size, "a %s of %ux%ux%u: a cube's faces are square", type_name, width,
             height, depth);
         return NULL;
      }
      /* Gallium counts the six faces in array_size, so a cube array is six slices per
       * cube. Metal counts them in the type instead, which is why this is a
       * translation and not a copy.
       */
      target = shape->type == RWA_TYPE_CUBE ? PIPE_TEXTURE_CUBE : PIPE_TEXTURE_CUBE_ARRAY;
      array_size = 6 * (shape->type == RWA_TYPE_CUBE ? 1 : layers);
      break;
   case RWA_TYPE_3D:
      if (shape->array_length > 1) {
         say(why, why_size, "a %s with an arrayLength of %u: Metal has no array of 3D "
                            "textures", type_name, shape->array_length);
         return NULL;
      }
      target = PIPE_TEXTURE_3D;
      break;
   case RWA_TYPE_2D_MULTISAMPLE:
   case RWA_TYPE_2D_MULTISAMPLE_ARRAY:
      /*
       * Gallium has no multisample TARGET. A multisample texture is PIPE_TEXTURE_2D (or
       * _2D_ARRAY) with nr_samples above one, and every per-sample thing hangs off that
       * one number: freedreno multiplies the layout's bytes per texel by it
       * (fd_resource_layout_init, "layout->cpp *= fd_resource_nr_samples"), and a
       * framebuffer's sample count is read back off the attachment's resource rather
       * than taken from the framebuffer state (util_framebuffer_get_num_samples). So
       * the target is a plain 2D texture's and the sample count below is the whole of
       * the difference.
       */
      if (depth != 1) {
         say(why, why_size, "a %s with a depth of %u: a 2D texture has one slice, and an "
                            "array of them is arrayLength and not depth", type_name, depth);
         return NULL;
      }
      target = shape->type == RWA_TYPE_2D_MULTISAMPLE ? PIPE_TEXTURE_2D
                                                      : PIPE_TEXTURE_2D_ARRAY;
      array_size = shape->type == RWA_TYPE_2D_MULTISAMPLE ? 1 : layers;
      break;
   case RWA_TYPE_TEXTURE_BUFFER:
      /* The frontend refuses a texture buffer by name as well (docs/air.md section 5);
       * it is a buffer with a texture's interface, and rwa_buffer_create is where one
       * comes from.
       */
      say(why, why_size, "a %s: this is a buffer behind a texture's interface, which the "
                         "frontend refuses on the shader side too", type_name);
      return NULL;
   default:
      unreachable("texture_type_name admitted a type this switch does not");
   }

   if (width == 0) {
      say(why, why_size, "a %s that is no texels wide", type_name);
      return NULL;
   }
   /*
    * The sample count, by Metal's own rules about it -- and these are quoted rather than
    * deduced. The sentences are in Metal itself, in the __cstring of
    * /System/Library/Frameworks/Metal.framework/Metal (0x181b6915f and 0x181b690c5 in
    * this device's shared cache), not in MetalTools: they are what every device enforces
    * and not what the validation layer adds.
    *
    *   "MTLTextureDescriptor sampleCount must be > 1 for multisample textures."
    *   "MTLTextureDescriptor mipmapLevelCount must equal 1 for multisample textures."
    *
    * A one-sample multisample texture is the tempting thing to allow, because Gallium
    * would make one happily -- nr_samples 0 and 1 are the same resource -- and it would
    * let the six multisample fragment shaders of AppleMetalGLRenderer run with their
    * loop over samples executing once. It is refused because that is exactly a pass for
    * the wrong reason: with one sample the sample index can only ever be 0, so a shader
    * reading sample i and a shader ignoring i entirely print the same pixel, and the
    * descriptor is one Metal would have refused.
    */
   if (!multisample && samples != 1) {
      say(why, why_size, "a %s with a sampleCount of %u: only a multisample type has more "
                         "than one sample per texel", type_name, samples);
      return NULL;
   }
   if (multisample && samples < 2) {
      say(why, why_size, "a %s with a sampleCount of %u: Metal's own rule is "
                         "\"MTLTextureDescriptor sampleCount must be > 1 for multisample "
                         "textures\", and a texture of one sample is a MTLTextureType2D",
          type_name, shape->sample_count);
      return NULL;
   }
   if (multisample && mips != 1) {
      say(why, why_size, "a %s with a mipmapLevelCount of %u: Metal's own rule is "
                         "\"MTLTextureDescriptor mipmapLevelCount must equal 1 for "
                         "multisample textures\", and there is no filtered fetch from a "
                         "multisample texture for a smaller level to serve", type_name,
          mips);
      return NULL;
   }

   /* A mip chain no larger than the texture: with more levels than halvings the extra
    * ones are 1x1 of nothing, and a shader asking for level 7 of a 4x4 texture is a
    * shader that believes something else about the image it was given.
    */
   unsigned halvings = 1;
   for (unsigned e = MAX3(width, height, depth); e > 1; e >>= 1)
      halvings++;
   if (mips > halvings) {
      say(why, why_size, "%u mip levels of a %ux%ux%u texture, which has %u", mips, width,
          height, depth, halvings);
      return NULL;
   }

   /* MTLTextureUsage, which decides one thing here: whether the GPU is told this
    * texture can be stored to. MTLTextureUsageUnknown (zero) is Metal's "assume
    * anything", so it means both; a usage with neither read nor write in it
    * (PixelFormatView alone) still has to be allocatable and readable back, so it is
    * given the sampled binding.
    */
   unsigned known = RWA_USAGE_SHADER_READ | RWA_USAGE_SHADER_WRITE |
                    RWA_USAGE_RENDER_TARGET | RWA_USAGE_PIXEL_FORMAT_VIEW;
   bool relax = rwa_usage_relax();
   if (relax)
      known |= RWA_USAGE_SHADER_ATOMIC;
   unsigned usage = shape->usage & known;
   if (shape->usage & ~known) {
      if (!relax) {
         say(why, why_size, "usage bits 0x%x are not MTLTextureUsage's, and this library will "
                            "not guess what they allow", shape->usage & ~known);
         return NULL;
      }
      /* (metal_usage_relax=1) hints: the binding is decided by the published bits; said once per bit */
      static unsigned said;
      if (!(said & (shape->usage & ~known))) {
         said |= shape->usage & ~known;
         fprintf(stderr, "hakiosmetal: texture usage bits 0x%x are not MTLTextureUsage's published ones; "
                         "taken as hints, the texture made from the rest (0x%x) (metal_usage_relax=1)\n",
                 shape->usage & ~known, usage);
      }
   }
   bool read = usage == 0 || (usage & RWA_USAGE_SHADER_READ);
   bool write = usage == 0 || (usage & (RWA_USAGE_SHADER_WRITE | RWA_USAGE_SHADER_ATOMIC));

   /* A depth or stencil format turns the same usage bits into a different binding, and
    * the difference is not a convention: Gallium has PIPE_BIND_DEPTH_STENCIL where it
    * has PIPE_BIND_RENDER_TARGET for colour, and freedreno answers for a Z format only
    * when asked about that one (a6xx/fd6_screen.cc hands the format to fd6_pipe2depth
    * under PIPE_BIND_DEPTH_STENCIL and nothing else). Asked as a render target, every
    * depth format would be declined with a sentence about the GPU that is really about
    * the question.
    *
    * MTLTextureUsageShaderWrite on one is refused rather than dropped: Metal has no
    * depth format a shader stores to and Gallium has no image binding for one, so the
    * texture could only be bound where it would not be written -- which is the shape of
    * failure this library exists to avoid. With usage 0, Metal's "assume anything", the
    * write is simply not assumed.
    */
   /* A multisample texture is the other kind a shader cannot store to, and both sides
    * say so. Metal's MSL has no writable multisample texture at all -- texture2d_ms
    * takes access::read and nothing else -- and freedreno refuses
    * PIPE_BIND_SHADER_IMAGE outright for any sample count above zero
    * (a6xx/fd6_screen.cc, "if (sample_count > 0) return false"), which is the check
    * that once held eighteen kernels on the wrong question (docs/metal.md 10.21). So an
    * explicit MTLTextureUsageShaderWrite is refused by name, and usage 0 -- Metal's
    * "assume anything" -- simply does not assume the write.
    */
   if (multisample && (usage & RWA_USAGE_SHADER_WRITE)) {
      say(why, why_size, "a %s with MTLTextureUsageShaderWrite: Metal has no multisample "
                         "texture a shader stores to (texture2d_ms takes access::read and "
                         "nothing else) and neither has this GPU, which declines an image "
                         "binding for any sample count above one, so there is no binding "
                         "this could be given", type_name);
      return NULL;
   }
   if (multisample)
      write = false;

   bool depth_stencil = format_is_depth_stencil(fmt->pipe);
   if (depth_stencil && (usage & RWA_USAGE_SHADER_WRITE)) {
      say(why, why_size, "a %s of %s with MTLTextureUsageShaderWrite: no shader stores to "
                         "a depth or stencil texture, in Metal or on this GPU, so there is "
                         "no binding this could be given", type_name, fmt->name);
      return NULL;
   }
   if (depth_stencil)
      write = false;

   unsigned bind = (read ? PIPE_BIND_SAMPLER_VIEW : 0) |
                   (write ? PIPE_BIND_SHADER_IMAGE : 0) |
                   ((usage & RWA_USAGE_RENDER_TARGET) || (depth_stencil && !usage)
                       ? (depth_stencil ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET)
                       : 0);
   if (!bind) {
      bind = PIPE_BIND_SAMPLER_VIEW;
      read = true;
   }

   /* Gallium counts a texture that is not multisampled as zero samples, not one,
    * everywhere a sample count is asked for -- and the difference is not cosmetic here.
    * freedreno's fd6_screen_is_format_supported refuses PIPE_BIND_SHADER_IMAGE outright
    * when the sample count is above zero (a6xx/fd6_screen.cc: "if (sample_count > 0)
    * return false"), so asking with one -- which is what `samples` holds for every
    * texture this far, the multisample types having been refused above -- made the
    * Adreno decline RGBA32Uint, RGBA32Float, R32*, RGBA8Unorm and every other format as
    * a texture the shader writes. That was measured on the device: five candidates, all
    * five refused with this file's own sentence, and no image kernel could be served.
    * air_run never meets it because it never asks is_format_supported and creates its
    * resources with nr_samples left at zero (air_run.c, image_shapes). So a
    * non-multisample texture is zero samples to both the query and resource_create,
    * and a multisample one is its own count to both.
    */
   unsigned query_samples = samples > 1 ? samples : 0;

   /*
    * (the K40's) Stencil8 as an attachment: the Adreno has no stencil-only depth/stencil buffer -- fd6_pipe2depth
    * knows Z16, Z24S8 and Z32F[_S8X24] and nothing else, so S8_UINT is refused for PIPE_BIND_DEPTH_STENCIL at any
    * sample count. Such a texture is a Depth32Float_Stencil8 instead, whose depth aspect nothing uses: a pass with it
    * has no depth (rwa_render_draw), and rwa_depth_read reads its stencil through util_format as before. Flutter's
    * Impeller clips with 4-sample Stencil8 attachments (System Check metal.msaa.stencil, 2026-11-10). A Stencil8
    * texture only sampled keeps S8_UINT.
    */
   enum pipe_format pf = fmt->pipe;
   if (pf == PIPE_FORMAT_S8_UINT && (bind & PIPE_BIND_DEPTH_STENCIL) && !import &&
       !device->screen->is_format_supported(device->screen, pf, target, query_samples,
                                            query_samples, bind))
      pf = PIPE_FORMAT_Z32_FLOAT_S8X24_UINT;

   /* Asked before it is allocated, so that a format the driver does not do for this
    * binding is a sentence naming both rather than a NULL from resource_create naming
    * neither. WHICH sample counts exist is the back end's answer and not a list here:
    * freedreno's a6xx takes 1, 2 and 4 and declines 8 (a6xx/fd6_screen.cc,
    * valid_sample_count, where 8 is commented out because it moves the LRZ width),
    * while softpipe declines every count above one for every format and binding there
    * is (softpipe/sp_screen.c: "if (sample_count > 1) return false", and
    * caps->fake_sw_msaa, which asks the frontend to pretend with one sample).
    */
   if (!device->screen->is_format_supported(device->screen, pf, target,
                                            query_samples, query_samples, bind)) {
      char ms[48] = "";
      if (query_samples)
         snprintf(ms, sizeof(ms), " of %u samples per texel", query_samples);
      say(why, why_size, "%s cannot give %s as a %s%s%s%s", rwa_device_name(device),
          fmt->name, type_name, ms,
          write ? " the shader writes" : " the shader samples",
          !(bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DEPTH_STENCIL)) ? ""
             : depth_stencil ? " and tests depth in" : " and renders to");
      return NULL;
   }

   /* (the K40's) Drawable into whatever its usage says, where the GPU can: on Apple's GPUs
    * MTLTextureUsage is a hint outside the validation layer, and SpriteKit's own
    * -textureFromNode: renders into an RGBA8 texture made without RenderTarget (System
    * Check, 2026-11-09: "colour attachment 0 ... was made without MTLTextureUsageRenderTarget",
    * the sprite's texture empty). So a format this GPU renders to, or tests depth in, is made
    * so as well -- asked first, so a compressed format stays what it was. An import keeps
    * exactly what it was asked for.
    */
   unsigned attach = depth_stencil ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET;
   if (!import && !(bind & attach) &&
       device->screen->is_format_supported(device->screen, pf, target, query_samples,
                                           query_samples, bind | attach))
      bind |= attach;

   /* (metal_usage_relax=1) ... and sampleable whatever its usage says, the same way: a colour texture made
    * without ShaderRead (PosterBoard samples such a one upstream, 22e6af71) gets the sampled binding where the GPU
    * gives it for this format, and the dispatch check (shader_read) then lets a draw sample it. An import keeps
    * exactly what it was asked for; a depth/stencil texture is left as it was. */
   if (relax && !read && !import && !depth_stencil &&
       device->screen->is_format_supported(device->screen, pf, target, query_samples,
                                           query_samples, bind | PIPE_BIND_SAMPLER_VIEW)) {
      bind |= PIPE_BIND_SAMPLER_VIEW;
      read = true;
   }

   struct rwa_texture *texture = calloc(1, sizeof(*texture));
   if (!texture) {
      say(why, why_size, "out of memory making a texture");
      return NULL;
   }
   texture->device = device;
   texture->shape = *shape;
   texture->format_name = fmt->name;
   texture->layers = array_size;
   texture->levels = mips;
   texture->view_target = target;
   texture->shader_read = read;
   texture->shader_write = write;

   /* (the K40's) nr_storage_samples as well as nr_samples, as st/mesa sets them: fd6's
    * is_format_supported refuses a resource whose two counts differ, and u_blitter asks
    * it before a resolve -- with 0 here every MSAA resolve was dropped without a word
    * (fd_blit: "blit unsupported"), the resolve texture left as it was.
    */
   /*
    * (the K40's) No UBWC for a texture a shader writes. freedreno compresses a tiled texture of a UBWC format (a6xx:
    * RGBA16Float among them, not the 32-bit floats) once a level is 16 texels wide; a kernel's stores into one were
    * read back right by the processor (through the blitter) but a SECOND kernel read zeros from them (System Check
    * mps.probe, 11-16: RGBA16F at 16x16 and up, 10x16 fine, R32F and RGBA32F fine at every size -- MPS's two-pass blur
    * and Lanczos, whose scratch is RGBA16F, gave all zeros). PIPE_BIND_CONST_BW is Gallium's own "no data-dependent
    * bandwidth compression" (freedreno_resource.c get_best_layout: UBWC off, still tiled), added after the format
    * queries above, which are not about layout. Images bound for a kernel are made uncompressed as well (rwa_dispatch).
    *
    * (2026-12-22; the default since 12-23, HAKIOS_METAL_MSAA_UBWC=1 / boot-arg metal_msaa_ubwc=1 for UBWC as before)
    * No UBWC for a MULTISAMPLE texture either.
    * Yamanote Rush's 4x RG11B10Float scene target (and its 4x Depth32Float_Stencil8) came out as noise wherever it went
    * through memory: with metal_tile_resolve=0 (every 4x pass stored, then resolved by u_blitter) the whole picture
    * was noise with the outlines showing (arm F); the same with FD_MESA_DEBUG=noubwc was completely right (arm G), at
    * the same frame rate. On the default road the few 4x passes that go through memory (the ones that LOAD the 4x
    * target, at a scene's first start) are where its thin horizontal strips were.
    */
   bool plain = (write || (device->msaa_no_ubwc && query_samples > 1)) && !import;
   struct pipe_resource templ = {
      .target = target, .format = pf,
      .width0 = width, .height0 = height, .depth0 = depth,
      .array_size = array_size, .last_level = mips - 1, .nr_samples = query_samples,
      .nr_storage_samples = query_samples,
      .bind = bind | (plain ? PIPE_BIND_CONST_BW : 0), .usage = PIPE_USAGE_DEFAULT };

   if (import) {
      /*
       * Memory somebody else allocated, by the one route this port has: the ID goes where
       * Linux puts a dmabuf file descriptor, and freedreno's import on Darwin already
       * means exactly that (freedreno_bo.c, fd_bo_from_dmabuf_drm: "what comes in here is
       * an IOSurface, and the file descriptor its ID", and the kernel answers it as
       * kRedwoodSurface). PIPE_BIND_SHARED is deliberately NOT added to the template:
       * fd_resource_from_handle sets is_shared on the resource itself, which is the flag
       * that matters, and a bind bit the is_format_supported query above was not made with
       * would be a question asked twice and answered once.
       *
       * The modifier is linear and that is not a fallback: MINISURF_ROW_ALIGN is 64, the
       * surface has no tiling and no UBWC metadata, and fd6_layout_resource_for_modifier
       * on DRM_FORMAT_MOD_LINEAR only notes "not UBWC" and returns success.
       */
      struct winsys_handle whandle = {
         .type = WINSYS_HANDLE_TYPE_FD,
         .handle = (unsigned) import->id,
         .stride = import->row_bytes,
         .offset = import->offset,
         .modifier = DRM_FORMAT_MOD_LINEAR,
      };

      /*
       * freedreno's own two conditions, checked here so that a failure names the number
       * that failed rather than leaving a NULL to be guessed at. Both are in
       * fd_resource_from_handle: the pitch must be at least width x bytes-per-texel, and
       * fdl_pitch over it must equal it -- which for a6xx means already aligned to
       * 1 << pitchalign, and pitchalign is at least 6. Sixty-four bytes, and the kernel's
       * own surfaces are aligned to exactly that (MINISURF_ROW_ALIGN), so this is an
       * agreement between two trees and not a hurdle.
       */
      unsigned texel = util_format_get_blocksize(fmt->pipe);
      if (import->row_bytes < width * texel) {
         say(why, why_size, "IOSurface %d has %u bytes a row, and %u texels of %u bytes "
                            "need at least %u: this GPU's import refuses a pitch narrower "
                            "than the image", import->id, import->row_bytes, width, texel,
             width * texel);
         free(texture);
         return NULL;
      }
      if (import->row_bytes % 64 != 0) {
         say(why, why_size, "IOSurface %d has %u bytes a row, which is not a multiple of "
                            "64: this GPU lays out a row aligned to that and its import "
                            "refuses a pitch it would have to change (the kernel's own "
                            "surfaces are aligned to 64 already)", import->id,
             import->row_bytes);
         free(texture);
         return NULL;
      }

      /*
       * The machine, AFTER the request has been checked and not before. softpipe HAS a
       * resource_from_handle; the winsys under it is null_sw_winsys, whose
       * displaytarget_from_handle is "return NULL" with no reason given, so an import
       * there fails for a reason that has nothing to do with the surface -- and if this
       * came first it would hide every refusal above it, so a build machine could never
       * exercise them and the sentence's own claim that the rest is fine would be a
       * claim about something nobody looked at.
       */
      if (device->software || !device->screen->resource_from_handle) {
         say(why, why_size, "%s imports no memory: a texture over an IOSurface is the "
                            "GPU's own import path (fd_resource_from_handle over the "
                            "kernel's kRedwoodSurface), and a rasterizer in plain C has "
                            "nowhere to put somebody else's pages. Everything else about "
                            "this request was checked and is fine: a %ux%u %s of %s with "
                            "%u bytes a row", rwa_device_name(device), width, height,
             type_name, fmt->name, import->row_bytes);
         free(texture);
         return NULL;
      }

      texture->res = device->screen->resource_from_handle(device->screen, &templ, &whandle,
                                                          PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
      if (!texture->res) {
         /*
          * Everything this side could check has been checked, so no reason is invented
          * here. What is left, named as what is left: the kernel declining to hand the
          * surface's memory over -- which it does for a surface built around memory of a
          * process's own -- and a surface ID the kernel's table does not hold.
          */
         say(why, why_size, "%s would not take IOSurface %d as a %ux%u %s of %s with %u "
                            "bytes a row from offset %u, and the pitch and the shape are "
                            "both acceptable, so what is left is the surface itself: the "
                            "kernel will not give the GPU a surface whose pixels are "
                            "memory of a process's own, and it knows nothing of an ID that "
                            "was never made shareable", rwa_device_name(device), import->id,
             width, height, type_name, fmt->name, import->row_bytes, import->offset);
         free(texture);
         return NULL;
      }
      texture->view_format = texture->res->format;
      texture->imported = true;
      return texture;
   }

   texture->res = device->screen->resource_create(device->screen, &templ);
   if (!texture->res) {
      say(why, why_size, "the GPU driver would not allocate a %ux%ux%u %s of %s. After a few "
                         "dozen allocations in one boot this driver starts refusing outright "
                         "(docs/air.md section 4)", width, height, depth, type_name,
          fmt->name);
      free(texture);
      return NULL;
   }
   texture->view_format = texture->res->format;
   texture->private_depth_plane = shape->pixel_format == METAL_STENCIL8 &&
                                  texture->view_format == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT;
   return texture;
}

struct rwa_texture *
rwa_texture_create(struct rwa_device *device, const struct rwa_texture_shape *shape,
                   char *why, size_t why_size)
{
   return texture_of_shape(device, shape, NULL, why, why_size);
}

/* (the K40's, 11-17) air_metal.h */
struct rwa_texture *
rwa_texture_create_tile_only(struct rwa_device *device, const struct rwa_texture_shape *shape,
                             char *why, size_t why_size)
{
   unsigned samples = shape->sample_count;

   if (shape->type != RWA_TYPE_2D_MULTISAMPLE || samples < 2 || device->software ||
       !device->screen->caps.surface_sample_count)
      return texture_of_shape(device, shape, NULL, why, why_size);
   struct rwa_texture_shape one = *shape;

   one.type = RWA_TYPE_2D;
   one.sample_count = 1;
   struct rwa_texture *t = texture_of_shape(device, &one, NULL, why, why_size);

   if (!t)
      return NULL;
   if (!format_is_depth_stencil(t->res->format)) {
      /* (a colour one is resolved in the tiles already, rwa_draw.tile_resolve_mask: made as asked) */
      rwa_texture_destroy(t);
      return texture_of_shape(device, shape, NULL, why, why_size);
   }
   t->shape = *shape;
   t->tile_only_samples = samples;
   return t;
}

struct rwa_texture *
rwa_texture_from_surface(struct rwa_device *device, const struct rwa_texture_shape *shape,
                         int surface_id, unsigned offset, unsigned row_bytes, char *why,
                         size_t why_size)
{
   /*
    * A surface ID of zero is not a surface. IOSurfaceGetID answers 0 for one that was
    * never made shareable, and the kernel's table has nothing at 0 either, so this would
    * reach freedreno as an import of nothing and come back as the pitch sentence above --
    * which would name the wrong thing.
    */
   if (surface_id <= 0) {
      say(why, why_size, "IOSurface %d is not a surface: an ID of zero is what a surface "
                         "that was never made shareable answers, and there is nothing for "
                         "the kernel to look up", surface_id);
      return NULL;
   }
   const struct rwa_surface_import import = {
      .id = surface_id, .offset = offset, .row_bytes = row_bytes };

   return texture_of_shape(device, shape, &import, why, why_size);
}

/*
 * (2027-01-01) A texture's view let go: by reference, and never sampler_view_destroy itself, which frees the view
 * whoever else still holds it. u_blitter does: it saves the fragment stage's views (one reference each) before every
 * piece of its own work, and a clear of one surface -- how a new multisampled texture is set to zero, rwa_texture_zero
 * -- gives none of them back before the next piece of work. A view destroyed in between was then counted down after
 * free(): the first word of a 192-byte block of somebody else's, one less than it was. Yamanote Rush 4.6.0 died of it
 * at the start of a run, 14 s in ("Heap corruption detected, free list is damaged", the guard its own value less one).
 * tools/mesa/metal/fd-blitter-saved-views.patch gives them back at once, so that this is the last reference as a rule;
 * how often it was not is counted (views_still_held, said the first four times).
 */
static unsigned views_still_held;
extern void (*hakios_fd_trace)(const char *line);   /* (rwa_set_trace, below) */

static void
view_let_go(struct rwa_texture *texture)
{
   if (p_atomic_read(&texture->view->reference.count) > 1) {
      unsigned n = __atomic_add_fetch(&views_still_held, 1, __ATOMIC_RELAXED);
      if (n <= 4 && hakios_fd_trace) {
         char line[96];
         snprintf(line, sizeof(line), "a texture's view is still held as it goes (%u so far)", n);
         hakios_fd_trace(line);
      }
   }
   pipe_sampler_view_reference(&texture->view, NULL);
}

void
rwa_texture_destroy(struct rwa_texture *texture)
{
   if (!texture)
      return;
   argbuf_scrub(texture->device, NULL, texture, NULL);
   texture->device->lean_gen++;   /* (W11 A2: its address may come back as a new texture; rwa_device.draw_lean) */
   /* (the K40's, 11-16) a view kept bound by keep_bound draws is taken out of the context first (rwa_device.kept) */
   if (texture->view && kept_holds(texture->device, texture->view, NULL))
      kept_drop(texture->device);
   /* (W11 A2) and a kept image of it (HAKIOS_METAL_DRAW_LEAN=1), so that its resource goes with it */
   else if (kept_holds_image(texture->device, texture->res))
      kept_drop(texture->device);
   /* The view first: it holds a reference of its own on the resource. Nothing has to
    * be unbound here, because rwa_dispatch unbinds every texture it bound once its
    * fence has come back -- a context left holding this would be holding freed memory
    * the moment the last reference went, which is the same trap delete_compute_state
    * below is about.
    */
   if (texture->view)
      view_let_go(texture);
   /* (the K40's) the kept surface by reference: a framebuffer still bound holds one of its
    * own, and the surface and its resource go when that is let go too
    */
   if (texture->surface)
      pipe_surface_reference(&texture->surface, NULL);
   if (texture->tile_surface)
      pipe_surface_reference(&texture->tile_surface, NULL);
   pipe_resource_reference(&texture->res, NULL);
   free(texture);
}

/* (the K40's) What a texture renders into: its level 0 and slice 0, which for a view are the
 * resource's base_level and base_layer -- a pass into one level of a mip chain, one face of a
 * cube or one plane of a 3D texture -- and that level's size. */
static struct pipe_surface
surface_template(const struct rwa_texture *t)
{
   struct pipe_surface tmpl = { .format = t->view_format };
   tmpl.u.tex.level = t->base_level;
   tmpl.u.tex.first_layer = tmpl.u.tex.last_layer = t->base_layer;
   return tmpl;
}

static unsigned
texture_width(const struct rwa_texture *t)
{
   return u_minify(t->res->width0, t->base_level);
}

static unsigned
texture_height(const struct rwa_texture *t)
{
   return u_minify(t->res->height0, t->base_level);
}

/* (the K40's) A texture's render surface, made once and kept with it (struct rwa_texture). */
static struct pipe_surface *
texture_surface(struct rwa_device *device, struct rwa_texture *t)
{
   if (!t->surface) {
      struct pipe_surface tmpl = surface_template(t);
      t->surface = device->pipe->create_surface(device->pipe, t->res, &tmpl);
   }
   return t->surface;
}

/* (the K40's, 11-16) A one-sample texture's render surface of `samples` samples, resolved into it at the tile store
 * (rwa_draw.tile_resolve_mask). Kept with it as texture_surface's is; a texture is resolved into at one sample count
 * (a pass of another count makes it again). */
static struct pipe_surface *
texture_tile_surface(struct rwa_device *device, struct rwa_texture *t, unsigned samples)
{
   if (t->tile_surface && t->tile_surface->nr_samples != samples)
      pipe_surface_reference(&t->tile_surface, NULL);
   if (!t->tile_surface) {
      struct pipe_surface tmpl = surface_template(t);
      tmpl.nr_samples = (uint8_t)samples;
      t->tile_surface = device->pipe->create_surface(device->pipe, t->res, &tmpl);
   }
   return t->tile_surface;
}

/*
 * A region of a texture, as Gallium wants it, and everything that will not fit in one
 * refused.
 *
 * Two conventions meet here and only one of them is the obvious one: a slice of a 2D
 * array or a face of a cube goes in box.z, and a slice of a 1D ARRAY goes in box.y.
 * softpipe asserts exactly that (sp_texture.c, softpipe_transfer_map), so a 1D array
 * written through z lands on the wrong slice -- and in a release build, where that
 * assertion is compiled out, it lands there quietly.
 *
 * (the K40's) `level` and `layer` are the texture's own; the box is in the resource's layers
 * (base_layer added), and the level to give Gallium with it is res_level's.
 */
static unsigned
res_level(const struct rwa_texture *texture, unsigned level)
{
   return texture->base_level + level;
}

static bool
texture_box(const struct rwa_texture *texture, unsigned level, unsigned layer,
            const unsigned origin[3], const unsigned size[3], struct pipe_box *box,
            char *why, size_t why_size)
{
   const struct pipe_resource *res = texture->res;
   /* origin and size may both be left out, which is the whole level: a caller filling
    * a texture it has just made has nothing else to say, and -replaceRegion: with the
    * texture's own region is what it would write.
    */
   unsigned o[3] = { origin ? origin[0] : 0, origin ? origin[1] : 0, origin ? origin[2] : 0 };

   if (level >= texture->levels) {
      say(why, why_size, "level %u of a texture with %u", level, texture->levels);
      return false;
   }

   bool volume = res->target == PIPE_TEXTURE_3D;
   bool rows = res->target != PIPE_TEXTURE_1D && res->target != PIPE_TEXTURE_1D_ARRAY;
   unsigned w = u_minify(res->width0, res_level(texture, level));
   unsigned h = rows ? u_minify(res->height0, res_level(texture, level)) : 1;
   unsigned d = volume ? u_minify(res->depth0, res_level(texture, level)) : 1;
   unsigned s[3] = { size ? size[0] : w, size ? size[1] : h, size ? size[2] : d };

   if (layer >= texture->layers) {
      say(why, why_size, "slice %u of a texture with %u", layer, texture->layers);
      return false;
   }
   if (!s[0] || !s[1] || !s[2]) {
      say(why, why_size, "a region of %ux%ux%u texels has no texels in it", s[0], s[1], s[2]);
      return false;
   }
   if (o[0] + s[0] > w || o[1] + s[1] > h || o[2] + s[2] > d) {
      say(why, why_size, "a region of %ux%ux%u texels at (%u, %u, %u) of a level that is "
                         "%ux%ux%u", s[0], s[1], s[2], o[0], o[1], o[2], w, h, d);
      return false;
   }
   /* (the K40's) a compressed format's region is whole blocks: it starts on a block and ends on
    * one or at the level's edge, Metal's own rule for -replaceRegion: of such a texture */
   unsigned bw = util_format_get_blockwidth(res->format), bh = util_format_get_blockheight(res->format);
   if ((bw > 1 || bh > 1) && (o[0] % bw || o[1] % bh || (s[0] % bw && o[0] + s[0] != w) ||
                              (s[1] % bh && o[1] + s[1] != h))) {
      say(why, why_size, "a region of %ux%u texels at (%u, %u) of %s, whose blocks are %ux%u: it "
                         "has to start on a block and end on one or at the level's edge",
          s[0], s[1], o[0], o[1], texture->format_name, bw, bh);
      return false;
   }

   *box = (struct pipe_box){ .x = o[0], .width = s[0] };
   if (!rows) {
      box->y = texture->base_layer + layer;
      box->height = 1;
      box->z = 0;
      box->depth = 1;
   } else {
      box->y = o[1];
      box->height = s[1];
      box->z = volume ? o[2] : texture->base_layer + layer;
      box->depth = volume ? s[2] : 1;
   }
   return true;
}

/* How wide a row of the caller's memory is, with Metal's convention that zero means
 * tightly packed, and the check that it is at least a row: a stride shorter than the
 * region would make every row after the first read from inside the one before it,
 * which produces an image rather than an error. (The K40's: for a compressed format a
 * row is a row of blocks, as Metal's bytesPerRow is.)
 */
static bool
caller_stride(const struct rwa_texture *texture, const struct pipe_box *box, size_t stride,
              size_t *out, char *why, size_t why_size)
{
   unsigned texel = util_format_get_blocksize(texture->res->format);
   size_t least = (size_t)util_format_get_nblocksx(texture->res->format, box->width) * texel;
   if (stride == 0) {
      *out = least;
      return true;
   }
   if (stride < least) {
      say(why, why_size, "%zu bytes per row for %u texels of %s, which need %zu", stride,
          box->width, texture->format_name, least);
      return false;
   }
   *out = stride;
   return true;
}

/* What rwa_texture_write refuses, and the box and the caller's row bytes of what it takes. */
static bool
write_region(struct rwa_texture *texture, unsigned level, unsigned layer, const unsigned origin[3],
             const unsigned size[3], size_t stride, struct pipe_box *box, size_t *row, char *why,
             size_t why_size)
{
   /* A depth or stencil texture is refused here and read through rwa_depth_read, and
    * the two go together on purpose: a texel of Depth32Float_Stencil8 holds two values
    * of two kinds, so a call whose only argument is "bytes" cannot say which of them
    * the caller means. Nothing in this path needs to write one -- a depth attachment is
    * filled by the pass's clear and by the draw -- so this declines rather than
    * inventing an aspect argument no caller has asked for.
    */
   if (format_is_depth_stencil(texture->res->format)) {
      say(why, why_size, "writing texels into a %s texture: a depth or stencil texel has "
                         "an aspect and this call has nowhere to name it. A depth "
                         "attachment is filled by the render pass's clearDepth and by what "
                         "the draw writes", texture->format_name);
      return false;
   }
   /*
    * And a multisample texture is refused for a harder reason than an argument the call
    * lacks: there is no way to write one from the processor at all, on either side.
    *
    * Metal forbids it twice. A multisample texture cannot be MTLStorageModeShared on
    * this device -- Metal's own "MTLTextureDescriptor: Multisample textures cannot be
    * allocated with MTLStorageModeShared on this device" -- and -replaceRegion: writes
    * only a texture the processor can see, so the one call that would do it cannot be
    * given a texture to do it to.
    *
    * Gallium cannot either. freedreno lays a multisample texel out as nr_samples texels'
    * worth of bytes (fd_resource_layout_init: "layout->cpp *= fd_resource_nr_samples")
    * in an order that is the hardware's, so bytes copied through a map would land in no
    * defined sample -- and they would land SILENTLY, which is the shape of failure this
    * library exists to avoid.
    *
    * What fills a multisample texture is a render pass into it, which is also the only
    * thing that fills one in Metal: rwa_render_create with this sample count and
    * rwa_render_draw with this texture as an attachment.
    */
   if (texture->res->nr_samples > 1) {
      say(why, why_size, "writing texels into a %s of %u samples per texel: Metal writes "
                         "no multisample texture from the processor (one cannot be "
                         "MTLStorageModeShared on this device, and -replaceRegion: writes "
                         "only what the processor can see) and this GPU lays the samples of "
                         "a texel out in an order of its own, so these bytes would land in "
                         "no defined sample. A multisample texture is filled by rendering "
                         "into it", texture->format_name, texture->res->nr_samples);
      return false;
   }
   return texture_box(texture, level, layer, origin, size, box, why, why_size) &&
          caller_stride(texture, box, stride, row, why, why_size);
}

int
rwa_texture_write(struct rwa_texture *texture, unsigned level, unsigned layer,
                  const unsigned origin[3], const unsigned size[3], const void *bytes,
                  size_t stride, char *why, size_t why_size)
{
   struct pipe_box box;
   size_t row;

   if (!bytes) {
      say(why, why_size, "no bytes to write into a texture");
      return -1;
   }
   if (!write_region(texture, level, layer, origin, size, stride, &box, &row, why, why_size))
      return -1;

   /* The slice stride is the region's own rows, because the contract has one stride: a
    * caller handing over a 3D region hands over a packed stack of its rows, which is
    * what -replaceRegion:...bytesPerRow:bytesPerImage: is given when bytesPerImage is
    * the obvious product.
    */
   texture->device->pipe->texture_subdata(texture->device->pipe, texture->res,
                                          res_level(texture, level), PIPE_MAP_WRITE, &box,
                                          bytes, row,
                                          row * util_format_get_nblocksy(texture->res->format,
                                                                         box.height));
   return 0;
}

/*
 * (the K40's, 11-21, WEEK-1121 E3) The same in three, for alioth_metal.m to let its library lock go
 * while the bytes are copied: at Flutter's launches texture_write held the lock 6-17 ms (metal_stats
 * "held longest", rounds b108/b112), every other thread's GPU work waiting behind a memcpy. Mesa's
 * u_default_texture_subdata is texture_map(PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE), util_copy_box,
 * texture_unmap -- these are those three steps with those flags.
 */
int
rwa_texture_write_begin(struct rwa_texture *texture, unsigned level, unsigned layer,
                        const unsigned origin[3], const unsigned size[3], size_t stride,
                        struct rwa_texture_upload *upload, char *why, size_t why_size)
{
   struct pipe_context *pipe = texture->device->pipe;
   struct pipe_transfer *transfer = NULL;
   struct pipe_box box;
   size_t row;
   void *map;

   memset(upload, 0, sizeof(*upload));
   if (!write_region(texture, level, layer, origin, size, stride, &box, &row, why, why_size))
      return -1;
   map = pipe->texture_map(pipe, texture->res, res_level(texture, level),
                           PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, &box, &transfer);
   if (!map || !transfer) {
      say(why, why_size, "the %s texture could not be mapped for writing", texture->format_name);
      return -1;
   }
   upload->transfer = transfer;
   upload->map = map;
   upload->map_stride = transfer->stride;
   upload->map_layer_stride = transfer->layer_stride;
   upload->row = row;
   upload->format = texture->res->format;
   upload->width = box.width;
   upload->height = box.height;
   upload->depth = box.depth;
   return 0;
}

void
rwa_texture_write_copy(const struct rwa_texture_upload *upload, const void *bytes)
{
   enum pipe_format format = (enum pipe_format)upload->format;

   util_copy_box(upload->map, format, upload->map_stride, upload->map_layer_stride, 0, 0, 0,
                 upload->width, upload->height, upload->depth, bytes, upload->row,
                 upload->row * util_format_get_nblocksy(format, upload->height), 0, 0, 0);
}

void
rwa_texture_write_end(struct rwa_texture *texture, struct rwa_texture_upload *upload)
{
   if (upload->transfer)
      texture->device->pipe->texture_unmap(texture->device->pipe, upload->transfer);
   upload->transfer = NULL;
   upload->map = NULL;
}

/*
 * (the K40's) A blit encoder's texture-to-texture copy by the GPU: resource_copy_region, which
 * freedreno does on the 2D engine, ordered against what writes the source and reads the
 * destination by its resource tracking, with nobody waiting. VectorKit copies textures about
 * five times a frame (metal_stats=1: 1083 in 2 s, logs/105822), and the driver did each through
 * the processor -- read out, written back -- after a finish.
 */
int
rwa_texture_copy(struct rwa_texture *dst, unsigned dst_level, unsigned dst_slice,
                 const unsigned dst_origin[3], struct rwa_texture *src, unsigned src_level,
                 unsigned src_slice, const unsigned src_origin[3], const unsigned size[3], char *why,
                 size_t why_size)
{
   struct pipe_box from, to;

   if (!dst || !src || dst->device != src->device) {
      say(why, why_size, "a texture copy needs two textures of one device");
      return -1;
   }
   if (util_format_get_blocksize(dst->res->format) != util_format_get_blocksize(src->res->format) ||
       util_format_get_blockwidth(dst->res->format) != util_format_get_blockwidth(src->res->format) ||
       util_format_get_blockheight(dst->res->format) != util_format_get_blockheight(src->res->format) ||
       dst->res->nr_samples != src->res->nr_samples) {
      say(why, why_size, "a copy from %s to %s: Metal copies between textures of one texel size "
                         "and sample count", src->format_name, dst->format_name);
      return -1;
   }
   if (!texture_box(src, src_level, src_slice, src_origin, size, &from, why, why_size) ||
       !texture_box(dst, dst_level, dst_slice, dst_origin, size, &to, why, why_size))
      return -1;
   dst->device->pipe->resource_copy_region(dst->device->pipe, dst->res, res_level(dst, dst_level),
                                           to.x, to.y, to.z, src->res, res_level(src, src_level),
                                           &from);
   return 0;
}

/*
 * (the K40's) A wait for the GPU's use of one buffer, before the processor reads it (for_write 0:
 * its pending writes) or writes it (1: everything pending on it) -- a map of the whole buffer and
 * its unmap, which in freedreno flushes the batches that use it and waits on its fence alone, and
 * with READ in the usage never shadows the buffer (freedreno_resource.c: only a write-only
 * DISCARD_RANGE map does), so the mapping the driver holds stays the buffer's. What the blit
 * encoder's processor copies wait for instead of everything.
 */
int
rwa_buffer_wait(struct rwa_buffer *buffer, unsigned for_write, char *why, size_t why_size)
{
   struct pipe_transfer *xfer = NULL;

   if (!buffer) {
      say(why, why_size, "a wait needs a buffer");
      return -1;
   }
   if (!pipe_buffer_map_range(buffer->device->pipe, buffer->res, 0, buffer->size,
                              PIPE_MAP_READ | (for_write ? PIPE_MAP_WRITE : 0), &xfer)) {
      say(why, why_size, "a %zu-byte buffer could not be mapped to wait for the GPU", buffer->size);
      return -1;
   }
   pipe_buffer_unmap(buffer->device->pipe, xfer);
   return 0;
}

int
rwa_texture_read(struct rwa_texture *texture, unsigned level, unsigned layer,
                 const unsigned origin[3], const unsigned size[3], void *bytes,
                 size_t stride, char *why, size_t why_size)
{
   struct pipe_context *pipe = texture->device->pipe;
   struct pipe_box box;
   size_t row;

   if (!bytes) {
      say(why, why_size, "nowhere to read a texture into");
      return -1;
   }
   if (format_is_depth_stencil(texture->res->format)) {
      say(why, why_size, "reading texels out of a %s texture: it has %s, and the one answer "
                         "this call can give would be whichever aspect the caller did not "
                         "mean. rwa_depth_read takes a float per texel, a byte per texel, "
                         "or both", texture->format_name,
          format_has_depth(texture->res->format) && format_has_stencil(texture->res->format)
             ? "a depth and a stencil aspect"
             : format_has_depth(texture->res->format) ? "a depth aspect"
                                                      : "a stencil aspect");
      return -1;
   }
   /* A multisample texture has no one texel to give back: it holds nr_samples values
    * per texel and this call's answer is one of them, which is the same shape of
    * refusal as a depth texel's two aspects -- except that there is nowhere to add a
    * sample argument either, because Metal has no call that reads one sample of a
    * multisample texture to the processor (-getBytes: refuses one for the storage-mode
    * reason rwa_texture_write gives). The two things that read one in Metal are a
    * shader (read(coord, sample), which is what this library binds it for) and a
    * resolve into a one-sample texture, which this library has not got.
    */
   if (texture->res->nr_samples > 1) {
      say(why, why_size, "reading texels out of a %s of %u samples per texel: it holds %u "
                         "values per texel and the one answer this call can give would be "
                         "whichever sample the caller did not mean. Metal reads one with a "
                         "shader's read(coord, sample) or with a resolve, and neither is "
                         "this call", texture->format_name, texture->res->nr_samples,
          texture->res->nr_samples);
      return -1;
   }
   if (!texture_box(texture, level, layer, origin, size, &box, why, why_size) ||
       !caller_stride(texture, &box, stride, &row, why, why_size))
      return -1;

   struct pipe_transfer *xfer = NULL;
   const uint8_t *map = pipe->texture_map(pipe, texture->res, res_level(texture, level),
                                          PIPE_MAP_READ, &box, &xfer);
   if (!map) {
      say(why, why_size, "the GPU driver would not map a %ux%u region of this texture for "
                         "the processor", box.width, box.height);
      return -1;
   }

   /* Row by row, because the driver's rows are as far apart as its own layout says and
    * the caller's are as far apart as the caller said. They are equal often enough
    * that a single memcpy would pass every test here and then tear on the phone, where
    * freedreno's pitch is aligned and softpipe's is not.
    */
   /* (the K40's: rows of blocks for a compressed format, whose blocks it hands back as stored) */
   size_t texel_row = (size_t)util_format_get_nblocksx(texture->res->format, box.width) *
                      util_format_get_blocksize(texture->res->format);
   unsigned rows = util_format_get_nblocksy(texture->res->format, box.height);
   uint8_t *dst = bytes;
   for (int z = 0; z < box.depth; z++)
      for (unsigned y = 0; y < rows; y++)
         memcpy(dst + ((size_t)z * rows + y) * row,
                map + (size_t)z * xfer->layer_stride + (size_t)y * xfer->stride, texel_row);

   pipe->texture_unmap(pipe, xfer);
   return 0;
}

/*
 * What a depth/stencil texture holds, one aspect at a time (air_metal.h).
 *
 * The decoding is Mesa's own for the format and not arithmetic written here. That is
 * the same decision as the colour format table being identities only, and it is what
 * makes Depth16Unorm and Depth32Float comparable at all: both come back as a float in
 * [0, 1], 65535 and 1.0f being the same depth. util_format also knows the layouts this
 * library would otherwise have to guess -- freedreno keeps Z32_FLOAT_S8X24_UINT as two
 * resources and its transfer helper interleaves them for a map
 * (U_TRANSFER_HELPER_SEPARATE_Z32S8 in freedreno_resource.c), so what arrives here is
 * the packed format whichever back end it came from.
 */
int
rwa_depth_read(struct rwa_texture *texture, unsigned level, unsigned layer,
               const unsigned origin[3], const unsigned size[3], float *depth,
               uint8_t *stencil, char *why, size_t why_size)
{
   struct pipe_context *pipe = texture->device->pipe;
   enum pipe_format format = texture->res->format;
   struct pipe_box box;

   if (!depth && !stencil) {
      say(why, why_size, "a depth read that asks for neither aspect");
      return -1;
   }
   if (!format_is_depth_stencil(format)) {
      say(why, why_size, "%s is a colour format and has no depth or stencil aspect; its "
                         "texels come back through rwa_texture_read", texture->format_name);
      return -1;
   }
   /* An aspect the format has not got is refused by name rather than zeroed: a caller
    * asking for the stencil of a Depth32Float texture believes it allocated a different
    * texture, and a buffer of zeros would be evidence for that belief.
    */
   if (depth && (!format_has_depth(format) || metal_stencil_only(texture->shape.pixel_format))) {
      say(why, why_size, "the depth of a %s texture, which has only a stencil aspect",
          texture->format_name);
      return -1;
   }
   if (stencil && !format_has_stencil(format)) {
      say(why, why_size, "the stencil of a %s texture, which has only a depth aspect",
          texture->format_name);
      return -1;
   }
   /* A multisample depth attachment is refused here for rwa_texture_read's reason and
    * not for this one's: the aspect is named, the sample is not, and there is no Metal
    * call that reads one sample of one to the processor.
    */
   if (texture->res->nr_samples > 1) {
      say(why, why_size, "the depth of a %s of %u samples per texel: this call gives one "
                         "value per texel and such a texture holds %u, with no argument "
                         "here to say which. A multisample depth attachment is read by a "
                         "shader or resolved, and this library resolves nothing",
          texture->format_name, texture->res->nr_samples, texture->res->nr_samples);
      return -1;
   }
   if (!texture_box(texture, level, layer, origin, size, &box, why, why_size))
      return -1;

   const struct util_format_unpack_description *unpack =
      util_format_unpack_description(format);
   if ((depth && !unpack->unpack_z_float) || (stencil && !unpack->unpack_s_8uint)) {
      say(why, why_size, "Mesa has no unpacker for the %s aspect of %s, and this library "
                         "will not take the bits apart itself",
          depth && !unpack->unpack_z_float ? "depth" : "stencil", texture->format_name);
      return -1;
   }

   struct pipe_transfer *xfer = NULL;
   const uint8_t *map = pipe->texture_map(pipe, texture->res, res_level(texture, level),
                                          PIPE_MAP_READ, &box, &xfer);
   if (!map) {
      say(why, why_size, "the GPU driver would not map a %ux%u region of this %s texture "
                         "for the processor", box.width, box.height, texture->format_name);
      return -1;
   }

   /* Row by row and slice by slice, for rwa_texture_read's reason: the driver's rows are
    * as far apart as its layout says. The caller's are tightly packed, one value per
    * texel, which is what the contract promises and is why there is no stride argument.
    */
   for (int z = 0; z < box.depth; z++) {
      for (int y = 0; y < box.height; y++) {
         const uint8_t *row = map + (size_t)z * xfer->layer_stride + (size_t)y * xfer->stride;
         size_t at = ((size_t)z * box.height + y) * box.width;
         if (depth)
            unpack->unpack_z_float(depth + at, 0, row, 0, box.width, 1);
         if (stencil)
            unpack->unpack_s_8uint(stencil + at, 0, row, 0, box.width, 1);
      }
   }

   pipe->texture_unmap(pipe, xfer);
   return 0;
}

/* MTLCompareFunction as PIPE_FUNC_x. It lives with the depth/stencil state further
 * down, because a depth test is where a compare function was first needed; the sampler
 * needs the same translation now that the shader's own `constexpr sampler` word carries
 * one, and the whole argument of docs/air.md 3.3 is that the two paths speak ONE
 * vocabulary. So it is declared here rather than copied.
 */
static bool compare_function_from_metal(unsigned f, unsigned *out, const char *what,
                                        char *why, size_t why_size);

/*
 * Metal's sampler in Gallium's terms. One function, for both of the two ways a sampler
 * reaches this library: the API's (MTLSamplerDescriptor, through rwa_sampler_state) and
 * the shader's own `constexpr sampler` word, which sampler_state_from_air turns into
 * the first. Keeping one mapping is what makes the two comparable, which is the whole
 * argument of air_metal.h's comment on rwa_sampler_state and of docs/air.md 3.3's 15
 * cases.
 *
 * Metal's clamp_to_zero is a wrap mode and not a border colour: outside the texture it
 * reads transparent black, in every channel including alpha, and the border colour is
 * not configurable for it. Gallium has no such mode, so it becomes CLAMP_TO_BORDER with
 * a zero border -- which is the same thing and is worth writing down, because the
 * obvious reading of that enum value is clamp_to_border with a default border, and one
 * of Apple's own binaries prints it that way (nir_air.h, docs/air.md 3.3).
 *
 * rwa_sampler_state carries no border colour, so clamp_to_border gets Metal's own
 * default, MTLSamplerBorderColorTransparentBlack -- the same thing clamp_to_zero reads.
 * A driver that wants opaque black or white has nothing in this contract to say it
 * with. (2026-12-22) A shader's own word that asks for one gets it all the same: its
 * one caller writes the colour into the Gallium state afterwards (own_sampler_extras).
 */
static bool
sampler_state_from_metal(const struct rwa_sampler_state *st, struct pipe_sampler_state *out,
                         char *why, size_t why_size)
{
   static const unsigned wrap[] = {
      [RWA_ADDRESS_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      [RWA_ADDRESS_MIRROR_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE,
      [RWA_ADDRESS_REPEAT] = PIPE_TEX_WRAP_REPEAT,
      [RWA_ADDRESS_MIRROR_REPEAT] = PIPE_TEX_WRAP_MIRROR_REPEAT,
      [RWA_ADDRESS_CLAMP_TO_ZERO] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
      [RWA_ADDRESS_CLAMP_TO_BORDER] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
   };
   static const char *const axis[3] = { "s", "t", "r" };

   for (unsigned i = 0; i < 3; i++) {
      if (st->address[i] >= ARRAY_SIZE(wrap)) {
         say(why, why_size, "address mode %u on %s is not one of MTLSamplerAddressMode's six",
             st->address[i], axis[i]);
         return false;
      }
   }
   if (st->min_filter > RWA_FILTER_LINEAR || st->mag_filter > RWA_FILTER_LINEAR) {
      say(why, why_size, "filters %u and %u: MTLSamplerMinMagFilter is nearest or linear",
          st->min_filter, st->mag_filter);
      return false;
   }
   if (st->mip_filter > RWA_MIP_LINEAR) {
      say(why, why_size, "mip filter %u is not one of MTLSamplerMipFilter's three",
          st->mip_filter);
      return false;
   }
   unsigned compare_func;
   if (!compare_function_from_metal(st->compare_function, &compare_func,
                                    "the sampler's compare function", why, why_size))
      return false;
   if (st->max_anisotropy > 16) {
      say(why, why_size, "a maxAnisotropy of %u, where Metal's range is 1 to 16",
          st->max_anisotropy);
      return false;
   }
   if (!(st->lod_min <= st->lod_max)) {
      say(why, why_size, "a LOD clamp of [%g, %g]", (double)st->lod_min,
          (double)st->lod_max);
      return false;
   }

   /* MTLSamplerMipFilter and PIPE_TEX_MIPFILTER are not in the same order -- Gallium's
    * NONE is last and Metal's NotMipmapped is first -- so this is a table and not a
    * cast.
    */
   static const unsigned mip[] = {
      [RWA_MIP_NOT_MIPMAPPED] = PIPE_TEX_MIPFILTER_NONE,
      [RWA_MIP_NEAREST] = PIPE_TEX_MIPFILTER_NEAREST,
      [RWA_MIP_LINEAR] = PIPE_TEX_MIPFILTER_LINEAR,
   };

   *out = (struct pipe_sampler_state){
      .wrap_s = wrap[st->address[0]],
      .wrap_t = wrap[st->address[1]],
      .wrap_r = wrap[st->address[2]],
      .min_img_filter = st->min_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                            : PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = st->mag_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                            : PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = mip[st->mip_filter],
      /* Metal decides at the SAMPLE CALL whether a comparison happens
       * (sample_compare) and not in the sampler, so this state is the one a plain
       * sample() wants and rwa_sampler_create builds a second object out of it with
       * the comparison switched on (struct rwa_sampler). A stage binds that one into
       * the slots a shadow instruction reads and this one everywhere else -- which is
       * Metal's rule said in Gallium's words, and is why the function below is mapped
       * through a table whether a comparison happens or not.
       */
      .compare_mode = PIPE_TEX_COMPARE_NONE,
      .compare_func = compare_func,
      /* Gallium's field means the opposite of Metal's property, and both are called
       * something like "normalized": zero anisotropy is off, and unnormalized_coords
       * is pixel space.
       */
      .unnormalized_coords = !st->normalized_coordinates,
      .max_anisotropy = st->max_anisotropy > 1 ? st->max_anisotropy : 0,
      /* (2027-01-01) Within what the GPU's word holds, 4.8 bits: freedreno multiplies by 256 and cuts the rest off
       * (A6XX_TEX_SAMP_1_MAX_LOD), and 65504 -- the highest level of every `constexpr sampler` whose shader names none --
       * is 0 in the twelve bits that stay. Such a sampler never left level 0, mip_filter or not; nor did one an
       * application clamped at 16, 32, 64 or 256. FLT_MAX, MTLSamplerDescriptor's own default, saturated to all ones
       * and hid it. No texture has more than 15 levels.
       */
      .min_lod = CLAMP(st->lod_min, 0.0f, 4095.0f / 256.0f),
      .max_lod = CLAMP(st->lod_max, 0.0f, 4095.0f / 256.0f),
   };
   /* transparent black, which is both Metal's default border colour and what
    * clamp_to_zero reads by definition. Written out rather than left to the zeroing
    * above, because it is a decision and not an omission.
    */
   out->border_color.f[0] = out->border_color.f[1] = 0.0f;
   out->border_color.f[2] = out->border_color.f[3] = 0.0f;

   /* Apple's own header says non-normalized coordinates "should only be used with 1D
    * and 2D textures with the ClampToEdge wrap mode, otherwise the results of sampling
    * are undefined" -- and this library does not enforce that, on purpose: one of
    * Apple's own shaders in the corpus is sampler(coord::pixel, filter::linear,
    * address::clamp_to_zero), and sampcheck.py measured what that must return against
    * Apple's rules, 15 cases exact (docs/air.md 3.3). Refusing it here would refuse a
    * shader that has been checked.
    */
   return true;
}

/* The shader's own `constexpr sampler`, said in the API's words first.
 *
 * The two enumerations are not the same, and that is the whole reason this goes through
 * rwa_sampler_state instead of mapping the word straight to Gallium: in the 64-bit word
 * a shader carries, 0 is clamp_to_zero and 1 clamp_to_edge (nir_air.h, docs/air.md
 * 3.3); in MTLSamplerAddressMode 0 is clampToEdge and 4 clampToZero. One table indexed
 * by "the address mode" would be right for one of them and silently wrong for the other
 * -- the commonest field in the corpus, and the same trap docs/air.md 3.3 records about
 * Apple's own printer.
 */
static bool
sampler_state_from_air(const struct air_sampler_state *a, unsigned index,
                       struct rwa_sampler_state *out, char *why, size_t why_size)
{
   static const unsigned address[] = {
      [AIR_SAMPLER_CLAMP_TO_ZERO] = RWA_ADDRESS_CLAMP_TO_ZERO,
      [AIR_SAMPLER_CLAMP_TO_EDGE] = RWA_ADDRESS_CLAMP_TO_EDGE,
      [AIR_SAMPLER_REPEAT] = RWA_ADDRESS_REPEAT,
      [AIR_SAMPLER_MIRRORED_REPEAT] = RWA_ADDRESS_MIRROR_REPEAT,
      [AIR_SAMPLER_CLAMP_TO_BORDER] = RWA_ADDRESS_CLAMP_TO_BORDER,
   };

   for (unsigned i = 0; i < 3; i++) {
      if (a->address[i] >= ARRAY_SIZE(address)) {
         say(why, why_size, "the shader's own sampler at index %u carries address mode %u, "
                            "which is none of the five its word can hold", index,
             a->address[i]);
         return false;
      }
      /* (2026-12-22) AIR_SAMPLER_CLAMP_TO_BORDER is address code 0 with an opaque
       * border (nir_air.h): the colour has no field in this contract, so the one
       * caller, bind_stage's inline sampler, writes it into the Gallium state itself
       * (own_sampler_extras). It was refused here -- and never reached, because code
       * 0 with an opaque border was decoded as clamp_to_zero and sampled transparent
       * black. A colour past 2 the translator refuses already; said here too.
       */
      if (a->address[i] == AIR_SAMPLER_CLAMP_TO_BORDER && a->border_color > 2) {
         say(why, why_size, "the shader's own sampler at index %u clamps to border colour %u, "
                            "and Metal's are 0 to 2", index, a->border_color);
         return false;
      }
   }

   /* Bicubic is a Metal filter with no MTLSamplerMinMagFilter and no Gallium
    * equivalent. air_run samples it as linear and says so in its own line; a library
    * hands a driver a result, so it refuses instead. No module of the corpus carries
    * it (docs/air.md 3.3).
    */
   if (a->mag_filter == AIR_SAMPLER_BICUBIC || a->min_filter == AIR_SAMPLER_BICUBIC) {
      say(why, why_size, "the shader's own sampler at index %u asks for filter::bicubic, "
                         "which neither MTLSamplerDescriptor nor this GPU has", index);
      return false;
   }
   if (a->mag_filter > AIR_SAMPLER_BICUBIC || a->min_filter > AIR_SAMPLER_BICUBIC ||
       a->mip_filter > AIR_SAMPLER_MIP_LINEAR) {
      say(why, why_size, "the shader's own sampler at index %u carries filters %u/%u/%u, "
                         "which are not values its word can hold", index, a->mag_filter,
          a->min_filter, a->mip_filter);
      return false;
   }

   /*
    * The word's comparison function, which is NOT MTLCompareFunction's order and not
    * AGX's either -- the one field in this word where a cast would turn a comparison
    * into its opposite, so it is a table, and the table has three sources.
    *
    *   AIR, bits 16-19         MTLCompareFunction        AGX's _AGCCompareFunction
    *   0 none                  (Never: see below)        0 NONE
    *   1 less                  1 Less                    2 LESS
    *   2 less_equal            3 LessEqual               3 LEQUAL
    *   3 greater               4 Greater                 4 GREATER
    *   4 greater_equal         6 GreaterEqual            5 GEQUAL
    *   5 equal                 2 Equal                   6 EQUAL
    *   6 not_equal             5 NotEqual                7 NOTEQUAL
    *   7 always                7 Always                  8 ALWAYS
    *   8 never                 0 Never                   1 NEVER
    *
    * Casting the AIR value into MTLCompareFunction is wrong for five of the nine and
    * reverses the direction of two of them: 2 `less_equal` would arrive as Equal and 3
    * `greater` as LessEqual. Casting it into AGX's enumeration -- the other plausible
    * reading, since AGX is what Apple's own stack does with this field -- is wrong for
    * eight of the nine and, decisively, would make the DEFAULT mean `always`.
    *
    * Where the three columns come from:
    *
    *  - Apple's own metal_stdlib on the device declares `enum class compare_func` with
    *    these nine names in this order (metal_texture), and metal_config defines both
    *    __HAVE_NONE_COMPARE_FUNCTION__ and __HAVE_ALWAYS_NEVER_COMPARE_FUNCTION__ for
    *    this language version, so all nine exist.
    *  - the VALUES are clang's own, out of the macro table in libGPUCompilerImpl that
    *    defines __METAL_COMPARE_FUNC_*__: NOT_EQUAL 6, ALWAYS 7, NEVER 8, each value
    *    emitted beside its name.
    *  - and the mapping is confirmed by Apple's DECODER, AIRConstSampler::
    *    constructFlatReply in AGXCompilerCore, which reads this very field and
    *    translates it with a byte table -- `ubfx x8, x8, #16, #4; sub x8, #1;
    *    lsr x9, 0x0108070605040302, x8*8` -- so field 1 becomes AGC 2 (LESS), field 8
    *    becomes AGC 1 (NEVER), and field 0 falls out of range to AGC 0 (NONE). The
    *    same function reads the address modes at bits 0-8, the filters at 9-14 and the
    *    two LOD halves at bytes 3 and 5, which is how this reading of the whole word
    *    is checked and not only of this field.
    *
    * `never` AT 8 IS THE DEFAULT, AND THAT IS THE WHOLE POINT. _get_sampler_state() in
    * Apple's header initialises the field to __METAL_COMPARE_FUNC_NEVER__, so every
    * `constexpr sampler` whose source names no compare_func carries 8 -- including all
    * three words the 456-module corpus holds, whose every other unnamed field also
    * comes out equal to the header's default. The refusal this replaces tested for
    * `!= 0`, read `none` as the default, and so refused every inline sampler Apple's
    * compiler has ever emitted. In one boot of the window server that was 653 of 653
    * failed draws (logs/032854-run.log), all of them at value 8.
    *
    * `none` has no MTLCompareFunction: the API enumeration has eight values and no
    * "not configured". It becomes Never, which is MTLSamplerDescriptor's own default
    * for compareFunction, so a word that says `compare_func::none` and a descriptor
    * nobody touched arrive as the same sampler -- true for a plain sample, which is
    * the only thing either can do. What is NOT true is that they mean the same to a
    * comparison, where AGX keeps NONE and NEVER apart, so bind_stage refuses a shadow
    * instruction that reads a sampler whose word says `none` rather than comparing
    * with a function Apple spells differently.
    */
   static const unsigned compare[] = {
      [0] = 0,   /* none          -> MTLCompareFunctionNever, and see above */
      [1] = 1,   /* less          -> MTLCompareFunctionLess */
      [2] = 3,   /* less_equal    -> MTLCompareFunctionLessEqual */
      [3] = 4,   /* greater       -> MTLCompareFunctionGreater */
      [4] = 6,   /* greater_equal -> MTLCompareFunctionGreaterEqual */
      [5] = 2,   /* equal         -> MTLCompareFunctionEqual */
      [6] = 5,   /* not_equal     -> MTLCompareFunctionNotEqual */
      [7] = 7,   /* always        -> MTLCompareFunctionAlways */
      [8] = 0,   /* never         -> MTLCompareFunctionNever */
   };
   if (a->compare_func >= ARRAY_SIZE(compare)) {
      say(why, why_size, "the shader's own sampler at index %u carries compare function %u, "
                         "and Metal's compare_func has nine values: 0 none to 8 never",
          index, a->compare_func);
      return false;
   }

   static const unsigned filter[] = {
      [AIR_SAMPLER_NEAREST] = RWA_FILTER_NEAREST,
      [AIR_SAMPLER_LINEAR] = RWA_FILTER_LINEAR,
   };
   /* AIR_SAMPLER_MIP_* and MTLSamplerMipFilter happen to be in the same order; said as
    * a table anyway, so that the next field someone adds is not cast through by habit.
    */
   static const unsigned mip[] = {
      [AIR_SAMPLER_MIP_NONE] = RWA_MIP_NOT_MIPMAPPED,
      [AIR_SAMPLER_MIP_NEAREST] = RWA_MIP_NEAREST,
      [AIR_SAMPLER_MIP_LINEAR] = RWA_MIP_LINEAR,
   };

   *out = (struct rwa_sampler_state){
      .address = { address[a->address[0]], address[a->address[1]], address[a->address[2]] },
      .min_filter = filter[a->min_filter],
      .mag_filter = filter[a->mag_filter],
      .mip_filter = mip[a->mip_filter],
      .compare_function = compare[a->compare_func],
      .max_anisotropy = a->max_anisotropy,
      /* the word says coord::pixel; the descriptor says normalizedCoordinates = NO */
      .normalized_coordinates = !a->pixel_coord,
      /* halves, as their bits, which is how the word carries them: the corpus's
       * samplers all come out as [0, 65504], and that range is two separate 16-bit
       * fields a wrong layout would not land on (docs/air.md 3.3).
       */
      .lod_min = _mesa_half_to_float(a->lod_min),
      .lod_max = _mesa_half_to_float(a->lod_max),
   };
   return true;
}

/*
 * (2026-12-22) What the shader's own word says and MTLSamplerDescriptor's terms (rwa_sampler_state) have no field for,
 * written into the Gallium state sampler_state_from_metal made of it:
 *  - the border colour of address code 0 with an opaque border (AIR_SAMPLER_CLAMP_TO_BORDER, nir_air.h): opaque
 *    black (0, 0, 0, 1) or opaque white (1, 1, 1, 1), as floats -- what a texture of a normalised or float format
 *    reads; a pure-integer texture sampled through it reads the driver's conversion of those words (freedreno's a6xx
 *    builds its border entry from border_color_format's channels, fd6_texture.cc setup_border_color: with
 *    PIPE_FORMAT_NONE, as here, all four as floats, every representation filled);
 *  - the two-word form's LOD bias (a half), added to the computed LOD as Metal's bias() is, within the +-15 freedreno
 *    takes (its max_texture_lod_bias; A6XX_TEX_SAMP_0_LOD_BIAS is a fixed-point field of the sampler word).
 * A word in the one-word form with a transparent border changes nothing here: the state is what it was.
 */
static void
own_sampler_extras(const struct air_sampler_state *a, struct pipe_sampler_state *st)
{
   if ((a->address[0] == AIR_SAMPLER_CLAMP_TO_BORDER || a->address[1] == AIR_SAMPLER_CLAMP_TO_BORDER ||
        a->address[2] == AIR_SAMPLER_CLAMP_TO_BORDER) && a->border_color != 0) {
      const float rgb = a->border_color == 2 ? 1.0f : 0.0f;
      st->border_color.f[0] = st->border_color.f[1] = st->border_color.f[2] = rgb;
      st->border_color.f[3] = 1.0f;
   }
   if (a->lod_bias)
      st->lod_bias = CLAMP(_mesa_half_to_float(a->lod_bias), -15.0f, 15.0f);
}

struct rwa_sampler *
rwa_sampler_create(struct rwa_device *device, const struct rwa_sampler_state *state,
                   char *why, size_t why_size)
{
   if (!state) {
      say(why, why_size, "a sampler with no state");
      return NULL;
   }

   struct pipe_sampler_state st;
   if (!sampler_state_from_metal(state, &st, why, why_size))
      return NULL;

   struct rwa_sampler *sampler = calloc(1, sizeof(*sampler));
   if (!sampler) {
      say(why, why_size, "out of memory making a sampler");
      return NULL;
   }
   sampler->device = device;
   sampler->cso = device->pipe->create_sampler_state(device->pipe, &st);
   /* and the same state once more with the comparison switched on, for the slots a
    * sample_compare reads: struct rwa_sampler says why there have to be two. The
    * function is already in `st` -- sampler_state_from_metal mapped it whether a
    * comparison happens or not -- so this is one field and not a second translation.
    */
   st.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
   sampler->cso_compare = device->pipe->create_sampler_state(device->pipe, &st);
   if (!sampler->cso || !sampler->cso_compare) {
      say(why, why_size, "%s would not make a sampler of that state",
          rwa_device_name(device));
      if (sampler->cso)
         device->pipe->delete_sampler_state(device->pipe, sampler->cso);
      if (sampler->cso_compare)
         device->pipe->delete_sampler_state(device->pipe, sampler->cso_compare);
      free(sampler);
      return NULL;
   }
   return sampler;
}

void
rwa_sampler_destroy(struct rwa_sampler *sampler)
{
   if (!sampler)
      return;
   /* Nothing is unbound here: rwa_dispatch binds the samplers it needs and unbinds
    * them once its fence has come back, so nothing of this is in the context now. It
    * matters that it is not -- softpipe's delete_sampler_state is a plain FREE
    * (sp_state_sampler.c), so a state deleted while bound leaves the context holding
    * freed memory until something else is bound over it.
    */
   argbuf_scrub(sampler->device, NULL, NULL, sampler);
   sampler->device->lean_gen++;   /* (W11 A2: rwa_device.draw_lean) */
   /* (the K40's, 11-16) ... except what keep_bound draws left bound (rwa_device.kept): out of the context first */
   if (kept_holds(sampler->device, NULL, sampler->cso) || kept_holds(sampler->device, NULL, sampler->cso_compare))
      kept_drop(sampler->device);
   sampler->device->pipe->delete_sampler_state(sampler->device->pipe, sampler->cso);
   sampler->device->pipe->delete_sampler_state(sampler->device->pipe,
                                               sampler->cso_compare);
   free(sampler);
}

/*
 * ---------------------------------------------------------------------------------------
 * THE ARGUMENT BUFFER RECORDER: MTLArgumentEncoder's three set calls, and nothing
 * written into the buffer.
 *
 * air_metal.h carries the whole of why. In one line: the frontend resolved every member
 * of every set to a binding while translating, Metal's 8-byte handles mean nothing to a
 * driver that binds by index, and so an encoder here records (resource, Metal id)
 * against (destination buffer, destination offset) and the draw binds what it finds.
 */

/* The encoding at `offset` of this buffer, or NULL. A buffer with no encodings -- which
 * is every buffer that is only ever a buffer -- answers in one comparison.
 */
static struct rwa_argbuf_encoding *
argbuf_find(const struct rwa_buffer *dest, size_t offset)
{
   for (struct rwa_argbuf_encoding *e = dest ? dest->encodings : NULL; e; e = e->next) {
      if (e->offset == offset)
         return e;
   }
   return NULL;
}

/* (2026-12-10, W11 A2) argbuf_find for a draw under HAKIOS_METAL_DRAW_LEAN=1: the encoding found is moved to the front
 * of its buffer's list, so that the next draw of the same set finds it first however many encodings the buffer holds
 * (an application that packs every object's set into one buffer). The list's order means nothing else: offsets are
 * unique in it, and everything else walks all of it (argbuf_scrub, argbuf_forget_all). Under the caller's lock, as
 * every other touch of the list. */
static struct rwa_argbuf_encoding *
argbuf_find_front(struct rwa_buffer *dest, size_t offset)
{
   struct rwa_argbuf_encoding **link = dest ? &dest->encodings : NULL;

   for (; link && *link; link = &(*link)->next) {
      struct rwa_argbuf_encoding *e = *link;

      if (e->offset != offset)
         continue;
      if (link != &dest->encodings) {
         *link = e->next;
         e->next = dest->encodings;
         dest->encodings = e;
      }
      return e;
   }
   return NULL;
}

/* The encoding at `offset`, made if it is not there, with room for `id`.
 *
 * It is NOT cleared when it is found, and that is Metal's behaviour rather than a
 * shortcut: -setArgumentBuffer:offset: starts an encoding over a buffer whose BYTES are
 * still whatever the last encoding wrote there, so an application that sets three of
 * five members leaves the other two as they were. A record that cleared itself would
 * refuse a draw Metal would have made.
 */
static struct rwa_argbuf_encoding *
argbuf_encoding_for(struct rwa_buffer *dest, size_t offset, unsigned id, char *why,
                    size_t why_size)
{
   struct rwa_argbuf_encoding *e = argbuf_find(dest, offset);

   if (!e) {
      e = calloc(1, sizeof(*e));
      if (!e) {
         say(why, why_size, "out of memory recording an argument buffer");
         return NULL;
      }
      e->offset = offset;
      e->next = dest->encodings;
      dest->encodings = e;
      /* and the buffer joins the device's list of buffers that hold records, once, so
       * that destroying a resource can scrub itself out of them */
      if (!dest->listed) {
         dest->listed = true;
         dest->next_encoded = dest->device->encoded;
         dest->device->encoded = dest;
      }
   }

   if (id >= e->slots) {
      unsigned want = (id + 8) & ~7u;
      struct rwa_argbuf_slot *grown = realloc(e->slot, want * sizeof(*grown));

      if (!grown) {
         say(why, why_size, "out of memory recording member %u of an argument buffer", id);
         return NULL;
      }
      memset(grown + e->slots, 0, (want - e->slots) * sizeof(*grown));
      e->slot = grown;
      e->slots = want;
   }
   return e;
}

/* What every one of the three set calls checks before it records anything. `where` names
 * the call in the sentence, because "a texture" and "a buffer" are different mistakes.
 */
static struct rwa_argbuf_encoding *
argbuf_begin_member(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                    const char *what, char *why, size_t why_size)
{
   if (!dest) {
      say(why, why_size, "%s was encoded into no argument buffer at all: Metal's "
                         "-setArgumentBuffer:offset: has to name one first", what);
      return NULL;
   }
   dest->device->lean_gen++;   /* (W11 A2: a record may change; rwa_device.draw_lean) */
   if (id >= RWA_MAX_ARGBUF_MEMBERS) {
      say(why, why_size, "%s was encoded at id %u and this library records %u members of "
                         "a set", what, id, RWA_MAX_ARGBUF_MEMBERS);
      return NULL;
   }
   /* The handle Metal would write is eight bytes at dest_offset + 8 * id, and an
    * encoding that does not fit the buffer is an application that allocated it from
    * something other than -encodedLength. Nothing of ours would read those bytes, which
    * is exactly why it has to be said here: this library would otherwise be the only
    * thing in the system that did not notice.
    */
   size_t need = dest_offset + (size_t)8 * id + 8;
   if (need > dest->size) {
      say(why, why_size, "%s was encoded at id %u of an argument buffer at offset %zu, "
                         "which Metal would write %zu bytes into, and that buffer holds "
                         "%zu", what, id, dest_offset, need, dest->size);
      return NULL;
   }
   return argbuf_encoding_for(dest, dest_offset, id, why, why_size);
}

int
rwa_argbuf_encode_buffer(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                         struct rwa_buffer *buffer, size_t offset, char *why,
                         size_t why_size)
{
   struct rwa_argbuf_encoding *e =
      argbuf_begin_member(dest, dest_offset, id, "a buffer", why, why_size);

   if (!e)
      return -1;
   if (!buffer) {
      say(why, why_size, "no buffer was encoded at id %u, and a member of a set cannot "
                         "be unbound: this library binds every member a shader declares "
                         "and refuses the draw otherwise", id);
      return -1;
   }
   if (buffer->device != dest->device) {
      say(why, why_size, "the buffer encoded at id %u belongs to another device", id);
      return -1;
   }
   if (offset > buffer->size) {
      say(why, why_size, "the buffer encoded at id %u is bound at offset %zu of %zu "
                         "bytes", id, offset, buffer->size);
      return -1;
   }
   if (!e->slot[id].set)
      e->members++;
   e->slot[id] = (struct rwa_argbuf_slot){ .set = true, .kind = RWA_ARGBUF_BUFFER,
                                           .buffer = buffer, .offset = offset };
   return 0;
}

int
rwa_argbuf_encode_texture(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                          struct rwa_texture *texture, char *why, size_t why_size)
{
   struct rwa_argbuf_encoding *e =
      argbuf_begin_member(dest, dest_offset, id, "a texture", why, why_size);

   if (!e)
      return -1;
   if (!texture) {
      say(why, why_size, "no texture was encoded at id %u, and a member of a set cannot "
                         "be unbound", id);
      return -1;
   }
   if (texture->device != dest->device) {
      say(why, why_size, "the texture encoded at id %u belongs to another device", id);
      return -1;
   }
   if (!e->slot[id].set)
      e->members++;
   e->slot[id] = (struct rwa_argbuf_slot){ .set = true, .kind = RWA_ARGBUF_TEXTURE,
                                           .texture = texture };
   return 0;
}

int
rwa_argbuf_encode_sampler(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                          struct rwa_sampler *sampler, char *why, size_t why_size)
{
   struct rwa_argbuf_encoding *e =
      argbuf_begin_member(dest, dest_offset, id, "a sampler", why, why_size);

   if (!e)
      return -1;
   if (!sampler) {
      say(why, why_size, "no sampler was encoded at id %u, and a member of a set cannot "
                         "be unbound", id);
      return -1;
   }
   if (sampler->device != dest->device) {
      say(why, why_size, "the sampler encoded at id %u belongs to another device", id);
      return -1;
   }
   if (!e->slot[id].set)
      e->members++;
   e->slot[id] = (struct rwa_argbuf_slot){ .set = true, .kind = RWA_ARGBUF_SAMPLER,
                                           .sampler = sampler };
   return 0;
}

unsigned
rwa_argbuf_encoded_members(const struct rwa_buffer *dest, size_t dest_offset)
{
   const struct rwa_argbuf_encoding *e = argbuf_find(dest, dest_offset);

   return e ? e->members : 0;
}

/*
 * A resource destroyed after it was encoded, scrubbed out of every record that names it.
 *
 * Metal would let the handle go stale and the GPU read freed memory, which is what
 * -useResource: and MTLHeap residency exist to prevent on that side. Here the record
 * holds a pointer this library would dereference at the next draw, so the alternative to
 * scrubbing is not a wrong picture but a crash in this library -- and a flag left behind
 * turns it into a sentence naming the member instead.
 */
static void
argbuf_scrub(struct rwa_device *device, const struct rwa_buffer *buffer,
             const struct rwa_texture *texture, const struct rwa_sampler *sampler)
{
   for (struct rwa_buffer *b = device ? device->encoded : NULL; b; b = b->next_encoded) {
      for (struct rwa_argbuf_encoding *e = b->encodings; e; e = e->next) {
         for (unsigned i = 0; i < e->slots; i++) {
            struct rwa_argbuf_slot *sl = &e->slot[i];

            if (!sl->set || sl->destroyed)
               continue;
            if ((buffer && sl->buffer == buffer) ||
                (texture && sl->texture == texture) ||
                (sampler && sl->sampler == sampler)) {
               sl->destroyed = true;
               sl->buffer = NULL;
               sl->texture = NULL;
               sl->sampler = NULL;
            }
         }
      }
   }
}

/* And the records of a buffer that is itself going away. Called from
 * rwa_buffer_destroy, which also scrubs that buffer out of everybody else's records.
 */
static void
argbuf_forget_all(struct rwa_buffer *dest)
{
   struct rwa_argbuf_encoding *e = dest->encodings;

   while (e) {
      struct rwa_argbuf_encoding *next = e->next;

      free(e->slot);
      free(e);
      e = next;
   }
   dest->encodings = NULL;
   if (dest->listed) {
      struct rwa_buffer **link = &dest->device->encoded;

      while (*link && *link != dest)
         link = &(*link)->next_encoded;
      if (*link == dest)
         *link = dest->next_encoded;
      dest->listed = false;
      dest->next_encoded = NULL;
   }
}

/*
 * WHAT A BUFFER'S OFFSET HAS TO SATISFY, for a member of an argument buffer and for a
 * plain buffer argument alike -- one rule and one sentence, because they are the same
 * arithmetic: Metal's own `offset:` from -setFragmentBuffer:offset:atIndex: or from
 * -[MTLArgumentEncoder setBuffer:offset:atIndex:], and Gallium's binding underneath.
 *
 * A constant binding can use Gallium's user_buffer. A device binding
 * must stay writable in place. FD650 encodes dword offsets, so a byte
 * or halfword argument supplies its low bits through the stage's private
 * constants. Keep the original alignment for other arguments and for
 * screens requiring a larger base alignment.
 */
static int
buffer_offset_ok(const struct rwa_device *device, const struct air_resource *r,
                 const struct rwa_buffer *b, size_t offset, const char *name,
                 const char *what, char *why, size_t why_size)
{
   if (offset > b->size) {
      say(why, why_size, "%s is bound at offset %zu of a buffer that holds %zu bytes",
          what, offset, b->size);
      return -1;
   }
   unsigned align = device->ssbo_offset_align;
   if (align <= 4 && (r->type_align == 1 || r->type_align == 2))
      align = r->type_align;
   if (r->kind == AIR_RESOURCE_DEVICE_BUFFER && offset % align != 0) {
      say(why, why_size, "%s is bound at offset %zu, but the device argument in %s "
                         "requires an offset divisible by %u", what, offset, name, align);
      return -1;
   }
   return 0;
}

/*
 * THE OFFSET A DIRECT BUFFER ARGUMENT WAS BOUND AT, out of the stage's buffer table, and
 * the cross-check between the two tables a driver fills.
 *
 * `rwa_bindings.buffers` says which buffer is at index n and the table says where in it;
 * a driver fills both from the one table Metal has, so where both name a buffer they must
 * name the same one. Two that disagree are a driver filling one of them from the wrong
 * place -- and the alternative to refusing is binding one buffer's memory at the other
 * one's offset, which is a wrong picture and not an error.
 */
static int
direct_buffer_offset(const struct air_resource *r, const struct rwa_bindings *bindings,
                     const struct rwa_buffer_bind *table, unsigned table_count,
                     const char *name, size_t *offset, char *why, size_t why_size)
{
   *offset = 0;
   if (!table || r->index >= table_count || !table[r->index].buffer)
      return 0;
   if (bindings->buffers && r->index < bindings->buffer_count &&
       bindings->buffers[r->index] &&
       bindings->buffers[r->index] != table[r->index].buffer) {
      say(why, why_size, "the two buffer tables of this draw disagree about index %u: %s "
                         "reads a buffer there, and one table names one buffer and the "
                         "other names another", r->index, name);
      return -1;
   }
   *offset = table[r->index].offset;
   return 0;
}

/*
 * ONE MEMBER, AT THE DRAW: what is bound for the resource the frontend resolved out of a
 * set, and the five refusals that are the whole point of this feature.
 *
 * `r` is a resource whose `argbuf_set` is not ~0u: a member of the set bound at Metal
 * buffer index `r->argbuf_set`, named `r->argbuf_id` by the application and bound at
 * `r->index` by this library. What comes back is whichever of the three pointers the
 * member's kind asks for, or -1 and a sentence.
 */
static int
argbuf_member(const struct air_resource *r, const struct rwa_buffer_bind *table,
              unsigned table_count, const char *name, struct rwa_buffer **buffer,
              size_t *offset, struct rwa_texture **texture, struct rwa_sampler **sampler,
              char *why, size_t why_size)
{
   const char *kind = r->kind == AIR_RESOURCE_SAMPLER   ? "sampler"
                    : r->kind == AIR_RESOURCE_TEXTURE   ? "texture"
                    : r->kind == AIR_RESOURCE_IMAGE     ? "texture"
                                                        : "buffer";
   const char *member = r->name ? r->name : "an unnamed member";

   if (buffer)
      *buffer = NULL;
   if (texture)
      *texture = NULL;
   if (sampler)
      *sampler = NULL;
   if (offset)
      *offset = 0;

   /* Nothing bound at the set's own Metal index. The shader would read a descriptor out
    * of memory that is not there at all.
    */
   const struct rwa_buffer_bind *bind =
      table && r->argbuf_set < table_count ? &table[r->argbuf_set] : NULL;
   if (!bind || !bind->buffer) {
      say(why, why_size, "%s reads %s `%s` out of the argument buffer at Metal buffer "
                         "index %u and nothing is bound there (%u slot%s given)", name,
          kind, member, r->argbuf_set, table_count, table_count == 1 ? "" : "s");
      return -1;
   }

   /*
    * THE REFUSAL THIS FEATURE IS MOSTLY MADE OF: a buffer is bound there, and it was
    * never filled through an MTLArgumentEncoder.
    *
    * Metal's argument buffer holds 8-byte handles, and an application may put them there
    * by any means: the processor writing them, a compute kernel writing them, a blit
    * copying them from another buffer. This library binds a member from the RECORD an
    * encoder left and never from the buffer's contents, so for those three there is
    * nothing to bind -- and nothing distinguishes such a buffer from a correctly encoded
    * one except the absence of that record. The alternative to this sentence is not a
    * worse picture, it is drawing over whatever resource index 0 happens to hold.
    *
    * (2026-12-10, W11 A2) HAKIOS_METAL_DRAW_LEAN=1: one lookup for both questions, the encoding moved to the front of
    * the buffer's list (argbuf_find_front); the same answers.
    */
   const bool lean = bind->buffer->device->draw_lean;
   const struct rwa_argbuf_encoding *found = lean ? argbuf_find_front(bind->buffer, bind->offset) : NULL;

   if (lean ? !found || found->members == 0 : rwa_argbuf_encoded_members(bind->buffer, bind->offset) == 0) {
      say(why, why_size, "the buffer bound as the argument buffer at Metal buffer index "
                         "%u (offset %zu) was never filled through an MTLArgumentEncoder, "
                         "so there is no record of what %s's %s `%s` (id %u) should be. "
                         "This driver binds an argument buffer's members from what the "
                         "encoder recorded and never from the handles in the buffer, "
                         "which are an Apple GPU's descriptors; one written by the "
                         "processor, by a kernel or by a blit cannot be read here at all",
          r->argbuf_set, bind->offset, name, kind, member, r->argbuf_id);
      return -1;
   }

   const struct rwa_argbuf_encoding *e = lean ? found : argbuf_find(bind->buffer, bind->offset);
   const struct rwa_argbuf_slot *sl =
      e && r->argbuf_id < e->slots ? &e->slot[r->argbuf_id] : NULL;

   /* Encoded, but not this member: Metal would have written a handle of zero there and
    * the GPU would read descriptor zero of the device, which is some other resource.
    */
   if (!sl || !sl->set) {
      say(why, why_size, "%s reads %s `%s` at id %u of the argument buffer at Metal "
                         "buffer index %u, and that id was never set on the encoder "
                         "(%u member%s encoded at offset %zu)", name, kind, member,
          r->argbuf_id, r->argbuf_set, e ? e->members : 0,
          e && e->members == 1 ? "" : "s", bind->offset);
      return -1;
   }
   if (sl->destroyed) {
      say(why, why_size, "the %s encoded at id %u of the argument buffer at Metal buffer "
                         "index %u has been destroyed since, and %s reads `%s` out of it",
          kind, r->argbuf_id, r->argbuf_set, name, member);
      return -1;
   }

   /* Encoded as the wrong kind of thing. The id is the same number in both namings, so
    * an application that sent -setTexture:atIndex: where the shader declares a buffer
    * has either the wrong shader or the wrong id, and the handle Metal wrote would be a
    * texture descriptor read as a pointer.
    */
   unsigned want = r->kind == AIR_RESOURCE_SAMPLER ? RWA_ARGBUF_SAMPLER
                 : r->kind == AIR_RESOURCE_TEXTURE ? RWA_ARGBUF_TEXTURE
                 : r->kind == AIR_RESOURCE_IMAGE   ? RWA_ARGBUF_TEXTURE
                                                   : RWA_ARGBUF_BUFFER;
   if (sl->kind != want) {
      static const char *const encoded_as[] = { "a buffer", "a texture", "a sampler" };

      say(why, why_size, "%s declares %s `%s` at id %u of the argument buffer at Metal "
                         "buffer index %u, and %s was encoded there", name, kind, member,
          r->argbuf_id, r->argbuf_set,
          sl->kind < 3 ? encoded_as[sl->kind] : "something else");
      return -1;
   }

   if (want == RWA_ARGBUF_BUFFER) {
      /* Metal's own offset:, honoured, by the rule a direct argument's offset follows:
       * see buffer_offset_ok, which is where both sentences live.
       *
       * (2026-12-10, W11 A2) HAKIOS_METAL_DRAW_LEAN=1: buffer_offset_ok is a pure check, so it is asked first without
       * the member's name and again with it only when it says no -- as check_bindings does for a direct buffer (11-17);
       * the same sentence either way.
       */
      char what[192];

      if (lean && buffer_offset_ok(sl->buffer->device, r, sl->buffer, sl->offset, name,
                                   "a member", why, why_size) == 0) {
         /* (fits: no name needed) */
      } else {
         snprintf(what, sizeof(what), "the buffer encoded at id %u of the argument buffer at "
                                      "Metal buffer index %u (member `%s`)", r->argbuf_id,
                  r->argbuf_set, member);
         if (buffer_offset_ok(sl->buffer->device, r, sl->buffer, sl->offset, name, what, why,
                              why_size) != 0)
            return -1;
      }
      if (buffer)
         *buffer = sl->buffer;
      if (offset)
         *offset = sl->offset;
   } else if (want == RWA_ARGBUF_TEXTURE) {
      if (texture)
         *texture = sl->texture;
   } else if (sampler) {
      *sampler = sl->sampler;
   }
   return 0;
}

/*
 * The element type of a texture argument as Apple's metadata declares it, onto the slot:
 * the word inside the angle brackets of air.arg_type_name, which is the Metal
 * programmer's own `texture2d<half, write>` or `texture2d<uint, sample>`.
 *
 * It is read from the name rather than from the shader's instructions because it is the
 * declaration a driver has to honour, and the only statement of the element type in
 * hand that did not come through this front end's translation. All three fields are
 * written or none: a name this does not recognise leaves declared_element NULL, which
 * is how every reader asks whether there is a declaration at all.
 */
static void
declare_slot_element(const char *type_name, struct rwa_slot *slot)
{
   const char *lt = type_name ? strchr(type_name, '<') : NULL;
   if (!lt)
      return;
   for (lt++; *lt == ' '; lt++)
      ;

   /* Every element type MSL allows a texture: 32- and 16-bit, and no 8-bit one -- a
    * texture of chars is spelled with a normalised format and read as float.
    */
   static const struct { const char *word; nir_alu_type type; unsigned bits; } words[] = {
      { "float",  nir_type_float, 32 }, { "half",   nir_type_float, 16 },
      { "int",    nir_type_int,   32 }, { "short",  nir_type_int,   16 },
      { "uint",   nir_type_uint,  32 }, { "ushort", nir_type_uint,  16 },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(words); i++) {
      size_t n = strlen(words[i].word);
      /* the whole word and not a prefix of it: "ushort" must not read as "uint" */
      if (strncmp(lt, words[i].word, n) ||
          (lt[n] != ',' && lt[n] != '>' && lt[n] != ' '))
         continue;
      slot->declared_type = words[i].type;
      slot->declared_element = words[i].word;
      slot->declared_bits = words[i].bits;
      return;
   }
}

/* The shape of every texture slot a kernel touches, off its own instructions.
 *
 * This is air_run's image_shapes() and texture_shapes() in one pass, and the reason
 * they read instructions rather than the Metal type name in the metadata is theirs:
 * air.read_texture_* and air.write_texture_* become nir_image_load and nir_image_store
 * while a read-only texture's read() becomes a txf (air_intrinsics.c), so whether a
 * slot wants a sampler view or an image view, and what element type it is read as, are
 * properties of the instruction the GPU will execute. air_run reads them to invent a
 * texture; here they are read to check the one the caller brought, which is the same
 * knowledge pointed the other way.
 *
 * Per slot and not per shader: BlitLumaKernel_Unorm reads a uint image and writes a
 * half one, so one answer for the kernel would be right for one of its two images and
 * quietly wrong for the other.
 *
 * `compare_sampler` is the one answer here that is about SAMPLER slots and not texture
 * slots, and is optional. It records which samplers a shadow texture instruction reads,
 * which is the question struct rwa_sampler exists to answer: Metal decides at the
 * sample call that a comparison happens, Gallium decides it in the sampler state, and
 * the two only agree if the comparison is switched on for exactly these slots. Read off
 * the instructions for the same reason everything else here is: a `constexpr sampler`
 * carrying compare_func::less is still a plain sampler to every sample() that reads it.
 */
static void
slot_shapes(nir_shader *cs, struct rwa_slot *slots, unsigned nslots,
            bool compare_sampler[RWA_MAX_TEXTURES])
{
   nir_foreach_function_impl(impl, cs) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            unsigned binding;
            nir_alu_type type;
            enum glsl_sampler_dim dim;
            bool is_array;

            bool is_tex = instr->type == nir_instr_type_tex;

            if (is_tex) {
               nir_tex_instr *t = nir_instr_as_tex(instr);
               binding = t->texture_index;
               type = t->dest_type;
               dim = t->sampler_dim;
               is_array = t->is_array;
               if (compare_sampler && t->is_shadow &&
                   t->sampler_index < RWA_MAX_TEXTURES)
                  compare_sampler[t->sampler_index] = true;
               if (t->is_shadow && binding < nslots)
                  slots[binding].shadow = true;
            } else if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
               if (in->intrinsic == nir_intrinsic_image_load)
                  type = nir_intrinsic_dest_type(in);
               else if (in->intrinsic == nir_intrinsic_image_store)
                  type = nir_intrinsic_src_type(in);
               else
                  continue;
               /* a computed binding: there is nothing here to check a texture against,
                * and the slot stays unknown rather than wrongly shaped
                */
               if (!nir_src_is_const(in->src[0]))
                  continue;
               binding = nir_src_as_uint(in->src[0]);
               dim = nir_intrinsic_image_dim(in);
               is_array = nir_intrinsic_image_array(in);
            } else {
               continue;
            }

            if (binding >= nslots)
               continue;   /* an index past the slots is refused by name in rwa_dispatch */
            if (!slots[binding].shape_known) {
               slots[binding].shape_known = true;
               slots[binding].dim = dim;
               slots[binding].is_array = is_array;
            }

            /* The element type is taken from a tex instruction and from nothing else.
             *
             * nir_tex_instr::dest_type is a real statement about the texture: a half
             * texture read through Metal's read() becomes a txf whose dest_type is
             * float16, and that is the type the slot holds. An image_load's dest_type
             * and an image_store's src_type are not: with format=none they mean "raw
             * bits, the bound image's format decides the conversion", so the front end
             * emits uint for both, and BlitKernel_Unorm -- whose dst is declared
             * texture2d<half, write> -- stores through src_type=uint. Reading that as a
             * claim about the texture refused 5 of AV1SW's 11 kernels when each was
             * bound the formats its own metadata asks for, measured with
             * air_metal_test: every one of the _Unorm kernels, whose destination is
             * half, and for binding a float format to what was taken for an integer
             * shader -- the opposite of what Apple declared.
             *
             * The shape (dim, array) is a different matter and is taken from either,
             * because an image intrinsic's image_dim does say which texture it is.
             */
            if (is_tex && !slots[binding].type_known) {
               slots[binding].type_known = true;
               slots[binding].type = nir_alu_type_get_base_type(type);
            }
         }
      }
   }
}

static void dump_air(const void *bitcode, size_t size, const char *entry);
static nir_shader *translate_disk(struct rwa_device *device, void *mem_ctx, const void *bitcode, size_t size,
                                  const char *entry, const struct air_to_nir_options *opts,
                                  struct air_shader_info *info, const char **error);

static int
constant_order(const void *a, const void *b)
{
   const struct air_constant_value *x = a, *y = b;
   return x->index < y->index ? -1 : x->index > y->index;
}

/* (2026-12-14, S2.5) a stage's constants as the translator takes them: with `given` (rwa_render_create_fc,
 * rwa_compute_create_fc) the caller's values, sorted by index so that one set of values is one cache key, and every
 * constant not given left undefined; without, the module's own, each defined and zero (module_constants) */
static void
stage_constants(void *mem_ctx, const struct rwa_stage_constants *given, struct air_to_nir_options *opts)
{
   if (!given) {
      opts->module_constants = true;
      return;
   }
   unsigned n = given->values ? given->count : 0;
   struct air_constant_value *v = n ? rzalloc_array(mem_ctx, struct air_constant_value, n) : NULL;

   if (!v)
      n = 0;
   for (unsigned i = 0; i < n; i++) {
      v[i].index = given->values[i].index;
      v[i].bits = given->values[i].bits;
   }
   if (n > 1)
      qsort(v, n, sizeof(*v), constant_order);
   opts->module_constants = false;
   opts->constants = v;
   opts->num_constants = n;
   /* (2026-12-14, phone 01:27) and translated as Metal's specialisation leaves the module: what the constants leave
    * out is left out (no resource, varying slot, attribute or output), what they decide is decided -- without it the
    * uber shaders kept every gated buffer and varying, so draws were left out for buffers nothing bound and the
    * stages' varyings sat in different slots (nir_air.h air_to_nir_options.specialize) */
   opts->specialize = true;
}

/*
 * (2026-12-14, S2.5) THE TWO STAGES' VARYINGS AGREE: this library links a vertex output to a fragment input by its
 * slot (VARYING_SLOT_VAR0 + its place among the stage's own), and each stage numbers what it has. Two stages
 * specialised alike -- Metal's own pair, or two folded the same way -- agree; a folded stage beside one made otherwise
 * may not. Every fragment input is looked for among the vertex outputs by the name both give it (air_varying.link);
 * false, with the sentence written, when one is missing there or sits in another slot.
 */
static bool
varyings_agree(const struct air_shader_info *vinfo, const struct air_shader_info *finfo, char *why, size_t why_size)
{
   for (unsigned i = 0; i < finfo->num_varyings; i++) {
      const struct air_varying *in = &finfo->varyings[i];
      const struct air_varying *out = NULL;
      if (!in->link)
         continue;
      for (unsigned k = 0; k < vinfo->num_varyings && !out; k++)
         if (vinfo->varyings[k].link && !strcmp(vinfo->varyings[k].link, in->link))
            out = &vinfo->varyings[k];
      if (!out || out->slot != in->slot) {
         say(why, why_size, "the fragment stage reads %s at varying %d and the vertex stage %s", in->link,
             (int)in->slot - VARYING_SLOT_VAR0, out ? "writes it at another" : "does not write it");
         return false;
      }
   }
   return true;
}

/*
 * (2026-12-23, Yamanote Rush's title screen: a button's label, the scrolling board and a panel missing) THE TWO
 * STAGES LINKED BY NAME -- docs/air.md's "a pipeline-time link step assigns the same VARYING_SLOT_VAR* to the same
 * name on both sides", written down and never done. Each stage numbers its own varyings in the order it declares
 * them (air_to_nir.c translate_input / translate_output), so a fragment stage that reads some of the vertex outputs
 * with a gap between them reads the wrong ones. Unity's UI/Default with a RectMask2D (UNITY_UI_CLIP_RECT): the vertex
 * stage writes COLOR0, TEXCOORD0, TEXCOORD1 (the world position) and TEXCOORD2 (the clip mask) at VAR0..VAR3, the
 * fragment stage reads COLOR0, TEXCOORD0 and TEXCOORD2 -- at VAR2, where the vertex stage put the world position: the
 * mask's arithmetic came out 0 and every clipped element was drawn with alpha 0. Metal links by the name both give it
 * ([[user(...)]] / generated(...)), and so does this: each vertex output takes the slot of the fragment input of its
 * name, the outputs no fragment input names the slots left over. On the pipeline's own clone of the vertex stage
 * (translate_cached), before make_stage_cso lowers it. `apply` false: nothing changed, only counted. Returns how many
 * outputs move (0: the two already agree), or -1 when they cannot be placed; `first` gets the first that moves.
 */
static int
link_varyings_by_name(nir_shader *vs, struct air_shader_info *vinfo, const struct air_shader_info *finfo, bool apply,
                      char *first, size_t first_size)
{
   int to[32];
   bool taken[32] = { false };
   int moved = 0;

   for (unsigned s = 0; s < 32; s++)
      to[s] = -1;
   for (unsigned i = 0; i < finfo->num_varyings; i++) {
      unsigned s = finfo->varyings[i].slot - VARYING_SLOT_VAR0;
      if (s < 32)
         taken[s] = true;
   }
   for (unsigned k = 0; k < vinfo->num_varyings; k++) {
      const struct air_varying *out = &vinfo->varyings[k];
      unsigned s = out->slot - VARYING_SLOT_VAR0;
      if (s >= 32 || !out->link)
         continue;
      for (unsigned i = 0; i < finfo->num_varyings; i++) {
         const struct air_varying *in = &finfo->varyings[i];
         if (in->link && !strcmp(in->link, out->link) && in->slot - VARYING_SLOT_VAR0 < 32) {
            to[s] = (int)(in->slot - VARYING_SLOT_VAR0);
            break;
         }
      }
   }
   unsigned next = 0;
   for (unsigned k = 0; k < vinfo->num_varyings; k++) {
      unsigned s = vinfo->varyings[k].slot - VARYING_SLOT_VAR0;
      if (s >= 32 || to[s] >= 0)
         continue;
      while (next < 32 && taken[next])
         next++;
      if (next >= 32)
         return -1;
      to[s] = (int)next;
      taken[next] = true;
   }
   for (unsigned k = 0; k < vinfo->num_varyings; k++) {
      unsigned s = vinfo->varyings[k].slot - VARYING_SLOT_VAR0;
      if (s >= 32 || to[s] == (int)s)
         continue;
      if (moved++ == 0 && first)
         snprintf(first, first_size, "%s from varying %u to %d", vinfo->varyings[k].link ? vinfo->varyings[k].link
                  : "(unnamed)", s, to[s]);
   }
   if (!apply || moved == 0)
      return moved;
   nir_foreach_shader_out_variable(var, vs) {
      if (var->data.location < VARYING_SLOT_VAR0 || var->data.location >= VARYING_SLOT_VAR0 + 32)
         continue;
      int t = to[var->data.location - VARYING_SLOT_VAR0];
      if (t >= 0)
         var->data.location = VARYING_SLOT_VAR0 + t;
   }
   for (unsigned k = 0; k < vinfo->num_varyings; k++) {
      unsigned s = vinfo->varyings[k].slot - VARYING_SLOT_VAR0;
      if (s < 32 && to[s] >= 0)
         vinfo->varyings[k].slot = VARYING_SLOT_VAR0 + to[s];
   }
   return moved;
}

static struct rwa_compute *
compute_create(struct rwa_device *device, const void *bitcode, size_t size,
               const char *entry, struct rwa_stage_constants *given, struct rwa_compute_info *info,
               char *why, size_t why_size)
{
   if (!bitcode || size < 4) {
      say(why, why_size, "%zu bytes is not a shader module", size);
      return NULL;
   }

   struct rwa_compute *compute = calloc(1, sizeof(*compute));
   if (!compute) {
      say(why, why_size, "out of memory compiling a shader");
      return NULL;
   }
   compute->device = device;
   compute->mem_ctx = ralloc_context(NULL);

   /* Function constants are taken as zero. There is nothing to take them from: Metal's
    * specialization goes through -[MTLFunction newFunctionWithConstantValues:], which
    * is one of the methods that run inside Metal's own classes through a nil compiler
    * and return nil before a driver sees them (docs/metal.md 10.7). A module that needs
    * real values will say so -- the translator refuses what it cannot fold.
    */
   /* library_wrapper is false, unlike air_run --library: a wrapped air.visible function
    * is a shader made up to be measurable, not a pipeline anyone can dispatch. Metal
    * stitches those into a caller at pipeline time (air.stitching_info), which this
    * frontend does not implement, and a driver asked to make a compute pipeline out of
    * one should be told that rather than handed a wrapper.
    *
    * (the K40's, 11-17) the zero constants read from the translation's own parse of the module
    * (air_to_nir_options.module_constants), not by a second read of it
    *
    * (2026-12-14, S2.5) ... or the caller's own values (rwa_compute_create_fc)
    */
   struct air_to_nir_options options = {
      /* (the K40's, 11-17) the grid's shape from kernel inputs on the GPU (softpipe: from its own grid, and no
       * pieces of grids there: rwa_compute_grid_split_ok) */
      .grid_inputs = !device->software,
   };
   stage_constants(compute->mem_ctx, given, &options);
   const char *error;
   /* (the K40's, 11-16) translated without the caller's lock (rwa_device_set_lock) */
   if (device->unlock)
      device->unlock(device->lock_context);
   dump_air(bitcode, size, entry);
   compute->nir = translate_disk(device, compute->mem_ctx, bitcode, size, entry, &options, &compute->info, &error);
   if (device->lock)
      device->lock(device->lock_context);
   if (compute->nir)
      compute->grid_inputs = options.grid_inputs && compute->info.reads_group_grid;
   if (!compute->nir) {
      /* The sentence the translator wrote, which is the one that matters: it begins
       * with its own category (reader, stage, interface, instruction, intrinsic) and
       * names what it met. 135 of the corpus's 456 modules are refused with one of
       * these, and a driver should repeat it to the application rather than swallow it.
       */
      say(why, why_size, "%s", error ? error : "the module could not be translated");
      if (given)
         given->refused = 1;    /* (2026-12-14, S2.5: rwa_compute_create_fc) */
      goto fail;
   }

   if (compute->info.stage != MESA_SHADER_COMPUTE) {
      /* Nothing reaches the first branch as of now: the translator refuses an
       * air.visible function itself, with "stage: air.visible, a library function (not
       * yet)", and never returns info for one. It is here because that refusal is the
       * frontend's own wording about its own limit, and the day the frontend translates
       * these without a wrapper this is the sentence a driver should get instead.
       */
      if (compute->info.stage == MESA_SHADER_NONE)
         say(why, why_size, "%s is an air.visible library function and not an entry "
                            "point, so it is not a compute pipeline: Metal stitches "
                            "these into a caller at pipeline time",
             compute->info.entry_point ? compute->info.entry_point : "the function");
      else
         /* the stage in words and not as its enumerator's name: this sentence ends up
          * in an NSError that an application shows a person
          */
         say(why, why_size, "%s is a %s shader, and this makes compute pipelines",
             compute->info.entry_point ? compute->info.entry_point : "the function",
             compute->info.stage >= MESA_SHADER_VERTEX &&
             compute->info.stage < MESA_SHADER_STAGES
                ? _mesa_shader_stage_to_string(compute->info.stage) : "non-compute");
      goto fail;
   }

   /* What the shader expects to be bound, counted the way Metal counts it: by the
    * highest index plus one, because the indices are the binding numbers and a kernel
    * using [[buffer(14)]] alone still needs fifteen slots to be reachable.
    */
   for (unsigned i = 0; i < compute->info.num_resources; i++) {
      const struct air_resource *r = &compute->info.resources[i];
      /* (the K40's) an argument nothing reads is not counted: check_bindings */
      if (r->unused && r->argbuf_set == ~0u && r->kind != AIR_RESOURCE_THREADGROUP_BUFFER)
         continue;
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
         /* (12-09, W9 A4) LLVMPIPE ONLY (the PC's bench): it keeps 16 constant buffers and asserts on a 17th
          * (llvmpipe_set_constant_buffer) -- MPSNDArray's ndArrayPooling kernels read [[buffer(23)]] and (29) as
          * constant buffers. Refused by name there, as softpipe's limits are; freedreno takes 31 (never here). */
         if (device->software && r->index >= RWA_LP_CONSTANT_UBOS && screen_is_llvmpipe(device->screen)) {
            say(why, why_size, "%s reads constant buffer %u, and llvmpipe keeps %u",
                compute->info.entry_point ? compute->info.entry_point : "the kernel", r->index,
                RWA_LP_CONSTANT_UBOS);
            goto fail;
         }
         FALLTHROUGH;
      case AIR_RESOURCE_DEVICE_BUFFER:
         compute->caps.buffers = MAX2(compute->caps.buffers, r->index + 1);
         break;
      case AIR_RESOURCE_THREADGROUP_BUFFER:
         /* Metal sizes this one at dispatch, with
          * -setThreadgroupMemoryLength:atIndex:, and rwa_dispatch has no argument for
          * it. Recorded rather than refused here, so that a pipeline which is
          * perfectly compilable is not refused for the sake of a dispatch nobody has
          * asked for yet.
          */
         compute->dynamic_threadgroup = true;
         if (r->index < AIR_TG_BUFFERS)          /* (the front end refuses any other) */
            compute->dynamic_mask |= 1u << r->index;
         break;
      case AIR_RESOURCE_TEXTURE:
         compute->caps.textures = MAX2(compute->caps.textures, r->index + 1);
         /* and which slot it is, so that a dispatch can bind a sampler view here and
          * an image view at the next index: Metal gives a sampled texture and a
          * written one the same [[texture(n)]] index space, and a driver told only
          * "textures: 2" cannot tell which of the two it has.
          */
         if (r->index < ARRAY_SIZE(compute->slots)) {
            compute->slots[r->index].sampled = true;
            compute->slots[r->index].read |= r->read;
            compute->slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &compute->slots[r->index]);
         }
         break;
      case AIR_RESOURCE_IMAGE:
         /* A texture the kernel writes. Metal gives it a [[texture(n)]] index like any
          * other, so it counts in the same total a driver has to fill; what differs is
          * that Gallium wants it as an image view and not a sampler view
          * (air_to_nir.c), which is why the two are counted apart as well.
          */
         compute->caps.textures = MAX2(compute->caps.textures, r->index + 1);
         if (r->index < RWA_MAX_TEXTURES) {
            compute->slots[r->index].stored = true;
            compute->slots[r->index].read |= r->read;
            compute->slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &compute->slots[r->index]);
         }
         break;
      case AIR_RESOURCE_SAMPLER:
         /* Only the ones the API has to bind. A `constexpr sampler` the shader declares
          * itself is already decoded (air_resource.sampler) and is nothing for a driver
          * to create; counting it here would tell the driver to bind a slot it must
          * leave alone.
          */
         if (!r->inline_sampler)
            compute->caps.samplers = MAX2(compute->caps.samplers, r->index + 1);
         break;
      }
   }

   slot_shapes(compute->nir, compute->slots, ARRAY_SIZE(compute->slots), compute->compare_sampler);

   compute->caps.static_shared_bytes = compute->info.threadgroup_bytes;
   compute->caps.max_threads_per_group = device->max_threads_per_group;
   compute->caps.thread_execution_width = device->thread_execution_width;
   /* (W10 P3.2) a kernel that takes a 64-bit SIMD-group vote (simd_ballot, simd_active_threads_mask) is held to
    * one 64-lane wave (air_intrinsics.c ballot64: SUBGROUP_SIZE_REQUIRE_64, tools/mesa/metal/ir3-wavesize-require.patch
    * -> IR3_SINGLE_ONLY), and on the GPU that is its width -- what it reports, not the screen's 32. (A software
    * screen keeps its own: llvmpipe's vector width is the SIMD-group there.) */
   if (!device->software && compute->nir->info.subgroup_size == SUBGROUP_SIZE_REQUIRE_64)
      compute->caps.thread_execution_width = 64;
   /* (W10 P3.5) a kernel translated on Metal's 32-lane SIMD-group (boot-arg metal_simd32=1: every SIMD-group function
    * clustered to 32 lanes of the wave, air_intrinsics.c) reports that width, which is then the truth */
   if (compute->info.simd_width)
      compute->caps.thread_execution_width = compute->info.simd_width;
   /* And which of those buffer indices are sets rather than arguments, so that a driver
    * knows which of its bound buffers to pass as rwa_dispatch_buffers' array.
    */
   if (argbuf_mask_of(&compute->info,
                      compute->info.entry_point ? compute->info.entry_point
                                                : "the function",
                      &compute->caps.argbuf_mask, why, why_size) != 0)
      goto fail;

   if (!prepare_ssbo_bytes(device, compute->nir, &compute->info, &compute->ssbo_bytes, why, why_size))
      goto fail;
   if (info)
      *info = compute->caps;
   return compute;

fail:
   ralloc_free(compute->mem_ctx);
   free(compute);
   return NULL;
}

struct rwa_compute *
rwa_compute_create(struct rwa_device *device, const void *bitcode, size_t size,
                   const char *entry, struct rwa_compute_info *info,
                   char *why, size_t why_size)
{
   return compute_create(device, bitcode, size, entry, NULL, info, why, why_size);
}

/* (2026-12-14, S2.5) air_metal.h */
struct rwa_compute *
rwa_compute_create_fc(struct rwa_device *device, const void *bitcode, size_t size,
                      const char *entry, struct rwa_stage_constants *constants,
                      struct rwa_compute_info *info, char *why, size_t why_size)
{
   if (constants)
      constants->refused = 0;
   return compute_create(device, bitcode, size, entry, constants, info, why, why_size);
}

/* Unbound before it is deleted, always. A Gallium context keeps a pointer to the state
 * bound in it, and softpipe asserts that the one being deleted is not that pointer
 * (sp_state_shader.c, softpipe_delete_compute_state) -- rightly, since the alternative
 * is a context holding freed memory until something else is bound. air_run never meets
 * this because a harness that runs one kernel and exits never deletes anything; a
 * library whose caller makes and drops pipelines all day meets it at once.
 *
 * Unbinding another pipeline's state in passing costs nothing: the device has one
 * context, and rwa_dispatch binds the state it is about to launch every time rather than
 * trusting what was bound before.
 */
static void
delete_compute_state(struct rwa_device *device, void *cso)
{
   device->pipe->bind_compute_state(device->pipe, NULL);
   device->pipe->delete_compute_state(device->pipe, cso);
}

void
rwa_compute_destroy(struct rwa_compute *compute)
{
   if (!compute)
      return;
   for (unsigned i = 0; i < RWA_COMPUTE_STATES; i++)
      if (compute->states[i].cso)
         delete_compute_state(compute->device, compute->states[i].cso);
   /* and the states built for the samplers the shader declared itself. Nothing is
    * unbound first, for the reason rwa_sampler_destroy gives: a dispatch leaves
    * nothing of its own bound.
    */
   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++)
      if (compute->own_sampler[i])
         compute->device->pipe->delete_sampler_state(compute->device->pipe,
                                                     compute->own_sampler[i]);
   ralloc_free(compute->mem_ctx);
   free(compute);
}

/* The compiled state for one threadgroup size, made on demand and kept.
 *
 * The size is baked in rather than left variable, and that is not optional: softpipe
 * reads the block size from TGSI_PROPERTY_CS_FIXED_BLOCK_*, and with a variable size
 * those are zero, so it runs ZERO threads and the output buffer comes back exactly as
 * it went in. That looked like a kernel that did nothing (docs/air.md section 7.4). It
 * is also the only path with evidence behind it: every number in docs/air.md was
 * measured through a fixed size, so this does what has been measured and not what the
 * hardware might also accept.
 *
 * A clone, because a Gallium driver takes the NIR it is given -- ir3 lowers I/O in it
 * and then steals it into the shader object -- and because the passes below fold the
 * threadgroup size into the code, so the shader as translated has to stay untouched for
 * the next size.
 */
static void ubo_read_ends(nir_shader *nir, unsigned end[PIPE_MAX_CONSTANT_BUFFERS]);   /* (W10 P2b, by the stages) */

static void *
compute_state_for(struct rwa_compute *compute, const unsigned block[3], const unsigned shared_extra[AIR_TG_BUFFERS],
                  const unsigned **ubo_end, char *why, size_t why_size)
{
   struct rwa_device *device = compute->device;

   for (unsigned i = 0; i < RWA_COMPUTE_STATES; i++) {
      if (compute->states[i].cso && compute->states[i].block[0] == block[0] &&
          compute->states[i].block[1] == block[1] && compute->states[i].block[2] == block[2] &&
          !memcmp(compute->states[i].shared, shared_extra, sizeof(compute->states[i].shared))) {
         *ubo_end = compute->states[i].ubo_end;   /* (2026-12-09, W10 P2b) */
         return compute->states[i].cso;
      }
   }

   /* (the K40's, 11-17) a free entry, or the oldest made */
   unsigned slot = RWA_COMPUTE_STATES;
   for (unsigned i = 0; i < RWA_COMPUTE_STATES && slot == RWA_COMPUTE_STATES; i++)
      if (!compute->states[i].cso)
         slot = i;
   if (slot == RWA_COMPUTE_STATES) {
      slot = compute->next_state;
      compute->next_state = (compute->next_state + 1) % RWA_COMPUTE_STATES;
      delete_compute_state(device, compute->states[slot].cso);
      compute->states[slot].cso = NULL;
   }

   nir_shader *cs = nir_shader_clone(NULL, compute->nir);
   if (!cs) {
      say(why, why_size, "out of memory compiling the shader");
      return NULL;
   }
   cs->info.workgroup_size[0] = block[0];
   cs->info.workgroup_size[1] = block[1];
   cs->info.workgroup_size[2] = block[2];
   cs->info.workgroup_size_variable = false;
   /* (the K40's) the dispatch's threadgroup buffers, baked in like the block size -- (11-18) all of them, after the
    * shader's own static threadgroup memory, each base marker of the front end's replaced by its offset
    * (air_place_threadgroup_buffers); until 11-18 one buffer at offset 0, and a kernel with both refused */
   air_place_threadgroup_buffers(cs, shared_extra);

   finalize_for_gallium(cs, device->screen, !device->software);
   /* (2026-12-09, W10 P2b) how far it reads its constant buffers, before the driver takes the shader */
   unsigned reads[PIPE_MAX_CONSTANT_BUFFERS] = { 0 };
   if (device->ubo_range)
      ubo_read_ends(cs, reads);

   void *cso = device->pipe->create_compute_state(device->pipe,
      &(struct pipe_compute_state){
         .ir_type = PIPE_SHADER_IR_NIR, .prog = cs,
         .static_shared_mem = cs->info.shared_size,
         /* (the K40's, 11-17) the grid's shape (dispatch_from) */
         .req_input_mem = compute->grid_inputs ? AIR_GRID_INPUT_BYTES : 0 });
   if (!cso) {
      /* The clone is not freed here: a driver that refused it may or may not have taken
       * it already, and neither of the two drivers in this build can reach this at all
       * (both return a state object and report a bad shader later, at launch).
       */
      say(why, why_size, "%s would not make a compute pipeline of %s",
          device->screen->get_name(device->screen),
          compute->info.entry_point ? compute->info.entry_point : "the shader");
      return NULL;
   }

   /* What the compiled variant really takes, where the driver will say: this is the
    * hardware's number and not the screen's guess, because it is read off the variant
    * ir3 produced (fd6_get_compute_state_info -> threadsize_base * max_waves, doubled
    * for a double-wide variant). Checked rather than reported, since the pipeline has
    * already told its caller what it believed at creation.
    */
   if (device->pipe->get_compute_state_info) {
      struct pipe_compute_state_object_info si = { 0 };
      device->pipe->get_compute_state_info(device->pipe, cso, &si);
      unsigned threads = block[0] * block[1] * block[2];
      if (si.max_threads && threads > si.max_threads) {
         say(why, why_size, "this dispatch asks for %u threads in a threadgroup and the "
                            "compiled shader takes at most %u: it uses too many "
                            "registers for a group that large", threads, si.max_threads);
         delete_compute_state(device, cso);
         return NULL;
      }
   }

   compute->states[slot].cso = cso;
   compute->states[slot].block[0] = block[0];
   compute->states[slot].block[1] = block[1];
   compute->states[slot].block[2] = block[2];
   memcpy(compute->states[slot].shared, shared_extra, sizeof(compute->states[slot].shared));
   memcpy(compute->states[slot].ubo_end, reads, sizeof(reads));
   *ubo_end = compute->states[slot].ubo_end;
   /* (11-18) NOT waited for here as a render pipeline's stages are (rwa_render_draw): a6xx's compute state is an
    * fd6_compute_state WRAPPING its ir3_shader_state (fd6_compute.cc), and ir3_get_shader on it waited on a fence that
    * is not one -- round b111 hung at System Check's metal.heap (28be3d1, fixed in the next commit) */
   return cso;
}

/* Wait for the work, and say so when it does not come.
 *
 * This matters more than it looks. On 20 October a dispatch hung the GPU -- our own
 * driver said "gpu: no answer: submission 2 is the last, the core has done 1" -- and
 * every dispatch for the rest of that boot was accepted, returned, and did nothing.
 * air_run did not wait on a fence, so it printed the buffer it had filled itself as
 * though the GPU had answered: 21 of the 47 kernels of one run were vacuous that way
 * before anyone noticed (docs/air.md section 5). A driver that returned such a buffer
 * to an application would be worse off than air_run, because nobody is reading the
 * numbers.
 *
 * `required` is the difference between the two callers. After a launch_grid there is
 * work outstanding, so a driver that hands over no fence has left nobody able to tell
 * whether the GPU finished, and that is a failure. rwa_finish may be called with
 * nothing outstanding at all, and then no fence means there was nothing to wait for.
 */
static int
finish_or_say_why(struct rwa_device *device, bool required, const char *what,
                  char *why, size_t why_size)
{
   struct pipe_fence_handle *fence = NULL;
   device->pipe->flush(device->pipe, &fence, 0);
   if (!fence) {
      if (!required)
         return 0;
      say(why, why_size, "the GPU driver gave no fence for the %s, so nothing can tell "
                         "whether it finished; a dispatch nobody waited for is not a "
                         "result", what);
      return -1;
   }

   bool done = device->screen->fence_finish(device->screen, NULL, fence,
                                            RWA_FENCE_TIMEOUT_NS);
   device->screen->fence_reference(device->screen, &fence, NULL);
   if (!done) {
      say(why, why_size, "the GPU did not finish the %s within two seconds. Anything in "
                         "the buffers is what was put there, not what the shader "
                         "computed. The likeliest reason is the shader's input: a "
                         "kernel whose buffers carry counts, indices or sentinels, "
                         "given values it was never written for, loops on a condition "
                         "that never comes -- both kernels measured this way turned out "
                         "to be exactly that (docs/air.md section 5). And one timeout "
                         "wedges this GPU for the rest of the boot, so every later "
                         "dispatch in it is vacuous too", what);
      return -1;
   }
   return 0;
}

/* What the shader calls a texture slot, in the words a Metal programmer wrote it in,
 * so that a refusal about a mismatch names both sides in one vocabulary.
 */
static const char *
shader_texture_name(enum glsl_sampler_dim dim, bool is_array)
{
   switch (dim) {
   case GLSL_SAMPLER_DIM_1D:   return is_array ? "texture1d_array" : "texture1d";
   case GLSL_SAMPLER_DIM_2D:   return is_array ? "texture2d_array" : "texture2d";
   case GLSL_SAMPLER_DIM_3D:   return "texture3d";
   case GLSL_SAMPLER_DIM_CUBE: return is_array ? "texturecube_array" : "texturecube";
   case GLSL_SAMPLER_DIM_MS:   return is_array ? "texture2d_ms_array" : "texture2d_ms";
   case GLSL_SAMPLER_DIM_BUF:  return "texture_buffer";
   default:                    return "a texture of a kind with no Metal name";
   }
}

static const char *
base_type_name(nir_alu_type type)
{
   switch (type) {
   case nir_type_int:   return "int";
   case nir_type_uint:  return "uint";
   case nir_type_float: return "float";
   default:             return "a type with no Metal name";
   }
}

/* The slot's kind as MTLTextureType, which is the number rwa_texture_shape.type takes.
 *
 * One table, read by the two callers that must agree: texture_fits, which refuses a
 * bound texture whose type is not this number, and rwa_module_textures, which reports
 * this number so a caller can ask for a texture that fits. The mismatch the sweep in
 * userland/src/metal_drv_test.m measured came from a caller having no way to ask; two
 * tables pointing opposite ways would have been the next way to get it wrong.
 *
 * False when the dimension has no Metal spelling at all -- a kind no AIR module can
 * declare, which is refused by name rather than compared against.
 */
static bool
metal_texture_type(enum glsl_sampler_dim dim, bool is_array, unsigned *out)
{
   switch (dim) {
   case GLSL_SAMPLER_DIM_1D:
      *out = is_array ? RWA_TYPE_1D_ARRAY : RWA_TYPE_1D;
      return true;
   case GLSL_SAMPLER_DIM_2D:
      *out = is_array ? RWA_TYPE_2D_ARRAY : RWA_TYPE_2D;
      return true;
   case GLSL_SAMPLER_DIM_3D:
      *out = RWA_TYPE_3D;
      return true;
   case GLSL_SAMPLER_DIM_CUBE:
      *out = is_array ? RWA_TYPE_CUBE_ARRAY : RWA_TYPE_CUBE;
      return true;
   case GLSL_SAMPLER_DIM_MS:
      *out = is_array ? RWA_TYPE_2D_MULTISAMPLE_ARRAY : RWA_TYPE_2D_MULTISAMPLE;
      return true;
   case GLSL_SAMPLER_DIM_BUF:
      *out = RWA_TYPE_TEXTURE_BUFFER;
      return true;
   default:
      return false;
   }
}

/*
 * What element type the shader asks of a slot, and in whose words -- Apple's declaration
 * first, the translated instructions only where there is none.
 *
 * That order is the whole of the element check, and it is here rather than inline in it
 * because rwa_module_textures has to report the same answer the check will judge by: a
 * query that preferred the NIR would tell a caller to bind a format the check then
 * refuses. An image_store's src_type is a transport type -- "raw bits, the bound format
 * decides" -- so judging by it refuses every float or normalised image the corpus writes
 * (slot_shapes says what that cost); a txf's dest_type is a real statement and is the
 * fallback for a slot whose metadata carries no type name.
 *
 * False when neither exists, and that is the right way round: this exists to catch a
 * caller binding an integer texture where the shader reads floats, and a slot nothing
 * describes is a slot there are no grounds to refuse. `bits` may be NULL, and is 0 for
 * the NIR fallback, which carries the class and not the width.
 */
static bool
slot_element(const struct rwa_slot *s, nir_alu_type *type, const char **word,
             unsigned *bits)
{
   if (s->declared_element) {
      *type = s->declared_type;
      *word = s->declared_element;
      if (bits)
         *bits = s->declared_bits;
      return true;
   }
   if (s->type_known) {
      *type = s->type;
      *word = base_type_name(s->type);
      if (bits)
         *bits = 0;
      return true;
   }
   return false;
}

/*
 * Whether the texture the caller bound is the texture the shader declared.
 *
 * Metal checks this itself: a texture2d<float> parameter takes neither a 3D texture nor
 * an integer format, and a driver that let either through would be the lenient one. The
 * reason to check rather than trust is in docs/air.md section 5 -- with a 2D texture
 * bound where three shaders sample a 3D one, all three "passed", and only a real 4x4x4
 * texture turned their answers into evidence. A shape that is almost right is the
 * failure that reads like a result.
 */
static bool
texture_fits(const struct rwa_texture *t, const struct rwa_slot *s, const char *name,
             unsigned index, char *why, size_t why_size)
{
   if (!s->shape_known)
      return true;   /* a computed binding: nothing was declared to compare against */

   /*
    * A COMPARISON NEEDS A DEPTH TEXTURE, and this is Metal's own rule rather than a
    * caution: sample_compare is declared on depth2d and depth2d_array and on nothing
    * else, so a colour texture bound under one is a caller's mistake and Metal itself
    * catches it.
    *
    * It is checked here because the Adreno does not. The first device run of
    * tools/air/sampcheck.py's comparison cases put a shadow sample over an
    * r32g32b32a32_float texture, which is what the harness bound, and every case came
    * back with THE TEXEL -- 101 where a comparison must answer 0 or 1, and for
    * compare_func::always and compare_func::never too, which no compare function and no
    * clamped reference can explain. The chain above it was all correct and the device
    * log says so: ir3 emitted the shadow form (`samgq.s ... s#0, t#0`), air_run reported
    * `APPLIED (a shadow sample reads this slot)` for all 32, and fd6_sampler_state_create
    * writes A6XX_TEX_SAMP_1_COMPARE_FUNC whenever compare_mode is set. The texture unit
    * does the comparison in its depth path and a colour format never enters it.
    *
    * A shadow lookup that answers the texel instead of 0 or 1 is the exact shape of
    * wrongness this port refuses on principle, and the hardware will not say no, so the
    * library does.
    */
   if (s->shadow && !format_is_depth_stencil(t->res->format)) {
      say(why, why_size, "%s samples texture %u with a comparison and the texture bound "
                         "there is %s, which is a colour format: Metal declares "
                         "sample_compare on depth2d alone, and this GPU answers a "
                         "comparison of a colour texture with the texel instead of 0 or 1",
          name, index, t->format_name);
      return false;
   }

   /* Compared as MTLTextureType numbers, in the one direction metal_texture_type goes:
    * the bound texture's type is already Metal's own, so mapping the DECLARATION to
    * Metal rather than the binding to Gallium leaves one table instead of two, and that
    * table is the one rwa_module_textures reports from.
    */
   unsigned declared;
   if (!metal_texture_type(s->dim, s->is_array, &declared)) {
      say(why, why_size, "%s declares texture %u as %s, which has no MTLTextureType, so "
                         "there is no texture a caller could bind there", name, index,
          shader_texture_name(s->dim, s->is_array));
      return false;
   }
   if (declared != t->shape.type) {
      say(why, why_size, "%s declares texture %u as a %s and the texture bound there is a "
                         "%s", name, index, shader_texture_name(s->dim, s->is_array),
          texture_type_name(t->shape.type));
      return false;
   }

   /* The element type, which Metal writes into the shader's own type and the API into
    * the pixel format. Integer formats are exactly the ones a shader must read as
    * integers: the bits of a float read as a uint, or a uint fed through a format's
    * conversion, both come back as numbers. Which declaration counts, and why, is
    * slot_element's -- shared with the query so that what a caller is told to bind and
    * what it is refused for cannot be two different things.
    */
   /* (the format the shader sees: a texture view's own, rwa_texture_view; a stencil aspect's, sample_format) */
   const enum pipe_format seen = sample_format(t);
   nir_alu_type want = util_format_is_pure_uint(seen) ? nir_type_uint
                     : util_format_is_pure_sint(seen) ? nir_type_int
                                                      : nir_type_float;
   nir_alu_type have;
   const char *have_word;
   if (!slot_element(s, &have, &have_word, NULL))
      return true;
   if (want != have) {
      say(why, why_size, "%s reads texture %u as a %s<%s> and %s is %s format", name, index,
          shader_texture_name(s->dim, s->is_array), have_word, t->format_name,
          want == nir_type_float ? "a floating-point or normalised"
                                 : want == nir_type_uint ? "an unsigned integer"
                                                         : "a signed integer");
      return false;
   }
   return true;
}

/* The state for a texture slot no sampler reaches: nearest, clamped, in pixels.
 *
 * It is not a guess about what the shader wanted -- a slot gets this only when the
 * shader declared no sampler for it at all, which means every fetch from it is a Metal
 * read(), a txf that carries its own integer coordinate and ignores the sampler
 * entirely. What needs the state to exist is softpipe: set_shader_sampler() hands the
 * executor samplers[unit] for every unit the shader touches (sp_state_derived.c) and
 * the texture code dereferences it, so a NULL in a used slot is a crash and not a
 * default. These are also the values air_run binds in its compute path, so a number
 * measured here and a number measured there are comparable.
 */
static void *
default_sampler(struct rwa_device *device)
{
   if (!device->default_sampler) {
      device->default_sampler = device->pipe->create_sampler_state(device->pipe,
         &(struct pipe_sampler_state){
            .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
            .unnormalized_coords = true });
   }
   return device->default_sampler;
}

/* (the K40's) the state of an API sampler slot nothing was bound to (struct rwa_device) */
static void *
metal_default_sampler(struct rwa_device *device)
{
   if (!device->metal_default_sampler) {
      device->metal_default_sampler = device->pipe->create_sampler_state(device->pipe,
         &(struct pipe_sampler_state){
            .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
            .max_lod = 1000.0f });
   }
   return device->metal_default_sampler;
}

/*
 * Which Metal buffer indices a module declares ARGUMENT BUFFERS at, one bit each, and a
 * refusal when one is past the 32 a mask holds.
 *
 * A driver needs this for the reason it needs the vertex stream mask: Metal has one
 * buffer table per stage, an index in it is a stream, a buffer argument or a set, and
 * only the shader and the vertex descriptor together say which. Thirty-two is not a
 * narrowing in practice -- every module of both corpora carries
 * `air.max_device_buffers i32 31`, which is Metal's own limit on this device -- but a
 * set past it has to be named rather than dropped out of a mask, because an index
 * missing from this mask is an index a driver would hand over as a plain buffer.
 */
static int
argbuf_mask_of(const struct air_shader_info *info, const char *name, unsigned *mask,
               char *why, size_t why_size)
{
   *mask = 0;
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];

      if (r->argbuf_set == ~0u)
         continue;
      if (r->argbuf_set >= 32) {
         say(why, why_size, "%s declares an argument buffer at Metal buffer index %u, and "
                            "this contract reports the first 32 indices", name,
             r->argbuf_set);
         return -1;
      }
      *mask |= 1u << r->argbuf_set;
   }
   return 0;
}

/* `r->size` is air.buffer_size, which a member never carries: the frontend
 * adds a member's resource with a size of zero because the nested descriptor
 * has no such key (air_to_nir.c's allocate_argbuf_indices). Where it IS
 * carried, what the shader can read has to be there AFTER the offset: a
 * buffer bound 1164 bytes in is 1164 bytes shorter for the shader than it is
 * for the application.
 * (2026-12-10, W11 A2: out of check_bindings unchanged, for a member and a direct buffer alike)
 */
static int
buffer_size_ok(const struct air_resource *r, const struct rwa_buffer *b, size_t moffset,
               const char *name, char *why, size_t why_size)
{
   if (r->size && b->size - MIN2(b->size, moffset) < r->size) {
      say(why, why_size, "buffer %u is %zu bytes%s and %s declares it as %u",
          r->index, b->size - MIN2(b->size, moffset),
          moffset ? " after the offset it is bound at" : "", name, r->size);
      return -1;
   }
   return 0;
}

/* A direct buffer argument that IS bound (check_bindings has asked): its offset and its size.
 * (2026-12-10, W11 A2: out of check_bindings unchanged -- the part of its checks that can differ between two draws
 * of the same objects, which check_bindings_lean asks again every draw)
 */
static int
check_direct_buffer(const struct air_resource *r, const struct rwa_bindings *bindings,
                    const struct rwa_buffer_bind *table, unsigned table_count,
                    const char *name, char *why, size_t why_size)
{
   struct rwa_buffer *b = bindings->buffers[r->index];
   size_t moffset = 0;

   /* METAL'S OWN `offset:` on a buffer argument, which this contract used to
    * have nowhere to put: an application that packs several uniform blocks
    * into one allocation and moves the offset per draw is the ordinary case,
    * and the window server of this port does it 55 times a boot.
    */
   if (direct_buffer_offset(r, bindings, table, table_count, name, &moffset, why,
                            why_size) != 0)
      return -1;
   /* (the K40's, 11-17) the name formatted only for the message: this snprintf on every
    * buffer of every draw was 1.3% of Flutter's raster thread (psample, round b33);
    * buffer_offset_ok is a pure check, asked again with the name when it says no */
   if (buffer_offset_ok(b->device, r, b, moffset, name, "a buffer", why, why_size) != 0) {
      char what[96];

      snprintf(what, sizeof(what), "buffer %u of %s", r->index, name);
      (void)buffer_offset_ok(b->device, r, b, moffset, name, what, why, why_size);
      return -1;
   }
   return buffer_size_ok(r, b, moffset, name, why, why_size);
}

static unsigned
texture_limit(const struct rwa_device *device, const struct air_shader_info *info,
              const struct air_resource *r)
{
   return info->stage == MESA_SHADER_COMPUTE && r->kind == AIR_RESOURCE_TEXTURE ?
          device->compute_views : RWA_MAX_TEXTURES;
}

/*
 * Everything a stage declares has to be bound, of the right kind and big enough -- and
 * the refusals are the same sentences whether the stage is a dispatch's kernel or a
 * draw's fragment shader, so they are written once and pointed at a stage's own
 * resources and texture slots. The counterpart that actually binds is bind_stage below;
 * this one only decides whether it may.
 *
 * A stage dispatched with nothing in a slot it reads does not fail: it reads whatever
 * the slot holds and writes a plausible answer, which is the one outcome worse than an
 * error (docs/air.md section 4). The buffer sizes are checked against air.buffer_size,
 * which Apple's own metadata carries for most arguments -- a shader handed a buffer
 * shorter than it declares writes past the end of it, and on this GPU that is not a
 * fault but another shader's memory.
 */
static int
check_bindings(const struct rwa_device *device, const struct air_shader_info *info,
               const struct rwa_slot *slots,
               const struct rwa_bindings *bindings,
               const struct rwa_buffer_bind *table, unsigned table_count,
               const char *name, char *why, size_t why_size)
{
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];

      /* (the K40's) Apple's air.arg_unused: the function reads nothing through it, so
       * nothing need be bound there -- Metal reports it inactive and SceneKit binds none
       * of commonprofile_frag's three such buffers. Refusing the draw for it was this
       * library being stricter than the API.
       */
      if (r->unused && r->argbuf_set == ~0u)
         continue;

      /*
       * A MEMBER OF AN ARGUMENT BUFFER comes from the encoder's record and not from the
       * caller's arrays, and everything below this point is the same for both: the
       * member's own `index` is the Gallium slot either way, and what is checked about a
       * texture or a buffer does not depend on how the application named it.
       *
       * argbuf_member is where this feature's refusals live, the unencoded buffer among
       * them. A member resolved here is a resource of this device that exists.
       */
      struct rwa_buffer *mbuffer = NULL;
      struct rwa_texture *mtexture = NULL;
      size_t moffset = 0;
      bool member = r->argbuf_set != ~0u;

      if (member && argbuf_member(r, table, table_count, name, &mbuffer, &moffset,
                                  &mtexture, NULL, why, why_size) != 0)
         return -1;

      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER: {
         if (!member) {
            if (r->index >= bindings->buffer_count || !bindings->buffers[r->index]) {
               say(why, why_size, "%s reads buffer %u and %u buffer%s bound", name,
                   r->index, bindings->buffer_count,
                   bindings->buffer_count == 1 ? " was" : "s were");
               return -1;
            }
            /* (2026-12-10, W11 A2: its offset's checks and its size, one function, which
             * check_bindings_lean asks again on its own every draw) */
            if (check_direct_buffer(r, bindings, table, table_count, name, why, why_size) != 0)
               return -1;
            break;
         }
         if (buffer_size_ok(r, mbuffer, moffset, name, why, why_size) != 0)
            return -1;
         break;
      }

      case AIR_RESOURCE_TEXTURE:
      case AIR_RESOURCE_IMAGE: {
         /* (11-18) an image the shader writes; a read-only one (a texturecube<T, access::read>, air_to_nir.c) is
          * bound as an image and asks only for ShaderRead -- round b104's metal.cube.read was refused here */
         bool stored = r->kind == AIR_RESOURCE_IMAGE && r->write;
         unsigned limit = texture_limit(device, info, r);
         if (r->index >= limit) {
            say(why, why_size, "%s binds a texture at index %u, past the %u slots this "
                               "library fills", name, r->index, limit);
            return -1;
         }
         if (!member && (r->index >= bindings->texture_count ||
                         !bindings->textures[r->index])) {
            say(why, why_size, "%s %s texture %u and %u texture%s bound", name,
                stored ? "writes" : "reads", r->index, bindings->texture_count,
                bindings->texture_count == 1 ? " was" : "s were");
            return -1;
         }
         const struct rwa_texture *t = member ? mtexture : bindings->textures[r->index];
         /* MTLTextureUsage, honoured rather than noted: Metal refuses to bind a
          * texture to a shader that writes it unless the application asked for
          * ShaderWrite, and a texture allocated without it may not even be laid out so
          * that a store can reach it.
          */
         if (stored && !t->shader_write) {
            say(why, why_size, "%s writes texture %u and that texture was made without "
                               "MTLTextureUsageShaderWrite", name, r->index);
            return -1;
         }
         if (!stored && !t->shader_read) {
            say(why, why_size, "%s samples texture %u and that texture was made without "
                               "MTLTextureUsageShaderRead", name, r->index);
            return -1;
         }
         if (!texture_fits(t, &slots[r->index], name, r->index, why, why_size))
            return -1;
         break;
      }

      case AIR_RESOURCE_SAMPLER:
         if (r->index >= RWA_MAX_TEXTURES) {
            say(why, why_size, "%s binds a sampler at index %u, past the %u slots this "
                               "library fills", name, r->index, RWA_MAX_TEXTURES);
            return -1;
         }
         /* A `constexpr sampler` the shader declares is nothing for the caller to bind
          * -- rwa_compute_info does not count it -- so this library builds it, below.
          */
         if (r->inline_sampler)
            break;
         /* A member's sampler was resolved above, and there is nothing further to check
          * about a sampler state: it is a created object of this device or the encoding
          * was refused.
          */
         /* (the K40's) and one the API did not bind is no refusal either: the slot reads as
          * Metal's default sampler (struct rwa_device, metal_default_sampler), as a GPU's
          * slot reads whatever it holds -- Core Image binds none for ciKernelMain's.
          */
         break;

      case AIR_RESOURCE_THREADGROUP_BUFFER:
         break;   /* a dispatch refuses one before it reaches here; no draw stage has it */
      }
   }
   return 0;
}

/*
 * (2026-12-10, W11 A2) HAKIOS_METAL_DRAW_LEAN=1: check_bindings, skipped when the stage's resources resolve to the same
 * objects as at its last pass (rwa_device.lean_check).
 *
 * The key is three words a resource, NULL where nothing is bound: a member of an argument buffer -- its set's buffer and
 * offset (what the member resolves to is the encoder's record there, which only an encoding or a destroy changes, and
 * each of those adds one to lean_gen); a direct buffer -- the buffer at its index and the buffer table's at the same
 * index (direct_buffer_offset compares the two); a texture -- the texture. Everything check_bindings asks of an object
 * is fixed for its life (a buffer's size, a texture's shape, usage and resource), so the same objects pass the same
 * checks -- but for a direct buffer's OFFSET, which a draw may move (Flutter moves it every draw), and which is
 * checked again each time by the very function check_bindings uses (check_direct_buffer). Resources in the same order,
 * so the first refusal is the one check_bindings would give. false: too many resources to keep a key for.
 */
static bool
lean_check_key(const struct air_shader_info *info, const struct rwa_bindings *bindings,
               const struct rwa_buffer_bind *table, unsigned table_count, const void **key)
{
   if (info->num_resources > 32)
      return false;
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      const void **k = &key[3 * i];

      k[0] = k[1] = k[2] = NULL;
      if (r->unused && r->argbuf_set == ~0u)
         continue;   /* (check_bindings skips it) */
      if (r->argbuf_set != ~0u) {
         if (table && r->argbuf_set < table_count) {
            k[0] = table[r->argbuf_set].buffer;
            k[1] = (const void *)(uintptr_t)table[r->argbuf_set].offset;
         }
         k[2] = (const void *)(uintptr_t)1;   /* (a member's key is never a direct binding's) */
         continue;
      }
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER:
         k[0] = r->index < bindings->buffer_count ? bindings->buffers[r->index] : NULL;
         k[1] = table && r->index < table_count ? table[r->index].buffer : NULL;
         break;
      case AIR_RESOURCE_TEXTURE:
      case AIR_RESOURCE_IMAGE:
         k[0] = r->index < bindings->texture_count ? bindings->textures[r->index] : NULL;
         break;
      default:
         break;   /* (a sampler or threadgroup memory: nothing bound is checked) */
      }
   }
   return true;
}

static int
check_bindings_lean(struct rwa_device *device, unsigned k, const struct air_shader_info *info,
                    const struct rwa_slot *slots, const struct rwa_bindings *bindings,
                    const struct rwa_buffer_bind *table, unsigned table_count,
                    const char *name, char *why, size_t why_size)
{
   struct rwa_lean_check *c = &device->lean_check[k];
   const void *key[ARRAY_SIZE(c->key)];
   const bool keyed = lean_check_key(info, bindings, table, table_count, key);
   const unsigned n = 3 * info->num_resources;

   if (keyed && c->gen == device->lean_gen && c->info == info && c->n == n &&
       memcmp(c->key, key, n * sizeof(key[0])) == 0) {
      for (unsigned i = 0; i < info->num_resources; i++) {
         const struct air_resource *r = &info->resources[i];

         if (r->argbuf_set != ~0u || r->unused ||
             (r->kind != AIR_RESOURCE_CONSTANT_BUFFER && r->kind != AIR_RESOURCE_DEVICE_BUFFER))
            continue;
         if (check_direct_buffer(r, bindings, table, table_count, name, why, why_size) != 0)
            return -1;
      }
      device->bind_counts[RWA_BC_LEAN_CHECKS]++;
      return 0;
   }
   c->gen = 0;
   if (check_bindings(device, info, slots, bindings, table, table_count, name, why, why_size) != 0)
      return -1;
   if (keyed) {
      c->info = info;
      c->n = n;
      memcpy(c->key, key, n * sizeof(key[0]));
      c->gen = device->lean_gen;
   }
   return 0;
}

/* What bind_stage bound, so unbind_stage can take it all back once the fence is in. The
 * buffers are not here on purpose: they are left bound and rebound by the next draw or
 * dispatch, because Gallium holds a reference on a bound resource -- it is the sampler
 * states and views, which it does not, that must not outlive the caller's next
 * rwa_sampler_destroy or rwa_texture_destroy.
 */
struct rwa_bound {
   unsigned num_ssbo, num_views, num_images, num_samplers;
};

/*
 * Bind one stage's resources, each as the kind its own instructions ask for, and record
 * what was bound. This is air_run's compute binding with the shader stage lifted out of
 * it, so the dispatch and a draw's fragment stage share it rather than keep two copies
 * that drift: a Metal [[buffer(n)]]/[[texture(n)]]/[[sampler(n)]] index means the same
 * thing in a kernel and in a fragment shader, and only the pipe_shader_type differs.
 *
 * `own_sampler` is the pipeline's cache of the samplers the shader declares for itself,
 * built once and kept; the caller passes the array that belongs to this stage.
 * `compare_sampler` is slot_shapes' answer for the same stage: which sampler slots a
 * shadow texture instruction reads, which is what decides, per slot, which of a
 * sampler's two state objects is bound.
 * (2026-12-09, W10 P2b) `ubo_end`: how far the stage reads each constant buffer slot (ubo_read_ends; 0 not known),
 * which bounds a copy with HAKIOS_METAL_UBO_RANGE=1.
 */
static int
bind_stage(struct rwa_device *device, enum pipe_shader_type stage,
           const struct air_shader_info *info, const struct air_ssbo_bytes *layout, void **own_sampler,
           const bool *compare_sampler, const unsigned *ubo_end,
           const struct rwa_bindings *bindings, const struct rwa_buffer_bind *table,
           unsigned table_count, const char *name, struct rwa_bound *bound, bool keep, char *why,
           size_t why_size)
{
   struct pipe_context *pipe = device->pipe;
   /* (the K40's, 11-16) a keep_bound draw's fragment or vertex stage: its views and samplers stay bound and are bound
    * only where they differ (rwa_device.kept); any other binding of those stages forgets what was kept first */
   int k = stage == PIPE_SHADER_FRAGMENT ? 0 : stage == PIPE_SHADER_VERTEX ? 1 : -1;
   /* (2026-12-23) HAKIOS_METAL_DRAW_PHASES=1: a draw's stage timed in two, its walk of the resources (the constant
    * buffers set inside it) and the binds after it (RWA_DP_STAGE_WALK, _BIND; rwa_render_draw times the rest) */
   const bool phases = k >= 0 && device->draw_phases;
   uint64_t mark = phases ? os_time_get_nano() : 0;

   if (k >= 0 && !keep)
      kept_drop_stage(device, (unsigned)k);

   /* Each buffer bound as whatever the shader declared the index to be. Metal has one
    * [[buffer(n)]] index space and Gallium has two, so a `constant` parameter is a UBO
    * at n and a `device` one is an SSBO at n, and binding a constant buffer as an SSBO
    * would leave the shader reading an unbound slot.
    */
   struct pipe_shader_buffer sb[PIPE_MAX_SHADER_BUFFERS] = { 0 };
   unsigned num_ssbo = 0, writable = 0;
   const uint32_t byte_slots = layout->byte_mask | layout->half_mask;
   uint32_t *words = device->ssbo_words[k >= 0 ? k : 2];
   if (byte_slots)
      memset(words, 0, sizeof(device->ssbo_words[0]));

   /* and each texture as the kind of view its own instructions ask for. A read-only
    * texture stays a texture: Metal's read() on one becomes a txf, a texture fetch, so
    * it needs a sampler view even inside a compute shader, while a written one wants
    * an image view (air_to_nir.c, air_run.c's texture_shapes). BlitKernel_Unorm has
    * one of each, and binding only the image left its fetch reading nothing.
    */
   struct pipe_sampler_view *views[RWA_COMPUTE_VIEWS] = { 0 };
   struct pipe_image_view images[RWA_MAX_TEXTURES] = { 0 };
   void *samplers[RWA_MAX_TEXTURES] = { 0 };
   unsigned num_views = 0, num_images = 0, num_samplers = 0;

   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      struct rwa_buffer *b = NULL;
      struct rwa_texture *t = NULL;
      struct rwa_sampler *sm = NULL;
      size_t boffset = 0;

      /* (the K40's) an argument nothing reads (air.arg_unused) is bound by nobody, and
       * Metal does not want it bound: check_bindings skips it too
       */
      if (r->unused && r->argbuf_set == ~0u)
         continue;

      /* A member of an argument buffer comes from the encoder's record; everything
       * below binds it exactly as a direct argument, at the index the frontend gave it.
       * check_bindings has already resolved every member once and refused what could
       * not be -- this cannot fail where that succeeded, and it is asked again rather
       * than carried between the two because a lookup is cheaper than a table that
       * could disagree with itself.
       */
      if (r->argbuf_set != ~0u) {
         if (argbuf_member(r, table, table_count, name, &b, &boffset, &t, &sm, why,
                           why_size) != 0)
            return -1;
      } else {
         switch (r->kind) {
         case AIR_RESOURCE_DEVICE_BUFFER:
         case AIR_RESOURCE_CONSTANT_BUFFER:
            b = bindings->buffers[r->index];
            /* and Metal's own offset on it, which check_bindings has already judged */
            if (direct_buffer_offset(r, bindings, table, table_count, name, &boffset, why,
                                     why_size) != 0)
               return -1;
            break;
         case AIR_RESOURCE_TEXTURE:
         case AIR_RESOURCE_IMAGE:
            t = bindings->textures[r->index];
            break;
         case AIR_RESOURCE_SAMPLER:
            /* (the K40's) a slot past those bound, or one left empty: none, Metal's default below */
            if (!r->inline_sampler && r->index < bindings->sampler_count)
               sm = bindings->samplers[r->index];
            break;
         default:
            break;
         }
      }

      switch (r->kind) {
      case AIR_RESOURCE_DEVICE_BUFFER:
         if (r->index >= ARRAY_SIZE(sb)) {
            say(why, why_size, "%s binds a buffer at index %u, past the %u Gallium has "
                               "slots for", name, r->index, (unsigned)ARRAY_SIZE(sb));
            return -1;
         }
         sb[r->index].buffer = b->res;
         if (byte_slots & (1u << r->index)) {
            /* Round only the descriptor. The constant block retains the
             * true start and end of this binding, including an empty one. */
            size_t end = (b->size + 3) & ~(size_t)3;
            if (end > b->res->width0 || boffset > b->size) {
               say(why, why_size, "%s buffer %u lacks space for the last device dword", name, r->index);
               return -1;
            }
            sb[r->index].buffer_offset = (unsigned)boffset & ~3u;
            sb[r->index].buffer_size = end - sb[r->index].buffer_offset;
            air_set_ssbo_bytes(words, r->index, boffset, b->size - boffset);
         } else {
            sb[r->index].buffer_offset = (unsigned)boffset;
            sb[r->index].buffer_size = b->size - MIN2(b->size, boffset);
         }
         num_ssbo = MAX2(num_ssbo, r->index + 1);
         if (r->write)
            writable |= 1u << r->index;
         break;

      case AIR_RESOURCE_CONSTANT_BUFFER: {
         if (r->index >= PIPE_MAX_CONSTANT_BUFFERS) {
            say(why, why_size, "%s binds a constant buffer at index %u, past the %u "
                               "Gallium has slots for", name, r->index,
                (unsigned)PIPE_MAX_CONSTANT_BUFFERS);
            return -1;
         }
         size_t left = b->size - MIN2(b->size, boffset);
         /*
          * AN OFFSET THIS GPU CANNOT FETCH FROM, served rather than refused.
          *
          * Metal allows any multiple of 4 and this screen wants more -- 64 on a6xx, 16
          * on softpipe -- and a Gallium driver programs the register with the offset it
          * is given, so passing an unaligned one would read the wrong block of the
          * right buffer. The answer is Gallium's own: a `user_buffer` is a pointer the
          * DRIVER uploads itself, and both back ends do (freedreno's upload_user_buffer
          * through u_upload_data at an alignment of 64, softpipe by wrapping the
          * pointer). The buffer is mapped for its whole life here, so the pointer is
          * simply the mapping plus the offset.
          *
          * What is uploaded is `air.buffer_size` where Apple's metadata carries one,
          * which is all the shader is able to read; the rest of the buffer otherwise.
          * A 48-byte uniform block 1164 bytes into a megabyte of uniforms costs 48
          * bytes a draw, which is what the window server of this port asks for.
          */
         struct pipe_constant_buffer cb = {
            .buffer_offset = (unsigned)boffset,
            .buffer_size = (unsigned)left,
         };
         if (boffset % device->ubo_offset_align == 0) {
            cb.buffer = b->res;
         } else {
            bool rest = !(r->size && r->size <= left);
            size_t want = rest ? left : r->size;

            /* (2026-12-09, W10 P2b) HAKIOS_METAL_UBO_RANGE=1: no further than the stage reads, in whole vec4s,
             * where its loads say how far that is -- a 48-byte block of a megabyte copies 48, not the megabyte */
            if (device->ubo_range && ubo_end && ubo_end[r->index]) {
               size_t reads = ALIGN_POT((size_t)ubo_end[r->index], 16);

               if (reads < want) {
                  device->bind_counts[RWA_BC_COPY_TRIMMED_BYTES] += want - reads;
                  want = reads;
               }
            }
            cb.user_buffer = (const char *)b->map + boffset;
            cb.buffer_offset = 0;
            cb.buffer_size = (unsigned)want;
            /* (2026-12-09, W10 P0.3) a copy for its offset, and whether it took the rest of the buffer */
            device->bind_counts[RWA_BC_COPY_OFFSET]++;
            device->bind_counts[RWA_BC_COPY_OFFSET_BYTES] += want;
            if (rest) {
               device->bind_counts[RWA_BC_COPY_REST]++;
               device->bind_counts[RWA_BC_COPY_REST_BYTES] += want;
            }
         }
         /* (2026-12-09, W10 P0.3) a draw's stage: whether its slot holds this already (rwa_device.held) */
         device->bind_counts[RWA_BC_CB]++;
         if (k >= 0) {
            struct rwa_held_cb *h = &device->held[k].cb[r->index];

            if (cb.buffer && h->res == cb.buffer && h->offset == cb.buffer_offset && h->size == cb.buffer_size) {
               device->bind_counts[RWA_BC_CB_SAME]++;
               /* (2026-12-09, W10 P2c) metal_bind_filter=1: the slot holds exactly this -- the same resource at the
                * same offset and size; an offset-only change is not the same. Only a resource, never a copy (its
                * bytes are taken now). The GPU reads the buffer when the batch runs either way, so nothing about
                * what it reads changes; and a new batch tracks every binding again by itself. */
               if (device->bind_filter) {
                  device->bind_counts[RWA_BC_CB_SKIPPED]++;
                  break;
               }
            }
            h->res = cb.buffer;     /* (NULL for a copy: never the same) */
            h->offset = cb.buffer_offset;
            h->size = cb.buffer_size;
         }
         pipe->set_constant_buffer(pipe, stage, r->index, false, &cb);
         break;
      }

      case AIR_RESOURCE_TEXTURE:
         /* The view is made once and kept with the texture: a device has one context,
          * so a view of this texture is a view for every pipeline that will sample it.
          */
         if (!t->view) {
            struct pipe_sampler_view tmpl = { 0 };
            /* (12-18: a stencil aspect is sampled in its own format, sample_format) */
            u_sampler_view_default_template(&tmpl, t->res, sample_format(t));
            /* (the K40's) a view's own levels, slices and type (rwa_texture_subview);
             * a 3D texture's depth is not slices and stays the default's */
            tmpl.target = t->view_target;
            tmpl.u.tex.first_level = t->base_level;
            tmpl.u.tex.last_level = t->base_level + t->levels - 1;
            if (t->res->target != PIPE_TEXTURE_3D) {
               tmpl.u.tex.first_layer = t->base_layer;
               tmpl.u.tex.last_layer = t->base_layer + t->layers - 1;
            }
            /* (the K40's) Metal's swizzle chooses among the channels the view gives */
            if (t->swizzled) {
               const unsigned given[4] = { tmpl.swizzle_r, tmpl.swizzle_g, tmpl.swizzle_b,
                                           tmpl.swizzle_a };
               unsigned chosen[4];
               for (unsigned c = 0; c < 4; c++)
                  chosen[c] = t->swizzle[c] == 0 ? PIPE_SWIZZLE_0 :
                              t->swizzle[c] == 1 ? PIPE_SWIZZLE_1 : given[t->swizzle[c] - 2];
               tmpl.swizzle_r = chosen[0];   /* (bit fields: no pointers to them) */
               tmpl.swizzle_g = chosen[1];
               tmpl.swizzle_b = chosen[2];
               tmpl.swizzle_a = chosen[3];
            }
            t->view = pipe->create_sampler_view(pipe, t->res, &tmpl);
            if (!t->view) {
               say(why, why_size, "%s would not make a sampler view of the %s bound at "
                                  "texture %u", rwa_device_name(device), t->format_name,
                   r->index);
               return -1;
            }
         }
         views[r->index] = t->view;
         num_views = MAX2(num_views, r->index + 1);
         break;

      case AIR_RESOURCE_IMAGE:
         images[r->index] = (struct pipe_image_view){
            .resource = t->res,
            .format = t->view_format,
            /* what the shader does with it, from the metadata rather than assumed: a
             * read-write image told it is write-only reads zeros on some drivers.
             */
            .access = (r->read ? PIPE_IMAGE_ACCESS_READ : 0) |
                      (r->write ? PIPE_IMAGE_ACCESS_WRITE : 0),
            /* (the K40's) and COHERENT, whose only effect in freedreno is that a UBWC texture bound as an image
             * is made uncompressed first (a6xx/fd6_image.cc, fd6_set_shader_images): a texture made without
             * ShaderWrite (a render target, UBWC) read here as an image would otherwise read what mps.probe's
             * kernels read from a compressed one -- zeros (texture_of_shape, 11-16) */
            .shader_access = (r->read ? PIPE_IMAGE_ACCESS_READ : 0) |
                             (r->write ? PIPE_IMAGE_ACCESS_WRITE : 0) | PIPE_IMAGE_ACCESS_COHERENT,
            /* (the K40's) a view's level 0 and slices are the resource's base_level and
             * base_layer on (rwa_texture_subview); a 3D level's planes are all of it */
            .u.tex.level = t->base_level,
            .u.tex.first_layer = t->shape.type == RWA_TYPE_3D ? 0 : t->base_layer,
            .u.tex.last_layer = t->shape.type == RWA_TYPE_3D
                                   ? u_minify(t->res->depth0, t->base_level) - 1
                                   : t->base_layer + t->layers - 1,
         };
         num_images = MAX2(num_images, r->index + 1);
         break;

      case AIR_RESOURCE_SAMPLER:
         if (r->inline_sampler) {
            /* The shader's own word, built once and kept with the pipeline. It goes
             * through Metal's vocabulary on the way (sampler_state_from_air), which is
             * what makes this sampler and one a driver creates from
             * MTLSamplerDescriptor the same object -- the argument of docs/air.md 3.3
             * and of air_metal.h.
             */
            bool compares = compare_sampler && compare_sampler[r->index];
            if (!own_sampler[r->index]) {
               struct rwa_sampler_state as_metal;
               struct pipe_sampler_state st;
               if (!sampler_state_from_air(&r->sampler, r->index, &as_metal, why, why_size) ||
                   !sampler_state_from_metal(&as_metal, &st, why, why_size))
                  return -1;
               own_sampler_extras(&r->sampler, &st);   /* (2026-12-22) border colour, LOD bias */
               /* One state object and not two, unlike an API sampler: this word
                * belongs to this shader, so whether a shadow instruction reads it is
                * already known and the other object would never be bound.
                */
               if (compares) {
                  /* `none` is the one value of the word that has no
                   * MTLCompareFunction, and it reached as_metal as Never --
                   * MTLSamplerDescriptor's default, which is right for the plain
                   * sample that is all either can do. A comparison is where they part
                   * company: AGX keeps its NONE and its NEVER apart, and what it does
                   * differently is not readable from here, so a shadow instruction
                   * through such a sampler is refused rather than compared with a
                   * function Apple spells differently (sampler_state_from_air).
                   */
                  if (r->sampler.compare_func == 0) {
                     say(why, why_size, "%s samples sampler %u with a comparison and its "
                                        "own word says compare_func::none, which is not "
                                        "one of MTLCompareFunction's eight: a sampler "
                                        "that was not made to compare", name, r->index);
                     return -1;
                  }
                  st.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
               }
               own_sampler[r->index] = pipe->create_sampler_state(pipe, &st);
               if (!own_sampler[r->index]) {
                  say(why, why_size, "%s would not make the sampler %s declares at index %u",
                      rwa_device_name(device), name, r->index);
                  return -1;
               }
            }
            samplers[r->index] = own_sampler[r->index];
         } else {
            /* Metal's sampler, and the instruction's choice of which of its two state
             * objects: struct rwa_sampler. (The K40's) none bound: Metal's default.
             */
            if (!sm) {
               samplers[r->index] = metal_default_sampler(device);
               if (!samplers[r->index]) {
                  say(why, why_size, "%s would not make a sampler at all", rwa_device_name(device));
                  return -1;
               }
            } else {
               samplers[r->index] = (compare_sampler && compare_sampler[r->index])
                                       ? sm->cso_compare : sm->cso;
            }
         }
         num_samplers = MAX2(num_samplers, r->index + 1);
         break;

      case AIR_RESOURCE_THREADGROUP_BUFFER:
         break;
      }
   }

   /* Softpipe dereferences the sampler state for each view it uses.
    * On FD650 a txf uses sampler zero, even for a view above slot 15.
    * Keep the existing sampler limit and fill zero for a sparse high view. */
   for (unsigned i = 0; i < MIN2(num_views, ARRAY_SIZE(samplers)); i++) {
      bool high_fetch = i == 0 && num_views > ARRAY_SIZE(samplers);
      if ((!views[i] && !high_fetch) || samplers[i])
         continue;
      samplers[i] = default_sampler(device);
      if (!samplers[i]) {
         say(why, why_size, "%s would not make a sampler at all", rwa_device_name(device));
         return -1;
      }
      num_samplers = MAX2(num_samplers, i + 1);
   }
   if (phases)
      phase_mark(device, RWA_DP_STAGE_WALK, &mark);

   if (byte_slots) {
      /* The descriptor can be unchanged when only the low bits moved.
       * Always bind the 144 bytes of driver constants, never a copy of
       * the application's device buffer. */
      struct pipe_constant_buffer cb = {
         .user_buffer = words, .buffer_size = sizeof(device->ssbo_words[0]),
      };
      pipe->set_constant_buffer(pipe, stage, layout->ubo, false, &cb);
      device->bind_counts[RWA_BC_COPY_OTHER]++;
      device->bind_counts[RWA_BC_COPY_OTHER_BYTES] += cb.buffer_size;
      if (k >= 0)
         device->held[k].cb[layout->ubo].res = NULL;
   }
   if (num_ssbo) {
      /* (2026-12-09, W10 P0.3) a draw's stage: whether the context holds these shader buffers already, the same
       * resources at the same offsets and sizes, written the same (rwa_device.held) */
      bool same = false;

      if (k >= 0) {
         same = device->held[k].sb_known && device->held[k].num_ssbo == num_ssbo &&
                device->held[k].sb_writable == writable;
         for (unsigned i = 0; same && i < num_ssbo; i++)
            same = device->held[k].sb[i].buffer == sb[i].buffer &&
                   device->held[k].sb[i].buffer_offset == sb[i].buffer_offset &&
                   device->held[k].sb[i].buffer_size == sb[i].buffer_size;
         device->bind_counts[RWA_BC_SB]++;
         if (same)
            device->bind_counts[RWA_BC_SB_SAME]++;
         memcpy(device->held[k].sb, sb, num_ssbo * sizeof(sb[0]));
         device->held[k].num_ssbo = num_ssbo;
         device->held[k].sb_writable = writable;
         device->held[k].sb_known = true;
      }
      /* (2026-12-09, W10 P2c) metal_bind_filter=1: not bound again when the same. A write by an earlier draw of this
       * batch is ordered by the GPU's own order in the batch; a write by another batch (a blit, a dispatch) flushes
       * the batch that reads it first (fd_batch_resource_write, fd_batch_flush), and the next draw starts a new batch,
       * which tracks every binding again (fd_context_batch: fd_context_all_dirty) */
      if (same && device->bind_filter)
         device->bind_counts[RWA_BC_SB_SKIPPED]++;
      else
         pipe->set_shader_buffers(pipe, stage, 0, num_ssbo, sb, writable);
   }
   /* (2026-12-10, W11 A2) HAKIOS_METAL_DRAW_LEAN=1: a keep_bound draw's images stay bound like its views and are bound
    * only where they differ -- none more and none fewer than this draw's, as for the views below. freedreno marks the
    * stage's images dirty at every bind and rebuilds its descriptor set for them (fd6_set_shader_images), and they were
    * bound before each draw and unbound after it. The context holds a reference on each one's resource, so no new
    * resource can be at a kept one's address; rwa_texture_destroy lets them go with the texture (kept_holds_image). */
   const bool keep_images = k >= 0 && keep && device->draw_lean;

   if (keep_images) {
      struct rwa_device *d = device;
      unsigned had_images = d->kept[k].num_images;

      if (num_images || had_images)
         d->bind_counts[RWA_BC_LEAN_IMAGES]++;
      if (num_images != had_images || memcmp(images, d->kept[k].images, num_images * sizeof(images[0])) != 0) {
         pipe->set_shader_images(pipe, stage, 0, num_images, had_images > num_images ? had_images - num_images : 0,
                                 images);
         memcpy(d->kept[k].images, images, sizeof(d->kept[k].images));
         d->kept[k].num_images = num_images;
      } else if (num_images) {
         d->bind_counts[RWA_BC_LEAN_IMAGES_SAME]++;
      }
   } else if (num_images) {
      pipe->set_shader_images(pipe, stage, 0, num_images, 0, images);
   }
   if (k >= 0 && keep) {
      struct rwa_device *d = device;
      unsigned had_views = d->kept[k].num_views, had_samplers = d->kept[k].num_samplers;
      unsigned ns = MAX2(num_samplers, had_samplers);

      /* the same views at the same slots, none more and none fewer: nothing to bind; else these, and the slots the
       * last draw had beyond them let go */
      if (num_views || had_views)
         d->bind_counts[RWA_BC_VIEWS]++;   /* (2026-12-09, W10 P0.3: and below, the same as kept) */
      if (num_views != had_views || memcmp(views, d->kept[k].views, num_views * sizeof(views[0])) != 0) {
         pipe->set_sampler_views(pipe, stage, 0, num_views, had_views > num_views ? had_views - num_views : 0, false,
                                 views);
         memcpy(d->kept[k].views, views, sizeof(d->kept[k].views));
         d->kept[k].num_views = num_views;
      } else if (num_views) {
         d->bind_counts[RWA_BC_VIEWS_SAME]++;
      }
      /* (samplers[] is zero past num_samplers, so binding ns of them clears what the last draw had beyond) */
      if (num_samplers || had_samplers)
         d->bind_counts[RWA_BC_SAMPLERS]++;
      if (num_samplers != had_samplers || memcmp(samplers, d->kept[k].samplers, ns * sizeof(samplers[0])) != 0) {
         pipe->bind_sampler_states(pipe, stage, 0, ns, samplers);
         memcpy(d->kept[k].samplers, samplers, sizeof(d->kept[k].samplers));
         d->kept[k].num_samplers = num_samplers;
      } else if (num_samplers) {
         d->bind_counts[RWA_BC_SAMPLERS_SAME]++;
      }
      bound->num_views = bound->num_samplers = 0;   /* (left bound: nothing for unbind_stage to take back) */
   } else {
      if (num_views)
         pipe->set_sampler_views(pipe, stage, 0, num_views, 0, false, views);
      if (num_samplers)
         pipe->bind_sampler_states(pipe, stage, 0, num_samplers, samplers);
      bound->num_views = num_views;
      bound->num_samplers = num_samplers;
   }

   if (device->software && stage == PIPE_SHADER_FRAGMENT)
      memcpy(device->sw_frag_samplers, samplers, sizeof(device->sw_frag_samplers));   /* (12-09: rwa_render_draw) */

   bound->num_ssbo = num_ssbo;
   bound->num_images = keep_images ? 0 : num_images;   /* (W11 A2: kept images are left bound, as kept views) */
   if (phases)
      phase_mark(device, RWA_DP_STAGE_BIND, &mark);
   return 0;
}

/* Take back the views, images and samplers once the fence is in, which is why it can be
 * done at all: the caller's next call may be rwa_texture_destroy or rwa_sampler_destroy,
 * and a Gallium context that still holds a sampler state is holding a pointer the next
 * delete_sampler_state frees -- softpipe's is a plain FREE (sp_state_sampler.c). The
 * buffers are left bound (see struct rwa_bound).
 */
static void
unbind_stage(struct rwa_device *device, enum pipe_shader_type stage,
             const struct rwa_bound *bound)
{
   struct pipe_context *pipe = device->pipe;
   if (bound->num_views)
      pipe->set_sampler_views(pipe, stage, 0, 0, bound->num_views, false, NULL);
   if (bound->num_images)
      pipe->set_shader_images(pipe, stage, 0, 0, bound->num_images, NULL);
   if (bound->num_samplers) {
      void *none[RWA_MAX_TEXTURES] = { 0 };
      pipe->bind_sampler_states(pipe, stage, 0, bound->num_samplers, none);
   }
}

int
rwa_dispatch(struct rwa_compute *compute, const struct rwa_bindings *bindings,
             const unsigned groups[3], const unsigned group_size[3],
             char *why, size_t why_size)
{
   /* No argument buffers, which is what every caller written before they existed means.
    * A kernel that declares one is refused by argbuf_member, naming the Metal buffer
    * index it wanted a set at and that nothing was given.
    */
   return rwa_dispatch_buffers(compute, bindings, NULL, 0, groups, group_size, why,
                               why_size);
}

static int dispatch_from(struct rwa_compute *compute, const struct rwa_bindings *bindings,
                         const struct rwa_buffer_bind *table, unsigned table_count,
                         const unsigned groups[3], const unsigned group_size[3], const unsigned base[3],
                         const unsigned grid_threads[3], const unsigned full_size[3],
                         char *why, size_t why_size);

int
rwa_dispatch_buffers(struct rwa_compute *compute, const struct rwa_bindings *bindings,
                     const struct rwa_buffer_bind *table, unsigned table_count,
                     const unsigned groups[3], const unsigned group_size[3],
                     char *why, size_t why_size)
{
   return dispatch_from(compute, bindings, table, table_count, groups, group_size, NULL, NULL, NULL, why,
                        why_size);
}

/* (the K40's, 11-17) air_metal.h. A kernel that reads the grid's shape in threadgroups can be run as pieces when its
 * shape comes from kernel inputs (grid_inputs) and the pieces are dispatched with the whole grid (rwa_dispatch_grid). */
int
rwa_compute_grid_split_ok(const struct rwa_compute *compute)
{
   return compute && !compute->device->software && (!compute->info.reads_group_grid || compute->grid_inputs);
}

/* (the K40's, 11-17) air_metal.h */
int
rwa_dispatch_grid(struct rwa_compute *compute, const struct rwa_bindings *bindings,
                  const struct rwa_buffer_bind *table, unsigned table_count,
                  const unsigned groups[3], const unsigned group_size[3], const unsigned base[3],
                  const unsigned grid_threads[3], const unsigned full_size[3], char *why, size_t why_size)
{
   bool piece = base && (base[0] | base[1] | base[2]);
   if ((piece || grid_threads) && !rwa_compute_grid_split_ok(compute)) {
      say(why, why_size, "%s cannot be run as pieces of its grid: %s",
          compute->info.entry_point ? compute->info.entry_point : "the kernel",
          compute->device->software ? "this library's software rasterizer keeps no grid base"
                                    : "it reads threadgroup_position_in_grid, threadgroups_per_grid or "
                                      "threads_per_grid, which a piece would get wrong");
      return -1;
   }
   for (unsigned i = 0; full_size && i < 3; i++) {
      if (full_size[i] == 0 || (base && base[i] % full_size[i] != 0)) {
         say(why, why_size, "a piece of a grid starting at thread %u of a dimension whose threadgroups are %u "
                            "wide", base ? base[i] : 0, full_size[i]);
         return -1;
      }
   }
   return dispatch_from(compute, bindings, table, table_count, groups, group_size, base, grid_threads, full_size,
                        why, why_size);
}

/* (the K40's, 11-17) air_metal.h */
int
rwa_dispatch_base(struct rwa_compute *compute, const struct rwa_bindings *bindings,
                  const struct rwa_buffer_bind *table, unsigned table_count,
                  const unsigned groups[3], const unsigned group_size[3], const unsigned base[3],
                  char *why, size_t why_size)
{
   /* (11-17) a piece without the whole grid's shape: right only for a kernel that does not read it */
   if (base && (base[0] | base[1] | base[2]) &&
       (!rwa_compute_grid_split_ok(compute) || compute->info.reads_group_grid)) {
      say(why, why_size, "%s cannot be run as pieces of its grid: %s",
          compute->info.entry_point ? compute->info.entry_point : "the kernel",
          compute->device->software ? "this library's software rasterizer keeps no grid base"
                                    : "it reads threadgroup_position_in_grid, threadgroups_per_grid or "
                                      "threads_per_grid, which a piece would get wrong (rwa_dispatch_grid)");
      return -1;
   }
   return dispatch_from(compute, bindings, table, table_count, groups, group_size, base, NULL, NULL, why,
                        why_size);
}

/* (the K40's, 11-17) grid_threads and full_size: the whole grid's threads and threadgroup size when this launch is
 * a piece of it (rwa_dispatch_grid), NULL for a launch of the whole grid (then its own groups x group size) */
static int
dispatch_from(struct rwa_compute *compute, const struct rwa_bindings *bindings,
              const struct rwa_buffer_bind *table, unsigned table_count,
              const unsigned groups[3], const unsigned group_size[3], const unsigned base[3],
              const unsigned grid_threads[3], const unsigned full_size[3],
              char *why, size_t why_size)
{
   struct rwa_device *device = compute->device;
   struct pipe_context *pipe = device->pipe;
   const char *name = compute->info.entry_point ? compute->info.entry_point : "the shader";

   /* A caller with nothing to bind may say so with NULL rather than with a zeroed
    * struct. A shader that declares anything is then refused by the counts below,
    * which is the same answer in the same words.
    */
   static const struct rwa_bindings nothing = { 0 };
   if (!bindings)
      bindings = &nothing;

   for (unsigned i = 0; i < 3; i++) {
      if (groups[i] == 0 || group_size[i] == 0) {
         /* Zero threads is the trap air_run walked into from the other side: a grid
          * that runs nothing leaves every buffer exactly as it was, which reads like a
          * kernel that computed nothing rather than like a dispatch that never ran.
          */
         say(why, why_size, "a grid of %ux%ux%u threadgroups of %ux%ux%u threads has no "
                            "threads in it, so it would leave every buffer as it is",
             groups[0], groups[1], groups[2],
             group_size[0], group_size[1], group_size[2]);
         return -1;
      }
   }

   unsigned threads = group_size[0] * group_size[1] * group_size[2];
   if (compute->caps.max_threads_per_group &&
       threads > compute->caps.max_threads_per_group) {
      say(why, why_size, "%ux%ux%u is %u threads in one threadgroup and this GPU takes "
                         "at most %u", group_size[0], group_size[1], group_size[2],
          threads, compute->caps.max_threads_per_group);
      return -1;
   }

   /* (the K40's) the threadgroup buffer is sized by the dispatch now: rwa_compute_set_threadgroup_bytes, which a
    * driver calls from -setThreadgroupMemoryLength:atIndex:. Without a size it is still refused, by name. */
   /* (11-18) every buffer the kernel declares, by index, after its own static threadgroup memory
    * (air_place_threadgroup_buffers) -- no longer one buffer at offset 0, nor a kernel with both refused */
   unsigned tg_total = ALIGN_POT(compute->nir->info.shared_size, 16);
   for (unsigned i = 0; i < AIR_TG_BUFFERS; i++) {
      if ((compute->dynamic_mask & (1u << i)) && compute->dynamic_bytes[i] == 0) {
         say(why, why_size, "%s takes a threadgroup buffer at index %u whose size only the dispatch can "
                            "give (Metal's -setThreadgroupMemoryLength:atIndex:), and none was set", name, i);
         return -1;
      }
      tg_total += compute->dynamic_bytes[i];
   }
   if (tg_total > 32768) {
      say(why, why_size, "%s's threadgroup memory comes to %u bytes with its buffers, and this GPU has 32768",
          name, tg_total);
      return -1;
   }

   /* Everything the kernel declares has to be bound, of the right kind and big enough.
    * The same check, in the same words, guards a draw's stages -- check_bindings.
    */
   if (check_bindings(device, &compute->info, compute->slots, bindings, table, table_count,
                      name, why, why_size) != 0)
      return -1;

   /* (the lengths of buffers the kernel declares; another index's length takes no room) */
   unsigned tg_lengths[AIR_TG_BUFFERS];
   for (unsigned i = 0; i < AIR_TG_BUFFERS; i++)
      tg_lengths[i] = (compute->dynamic_mask & (1u << i)) ? compute->dynamic_bytes[i] : 0;
   const unsigned *ubo_end = NULL;   /* (2026-12-09, W10 P2b) */
   void *cso = compute_state_for(compute, group_size, tg_lengths, &ubo_end, why, why_size);
   if (!cso)
      return -1;
   pipe->bind_compute_state(pipe, cso);

   /* The binding is bind_stage's, shared with the fragment stage of a draw. On a
    * failure mid-bind nothing has been set yet (the set_* calls are at its end), so
    * there is nothing to take back; the compute state stays bound and is replaced by
    * the next dispatch or dropped at delete, as before.
    */
   struct rwa_bound bound = { 0 };
   if (bind_stage(device, PIPE_SHADER_COMPUTE, &compute->info, &compute->ssbo_bytes, compute->own_sampler,
                  compute->compare_sampler, ubo_end,
                  bindings, table, table_count, name, &bound, false, why, why_size) != 0)
      return -1;
   if (device->software)
      sw_bind_constant_data(device, PIPE_SHADER_COMPUTE, compute->nir);   /* (12-09: constant_data_to_ubo) */

   struct pipe_grid_info grid = {
      .work_dim = 3,
      .block = { group_size[0], group_size[1], group_size[2] },
      .grid = { groups[0], groups[1], groups[2] },
      /* (the K40's, 11-17) a piece's first thread (rwa_dispatch_base; thread_position_in_grid adds it) */
      .grid_base = { base ? base[0] : 0, base ? base[1] : 0, base ? base[2] : 0 },
   };
   /* (the K40's, 11-17) the whole grid's shape, for a kernel that reads it (grid_inputs; nir_air.h's layout): the
    * piece's first threadgroup in the grid, the grid's threadgroups (its edges' counted) and its threads. ir3
    * uploads these as the launch's kernel inputs (ir3_emit_cs_driver_params, ir3-thread-grid-input.patch). */
   uint32_t input[AIR_GRID_INPUT_BYTES / 4] = { 0 };
   if (compute->grid_inputs) {
      for (unsigned i = 0; i < 3; i++) {
         unsigned full = full_size ? full_size[i] : group_size[i];
         unsigned threads = grid_threads ? grid_threads[i] : groups[i] * group_size[i];
         input[AIR_GRID_INPUT_GROUP_BASE / 4 + i] = (base ? base[i] : 0) / full;
         input[AIR_GRID_INPUT_GROUPS / 4 + i] = DIV_ROUND_UP(threads, full);
         input[AIR_GRID_INPUT_THREADS / 4 + i] = threads;
      }
      grid.input = input;
   }
   pipe->launch_grid(pipe, &grid);
   /* (2026-12-09, W10 P2c) freedreno runs a dispatch in a batch of its own that is NOT flushed now
    * (fd_launch_grid: fd_context_batch_nondraw), ordered AFTER the draw batch that reads what it writes
    * (fd_batch_resource_write: a dependency). A later draw of that batch whose bindings are filtered away would be
    * tracked no further and run before the dispatch it follows; one that binds again reads the buffer, finds the
    * dispatch's write and flushes both in order (fd_batch_resource_read_slowpath, fd_draw_vbo's batch->flushed loop).
    * So after a dispatch every draw binding is made again once (rwa_device.held). */
   held_forget(device);

   /* Waited for here, and not left to rwa_finish, because this is the call that can
    * say which dispatch did not come back -- and because the buffers are mapped the
    * whole time, so a caller that read them before the fence would read what it wrote
    * and call it a result. rwa_finish is for a caller that wants to wait again, or to
    * wait for work dispatched through another pipeline of the same device.
    *
    * (The K40's) unless the device is deferred (rwa_device_set_deferred): a Metal driver
    * keeps that score with its command buffer's fence, and a wait per dispatch made every
    * dispatch a submission of its own with the processor standing still for it, as the
    * draws were (rwa_draw.keep_bound). Unbinding after the launch is safe either way: the
    * batch holds its own references to what the dispatch reads and writes.
    */
   int rc = device->deferred ? 0 : finish_or_say_why(device, true, "dispatch", why, why_size);
   unbind_stage(device, PIPE_SHADER_COMPUTE, &bound);
   return rc;
}

/* (the K40's, 11-16) freedreno's own trace lines (tools/mesa/metal/fd6-msrtt-trace.patch: one per batch resolved in
 * the tiles, and a visibility stream overflow read back), handed to the driver's log; NULL: none (air_metal.h) */
void (*hakios_fd_trace)(const char *line);

void
rwa_set_trace(void (*fn)(const char *line))
{
   hakios_fd_trace = fn;
}

void
rwa_device_set_deferred(struct rwa_device *device, unsigned deferred)
{
   if (device)
      device->deferred = deferred != 0;
}

void
rwa_device_set_index_walk(struct rwa_device *device, unsigned walk)
{
   if (device)
      device->index_walk = walk != 0;
}

int
rwa_finish(struct rwa_device *device, char *why, size_t why_size)
{
   return finish_or_say_why(device, false, "work", why, why_size);
}

/* (the K40's) rwa_finish in two halves, so that the wait can be somebody else's: everything
 * submitted so far flushed and a fence for it handed back (NULL: nothing to wait for), and a
 * wait on that fence which also lets it go. The wait is the screen's fence_finish with no
 * context, which a thread other than the context's may call -- that is the point: a Metal
 * command buffer's completed handlers can wait for the GPU while the next one is encoded.
 */
void *
rwa_flush(struct rwa_device *device, unsigned want_fence)
{
   struct pipe_fence_handle *fence = NULL;

   if (!device)
      return NULL;
   device->pipe->flush(device->pipe, want_fence ? &fence : NULL, 0);
   return fence;
}

int
rwa_fence_wait(struct rwa_device *device, void *fence, char *why, size_t why_size)
{
   struct pipe_fence_handle *f = fence;

   if (!device || !f)
      return 0;
   bool done = device->screen->fence_finish(device->screen, NULL, f, RWA_FENCE_TIMEOUT_NS);
   device->screen->fence_reference(device->screen, &f, NULL);
   if (!done) {
      say(why, why_size, "the GPU did not finish the work within two seconds");
      return -1;
   }
   return 0;
}

/*
 * (2026-12-22, the K40's) rwa_fence_wait, and then -- before the fence is let go -- when the GPU began and ended the
 * kernel submission it stands for, in ticks of the GPU's 19.2 MHz always-on counter (the kernel notes both ends of
 * every submission; HakiosGPU's kHakiosFenceTimes, hakios_drm_fence_times). Both 0 when the times are not to be had:
 * on a software rasterizer (whose fences are not freedreno's), off the phone, when the submit never reached the kernel,
 * or when the kernel no longer has them. The Metal driver's GPUStartTime / GPUEndTime with metal_gpu_times=1, which
 * also sends every command buffer's work to the kernel at its commit, so that one submission is one command buffer.
 */
/* (2026-12-22) this process's last kernel submission so far (0: none, or not on the phone): taken when a command
 * buffer starts to run, so that rwa_fence_wait_times can find the first submission that is the buffer's own */
unsigned
rwa_submit_mark(struct rwa_device *device)
{
#if defined(__APPLE__) && defined(GALLIUM_FREEDRENO)
   if (device && !device->software)
      return hakios_drm_last_fence();
#endif
   (void)device;
   return 0;
}

int
rwa_fence_wait_times(struct rwa_device *device, void *fence, char *why, size_t why_size, unsigned after,
                     uint64_t *start, uint64_t *end)
{
   struct pipe_fence_handle *f = fence;

   *start = *end = 0;
   if (!device || !f)
      return 0;
   bool done = device->screen->fence_finish(device->screen, NULL, f, RWA_FENCE_TIMEOUT_NS);
#if defined(__APPLE__) && defined(GALLIUM_FREEDRENO)
   /* (freedreno's fence: one made for a flush that had nothing of its own to send points at the submission before,
    * last_fence, as in its own fd_pipe_fence_finish -- that submission's times are not this buffer's, so none are
    * given; the kernel's fence number is good once the submit has gone down) */
   if (done && !device->software && !f->last_fence && f->fence && util_queue_fence_is_signalled(&f->fence->ready) &&
       f->fence->kfence != 0 && hakios_drm_fence_times(-1, f->fence->kfence, start, end) == 0) {
      /* (a buffer of several submissions -- freedreno sends a large batch at once -- began with its first one after
       * `after`, rwa_submit_mark's when it started to run) */
      uint32_t first;
      uint64_t s, e;
      if (after != 0 && hakios_drm_first_fence_after(after, f->fence->kfence, &first) == 0 &&
          first != f->fence->kfence && hakios_drm_fence_times(-1, first, &s, &e) == 0 && s < *start)
         *start = s;
   }
#endif
   device->screen->fence_reference(device->screen, &f, NULL);
   if (!done) {
      say(why, why_size, "the GPU did not finish the work within two seconds");
      return -1;
   }
   return 0;
}

/* (2026-12-10, W11 A1) A fence asked about without waiting and without letting it go: the
 * screen's fence_finish with a timeout of 0. On freedreno that call is more than a question --
 * fence_flush hands the kernel every submit freedreno kept back to merge with later ones
 * (should_defer: a submit of 30 buffers or fewer waits for the next one that is not, or for a
 * wait), and only then reads the GPU's fence word in memory (no wait, no call into the kernel
 * for that part). So right after rwa_flush this is "submit now": the command buffer's work
 * reaches the GPU at its commit instead of when somebody next waits. No context is touched
 * (the fence's batch was flushed by rwa_flush), as for rwa_fence_wait. 1: the GPU has passed
 * the fence (or there is none), 0: not yet. */
int
rwa_fence_peek(struct rwa_device *device, void *fence)
{
   struct pipe_fence_handle *f = fence;

   if (!device || !f)
      return 1;
   return device->screen->fence_finish(device->screen, NULL, f, 0) ? 1 : 0;
}

/*
 * ---------------------------------------------------------------------------------------
 * Drawing.
 *
 * air_run draws every fragment shader of the corpus and 255 of them have been compared
 * pixel by pixel (docs/air.md): a quad vertex shader built by hand in NIR plus the real
 * fragment shader, a framebuffer of plain textures, clear, draw_vbo of a TRIANGLE_STRIP
 * of four, and the pixel read back. This is that path as the three contract calls, and
 * the code and its WHY comments are lifted from air_run.c because each is a mistake
 * someone already made.
 *
 * Where it differs from a dispatch is only the stage: a draw binds the fragment shader's
 * resources with the very same bind_stage the dispatch uses, and when a vertex module is
 * supplied binds its resources too. The reconnaissance that fixed the contract's shape
 * is docs/metal.md 10.18 -- nothing in Apple's Metal reads MTLRenderPassDescriptor, the
 * render target is a plain texture, and the render path adds no kernel ABI over compute.
 */

/* A full-screen quad covering the whole attachment, in clip space. A TRIANGLE_STRIP of
 * these four is what air_run draws and what rwa_render_draw expects when the library
 * supplied the vertex stage.
 */
static const float rwa_quad_verts[] = {
   -1, -1, 0, 1,   1, -1, 0, 1,   -1, 1, 0, 1,   1, 1, 0, 1,
};

/* The texel the generated vertex stage puts under every fragment, as air_run does
 * (TEX_SIZE/TEX_X/TEX_Y there). It matters only to a fragment shader that samples a
 * texture: there is no real vertex stage to interpolate a coordinate, so one constant
 * coordinate is handed to every fragment, and a shader reading a texture reads the same
 * texel at every pixel. The value is air_run's exactly, so a pixel drawn here and one
 * drawn there are the same measurement; a driver that wants interpolated coordinates
 * across real geometry needs a real vertex shader, which is the vertex_bitcode path.
 */
#define RWA_TEX_SIZE 4
#define RWA_TEX_X 1
#define RWA_TEX_Y 1

/* A vertex shader for the quad: it takes the position as attribute 0 and passes it
 * through. Written here rather than translated, because what is under test is the
 * fragment shader; when a .metallib has a vertex shader of its own that is the
 * vertex_bitcode path and nothing is generated. This is air_run.c's quad_vertex_shader.
 */
static nir_shader *
quad_vertex_shader(const struct nir_shader_compiler_options *options, unsigned num_varyings)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, options, "quad");
   nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in,
                                          glsl_vec4_type(), "pos_in");
   in->data.location = VERT_ATTRIB_GENERIC0;
   in->data.driver_location = 0;
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out,
                                           glsl_vec4_type(), "pos_out");
   out->data.location = VARYING_SLOT_POS;
   out->data.driver_location = 0;
   nir_store_var(&b, out, nir_load_var(&b, in), 0xf);

   /* One constant coordinate per varying the fragment shader reads: the centre of texel
    * (TEX_X, TEX_Y), so every fragment samples the same texel and the expected value is
    * a single known one.
    */
   float c = (RWA_TEX_X + 0.5f) / RWA_TEX_SIZE;
   float d = (RWA_TEX_Y + 0.5f) / RWA_TEX_SIZE;
   for (unsigned i = 0; i < num_varyings; i++) {
      nir_variable *v = nir_variable_create(b.shader, nir_var_shader_out,
                                            glsl_vec4_type(), "varying");
      v->data.location = VARYING_SLOT_VAR0 + i;
      v->data.driver_location = 1 + i;
      v->data.interpolation = INTERP_MODE_SMOOTH;
      nir_store_var(&b, v, nir_imm_vec4(&b, c, d, c, 1.0f), 0xf);
   }
   b.shader->num_inputs = 1;
   b.shader->num_outputs = 1 + num_varyings;
   return b.shader;
}

/* MTLPrimitiveType in Gallium's terms. The names are Metal's own enumeration. */
static bool
mesa_prim_from_metal(unsigned p, enum mesa_prim *out, char *why, size_t why_size)
{
   switch (p) {
   case 0: *out = MESA_PRIM_POINTS;         return true;
   case 1: *out = MESA_PRIM_LINES;          return true;
   case 2: *out = MESA_PRIM_LINE_STRIP;     return true;
   case 3: *out = MESA_PRIM_TRIANGLES;      return true;
   case 4: *out = MESA_PRIM_TRIANGLE_STRIP; return true;
   default:
      say(why, why_size, "primitive type %u is not one of MTLPrimitiveType's five", p);
      return false;
   }
}

/*
 * MTLIndexType in bytes. Metal has exactly two values, UInt16 = 0 and UInt32 = 1
 * (MTLStageInputOutputDescriptor.h), and there is no third: an eight-bit index type
 * exists on both of these back ends (`pc_di_index_size` has INDEX_SIZE_8_BIT, and the
 * draw module switches on eltSize 1) and in Metal it does not, so a value this does not
 * know is refused by name rather than guessed into a size. The number is in the refusal
 * because that is the one thing a caller whose struct layout does not match this
 * library's will show here (see rwa_draw's own comment).
 */
static bool
index_size_from_metal(unsigned type, unsigned *out, char *why, size_t why_size)
{
   switch (type) {
   case 0: *out = 2; return true;   /* MTLIndexTypeUInt16 */
   case 1: *out = 4; return true;   /* MTLIndexTypeUInt32 */
   default:
      say(why, why_size, "index type %u is neither of MTLIndexType's two values "
                         "(MTLIndexTypeUInt16 = 0, MTLIndexTypeUInt32 = 1)", type);
      return false;
   }
}

/* The name of an index type, for the sentences below. */
static const char *
index_type_name(unsigned type)
{
   return type == 0 ? "MTLIndexTypeUInt16" : "MTLIndexTypeUInt32";
}

/*
 * The smallest and largest index the draw will read, which has to be walked rather than
 * assumed, and this is the only reader of the index buffer on the processor.
 *
 * Mesa does the same walk in the same place and with the same convention
 * (u_vbuf_get_minmax_index: `count` elements from offset start * index_size, and the
 * values are the raw indices with no index_bias added), so these numbers mean what a
 * Gallium driver's min_index/max_index mean. Gallium's own helper for an indexed draw,
 * util_draw_elements, instead leaves index_bounds_valid false with max_index 0xffffffff,
 * which is legal and is what the draw module falls back to (draw_pt.c: min 0, max ~0);
 * walking is still worth the pass, for two reasons that have nothing to do with speed:
 * the generated vertex stage has a vertex buffer of exactly four elements and an index
 * past it must be refused rather than clamped, and the bounds let a driver's fetch stay
 * inside what it was told.
 *
 * The cost is honest and it is O(count) on the processor at every draw: an application
 * drawing a hundred thousand indices pays for a hundred thousand loads here. Mesa pays
 * the same cost in u_vbuf and caches it per buffer; nothing is cached here.
 *
 * (the K40's, 2026-11-13) And it is the LARGEST cost of a draw now, not a small one: the
 * draws no longer wait for the GPU (rwa_draw.keep_bound since 11-09), and the indices are
 * read through the buffer's only mapping, which is write combined (rwa_buffer_create):
 * every load is a trip to memory with no cache of this processor. Map 2.0's -commit was
 * 23.4 ms with its line indices walked three times a frame and 13.4 ms with them walked
 * once -- the time followed the indices read, not the draws. So the walk is made only
 * where its answer is needed (rwa_render_draw): the generated quad, whose four corners
 * an index must not pass, and rwa_device_set_index_walk(1) for a comparison. Every other
 * indexed draw goes to Gallium with index_bounds_valid false (util_draw_elements' own
 * form), and the hardware bounds the fetch: a6xx gives each vertex buffer a fetch size
 * from the resource (VFD_FETCH_SIZE), past which an attribute reads as zero.
 */
static void
index_range(const uint8_t *indices, unsigned count, unsigned index_size, unsigned *min_out,
            unsigned *max_out)
{
   unsigned min = UINT32_MAX, max = 0;
   /* (the K40's) the restart index is no vertex (rwa_render_draw: Metal restarts at the type's largest value) */
   const unsigned restart = index_size == 2 ? 0xffffu : 0xffffffffu;
   for (unsigned i = 0; i < count; i++) {
      unsigned v;
      if (index_size == 2) {
         uint16_t u;
         memcpy(&u, indices + (size_t)i * 2, sizeof(u));
         v = u;
      } else {
         uint32_t u;
         memcpy(&u, indices + (size_t)i * 4, sizeof(u));
         v = u;
      }
      if (v == restart)
         continue;
      if (v < min)
         min = v;
      if (v > max)
         max = v;
   }
   if (min > max)
      min = max = 0;    /* (nothing but restarts: no vertex is read) */
   *min_out = min;
   *max_out = max;
}

/* What a stage expects to be bound, counted the way Metal counts it: by the highest
 * index plus one, because the indices are the binding numbers. This is rwa_compute_create's
 * own counting, pointed at a stage's resources, and it fills in the texture slots the
 * same way (sampled vs stored, read, write) so texture_fits has something to check a
 * bound texture against.
 */
static void
count_resources(const struct air_shader_info *info, struct rwa_slot *slots, unsigned nslots,
                unsigned *buffers, unsigned *textures, unsigned *samplers)
{
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      if (r->unused && r->argbuf_set == ~0u)
         continue;   /* (the K40's) nothing to bind: check_bindings */
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER:
         *buffers = MAX2(*buffers, r->index + 1);
         break;
      case AIR_RESOURCE_TEXTURE:
         *textures = MAX2(*textures, r->index + 1);
         if (r->index < nslots) {
            slots[r->index].sampled = true;
            slots[r->index].read |= r->read;
            slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &slots[r->index]);
         }
         break;
      case AIR_RESOURCE_IMAGE:
         *textures = MAX2(*textures, r->index + 1);
         if (r->index < RWA_MAX_TEXTURES) {
            slots[r->index].stored = true;
            slots[r->index].read |= r->read;
            slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &slots[r->index]);
         }
         break;
      case AIR_RESOURCE_SAMPLER:
         if (!r->inline_sampler)
            *samplers = MAX2(*samplers, r->index + 1);
         break;
      case AIR_RESOURCE_THREADGROUP_BUFFER:
         /* Metal has no threadgroup memory in a fragment or vertex stage; nothing to
          * count. A dispatch is where one is met, and refused there.
          */
         break;
      }
   }
}

/*
 * What textures a module declares (air_metal.h). Here rather than beside the texture
 * calls because it is count_resources and slot_shapes that answer it, and those are the
 * two halves a pipeline fills its own slots with: the same metadata and the same
 * instructions, read once more for a caller that has to bind before it has a pipeline.
 *
 * It takes a device and not just the bitcode on purpose. air_to_nir is handed
 * device->nir_options, exactly as rwa_compute_create and rwa_render_create hand it, so
 * the shader this reads is the shader that pipeline will hold. A query that translated
 * with options of its own would be a second translation with a second answer, and the
 * point of this call is that there is only one.
 *
 * It is NOT asked of a pipeline, which would avoid the second translation altogether and
 * was the first shape tried. A pipeline cannot answer for a module that gets none -- an
 * air.visible library function, or a fragment shader handed to the compute path -- and a
 * third of the corpus is air.visible, so the host-side table of what every function
 * declares would have holes exactly where a reader would most want a row. The cost of
 * the extra translation is one shader per query, which is nothing beside a draw.
 */
int
rwa_module_textures(struct rwa_device *device, const void *bitcode, size_t size,
                    const char *entry, struct rwa_texture_decl *out, unsigned max,
                    unsigned *count, char *why, size_t why_size)
{
   if (count)
      *count = 0;
   if (!device) {
      say(why, why_size, "no device to read a module with");
      return -1;
   }
   if (!bitcode || size < 4) {
      say(why, why_size, "%zu bytes is not a shader module", size);
      return -1;
   }
   if (!out && max) {
      say(why, why_size, "nowhere to put %u texture declarations", max);
      return -1;
   }

   void *mem_ctx = ralloc_context(NULL);
   if (!mem_ctx) {
      say(why, why_size, "out of memory reading a module");
      return -1;
   }

   /* Function constants taken as zero, which is rwa_compute_create's reason verbatim:
    * there is nothing to take them from, and the translator refuses what it cannot fold.
    */
   struct air_constant_value *constants;
   unsigned num_constants =
      air_module_function_constants(mem_ctx, bitcode, size, &constants);
   const struct air_to_nir_options options = {
      .constants = constants,
      .num_constants = num_constants,
   };
   struct air_shader_info info = { 0 };
   const char *error;
   nir_shader *nir = air_to_nir(mem_ctx, bitcode, size, entry, &options,
                                device->nir_options, &info, &error);
   if (!nir) {
      say(why, why_size, "%s", error ? error : "the module could not be translated");
      ralloc_free(mem_ctx);
      return -1;
   }
   const char *name = info.entry_point ? info.entry_point : "the function";

   /* Mirror the stage limits in check_bindings: a
    * caller told "three textures" that cannot be told WHICH three would bind the wrong
    * ones and dispatch over them.
    */
   for (unsigned i = 0; i < info.num_resources; i++) {
      const struct air_resource *r = &info.resources[i];
      if ((r->kind == AIR_RESOURCE_TEXTURE || r->kind == AIR_RESOURCE_IMAGE) &&
          r->index >= texture_limit(device, &info, r)) {
         say(why, why_size, "%s binds a texture at index %u, past the %u slots this "
                            "library fills", name, r->index, texture_limit(device, &info, r));
         ralloc_free(mem_ctx);
         return -1;
      }
   }

   struct rwa_slot slots[RWA_COMPUTE_VIEWS] = { 0 };
   unsigned buffers = 0, textures = 0, samplers = 0;
   count_resources(&info, slots, ARRAY_SIZE(slots), &buffers, &textures, &samplers);
   slot_shapes(nir, slots, ARRAY_SIZE(slots), NULL);

   unsigned n = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(slots); i++) {
      if (!slots[i].sampled && !slots[i].stored)
         continue;
      if (n >= max) {
         say(why, why_size, "%s declares a texture at slot %u and there is room for %u "
                            "declaration%s", name, i, max, max == 1 ? "" : "s");
         ralloc_free(mem_ctx);
         return -1;
      }

      struct rwa_texture_decl *d = &out[n++];
      memset(d, 0, sizeof(*d));
      d->index = i;

      /* The usage bits check_bindings will insist on, and not a superset of them: a
       * texture made ShaderRead|ShaderWrite where the shader only samples is a texture
       * this GPU may lay out differently for nothing.
       */
      if (slots[i].sampled || slots[i].read)
         d->usage |= RWA_USAGE_SHADER_READ;
      /* (11-18: write, not stored -- a read-only image is stored, as an image view, and not written) */
      if (slots[i].write)
         d->usage |= RWA_USAGE_SHADER_WRITE;

      if (slots[i].shape_known)
         d->type_known = metal_texture_type(slots[i].dim, slots[i].is_array, &d->type);

      nir_alu_type have;
      const char *word;
      unsigned bits;
      if (slot_element(&slots[i], &have, &word, &bits)) {
         d->element = have == nir_type_float ? RWA_ELEMENT_FLOAT
                    : have == nir_type_int   ? RWA_ELEMENT_INT
                    : have == nir_type_uint  ? RWA_ELEMENT_UINT
                                             : RWA_ELEMENT_UNKNOWN;
         if (d->element != RWA_ELEMENT_UNKNOWN)
            d->element_bits = bits;
      }

      /* Apple's own words for the whole type, copied: the strings live under mem_ctx,
       * which this call frees, and a caller printing a table wants the declaration as
       * its author wrote it rather than this library's reconstruction of it.
       */
      for (unsigned k = 0; k < info.num_resources; k++) {
         const struct air_resource *r = &info.resources[k];
         if ((r->kind != AIR_RESOURCE_TEXTURE && r->kind != AIR_RESOURCE_IMAGE) ||
             r->index != i || !r->type_name)
            continue;
         snprintf(d->metal_type, sizeof(d->metal_type), "%s", r->type_name);
         break;
      }
   }

   if (count)
      *count = n;
   ralloc_free(mem_ctx);
   return 0;
}

/*
 * What argument buffers a module declares, and the two numbers an application allocates
 * its buffer from (air_metal.h). Beside rwa_module_textures because it is the same kind
 * of call and has the same reason to exist: a driver answering
 * -[MTLFunction newArgumentEncoderWithBufferIndex:] holds a function's bitcode and
 * nothing else -- no pipeline, and no descriptor the layout could be read off.
 *
 * `encoded_length` is 8 bytes per member the set DECLARES, used by this shader or not,
 * and that is Apple's number rather than a convenience of ours: `air.arg_type_size` on
 * the set's own node says 8 x members in every one of Resident Evil 4's 7 857 sets, and
 * `air.arg_type_align_size` says 8 in all of them (docs/air.md 8.2.1). The frontend
 * keeps every member in the resource list for exactly this reason -- a numbering that
 * skipped the unread ones would differ between two shaders sharing one set, and an
 * application that allocated from the shorter number would overlap its own encodings.
 *
 * The density of the ids is CHECKED and not assumed, because it is what makes 8 x members
 * the same number as Apple's: Metal's encodedLength is over the highest `[[id(n)]]`, so a
 * set whose ids have a gap in them (an MSL struct with `[[id(0)]]` and `[[id(5)]]`) is
 * longer than its member count says. SPIRV-Cross numbers densely and every set in reach
 * is dense, so this refuses rather than guesses which of the two readings was meant.
 */
int
rwa_module_argbufs(struct rwa_device *device, const void *bitcode, size_t size,
                   const char *entry, struct rwa_argbuf_layout *out, unsigned max,
                   unsigned *count, char *why, size_t why_size)
{
   if (count)
      *count = 0;
   if (!device) {
      say(why, why_size, "no device to read a module with");
      return -1;
   }
   if (!bitcode || size < 4) {
      say(why, why_size, "%zu bytes is not a shader module", size);
      return -1;
   }
   if (!out && max) {
      say(why, why_size, "nowhere to put %u argument buffer layouts", max);
      return -1;
   }

   void *mem_ctx = ralloc_context(NULL);
   if (!mem_ctx) {
      say(why, why_size, "out of memory reading a module");
      return -1;
   }

   /* Function constants taken as zero, which is rwa_module_textures' reason verbatim:
    * there is nothing to take them from, and the translator refuses what it cannot fold.
    */
   struct air_constant_value *constants;
   unsigned num_constants =
      air_module_function_constants(mem_ctx, bitcode, size, &constants);
   const struct air_to_nir_options options = {
      .constants = constants,
      .num_constants = num_constants,
   };
   struct air_shader_info info = { 0 };
   const char *error;
   nir_shader *nir = air_to_nir(mem_ctx, bitcode, size, entry, &options,
                                device->nir_options, &info, &error);
   if (!nir) {
      say(why, why_size, "%s", error ? error : "the module could not be translated");
      ralloc_free(mem_ctx);
      return -1;
   }
   const char *name = info.entry_point ? info.entry_point : "the function";

   /* The sets, in the order the module declares them, which is the order the frontend
    * lists their members in: one pass, appending a layout the first time a set's Metal
    * index is seen.
    */
   unsigned n = 0;
   for (unsigned i = 0; i < info.num_resources; i++) {
      const struct air_resource *r = &info.resources[i];

      if (r->argbuf_set == ~0u)
         continue;

      struct rwa_argbuf_layout *l = NULL;
      for (unsigned k = 0; k < n; k++) {
         if (out[k].metal_index == r->argbuf_set) {
            l = &out[k];
            break;
         }
      }
      if (!l) {
         if (n >= max) {
            say(why, why_size, "%s declares an argument buffer at Metal buffer index %u "
                               "and there is room for %u layout%s", name, r->argbuf_set,
                max, max == 1 ? "" : "s");
            ralloc_free(mem_ctx);
            return -1;
         }
         l = &out[n++];
         memset(l, 0, sizeof(*l));
         l->metal_index = r->argbuf_set;
         l->alignment = 8;
      }

      if (l->member_count >= RWA_MAX_ARGBUF_MEMBERS) {
         say(why, why_size, "the argument buffer %s declares at Metal buffer index %u has "
                            "more than the %u members this library records", name,
             r->argbuf_set, RWA_MAX_ARGBUF_MEMBERS);
         ralloc_free(mem_ctx);
         return -1;
      }
      if (r->argbuf_id >= RWA_MAX_ARGBUF_MEMBERS) {
         say(why, why_size, "member `%s` of the argument buffer %s declares at Metal "
                            "buffer index %u is id %u, and this library records %u "
                            "members of a set", r->name ? r->name : "?", name,
             r->argbuf_set, r->argbuf_id, RWA_MAX_ARGBUF_MEMBERS);
         ralloc_free(mem_ctx);
         return -1;
      }

      struct rwa_argbuf_member *m = &l->members[l->member_count++];
      m->id = r->argbuf_id;
      m->index = r->index;
      m->write = r->write ? 1 : 0;
      m->kind = r->kind == AIR_RESOURCE_SAMPLER ? RWA_ARGBUF_SAMPLER
              : r->kind == AIR_RESOURCE_TEXTURE ? RWA_ARGBUF_TEXTURE
              : r->kind == AIR_RESOURCE_IMAGE   ? RWA_ARGBUF_TEXTURE
                                                : RWA_ARGBUF_BUFFER;
      /* Copied and not pointed at: the strings live under mem_ctx, which this call
       * frees before it returns. */
      snprintf(m->name, sizeof(m->name), "%s", r->name ? r->name : "");
   }

   for (unsigned k = 0; k < n; k++) {
      struct rwa_argbuf_layout *l = &out[k];

      /* The ids have to be 0..member_count-1 with nothing missing and nothing twice,
       * because that is what makes `8 x members` the length Metal would have answered.
       * A set that is not dense is refused by name: the alternative is an application
       * allocating its buffer too short and encoding one member over another.
       */
      uint64_t seen = 0;
      for (unsigned i = 0; i < l->member_count; i++) {
         if (l->members[i].id >= l->member_count) {
            say(why, why_size, "the argument buffer %s declares at Metal buffer index %u "
                               "has %u members and one of them (`%s`) is id %u: Metal's "
                               "encodedLength is over the highest id, so this library "
                               "will not answer a length for a set whose ids have a gap "
                               "in them", name, l->metal_index, l->member_count,
                l->members[i].name, l->members[i].id);
            ralloc_free(mem_ctx);
            return -1;
         }
         if (seen & (1ull << l->members[i].id)) {
            say(why, why_size, "two members of the argument buffer %s declares at Metal "
                               "buffer index %u are both id %u", name, l->metal_index,
                l->members[i].id);
            ralloc_free(mem_ctx);
            return -1;
         }
         seen |= 1ull << l->members[i].id;
      }
      l->encoded_length = 8 * l->member_count;
   }

   if (count)
      *count = n;
   ralloc_free(mem_ctx);
   return 0;
}

/*
 * -------------------------------------------------------------------------------------
 * Depth and stencil state: MTLDepthStencilDescriptor in Gallium's terms.
 *
 * A created object, as it is in Metal (-newDepthStencilStateWithDescriptor:), and for
 * the reason a sampler is one here: the Gallium state is compiled once and bound at
 * every draw, and a compare function Metal has no name for must be refused where the
 * caller's own struct is still in hand.
 */

/* The state it was built from is not kept, as a sampler's is not: a refusal about a
 * depth/stencil state happens while it is being created, where the caller's struct is
 * still in hand, and what Metal asks of the state object afterwards (-readsDepth and
 * its three neighbours) is answered by the driver from the descriptor it still holds.
 */
struct rwa_depth_stencil {
   struct rwa_device *device;
   void *cso;
   /* (the K40's) the same state without the aspects a pass's attachment has not got, made when first drawn with:
    * [has depth | has stencil << 1], [3] being cso itself (depth_stencil_for) */
   struct pipe_depth_stencil_alpha_state state;
   void *variant[3];
};

/* MTLCompareFunction, spelled out so a refusal names what the caller passed. */
static const char *
compare_function_name(unsigned f)
{
   static const char *const names[] = {
      "MTLCompareFunctionNever", "MTLCompareFunctionLess", "MTLCompareFunctionEqual",
      "MTLCompareFunctionLessEqual", "MTLCompareFunctionGreater",
      "MTLCompareFunctionNotEqual", "MTLCompareFunctionGreaterEqual",
      "MTLCompareFunctionAlways",
   };
   return f < ARRAY_SIZE(names) ? names[f] : NULL;
}

/*
 * MTLCompareFunction as PIPE_FUNC_x.
 *
 * The two enumerations happen to run in the same order, so this table is the identity
 * -- and it is written out for exactly that reason. A cast would be a bet that two
 * enumerations nobody here controls stay aligned; the table is a statement that they
 * are, checkable by reading eight lines. The sampler path's compare function is passed
 * through as a number today (sampler_state_from_metal) and nothing reads it, which is
 * why that one was not worth a table and this one is: a depth test reads it every
 * fragment.
 */
static bool
compare_function_from_metal(unsigned f, unsigned *out, const char *what, char *why,
                            size_t why_size)
{
   static const unsigned func[] = {
      PIPE_FUNC_NEVER, PIPE_FUNC_LESS, PIPE_FUNC_EQUAL, PIPE_FUNC_LEQUAL,
      PIPE_FUNC_GREATER, PIPE_FUNC_NOTEQUAL, PIPE_FUNC_GEQUAL, PIPE_FUNC_ALWAYS,
   };
   if (f >= ARRAY_SIZE(func)) {
      say(why, why_size, "%s is %u, which is not one of MTLCompareFunction's eight", what, f);
      return false;
   }
   *out = func[f];
   return true;
}

/*
 * MTLStencilOperation as PIPE_STENCIL_OP_x, and this one is NOT the identity: Metal
 * counts IncrementClamp, DecrementClamp, Invert, IncrementWrap, DecrementWrap, and
 * Gallium counts INCR, DECR, INCR_WRAP, DECR_WRAP, INVERT. Invert is 5 in one and 7 in
 * the other, and the two wrapping operations sit where Metal keeps Invert. A cast would
 * turn "invert the stencil" into "increment it and wrap", which is a picture and not a
 * failure.
 */
static bool
stencil_op_from_metal(unsigned op, unsigned *out, const char *what, char *why,
                      size_t why_size)
{
   static const unsigned ops[] = {
      PIPE_STENCIL_OP_KEEP,        /* MTLStencilOperationKeep */
      PIPE_STENCIL_OP_ZERO,        /* ...Zero */
      PIPE_STENCIL_OP_REPLACE,     /* ...Replace */
      PIPE_STENCIL_OP_INCR,        /* ...IncrementClamp */
      PIPE_STENCIL_OP_DECR,        /* ...DecrementClamp */
      PIPE_STENCIL_OP_INVERT,      /* ...Invert -- 5 here, PIPE's 7 */
      PIPE_STENCIL_OP_INCR_WRAP,   /* ...IncrementWrap */
      PIPE_STENCIL_OP_DECR_WRAP,   /* ...DecrementWrap */
   };
   if (op >= ARRAY_SIZE(ops)) {
      say(why, why_size, "%s is %u, which is not one of MTLStencilOperation's eight", what,
          op);
      return false;
   }
   *out = ops[op];
   return true;
}

/* Whether a face of MTLStencilDescriptor asks for anything at all. Metal has no
 * "stencil enabled" flag and Gallium needs one, so it is derived from what Metal's own
 * defaults are: compare Always with every operation Keep tests nothing and writes
 * nothing, which is exactly Metal's documented "effectively skips the test". Deriving
 * it is the only honest option -- a flag in the contract would be a field the Metal
 * driver has nothing to fill it in from.
 */
static bool
stencil_face_does_anything(const struct rwa_stencil_face *f)
{
   return f->compare_function != 7 /* MTLCompareFunctionAlways */ ||
          f->stencil_fail_operation != 0 || f->depth_fail_operation != 0 ||
          f->depth_stencil_pass_operation != 0;
}

static bool
stencil_face_from_metal(const struct rwa_stencil_face *in, struct pipe_stencil_state *out,
                        const char *face, char *why, size_t why_size)
{
   char what[64];
   unsigned func, fail, zfail, zpass;

   snprintf(what, sizeof(what), "the %s face's stencilCompareFunction", face);
   if (!compare_function_from_metal(in->compare_function, &func, what, why, why_size))
      return false;
   snprintf(what, sizeof(what), "the %s face's stencilFailureOperation", face);
   if (!stencil_op_from_metal(in->stencil_fail_operation, &fail, what, why, why_size))
      return false;
   snprintf(what, sizeof(what), "the %s face's depthFailureOperation", face);
   if (!stencil_op_from_metal(in->depth_fail_operation, &zfail, what, why, why_size))
      return false;
   snprintf(what, sizeof(what), "the %s face's depthStencilPassOperation", face);
   if (!stencil_op_from_metal(in->depth_stencil_pass_operation, &zpass, what, why, why_size))
      return false;

   out->func = func;
   out->fail_op = fail;
   out->zfail_op = zfail;
   out->zpass_op = zpass;
   /* Metal's masks are uint32 over an eight-bit buffer, and its own default is
    * 0xFFFFFFFF; Gallium's fields are the eight bits that can select anything. So the
    * high bits are dropped and not refused -- refusing Metal's own default would refuse
    * every descriptor an application makes.
    */
   out->valuemask = in->read_mask & 0xff;
   out->writemask = in->write_mask & 0xff;
   return true;
}

struct rwa_depth_stencil *
rwa_depth_stencil_create(struct rwa_device *device,
                         const struct rwa_depth_stencil_state *state, char *why,
                         size_t why_size)
{
   if (!state) {
      say(why, why_size, "a depth/stencil state with no descriptor");
      return NULL;
   }

   struct pipe_depth_stencil_alpha_state dsa = { 0 };
   unsigned func;
   if (!compare_function_from_metal(state->depth_compare_function, &func,
                                    "depthCompareFunction", why, why_size))
      return NULL;

   /* depth_enabled is on whenever a state exists, and the compare function carries the
    * whole meaning. Metal has no enable bit: MTLCompareFunctionAlways with no write IS
    * its off state, and PIPE_FUNC_ALWAYS with depth_writemask 0 is the same thing to
    * both drivers here. One fewer derived flag is one fewer place for the two to
    * disagree.
    */
   dsa.depth_enabled = 1;
   dsa.depth_func = func;
   dsa.depth_writemask = state->depth_write_enabled ? 1 : 0;

   if (!stencil_face_from_metal(&state->front, &dsa.stencil[0], "front", why, why_size) ||
       !stencil_face_from_metal(&state->back, &dsa.stencil[1], "back", why, why_size))
      return NULL;

   /* Gallium's two enable bits are not symmetrical and that is the trap here:
    * stencil[0].enabled means "stencil testing at all" and stencil[1].enabled means
    * "the back face has its own state" (p_state.h says so in as many words). Metal
    * always carries two faces, so the second bit is on only when they differ --
    * otherwise a driver would emit two-sided state for a descriptor that asked for one
    * behaviour, which is not wrong but is not what was asked either.
    */
   dsa.stencil[0].enabled = stencil_face_does_anything(&state->front) ||
                            stencil_face_does_anything(&state->back);
   /* (2026-12-22, issue #11; the default since 12-23, rwa_device.stencil_twoface) the second bit whenever the first.
    * The reference is the draw's and not the state's -- two faces alike here may still be drawn with two references
    * -- and fd6 gives back faces their own reference (RB_STENCILREF.BFREF) only with STENCIL_ENABLE_BF set
    * (fd6_zsa.cc), which this bit is. */
   dsa.stencil[1].enabled = dsa.stencil[0].enabled &&
                            (device->stencil_twoface ||
                             memcmp(&state->front, &state->back, sizeof(state->front)) != 0);

   struct rwa_depth_stencil *ds = calloc(1, sizeof(*ds));
   if (!ds) {
      say(why, why_size, "out of memory making a depth/stencil state");
      return NULL;
   }
   ds->device = device;
   ds->state = dsa;
   ds->cso = device->pipe->create_depth_stencil_alpha_state(device->pipe, &dsa);
   if (!ds->cso) {
      say(why, why_size, "%s would not make a depth/stencil state of %s%s",
          rwa_device_name(device), compare_function_name(state->depth_compare_function),
          state->depth_write_enabled ? " writing depth" : " not writing depth");
      free(ds);
      return NULL;
   }
   return ds;
}

void
rwa_depth_stencil_destroy(struct rwa_depth_stencil *state)
{
   if (!state)
      return;
   /* Unbound before deleted, unlike a sampler and like a pipeline's own states: a draw
    * binds this one and leaves it bound, so the context is holding exactly this pointer
    * when the caller lets it go. softpipe's delete is a plain FREE
    * (sp_state_derived.c's bound pointer is not cleared for it), so deleting it bound
    * leaves the context pointing at freed memory until something else is bound over it
    * -- the same trap delete_compute_state is about.
    */
   state->device->pipe->bind_depth_stencil_alpha_state(state->device->pipe, NULL);
   memset(&state->device->bound, 0, sizeof(state->device->bound));   /* (the K40's: rwa_device.bound says why) */
   state->device->pipe->delete_depth_stencil_alpha_state(state->device->pipe, state->cso);
   for (unsigned i = 0; i < ARRAY_SIZE(state->variant); i++) {
      if (state->variant[i])
         state->device->pipe->delete_depth_stencil_alpha_state(state->device->pipe, state->variant[i]);
   }
   free(state);
}

/*
 * (the K40's) A depth/stencil state as a pass with this attachment can use it: Metal tests and writes only the aspects
 * the pass's attachment has -- none without one -- and Gallium's drivers take an enabled test for an attachment to use.
 * freedreno reads pfb->zsbuf->texture for an enabled depth or stencil test, and every state this library makes has
 * depth enabled (rwa_depth_stencil_create): Flutter's Impeller sets one on passes without a depth/stencil attachment,
 * and its first frame faulted at address 8 in batch_draw_tracking (Flutter Check, 2026-11-10). NULL when the driver
 * would not make the narrower state.
 */
static void *
depth_stencil_for(struct rwa_depth_stencil *ds, bool has_depth, bool has_stencil)
{
   unsigned which = (has_depth ? 1 : 0) | (has_stencil ? 2 : 0);
   if (which == 3)
      return ds->cso;
   if (!ds->variant[which]) {
      struct pipe_depth_stencil_alpha_state s = ds->state;
      if (!has_depth) {
         s.depth_enabled = 0;
         s.depth_writemask = 0;
         s.depth_func = PIPE_FUNC_ALWAYS;
      }
      if (!has_stencil) {
         memset(s.stencil, 0, sizeof(s.stencil));
      }
      ds->variant[which] = ds->device->pipe->create_depth_stencil_alpha_state(ds->device->pipe, &s);
   }
   return ds->variant[which];
}

/*
 * MTLVertexFormat in Gallium's terms, and what each format DELIVERS to the register.
 *
 * The numbers are Apple's own and were read out of the SDK this driver is built against
 * -- iPhoneOS16.5.sdk's Metal.framework/Headers/MTLVertexDescriptor.h -- rather than
 * remembered, and userland/src/redwoodmetal.m carries a _Static_assert per row against
 * those enumerators, so a disagreement between this table and Apple's header is a build
 * failure of the driver and not a wrong fetch on the phone. That SDK's enumeration ends
 * at Half (53): FloatRG11B10 and FloatRGB9E5 are iOS 17's, and nothing on this device
 * can name them.
 *
 * The mapping is one rule, as docs/air.md 3.1 says: Char/Short/Int and their unsigned
 * forms are R8/R16/R32 _SINT/_UINT of the same channel count, `...Normalized` is
 * _SNORM/_UNORM instead, Half is _FLOAT at 16 bits and Float at 32, and
 * UChar4Normalized_BGRA is B8G8R8A8_UNORM -- whose channel order rides in
 * VFD_DECODE_INSTR.swap, which fd6_vertex_swap() reads off the pipe_format itself.
 *
 * `delivers` is what the shader's register holds afterwards, and it is here because that
 * is what has to match the member's declared type: a _UINT format delivers an integer,
 * a _UNORM one delivers a float in [0, 1].
 *
 * (the K40's, 2026-12-19, issue #11) `as_float` is the same bytes for a FLOATING-POINT
 * member: Gallium's _USCALED/_SSCALED, the integer widened to a float without normalising
 * -- MTLVertexFormatUChar2 read as a float2 is (0..255, 0..255). Metal does that for its
 * 8- and 16-bit integer formats and for no other, which is not written in the Metal
 * Shading Language specification but is Metal.framework's own pipeline check, read out
 * of this device's iOS 16.5 (20F66) build: the refusal "Vertex attribute %@(%d) of type
 * %s cannot be read using %@" is made for a floating-point member (half, float) only when
 * the format is a non-normalised integer format of 32-bit components (Int, UInt and
 * their vectors), and for an integer member whenever the format is not a non-normalised
 * integer format of the member's own signedness (its width is not checked) -- the
 * classifier at 0x181b1ef94 sorts the formats into exactly those groups, the member
 * types' table at 0x1dcf10508 carries integer and signed bits. MoltenVK maps Vulkan's
 * R8/R16 _USCALED and _SSCALED vertex formats onto these same Metal formats, which is
 * the same rule from the other side. VectorKit relies on it: Maps' transit pipelines
 * read UChar2 into a float2 (TransitNodeColorized, TransitNodeRGB). a6xx fetches every
 * one of these (fd6_format_table.c's V__ rows, VFD_DECODE_INSTR.FLOAT set because a
 * scaled format is not a pure integer one), and the screen is asked below anyway. The
 * 32-bit integer formats keep PIPE_FORMAT_NONE there, refused as Metal refuses them.
 *
 * `bytes` is one element's size in memory, which no pipe_format query gives for a
 * three-component vertex format the way the fetch sees it (util_format_get_blocksize of
 * R32G32B32_FLOAT is 12, which is right, but writing the number down is what lets the
 * stream bounds check below say what it bounded).
 */
struct rwa_vertex_format {
   unsigned mtl;
   const char *name;
   enum pipe_format pipe;
   enum air_attribute_base_type delivers;
   unsigned bytes;
   enum pipe_format as_float;   /* (the K40's) for a half/float member; NONE: refused */
};

static const struct rwa_vertex_format rwa_vertex_formats[] = {
   {  1, "MTLVertexFormatUChar2", PIPE_FORMAT_R8G8_UINT, AIR_ATTRIB_UINT, 2,
         PIPE_FORMAT_R8G8_USCALED },
   {  2, "MTLVertexFormatUChar3", PIPE_FORMAT_R8G8B8_UINT, AIR_ATTRIB_UINT, 3,
         PIPE_FORMAT_R8G8B8_USCALED },
   {  3, "MTLVertexFormatUChar4", PIPE_FORMAT_R8G8B8A8_UINT, AIR_ATTRIB_UINT, 4,
         PIPE_FORMAT_R8G8B8A8_USCALED },
   {  4, "MTLVertexFormatChar2", PIPE_FORMAT_R8G8_SINT, AIR_ATTRIB_INT, 2,
         PIPE_FORMAT_R8G8_SSCALED },
   {  5, "MTLVertexFormatChar3", PIPE_FORMAT_R8G8B8_SINT, AIR_ATTRIB_INT, 3,
         PIPE_FORMAT_R8G8B8_SSCALED },
   {  6, "MTLVertexFormatChar4", PIPE_FORMAT_R8G8B8A8_SINT, AIR_ATTRIB_INT, 4,
         PIPE_FORMAT_R8G8B8A8_SSCALED },
   {  7, "MTLVertexFormatUChar2Normalized", PIPE_FORMAT_R8G8_UNORM, AIR_ATTRIB_FLOAT, 2 },
   {  8, "MTLVertexFormatUChar3Normalized", PIPE_FORMAT_R8G8B8_UNORM, AIR_ATTRIB_FLOAT, 3 },
   {  9, "MTLVertexFormatUChar4Normalized", PIPE_FORMAT_R8G8B8A8_UNORM, AIR_ATTRIB_FLOAT, 4 },
   { 10, "MTLVertexFormatChar2Normalized", PIPE_FORMAT_R8G8_SNORM, AIR_ATTRIB_FLOAT, 2 },
   { 11, "MTLVertexFormatChar3Normalized", PIPE_FORMAT_R8G8B8_SNORM, AIR_ATTRIB_FLOAT, 3 },
   { 12, "MTLVertexFormatChar4Normalized", PIPE_FORMAT_R8G8B8A8_SNORM, AIR_ATTRIB_FLOAT, 4 },
   { 13, "MTLVertexFormatUShort2", PIPE_FORMAT_R16G16_UINT, AIR_ATTRIB_UINT, 4,
         PIPE_FORMAT_R16G16_USCALED },
   { 14, "MTLVertexFormatUShort3", PIPE_FORMAT_R16G16B16_UINT, AIR_ATTRIB_UINT, 6,
         PIPE_FORMAT_R16G16B16_USCALED },
   { 15, "MTLVertexFormatUShort4", PIPE_FORMAT_R16G16B16A16_UINT, AIR_ATTRIB_UINT, 8,
         PIPE_FORMAT_R16G16B16A16_USCALED },
   { 16, "MTLVertexFormatShort2", PIPE_FORMAT_R16G16_SINT, AIR_ATTRIB_INT, 4,
         PIPE_FORMAT_R16G16_SSCALED },
   { 17, "MTLVertexFormatShort3", PIPE_FORMAT_R16G16B16_SINT, AIR_ATTRIB_INT, 6,
         PIPE_FORMAT_R16G16B16_SSCALED },
   { 18, "MTLVertexFormatShort4", PIPE_FORMAT_R16G16B16A16_SINT, AIR_ATTRIB_INT, 8,
         PIPE_FORMAT_R16G16B16A16_SSCALED },
   { 19, "MTLVertexFormatUShort2Normalized", PIPE_FORMAT_R16G16_UNORM, AIR_ATTRIB_FLOAT, 4 },
   { 20, "MTLVertexFormatUShort3Normalized", PIPE_FORMAT_R16G16B16_UNORM, AIR_ATTRIB_FLOAT, 6 },
   { 21, "MTLVertexFormatUShort4Normalized", PIPE_FORMAT_R16G16B16A16_UNORM, AIR_ATTRIB_FLOAT, 8 },
   { 22, "MTLVertexFormatShort2Normalized", PIPE_FORMAT_R16G16_SNORM, AIR_ATTRIB_FLOAT, 4 },
   { 23, "MTLVertexFormatShort3Normalized", PIPE_FORMAT_R16G16B16_SNORM, AIR_ATTRIB_FLOAT, 6 },
   { 24, "MTLVertexFormatShort4Normalized", PIPE_FORMAT_R16G16B16A16_SNORM, AIR_ATTRIB_FLOAT, 8 },
   { 25, "MTLVertexFormatHalf2", PIPE_FORMAT_R16G16_FLOAT, AIR_ATTRIB_FLOAT, 4 },
   { 26, "MTLVertexFormatHalf3", PIPE_FORMAT_R16G16B16_FLOAT, AIR_ATTRIB_FLOAT, 6 },
   { 27, "MTLVertexFormatHalf4", PIPE_FORMAT_R16G16B16A16_FLOAT, AIR_ATTRIB_FLOAT, 8 },
   { 28, "MTLVertexFormatFloat", PIPE_FORMAT_R32_FLOAT, AIR_ATTRIB_FLOAT, 4 },
   { 29, "MTLVertexFormatFloat2", PIPE_FORMAT_R32G32_FLOAT, AIR_ATTRIB_FLOAT, 8 },
   { 30, "MTLVertexFormatFloat3", PIPE_FORMAT_R32G32B32_FLOAT, AIR_ATTRIB_FLOAT, 12 },
   { 31, "MTLVertexFormatFloat4", PIPE_FORMAT_R32G32B32A32_FLOAT, AIR_ATTRIB_FLOAT, 16 },
   { 32, "MTLVertexFormatInt", PIPE_FORMAT_R32_SINT, AIR_ATTRIB_INT, 4 },
   { 33, "MTLVertexFormatInt2", PIPE_FORMAT_R32G32_SINT, AIR_ATTRIB_INT, 8 },
   { 34, "MTLVertexFormatInt3", PIPE_FORMAT_R32G32B32_SINT, AIR_ATTRIB_INT, 12 },
   { 35, "MTLVertexFormatInt4", PIPE_FORMAT_R32G32B32A32_SINT, AIR_ATTRIB_INT, 16 },
   { 36, "MTLVertexFormatUInt", PIPE_FORMAT_R32_UINT, AIR_ATTRIB_UINT, 4 },
   { 37, "MTLVertexFormatUInt2", PIPE_FORMAT_R32G32_UINT, AIR_ATTRIB_UINT, 8 },
   { 38, "MTLVertexFormatUInt3", PIPE_FORMAT_R32G32B32_UINT, AIR_ATTRIB_UINT, 12 },
   { 39, "MTLVertexFormatUInt4", PIPE_FORMAT_R32G32B32A32_UINT, AIR_ATTRIB_UINT, 16 },
   { 42, "MTLVertexFormatUChar4Normalized_BGRA", PIPE_FORMAT_B8G8R8A8_UNORM,
         AIR_ATTRIB_FLOAT, 4 },
   { 45, "MTLVertexFormatUChar", PIPE_FORMAT_R8_UINT, AIR_ATTRIB_UINT, 1,
         PIPE_FORMAT_R8_USCALED },
   { 46, "MTLVertexFormatChar", PIPE_FORMAT_R8_SINT, AIR_ATTRIB_INT, 1,
         PIPE_FORMAT_R8_SSCALED },
   { 47, "MTLVertexFormatUCharNormalized", PIPE_FORMAT_R8_UNORM, AIR_ATTRIB_FLOAT, 1 },
   { 48, "MTLVertexFormatCharNormalized", PIPE_FORMAT_R8_SNORM, AIR_ATTRIB_FLOAT, 1 },
   { 49, "MTLVertexFormatUShort", PIPE_FORMAT_R16_UINT, AIR_ATTRIB_UINT, 2,
         PIPE_FORMAT_R16_USCALED },
   { 50, "MTLVertexFormatShort", PIPE_FORMAT_R16_SINT, AIR_ATTRIB_INT, 2,
         PIPE_FORMAT_R16_SSCALED },
   { 51, "MTLVertexFormatUShortNormalized", PIPE_FORMAT_R16_UNORM, AIR_ATTRIB_FLOAT, 2 },
   { 52, "MTLVertexFormatShortNormalized", PIPE_FORMAT_R16_SNORM, AIR_ATTRIB_FLOAT, 2 },
   { 53, "MTLVertexFormatHalf", PIPE_FORMAT_R16_FLOAT, AIR_ATTRIB_FLOAT, 2 },
};

static const struct rwa_vertex_format *
vertex_format(unsigned mtl)
{
   for (unsigned i = 0; i < ARRAY_SIZE(rwa_vertex_formats); i++)
      if (rwa_vertex_formats[i].mtl == mtl)
         return &rwa_vertex_formats[i];
   return NULL;
}

/* What a vertex format this library declines IS, so the refusal names it rather than
 * printing a number. The four it names are the packed ones -- see the table above and
 * the pixel format table's own paragraph about packed channel orders -- and the rest is
 * a number Apple's enumeration does not carry at all, which on this device means a
 * caller's struct is a different shape from this one.
 */
static const char *
vertex_format_refusal(unsigned f)
{
   switch (f) {
   case 0:
      return "MTLVertexFormatInvalid, which is what an unconfigured attribute holds";
   case 40:
      return "MTLVertexFormatInt1010102Normalized: four channels packed in one word, and "
             "this library declines a packed format because Metal's channel order and "
             "Gallium's are two conventions -- getting it wrong shifts a channel by two "
             "bits in a picture that still looks like a picture. R10G10B10A2_SNORM does "
             "have an a6xx vertex entry, so what this needs is a measurement and not a "
             "format";
   case 41:
      return "MTLVertexFormatUInt1010102Normalized: the same packed word as 40, declined "
             "for the same unmeasured channel order";
   case 54:
      return "MTLVertexFormatFloatRG11B10, which the iOS 16.5 SDK's MTLVertexFormat has "
             "not got (it ends at Half, 53): three channels packed in one word, and "
             "declined for the channel order the same way";
   case 55:
      return "MTLVertexFormatFloatRGB9E5, which the iOS 16.5 SDK's MTLVertexFormat has "
             "not got: PIPE_FORMAT_R9G9B9E5_FLOAT is texture-only in a6xx's format "
             "table, so fd6_vertex_format() answers FMT6_NONE and the hardware cannot "
             "fetch it at all";
   case 43: case 44:
      return "a gap in Apple's own MTLVertexFormat enumeration";
   default:
      return "not a value of MTLVertexFormat";
   }
}

/* MTLVertexStepFunction's five, named for the refusals. */
static const char *
step_function_name(unsigned f)
{
   static const char *const names[] = {
      "MTLVertexStepFunctionConstant", "MTLVertexStepFunctionPerVertex",
      "MTLVertexStepFunctionPerInstance", "MTLVertexStepFunctionPerPatch",
      "MTLVertexStepFunctionPerPatchControlPoint",
   };
   return f < ARRAY_SIZE(names) ? names[f] : NULL;
}

static const char *
attribute_type_name(enum air_attribute_base_type t)
{
   switch (t) {
   case AIR_ATTRIB_FLOAT: return "floating-point";
   case AIR_ATTRIB_INT:   return "signed integer";
   case AIR_ATTRIB_UINT:  return "unsigned integer";
   }
   return "?";
}

/*
 * The vertex elements of one pipeline, built from the module's own interface and the
 * descriptor's layout, and the whole of why this is not a loop over the descriptor:
 *
 *   - GALLIUM MATCHES ELEMENTS TO INPUTS BY POSITION. ir3's setup_input indexes
 *     so->inputs[] by nir_intrinsic_base -- the driver_location nir_lower_io wrote --
 *     and fd6_vertex_state_create emits VFD_DECODE[i] from elements[i] while
 *     emit_vfd_dest emits VFD_DEST_CNTL_INSTR[i] from vs->inputs[i]. So
 *     elements[i] feeds the input whose driver_location is i, and those are numbered in
 *     the order AIR lists the attributes WITH THE UNUSED ONES SKIPPED. For
 *     std_vert0_lpf -- attributes 0, 1 (air.arg_unused) and 3 -- element 0 is attribute
 *     0 and element 1 is attribute 3. An array built by attribute index would put
 *     attribute 1's format, offset and buffer under attribute 3's fetch, and the
 *     geometry would be right while the colour came out of the wrong stream.
 *   - the table comes from air_shader_info AND NOT FROM ir3's own input table, because
 *     ir3 may delete the read: Resident Evil 4's PhotonSplattingVS loads
 *     in_var_POSITION and then writes a constant position, so after optimisation its
 *     input entry is zero-filled -- slot 0, cm 0, regid 63 -- while emit_vfd_dest still
 *     counts it. Reading the interface off that entry would describe an attribute the
 *     shader never declared.
 *
 * An attribute gated by a function-constant predicate that the descriptor leaves
 * unconfigured gets a PLACEHOLDER element rather than being skipped, because skipping it
 * would shift every later driver_location by one. The placeholder fetches from the
 * library's own quad buffer with a stride of 0, so it reads sixteen bytes this library
 * owns at every vertex instead of whatever address an empty VFD slot points at -- which
 * on this hardware is 0 (docs/metal.md 10.18 found what a NULL vertex state does).
 */
struct rwa_vertex_state {
   struct pipe_vertex_element element[RWA_MAX_VERTEX_ATTRIBUTES];
   unsigned count;
   unsigned attribute[RWA_MAX_VERTEX_ATTRIBUTES];   /* Metal's [[attribute(n)]] per element */
   unsigned stream_mask;                     /* buffer indices fetched from */
   unsigned stream_count;                    /* the highest of them plus one */
   unsigned stride[RWA_MAX_VERTEX_BUFFERS];  /* per buffer index, for the draw's bounds */
   unsigned per_vertex;                      /* which of them step per vertex */
   unsigned bytes[RWA_MAX_VERTEX_BUFFERS];   /* the largest element end in each */
};

static bool
build_vertex_state(const struct air_shader_info *vinfo,
                   const struct rwa_render_shape *shape, const char *vname,
                   struct pipe_screen *screen, struct rwa_vertex_state *out,
                   char *why, size_t why_size)
{
   memset(out, 0, sizeof(*out));

   for (unsigned i = 0; i < vinfo->num_vertex_attributes; i++) {
      const struct air_vertex_attribute *a = &vinfo->vertex_attributes[i];

      /* An attribute nothing reads needs no fetch and no binding, and Metal does not
       * require the application's descriptor to configure one: eight of QuartzCore's 46
       * are air.arg_unused.
       */
      if (!a->used)
         continue;
      if (a->index >= RWA_MAX_VERTEX_ATTRIBUTES) {
         say(why, why_size, "%s reads vertex attribute %u and Metal has %u", vname,
             a->index, RWA_MAX_VERTEX_ATTRIBUTES);
         return false;
      }
      if (a->driver_location >= ARRAY_SIZE(out->element)) {
         say(why, why_size, "%s puts vertex attribute %u at driver location %u, past the "
                            "%u this library has room for", vname, a->index,
             a->driver_location, (unsigned)ARRAY_SIZE(out->element));
         return false;
      }

      const struct rwa_vertex_attribute *d = &shape->vertex_attribute[a->index];
      unsigned loc = a->driver_location;

      out->count = MAX2(out->count, loc + 1);
      out->attribute[loc] = a->index;

      if (d->format == 0) {
         /* Not configured. Legal only for an attribute the module gates with a
          * function-constant predicate, whose value is the pipeline's and not this
          * library's to know (docs/air.md 3.1): the parameter exists either way, so the
          * attribute is in vertex_attributes_read either way, and a pipeline whose
          * constants make the predicate false may configure nothing here.
          */
         if (!a->function_constant) {
            say(why, why_size, "%s reads vertex attribute %u (%s, %s) and the vertex "
                               "descriptor configures no format there, so the fetch "
                               "would read a slot nothing was set up for", vname,
                a->index, a->name ? a->name : "unnamed",
                a->type_name ? a->type_name : "?");
            return false;
         }
         /* The placeholder: this library's own quad buffer, read at stride 0. */
         out->element[loc] = (struct pipe_vertex_element){
            .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
            .src_offset = 0, .src_stride = 0,
            .vertex_buffer_index = RWA_MAX_VERTEX_BUFFERS,
         };
         continue;
      }

      const struct rwa_vertex_format *f = vertex_format(d->format);
      if (!f) {
         say(why, why_size, "vertex attribute %u of %s: format %u is %s", a->index, vname,
             d->format, vertex_format_refusal(d->format));
         return false;
      }
      /* (the K40's, 2026-12-19) the fetched format: the table's, or for a floating-point
       * member an 8- or 16-bit integer format widened to a float unnormalised, as Metal
       * converts it (the table's paragraph says where that rule was read) */
      enum pipe_format fetch = f->pipe;
      if (f->delivers != a->base_type) {
         if (a->base_type == AIR_ATTRIB_FLOAT && f->as_float != PIPE_FORMAT_NONE) {
            fetch = f->as_float;
         } else {
            say(why, why_size, "vertex attribute %u of %s is %s, which wants %s components, "
                               "and %s delivers %s ones%s", a->index, vname,
                a->type_name ? a->type_name : (a->name ? a->name : "unnamed"),
                attribute_type_name(a->base_type), f->name,
                attribute_type_name(f->delivers),
                a->base_type == AIR_ATTRIB_FLOAT
                   ? " (Metal converts an 8- or 16-bit integer format for a floating-point "
                     "member, and refuses a 32-bit one as this does)"
                   : f->delivers == AIR_ATTRIB_FLOAT
                        ? " (Metal feeds an integer member from an integer format of its "
                          "own signedness only)"
                        : " (Metal feeds an integer member from an integer format of its "
                          "own signedness only, whatever the widths)");
            return false;
         }
      }
      /* The polite question, asked of the screen rather than assumed: fd6_screen.cc
       * answers it from fd6_vertex_format() != FMT6_NONE, which is the same test
       * fd6_vertex_state_create then asserts on. Asking means a format this library
       * maps but that hardware cannot fetch is a sentence here instead of an assertion
       * there.
       */
      if (!screen->is_format_supported(screen, fetch, PIPE_BUFFER, 0, 0,
                                       PIPE_BIND_VERTEX_BUFFER)) {
         say(why, why_size, "%s cannot fetch %s (%s) as a vertex attribute",
             screen->get_name(screen), f->name, util_format_short_name(fetch));
         return false;
      }
      if (d->buffer_index >= RWA_MAX_VERTEX_BUFFERS) {
         say(why, why_size, "vertex attribute %u of %s is fetched from buffer index %u, "
                            "and Metal has %u", a->index, vname, d->buffer_index,
             RWA_MAX_VERTEX_BUFFERS);
         return false;
      }
      /* Twelve bits at shift 5 in VFD_DECODE_INSTR, set with a masking setter: 4096
       * would fetch offset 0. Metal allows more, so this is ours to refuse.
       */
      if (d->offset > 4095) {
         say(why, why_size, "vertex attribute %u of %s is at offset %u, and a6xx's "
                            "VFD_DECODE_INSTR.offset is twelve bits (4095): the setter "
                            "masks rather than asserts, so this would silently fetch "
                            "offset %u", a->index, vname, d->offset, d->offset & 4095);
         return false;
      }

      const struct rwa_vertex_layout *l = &shape->vertex_layout[d->buffer_index];
      const char *sf = step_function_name(l->step_function);
      unsigned rate = l->step_rate ? l->step_rate : 1;
      unsigned divisor = 0;
      unsigned stride = l->stride;

      if (!sf) {
         say(why, why_size, "buffer index %u of %s's vertex descriptor has step function "
                            "%u, which is not one of MTLVertexStepFunction's five",
             d->buffer_index, vname, l->step_function);
         return false;
      }
      switch (l->step_function) {
      case 0:   /* Constant: every vertex and every instance reads element 0 */
         stride = 0;
         break;
      case 1:   /* PerVertex */
         if (rate != 1) {
            say(why, why_size, "buffer index %u of %s's vertex descriptor steps per "
                               "vertex at a rate of %u: Gallium has a divisor for "
                               "instances and nothing to express a rate over vertices "
                               "with", d->buffer_index, vname, rate);
            return false;
         }
         out->per_vertex |= 1u << d->buffer_index;
         break;
      case 2:   /* PerInstance: Gallium's instance_divisor exactly */
         divisor = rate;
         break;
      default:
         say(why, why_size, "buffer index %u of %s's vertex descriptor steps with %s, "
                            "which is tessellation: there is no pipe_vertex_element "
                            "field for it and no tessellation stage in this port",
             d->buffer_index, vname, sf);
         return false;
      }
      if (stride > 4095) {
         /* The offset's twelve bits are in this tree's own register header; the stride's
          * width is not -- fd6_context.cc writes VFD_FETCH_STRIDE as a whole word with
          * no mask and no assert in Mesa 25.0.7, and Gallium's own src_stride is
          * "technically only uint16_t". So 4095 here is the hardware field docs/air.md
          * 3.1 read, taken conservatively: a refusal can be lifted by a measurement on
          * the phone, and a stride truncated in the ringbuffer cannot be seen at all.
          */
         say(why, why_size, "buffer index %u of %s's vertex descriptor has a stride of "
                            "%u bytes, and a6xx's vertex fetch stride is twelve bits "
                            "(4095)", d->buffer_index, vname, stride);
         return false;
      }
      if (l->step_function != 0 && stride == 0) {
         say(why, why_size, "buffer index %u of %s's vertex descriptor steps with %s and "
                            "has a stride of 0, so every vertex would read the same "
                            "element: that is what %s is for", d->buffer_index, vname,
             sf, step_function_name(0));
         return false;
      }
      if (stride && (size_t)d->offset + f->bytes > stride) {
         say(why, why_size, "vertex attribute %u of %s is %s at offset %u of a %u-byte "
                            "element, so it reads %u bytes of the next vertex", a->index,
             vname, f->name, d->offset, stride,
             (unsigned)((size_t)d->offset + f->bytes - stride));
         return false;
      }

      out->element[loc] = (struct pipe_vertex_element){
         .src_format = fetch,
         .src_offset = (uint16_t)d->offset,
         .src_stride = stride,
         .vertex_buffer_index = d->buffer_index,
         .instance_divisor = divisor,
      };
      out->stream_mask |= 1u << d->buffer_index;
      out->stream_count = MAX2(out->stream_count, d->buffer_index + 1);
      out->stride[d->buffer_index] = stride;
      out->bytes[d->buffer_index] = MAX2(out->bytes[d->buffer_index],
                                         d->offset + f->bytes);
   }

   /* Metal's one buffer table, which both -setVertexBuffer: and a [[buffer(n)]] argument
    * read out of, so an index is a stream or an argument and never both. The frontend
    * knows which indices the module declares; this is where the two sets meet.
    */
   for (unsigned i = 0; i < vinfo->num_resources; i++) {
      const struct air_resource *r = &vinfo->resources[i];
      if (r->kind != AIR_RESOURCE_CONSTANT_BUFFER && r->kind != AIR_RESOURCE_DEVICE_BUFFER)
         continue;
      if (r->index < RWA_MAX_VERTEX_BUFFERS && (out->stream_mask & (1u << r->index))) {
         say(why, why_size, "buffer index %u is a vertex stream in this descriptor and "
                            "%s reads it as [[buffer(%u)]] (%s): Metal has one table "
                            "behind -setVertexBuffer:offset:atIndex: and an index can be "
                            "a stream or an argument, not both", r->index, vname,
             r->index, r->name ? r->name : "unnamed");
         return false;
      }
   }

   /* The placeholder's buffer index, chosen after the real ones are known: one past
    * Metal's highest, so it can never collide with a stream or an argument, and the draw
    * binds this library's quad there.
    */
   if (out->count) {
      bool placeholder = false;
      for (unsigned i = 0; i < out->count; i++)
         placeholder = placeholder ||
                       out->element[i].vertex_buffer_index == RWA_MAX_VERTEX_BUFFERS;
      if (placeholder)
         out->stream_count = MAX2(out->stream_count, RWA_MAX_VERTEX_BUFFERS + 1);
   }
   return true;
}

/* A compiled pipeline for drawing. The shaders are kept pristine under mem_ctx and a
 * clone is handed to the driver, for the reason compute_state_for gives: a Gallium
 * driver steals the NIR it is given, so what this library frees at destroy must be its
 * own copy and not the driver's.
 */
struct rwa_render {
   struct rwa_device *device;
   void *mem_ctx;

   struct air_shader_info finfo;
   struct air_ssbo_bytes frag_bytes, vert_bytes;
   struct air_shader_info vinfo;      /* valid only when a vertex module was supplied */
   bool generated_vertex;

   struct rwa_render_shape shape;

   /* the fragment and (real) vertex texture slots and the samplers each stage declares
    * for itself, kept with the pipeline like rwa_compute's
    */
   struct rwa_slot frag_slots[RWA_MAX_TEXTURES];
   struct rwa_slot vert_slots[RWA_MAX_TEXTURES];
   void *frag_own_sampler[RWA_MAX_TEXTURES];
   void *vert_own_sampler[RWA_MAX_TEXTURES];
   bool frag_compare_sampler[RWA_MAX_TEXTURES];
   bool vert_compare_sampler[RWA_MAX_TEXTURES];

   /* the compiled state, made once: a render pipeline has a fixed shape, so unlike a
    * compute state there is no threadgroup size to recompile for
    */
   void *vs_cso, *fs_cso;
   /* (2026-12-09, W10 P2b) how far each stage reads each constant buffer slot (ubo_read_ends, with
    * HAKIOS_METAL_UBO_RANGE; zeros otherwise) */
   unsigned vs_ubo_end[PIPE_MAX_CONSTANT_BUFFERS], fs_ubo_end[PIPE_MAX_CONSTANT_BUFFERS];
   bool stages_ready;             /* (11-18) their compile waited for once, without the lock: rwa_render_draw */
   void *blend, *dsa, *rast, *velem;

   /* (the K40's) the encoder's rasterizer state -- -setCullMode:, -setFrontFacingWinding:,
    * -setScissorRect:, -setTriangleFillMode: -- as variants of `rast`, made on first use and
    * kept: index = cull (2 bits) | ccw << 2 | scissor << 3 | lines << 4 | depth clamp << 5 (11-16)
    */
   struct pipe_rasterizer_state rast_templ;
   void *rast_variant[64];
   /* (the K40's) and -setDepthBias:slopeScale:clamp:'s, one a variant, made again when the
    * numbers change (a shadow pass keeps its own)
    */
   void *bias_variant[64];
   float bias_value[64][3];
   struct pipe_resource *vbuf;        /* the full-screen quad, for the generated stage */

   /* What the vertex descriptor was turned into, empty for a stage that fetches no
    * attributes -- which is the generated quad and every vertex module this library
    * drew before the layout existed. `velem` is built from it when it is not empty, and
    * the draw binds the streams it names instead of the quad.
    */
   struct rwa_vertex_state vstate;

   /* (12-09) SOFTWARE SCREENS ONLY: the translated stages, whose constant data sw_bind_constant_data binds at
    * each draw (constant_data_to_ubo), and the attachments the fragment stage reads with a framebuffer fetch,
    * copied before each draw for it to read (sw_fbfetch_instr) -- from oosexgang/hakios-xnu-kernel common
    * e72c3edd: struct rwa_render.sw_fbfetch */
   nir_shader *sw_fs, *sw_vs;
   unsigned sw_fbfetch;
};

/* Clone, finalise and compile one stage, handing the driver a copy it may steal. The
 * clone is not freed on failure, for compute_state_for's reason: a driver that refused
 * it may or may not have taken it, and neither driver in this build reaches this (both
 * return a state object and report a bad shader later, at the draw).
 */
/*
 * (2026-12-09, W10 P2b) How far into each constant buffer slot a stage reads, out of the NIR the driver is handed
 * (after finalize_for_gallium): the end of its last load at a constant offset, or of a load's known range. 0 -- "not
 * known" -- for a slot read at an offset with no bound, for every slot when a load's slot is not a constant, and for a
 * slot not read at all; bind_stage then copies what it copied before. ir3 reads no byte past these (it rounds the
 * ranges it pushes to 64 bytes, inside the copy's 64-aligned upload; see device_switches).
 */
static void
ubo_read_ends(nir_shader *nir, unsigned end[PIPE_MAX_CONSTANT_BUFFERS])
{
   bool unknown[PIPE_MAX_CONSTANT_BUFFERS] = { 0 }, any_slot = false;

   memset(end, 0, PIPE_MAX_CONSTANT_BUFFERS * sizeof(end[0]));
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_load_ubo && intr->intrinsic != nir_intrinsic_load_ubo_vec4)
               continue;
            if (!nir_src_is_const(intr->src[0])) {
               any_slot = true;
               continue;
            }
            uint64_t slot = nir_src_as_uint(intr->src[0]), last;
            if (slot >= PIPE_MAX_CONSTANT_BUFFERS)
               continue;
            unsigned bytes = intr->def.num_components * MAX2(intr->def.bit_size / 8, 1);
            if (intr->intrinsic == nir_intrinsic_load_ubo_vec4) {
               /* (softpipe's form: the offset in vec4s, a component within) the whole of the vec4s it touches */
               if (!nir_src_is_const(intr->src[1])) {
                  unknown[slot] = true;
                  continue;
               }
               last = (nir_src_as_uint(intr->src[1]) + nir_intrinsic_base(intr)) * 16 +
                      ALIGN_POT((uint64_t)(nir_intrinsic_component(intr) * MAX2(intr->def.bit_size / 8, 1) + bytes), 16);
            } else if (nir_src_is_const(intr->src[1])) {
               last = nir_src_as_uint(intr->src[1]) + bytes;
            } else if (nir_intrinsic_range(intr) != ~0u) {
               last = (uint64_t)nir_intrinsic_range_base(intr) + nir_intrinsic_range(intr);
            } else {
               unknown[slot] = true;
               continue;
            }
            end[slot] = (unsigned)MAX2((uint64_t)end[slot], MIN2(last, (uint64_t)UINT32_MAX));
         }
      }
   }
   for (unsigned i = 0; i < PIPE_MAX_CONSTANT_BUFFERS; i++)
      if (unknown[i] || any_slot)
         end[i] = 0;
}

/* (2026-12-09, W10 P2b) `ubo_end`, when not NULL and HAKIOS_METAL_UBO_RANGE is on: ubo_read_ends of what the driver
 * is given; zeros otherwise */
static void *
make_stage_cso(struct rwa_device *device, nir_shader *nir, unsigned *ubo_end, char *why, size_t why_size)
{
   nir_shader *clone = nir_shader_clone(NULL, nir);
   if (!clone) {
      say(why, why_size, "out of memory compiling a shader stage");
      return NULL;
   }
   /* from oosexgang/hakios-xnu-kernel common e72c3edd: make_stage_cso's software-screen refusal (air_metal.c
    * 7333-7368). TGSI gives a sampler unit ONE texture target (tgsi_scan asserts it), where Metal lets one
    * sampler sample textures of several kinds -- and a shader whose function constants are left undefined keeps
    * both of the kinds they choose between. Refused by name on softpipe instead of dying there. (The K40's: keyed
    * on the sampler unit TGSI declares, sampler_index, as this library does not renumber samples to their
    * texture's unit the way upstream's software_pair_samplers does.) (12-09, W9 A4: softpipe's only -- llvmpipe
    * has no TGSI.) */
   if (device->software && screen_is_softpipe(device->screen)) {
      uint8_t kind[PIPE_MAX_SAMPLERS] = { 0 };
      nir_foreach_function_impl(impl, clone) {
         nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
               if (instr->type != nir_instr_type_tex)
                  continue;
               nir_tex_instr *tex = nir_instr_as_tex(instr);
               if (tex->sampler_index >= PIPE_MAX_SAMPLERS)
                  continue;
               uint8_t k = 1 + (tex->sampler_dim | tex->is_array << 4 | tex->is_shadow << 5);
               if (kind[tex->sampler_index] && kind[tex->sampler_index] != k) {
                  say(why, why_size, "the %s stage samples with sampler %u textures of two kinds, which "
                                     "softpipe's TGSI cannot give one unit",
                      nir->info.stage == MESA_SHADER_VERTEX ? "vertex" : "fragment", tex->sampler_index);
                  ralloc_free(clone);
                  return NULL;
               }
               kind[tex->sampler_index] = k;
            }
         }
      }
   }
   finalize_for_gallium(clone, device->screen, false);
   if (ubo_end) {
      if (device->ubo_range)
         ubo_read_ends(clone, ubo_end);   /* (before the driver takes it) */
      else
         memset(ubo_end, 0, PIPE_MAX_CONSTANT_BUFFERS * sizeof(ubo_end[0]));
   }

   struct pipe_shader_state templ = { .type = PIPE_SHADER_IR_NIR, .ir.nir = clone };
   struct pipe_context *pipe = device->pipe;
   void *cso = nir->info.stage == MESA_SHADER_VERTEX
                  ? pipe->create_vs_state(pipe, &templ)
                  : pipe->create_fs_state(pipe, &templ);
   if (!cso)
      say(why, why_size, "%s would not compile the %s stage",
          device->screen->get_name(device->screen),
          nir->info.stage == MESA_SHADER_VERTEX ? "vertex" : "fragment");
   return cso;
}

/* Whether a vertex shader reads vertex attributes, which used to be the one thing the
 * contract could not feed it -- rwa_render_shape carried no formats, strides or offsets,
 * and a [[stage_in]] shader was refused by name rather than drawn over garbage. The
 * layout is in the shape now (docs/metal.md 10.44), so this is no longer a refusal: it
 * is the NIR half of a cross-check against air_shader_info's table, because the elements
 * are built from that table and a disagreement between the two would mean an element
 * array that does not describe the fetches. Apple's own three vertex shaders in the GL
 * renderer read their vertices out of a buffer indexed by the vertex id and so have no
 * such input at all.
 */
/*
 * Whether the fragment shader stores to [[depth]], which decides what a depth
 * attachment ends up holding: the interpolated z, or whatever the shader computed.
 *
 * A declaration is not enough and that is the whole point of walking the stores. Both
 * of Apple's depth shaders declare a colour output and never store to it
 * (texturedFragment2DDepth returns {undef, depth}), so a shader's variables say what it
 * might write and only its stores say what it does -- air_run makes the same walk for
 * the colour side and refuses to read back an attachment nothing stored to.
 *
 * Only a store to an OUTPUT counts. FRAG_RESULT_DEPTH is 0, which is also the location of
 * every function-temp variable, and a temporary nir_lower_vars_to_ssa could not take
 * apart (what is left of a helper function after nir_inline_functions, say) made a
 * shader that writes no depth "store to [[depth]]": the Map application's fill shader,
 * whose clip test was a function of its own, was refused on 11-10 with "f_fill stores to
 * [[depth]] and this pipeline has no depth attachment".
 */
static bool
fragment_writes_depth(nir_shader *fs)
{
   nir_foreach_function_impl(impl, fs) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_store_deref)
               continue;
            nir_deref_instr *d = nir_src_as_deref(in->src[0]);
            if (d && d->deref_type == nir_deref_type_var &&
                d->var->data.mode == nir_var_shader_out &&
                d->var->data.location == FRAG_RESULT_DEPTH)
               return true;
         }
      }
   }
   return false;
}

static bool
vertex_reads_attributes(nir_shader *vs)
{
   nir_foreach_variable_with_modes(var, vs, nir_var_shader_in)
      if (var->data.location >= VERT_ATTRIB_GENERIC0 &&
          var->data.location < VERT_ATTRIB_GENERIC0 + RWA_MAX_VERTEX_ATTRIBUTES)
         return true;
   return false;
}

/*
 * ===================== METAL'S BLEND STATE, MAPPED BY TABLE =====================
 *
 * Two enumerations and a bitfield, and not one of the three may be cast.
 *
 * MTLBlendFactor against pipe_blendfactor. Gallium's enumeration is built out of an
 * INVERT BIT: PIPE_BLENDFACTOR_INVERT_BIT is 0x10 and PIPE_BLENDFACTOR_ZERO is literally
 * `INVERT_BIT | ONE` (src/util/blend.h), so the plain factors run 1..10 and their
 * one-minus forms run 0x11..0x1a with two holes. Metal's run 0..18 with every factor next
 * to its own one-minus form. The two therefore agree on EXACTLY TWO of nineteen values:
 *
 *   Metal                      value   a cast lands on              is that right?
 *   MTLBlendFactorZero             0    (no enumerator at all)      undefined
 *   ...One                         1    PIPE_BLENDFACTOR_ONE        YES, by luck
 *   ...SourceColor                 2    PIPE_BLENDFACTOR_SRC_COLOR  YES, by luck
 *   ...OneMinusSourceColor         3    SRC_ALPHA                   no
 *   ...SourceAlpha                 4    DST_ALPHA                   no
 *   ...OneMinusSourceAlpha         5    DST_COLOR                   no  <-- the compositor's
 *   ...DestinationColor            6    SRC_ALPHA_SATURATE          no
 *   ...OneMinusDestinationColor    7    CONST_COLOR                 no
 *   ...DestinationAlpha            8    CONST_ALPHA                 no
 *   ...OneMinusDestinationAlpha    9    SRC1_COLOR                  no
 *   ...SourceAlphaSaturated       10    SRC1_ALPHA                  no
 *   ...BlendColor                 11    (no enumerator)             undefined
 *   ...OneMinusBlendColor         12    (no enumerator)             undefined
 *   ...BlendAlpha                 13    (no enumerator)             undefined
 *   ...OneMinusBlendAlpha         14    (no enumerator)             undefined
 *   ...Source1Color               15    (no enumerator)             undefined
 *   ...OneMinusSource1Color       16    (no enumerator)             undefined
 *   ...Source1Alpha               17    PIPE_BLENDFACTOR_ZERO       no
 *   ...OneMinusSource1Alpha       18    INV_SRC_COLOR               no
 *
 * Two right, ten silently wrong, seven landing on no enumerator. And the one that
 * matters most is the fifth: CoreAnimation's destination factor is OneMinusSourceAlpha,
 * and a cast turns it into DST_COLOR -- the destination multiplied by ITSELF. On the home
 * screen that is a dark wash that deepens wherever two layers overlap, which is a picture
 * and not a failure.
 *
 * MTLBlendOperation against pipe_blend_func: Add 0, Subtract 1, ReverseSubtract 2, Min 3,
 * Max 4 on both sides, so this one IS the identity -- and it is written out for exactly
 * the reason compare_function_from_metal is. A cast would be a bet that two enumerations
 * nobody here controls stay aligned; a table of five lines is a statement that they are,
 * checkable by reading it.
 *
 * MTLColorWriteMask against Gallium's colormask, and this is the one a test is most
 * likely to pass with backwards. Metal's bits are Red = 1 << 3, Green = 1 << 2,
 * Blue = 1 << 1, Alpha = 1 << 0; Gallium's are PIPE_MASK_R 0x1, G 0x2, B 0x4, A 0x8
 * (src/util/format/u_formats.h). The nibble is REVERSED. Four of the sixteen masks are
 * palindromes and survive a cast -- None 0x0, All 0xf, green|blue 0x6, red|alpha 0x9 --
 * and the other twelve exchange red with alpha and green with blue. A pipeline asking to
 * write colour and not alpha (R|G|B, Metal's 0xe) would, cast, write alpha and not red.
 *
 * WHY EVERY REFUSAL BELOW IS WRITTEN HERE AND NOT LEFT TO THE DRIVER UNDERNEATH, which
 * is the same argument the vertex layout's refusals are made of and it was read in
 * freedreno's own source: fd_blend_factor (freedreno_util.c) ends
 *
 *     default:
 *        DBG("invalid blend factor: %x", factor);
 *        return 0;
 *
 * and 0 is FACTOR_ZERO. DBG is gated on a debug flag, so in an ordinary build a factor
 * freedreno does not recognise produces NO diagnostic and blends with zero -- the term
 * vanishes. fd6_blend.cc's blend_func does the same and its 0 is BLEND_DST_PLUS_SRC, so
 * an unrecognised EQUATION silently becomes Add. softpipe's four factor switches end in
 * a bare `assert(0 && "invalid rgb src factor")`, which is nothing at all in a release
 * build. Neither back end will ever tell anyone; this library has to.
 *
 * `dither` is deliberately left at 0, and that is not a default being accepted: GL's
 * GL_DITHER is on by default and Mesa's state tracker sets the bit, a6xx honours it
 * (A6XX_RB_DITHER_CNTL, DITHER_ALWAYS, in fd6_blend.cc) and softpipe ignores it
 * entirely. Metal has no dither control, so there is nothing to carry -- and a bit set
 * here would make the phone's bytes differ from this machine's for no reason anyone
 * asked for.
 *
 * WHERE THESE NUMBERS COME FROM, and it is two sources that do not share a copy:
 *
 *   1. Apple's own MTLRenderPipeline.h for this release, which is on the build machine
 *      and not in this tree. userland/src/redwoodmetal.m compiles against it and
 *      _Static_asserts every value this table assumes, so a disagreement is a BUILD
 *      FAILURE of the driver rather than a wrong picture. (The same declarations are
 *      byte for byte identical in every iOS SDK from 10.3 to 16.5 and in macOS 13.3's,
 *      which is six copies agreeing.)
 *   2. Metal.framework's own code on the DEVICE, which carries the numbering as data:
 *      MTLBlendFactorString (0x181b08730) bounds its argument at 18 and indexes a table
 *      of nineteen CFStrings at 0x1d59dbe18, in the order this table has them;
 *      MTLBlendOperation's is five entries at 0x1d59dbeb0; and
 *      MTLColorWriteMaskString (0x181b08754) does not use a table at all -- it tests
 *      bit 3 for "R", bit 2 for "G", bit 1 for "B" and bit 0 for "A", which IS the
 *      reversal, read out of the framework that defines it.
 *
 * Neither source is this library's reading of the other, and the second one is what the
 * phone actually runs. blend_tables_are_shaped_right below is a third kind of check and
 * not a third source: it asserts the shape of each table -- the length, the one-minus
 * pairing, the bit reversal -- at every pipeline creation, so a row edited by hand
 * cannot quietly go missing.
 */

/*
 * THE SHAPE OF THE TWO STRUCTS THE METAL DRIVER TYPES OUT BY HAND, stated here as
 * numbers so that an edit to one side alone fails to build on that side.
 *
 * The same four numbers are asserted in userland/src/redwoodmetal.m against ITS
 * definitions. Neither file can see the other's structs, so this is not a comparison --
 * it is two independent statements of one agreement, which is the most a hand-copied
 * struct admits of. This port has paid twice for getting it wrong: a primitive type that
 * arrived as 1871292816, and struct air_resource growing by eight bytes so that every
 * resource after the first was read eight bytes early.
 *
 * The OFFSETS are asserted as well as the sizes, and that is the point: the discipline
 * is that a new field goes on the END, and a field inserted in the middle keeps the size
 * while moving everything after it -- which is the failure that leaves no trace. The
 * blend state took rwa_render_shape from 792 bytes to 1052 (260 bytes at offset 792,
 * nothing above it moved) and rwa_render_info from 108 to 116 (8 bytes at offset 108).
 */
static_assert(sizeof(struct rwa_color_blend) == 32 &&
                 sizeof(struct rwa_render_shape) == 1052 &&
                 offsetof(struct rwa_render_shape, vertex_attribute) == 48 &&
                 offsetof(struct rwa_render_shape, vertex_layout) == 420 &&
                 offsetof(struct rwa_render_shape, color_blend) == 792 &&
                 offsetof(struct rwa_render_shape, color_blend_count) == 1048,
              "struct rwa_render_shape is not the shape redwoodmetal.m asserts: a field "
              "was added in the middle, or only one of the two copies was rebuilt");
static_assert(sizeof(struct rwa_render_info) == 116 &&
                 offsetof(struct rwa_render_info, vertex_argbuf_mask) == 100 &&
                 offsetof(struct rwa_render_info, blend_enabled_mask) == 108,
              "struct rwa_render_info is not the shape redwoodmetal.m asserts, and this "
              "one the LIBRARY writes into: a driver with a shorter one is overrun");

/* MTLBlendFactor, spelled out so a refusal names what the caller passed rather than
 * printing a number at them. */
static const char *
blend_factor_name(unsigned f)
{
   static const char *const names[] = {
      "MTLBlendFactorZero", "MTLBlendFactorOne",
      "MTLBlendFactorSourceColor", "MTLBlendFactorOneMinusSourceColor",
      "MTLBlendFactorSourceAlpha", "MTLBlendFactorOneMinusSourceAlpha",
      "MTLBlendFactorDestinationColor", "MTLBlendFactorOneMinusDestinationColor",
      "MTLBlendFactorDestinationAlpha", "MTLBlendFactorOneMinusDestinationAlpha",
      "MTLBlendFactorSourceAlphaSaturated",
      "MTLBlendFactorBlendColor", "MTLBlendFactorOneMinusBlendColor",
      "MTLBlendFactorBlendAlpha", "MTLBlendFactorOneMinusBlendAlpha",
      "MTLBlendFactorSource1Color", "MTLBlendFactorOneMinusSource1Color",
      "MTLBlendFactorSource1Alpha", "MTLBlendFactorOneMinusSource1Alpha",
   };
   return f < ARRAY_SIZE(names) ? names[f] : NULL;
}

static const char *
blend_operation_name(unsigned op)
{
   static const char *const names[] = {
      "MTLBlendOperationAdd", "MTLBlendOperationSubtract",
      "MTLBlendOperationReverseSubtract", "MTLBlendOperationMin",
      "MTLBlendOperationMax",
   };
   return op < ARRAY_SIZE(names) ? names[op] : NULL;
}

/* The factors this library cannot serve, and WHY each one -- the reason differs, and
 * "unsupported" would hide which of the two it is. Returns NULL for a factor that is
 * served. */
static const char *
blend_factor_refusal(unsigned f)
{
   /* (The K40's) Metal's BLEND COLOUR factors (11 to 14) are served now: the colour is
    * encoder state, and it rides in rwa_draw.blend_color to one set_blend_color a draw --
    * the one float[4] and one call this refusal said it would take.
    */
   if (f >= 15 && f <= 18)
      /* Deliberately short: `why` is 512 bytes here and in the driver, and the prefix
       * naming the field takes some of it, so a longer sentence would arrive truncated
       * -- which is how a refusal stops being evidence. The argument in full is in
       * air_metal.h's refusal list.
       */
      return "one of Metal's SOURCE 1 factors: dual-source blending reads a SECOND "
             "fragment output at [[color(0), index(1)]], and neither this contract nor "
             "this frontend carries one -- air_shader_info has one colour per target and "
             "names no index. The gap is this library's, not a6xx's: freedreno reports "
             "one dual-source target";
   return NULL;
}

/*
 * (2026-12-10, W10 P4.7) MTLBlendFactorSourceAlphaSaturated AS AN ALPHA FACTOR: what to do with it.
 *
 * What the two specifications say, read again (the comment in blend_factor_from_metal had Metal's half wrong):
 *   - Metal: Apple's reference for MTLBlendFactor.sourceAlphaSaturated says "F(rgb) = min(Source.a, 1 - Dest.a)"
 *     and "F(a) = 1" (developer.apple.com, documentation/metal/mtlblendfactor/sourcealphasaturated).
 *   - GL (4.6, table 17.2), Vulkan (VK_BLEND_FACTOR_SRC_ALPHA_SATURATE), D3D (SRC_ALPHA_SAT) and WebGPU
 *     ("src-alpha-saturated"): (f, f, f, 1) with f = min(As, 1 - Ad). Gallium's PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE is
 *     GL's, and softpipe's alpha case is "multiply alpha by 1.0" (sp_quad_blend.c).
 * So every specification agrees: the alpha factor is 1. What was never measured is the BLENDER: a6xx is given
 * Gallium's factor as it is (fd_blend_factor -> FACTOR_SRC_ALPHA_SATURATE, 16 in adreno_common.xml, written into
 * A6XX_RB_MRT_BLEND_CONTROL's ALPHA_SRC_FACTOR / ALPHA_DEST_FACTOR by fd6_blend.cc with no fix-up), and turnip does
 * the same for Vulkan (tu6_blend_factor, tu_pipeline.cc) -- both conformant drivers on a6xx, whose conformance suites
 * want 1 for the alpha factor -- while a2xx needed the fix-up (fd2_blend.c: "hardware doesn't support
 * SRC_ALPHA_SATURATE for alpha, but it is equivalent to ONE"). Nobody has read what the A650 itself gives.
 *
 *   0 (the default): refused by the field's name, as before;
 *   1 boot-arg metal_blend_probe=1 (HAKIOS_METAL_BLEND_PROBE=1 in a host build): a DIAGNOSTIC -- built with Gallium's
 *     PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE as it is, so the A650's blender decides, and each such pipeline says so on
 *     the console; System Check's pix.draw.blend.saturate_probe reads the alpha it gives (0.75 for Metal's reading,
 *     0.375 for min(As, 1 - Ad): work/out/w10/pix-blend-probe.md);
 *   2 boot-arg metal_blend_satalpha=1 (HAKIOS_METAL_BLEND_SATALPHA=1): PIPE_BLENDFACTOR_ONE, which IS Metal's
 *     definition of the alpha factor, whatever the blender does with FACTOR_SRC_ALPHA_SATURATE. Said once a process.
 * Both set: 2 (the probe has nothing to read then). Asked once.
 */
static unsigned
blend_satalpha_mode(void)
{
   static int mode = -1;
   if (mode < 0) {
      const char *p = getenv("HAKIOS_METAL_BLEND_PROBE"), *s = getenv("HAKIOS_METAL_BLEND_SATALPHA");
      bool probe = p != NULL && p[0] == '1', sat = s != NULL && s[0] == '1';
#ifdef __APPLE__
      char args[1100] = "";
      size_t len = sizeof(args) - 1;
      /* (12-10) satalpha is a DEFAULT on the phone now (pix.draw.blend.saturate exact; Pixels 444/0/0):
       * metal_blend_satalpha=0 turns it off (the probe then shows the factor as-is) */
      if (s == NULL)
         sat = true;
      if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0) {
         probe = probe || strstr(args, "metal_blend_probe=1") != NULL;
         if (s == NULL)
            for (const char *at = strstr(args, "metal_blend_satalpha=0"); at; at = strstr(at + 1, "metal_blend_satalpha=0"))
               if ((at == args || at[-1] == ' ') && (at[22] == '\0' || at[22] == ' '))
                  sat = false;
      }
#endif
      mode = sat ? 2 : probe ? 1 : 0;
   }
   return (unsigned)mode;
}

/*
 * MTLBlendFactor as pipe_blendfactor. The table above says what a cast would have done
 * with each row. `sat_alpha` (may be NULL): set to blend_satalpha_mode() when an alpha
 * factor of SourceAlphaSaturated was served under one of its switches.
 */
static bool
blend_factor_from_metal(unsigned f, bool alpha_channel, unsigned *out, const char *what,
                        char *why, size_t why_size, unsigned *sat_alpha)
{
   static const unsigned factor[] = {
      PIPE_BLENDFACTOR_ZERO,               /* MTLBlendFactorZero                     0 */
      PIPE_BLENDFACTOR_ONE,                /* ...One                                 1 */
      PIPE_BLENDFACTOR_SRC_COLOR,          /* ...SourceColor                         2 */
      PIPE_BLENDFACTOR_INV_SRC_COLOR,      /* ...OneMinusSourceColor                 3 */
      PIPE_BLENDFACTOR_SRC_ALPHA,          /* ...SourceAlpha                         4 */
      PIPE_BLENDFACTOR_INV_SRC_ALPHA,      /* ...OneMinusSourceAlpha                 5 */
      PIPE_BLENDFACTOR_DST_COLOR,          /* ...DestinationColor                    6 */
      PIPE_BLENDFACTOR_INV_DST_COLOR,      /* ...OneMinusDestinationColor            7 */
      PIPE_BLENDFACTOR_DST_ALPHA,          /* ...DestinationAlpha                    8 */
      PIPE_BLENDFACTOR_INV_DST_ALPHA,      /* ...OneMinusDestinationAlpha            9 */
      PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE, /* ...SourceAlphaSaturated               10 */
      PIPE_BLENDFACTOR_CONST_COLOR,        /* ...BlendColor            11  REFUSED, above */
      PIPE_BLENDFACTOR_INV_CONST_COLOR,    /* ...OneMinusBlendColor    12  REFUSED */
      PIPE_BLENDFACTOR_CONST_ALPHA,        /* ...BlendAlpha            13  REFUSED */
      PIPE_BLENDFACTOR_INV_CONST_ALPHA,    /* ...OneMinusBlendAlpha    14  REFUSED */
      PIPE_BLENDFACTOR_SRC1_COLOR,         /* ...Source1Color          15  REFUSED */
      PIPE_BLENDFACTOR_INV_SRC1_COLOR,     /* ...OneMinusSource1Color  16  REFUSED */
      PIPE_BLENDFACTOR_SRC1_ALPHA,         /* ...Source1Alpha          17  REFUSED */
      PIPE_BLENDFACTOR_INV_SRC1_ALPHA,     /* ...OneMinusSource1Alpha  18  REFUSED */
   };
   if (f >= ARRAY_SIZE(factor)) {
      say(why, why_size, "%s is %u, which is not one of MTLBlendFactor's nineteen values",
          what, f);
      return false;
   }
   const char *no = blend_factor_refusal(f);
   if (no) {
      say(why, why_size, "%s is %s, %s", what, blend_factor_name(f), no);
      return false;
   }
   /*
    * MTLBlendFactorSourceAlphaSaturated AS AN ALPHA FACTOR, a narrow refusal by default. For the three colour
    * channels the factor is min(As, 1 - Ad) everywhere and is served. For the ALPHA channel (corrected 2026-12-10,
    * W10 P4.7: this comment said Metal's equation gives min(As, 1 - Ad) for all four channels, and Apple's reference
    * says F(a) = 1) Metal, GL, Vulkan and D3D all define the factor as 1 -- softpipe implements that ("multiply alpha
    * by 1.0", sp_quad_blend.c), and a6xx is handed FACTOR_SRC_ALPHA_SATURATE with no fix-up (fd_blend_factor,
    * fd6_blend.cc) where freedreno's a2xx needed one (fd2_blend.c: "equivalent to ONE"). What the A650's blender
    * gives for it has not been read on the phone, so the default still refuses rather than hand a number the next
    * composite reads to a blender nobody measured; blend_satalpha_mode above has the probe and the fix.
    */
   if (alpha_channel && f == 10 /* MTLBlendFactorSourceAlphaSaturated */) {
      unsigned mode = blend_satalpha_mode();

      if (mode == 0) {
         say(why, why_size, "%s is MTLBlendFactorSourceAlphaSaturated: Metal (like GL and "
                            "Vulkan) defines its ALPHA factor as 1, and what the A650's "
                            "blender gives for it has not been measured -- served for the "
                            "RGB factors only. metal_blend_satalpha=1 serves it as One "
                            "(Metal's definition); metal_blend_probe=1 builds it as it is, "
                            "to read the hardware", what);
         return false;
      }
      if (sat_alpha)
         *sat_alpha = mode;
      *out = mode == 2 ? PIPE_BLENDFACTOR_ONE : PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE;
      return true;
   }
   *out = factor[f];
   return true;
}

/*
 * MTLBlendOperation as pipe_blend_func. The identity, written out rather than cast.
 */
static bool
blend_operation_from_metal(unsigned op, unsigned *out, const char *what, char *why,
                           size_t why_size)
{
   static const unsigned func[] = {
      PIPE_BLEND_ADD,              /* MTLBlendOperationAdd             0 */
      PIPE_BLEND_SUBTRACT,         /* ...Subtract                      1 */
      PIPE_BLEND_REVERSE_SUBTRACT, /* ...ReverseSubtract               2 */
      PIPE_BLEND_MIN,              /* ...Min                           3 */
      PIPE_BLEND_MAX,              /* ...Max                           4 */
   };
   if (op >= ARRAY_SIZE(func)) {
      say(why, why_size, "%s is %u, which is not one of MTLBlendOperation's five values",
          what, op);
      return false;
   }
   *out = func[op];
   return true;
}

/*
 * MTLColorWriteMask as Gallium's colormask: FOUR BITS IN THE OTHER ORDER.
 *
 * Written as a table over all sixteen masks and not as four shifts, so that what it does
 * can be read rather than worked out -- and so that the four palindromes (0x0, 0x6, 0x9,
 * 0xf), which are the masks a cast gets right and therefore the masks a careless test
 * would be built out of, are visible as the exceptions they are.
 */
static bool
color_write_mask_from_metal(unsigned m, unsigned *out, const char *what, char *why,
                            size_t why_size)
{
   static const unsigned mask[16] = {
      /* Metal 0x0 None        */ 0,
      /* Metal 0x1 A           */ PIPE_MASK_A,
      /* Metal 0x2 B           */ PIPE_MASK_B,
      /* Metal 0x3 B|A         */ PIPE_MASK_B | PIPE_MASK_A,
      /* Metal 0x4 G           */ PIPE_MASK_G,
      /* Metal 0x5 G|A         */ PIPE_MASK_G | PIPE_MASK_A,
      /* Metal 0x6 G|B         */ PIPE_MASK_G | PIPE_MASK_B,
      /* Metal 0x7 G|B|A       */ PIPE_MASK_G | PIPE_MASK_B | PIPE_MASK_A,
      /* Metal 0x8 R           */ PIPE_MASK_R,
      /* Metal 0x9 R|A         */ PIPE_MASK_R | PIPE_MASK_A,
      /* Metal 0xa R|B         */ PIPE_MASK_R | PIPE_MASK_B,
      /* Metal 0xb R|B|A       */ PIPE_MASK_R | PIPE_MASK_B | PIPE_MASK_A,
      /* Metal 0xc R|G         */ PIPE_MASK_R | PIPE_MASK_G,
      /* Metal 0xd R|G|A       */ PIPE_MASK_R | PIPE_MASK_G | PIPE_MASK_A,
      /* Metal 0xe R|G|B       */ PIPE_MASK_R | PIPE_MASK_G | PIPE_MASK_B,
      /* Metal 0xf All         */ PIPE_MASK_RGBA,
   };
   if (m > 0xf) {
      say(why, why_size, "%s is 0x%x, and MTLColorWriteMask is four bits "
                         "(MTLColorWriteMaskAll is 0xf)", what, m);
      return false;
   }
   *out = mask[m];
   return true;
}

/*
 * The three tables' own shape, asserted at run time rather than trusted.
 *
 * Every claim here is about THIS file and is decidable here, which is what makes it
 * worth the cycles: the factor table has one row per Metal value, each one-minus row is
 * its plain row with Gallium's invert bit set, the operation table is the identity, and
 * the mask table is the bit-reversal of its index. A row deleted, duplicated or
 * transposed by hand breaks one of those, and the library then refuses to open a device
 * at all instead of drawing with a table nobody checked.
 *
 * It does NOT check that Apple's numbering is what the left column says. Nothing on this
 * machine can: see the comment at the top of this section for how that half is
 * corroborated.
 */
static bool
blend_tables_are_shaped_right(char *why, size_t why_size)
{
   unsigned plain, inverted, got;
   char ignored[8];

   /* nineteen factors, and the one-minus of each plain factor is the plain one with
    * Gallium's invert bit set. Metal pairs them adjacently from One onwards: 1/0 is
    * One/Zero (Zero IS the one-minus of One in Gallium's construction), then 2/3, 4/5,
    * 6/7, 8/9.
    */
   static const unsigned pair[][2] = { { 1, 0 }, { 2, 3 }, { 4, 5 }, { 6, 7 }, { 8, 9 } };
   for (unsigned i = 0; i < ARRAY_SIZE(pair); i++) {
      if (!blend_factor_from_metal(pair[i][0], false, &plain, "", ignored,
                                   sizeof(ignored), NULL) ||
          !blend_factor_from_metal(pair[i][1], false, &inverted, "", ignored,
                                   sizeof(ignored), NULL) ||
          (plain | PIPE_BLENDFACTOR_INVERT_BIT) != inverted ||
          util_blendfactor_is_inverted((enum pipe_blendfactor)plain) ||
          !util_blendfactor_is_inverted((enum pipe_blendfactor)inverted)) {
         say(why, why_size, "the blend factor table is wrong: MTLBlendFactor %u and %u "
                            "are not a factor and its one-minus form", pair[i][0],
             pair[i][1]);
         return false;
      }
   }
   if (blend_factor_from_metal(19, false, &plain, "", ignored, sizeof(ignored), NULL) ||
       !blend_factor_name(18) || blend_factor_name(19)) {
      say(why, why_size, "the blend factor table is not nineteen values wide");
      return false;
   }
   /* the five operations, the identity */
   for (unsigned op = 0; op < 5; op++) {
      if (!blend_operation_from_metal(op, &got, "", ignored, sizeof(ignored)) ||
          got != op || !blend_operation_name(op)) {
         say(why, why_size, "the blend operation table is wrong at MTLBlendOperation %u",
             op);
         return false;
      }
   }
   if (blend_operation_from_metal(5, &got, "", ignored, sizeof(ignored)) ||
       blend_operation_name(5)) {
      say(why, why_size, "the blend operation table is not five values wide");
      return false;
   }
   /* and the write mask: the reversal of the nibble, every one of the sixteen */
   for (unsigned m = 0; m <= 0xf; m++) {
      unsigned want = ((m & 0x8) ? PIPE_MASK_R : 0) | ((m & 0x4) ? PIPE_MASK_G : 0) |
                      ((m & 0x2) ? PIPE_MASK_B : 0) | ((m & 0x1) ? PIPE_MASK_A : 0);
      if (!color_write_mask_from_metal(m, &got, "", ignored, sizeof(ignored)) ||
          got != want) {
         say(why, why_size, "the colour write mask table is wrong at MTLColorWriteMask "
                            "0x%x: it gives 0x%x where the reversal of the nibble is "
                            "0x%x", m, got, want);
         return false;
      }
   }
   if (color_write_mask_from_metal(0x10, &got, "", ignored, sizeof(ignored))) {
      say(why, why_size, "the colour write mask table accepts a fifth bit");
      return false;
   }
   return true;
}

/* Whether two mapped attachments ask for the same thing, which is what decides whether
 * independent blending has to be turned on (and therefore whether a screen without it
 * can serve this pipeline at all). */
static bool
rt_blend_equal(const struct pipe_rt_blend_state *a, const struct pipe_rt_blend_state *b)
{
   return a->blend_enable == b->blend_enable && a->rgb_func == b->rgb_func &&
          a->rgb_src_factor == b->rgb_src_factor &&
          a->rgb_dst_factor == b->rgb_dst_factor && a->alpha_func == b->alpha_func &&
          a->alpha_src_factor == b->alpha_src_factor &&
          a->alpha_dst_factor == b->alpha_dst_factor && a->colormask == b->colormask;
}

/*
 * THE WHOLE BLEND STATE, from the shape's `color_blend[]` to one pipe_blend_state.
 *
 * `color_blend_count` of 0 is a shape that carries no blend state, and it produces
 * EXACTLY what this library made before these fields existed:
 * `{ .rt[0].colormask = PIPE_MASK_RGBA }`. Every draw of the corpus, every pixel-compared
 * fragment shader and every one of air_metal_test's own designated initialisers is that
 * case, so the proven path is not merely preserved, it is the same struct.
 */
/* (W10 P4.7) `satalpha`: bit 2i set when attachment i's sourceAlphaBlendFactor, bit 2i + 1 when its
 * destinationAlphaBlendFactor, is SourceAlphaSaturated served under metal_blend_probe / metal_blend_satalpha */
static bool
blend_state_from_metal(const struct rwa_render_shape *shape, struct pipe_screen *screen,
                       struct pipe_blend_state *out, unsigned *enabled_mask,
                       unsigned *write_masks, unsigned *satalpha, char *why, size_t why_size)
{
   *out = (struct pipe_blend_state){ .rt[0].colormask = PIPE_MASK_RGBA };
   *enabled_mask = 0;
   *write_masks = 0;
   *satalpha = 0;

   if (shape->color_blend_count == 0) {
      /* The state every draw before now used, and the mask reported for it is the
       * PIPE_MASK_RGBA actually programmed on render target 0 -- which governs them all
       * with independent blending off.
       */
      for (unsigned i = 0; i < shape->color_count && i < 8; i++)
         *write_masks |= PIPE_MASK_RGBA << (4 * i);
      return true;
   }
   if (shape->color_blend_count < shape->color_count) {
      say(why, why_size, "this pipeline has %u colour attachment%s and blend state for "
                         "only %u: the attachment%s after that would silently draw with "
                         "blending off and all four channels written, which is what a "
                         "struct filled in only as far as the caller cared about looks "
                         "like", shape->color_count, shape->color_count == 1 ? "" : "s",
          shape->color_blend_count, shape->color_count - shape->color_blend_count == 1
                                       ? "" : "s");
      return false;
   }
   if (shape->color_blend_count > 8) {
      say(why, why_size, "blend state for %u colour attachments, and Metal's descriptor "
                         "has eight", shape->color_blend_count);
      return false;
   }

   out->max_rt = shape->color_count ? shape->color_count - 1 : 0;

   for (unsigned i = 0; i < shape->color_count; i++) {
      const struct rwa_color_blend *b = &shape->color_blend[i];
      struct pipe_rt_blend_state *rt = &out->rt[i];
      char what[160];
      unsigned v;

      snprintf(what, sizeof(what), "colour attachment %u's writeMask", i);
      if (!color_write_mask_from_metal(b->write_mask, &v, what, why, why_size))
         return false;
      rt->colormask = v;
      *write_masks |= v << (4 * i);

      if (!b->blending_enabled) {
         /*
          * AND NOTHING ELSE OF THIS ENTRY IS READ, which is Metal's own rule -- with
          * blending disabled the source replaces the destination and the factors and
          * operations are not consulted -- and on this device it is also the difference
          * between a correct home screen and a doubly blended one.
          *
          * 504 of the 1079 pipelines in this device's own CoreAnimation archive blend
          * INSIDE THE FRAGMENT SHADER and leave this descriptor untouched, at Apple's
          * defaults: source factor One, write mask 0xf, both operations Add. Every one of
          * those fields is non-zero, so any rule of the form "some field is set,
          * therefore this descriptor means to blend" would enable the blender for all
          * 504 and blend them twice. `blendingEnabled` is the only field that says so,
          * and a refusal over a factor such a pipeline was never going to use would
          * refuse a perfectly legal one.
          */
         rt->blend_enable = 0;
         continue;
      }

      /*
       * Blending on an integer attachment has no meaning, and NOTHING BELOW THIS LINE
       * would say so. Metal forbids it, GL and Vulkan forbid it, and in Mesa the refusal
       * lives in the GL state tracker (st_atom_blend.c skips blend_enable for a draw
       * buffer in _IntegerDrawBuffers) -- which this library does not go through.
       * freedreno excludes pure-integer formats from PIPE_BIND_BLENDABLE as a
       * CAPABILITY (fd6_screen.cc) and then programs the blender with whatever it is
       * given; softpipe has no integer guard in sp_quad_blend.c at all and would
       * reinterpret the integer bit patterns as floats. So the sentence has to be
       * written here, with the format named.
       */
      const struct rwa_pixel_format *pf = pixel_format(shape->color_format[i]);
      if (pf && util_format_is_pure_integer(pf->pipe)) {
         say(why, why_size, "colour attachment %u is %s and this pipeline enables "
                            "blending on it: a blend equation over integers has no "
                            "defined meaning in Metal, in GL or in Vulkan", i, pf->name);
         return false;
      }

      rt->blend_enable = 1;
      *enabled_mask |= 1u << i;

      snprintf(what, sizeof(what), "colour attachment %u's rgbBlendOperation", i);
      if (!blend_operation_from_metal(b->rgb_blend_operation, &v, what, why, why_size))
         return false;
      rt->rgb_func = v;
      snprintf(what, sizeof(what), "colour attachment %u's alphaBlendOperation", i);
      if (!blend_operation_from_metal(b->alpha_blend_operation, &v, what, why, why_size))
         return false;
      rt->alpha_func = v;

      snprintf(what, sizeof(what), "colour attachment %u's sourceRGBBlendFactor", i);
      if (!blend_factor_from_metal(b->source_rgb_blend_factor, false, &v, what, why,
                                   why_size, NULL))
         return false;
      rt->rgb_src_factor = v;
      snprintf(what, sizeof(what), "colour attachment %u's destinationRGBBlendFactor", i);
      if (!blend_factor_from_metal(b->destination_rgb_blend_factor, false, &v, what, why,
                                   why_size, NULL))
         return false;
      rt->rgb_dst_factor = v;
      unsigned sat_src = 0, sat_dst = 0;
      snprintf(what, sizeof(what), "colour attachment %u's sourceAlphaBlendFactor", i);
      if (!blend_factor_from_metal(b->source_alpha_blend_factor, true, &v, what, why,
                                   why_size, &sat_src))
         return false;
      rt->alpha_src_factor = v;
      snprintf(what, sizeof(what), "colour attachment %u's destinationAlphaBlendFactor",
               i);
      if (!blend_factor_from_metal(b->destination_alpha_blend_factor, true, &v, what, why,
                                   why_size, &sat_dst))
         return false;
      rt->alpha_dst_factor = v;
      *satalpha |= (sat_src ? 1u : 0u) << (2 * i) | (sat_dst ? 1u : 0u) << (2 * i + 1);

      /*
       * MIN AND MAX WITH A FACTOR OTHER THAN ONE, refused by name, and this is the one
       * refusal here that is about a disagreement between the two SPECIFICATIONS rather
       * than about something missing.
       *
       * Metal writes one equation for every operation -- source times its factor OP
       * destination times its factor -- so under Metal's own reading
       * MTLBlendOperationMin with a source factor of SourceAlpha takes the minimum of
       * the SCALED terms. GL does not: it defines MIN and MAX as min(Cs, Cd) and
       * max(Cs, Cd) with the factors IGNORED.
       *
       * Gallium's own convention is GL's, and it is enforced NOWHERE BELOW THE STATE
       * TRACKER: st_atom_blend.c rewrites both factors to PIPE_BLENDFACTOR_ONE when the
       * equation is GL_MIN or GL_MAX ("Min/max are special"), and that is the only place
       * it happens. Below it the two back ends behind this library do different things
       * with a factor that survives -- softpipe multiplies into source[] and
       * blend_dest[] and THEN takes the minimum (sp_quad_blend.c), while fd6_blend.cc
       * writes the factors into A6XX_RB_MRT_BLEND_CONTROL beside the MIN opcode without
       * inspecting them, so what the Adreno's blender does with a scaled minimum is not
       * readable from here at all.
       *
       * One is the identity under both readings, so every Min or Max that asks for One
       * and One is served and is the only form anything real uses (it is how a
       * maximum-blend is written). Anything else is refused with the field named,
       * because the alternative is a picture that is right on one back end and wrong on
       * the other, with no way to tell from the picture which.
       */
      for (unsigned half = 0; half < 2; half++) {
         unsigned op = half ? rt->alpha_func : rt->rgb_func;
         unsigned sf = half ? rt->alpha_src_factor : rt->rgb_src_factor;
         unsigned df = half ? rt->alpha_dst_factor : rt->rgb_dst_factor;
         unsigned msf = half ? b->source_alpha_blend_factor : b->source_rgb_blend_factor;
         unsigned mdf = half ? b->destination_alpha_blend_factor
                             : b->destination_rgb_blend_factor;

         if ((op != PIPE_BLEND_MIN && op != PIPE_BLEND_MAX) ||
             (sf == PIPE_BLENDFACTOR_ONE && df == PIPE_BLENDFACTOR_ONE))
            continue;
         say(why, why_size, "colour attachment %u's %sBlendOperation is %s and its "
                            "factors are %s and %s: Metal's equation multiplies by the "
                            "factors and then takes the minimum or maximum, GL ignores "
                            "the factors for these two operations entirely, and the two "
                            "readings differ unless both factors are "
                            "MTLBlendFactorOne -- which is served, and is the only form "
                            "a maximum-blend is written in", i,
             half ? "alpha" : "rgb",
             blend_operation_name(half ? b->alpha_blend_operation
                                       : b->rgb_blend_operation),
             blend_factor_name(msf), blend_factor_name(mdf));
         return false;
      }

      /*
       * A format with no alpha channel, and this is a FIX-UP rather than a refusal
       * because both APIs agree on what it means: an attachment that stores no alpha
       * reads as alpha = 1 on the destination side. Gallium has the conversion by name
       * (util_blend_dst_alpha_to_one, src/util/blend.h: DST_ALPHA becomes ONE and
       * INV_DST_ALPHA becomes ZERO) and it is applied here, where the format is known,
       * rather than left to a driver that may or may not do it -- on a surface with no
       * alpha the undisturbed factor reads whatever the hardware keeps in those bits,
       * which on an RGBX surface is not 1 and not reliably 0 either.
       */
      if (pf && !util_format_has_alpha(pf->pipe)) {
         rt->rgb_dst_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->rgb_dst_factor);
         rt->rgb_src_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->rgb_src_factor);
         rt->alpha_dst_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->alpha_dst_factor);
         rt->alpha_src_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->alpha_src_factor);
      }
   }

   /*
    * Independent blending, which Gallium does not merely allow but REQUIRES to be
    * declared: with independent_blend_enable clear, rt[0] governs every attachment and
    * rt[1..] are not read at all. So a pipeline whose attachments differ needs the bit,
    * and a screen without the capability has to be told no by name -- the alternative is
    * the second attachment silently taking the first one's equation.
    */
   bool differ = false;
   for (unsigned i = 1; i < shape->color_count; i++)
      differ = differ || !rt_blend_equal(&out->rt[i], &out->rt[0]);
   if (differ) {
      bool enable = screen->caps.indep_blend_enable;
      bool func = screen->caps.indep_blend_func;
      if (!enable || !func) {
         say(why, why_size, "this pipeline's %u colour attachments do not all ask for "
                            "the same blend state, and %s reports %s: with independent "
                            "blending off Gallium reads render target 0's state for "
                            "every attachment, so the others would silently blend with "
                            "the first one's equation", shape->color_count,
             screen->get_name(screen),
             !enable ? "no independent blend enable at all"
                     : "independent enables but a single blend equation");
         return false;
      }
      out->independent_blend_enable = 1;
   }
   return true;
}

/* (the K40's, 11-17) FNV-1a of a stage module's bitcode and entry point */
static uint64_t
module_hash(const void *bitcode, size_t size, const char *entry)
{
   uint64_t h = 14695981039346656037ull;
   for (size_t i = 0; i < size; i++)
      h = (h ^ ((const uint8_t *)bitcode)[i]) * 1099511628211ull;
   for (const char *p = entry; p && *p; p++)
      h = (h ^ (uint8_t)*p) * 1099511628211ull;
   return h;
}

/*
 * (the K40's, 11-18) THE TRANSLATION CACHE ON DISK. ir3's disk cache already spares an application's next launch in the
 * boot its shader compiles; what was left of making a pipeline was translating its AIR again -- Flutter Check's second
 * launch, 0.57 ms of its 1.05 ms a pipeline (round b91: 38 of its 70 ms for 67 pipelines). A translation (NIR + info,
 * air_serialize.c) is kept as a file of its own -- the SHA-1 of the module's bytes, its entry point, the options that
 * change what the translator makes and the device's kind -- in MESA_SHADER_CACHE_DIR (the app's Library/Caches, set
 * by alioth_metal.m; mesa_cache=0 has none) under hakios-air-STAMP, STAMP this library's own file time (the same as
 * ir3's, ir3-disk-cache-darwin.patch): a new build never reads an old one's. HAKIOS_AIR_DISK=0 (boot-arg
 * metal_air_disk=0): none. air2nir --roundtrip checks the blob against a fresh translation; 4119 of the corpus's
 * translations came back identical (11-18).
 *
 * NOT Mesa's disk cache, which the first try used (cd1e312, round b98): its default store is one database whose every
 * read and write takes a mutex and an exclusive flock, part file by part file, shared with ir3's own -- a cold launch's
 * 75 misses and puts made Flutter Check's first launch's pipelines 400 ms instead of 134-167 (b82-b97), for 12 ms saved
 * on each later one. A file a translation: a miss is one failed open; a put a write to a file of its own and a rename,
 * so a reader sees a whole file or none. A header with the length and a CRC-32 of the blob all the same. At most 4096
 * puts a process.
 */
#define XLAT_FILE_MAGIC 0x43524941u     /* "AIRC" */
static char xlat_dir[1024];             /* "" when there is no cache */
static uint64_t xlat_disk_counts[3];    /* found, not found, ns taking the found ones out */
static unsigned xlat_disk_puts;

static void
xlat_disk_open(void)
{
   const char *e = getenv("HAKIOS_AIR_DISK"), *base = getenv("MESA_SHADER_CACHE_DIR");
   /* Keep rollback runs from reading or populating the default translation cache. */
   const char *srgb = getenv("HAKIOS_AIR_PACK_SRGB");
   const char *sub = getenv("HAKIOS_AIR_ATOMIC_SUB");
   if ((srgb && srgb[0] == '0') || (sub && sub[0] == '0'))
      return;
   const char *off = getenv("MESA_SHADER_CACHE_DISABLE");
   uint32_t t = 0;

   if ((e && e[0] == '0') || !base || !base[0] || (off && (off[0] == 't' || off[0] == '1')) ||
       !disk_cache_get_function_timestamp((void *)xlat_disk_open, &t))
      return;
   char dir[sizeof(xlat_dir)];
   if (snprintf(dir, sizeof(dir), "%s/hakios-air-%08x", base, t) >= (int)sizeof(dir))
      return;
   if ((mkdir(base, 0755) != 0 && errno != EEXIST) || (mkdir(dir, 0755) != 0 && errno != EEXIST))
      return;
   strlcpy(xlat_dir, dir, sizeof(xlat_dir));
}

static const char *
xlat_disk(void)
{
   static pthread_once_t once = PTHREAD_ONCE_INIT;
   pthread_once(&once, xlat_disk_open);
   return xlat_dir[0] ? xlat_dir : NULL;
}

/* the file's bytes after its header, malloc'd, when it is whole; NULL otherwise */
static void *
xlat_file_read(const char *path, size_t *size)
{
   int fd = open(path, O_RDONLY);
   if (fd < 0)
      return NULL;
   uint32_t head[3];
   void *data = NULL;
   if (read(fd, head, sizeof(head)) == (ssize_t)sizeof(head) && head[0] == XLAT_FILE_MAGIC && head[1] != 0 &&
       head[1] < (64u << 20) && (data = malloc(head[1])) != NULL) {
      if (read(fd, data, head[1]) != (ssize_t)head[1] || util_hash_crc32(data, head[1]) != head[2]) {
         free(data);
         data = NULL;
      } else {
         *size = head[1];
      }
   }
   close(fd);
   return data;
}

static void
xlat_file_write(const char *path, const void *data, size_t size)
{
   if (__atomic_fetch_add(&xlat_disk_puts, 1, __ATOMIC_RELAXED) >= 4096)
      return;
   char tmp[sizeof(xlat_dir) + 96];
   snprintf(tmp, sizeof(tmp), "%s.%d.%p.tmp", path, (int)getpid(), (void *)pthread_self());
   int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0644);
   if (fd < 0)
      return;
   const uint32_t head[3] = { XLAT_FILE_MAGIC, (uint32_t)size, util_hash_crc32(data, size) };
   bool ok = write(fd, head, sizeof(head)) == (ssize_t)sizeof(head) && write(fd, data, size) == (ssize_t)size;
   close(fd);
   if (!ok || rename(tmp, path) != 0)
      unlink(tmp);
}

/* air_to_nir through the cache on disk (above); without an info to fill, or with no cache, air_to_nir itself */
static nir_shader *
translate_disk(struct rwa_device *device, void *mem_ctx, const void *bitcode, size_t size, const char *entry,
               const struct air_to_nir_options *opts, struct air_shader_info *info, const char **error)
{
   const char *dir = info && opts ? xlat_disk() : NULL;
   char path[sizeof(xlat_dir) + 48];

   if (dir) {
      struct mesa_sha1 sha;
      uint8_t digest[SHA1_DIGEST_LENGTH];
      char hex[SHA1_DIGEST_STRING_LENGTH];
      const char *e = entry ? entry : "";
      const uint8_t flags[5] = { opts->module_constants, opts->grid_inputs, opts->library_wrapper, device->software,
                                 opts->specialize /* (2026-12-14, S2.5) */ };

      _mesa_sha1_init(&sha);
      _mesa_sha1_update(&sha, bitcode, size);
      _mesa_sha1_update(&sha, e, strlen(e) + 1);
      _mesa_sha1_update(&sha, flags, sizeof(flags));
      if (air_scalar_clip_enabled())
         _mesa_sha1_update(&sha, "scalar-clip", 11);
      if (air_integer_bits_enabled())
         _mesa_sha1_update(&sha, "integer-bits", 12);
      if (air_pointer_slots_enabled())   /* (11-27: only then, so every other key stays what it was) */
         _mesa_sha1_update(&sha, "ptr-slots", 9);
      if (air_fc_locations_enabled())    /* (12-06, metal_fc_locations=1: the same) */
         _mesa_sha1_update(&sha, "fc-locations", 12);
      if (air_split_locals_enabled())    /* (2026-12-21, metal_split_locals=1: the same) */
         _mesa_sha1_update(&sha, "split-locals", 12);
      if (air_fp_contract_enabled())     /* (2026-12-22, metal_fp_contract=1: the same) */
         _mesa_sha1_update(&sha, "fp-contract", 11);
      if (air_simd32_width()) {          /* (W10 P3.5, metal_simd32=1: the same, with the cluster's width) */
         char k[16];
         _mesa_sha1_update(&sha, k, (size_t)snprintf(k, sizeof(k), "simd32-%u", air_simd32_width()));
      }
      /* (2026-12-14, S2.5) a caller's own values (rwa_render_create_fc), field by field -- not the struct's bytes,
       * whose padding nobody writes; flags[0] already tells these from the module's own zeros */
      for (unsigned i = 0; !opts->module_constants && i < opts->num_constants; i++) {
         const uint64_t kv[2] = { opts->constants[i].index, opts->constants[i].bits };
         _mesa_sha1_update(&sha, kv, sizeof(kv));
      }
      _mesa_sha1_final(&sha, digest);
      _mesa_sha1_format(hex, digest);
      snprintf(path, sizeof(path), "%s/%s", dir, hex);

      uint64_t began = os_time_get_nano();
      size_t got = 0;
      void *data = xlat_file_read(path, &got);
      if (data) {
         nir_shader *nir = air_translation_deserialize(mem_ctx, device->nir_options, data, got, info);
         free(data);
         if (nir) {
            __atomic_fetch_add(&xlat_disk_counts[0], 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&xlat_disk_counts[2], os_time_get_nano() - began, __ATOMIC_RELAXED);
            if (error)
               *error = NULL;
            return nir;
         }
      }
      __atomic_fetch_add(&xlat_disk_counts[1], 1, __ATOMIC_RELAXED);
   }
   nir_shader *nir = air_to_nir(mem_ctx, bitcode, size, entry, opts, device->nir_options, info, error);
   if (nir && dir) {
      struct blob b;
      blob_init(&b);
      if (air_translation_serialize(&b, nir, info))
         xlat_file_write(path, b.data, b.size);
      blob_finish(&b);
   }
   return nir;
}

/* (the K40's, 11-18) air_metal.h */
void
rwa_translation_disk(uint64_t out[3])
{
   for (unsigned i = 0; i < 3; i++)
      out[i] = __atomic_exchange_n(&xlat_disk_counts[i], 0, __ATOMIC_RELAXED);
}

/*
 * (the K40's, 11-18) HAKIOS_AIR_DUMP=DIR (alioth_metal.m sets it to the app's temporary directory for boot-arg
 * metal_dump_air=1): every stage module a pipeline is made from, render or compute, written once a process to
 * DIR/air-ENTRY-HASH.bc, as it is handed to the translator. The point is the AIR the phone compiled at run time
 * (-newLibraryWithSource:: Map, System Check's own newer tests), which the PC never had: fetched, it goes straight into
 * the PC's air2nir and ir3_compiler (debug build, the same finalize as here), so a shader ir3 cannot take is found
 * there and not by an app dying on the phone (round b84). Function constants need nothing beside it: they are zero
 * here as on the PC (rwa_compute_create). At most 1024 files a process; a test road, off by default.
 */
static void
dump_air(const void *bitcode, size_t size, const char *entry)
{
   static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
   static uint64_t seen[1024];
   static unsigned count;
   static const char *dir;
   static int on = -1;

   if (on == 0 || !bitcode || !size)
      return;
   pthread_mutex_lock(&lock);
   if (on < 0) {
      dir = getenv("HAKIOS_AIR_DUMP");
      on = dir && dir[0];
   }
   uint64_t h = on ? module_hash(bitcode, size, entry) : 0;
   bool fresh = on && count < ARRAY_SIZE(seen);
   for (unsigned i = 0; fresh && i < count; i++)
      fresh = seen[i] != h;
   if (fresh)
      seen[count++] = h;
   pthread_mutex_unlock(&lock);
   if (!fresh)
      return;

   char name[64] = "";
   size_t n = 0;
   for (const char *p = entry ? entry : "module"; *p && n < sizeof(name) - 1; p++)
      name[n++] = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
                  *p == '_' || *p == '-' ? *p : '_';
   name[n] = '\0';
   char path[1024];
   size_t dl = strlen(dir);
   snprintf(path, sizeof(path), "%s%sair-%s-%016llx.bc", dir, dl && dir[dl - 1] == '/' ? "" : "/", name,
            (unsigned long long)h);
   FILE *f = fopen(path, "wb");
   if (!f)
      return;
   fwrite(bitcode, 1, size, f);
   fclose(f);
}

/*
 * (the K40's, 11-17) A RENDER PIPELINE STAGE'S TRANSLATION, ONCE A PROCESS. Translating AIR is three quarters of making
 * a render pipeline (0.6-1.6 ms of it, rounds b57/b58), and Flutter's 67 pipelines are made of 15 vertex modules and
 * 60 fragment ones (b62: 134 translations for 75 modules; System Check's 60 pipelines, 39 modules). The translation
 * of a module (with the module's own constants, rwa_render_create's only options) depends on its bitcode, its entry
 * point and the device's NIR options alone, so it is kept: the bitcode for an exact match, a clone of the NIR and a
 * copy of its info (air_shader_info_copy) under the device's xlat_ctx; every later pipeline that names the same
 * module gets a clone and a copy of its own, as if translated. At most 512 kept. HAKIOS_AIR_CACHE=0 (boot-arg
 * metal_air_cache=0): translated every time, as before.
 */
static nir_shader *
translate_cached(struct rwa_device *device, void *mem_ctx, const void *bitcode, size_t size, const char *entry,
                 const struct air_to_nir_options *opts, struct air_shader_info *info, const char **error)
{
   static int on = -1;

   if (on < 0) {
      const char *e = getenv("HAKIOS_AIR_CACHE");
      on = !(e && e[0] == '0');
   }
   dump_air(bitcode, size, entry);
   if (!on || !info || !opts || opts->library_wrapper)
      return translate_disk(device, mem_ctx, bitcode, size, entry, opts, info, error);
   uint64_t h = module_hash(bitcode, size, entry);
   /* (2026-12-14, S2.5) a caller's own values (rwa_render_create_fc) are part of the key: each set of them is a
    * translation of its own, and the module's own zeros (module_constants) another */
   unsigned nc = opts->module_constants ? 0 : opts->num_constants;
   if (!opts->module_constants) {
      h ^= 0x9e3779b97f4a7c15ull;
      for (unsigned i = 0; i < nc; i++)
         h = (h ^ ((uint64_t)opts->constants[i].index << 32) ^ opts->constants[i].bits) * 0x100000001b3ull;
   }

   pthread_mutex_lock(&device->xlat_lock);
   for (unsigned i = 0; i < device->xlat_count; i++) {
      struct rwa_translated *t = &device->xlat[i];
      bool same_constants = t->module_constants == opts->module_constants && t->num_constants == nc;
      for (unsigned k = 0; same_constants && k < nc; k++)
         same_constants = t->constants[k].index == opts->constants[k].index &&
                          t->constants[k].bits == opts->constants[k].bits;
      if (t->hash == h && same_constants && t->size == size && !memcmp(t->bitcode, bitcode, size) &&
          !strcmp(t->entry ? t->entry : "", entry ? entry : "")) {
         nir_shader *nir = nir_shader_clone(mem_ctx, t->nir);
         air_shader_info_copy(mem_ctx, info, &t->info);
         device->xlat_hits++;
         pthread_mutex_unlock(&device->xlat_lock);
         if (error)
            *error = NULL;
         return nir;
      }
   }
   pthread_mutex_unlock(&device->xlat_lock);

   nir_shader *nir = translate_disk(device, mem_ctx, bitcode, size, entry, opts, info, error);
   if (!nir)
      return NULL;
   pthread_mutex_lock(&device->xlat_lock);
   if (device->xlat_count < 512) {
      if (device->xlat_count == device->xlat_cap) {
         unsigned cap = device->xlat_cap ? device->xlat_cap * 2 : 32;
         struct rwa_translated *grown = reralloc(device->xlat_ctx, device->xlat, struct rwa_translated, cap);
         if (grown) {
            device->xlat = grown;
            device->xlat_cap = cap;
         }
      }
      /* (2026-12-14, S2.5) the values kept with it, or nothing kept */
      struct air_constant_value *kept = nc ? ralloc_array(device->xlat_ctx, struct air_constant_value, nc) : NULL;
      if (device->xlat_count < device->xlat_cap && (kept || !nc)) {
         struct rwa_translated *t = &device->xlat[device->xlat_count++];
         t->hash = h;
         t->size = size;
         t->bitcode = ralloc_memdup(device->xlat_ctx, bitcode, size);
         t->entry = entry ? ralloc_strdup(device->xlat_ctx, entry) : NULL;
         t->module_constants = opts->module_constants;
         t->num_constants = nc;
         t->constants = kept;
         if (nc)
            memcpy(kept, opts->constants, nc * sizeof(*kept));
         t->nir = nir_shader_clone(device->xlat_ctx, nir);
         air_shader_info_copy(device->xlat_ctx, &t->info, info);
      }
   }
   pthread_mutex_unlock(&device->xlat_lock);
   return nir;
}

/*
 * (2026-12-10, W10 P4.7 / P7.1) A line that has to be READ on the phone: stderr, and on the device the console as
 * well, in one write -- an application's stderr goes nowhere there (alioth_metal.m's rw_print says the same of its
 * stdout and writes /dev/console beside it, as this does).
 */
static void
console_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void
console_line(const char *fmt, ...)
{
   char line[1024];
   va_list ap;
#ifdef __APPLE__
   int n = snprintf(line, sizeof(line), "hakiosmetal[%s %d]: ", getprogname(), (int)getpid());
#else
   int n = snprintf(line, sizeof(line), "hakiosmetal: ");
#endif

   va_start(ap, fmt);
   vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
   va_end(ap);
   fputs(line, stderr);
#ifdef __APPLE__
   static int console = -2;
   if (console == -2)
      console = open("/dev/console", O_WRONLY | O_NOCTTY);
   if (console >= 0 && write(console, line, strlen(line)) < 0)
      console = -1;
#endif
}

/* (2026-12-10, W10 P7.1) what this library refused or served short, for the process (rwa_refusal_counts) */
static uint64_t refusal_counts[RWA_RC_N];

unsigned
rwa_refusal_counts(uint64_t *out, unsigned n)
{
   for (unsigned i = 0; out && i < n && i < RWA_RC_N; i++)
      out[i] = __atomic_load_n(&refusal_counts[i], __ATOMIC_RELAXED);
   return RWA_RC_N;
}

/* (2026-12-10, W10 P7.1) boot-arg metal_strict=1 (HAKIOS_METAL_STRICT=1 in a host build), the driver's own switch read
 * here too: what this library serves short by default (raster order groups) it refuses instead. Asked once. */
static bool
air_metal_strict(void)
{
   static int strict = -1;
   if (strict < 0) {
      const char *e = getenv("HAKIOS_METAL_STRICT");
      bool on = e != NULL && e[0] == '1';
#ifdef __APPLE__
      char args[1100] = "";
      size_t len = sizeof(args) - 1;
      if (!on && sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0)
         on = strstr(args, "metal_strict=1") != NULL;
#endif
      strict = on;
   }
   return strict != 0;
}

/*
 * (2026-12-10, W10 P7.1) A fragment shader with Metal's [[raster_order_group(n)]]: translated (nir_air.h says why
 * the coarser guarantee would be a correct one), but nothing here sets the coarser guarantee either --
 * pipe_blend_state.blend_coherent, freedreno's GRAS_SC_CNTL.SINGLE_PRIM_MODE, is never set -- so the shader runs
 * WITHOUT the ordering it asked for, and the device answers areRasterOrderGroupsSupported NO. Counted
 * (RWA_RC_ROG, the driver's "stats: refused:" line) and said once a process; with metal_strict=1 the pipeline is
 * refused by name instead. false: refused (why says so).
 */
static bool
raster_order_check(const struct air_shader_info *finfo, const char *entry, char *why, size_t why_size)
{
   static int said;

   if (!finfo || finfo->raster_order_groups == 0)
      return true;
   bool strict = air_metal_strict();
   __atomic_fetch_add(&refusal_counts[strict ? RWA_RC_ROG_REFUSED : RWA_RC_ROG], 1, __ATOMIC_RELAXED);
   if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
      console_line("refused: raster order groups, first by fragment function %s (groups 0x%x): this device orders "
                   "no fragments for them (areRasterOrderGroupsSupported is NO); %s\n", entry ? entry : "?",
                   finfo->raster_order_groups,
                   strict ? "metal_strict=1: the pipeline is refused"
                          : "translated without the ordering (counted; metal_strict=1 refuses the pipeline)");
   if (!strict)
      return true;
   say(why, why_size, "the fragment function %s uses [[raster_order_group]] (groups 0x%x), and this device "
                      "orders no fragments for them (areRasterOrderGroupsSupported is NO): refused because "
                      "metal_strict=1 is set", entry ? entry : "?", finfo->raster_order_groups);
   return false;
}

/* (2026-12-10, W10 P4.7) a pipeline served an alpha factor of SourceAlphaSaturated under metal_blend_probe=1 (said
 * for every such pipeline: the probe's point is to name them) or metal_blend_satalpha=1 (said once a process) */
static void
satalpha_log(const char *vertex_entry, const char *fragment_entry, unsigned satalpha)
{
   static int said_one;
   unsigned mode = blend_satalpha_mode();
   char where[160] = "";
   size_t used = 0;

   __atomic_fetch_add(&refusal_counts[mode == 2 ? RWA_RC_SATALPHA_ONE : RWA_RC_SATALPHA_PROBE], 1,
                      __ATOMIC_RELAXED);
   if (mode == 2 && __atomic_exchange_n(&said_one, 1, __ATOMIC_RELAXED))
      return;
   for (unsigned i = 0; i < 8 && used < sizeof(where) - 40; i++)
      if (satalpha & (3u << (2 * i)))
         used += (size_t)snprintf(where + used, sizeof(where) - used, "%sattachment %u %s", used ? ", " : "", i,
                                  (satalpha >> (2 * i) & 3) == 3 ? "source+destination"
                                  : (satalpha >> (2 * i) & 1) ? "source" : "destination");
   if (mode == 2)
      console_line("metal_blend_satalpha=1: an alpha factor of MTLBlendFactorSourceAlphaSaturated is served as One, "
                   "Metal's F(a) = 1 (first: %s / %s, %s)\n", vertex_entry ? vertex_entry : "(generated)",
                   fragment_entry ? fragment_entry : "(none)", where);
   else
      console_line("metal_blend_probe=1: pipeline %s / %s, %s alpha factor MTLBlendFactorSourceAlphaSaturated built "
                   "as Gallium's SRC_ALPHA_SATURATE as it is (A6XX RB_MRT_BLEND_CONTROL ALPHA_*_FACTOR = "
                   "FACTOR_SRC_ALPHA_SATURATE, 16): Metal's reading is a factor of 1, so the alpha drawn says which "
                   "the A650 gives (work/out/w10/pix-blend-probe.md)\n",
                   vertex_entry ? vertex_entry : "(generated)", fragment_entry ? fragment_entry : "(none)", where);
}

/* (W10 P3.5) boot-arg metal_simd32=1 reaches kernels only: the first vertex or fragment shader of a process whose
 * SIMD-group functions keep the implementation's group (air_simd32_stage_note's note) says so on the console, once */
static void
simd32_stage_log(const struct air_shader_info *info)
{
   static int said;
   for (unsigned i = 0; air_simd32_width() && i < info->num_notes; i++)
      if (info->notes[i] && !strncmp(info->notes[i], "metal_simd32=1", 14) &&
          !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
         fprintf(stderr, "hakiosmetal: %s: %s\n", info->entry_point ? info->entry_point : "a shader", info->notes[i]);
}

/* (the K40's, 11-17) one stage module of a render pipeline, counted once (rwa_device.seen_*); nothing for a stage
 * with no module */
static void
module_seen(uint64_t *seen, unsigned *count, const void *bitcode, size_t size, const char *entry)
{
   if (!bitcode || !size)
      return;
   uint64_t h = module_hash(bitcode, size, entry);
   for (unsigned i = 0; i < *count; i++)
      if (seen[i] == h)
         return;
   if (*count < 1024)
      seen[(*count)++] = h;
}

static struct pipe_rasterizer_state
metal_rasterizer(const struct rwa_device *device, bool has_zs, unsigned samples,
                 unsigned clip_planes)
{
   return (struct pipe_rasterizer_state){
         .cull_face = PIPE_FACE_NONE, .half_pixel_center = 1, .bottom_edge_rule = 1,
         /* [[flat]] takes the first vertex. Leave smooth varyings alone. */
         .flatshade_first = device->flat_first,
         .depth_clip_near = 1, .depth_clip_far = 1, .clip_halfz = has_zs,
         .multisample = samples > 1, .clip_plane_enable = BITFIELD_MASK(clip_planes),
         .point_size_per_vertex = 1, .point_size = 1.0f, .point_quad_rasterization = 1,
         .sprite_coord_mode = PIPE_SPRITE_COORD_UPPER_LEFT, .line_width = 1.0f };
}

static struct rwa_render *
render_create(struct rwa_device *device,
              const void *vertex_bitcode, size_t vertex_size,
              const char *vertex_entry,
              const void *fragment_bitcode, size_t fragment_size,
              const char *fragment_entry,
              const struct rwa_render_shape *shape,
              struct rwa_stage_constants *vertex_given, struct rwa_stage_constants *fragment_given,
              struct rwa_render_info *info, char *why, size_t why_size)
{
   if (!shape) {
      say(why, why_size, "a render pipeline with no attachment description");
      return NULL;
   }
   /* (the K40's) no fragment module at all is Metal's depth-only pipeline -- fragmentFunction
    * nil for a shadow map or a depth prepass -- and gets an empty fragment stage of this
    * library's below; with a colour attachment there would be nothing to write it */
   if (fragment_bitcode && fragment_size < 4) {
      say(why, why_size, "%zu bytes is not a fragment shader module", fragment_size);
      return NULL;
   }
   if (!fragment_bitcode && shape->color_count != 0) {
      say(why, why_size, "no fragment function and %u colour attachment%s: only a depth-only "
                         "pipeline may leave the fragment stage out", shape->color_count,
          shape->color_count == 1 ? "" : "s");
      return NULL;
   }
   /* No colour attachment is allowed only with a depth one, which is Metal's own rule
    * (a depth-only pass is a shadow map) and is the one case where a draw that writes
    * no colour still produces something a caller can read. Without either there is
    * nothing for the fragment shader to write at all, and the draw would "succeed"
    * having left no mark.
    */
   if (shape->color_count == 0 && shape->depth_format == 0 && shape->stencil_format == 0) {
      say(why, why_size, "a render pipeline with no colour attachments and no depth "
                         "attachment: there would be nothing for the fragment shader to "
                         "write");
      return NULL;
   }
   if (shape->color_count > PIPE_MAX_COLOR_BUFS) {
      say(why, why_size, "%u colour attachments, more than the %u this GPU can bind",
          shape->color_count, (unsigned)PIPE_MAX_COLOR_BUFS);
      return NULL;
   }
   /*
    * The pass's sample count. Metal's own MTLRenderPipelineDescriptor.sampleCount
    * defaults to 1, and 0 here is a caller's struct filled in only as far as it cared
    * about, so both mean one sample per pixel.
    *
    * Above one, every attachment of the pass is a multisample texture of exactly this
    * count. That is Metal's rule (the pipeline's sampleCount must be the attachments')
    * and Gallium's too, in a way worth knowing: a framebuffer's sample count is read
    * back off the attachment's own resource and NOT from pipe_framebuffer_state.samples,
    * which util_framebuffer_get_num_samples looks at only when there is no attachment
    * at all. So the agreement is checked here and at the draw rather than being carried
    * in the framebuffer state.
    *
    * What a multisample pass is FOR here is the only thing that fills a multisample
    * texture, in Metal or on this GPU: rendering into one. Nothing writes one from the
    * processor (rwa_texture_write says why at length), so a pass like this is how the
    * six multisample fragment shaders of AppleMetalGLRenderer get something defined to
    * read.
    */
   unsigned samples = shape->sample_count ? shape->sample_count : 1;
   /* Gallium binds one Z/S surface. Keep the requested formats in the pipeline;
    * check the combined physical format for D32Float + Stencil8. Other mixed
    * formats cannot use this path without changing the depth representation. */
   unsigned zs_format = shape->depth_format ? shape->depth_format : shape->stencil_format;
   if (split_zs_formats(shape->depth_format, shape->stencil_format)) {
      zs_format = METAL_DEPTH32_FLOAT_STENCIL8;
   } else if (shape->depth_format && shape->stencil_format &&
              shape->depth_format != shape->stencil_format) {
      say(why, why_size, "a depth attachment of pixel format %u and a stencil attachment "
                         "of %u: the supported separate pair is Depth32Float and Stencil8",
          shape->depth_format, shape->stencil_format);
      return NULL;
   }
   if (zs_format) {
      const struct rwa_pixel_format *fmt = pixel_format(zs_format);
      if (!fmt) {
         say(why, why_size, "the depth/stencil attachment: pixel format %u is %s", zs_format,
             pixel_format_refusal(zs_format));
         return NULL;
      }
      if (!format_is_depth_stencil(fmt->pipe)) {
         say(why, why_size, "%s as the depth/stencil attachment: it is a colour format, and "
                            "a pass tests depth against a depth format", fmt->name);
         return NULL;
      }
      /* Which aspect the format actually has, against which the pipeline asked for.
       * Metal lets an application set stencilAttachmentPixelFormat to a depth-only
       * format and get no stencil; here that is said rather than discovered at the
       * draw, because a stencil test against a buffer with no stencil aspect passes
       * every fragment and looks like a stencil test that works.
       */
      if (shape->stencil_format && !format_has_stencil(fmt->pipe)) {
         say(why, why_size, "%s as the stencil attachment: that format has a depth aspect "
                            "and no stencil one, so there would be nothing to test",
             fmt->name);
         return NULL;
      }
      if (shape->depth_format && !format_has_depth(fmt->pipe)) {
         say(why, why_size, "%s as the depth attachment: that format has a stencil aspect "
                            "and no depth one, so there would be nothing to test",
             fmt->name);
         return NULL;
      }
      unsigned q = samples > 1 ? samples : 0;
      /* (the K40's) a Stencil8 attachment is a Depth32Float_Stencil8 underneath (rwa_texture_create), asked so here
       * too -- Impeller's clip pipelines were refused for it (System Check metal.msaa.stencil, Flutter Check's
       * clip path, 2026-11-10) */
      enum pipe_format zpf = fmt->pipe;
      if (zpf == PIPE_FORMAT_S8_UINT &&
          !device->screen->is_format_supported(device->screen, zpf, PIPE_TEXTURE_2D, q, q,
                                               PIPE_BIND_DEPTH_STENCIL))
         zpf = PIPE_FORMAT_Z32_FLOAT_S8X24_UINT;
      if (!device->screen->is_format_supported(device->screen, zpf, PIPE_TEXTURE_2D,
                                               q, q, PIPE_BIND_DEPTH_STENCIL)) {
         char ms[48] = "";
         if (q)
            snprintf(ms, sizeof(ms), " of %u samples per pixel", q);
         say(why, why_size, "%s cannot use %s%s as a depth/stencil attachment",
             rwa_device_name(device), fmt->name, ms);
         return NULL;
      }
   }

   /* Each colour format known and renderable, checked here so a bad one is a sentence
    * naming it rather than a failure deep in resource or surface creation. The sample
    * count asked is zero and not one for a single-sample pass, for the reason
    * rwa_texture_create spells out: a non-multisample attachment is zero samples to
    * Gallium and freedreno refuses some bindings asked with one. A multisample pass
    * asks with its own count, and that is where softpipe says no -- which is the whole
    * of why the measurement below this is the Adreno's and not this machine's.
    */
   for (unsigned i = 0; i < shape->color_count; i++) {
      const struct rwa_pixel_format *fmt = pixel_format(shape->color_format[i]);
      if (!fmt) {
         say(why, why_size, "colour attachment %u: pixel format %u is %s", i,
             shape->color_format[i], pixel_format_refusal(shape->color_format[i]));
         return NULL;
      }
      /* Named here rather than left to is_format_supported, which would decline it with
       * a sentence about the GPU: a depth format in a colour slot is a descriptor that
       * put the attachment in the wrong place, and that is what the caller needs told.
       */
      if (format_is_depth_stencil(fmt->pipe)) {
         say(why, why_size, "colour attachment %u is %s, a depth or stencil format: it "
                            "belongs in the depth attachment of the shape and not among "
                            "the colours", i, fmt->name);
         return NULL;
      }
      unsigned q = samples > 1 ? samples : 0;
      if (!device->screen->is_format_supported(device->screen, fmt->pipe,
                                               PIPE_TEXTURE_2D, q, q,
                                               PIPE_BIND_RENDER_TARGET)) {
         char ms[48] = "";
         if (q)
            snprintf(ms, sizeof(ms), " of %u samples per pixel", q);
         say(why, why_size, "%s cannot render into %s%s", rwa_device_name(device),
             fmt->name, ms);
         return NULL;
      }
   }

   struct rwa_render *render = calloc(1, sizeof(*render));
   if (!render) {
      say(why, why_size, "out of memory making a render pipeline");
      return NULL;
   }
   render->device = device;
   render->mem_ctx = ralloc_context(NULL);
   render->shape = *shape;

   /* (the K40's, 11-16) both modules translated without the caller's lock (rwa_device_set_lock): taken again before
    * make_stage_cso, the first Gallium call, and on the way to `fail` (rwa_render_destroy needs it) */
   bool unlocked = false;
   if (device->unlock && device->lock) {
      device->unlock(device->lock_context);
      unlocked = true;
   }
   /* (the K40's, 11-17) rwa_device_pipeline_times: translated, stages made, done */
   uint64_t t_begin = os_time_get_nano(), t_translated = 0, t_stages = 0;

   struct rwa_render_info out = { 0 };

   /* The fragment shader first. Its AIR -> NIR errors surface here, at creation, which
    * is the half of docs/metal.md 10.18 a driver must put in the right NSError: a link
    * error between the stages cannot surface until the draw, because ir3 compiles and
    * links at draw time (ir3_cache_lookup), so the two belong to two different calls.
    */
   const char *error;
   nir_shader *fs;
   if (!fragment_bitcode) {
      /* (the K40's) the depth-only pipeline's fragment stage: empty -- nothing bound, nothing
       * written but the depth the rasterizer makes -- and its reflection empty with it */
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, device->nir_options,
                                                     "rwa_depth_only");
      fs = b.shader;
      ralloc_steal(render->mem_ctx, fs);
      memset(&render->finfo, 0, sizeof(render->finfo));
      render->finfo.stage = MESA_SHADER_FRAGMENT;
   } else {
      /* (the K40's, 11-17) the module's own constants from the translation's own parse
       * (air_to_nir_options.module_constants), not a second read with air_module_function_constants
       * -- (2026-12-14, S2.5) or the caller's own values (rwa_render_create_fc) */
      struct air_to_nir_options fopts = { 0 };
      stage_constants(render->mem_ctx, fragment_given, &fopts);
      /* (the K40's, 11-17: once a process for one module, translate_cached) */
      fs = translate_cached(device, render->mem_ctx, fragment_bitcode, fragment_size, fragment_entry, &fopts,
                            &render->finfo, &error);
      if (!fs) {
         say(why, why_size, "%s", error ? error : "the fragment module could not be translated");
         if (fragment_given)
            fragment_given->refused = 1;
         goto fail;
      }
      simd32_stage_log(&render->finfo);
   }
   if (render->finfo.stage != MESA_SHADER_FRAGMENT) {
      say(why, why_size, "%s is a %s shader, and this makes render pipelines with a "
                         "fragment stage",
          render->finfo.entry_point ? render->finfo.entry_point : "the function",
          render->finfo.stage >= MESA_SHADER_VERTEX &&
          render->finfo.stage < MESA_SHADER_STAGES
             ? _mesa_shader_stage_to_string(render->finfo.stage) : "non-fragment");
      goto fail;
   }
   slot_shapes(fs, render->frag_slots, ARRAY_SIZE(render->frag_slots), render->frag_compare_sampler);
   count_resources(&render->finfo, render->frag_slots, ARRAY_SIZE(render->frag_slots), &out.fragment_buffers,
                   &out.fragment_textures, &out.fragment_samplers);
   out.fragment_writes_depth = fragment_writes_depth(fs) ? 1 : 0;

   /* A shader that stores to [[depth]] with nowhere to store it is refused here, by name.
    *
    * This is not tidiness. texturedFragment2DDepth is one of Apple's own, it stores a
    * depth and no colour, and the draw sweep built it a pipeline with three colour
    * attachments and no depth one: the dispatch never came back and took the whole boot
    * with it (logs/082415-run.log, where the sweep's own "about to draw" line is the last
    * thing in it). Metal's rule is the same one -- a pipeline whose fragment function
    * writes depth needs a depthAttachmentPixelFormat -- so refusing is both what the API
    * says and what keeps a GPU answering.
    */
   if (out.fragment_writes_depth && !shape->depth_format) {
      say(why, why_size, "%s stores to [[depth]] and this pipeline has no depth attachment, "
                         "so there is nowhere for that store to go",
          render->finfo.entry_point ? render->finfo.entry_point : "the fragment function");
      goto fail;
   }

   /* The vertex stage: translated when a module was supplied, generated otherwise. The
    * generated stage is the road with evidence behind it -- 255 fragment shaders drawn
    * over a hand-built quad (docs/air.md) -- and the only one this library has run end
    * to end. A supplied module is translated and bound, but a vertex shader that reads
    * vertex attributes is refused, because the contract carries no layout to feed them.
    */
   nir_shader *vs;
   if (vertex_bitcode) {
      if (vertex_size < 4) {
         say(why, why_size, "%zu bytes is not a vertex shader module", vertex_size);
         goto fail;
      }
      struct air_to_nir_options vopts = { 0 };   /* (as the fragment's) */
      stage_constants(render->mem_ctx, vertex_given, &vopts);
      vs = translate_cached(device, render->mem_ctx, vertex_bitcode, vertex_size, vertex_entry, &vopts,
                            &render->vinfo, &error);
      if (!vs) {
         say(why, why_size, "%s", error ? error : "the vertex module could not be translated");
         if (vertex_given)
            vertex_given->refused = 1;
         goto fail;
      }
      simd32_stage_log(&render->vinfo);
      if (render->vinfo.stage != MESA_SHADER_VERTEX) {
         say(why, why_size, "%s is a %s shader, and the vertex stage of a render pipeline "
                            "takes a vertex function",
             render->vinfo.entry_point ? render->vinfo.entry_point : "the function",
             render->vinfo.stage >= MESA_SHADER_VERTEX &&
             render->vinfo.stage < MESA_SHADER_STAGES
                ? _mesa_shader_stage_to_string(render->vinfo.stage) : "non-vertex");
         goto fail;
      }
      /* (2026-12-14, S2.5) a stage folded with a pipeline's own constants: the two stages' varyings checked against
       * each other (varyings_agree), and the folded stage(s) said refused when they do not agree -- the caller then
       * makes them from Metal's own specialisation, which agrees with Metal's own other stage */
      if ((vertex_given || fragment_given) && fragment_bitcode &&
          !varyings_agree(&render->vinfo, &render->finfo, why, why_size)) {
         if (vertex_given)
            vertex_given->refused = 1;
         if (fragment_given)
            fragment_given->refused = 1;
         goto fail;
      }
      /* (2026-12-23) the two stages linked by name (link_varyings_by_name): by default the vertex outputs are moved;
       * with metal_link_names=0 (HAKIOS_METAL_LINK_NAMES=0) the pipelines whose stages disagree are only said (the
       * first four, then every power of two) */
      if (fragment_bitcode) {
         static unsigned said;
         char first[160] = "";
         int moved = link_varyings_by_name(vs, &render->vinfo, &render->finfo, device->link_names, first,
                                           sizeof(first));
         if (moved != 0) {
            unsigned n = __atomic_add_fetch(&said, 1, __ATOMIC_RELAXED);
            if (n <= 4 || (n & (n - 1)) == 0)
               console_line("metal: varyings by name: pipeline %s / %s (#%u): %d vertex output%s %s (first: %s)\n",
                            vertex_entry ? vertex_entry : "(vertex)", fragment_entry ? fragment_entry : "(fragment)",
                            n, moved < 0 ? 0 : moved, moved == 1 ? "" : "s",
                            moved < 0 ? "cannot be placed in 32 slots, left as they were"
                            : device->link_names ? "moved to the fragment stage's slots"
                            : "in the wrong slot for the fragment stage, left there (metal_link_names=0)",
                            first[0] ? first : "-");
         }
      }
      /*
       * The vertex attributes, which used to be the end of this road: a shader with a
       * [[stage_in]] input was refused by name because the contract carried no layout,
       * and that refusal is what the phone's window server ran into 120 times
       * (docs/metal.md 10.44). Now the layout is in the shape and the elements are built
       * from the module's own interface.
       *
       * The two readings of "does this stage fetch anything" are compared rather than
       * one of them trusted: NIR's inputs are what ir3 will emit fetches for, and
       * air_shader_info's table is what the elements are built from, so a disagreement
       * between them would mean an element array that does not describe the fetches --
       * and it is cheaper to say so here than to find it in a picture.
       */
      const char *vn = render->vinfo.entry_point ? render->vinfo.entry_point
                                                 : "the vertex shader";
      unsigned fetched = 0;
      for (unsigned i = 0; i < render->vinfo.num_vertex_attributes; i++)
         fetched += render->vinfo.vertex_attributes[i].used ? 1 : 0;
      if (vertex_reads_attributes(vs) != (fetched != 0)) {
         say(why, why_size, "%s: the translated shader %s vertex attribute inputs and its "
                            "interface lists %u fetched attribute%s, and the elements are "
                            "built from the interface", vn,
             vertex_reads_attributes(vs) ? "has" : "has no", fetched,
             fetched == 1 ? "" : "s");
         goto fail;
      }
      if (fetched &&
          !build_vertex_state(&render->vinfo, shape, vn, device->screen, &render->vstate,
                              why, why_size))
         goto fail;
      /* A descriptor configuring attributes this module does not read is ignored, as
       * Metal ignores it: the module's interface decides what is fetched, and an
       * attribute nothing reads has no fetch to configure.
       */
      slot_shapes(vs, render->vert_slots, ARRAY_SIZE(render->vert_slots), render->vert_compare_sampler);
      unsigned vtex = 0, vsamp = 0;
      count_resources(&render->vinfo, render->vert_slots, ARRAY_SIZE(render->vert_slots), &out.vertex_buffers, &vtex, &vsamp);
      render->generated_vertex = false;
      out.generated_vertex_stage = 0;
   } else {
      /* A vertex descriptor with no vertex function is refused rather than ignored. The
       * generated stage draws this library's own quad out of this library's own buffer
       * -- that is the whole of what it is for -- so a layout for it would describe
       * memory the caller does not own, and honouring it would replace the one vertex
       * path that has 255 pixel-compared draws behind it with an untested one. In Metal
       * a pipeline with a vertexDescriptor and no vertexFunction is not a pipeline at
       * all; the generated stage is this library's own extension and keeps its own
       * vertices.
       */
      for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
         if (shape->vertex_attribute[i].format == 0)
            continue;
         say(why, why_size, "a vertex descriptor configures attribute %u and this "
                            "descriptor names no vertex function: the stage this library "
                            "would generate draws its own full-screen quad out of its own "
                            "buffer, and has no attribute to lay out", i);
         goto fail;
      }
      /* num_varyings of the fragment shader: one coordinate out of the generated stage
       * for each interpolated input the fragment shader reads, so the two stages link.
       */
      vs = quad_vertex_shader(device->nir_options, render->finfo.num_varyings);
      if (!vs) {
         say(why, why_size, "out of memory building the vertex stage");
         goto fail;
      }
      render->generated_vertex = true;
      out.vertex_buffers = 0;
      out.generated_vertex_stage = 1;
   }

   /* Compile both stages now. A failure here is a creation failure and says so; the
    * stages are linked later, at the draw.
    *
    * (the K40's, 11-17) STILL WITHOUT THE CALLER'S LOCK. Making a stage is NIR passes on this
    * pipeline's own clone and the driver's create_vs_state/create_fs_state, and those two are
    * called concurrently with the context's other calls by design: u_threaded_context hands
    * them straight through from the application's thread while its driver thread draws, and
    * freedreno's (ir3_shader_state_create) only reads the screen's compiler and queues the
    * initial variants on its own ir3q threads. They were the long hold: Flutter's second launch
    * made 67 pipelines, the longest 63.8 ms, and a commit waited 59.3 ms for the lock behind it
    * (round b42) -- a frame lost on the run thread while the raster thread built a pipeline.
    */
   if (!prepare_ssbo_bytes(device, fs, &render->finfo, &render->frag_bytes, why, why_size) ||
       (!render->generated_vertex &&
        !prepare_ssbo_bytes(device, vs, &render->vinfo, &render->vert_bytes, why, why_size))) {
      if (render->generated_vertex)
         ralloc_free(vs);
      goto fail;
   }
   t_translated = os_time_get_nano();
   if (device->software) {
      /* (12-09) both under mem_ctx, as long as the pipeline (the generated stage has no constant data) */
      render->sw_fbfetch = fbfetch_mask(fs);
      render->sw_fs = fs;
      render->sw_vs = render->generated_vertex ? NULL : vs;
   }
   render->fs_cso = make_stage_cso(device, fs, render->fs_ubo_end, why, why_size);
   if (!render->fs_cso)
      goto fail;
   /* (the K40's) the clip distances the vertex stage writes (air_to_nir.c translate_output), read
    * before the generated stage is freed below: the rasterizer enables that many planes
    */
   unsigned clip_planes = vs ? MIN2(vs->info.clip_distance_array_size, 8) : 0;
   render->vs_cso = make_stage_cso(device, vs, render->vs_ubo_end, why, why_size);
   /* the generated stage is standalone (not under mem_ctx); the driver has a clone, so
    * the source is this library's to free either way
    */
   if (render->generated_vertex)
      ralloc_free(vs);
   if (!render->vs_cso)
      goto fail;
   t_stages = os_time_get_nano();
   if (unlocked) {
      device->lock(device->lock_context);     /* (the K40's: the context's own state from here on) */
      unlocked = false;
   }

   /*
    * THE BLEND STATE, which until now was the fixed one air_run draws with -- colormask
    * RGBA on render target 0 governing them all, blending off, every draw opaque. That
    * is still exactly what a shape with `color_blend_count` 0 produces, which is every
    * draw of the corpus and every one of air_metal_test's own initialisers; what is new
    * is that a shape which CARRIES Metal's blend state gets Metal's blend state, mapped
    * by the three tables above.
    *
    * It is worth saying what the old state did on the phone, because it was not a
    * refusal: CoreAnimation composites with premultiplied alpha, so a label layer whose
    * background is transparent black was drawn as OPAQUE BLACK -- every icon label in a
    * black box and the Search pill a black rectangle (docs/air.md section 5 has the
    * measurement and userland/rc.jobs.blend the greps, and the photograph is the test).
    *
    * The tables' own shape is checked first, here rather than at a draw, so that a row
    * edited by hand cannot reach a picture: the one-minus pairing, the identity of the
    * operations and the reversal of the mask nibble are all decidable in this file.
    */
   if (!blend_tables_are_shaped_right(why, why_size))
      goto fail;
   /* (2026-12-10, W10 P7.1) raster order groups: counted and said, refused only with metal_strict=1 */
   if (!raster_order_check(&render->finfo, fragment_entry, why, why_size))
      goto fail;
   struct pipe_blend_state blend;
   unsigned satalpha = 0;
   if (!blend_state_from_metal(shape, device->screen, &blend, &out.blend_enabled_mask,
                               &out.color_write_masks, &satalpha, why, why_size)) {
      /* (W10 P7.1) the SourceAlphaSaturated alpha refusal counted apart: it is the one a switch serves */
      if (strstr(why, "is MTLBlendFactorSourceAlphaSaturated:") != NULL)
         __atomic_fetch_add(&refusal_counts[RWA_RC_SATALPHA_REFUSED], 1, __ATOMIC_RELAXED);
      goto fail;
   }
   if (satalpha)
      satalpha_log(vertex_entry, fragment_entry, satalpha);
   render->blend = device->pipe->create_blend_state(device->pipe, &blend);
   /* The pipeline's own depth/stencil state, and it is the ZEROED one on purpose: it is
    * what a draw gets when the caller passes no rwa_depth_stencil, which is Metal's
    * state before an application has set one. depth_enabled 0 is "no test", not
    * "PIPE_FUNC_NEVER", and the difference matters -- the zeroed struct's depth_func is
    * NEVER, so a driver reading it with the test enabled would discard every fragment.
    * Every draw this library has ever made used this state, there having been no depth
    * attachment to test against.
    */
   render->dsa = device->pipe->create_depth_stencil_alpha_state(device->pipe,
      &(struct pipe_depth_stencil_alpha_state){ 0 });
   /*
    * clip_halfz, because Metal's NDC z runs from 0 at the near plane to 1 at the far
    * one where Gallium's default is OpenGL's [-1, 1]. It is what decides what a window
    * depth IS: under halfz the viewport above puts clip z = 0 at znear, which is what
    * rwa_draw's depth_range promises, and the generated vertex stage's quad has clip
    * z = 0.
    *
    * It is set only for a pipeline that HAS a depth attachment, and that is a deliberate
    * containment rather than a conviction. Metal's convention is Metal's whether a pass
    * tests depth or not, and a pipeline without a depth attachment is observably
    * identical either way -- the viewport transform is the same code, so a fragment's
    * [[position]].z is the same number, and the only thing halfz changes is which
    * primitives the clipper keeps. But that one thing is a risk I cannot measure from
    * here: 253 of Apple's fragment shaders are compared pixel for pixel on the Adreno
    * through this exact rasterizer state, and their quad sits at clip z = 0, which under
    * halfz is exactly ON the near plane rather than in the middle of the range. If a6xx
    * clipped a primitive on that boundary, every one of those draws would stop drawing.
    * So the proven path keeps the state it was proven with, and the new one gets the
    * convention it needs; if the depth draw comes back having drawn nothing at all, this
    * boundary is the first thing to look at (docs/metal.md 10.30).
    */
   /*
    * `multisample` is set from the pass's own sample count, and what it actually
    * decides on this GPU is worth saying because it is almost nothing: freedreno reads
    * it in one place, fd6_rasterizer.cc, to pick RECTANGULAR over BRESENHAM line
    * rasterisation. Sample coverage itself comes from the framebuffer's sample count,
    * which freedreno computes off the attachments (fd_set_framebuffer_state ->
    * util_framebuffer_get_num_samples) and emits with emit_msaa. So this bit is the
    * honest state for a multisample pass and not the thing that turns multisampling on.
    */
   /* (and clip_plane_enable: every clip distance the vertex stage writes is a plane in Metal,
    * which has no switch for them; fd6 masks the shader's clip distances with this) */
   /* (the K40's, 11-16) and points as Metal draws them: always the vertex function's [[point_size]] (Metal has no
    * fixed size), rasterized as squares with [[point_coord]] from their top left. The template's point_size was 0
    * and point_size_per_vertex off, so every MTLPrimitiveTypePoint drew nothing (System Check metal.setbytes.many:
    * 2048 points, not one pixel) */
   /* (2026-12-12, S2.1) and LINES one pixel wide, as Metal draws every line (it has no width to set; alioth_metal.m's
    * -setLineWidth: says so for any other): line_width was the template's 0, and freedreno a6xx programs exactly that
    * -- GRAS_SU_CNTL.linehalfwidth = line_width / 2 (fd6_rasterizer.cc) -- so every MTLPrimitiveTypeLine and LineStrip,
    * and every triangle drawn with MTLTriangleFillModeLines, rasterized NO fragment on the Adreno, silently. llvmpipe
    * takes MAX2(1, line_width) and softpipe draws thin lines whatever the width, so the PC's sweeps never saw it.
    * CoreAnimation fills a CAShapeLayer with exactly such lines on Metal -- one per scanline span, edges blended,
    * the interior not (render_path's Lines branch, pipelines ..._TcmaA2LlnXhf) -- and its circle was never drawn
    * (ca_metal_probe, 12-12) while the OpenGL ES arm, through st/mesa's line_width of GL's 1, drew it. Line mode,
    * last pixel and the rest stay GL's: the two arms' lines are the same picture then. */
   render->rast_templ = metal_rasterizer(device, zs_format != 0, samples, clip_planes);
   render->rast = device->pipe->create_rasterizer_state(device->pipe, &render->rast_templ);
   if (!render->blend || !render->dsa || !render->rast) {
      say(why, why_size, "%s would not make the fixed render state", rwa_device_name(device));
      goto fail;
   }

   /*
    * The quad and its one vec4 attribute, built for BOTH paths -- and the "both" is the
    * whole point, paid for on the device.
    *
    * A supplied vertex shader reads no attributes (refused above if it did), so it has
    * no use for a vertex buffer, and binding none looks like the tidy thing to do. It is
    * not: freedreno dereferences the bound vertex-element state with no NULL check at
    * all. fd6_emit_3d_state's FD6_GROUP_VTXSTATE case is
    *
    *     state = fd6_vertex_stateobj(ctx->vtx.vtx)->stateobj;
    *
    * and `stateobj` sits at offset 0x208 of that struct -- pipe[32] is 0x180,
    * strides[32] takes it to 0x200, num_elements to 0x204 and the pointer aligns to
    * 0x208. Binding NULL therefore faults at exactly 0x208, which is where every draw
    * with a supplied vertex shader died on the Adreno while the generated stage drew
    * correctly. softpipe tolerates it, so no test on this machine could have caught it.
    *
    * So both paths now take the same vertex state, the one the generated stage has
    * already drawn with on the device: the shader module is then the only thing that
    * differs between a proven draw and a new one. An attribute the vertex shader never
    * declares is simply never fetched into a register -- ir3 emits fetches for the
    * inputs the shader has -- which is the ordinary case of a GL program with more
    * arrays enabled than it reads.
    */
   /*
    * ... and a stage that FETCHES ATTRIBUTES gets the elements the descriptor describes
    * instead, in driver_location order, which is what build_vertex_state above is for.
    * The quad is still made: a function-constant-gated attribute the descriptor leaves
    * unconfigured is fetched from it at stride 0 rather than from an empty VFD slot,
    * and the generated stage and every attribute-less vertex module still draw with it.
    */
   render->velem = render->vstate.count
      ? device->pipe->create_vertex_elements_state(device->pipe, render->vstate.count,
                                                   render->vstate.element)
      : device->pipe->create_vertex_elements_state(device->pipe, 1,
           &(struct pipe_vertex_element){
              .src_offset = 0, .src_stride = 16, .vertex_buffer_index = 0,
              .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT });
   render->vbuf = pipe_buffer_create(device->screen, PIPE_BIND_VERTEX_BUFFER,
                                     PIPE_USAGE_DEFAULT, sizeof(rwa_quad_verts));
   if (!render->velem || !render->vbuf) {
      say(why, why_size, "%s would not make the quad a draw covers the attachment with",
          rwa_device_name(device));
      goto fail;
   }
   pipe_buffer_write(device->pipe, render->vbuf, 0, sizeof(rwa_quad_verts),
                     rwa_quad_verts);

   /* What the layout became, for a driver that has to fill the stream slots and for a
    * caller that wants to compare the mapping with the shader's own interface rather
    * than trust it (air_metal.h).
    */
   out.vertex_attribute_count = render->vstate.count;
   for (unsigned i = 0; i < render->vstate.count &&
                        i < ARRAY_SIZE(out.vertex_attribute_index); i++)
      out.vertex_attribute_index[i] = render->vstate.attribute[i];
   out.vertex_streams = render->vstate.stream_count;
   out.vertex_stream_mask = render->vstate.stream_mask;

   /* And which buffer indices of each stage are ARGUMENT BUFFERS. Metal's one table per
    * stage now holds three things -- a stream, an argument and a set -- and a driver
    * that could not tell them apart would hand a set's buffer to a shader expecting a
    * constant block. A set at an index the vertex descriptor also fetches from is
    * refused below for the same reason an argument at one is.
    */
   const char *fn = render->finfo.entry_point ? render->finfo.entry_point
                                             : "the fragment function";
   const char *vn = render->vinfo.entry_point ? render->vinfo.entry_point
                                              : "the vertex function";
   if (argbuf_mask_of(&render->finfo, fn, &out.fragment_argbuf_mask, why, why_size) != 0)
      goto fail;
   if (!render->generated_vertex &&
       argbuf_mask_of(&render->vinfo, vn, &out.vertex_argbuf_mask, why, why_size) != 0)
      goto fail;
   if (out.vertex_argbuf_mask & out.vertex_stream_mask) {
      unsigned both = out.vertex_argbuf_mask & out.vertex_stream_mask;

      say(why, why_size, "the vertex descriptor fetches attributes from buffer index %u "
                         "and %s declares an argument buffer there: Metal has one table "
                         "behind -setVertexBuffer:offset:atIndex: and an index is either "
                         "a stream or a set", ffs(both) - 1, vn);
      goto fail;
   }

   if (info)
      *info = out;
   module_seen(device->seen_vertex, &device->seen_vertex_count, vertex_bitcode, vertex_size, vertex_entry);
   module_seen(device->seen_fragment, &device->seen_fragment_count, fragment_bitcode, fragment_size, fragment_entry);
   device->seen_pipelines++;
   /* (2026-12-12, S2.0 d) its kind (rwa_device_render_kinds) */
   device->render_kinds[RWA_RK_PIPELINES]++;
   if (fragment_bitcode && render->finfo.fbfetch_targets) {
      device->render_kinds[RWA_RK_FBFETCH]++;
      if (render->finfo.fbfetch_targets & ~1u)
         device->render_kinds[RWA_RK_FBFETCH_ABOVE0]++;
   }
   if (shape->color_count == 2)
      device->render_kinds[RWA_RK_MRT2]++;
   else if (shape->color_count >= 3)
      device->render_kinds[RWA_RK_MRT3]++;
   {
      uint64_t t_end = os_time_get_nano();

      __atomic_fetch_add(&device->pipeline_times[0], 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&device->pipeline_times[1], t_translated - t_begin, __ATOMIC_RELAXED);
      __atomic_fetch_add(&device->pipeline_times[2], t_stages - t_translated, __ATOMIC_RELAXED);
      __atomic_fetch_add(&device->pipeline_times[3], t_end - t_stages, __ATOMIC_RELAXED);
   }
   return render;

fail:
   if (unlocked)
      device->lock(device->lock_context);
   rwa_render_destroy(render);
   return NULL;
}

struct rwa_render *
rwa_render_create(struct rwa_device *device,
                  const void *vertex_bitcode, size_t vertex_size,
                  const char *vertex_entry,
                  const void *fragment_bitcode, size_t fragment_size,
                  const char *fragment_entry,
                  const struct rwa_render_shape *shape,
                  struct rwa_render_info *info, char *why, size_t why_size)
{
   return render_create(device, vertex_bitcode, vertex_size, vertex_entry, fragment_bitcode, fragment_size,
                        fragment_entry, shape, NULL, NULL, info, why, why_size);
}

/* (2026-12-14, S2.5) air_metal.h */
struct rwa_render *
rwa_render_create_fc(struct rwa_device *device,
                     const void *vertex_bitcode, size_t vertex_size,
                     const char *vertex_entry,
                     const void *fragment_bitcode, size_t fragment_size,
                     const char *fragment_entry,
                     const struct rwa_render_shape *shape,
                     struct rwa_stage_constants *vertex_constants,
                     struct rwa_stage_constants *fragment_constants,
                     struct rwa_render_info *info, char *why, size_t why_size)
{
   if (vertex_constants)
      vertex_constants->refused = 0;
   if (fragment_constants)
      fragment_constants->refused = 0;
   return render_create(device, vertex_bitcode, vertex_size, vertex_entry, fragment_bitcode, fragment_size,
                        fragment_entry, shape, vertex_constants, fragment_constants, info, why, why_size);
}

/* (the K40's, 11-17) air_metal.h: the frontend's own split of a translation (nir_air.h air_translation_times) */
void
rwa_translation_times(uint64_t out[4])
{
   air_translation_times(out);
}

/* (the K40's, 11-17) air_metal.h */
void
rwa_device_pipeline_modules(struct rwa_device *device, uint64_t out[3])
{
   out[0] = device ? device->seen_pipelines : 0;
   out[1] = device ? device->seen_vertex_count : 0;
   out[2] = device ? device->seen_fragment_count : 0;
}

/* (2026-12-12, S2.0 d) air_metal.h */
unsigned
rwa_device_render_kinds(struct rwa_device *device, uint64_t *out, unsigned n)
{
   for (unsigned i = 0; i < n && i < RWA_RK_N; i++)
      out[i] = device ? device->render_kinds[i] : 0;
   return RWA_RK_N;
}

/* (the K40's, 11-17) air_metal.h */
void
rwa_device_pipeline_times(struct rwa_device *device, uint64_t out[4])
{
   for (unsigned i = 0; i < 4; i++)
      out[i] = device ? __atomic_exchange_n(&device->pipeline_times[i], 0, __ATOMIC_RELAXED) : 0;
}

/* (2026-12-10, W11 A2) freedreno's counters for the K40 port's switches (tools/mesa/fd-state-stream.patch:
 * hakios_fd_stat, in the order of freedreno_ringbuffer.h's enum hakios_fd_stat_index, RWA_BC_FD_STREAM_RINGS on), in
 * this library on the phone. A weak reference elsewhere: the PC checks build this file against a freedreno without
 * that patch, where it is NULL and the counts read 0. */
#if defined(__APPLE__)
extern uint64_t hakios_fd_stat[];
#else
extern uint64_t hakios_fd_stat[] __attribute__((weak));
#endif

static uint64_t *
fd_stat(void)
{
   return hakios_fd_stat;
}

/* (2026-12-09, W10 P0.3) air_metal.h; counted under the caller's lock, so read under it for exact numbers -- (W11 A2)
 * freedreno's own too: it counts inside the Gallium calls this library makes, under the same lock */
unsigned
rwa_device_bind_counts(struct rwa_device *device, uint64_t *out, unsigned n)
{
   unsigned filled = MIN2(n, (unsigned)RWA_BIND_COUNTS);
   uint64_t *fd = fd_stat();

   for (unsigned i = 0; i < filled; i++) {
      if (i >= RWA_BC_FD_STREAM_RINGS)
         out[i] = fd ? __atomic_exchange_n(&fd[i - RWA_BC_FD_STREAM_RINGS], 0, __ATOMIC_RELAXED) : 0;
      else
         out[i] = device ? __atomic_exchange_n(&device->bind_counts[i], 0, __ATOMIC_RELAXED) : 0;
   }
   return filled;
}

/* (2026-12-23) air_metal.h; summed under the caller's lock (rwa_render_draw, bind_stage), so read under it */
unsigned
rwa_device_draw_phases(struct rwa_device *device, uint64_t *out, unsigned n)
{
   unsigned filled = MIN2(n, (unsigned)RWA_DP_N);

   for (unsigned i = 0; i < filled; i++)
      out[i] = device ? __atomic_exchange_n(&device->draw_phase[i], 0, __ATOMIC_RELAXED) : 0;
   return filled;
}

/* (the K40's, 11-16) the caller's lock (air_metal.h) */
void
rwa_device_set_lock(struct rwa_device *device, void (*lock)(void *), void (*unlock)(void *), void *context)
{
   if (!device)
      return;
   device->lock = lock;
   device->unlock = unlock;
   device->lock_context = context;
}

void
rwa_render_destroy(struct rwa_render *render)
{
   if (!render)
      return;
   struct pipe_context *pipe = render->device->pipe;

   memset(&render->device->bound, 0, sizeof(render->device->bound));   /* (the K40's: rwa_device.bound says why) */
   render->device->lean_gen++;  /* (W11 A2: its address may come back as a new pipeline; rwa_device.draw_lean) */
   kept_drop(render->device);   /* (the K40's, 11-16: its own samplers may be what is kept bound, rwa_device.kept) */
   held_forget(render->device); /* (2026-12-09, W10: its vertex buffers are unbound below; rwa_device.held) */
   /* Unbound before deleted, each of them, for the reason delete_compute_state and
    * rwa_sampler_destroy give: a Gallium context holds a pointer to the state bound in
    * it, and softpipe's delete is a plain FREE, so a state deleted while bound leaves
    * the context holding freed memory until something is bound over it.
    */
   if (render->vs_cso) {
      pipe->bind_vs_state(pipe, NULL);
      pipe->delete_vs_state(pipe, render->vs_cso);
   }
   if (render->fs_cso) {
      pipe->bind_fs_state(pipe, NULL);
      pipe->delete_fs_state(pipe, render->fs_cso);
   }
   if (render->blend) {
      pipe->bind_blend_state(pipe, NULL);
      pipe->delete_blend_state(pipe, render->blend);
   }
   if (render->dsa) {
      pipe->bind_depth_stencil_alpha_state(pipe, NULL);
      pipe->delete_depth_stencil_alpha_state(pipe, render->dsa);
   }
   if (render->rast) {
      pipe->bind_rasterizer_state(pipe, NULL);
      pipe->delete_rasterizer_state(pipe, render->rast);
   }
   for (unsigned i = 0; i < ARRAY_SIZE(render->rast_variant); i++) {
      if (render->rast_variant[i])
         pipe->delete_rasterizer_state(pipe, render->rast_variant[i]);
      if (render->bias_variant[i])
         pipe->delete_rasterizer_state(pipe, render->bias_variant[i]);
   }
   if (render->velem) {
      /* Unbound before deleted, and the vertex buffer unbound with it: the context holds
       * a reference of its own to whatever is bound there (set_vertex_buffers took it),
       * and a draw does not clear it afterwards, so this is where it goes.
       */
      pipe->bind_vertex_elements_state(pipe, NULL);
      pipe->set_vertex_buffers(pipe, 0, NULL);
      pipe->delete_vertex_elements_state(pipe, render->velem);
   }
   if (render->vbuf)
      pipe_resource_reference(&render->vbuf, NULL);

   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++) {
      if (render->frag_own_sampler[i])
         pipe->delete_sampler_state(pipe, render->frag_own_sampler[i]);
      if (render->vert_own_sampler[i])
         pipe->delete_sampler_state(pipe, render->vert_own_sampler[i]);
   }

   ralloc_free(render->mem_ctx);
   free(render);
}

/*
 * Whether one attachment of a pass has the shape the pipeline was compiled for, in the
 * two ways that are not its pixel format.
 *
 * Metal spells "more than one sample" twice -- in the texture's TYPE
 * (MTLTextureType2DMultisample) and in its sampleCount -- and requires the pipeline's
 * sampleCount to be the attachment's. Both are checked, in both directions: a
 * multisample texture in a one-sample pass and a plain 2D texture in a multisample pass
 * are each a descriptor that disagrees with itself, and neither can be honoured by
 * halves. Gallium gives no second opinion to fall back on here, because a framebuffer's
 * sample count IS the attachment's resource's (util_framebuffer_get_num_samples): a
 * mismatch would silently become whatever the first attachment happened to be.
 */
static bool
attachment_shape_fits(const struct rwa_texture *t, unsigned samples, const char *what,
                      char *why, size_t why_size)
{
   unsigned want_type = samples > 1 ? RWA_TYPE_2D_MULTISAMPLE : RWA_TYPE_2D;
   if (t->shape.type != want_type) {
      say(why, why_size, "%s is a %s and a pass of %u sample%s per pixel renders into a %s",
          what, texture_type_name(t->shape.type), samples, samples == 1 ? "" : "s",
          texture_type_name(want_type));
      return false;
   }
   /* (the K40's, 11-17) a tile-only depth/stencil texture: its samples are the pass's, in the tiles */
   unsigned have = t->tile_only_samples ? t->tile_only_samples : t->res->nr_samples > 1 ? t->res->nr_samples : 1;
   if (have != samples) {
      say(why, why_size, "%s has %u sample%s per pixel and the pipeline was made for %u",
          what, have, have == 1 ? "" : "s", samples);
      return false;
   }
   return true;
}

/* (the K40's) what rwa_render_draw takes beyond the struct's first shape (air_metal.h) */
unsigned
rwa_draw_features(void)
{
   return RWA_DRAW_INDIRECT | RWA_DRAW_CLEAR_EACH | RWA_DRAW_DEPTH_CLAMP | RWA_DRAW_TILE_RESOLVE |
          RWA_DRAW_RENDER_SIZE;
}

int
rwa_render_draw(struct rwa_render *render, const struct rwa_draw *draw,
                char *why, size_t why_size)
{
   struct rwa_device *device = render->device;
   struct pipe_context *pipe = device->pipe;
   const char *fname = render->finfo.entry_point ? render->finfo.entry_point
                                                 : "the fragment shader";

   if (!draw) {
      say(why, why_size, "a draw with no description");
      return -1;
   }
   /* (2026-12-23) HAKIOS_METAL_DRAW_PHASES=1: this draw's phases timed, each from the end of the one before
    * (rwa_device.draw_phases, RWA_DP_*; the two stages' binding is bind_stage's own two) */
   const bool phases = device->draw_phases;
   uint64_t mark = phases ? os_time_get_nano() : 0;
   /* (the K40's, 11-18) A pipeline's first draw waits for its stages' compile -- freedreno's initial variants, on the
    * ir3q threads -- WITHOUT the caller's lock. Inside the draw it waited holding it (ir3_get_shader, from fd6's
    * program emit), and every other thread's Metal call stood behind it: metal_stats "the library's lock held
    * longest 11.24 ms, for render_draw" in Flutter Check's later launch (round b100). The caller takes the lock for
    * each call, so letting it go here, before this call has touched the context, is what happens between two calls
    * anyway. ir3_get_shader is what freedreno's threaded context calls from the application's thread. A vertex and
    * a fragment state ARE ir3_shader_states (ir3_gallium.c's create_vs/fs_state); a compute one is not (b111). */
   if (!render->stages_ready && !device->software) {
      if (device->unlock)
         device->unlock(device->lock_context);
      ir3_get_shader((struct ir3_shader_state *)render->vs_cso);
      ir3_get_shader((struct ir3_shader_state *)render->fs_cso);
      if (device->lock)
         device->lock(device->lock_context);
      render->stages_ready = true;
      if (phases)
         phase_mark(device, RWA_DP_COMPILE_WAIT, &mark);
   }
   /* The attachments of the pass must be the attachments the pipeline was compiled for:
    * Metal requires the render pass descriptor's colour formats to match the pipeline
    * state's, and a fragment shader writing a colour a different format would read back
    * as the right bits the wrong way.
    */
   if (draw->color_count != render->shape.color_count) {
      say(why, why_size, "drawn into %u colour attachments and the pipeline was made for "
                         "%u", draw->color_count, render->shape.color_count);
      return -1;
   }
   /* And the depth attachment either is there or is not, on both sides. Metal requires
    * the pass's formats to be the pipeline's; a pass with a depth texture the pipeline
    * knows nothing of would be tested against state the pipeline was not compiled with,
    * and a pipeline made for depth drawn without one would quietly do no test -- which
    * is the failure that reads as "depth testing does not work here".
    */
   bool split = split_zs_formats(render->shape.depth_format, render->shape.stencil_format);
   unsigned zs_format = split ? METAL_DEPTH32_FLOAT_STENCIL8 : render->shape.depth_format
                         ? render->shape.depth_format : render->shape.stencil_format;
   if (!!draw->depth != !!zs_format) {
      say(why, why_size, "%s and %s", draw->depth ? "the pass has a depth attachment"
                                                  : "the pass has no depth attachment",
          zs_format ? "the pipeline was made with one" : "the pipeline was made without one");
      return -1;
   }
   if (draw->depth && draw->depth->split_zs != split) {
      say(why, why_size, "the pass and pipeline disagree on separate depth and stencil attachments");
      return -1;
   }

   enum mesa_prim prim;
   if (!mesa_prim_from_metal(draw->primitive, &prim, why, why_size))
      return -1;
   /* (the K40's) an indirect draw: its counts are in GPU memory for the GPU to read, so what
    * is checked of them here is that the arguments are inside their buffer and aligned */
   bool indirect = draw->indirect_buffer != NULL;
   if (indirect) {
      size_t words = draw->index_buffer ? 5 : 4;
      if (draw->indirect_offset % 4 != 0 ||
          draw->indirect_offset + words * 4 > rwa_buffer_size(draw->indirect_buffer)) {
         say(why, why_size, "an indirect draw whose %zu argument words at offset %zu are not "
                            "inside their %zu-byte buffer, four-byte aligned", words,
             draw->indirect_offset, rwa_buffer_size(draw->indirect_buffer));
         return -1;
      }
      if (render->generated_vertex) {
         say(why, why_size, "an indirect draw of the generated full-screen quad, whose four "
                            "corners are this library's own and not the GPU's to count");
         return -1;
      }
      if (draw->index_buffer && draw->index_buffer_offset != 0) {
         say(why, why_size, "an indexed indirect draw from byte %zu of its index buffer: the "
                            "GPU's indirect draw starts the indices at the buffer's first byte",
             draw->index_buffer_offset);
         return -1;
      }
   }
   if (!indirect && draw->vertex_count == 0) {
      /* A draw of no vertices is the quad trap from the other side: it rasterises
       * nothing and leaves every attachment as it was, which reads like a shader that
       * stored nothing rather than like a draw that never ran.
       */
      say(why, why_size, "a draw of no vertices, which would leave every attachment as it "
                         "is");
      return -1;
   }

   /*
    * Indexed or not, and everything the index buffer has to satisfy before a draw is
    * made of it. rwa_draw's comment carries the reasons; this is the order they are
    * checked in, which is cheapest-and-most-wrong first: the type decides the size, the
    * size decides whether the offset converts to Gallium's element start at all, and
    * only then is it worth reading the indices.
    *
    * `index_size` 0 below means "not indexed" exactly as it does in pipe_draw_info, so
    * the draw at the bottom reads one field and not a flag plus a field.
    */
   unsigned index_size = 0, index_start = 0;
   unsigned min_index = draw->vertex_start;
   unsigned max_index = draw->vertex_start + draw->vertex_count - 1;
   /* (the K40's) min_index/max_index are what the draw reads: true for a non-indexed draw,
    * and for an indexed one only when its indices were walked (index_range) */
   bool index_bounds = true;
   if (!draw->index_buffer) {
      /* Metal's non-indexed forms have no baseVertex and no index type or offset to
       * give. A caller that filled one in asked for something -drawPrimitives: cannot
       * express -- or is a driver whose copy of this struct is a different shape, which
       * is the same sentence and the more likely one.
       */
      if (draw->base_vertex != 0 || draw->index_type != 0 ||
          draw->index_buffer_offset != 0) {
         say(why, why_size, "a draw with no index buffer, and a base vertex of %d, index "
                            "type %u and index buffer offset %zu: -drawPrimitives: has "
                            "none of the three", draw->base_vertex, draw->index_type,
             draw->index_buffer_offset);
         return -1;
      }
      if (render->generated_vertex && draw->vertex_start + draw->vertex_count > 4) {
         say(why, why_size, "vertices %u..%u of the generated full-screen quad, which has "
                            "four (0..3)", draw->vertex_start,
             draw->vertex_start + draw->vertex_count - 1);
         return -1;
      }
   } else {
      if (draw->vertex_start != 0) {
         say(why, why_size, "an indexed draw starting at vertex %u: Metal's indexed draws "
                            "have no vertexStart, and where the indices start is the index "
                            "buffer offset", draw->vertex_start);
         return -1;
      }
      if (!index_size_from_metal(draw->index_type, &index_size, why, why_size))
         return -1;
   }
   if (draw->index_buffer && !indirect) {
      /* Apple's own rule, in Apple's own words in MTLRenderCommandEncoder.h:
       * "indexBufferOffset must be a multiple of the index size". Gallium counts the
       * start in elements, so this division is the whole of the conversion and it has to
       * be exact.
       */
      if (draw->index_buffer_offset % index_size != 0) {
         say(why, why_size, "an index buffer offset of %zu bytes with %s, whose indices "
                            "are %u bytes each: Metal requires the offset to be a "
                            "multiple of the index size", draw->index_buffer_offset,
             index_type_name(draw->index_type), index_size);
         return -1;
      }
      size_t need = draw->index_buffer_offset + (size_t)draw->vertex_count * index_size;
      size_t have = rwa_buffer_size(draw->index_buffer);
      if (need > have) {
         /* Not a formality: past the end, softpipe reads index 0 instead ("if the index
          * buffer would overflow we return index 0", draw_private.h's DRAW_GET_IDX) and
          * a6xx clamps the draw against max_indices computed from the resource's width.
          * Both of those are a picture, and neither is the one that was asked for.
          */
         say(why, why_size, "%u indices of %u bytes at offset %zu want %zu bytes of an "
                            "index buffer that holds %zu", draw->vertex_count, index_size,
             draw->index_buffer_offset, need, have);
         return -1;
      }
      index_start = (unsigned)(draw->index_buffer_offset / index_size);
      /* (the K40's) walked only where the answer is used (index_range says why): otherwise
       * the bounds are unknown, Gallium is told so, and the vertex streams' end checks below
       * are left to the hardware's fetch size */
      if (render->generated_vertex || device->index_walk) {
         index_range((const uint8_t *)rwa_buffer_map(draw->index_buffer) +
                     draw->index_buffer_offset, draw->vertex_count, index_size, &min_index,
                     &max_index);
         index_bounds = true;
      } else {
         min_index = 0;
         max_index = ~0u;
         index_bounds = false;
      }
      /* The generated vertex stage's own quad has four corners and this library owns the
       * buffer they are in, so an index past it is not the application's mistake to make
       * -- it is a fetch outside a resource of ours, and both back ends answer one with
       * a vertex rather than an error. This is the indexed form of the vertex_start
       * check above, with base_vertex where Metal puts it.
       */
      if (render->generated_vertex) {
         int64_t low = (int64_t)min_index + draw->base_vertex;
         int64_t high = (int64_t)max_index + draw->base_vertex;
         if (low < 0 || high > 3) {
            say(why, why_size, "indices %u..%u and a base vertex of %d, which is vertices "
                               "%lld..%lld of the generated full-screen quad, and it has "
                               "four (0..3)", min_index, max_index, draw->base_vertex,
                (long long)low, (long long)high);
            return -1;
         }
      }
   }
   /* Metal's instanceCount, with zero read as one: see rwa_draw. An instance count of
    * one is what every draw this library made before this field existed asked for, and
    * what Metal's non-instanced forms mean.
    */
   unsigned instances = draw->instance_count ? draw->instance_count : 1;

   /*
    * THE VERTEX STREAMS, checked here -- before a surface or a binding is made, so a
    * refusal costs nothing to undo -- and bound further down with the elements.
    *
    * This runs only for a pipeline whose vertex stage fetches attributes. Every other
    * draw binds the library's own quad at slot 0, exactly as it did before the layout
    * existed, and passes nothing here.
    */
   const struct rwa_vertex_state *vst = &render->vstate;
   int64_t low_vertex = (int64_t)min_index + (index_size ? draw->base_vertex : 0);
   int64_t high_vertex = (int64_t)max_index + (index_size ? draw->base_vertex : 0);
   for (unsigned k = 0; vst->count && k < RWA_MAX_VERTEX_BUFFERS; k++) {
      if (!(vst->stream_mask & (1u << k)))
         continue;
      const struct rwa_vertex_stream *s =
         k < draw->vertex_stream_count && draw->vertex_streams ? &draw->vertex_streams[k]
                                                               : NULL;
      if (!s || !s->buffer) {
         say(why, why_size, "the vertex descriptor fetches from buffer index %u and "
                            "nothing is bound there (the draw covers %u stream slot%s): "
                            "the fetch would read whatever that slot held", k,
             draw->vertex_stream_count, draw->vertex_stream_count == 1 ? "" : "s");
         return -1;
      }
      size_t have = rwa_buffer_size(s->buffer);
      if (s->offset > have) {
         say(why, why_size, "vertex stream %u is bound at offset %zu of a buffer that "
                            "holds %zu bytes", k, s->offset, have);
         return -1;
      }
      /* The element this draw's last vertex reads, against what is left of the buffer.
       * Only a PER-VERTEX stream is bounded this way: which element an instanced stream
       * reads is the hardware's arithmetic over the base instance and the divisor, and a
       * bound computed from the wrong formula would refuse legal draws (air_metal.h).
       */
      /* (and not for an indirect draw, whose vertex range only the GPU knows, nor -- the
       * K40's, 11-13 -- an indexed draw whose indices were not walked: index_range) */
      if (indirect || !index_bounds || !(vst->per_vertex & (1u << k)))
         continue;
      int64_t first = (int64_t)s->offset + (int64_t)vst->stride[k] * low_vertex;
      if (first < 0) {
         say(why, why_size, "vertex %lld of stream %u is %lld bytes before the start of "
                            "its buffer: a base vertex of %d at a stride of %u",
             (long long)low_vertex, k, (long long)-first, draw->base_vertex,
             vst->stride[k]);
         return -1;
      }
      size_t need = (size_t)((int64_t)s->offset +
                             (int64_t)vst->stride[k] * high_vertex) + vst->bytes[k];
      if (need > have) {
         say(why, why_size, "vertex %lld of stream %u ends %zu bytes into a buffer that "
                            "holds %zu: %u attribute byte%s at a stride of %u from offset "
                            "%zu", (long long)high_vertex, k, need, have, vst->bytes[k],
             vst->bytes[k] == 1 ? "" : "s", vst->stride[k], s->offset);
         return -1;
      }
   }

   /* Each colour attachment: a 2D texture, made as a render target, of the format the
    * pipeline was compiled for, and all the same size -- one render pass has one size.
    */
   unsigned samples = render->shape.sample_count ? render->shape.sample_count : 1;
   unsigned w = 0, h = 0;
   /* (the K40's, 11-16) attachments resolved in the tiles: one-sample textures of a pass of draw->tile_samples */
   unsigned tile_mask = draw->tile_resolve_mask & ((1u << draw->color_count) - 1);
   if (tile_mask) {
      if (draw->tile_samples != samples || samples < 2) {
         say(why, why_size, "a resolve in the tiles at %u samples and the pipeline was made for %u", draw->tile_samples,
             samples);
         return -1;
      }
      if (!device->screen->caps.surface_sample_count) {
         say(why, why_size, "%s cannot render a one-sample texture at %u samples (no surface sample count)",
             rwa_device_name(device), samples);
         return -1;
      }
   }
   /* (2026-12-10, W11 A2) HAKIOS_METAL_DRAW_LEAN=1: the checks below passed for this pipeline, these attachments and
    * this tile mask at the last draw, and nothing they read can have changed since unless lean_gen has (a texture's
    * shape, usage and format are fixed for its life; the pipeline's are its own) -- so they pass again, and the size
    * they found is the pass's (rwa_device.lean_att) */
   const bool att_known = device->draw_lean && device->lean_att.gen == device->lean_gen &&
                          device->lean_att.render == render && device->lean_att.color_count == draw->color_count &&
                          device->lean_att.tile_mask == tile_mask && device->lean_att.depth == draw->depth &&
                          draw->color_count <= PIPE_MAX_COLOR_BUFS && (draw->color || draw->color_count == 0) &&
                          (draw->color_count == 0 ||
                           memcmp(device->lean_att.color, draw->color, draw->color_count * sizeof(draw->color[0])) == 0);
   if (att_known) {
      w = device->lean_att.w;
      h = device->lean_att.h;
      device->bind_counts[RWA_BC_LEAN_ATTACH]++;
   }
   for (unsigned i = 0; !att_known && i < draw->color_count; i++) {
      struct rwa_texture *t = draw->color ? draw->color[i] : NULL;
      if (!t) {
         say(why, why_size, "colour attachment %u is not a texture", i);
         return -1;
      }
      /* (the K40's, 11-17) the name formatted only for the message (as for buffers in check_bindings) */
      if (!attachment_shape_fits(t, tile_mask & (1u << i) ? 1 : samples, "a colour attachment", why,
                                 why_size)) {
         char what[48];

         snprintf(what, sizeof(what), "colour attachment %u", i);
         (void)attachment_shape_fits(t, tile_mask & (1u << i) ? 1 : samples, what, why, why_size);
         return -1;
      }
      if (!(t->res->bind & PIPE_BIND_RENDER_TARGET)) {
         say(why, why_size, "colour attachment %u (%s) was made without "
                            "MTLTextureUsageRenderTarget", i, t->format_name);
         return -1;
      }
      if (t->shape.pixel_format != render->shape.color_format[i]) {
         say(why, why_size, "colour attachment %u is pixel format %u and the pipeline's "
                            "attachment %u is %u", i, t->shape.pixel_format, i,
             render->shape.color_format[i]);
         return -1;
      }
      unsigned tw = t->shape.width;
      unsigned th = t->shape.height ? t->shape.height : 1;
      /* (2026-12-12, S2.1) HAKIOS_METAL_MIXED_SIZES=1: the pass's area is the smallest attachment's, each taken at
       * the size its render surface has (its level of its resource: texture_surface's) -- rwa_device.mixed_sizes */
      if (device->mixed_sizes) {
         tw = texture_width(t);
         th = MAX2(texture_height(t), 1u);
         w = i == 0 ? tw : MIN2(w, tw);
         h = i == 0 ? th : MIN2(h, th);
         continue;
      }
      if (i == 0) {
         w = tw;
         h = th;
      } else if (tw != w || th != h) {
         say(why, why_size, "colour attachment %u is %ux%u and attachment 0 is %ux%u", i,
             tw, th, w, h);
         return -1;
      }
   }

   /* The depth/stencil attachment, by the same checks and one more: it is the only
    * attachment whose format decides which Gallium binding it needed, so a texture made
    * without MTLTextureUsageRenderTarget has no PIPE_BIND_DEPTH_STENCIL and could not be
    * a zsbuf at all.
    */
   if (draw->depth && !att_known) {
      struct rwa_texture *t = draw->depth;
      if (!attachment_shape_fits(t, samples, "the depth attachment", why, why_size))
         return -1;
      if (!format_is_depth_stencil(t->res->format)) {
         say(why, why_size, "the depth attachment is %s, which is a colour format",
             t->format_name);
         return -1;
      }
      if (t->shape.pixel_format != zs_format) {
         say(why, why_size, "the depth attachment is pixel format %u and the pipeline's is "
                            "%u", t->shape.pixel_format, zs_format);
         return -1;
      }
      if (!(t->res->bind & PIPE_BIND_DEPTH_STENCIL)) {
         say(why, why_size, "the depth attachment (%s) was made without "
                            "MTLTextureUsageRenderTarget, so the GPU was never told it "
                            "could be drawn into", t->format_name);
         return -1;
      }
      unsigned tw = t->shape.width;
      unsigned th = t->shape.height ? t->shape.height : 1;
      if (device->mixed_sizes) {     /* (S2.1: as the colour attachments above) */
         tw = texture_width(t);
         th = MAX2(texture_height(t), 1u);
      }
      if (draw->color_count == 0) {
         w = tw;        /* a depth-only pass: the depth attachment is the pass's size */
         h = th;
      } else if (device->mixed_sizes) {
         w = MIN2(w, tw);
         h = MIN2(h, th);
      } else if (tw != w || th != h) {
         say(why, why_size, "the depth attachment is %ux%u and colour attachment 0 is %ux%u",
             tw, th, w, h);
         return -1;
      }
   }
   /* (2026-12-10, W11 A2) passed: kept for the next draw (att_known above) */
   if (device->draw_lean && !att_known && draw->color_count <= PIPE_MAX_COLOR_BUFS) {
      device->lean_att.render = render;
      device->lean_att.color_count = draw->color_count;
      for (unsigned i = 0; i < draw->color_count; i++)
         device->lean_att.color[i] = draw->color[i];
      device->lean_att.depth = draw->depth;
      device->lean_att.tile_mask = tile_mask;
      device->lean_att.w = w;
      device->lean_att.h = h;
      device->lean_att.gen = device->lean_gen;
   }
   /* (2026-12-12, S2.1) HAKIOS_METAL_MIXED_SIZES=1: the pass's renderTargetWidth / Height, when given and smaller than
    * its attachments (Metal's rule says it is never larger). Applied after lean_att, which keeps the attachments' own
    * size, so that its key needs no more than it has. */
   if (device->mixed_sizes) {
      if (draw->render_width && draw->render_width < w)
         w = draw->render_width;
      if (draw->render_height && draw->render_height < h)
         h = draw->render_height;
   }
   if (phases)
      phase_mark(device, RWA_DP_CHECKS, &mark);


   /* Everything each stage declares has to be bound, the same check a dispatch makes.
    * (2026-12-10, W11 A2) HAKIOS_METAL_DRAW_LEAN=1: check_bindings_lean, the same answers. */
   if ((device->draw_lean
           ? check_bindings_lean(device, 0, &render->finfo, render->frag_slots, &draw->fragment,
                                 draw->fragment_buffer_table, draw->fragment_buffer_table_count, fname,
                                 why, why_size)
           : check_bindings(device, &render->finfo, render->frag_slots, &draw->fragment,
                            draw->fragment_buffer_table, draw->fragment_buffer_table_count, fname, why,
                            why_size)) != 0)
      return -1;
   const char *vname = NULL;
   if (!render->generated_vertex) {
      vname = render->vinfo.entry_point ? render->vinfo.entry_point : "the vertex shader";
      if ((device->draw_lean
              ? check_bindings_lean(device, 1, &render->vinfo, render->vert_slots, &draw->vertex,
                                    draw->vertex_buffer_table, draw->vertex_buffer_table_count, vname,
                                    why, why_size)
              : check_bindings(device, &render->vinfo, render->vert_slots, &draw->vertex,
                               draw->vertex_buffer_table, draw->vertex_buffer_table_count, vname, why,
                               why_size)) != 0)
         return -1;
   }
   if (phases)
      phase_mark(device, RWA_DP_BIND_CHECKS, &mark);

   /* The framebuffer, from the caller's own textures. create_surface wants a context,
    * so it is a draw-time cost and not a pipeline one, and it is released again below
    * before the caller may destroy the textures under it.
    */
   struct pipe_surface *surf[PIPE_MAX_COLOR_BUFS] = { 0 };
   struct pipe_surface *zsurf = NULL;
   /* pipe_framebuffer_state.samples is filled in although nothing here reads it: both
    * drivers take the pass's sample count off the attachments instead
    * (util_framebuffer_get_num_samples ignores this field whenever there is one), and a
    * field left at zero that happens to mean "one sample" is a thing to be found out by
    * the next driver rather than by this comment.
    */
   struct pipe_framebuffer_state fb = { .width = w, .height = h,
                                        .nr_cbufs = draw->color_count,
                                        .samples = samples };
   /* (the K40's) each attachment's KEPT surface (texture_surface), not one made for this draw:
    * freedreno compares the framebuffer by its surfaces, and a new one every draw made every
    * draw a pass of its own -- the whole attachment through the tiles and back each time
    */
   for (unsigned i = 0; i < draw->color_count; i++) {
      surf[i] = tile_mask & (1u << i) ? texture_tile_surface(device, draw->color[i], samples)
                                      : texture_surface(device, draw->color[i]);
      if (!surf[i]) {
         say(why, why_size, "%s would not make a render surface of colour attachment %u%s",
             rwa_device_name(device), i, tile_mask & (1u << i) ? " at the pass's sample count" : "");
         return -1;
      }
      fb.cbufs[i] = surf[i];
   }
   if (draw->depth) {
      /* (the K40's, 11-17) a tile-only one at the pass's samples over its one-sample resource */
      zsurf = draw->depth->tile_only_samples ? texture_tile_surface(device, draw->depth, samples)
                                             : texture_surface(device, draw->depth);
      if (!zsurf) {
         say(why, why_size, "%s would not make a render surface of the depth attachment",
             rwa_device_name(device));
         return -1;
      }
      fb.zsbuf = zsurf;
   }
   pipe->set_framebuffer_state(pipe, &fb);
   if (phases)
      phase_mark(device, RWA_DP_FRAMEBUFFER, &mark);

   /* The viewport, and now its z as well. Gallium's window depth is
    * clip_z/w * scale[2] + translate[2], and with clip_halfz (the rasterizer state
    * above) the depth range [znear, zfar] is scale = zfar - znear, translate = znear --
    * which is what util_viewport_zmin_zmax reads back out of it (util/u_viewport.h, and
    * freedreno hands exactly that to GRAS_CL_Z_CLAMP). The default is { 0, 1 }, the
    * identity, which is the 1.0/0.0 every draw before depth existed used.
    */
   float znear = draw->depth_range ? draw->depth_range[0] : 0.0f;
   float zfar = draw->depth_range ? draw->depth_range[1] : 1.0f;
   /* (the K40's) MTLViewport's rectangle, where one was given: the same transform over it instead of over the
    * whole attachment -- its centre for the translation, half its size for the scale, y still negative.
    *
    * A NEGATIVE height is a viewport turned upside down, and SpriteKit's own: an SKView draws into its drawable
    * through { 0, 2436, 1125, -2436 }. The transform needs nothing for it -- originY + height/2 is still the
    * centre and -height/2 is now a positive scale -- so only an empty or NaN one is refused. And it is refused
    * with the framebuffer UNBOUND first: these surfaces are in the context's framebuffer state already, and
    * destroying them under it (what this did) freed what the next draw's set_framebuffer_state then released
    * again -- SpriteKit's second such draw aborted the process (System Check, 2026-11-09). */
   bool flipped = false;
   struct pipe_viewport_state vp;
   if (draw->viewport) {
      float vx = draw->viewport[0], vy = draw->viewport[1], vw = draw->viewport[2], vh = draw->viewport[3];

      if (!(fabsf(vw) > 0.0f) || !(fabsf(vh) > 0.0f)) {
         /* (the surfaces are the textures' own and stay: nothing here to free) */
         say(why, why_size, "a viewport of %gx%g has nothing in it", vw, vh);
         return -1;
      }
      flipped = vh < 0.0f;
      vp = (struct pipe_viewport_state){
         .scale = { vw / 2.0f, -(vh / 2.0f), zfar - znear },
         .translate = { vx + vw / 2.0f, vy + vh / 2.0f, znear } };
   } else
   vp = (struct pipe_viewport_state){
      /* The y scale is NEGATIVE, and that is Metal's rule rather than a convention picked
       * here. Metal's render-target origin is the top left and its NDC y points up, so clip
       * y = +1 belongs in memory row 0; a positive y scale puts clip y = -1 there, which is
       * OpenGL's drawable rule and what this code did until now (docs/metal.md 10.28). Mesa
       * negates y in exactly this place, for exactly this reason, when it draws to a window.
       *
       * It is landed only now because until the varying was fixed (10.32) nothing could see
       * it: every draw of the corpus either writes a constant or samples one fixed texel, and
       * over a constant an orientation is invisible. The sixteen-pixel grid of 10.32 is what
       * it is landed against -- it must turn from (100+x, 200+y, ...) into
       * (100+x, 200+(3-y), ...), the texture mirrored vertically, on both back ends.
       */
      .scale = { w / 2.0f, -(h / 2.0f), zfar - znear },
      .translate = { w / 2.0f, h / 2.0f, znear } };
   /* (the K40's, 11-16) each of these bound only when it differs from what is bound (rwa_device.bound) */
   if (!device->bound.viewport_set || memcmp(&device->bound.viewport, &vp, sizeof(vp))) {
      pipe->set_viewport_states(pipe, 0, 1, &vp);
      device->bound.viewport = vp;
      device->bound.viewport_set = true;
   }

   if (device->bound.blend != render->blend) {
      pipe->bind_blend_state(pipe, render->blend);
      device->bound.blend = render->blend;
   }
   /* The caller's depth/stencil state, or the pipeline's zeroed one, which is Metal's
    * behaviour with no MTLDepthStencilState set: no test and no write.
    *
    * (the K40's) The caller's as far as this pass's attachment goes: only the aspects it has
    * (depth_stencil_for). A Stencil8 attachment is a Depth32Float_Stencil8 underneath
    * (rwa_texture_create), whose depth is no aspect of it.
    */
   void *dsa = render->dsa;
   if (draw->depth_stencil) {
      bool has_stencil = draw->depth && format_has_stencil(draw->depth->res->format);
      bool has_depth = draw->depth && !metal_stencil_only(draw->depth->shape.pixel_format) &&
                       format_has_depth(draw->depth->res->format);
      if (!(dsa = depth_stencil_for(draw->depth_stencil, has_depth, has_stencil))) {
         say(why, why_size, "%s would not make the depth/stencil state without the aspects "
                            "this pass's attachment has not got", rwa_device_name(device));
         return -1;
      }
   }
   if (device->bound.dsa != dsa) {
      pipe->bind_depth_stencil_alpha_state(pipe, dsa);
      device->bound.dsa = dsa;
   }
   /* Metal keeps the reference value on the encoder and not in the state object, so it
    * is set per draw. Gallium's is one byte per face, which is the stencil buffer's
    * width; Metal's is a uint32.
    *
    * (2026-12-22, issue #11) CLAMPED to 255, as Apple's Metal does (measured: metal2vulkan; System Check
    * metal.stencil.ref) -- a reference of 259 tests and replaces as 255. It was masked to the low byte, which made 259
    * a 3. HAKIOS_METAL_STENCIL_CLAMP=0 (rwa_device.stencil_ref_mask): masked, as before.
    */
   unsigned ref_front = draw->stencil_reference[0], ref_back = draw->stencil_reference[1];
   struct pipe_stencil_ref sref = {
      .ref_value = { (uint8_t)(device->stencil_ref_mask ? ref_front & 0xff : MIN2(ref_front, 255u)),
                     (uint8_t)(device->stencil_ref_mask ? ref_back & 0xff : MIN2(ref_back, 255u)) } };
   if (!device->bound.stencil_ref_set || memcmp(&device->bound.stencil_ref, &sref, sizeof(sref))) {
      pipe->set_stencil_ref(pipe, sref);
      device->bound.stencil_ref = sref;
      device->bound.stencil_ref_set = true;
   }
   /* (the K40's) The encoder's rasterizer state, as a variant of the pipeline's: Metal's cull
    * mode is Gallium's cull_face number for number (none, front, back); its winding is the
    * front face in Metal's own y-up sense, which is GL's, and this viewport is inverted the
    * way st/mesa inverts it for a window -- so CounterClockwise is front_ccw unchanged, as st
    * hands GL's through there. The scissor is the framebuffer's rows from the top, Metal's
    * origin and Gallium's alike.
    */
   unsigned cull = draw->cull_mode <= 2 ? draw->cull_mode : 0;
   bool lines = draw->fill_lines != 0;
   /* an upside-down viewport (above) turns window-space winding over, and Metal's front face is
    * decided before the viewport: so it turns front_ccw over too */
   bool ccw = (draw->front_ccw != 0) != flipped;
   /* (the K40's, 11-16) MTLDepthClipModeClamp: no clipping at the near and far planes, the depth clamped instead */
   bool clamp = draw->depth_clamp != 0;
   unsigned variant = cull | (ccw ? 4 : 0) | (draw->scissor ? 8 : 0) | (lines ? 16 : 0) | (clamp ? 32 : 0);
   void *rast = render->rast;
   void *stale = NULL;
   bool bias = draw->depth_bias &&
               (draw->depth_bias[0] != 0.0f || draw->depth_bias[1] != 0.0f);
   struct pipe_rasterizer_state rs = render->rast_templ;
   rs.cull_face = cull == 1 ? PIPE_FACE_FRONT : cull == 2 ? PIPE_FACE_BACK : PIPE_FACE_NONE;
   rs.front_ccw = ccw;
   rs.scissor = draw->scissor != NULL;
   rs.fill_front = rs.fill_back = lines ? PIPE_POLYGON_MODE_LINE : PIPE_POLYGON_MODE_FILL;
   if (clamp) {
      rs.depth_clip_near = rs.depth_clip_far = 0;
      rs.depth_clamp = 1;
   }
   if (bias) {
      /* (the K40's) -setDepthBias:slopeScale:clamp:, Gallium's polygon offset number for
       * number; one variant a key, the old one let go only once the new one is bound
       */
      if (!render->bias_variant[variant] ||
          memcmp(render->bias_value[variant], draw->depth_bias, sizeof(render->bias_value[0]))) {
         rs.offset_tri = rs.offset_line = rs.offset_point = 1;
         rs.offset_units = draw->depth_bias[0];
         rs.offset_scale = draw->depth_bias[1];
         rs.offset_clamp = draw->depth_bias[2];
         void *made = pipe->create_rasterizer_state(pipe, &rs);
         if (made) {
            stale = render->bias_variant[variant];
            render->bias_variant[variant] = made;
            memcpy(render->bias_value[variant], draw->depth_bias, sizeof(render->bias_value[0]));
         }
      }
      if (render->bias_variant[variant])
         rast = render->bias_variant[variant];
   } else if (variant) {
      if (!render->rast_variant[variant])
         render->rast_variant[variant] = pipe->create_rasterizer_state(pipe, &rs);
      if (render->rast_variant[variant])
         rast = render->rast_variant[variant];
   }
   /* (the K40's) the blend colour, which is encoder state in Metal: the given one or Metal's
    * own default of zero, every draw, so no draw blends against the one before's
    */
   {
      struct pipe_blend_color bc = { { 0 } };
      if (draw->blend_color)
         memcpy(bc.color, draw->blend_color, sizeof(bc.color));
      if (!device->blend_color_set || memcmp(device->blend_color, bc.color, sizeof(bc.color))) {
         pipe->set_blend_color(pipe, &bc);
         memcpy(device->blend_color, bc.color, sizeof(bc.color));
         device->blend_color_set = true;
      }
   }
   if (draw->scissor) {
      unsigned x0 = MIN2(draw->scissor[0], fb.width), y0 = MIN2(draw->scissor[1], fb.height);
      const struct pipe_scissor_state sc = {
         .minx = x0, .miny = y0,
         .maxx = MIN2(x0 + draw->scissor[2], fb.width),
         .maxy = MIN2(y0 + draw->scissor[3], fb.height) };
      /* (2026-12-10, W11 A2) HAKIOS_METAL_DRAW_LEAN=1: set only when it differs from what this library set last --
       * freedreno marks the scissor dirty at every set and builds its state group again (fd6 FD6_GROUP_SCISSOR). Only
       * this line sets the context's scissor; freedreno's blitter puts back what it saved (fd_blitter_pipe_end), a
       * framebuffer change leaves it as it is (its disabled-scissor rectangle is its own), and a new batch emits it
       * again by itself (fd_context_all_dirty). */
      if (device->draw_lean && device->lean_scissor_set && memcmp(&device->lean_scissor, &sc, sizeof(sc)) == 0) {
         device->bind_counts[RWA_BC_LEAN_SCISSOR]++;
      } else {
         pipe->set_scissor_states(pipe, 0, 1, &sc);
         device->lean_scissor = sc;
         device->lean_scissor_set = device->draw_lean;
      }
   }
   if (device->bound.rast != rast) {
      pipe->bind_rasterizer_state(pipe, rast);
      device->bound.rast = rast;
   }
   if (stale)
      pipe->delete_rasterizer_state(pipe, stale);   /* (unbound now: the batch keeps what it used) */
   if (device->bound.vs != render->vs_cso) {
      pipe->bind_vs_state(pipe, render->vs_cso);
      device->bound.vs = render->vs_cso;
   }
   if (device->bound.fs != render->fs_cso) {
      pipe->bind_fs_state(pipe, render->fs_cso);
      device->bound.fs = render->fs_cso;
   }
   if (phases)
      phase_mark(device, RWA_DP_STATE, &mark);

   /*
    * The vertex state, bound on BOTH paths and never NULL.
    *
    * It used to be bound only for the generated stage, on the reasoning that a supplied
    * vertex shader reads no attributes and so needs no vertex buffer. That reasoning is
    * sound about the shader and wrong about the driver: freedreno reads the bound
    * vertex-element state with no NULL check at all. fd6_emit_3d_state's
    * FD6_GROUP_VTXSTATE case is
    *
    *     state = fd6_vertex_stateobj(ctx->vtx.vtx)->stateobj;
    *
    * and `stateobj` is at offset 0x208 of that struct (pipe[32] is 0x180, strides[32]
    * takes it to 0x200, num_elements to 0x204, and the pointer aligns to 0x208). So
    * clearing it faulted at exactly 0x208 on the Adreno, for every draw with a supplied
    * vertex shader, while the generated stage drew correctly -- and softpipe tolerates a
    * NULL there, so nothing on this machine could have caught it.
    *
    * Binding the same state on both paths also means the shader module is the only thing
    * that differs between a draw already proven on the device and a new one. An
    * attribute the vertex shader never declares is never fetched into a register -- ir3
    * emits fetches for the inputs the shader has -- which is the ordinary case of a GL
    * program with more arrays enabled than it reads.
    *
    * A reference is taken for the driver, not handed to it out of ours.
    *
    * set_vertex_buffers TAKES OWNERSHIP of the reference in the pipe_vertex_buffer:
    * both drivers here pass take_ownership=true to util_set_vertex_buffers_* (softpipe
    * in sp_state_vertex.c, freedreno in freedreno_state.c), so a caller that passes
    * its own only reference has given it away and must not release it again. This did
    * release it again -- the pipeline's destroy unreferenced render->vbuf -- which
    * freed the quad out from under a context still holding it, and softpipe's own
    * teardown then decremented a dead reference. It aborted on
    * `pipe_reference_described: count != -1` in 53 of the corpus's 255 drawn fragment
    * shaders and not in the other 202, which is what a use-after-free looks like when
    * the assert only fires if the freed slab happens to hold a zero at that offset.
    */
   /*
    * The streams, when the stage fetches attributes: one pipe_vertex_buffer per slot
    * from 0 to the highest index any element names, because set_vertex_buffers takes a
    * COUNT from slot 0 where Metal's -setVertexBuffer:atIndex: takes an index. A slot no
    * element names is left empty on purpose -- a descriptor that uses index 5 alone is
    * an array of six with five empty entries -- and the slot one past Metal's highest is
    * where the placeholder for a gated, unconfigured attribute reads this library's own
    * quad.
    */
   struct pipe_vertex_buffer vbs[PIPE_MAX_ATTRIBS] = { 0 };
   unsigned nvb = 1;
   if (vst->count) {
      nvb = MIN2(vst->stream_count, (unsigned)PIPE_MAX_ATTRIBS);
      for (unsigned k = 0; k < nvb; k++) {
         if (k == RWA_MAX_VERTEX_BUFFERS) {
            pipe_resource_reference(&vbs[k].buffer.resource, render->vbuf);
            continue;
         }
         if (!(vst->stream_mask & (1u << k)))
            continue;
         const struct rwa_vertex_stream *s = &draw->vertex_streams[k];
         vbs[k].buffer_offset = (unsigned)s->offset;
         pipe_resource_reference(&vbs[k].buffer.resource, s->buffer->res);
      }
   } else {
      pipe_resource_reference(&vbs[0].buffer.resource, render->vbuf);
   }
   /* Elements first, buffers second, which is the order p_context.h requires of a
    * frontend: "Frontends MUST call set_vertex_buffers after bind_vertex_elements_state
    * and before the next draw", because a driver is allowed to merge the two in
    * set_vertex_buffers rather than in draw_vbo. Neither driver here does, so the
    * other order worked; it worked by permission and not by contract.
    */
   bool velem_bound = false;   /* (2026-12-09, W10: the elements bound now, so the buffers must be too, below) */
   if (device->bound.velem != render->velem) {
      pipe->bind_vertex_elements_state(pipe, render->velem);
      device->bound.velem = render->velem;
      velem_bound = true;
   }
   /* (2026-12-09, W10 P0.3) whether the context holds these vertex buffers already: the same resources at the same
    * offsets in the same number of slots, the elements not bound again (rwa_device.held) */
   bool vb_same = !velem_bound && device->held_vb_known && device->held_nvb == nvb;
   for (unsigned v = 0; vb_same && v < nvb; v++)
      vb_same = device->held_vb[v].buffer.resource == vbs[v].buffer.resource &&
                device->held_vb[v].buffer_offset == vbs[v].buffer_offset &&
                device->held_vb[v].is_user_buffer == vbs[v].is_user_buffer;
   device->bind_counts[RWA_BC_DRAWS]++;
   device->bind_counts[RWA_BC_VB]++;
   if (vb_same)
      device->bind_counts[RWA_BC_VB_SAME]++;
   /* (2026-12-09, W10 P2c) metal_bind_filter=1: the same streams are not bound again -- the references taken for
    * them above, which set_vertex_buffers would have taken over, let go here instead. Never when the elements were
    * bound just now: p_context.h wants set_vertex_buffers after every bind_vertex_elements_state. */
   if (vb_same && device->bind_filter) {
      device->bind_counts[RWA_BC_VB_SKIPPED]++;
      for (unsigned v = 0; v < nvb; v++)
         if (!vbs[v].is_user_buffer)
            pipe_resource_reference(&vbs[v].buffer.resource, NULL);
   } else {
      memcpy(device->held_vb, vbs, nvb * sizeof(vbs[0]));   /* (pointers only: the context holds the references) */
      device->held_nvb = nvb;
      device->held_vb_known = true;
      pipe->set_vertex_buffers(pipe, nvb, vbs);
   }
   if (phases)
      phase_mark(device, RWA_DP_VERTEX_BUFFERS, &mark);

   struct rwa_bound fbound = { 0 }, vbound = { 0 };
   struct pipe_sampler_view *sw_fetch[8] = { 0 };   /* (12-09: softpipe's framebuffer fetch, below) */
   void *sw_samplers[RWA_FBFETCH_UNIT + 8] = { 0 };
   unsigned sw_fetch_units = 0;
   int rc = -1;
   if (bind_stage(device, PIPE_SHADER_FRAGMENT, &render->finfo, &render->frag_bytes, render->frag_own_sampler,
                  render->frag_compare_sampler, render->fs_ubo_end,
                  &draw->fragment, draw->fragment_buffer_table, draw->fragment_buffer_table_count,
                  fname, &fbound, draw->keep_bound != 0, why, why_size) != 0)
      goto unbind;
   if (!render->generated_vertex &&
       bind_stage(device, PIPE_SHADER_VERTEX, &render->vinfo, &render->vert_bytes, render->vert_own_sampler,
                  render->vert_compare_sampler, render->vs_ubo_end,
                  &draw->vertex, draw->vertex_buffer_table, draw->vertex_buffer_table_count, vname,
                  &vbound, draw->keep_bound != 0, why, why_size) != 0)
      goto unbind;
   if (device->software) {
      /* (12-09) the stages' constant data where constant_data_to_ubo made them read it */
      sw_bind_constant_data(device, PIPE_SHADER_FRAGMENT, render->sw_fs);
      if (!render->generated_vertex)
         sw_bind_constant_data(device, PIPE_SHADER_VERTEX, render->sw_vs);
   }
   if (phases)
      mark = os_time_get_nano();   /* (2026-12-23: the stages' time is bind_stage's own two phases) */

   /* clear_color NULL is MTLLoadActionLoad: keep what the attachment holds. A pointer
    * to four floats is MTLLoadActionClear, and the union is filled from them -- as
    * integers for an integer attachment (clear_value, 12-09: the floats' bits were
    * right only for the zero air_run uses), so such an attachment is cleared on its own.
    *
    * Depth and stencil are each their own pointer and so their own load action, because
    * a pass that clears the depth and keeps the stencil is ordinary and one action for
    * both would be a lie about one of them. Gallium takes all three in one call with a
    * mask, and a mask of nothing means no clear at all -- which is three load actions
    * of Load and the case where this does nothing.
    */
   {
      union pipe_color_union clear;
      unsigned mask = 0;
      for (unsigned c = 0; c < 4; c++)
         clear.f[c] = draw->clear_color ? draw->clear_color[c] : 0.0f;
      /* (the K40's, 11-16) each attachment its own colour, or none (RWA_DRAW_CLEAR_EACH): one Gallium clear per
       * attachment, each with its own buffer bit -- freedreno keeps a clear value per colour buffer of the batch,
       * so these add up before the draw as one pass's load actions. Without them, one colour for all. */
      if (draw->clear_colors) {
         for (unsigned i = 0; i < draw->color_count && i < PIPE_MAX_COLOR_BUFS; i++) {
            if (!(draw->clear_color_mask & (1u << i)) || !draw->color[i])
               continue;
            union pipe_color_union each;
            clear_value(draw->color[i]->view_format, &draw->clear_colors[4 * i], &each);
            pipe->clear(pipe, PIPE_CLEAR_COLOR0 << i, NULL, &each, 0.0, 0);
         }
      } else if (draw->clear_color) {
         /* (12-09) one colour for all: the float attachments in the one clear below, an integer one on its own */
         for (unsigned i = 0; i < draw->color_count && i < PIPE_MAX_COLOR_BUFS; i++) {
            if (!draw->color[i])
               continue;
            if (util_format_is_pure_integer(draw->color[i]->view_format)) {
               union pipe_color_union each;
               clear_value(draw->color[i]->view_format, draw->clear_color, &each);
               pipe->clear(pipe, PIPE_CLEAR_COLOR0 << i, NULL, &each, 0.0, 0);
            } else {
               mask |= PIPE_CLEAR_COLOR0 << i;
            }
         }
      }
      /* An aspect is cleared only if the attachment has it: clearing the stencil of a
       * Depth32Float buffer is a caller's mistake, but Gallium's clear would either
       * ignore it or touch a plane that is not there, and neither is worth finding out
       * at a draw. The format decides, and the format was checked at creation.
       */
      if (draw->clear_depth && draw->depth && format_has_depth(draw->depth->res->format))
         mask |= PIPE_CLEAR_DEPTH;
      if (draw->clear_stencil && draw->depth &&
          format_has_stencil(draw->depth->res->format))
         mask |= PIPE_CLEAR_STENCIL;
      if (mask)
         pipe->clear(pipe, mask, NULL, &clear,
                     draw->clear_depth ? (double)*draw->clear_depth : 0.0,
                     draw->clear_stencil ? *draw->clear_stencil & 0xff : 0);
   }

   /* from oosexgang/hakios-xnu-kernel common e72c3edd: rwa_render_draw's framebuffer-fetch copies (air_metal.c
    * 9567-9601). SOFTPIPE ONLY: each attachment the fragment stage reads with a framebuffer fetch, copied as it is
    * now -- after this pass's clears -- and bound at unit RWA_FBFETCH_UNIT + n, where sw_fbfetch_instr made the
    * fetch a texel fetch; a sampler state beside each, since softpipe dereferences the state of every unit a
    * shader touches -- bound from unit 0 with the stage's own before them (rwa_device.sw_frag_samplers). Let go
    * at unbind. */
   if (device->software && render->sw_fbfetch) {
      memcpy(sw_samplers, device->sw_frag_samplers, sizeof(device->sw_frag_samplers));
      for (unsigned i = 0; i < 8 && i < draw->color_count; i++) {
         if (!(render->sw_fbfetch & (1u << i)) || !draw->color[i])
            continue;
         struct rwa_texture *ct = draw->color[i];
         struct pipe_resource *src = ct->res;
         unsigned level = ct->base_level, layer = ct->base_layer;
         struct pipe_resource tmpl = {
            .target = PIPE_TEXTURE_2D, .format = src->format,
            .width0 = u_minify(src->width0, level), .height0 = u_minify(src->height0, level),
            .depth0 = 1, .array_size = 1, .bind = PIPE_BIND_SAMPLER_VIEW,
         };
         struct pipe_resource *copy = device->screen->resource_create(device->screen, &tmpl);
         if (!copy) {
            say(why, why_size, "no copy of colour attachment %u to read its framebuffer fetch from", i);
            goto unbind;
         }
         struct pipe_box box;
         u_box_3d(0, 0, layer, tmpl.width0, tmpl.height0, 1, &box);
         pipe->resource_copy_region(pipe, copy, 0, 0, 0, 0, src, level, &box);
         struct pipe_sampler_view vt;
         u_sampler_view_default_template(&vt, copy, copy->format);
         sw_fetch[i] = pipe->create_sampler_view(pipe, copy, &vt);
         pipe_resource_reference(&copy, NULL);
         if (!sw_fetch[i]) {
            say(why, why_size, "no view of colour attachment %u's copy for its framebuffer fetch", i);
            goto unbind;
         }
         sw_samplers[RWA_FBFETCH_UNIT + i] = default_sampler(device);
         sw_fetch_units = i + 1;
      }
      if (sw_fetch_units) {
         pipe->set_sampler_views(pipe, PIPE_SHADER_FRAGMENT, RWA_FBFETCH_UNIT, sw_fetch_units, 0, false, sw_fetch);
         pipe->bind_sampler_states(pipe, PIPE_SHADER_FRAGMENT, 0, RWA_FBFETCH_UNIT + sw_fetch_units, sw_samplers);
      }
   }

   {
      /*
       * The one call both forms go through, which is Gallium's shape and not two of
       * ours: `index_size` 0 is a non-indexed draw there as it is here, `start` is in
       * elements of whatever is being walked (vertices, or indices from the index
       * buffer's base), and `index_bias` is the base vertex. Nothing below is
       * conditional except what the index buffer itself provides.
       *
       * (the K40's) primitive_restart is ON for every indexed draw, at the index type's largest
       * value: Metal's -drawIndexedPrimitives: enables restart "with the largest unsigned
       * integer index value, relative to indexType" (0xFFFF / 0xFFFFFFFF), and has no switch
       * for it. This said the opposite until 11-10, when Flutter's Impeller -- whose tessellated
       * paths are strips joined by restarts -- had its clip draws refused for a vertex
       * 4294967295 (index_range now skips the restart index too).
       *
       * take_index_buffer_ownership stays off as well: the reference belongs to the
       * caller's rwa_buffer, which outlives this draw and may be drawn with again.
       */
      struct pipe_draw_info info = {
         .mode = prim, .index_bounds_valid = !indirect && index_bounds,
         .index_size = (uint16_t)index_size,
         .min_index = indirect ? 0 : min_index, .max_index = indirect ? ~0u : max_index,
         .instance_count = instances,
         .start_instance = draw->base_instance,
         .primitive_restart = index_size != 0,
         .restart_index = index_size == 2 ? 0xffffu : 0xffffffffu,
      };
      if (index_size)
         info.index.resource = draw->index_buffer->res;
      struct pipe_draw_start_count_bias sc = {
         .start = index_size ? index_start : draw->vertex_start,
         .count = draw->vertex_count,
         .index_bias = index_size ? draw->base_vertex : 0,
      };
      /* (the K40's) an indirect draw: the counts are the GPU's own read of its arguments */
      struct pipe_draw_indirect_info ind = {
         .buffer = indirect ? draw->indirect_buffer->res : NULL,
         .offset = (unsigned)draw->indirect_offset,
         .stride = 0,
         .draw_count = 1,
      };
      if (phases)
         phase_mark(device, RWA_DP_REST, &mark);   /* (2026-12-23: the clears, and softpipe's fetch copies) */
      pipe->draw_vbo(pipe, &info, 0, indirect ? &ind : NULL, &sc, 1);
      if (phases)
         phase_mark(device, RWA_DP_DRAW_VBO, &mark);
   }

   /* Waited for here, on the same grounds as a dispatch: a picture that was never drawn
    * must not read as a result, and this is the call that can say which draw did not
    * come back (docs/air.md section 5). A link error between the stages, which ir3 only
    * finds now, surfaces as this not finishing.
    *
    * (The K40's) unless the caller says it keeps the score itself (rwa_draw.keep_bound): a
    * Metal command buffer's draws are one pass on the GPU and its fence says when they are
    * done, and a wait here made every draw a submission of its own with the processor
    * standing still for it -- SceneKit and SpriteKit at 40 frames a second.
    */
   rc = draw->keep_bound ? 0 : finish_or_say_why(device, true, "draw", why, why_size);

unbind:
   /* (12-09) the framebuffer-fetch copies first (software screens only): their units let go, the stage's own
    * samplers bound again as bind_stage left them, so that unbind_stage -- or a keep_bound draw's record of
    * them -- finds what it expects */
   if (sw_fetch_units) {
      for (unsigned i = 0; i < 8; i++)
         sw_samplers[RWA_FBFETCH_UNIT + i] = NULL;
      pipe->set_sampler_views(pipe, PIPE_SHADER_FRAGMENT, RWA_FBFETCH_UNIT, 0, sw_fetch_units, false, NULL);
      pipe->bind_sampler_states(pipe, PIPE_SHADER_FRAGMENT, 0, RWA_FBFETCH_UNIT + sw_fetch_units, sw_samplers);
   }
   for (unsigned i = 0; i < 8; i++)
      if (sw_fetch[i])
         pipe_sampler_view_reference(&sw_fetch[i], NULL);
   unbind_stage(device, PIPE_SHADER_FRAGMENT, &fbound);
   if (!render->generated_vertex)
      unbind_stage(device, PIPE_SHADER_VERTEX, &vbound);
   /* The framebuffer let go, unless the next draw is to find it as it is (keep_bound). The
    * surfaces are the textures' own (texture_surface) and are let go with them, by
    * reference: a framebuffer still holding one keeps it, and its resource, alive -- the
    * trap a destroyed surface under a bound framebuffer was (rwa_sampler_destroy's kin).
    */
   if (!draw->keep_bound)
      pipe->set_framebuffer_state(pipe, &(struct pipe_framebuffer_state){ 0 });
   if (phases) {
      phase_mark(device, RWA_DP_REST, &mark);   /* (2026-12-23: the wait, none for keep_bound, and the unbinding) */
      device->draw_phase[RWA_DP_DRAWS]++;
   }
   return rc;
}

/*
 * A pass that only clears (the K40, 2026-11-08): load actions of Clear and no draw at all --
 * the first thing an application's Metal does, a frame of one colour. rwa_render_draw clears
 * only on the way to a draw; this is the same Gallium clear with nothing drawn after it, on
 * the same framebuffer of the caller's own textures, waited for the same way.
 */
int
rwa_render_clear(struct rwa_device *device, struct rwa_texture *const *color,
                 unsigned color_count, const float *clear_color, struct rwa_texture *depth,
                 const float *clear_depth, const unsigned *clear_stencil,
                 char *why, size_t why_size)
{
   struct pipe_context *pipe = device->pipe;
   struct pipe_surface *surf[PIPE_MAX_COLOR_BUFS] = { 0 };
   struct pipe_surface *zsurf = NULL;
   struct pipe_resource *first = NULL;
   union pipe_color_union clear;
   unsigned mask = 0;
   int rc = -1;

   if (color_count > PIPE_MAX_COLOR_BUFS) {
      say(why, why_size, "a pass of %u colour attachments; the most is %u", color_count,
          (unsigned)PIPE_MAX_COLOR_BUFS);
      return -1;
   }
   if (depth && depth->split_zs) {
      unsigned samples = MAX2(depth->res->nr_samples, 1u);
      for (unsigned i = 0; i < color_count; i++) {
         if (!color[i])
            continue;
         if (!attachment_shape_fits(color[i], samples, "a clear's colour attachment", why, why_size))
            return -1;
         if (!device->mixed_sizes && (texture_width(color[i]) != texture_width(depth) ||
                                      texture_height(color[i]) != texture_height(depth))) {
            say(why, why_size, "clear-only separate depth/stencil and colour attachments differ in size");
            return -1;
         }
      }
   }
   /* (the K40's, 11-17) a tile-only depth/stencil texture (Metal's memoryless) cleared in a pass with no draws: what
    * it holds is gone at the pass's end and nothing can read it, so there is nothing to do for it */
   bool tile_only_depth = depth && depth->tile_only_samples;
   if (tile_only_depth)
      depth = NULL;
   struct rwa_texture *first_t = NULL;
   for (unsigned i = 0; i < color_count && !first; i++) {
      first = color[i] ? color[i]->res : NULL;
      first_t = color[i];
   }
   if (!first && depth) {
      first = depth->res;
      first_t = depth;
   }
   if (!first) {
      if (tile_only_depth)
         return 0;
      say(why, why_size, "a pass with nothing to clear");
      return -1;
   }
   struct pipe_framebuffer_state fb = { .width = texture_width(first_t),
                                        .height = texture_height(first_t),
                                        .nr_cbufs = color_count,
                                        .samples = MAX2(first->nr_samples, 1) };
   /* (the K40's, 11-16) on a deferred device (a Metal driver's, rwa_device_set_deferred) the attachments' KEPT
    * surfaces (texture_surface), the clear not waited for and the framebuffer left bound -- as a draw with keep_bound:
    * the pass after it into the same attachments is then the same freedreno batch, the clear its load action, where
    * this waited for the whole GPU and made and destroyed its surfaces every time (a frame of one colour, every frame)
    */
   bool kept = device->deferred;
   for (unsigned i = 0; i < color_count; i++) {
      if (!color[i])
         continue;
      fb.width = MIN2(fb.width, texture_width(color[i]));
      fb.height = MIN2(fb.height, texture_height(color[i]));
      struct pipe_surface tmpl = surface_template(color[i]);
      surf[i] = kept ? texture_surface(device, color[i]) : pipe->create_surface(pipe, color[i]->res, &tmpl);
      if (!surf[i]) {
         say(why, why_size, "%s would not make a render surface of colour attachment %u",
             rwa_device_name(device), i);
         goto out;
      }
      fb.cbufs[i] = surf[i];
      /* (12-09) an integer attachment is cleared on its own, its value as integers (clear_value) */
      if (clear_color && !util_format_is_pure_integer(color[i]->view_format))
         mask |= PIPE_CLEAR_COLOR0 << i;
   }
   if (depth) {
      struct pipe_surface tmpl = surface_template(depth);
      zsurf = kept ? texture_surface(device, depth) : pipe->create_surface(pipe, depth->res, &tmpl);
      if (!zsurf) {
         say(why, why_size, "%s would not make a render surface of the depth attachment",
             rwa_device_name(device));
         goto out;
      }
      fb.zsbuf = zsurf;
      /* (2026-12-12, S2.1) HAKIOS_METAL_MIXED_SIZES=1: the depth attachment counts towards the smallest as the colour
       * ones do above (rwa_render_draw's area); off: the colour attachments' smallest, as before */
      if (device->mixed_sizes) {
         fb.width = MIN2(fb.width, texture_width(depth));
         fb.height = MIN2(fb.height, texture_height(depth));
      }
      if (clear_depth && format_has_depth(depth->res->format))
         mask |= PIPE_CLEAR_DEPTH;
      if (clear_stencil && format_has_stencil(depth->res->format))
         mask |= PIPE_CLEAR_STENCIL;
   }
   pipe->set_framebuffer_state(pipe, &fb);
   for (unsigned c = 0; c < 4; c++)
      clear.f[c] = clear_color ? clear_color[c] : 0.0f;
   bool cleared = false;
   for (unsigned i = 0; clear_color && i < color_count; i++) {
      if (!color[i] || !util_format_is_pure_integer(color[i]->view_format))
         continue;
      union pipe_color_union each;
      clear_value(color[i]->view_format, clear_color, &each);
      pipe->clear(pipe, PIPE_CLEAR_COLOR0 << i, NULL, &each, 0.0, 0);
      cleared = true;
   }
   if (mask)
      pipe->clear(pipe, mask, NULL, &clear, clear_depth ? (double)*clear_depth : 0.0,
                  clear_stencil ? *clear_stencil & 0xff : 0);
   cleared = cleared || mask != 0;
   if (kept)
      return 0;     /* (the command buffer's flush and fence say when it is done; the surfaces are the textures') */
   rc = finish_or_say_why(device, cleared, "clear", why, why_size);
   pipe->set_framebuffer_state(pipe, &(struct pipe_framebuffer_state){ 0 });
out:
   for (unsigned i = 0; i < color_count; i++)
      if (surf[i] && !kept)
         pipe->surface_destroy(pipe, surf[i]);
   if (zsurf && !kept)
      pipe->surface_destroy(pipe, zsurf);
   return rc;
}

/*
 * (the K40's, 11-16) MTLStoreActionDontCare at a pass's end (air_metal.h). freedreno's invalidate_resource takes the
 * attachment out of the resolve of the batch that wrote it -- the tiles are not written back to memory -- and marks
 * it not valid, so the next pass into it does not read it back into tile memory either (glInvalidateFramebuffer's
 * road). Called by the driver after the pass's last draw, never for a pass whose attachment is then resolved.
 */
int
rwa_texture_discard(struct rwa_device *device, struct rwa_texture *texture, char *why, size_t why_size)
{
   if (!device || !texture || !texture->res) {
      say(why, why_size, "no texture to let go of");
      return -1;
   }
   if (texture->imported || !device->pipe->invalidate_resource)
      return 0;     /* (someone else's memory is kept; a driver without the call stores everything) */
   device->pipe->invalidate_resource(device->pipe, texture->res);
   return 0;
}

/*
 * (2026-12-22, issue #11) air_metal.h. A NEW TEXTURE READ AS ZEROS. Apple's new textures read as zeros before their
 * first write (measured: metal2vulkan fresh_contents.rs); ours get memory freedreno's BO cache or the kernel's kept
 * buffers held for an earlier owner, with that owner's pixels in it -- only memory new from the kernel is zeroed.
 * Every level and slice of the resource is set to zero bytes, which every format reads as zero (0.0, 0, depth 0,
 * stencil 0):
 *   - by the GPU, Gallium's clear_texture, where fd6 can: one sample, its 2D engine in a batch of its own, flushed by
 *     itself (fd6_blitter.cc fd6_clear_texture; a separate stencil plane too); several samples, u_blitter's clear draw
 *     (fd6 hands them to u_default_clear_texture). Either is ordered before any later use of the texture by
 *     freedreno's tracking of the batch that writes it, and marks the resource written, so a read through a map
 *     blits it instead of handing back a staging buffer nobody filled (freedreno_resource.c drops PIPE_MAP_READ for
 *     a resource never written);
 *   - by the processor through a map, for a compressed format (fd6's 2D engine is not asked to write blocks) and on a
 *     screen with no clear_texture.
 * A texture over someone else's memory (an IOSurface) is left as it is. 0, or -1 and why.
 */
int
rwa_texture_zero(struct rwa_texture *texture, char *why, size_t why_size)
{
   static const uint8_t zero[16];   /* one texel or block of any format here, as zero bytes */

   if (!texture || !texture->res) {
      say(why, why_size, "no texture to set to zero");
      return -1;
   }
   if (texture->imported)
      return 0;

   struct pipe_context *pipe = texture->device->pipe;
   struct pipe_resource *res = texture->res;
   bool by_map = util_format_is_compressed(res->format) || !pipe->clear_texture;

   if (by_map && res->nr_samples > 1) {
      say(why, why_size, "a %u-sample %s texture cannot be set to zero: this screen has no clear_texture and a "
                         "multisample texture is not mapped", res->nr_samples, texture->format_name);
      return -1;
   }
   for (unsigned level = 0; level <= res->last_level; level++) {
      unsigned w = u_minify(res->width0, level), h = u_minify(res->height0, level);
      unsigned layers = res->target == PIPE_TEXTURE_3D ? u_minify(res->depth0, level) : res->array_size;
      struct pipe_box box;

      if (!by_map) {
         /* (clear_texture's box takes the slices in z for every target, a 1D array's too, as st/mesa gives them) */
         u_box_3d(0, 0, 0, w, h, layers, &box);
         pipe->clear_texture(pipe, res, level, &box, zero);
         continue;
      }
      /* (a slice at a time, in y for a 1D array as a map takes it: texture_box says why) */
      for (unsigned z = 0; z < layers; z++) {
         struct pipe_transfer *xfer = NULL;
         uint8_t *map;

         if (res->target == PIPE_TEXTURE_1D_ARRAY)
            u_box_2d(0, z, w, 1, &box);
         else
            u_box_3d(0, 0, z, w, h, 1, &box);
         map = pipe->texture_map(pipe, res, level, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, &box, &xfer);
         if (!map || !xfer) {
            say(why, why_size, "level %u slice %u of a %s texture could not be mapped to set it to zero", level, z,
                texture->format_name);
            return -1;
         }
         size_t row = util_format_get_stride(res->format, box.width);
         unsigned rows = util_format_get_nblocksy(res->format, box.height);

         for (unsigned y = 0; y < rows; y++)
            memset(map + (size_t)y * xfer->stride, 0, row);
         pipe->texture_unmap(pipe, xfer);
      }
   }
   return 0;
}

/*
 * (2026-12-23, System Check 47 metal.apple.ds.copy and metal.apple.stencil.masks) What one aspect of a depth/stencil
 * texture's texel is in Metal's blit layout, and whether this texture has it: the bytes a texel takes (0 and why when
 * it is refused). A Stencil8 attachment is a Depth32Float_Stencil8 underneath (texture_of_shape) whose depth is no
 * aspect of it.
 */
static unsigned
aspect_bytes(const struct rwa_texture *texture, unsigned aspect, char *why, size_t why_size)
{
   enum pipe_format format = texture->res->format;

   if (!format_is_depth_stencil(format)) {
      say(why, why_size, "%s is a colour format and has no depth or stencil aspect; its texels go through "
                         "rwa_texture_read and _write", texture->format_name);
      return 0;
   }
   if (texture->res->nr_samples > 1 || texture->tile_only_samples > 1) {
      say(why, why_size, "an aspect of a multisample %s texture: Metal copies none to or from a buffer",
          texture->format_name);
      return 0;
   }
   if (aspect == RWA_ASPECT_STENCIL) {
      if (!format_has_stencil(format)) {
         say(why, why_size, "the stencil of a %s texture, which has only a depth aspect", texture->format_name);
         return 0;
      }
      return 1;
   }
   if (aspect != RWA_ASPECT_DEPTH) {
      say(why, why_size, "aspect %u is neither the depth (%u) nor the stencil (%u)", aspect, RWA_ASPECT_DEPTH,
          RWA_ASPECT_STENCIL);
      return 0;
   }
   if (!format_has_depth(format) || metal_stencil_only(texture->shape.pixel_format)) {
      say(why, why_size, "the depth of a %s texture, which has only a stencil aspect", texture->format_name);
      return 0;
   }
   switch (format) {
   case PIPE_FORMAT_Z16_UNORM:
      return 2;
   case PIPE_FORMAT_Z32_FLOAT:
   case PIPE_FORMAT_Z32_FLOAT_S8X24_UINT:
      return 4;
   default:
      say(why, why_size, "the depth of %s (%s here), which Metal's blits on this device have no layout for",
          texture->format_name, util_format_short_name(format));
      return 0;
   }
}

/*
 * (2026-12-23) air_metal.h. Both directions in one: the texture mapped a slice at a time (freedreno's transfer helper
 * maps a Z32_FLOAT_S8X24_UINT -- kept as a depth resource and a separate stencil one -- one slice per map, interleaving
 * the two for it and taking them apart again at the unmap), and each row's aspect copied by Mesa's own packers:
 *   - a format of one aspect (Z16_UNORM, Z32_FLOAT, S8_UINT) is Metal's layout byte for byte;
 *   - Z32_FLOAT_S8X24_UINT's depth is the float of each 8-byte texel and its stencil the low byte of the next word
 *     (util_format's z32_float_s8x24_uint packers write only their own word, so the other aspect stays).
 * A write of one aspect of a combined format maps for READ and WRITE, so that the other aspect of the region comes
 * back as it was; of a one-aspect format, for WRITE alone (the region is all replaced).
 */
static int
texture_aspect_copy(struct rwa_texture *texture, unsigned level, unsigned layer, const unsigned origin[3],
                    const unsigned size[3], unsigned aspect, uint8_t *bytes, size_t stride, size_t image, bool write,
                    char *why, size_t why_size)
{
   struct pipe_context *pipe = texture->device->pipe;
   enum pipe_format format = texture->res->format;
   struct pipe_box box;

   if (!bytes) {
      say(why, why_size, "no bytes to copy an aspect of a texture %s", write ? "from" : "into");
      return -1;
   }
   unsigned per = aspect_bytes(texture, aspect, why, why_size);
   if (!per || !texture_box(texture, level, layer, origin, size, &box, why, why_size))
      return -1;

   size_t row = stride ? stride : (size_t)box.width * per;
   if (row < (size_t)box.width * per) {
      say(why, why_size, "%zu bytes per row for %u texels of %u bytes each", row, box.width, per);
      return -1;
   }
   size_t slice = image ? image : row * box.height;
   bool both = format_has_depth(format) && format_has_stencil(format);
   bool whole = !both || util_format_get_blocksize(format) == per;   /* (this aspect is the texel, byte for byte) */
   const struct util_format_unpack_description *unpack = util_format_unpack_description(format);
   const struct util_format_pack_description *pack = util_format_pack_description(format);

   if (!whole && (aspect == RWA_ASPECT_DEPTH ? !unpack->unpack_z_float || !pack->pack_z_float
                                             : !unpack->unpack_s_8uint || !pack->pack_s_8uint)) {
      say(why, why_size, "Mesa has no packer for the %s aspect of %s", aspect == RWA_ASPECT_DEPTH ? "depth" : "stencil",
          texture->format_name);
      return -1;
   }
   unsigned usage = !write ? PIPE_MAP_READ : both ? PIPE_MAP_READ | PIPE_MAP_WRITE
                                                  : PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE;

   for (int z = 0; z < box.depth; z++) {
      struct pipe_box one = box;
      struct pipe_transfer *xfer = NULL;

      one.z = box.z + z;
      one.depth = 1;
      uint8_t *map = pipe->texture_map(pipe, texture->res, res_level(texture, level), usage, &one, &xfer);
      if (!map || !xfer) {
         say(why, why_size, "the GPU driver would not map a %ux%u region of this %s texture for the processor",
             box.width, box.height, texture->format_name);
         return -1;
      }
      for (int y = 0; y < box.height; y++) {
         uint8_t *texels = map + (size_t)y * xfer->stride;
         uint8_t *caller = bytes + (size_t)z * slice + (size_t)y * row;

         if (whole) {
            /* (a one-aspect format, or a stencil of S8_UINT: the bytes are Metal's) */
            if (write)
               memcpy(texels, caller, (size_t)box.width * per);
            else
               memcpy(caller, texels, (size_t)box.width * per);
         } else if (aspect == RWA_ASPECT_DEPTH) {
            if (write)
               pack->pack_z_float(texels, 0, (const float *)caller, 0, box.width, 1);
            else
               unpack->unpack_z_float((float *)caller, 0, texels, 0, box.width, 1);
         } else {
            if (write)
               pack->pack_s_8uint(texels, 0, caller, 0, box.width, 1);
            else
               unpack->unpack_s_8uint(caller, 0, texels, 0, box.width, 1);
         }
      }
      pipe->texture_unmap(pipe, xfer);
   }
   return 0;
}

int
rwa_texture_aspect_read(struct rwa_texture *texture, unsigned level, unsigned layer, const unsigned origin[3],
                        const unsigned size[3], unsigned aspect, void *bytes, size_t stride, size_t image,
                        char *why, size_t why_size)
{
   if (!texture || !texture->res) {
      say(why, why_size, "no texture to read an aspect of");
      return -1;
   }
   return texture_aspect_copy(texture, level, layer, origin, size, aspect, bytes, stride, image, false, why,
                              why_size);
}

int
rwa_texture_aspect_write(struct rwa_texture *texture, unsigned level, unsigned layer, const unsigned origin[3],
                         const unsigned size[3], unsigned aspect, const void *bytes, size_t stride, size_t image,
                         char *why, size_t why_size)
{
   if (!texture || !texture->res) {
      say(why, why_size, "no texture to write an aspect of");
      return -1;
   }
   return texture_aspect_copy(texture, level, layer, origin, size, aspect, (uint8_t *)bytes, stride, image, true,
                              why, why_size);
}

/*
 * (2026-12-23) air_metal.h. freedreno 25.0.7 clears a new UBWC resource's flags itself, but lazily: realloc_bo sets
 * needs_ubwc_clear for every new one (its memory may be a recycled BO, whose flags the hardware misreads), and the
 * first batch that WRITES the resource clears them in its prologue (fd_batch_write_prep, fd6_clear_ubwc) -- before
 * that batch's tile loads, so a pass that loads a new texture is safe. A read before any write is not: sampled, read
 * back, or a copy's source, it decodes the earlier owner's flags. So here the resource is written once, at once: its
 * first texel set to zero bytes by clear_texture (fd6's 2D engine in a batch of its own, flushed; u_blitter's clear for
 * a multisample one), which is a write freedreno clears the flags before. Whether it is UBWC at all is the screen's
 * answer (PIPE_RESOURCE_PARAM_MODIFIER: DRM_FORMAT_MOD_QCOM_COMPRESSED); any other texture is left alone.
 */
int
rwa_texture_ubwc_clear(struct rwa_texture *texture, char *why, size_t why_size)
{
   static const uint8_t zero[16];   /* (one texel of any format here, as rwa_texture_zero's) */

   if (!texture || !texture->res) {
      say(why, why_size, "no texture to clear the UBWC flags of");
      return -1;
   }
   struct rwa_device *device = texture->device;
   struct pipe_resource *res = texture->res;
   uint64_t modifier = 0;

   if (texture->imported || device->software || !device->screen->resource_get_param || !device->pipe->clear_texture ||
       util_format_is_compressed(res->format))
      return 0;
#ifdef DRM_FORMAT_MOD_QCOM_COMPRESSED
   if (!device->screen->resource_get_param(device->screen, device->pipe, res, 0, 0, 0, PIPE_RESOURCE_PARAM_MODIFIER,
                                           0, &modifier) ||
       modifier != DRM_FORMAT_MOD_QCOM_COMPRESSED)
      return 0;

   struct pipe_box box;

   u_box_3d(0, 0, 0, 1, 1, 1, &box);
   device->pipe->clear_texture(device->pipe, res, 0, &box, zero);
#else
   (void)modifier;
#endif
   return 0;
}

/* (the K40's, 11-16) Metal's visibility results by Gallium occlusion queries (air_metal.h). freedreno counts them
 * across its tiles and batches itself (its acc queries pause and resume as batches change). */
struct rwa_query {
   struct rwa_device *device;
   struct pipe_query *query;
   bool boolean, ended;
};

struct rwa_query *
rwa_query_begin(struct rwa_device *device, unsigned boolean, char *why, size_t why_size)
{
   if (!device || !device->pipe->create_query) {
      say(why, why_size, "%s has no queries", device ? rwa_device_name(device) : "no device");
      return NULL;
   }
   struct rwa_query *q = calloc(1, sizeof(*q));
   if (!q) {
      say(why, why_size, "out of memory for a query");
      return NULL;
   }
   q->device = device;
   q->boolean = boolean != 0;
   q->query = device->pipe->create_query(device->pipe, boolean ? PIPE_QUERY_OCCLUSION_PREDICATE
                                                              : PIPE_QUERY_OCCLUSION_COUNTER, 0);
   if (!q->query || !device->pipe->begin_query(device->pipe, q->query)) {
      say(why, why_size, "%s would not %s an occlusion query", rwa_device_name(device), q->query ? "begin" : "make");
      if (q->query)
         device->pipe->destroy_query(device->pipe, q->query);
      free(q);
      return NULL;
   }
   return q;
}

int
rwa_query_end(struct rwa_query *q, char *why, size_t why_size)
{
   if (!q || q->ended) {
      say(why, why_size, "%s", q ? "a query ended twice" : "no query to end");
      return -1;
   }
   q->ended = true;
   if (!q->device->pipe->end_query(q->device->pipe, q->query)) {
      say(why, why_size, "%s would not end an occlusion query", rwa_device_name(q->device));
      return -1;
   }
   return 0;
}

int
rwa_query_result(struct rwa_query *q, unsigned wait, uint64_t *result, char *why, size_t why_size)
{
   union pipe_query_result r = { 0 };

   if (!q || !q->ended || !result) {
      say(why, why_size, "%s", !q ? "no query" : !q->ended ? "a query not ended" : "nowhere for the result");
      return -1;
   }
   if (!q->device->pipe->get_query_result(q->device->pipe, q->query, wait != 0, &r))
      return wait ? (say(why, why_size, "%s gave no occlusion result", rwa_device_name(q->device)), -1) : 1;
   *result = q->boolean ? (r.b ? 1 : 0) : r.u64;
   return 0;
}

void
rwa_query_destroy(struct rwa_query *q)
{
   if (!q)
      return;
   q->device->pipe->destroy_query(q->device->pipe, q->query);
   free(q);
}

/* (the K40's) Metal's -setThreadgroupMemoryLength:atIndex: for index 0, the one threadgroup argument the front end
 * places (air_to_nir.c): kept on the pipeline, baked into the compiled state at the next dispatch as the block size
 * is. Rounded up to 16 as Metal requires of the length, and held to what the GPU has. */
int
rwa_compute_set_threadgroup_bytes_at(struct rwa_compute *compute, unsigned index, unsigned bytes, char *why,
                                     size_t why_size)
{
   if (!compute) {
      say(why, why_size, "no pipeline");
      return -1;
   }
   if (index >= AIR_TG_BUFFERS) {
      say(why, why_size, "threadgroup memory at index %u, and this library places %u buffers", index,
          AIR_TG_BUFFERS);
      return -1;
   }
   bytes = ALIGN_POT(bytes, 16);
   /* (32 KB: the Adreno 6xx's shared memory, what MTLDevice.maxThreadgroupMemoryLength says here; the sum is held to
    * it at the dispatch) */
   if (bytes > 32768) {
      say(why, why_size, "%u bytes of threadgroup memory, and this GPU has 32768", bytes);
      return -1;
   }
   compute->dynamic_bytes[index] = bytes;
   return 0;
}

int
rwa_compute_set_threadgroup_bytes(struct rwa_compute *compute, unsigned bytes, char *why, size_t why_size)
{
   return rwa_compute_set_threadgroup_bytes_at(compute, 0, bytes, why, why_size);
}

/* (the K40's) A blit encoder's -generateMipmapsForTexture: by the GPU: each of the texture's levels after its first
 * made from the one above (util_gen_mipmap, as st/mesa's glGenerateMipmap: a linear blit a level, which freedreno does
 * with its blitter's draws), every slice and face, in the view's format (sRGB filtered as sRGB), ordered by freedreno's
 * resource tracking with nobody waiting. 0, or -1 and why. */
int
rwa_texture_mipmaps(struct rwa_texture *texture, char *why, size_t why_size)
{
   if (!texture) {
      say(why, why_size, "mipmaps need a texture");
      return -1;
   }
   if (texture->levels < 2)
      return 0;
   enum pipe_format format = texture->view_format;
   if (util_format_is_depth_or_stencil(format) || util_format_is_pure_integer(format) ||
       util_format_is_compressed(format) || texture->res->nr_samples > 1) {
      say(why, why_size, "mipmaps of %s: Metal makes them for colour formats a GPU filters and renders to",
          texture->format_name);
      return -1;
   }
   bool volume = texture->res->target == PIPE_TEXTURE_3D;
   if (!util_gen_mipmap(texture->device->pipe, texture->res, format, texture->base_level,
                        texture->base_level + texture->levels - 1, volume ? 0 : texture->base_layer,
                        volume ? 0 : texture->base_layer + texture->layers - 1, PIPE_TEX_FILTER_LINEAR)) {
      say(why, why_size, "%s does not filter and render %s, so it makes no mipmaps of it",
          rwa_device_name(texture->device), texture->format_name);
      return -1;
   }
   return 0;
}

/* (the K40's) A multisample attachment resolved into a one-sample texture of the same size and format: Metal's
 * MTLStoreActionMultisampleResolve at the end of a pass, done by the GPU's own blit (Gallium averages the samples
 * when the source has more than one). 0, or -1 and why. */
int
rwa_texture_resolve(struct rwa_device *device, struct rwa_texture *src, struct rwa_texture *dst, char *why,
                    size_t why_size)
{
   if (!device || !src || !dst) {
      say(why, why_size, "a resolve needs a device and two textures");
      return -1;
   }
   /* (the K40's, 11-17) its samples were only ever in the tiles (rwa_texture_create_tile_only) */
   if (src->tile_only_samples) {
      say(why, why_size, "a memoryless %s of %u samples lives only in the GPU's tiles on this port, and its resolve "
                         "is not made", src->format_name, src->tile_only_samples);
      return -1;
   }
   if (texture_width(src) != texture_width(dst) || texture_height(src) != texture_height(dst)) {
      say(why, why_size, "a resolve from %ux%u into %ux%u", texture_width(src), texture_height(src),
          texture_width(dst), texture_height(dst));
      return -1;
   }
   /* pipe->blit says nothing when it does nothing, so what freedreno's fallback asks
    * (u_blitter, is_blit_generic_supported) is asked here first, and a no is a sentence
    */
   struct pipe_screen *screen = device->screen;
   bool zs = util_format_is_depth_or_stencil(dst->res->format);
   if (!screen->is_format_supported(screen, src->res->format, src->res->target,
                                    src->res->nr_samples, src->res->nr_storage_samples,
                                    PIPE_BIND_SAMPLER_VIEW) ||
       !screen->is_format_supported(screen, dst->res->format, dst->res->target,
                                    dst->res->nr_samples, dst->res->nr_storage_samples,
                                    zs ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET)) {
      say(why, why_size, "%s cannot resolve %s of %u samples into %s: the GPU's blit "
                         "takes neither", rwa_device_name(device), src->format_name,
          src->res->nr_samples, dst->format_name);
      return -1;
   }
   /* (the K40's) each side's level 0 and slice 0: a view's base_level and base_layer, which is
    * where Metal's resolveLevel/resolveSlice land (the driver passes a view of them) */
   struct pipe_blit_info blit = { 0 };
   blit.src.resource = src->res;
   blit.src.format = src->res->format;
   blit.src.level = src->base_level;
   blit.src.box.z = (int)src->base_layer;
   blit.src.box.width = texture_width(src);
   blit.src.box.height = texture_height(src);
   blit.src.box.depth = 1;
   blit.dst.resource = dst->res;
   blit.dst.format = dst->res->format;
   blit.dst.level = dst->base_level;
   blit.dst.box = blit.src.box;
   blit.dst.box.z = (int)dst->base_layer;
   blit.mask = util_format_is_depth_or_stencil(src->res->format) ? PIPE_MASK_ZS : PIPE_MASK_RGBA;
   blit.filter = PIPE_TEX_FILTER_NEAREST;
   /*
    * (the K40's, 11-16) INTO AN IOSURFACE, BY A DRAW. A multisample source always went through u_blitter's 3D draw (fd6's
    * 2D engine declines one), and those pictures reached the screen. A one-sample source -- the tile resolve's proxy
    * (alioth_metal.m -aliothTileProxyLike:) -- went through the 2D engine, and Flutter's screen stayed black that way
    * (round b10, 8 of 8), as it did when the tile store's blit event wrote the drawable itself (b9). Until that is
    * understood, a copy into an imported surface asks for an identity swizzle, which fd6's 2D blit declines
    * (fd6_blitter.cc can_do_blit), so that u_blitter draws it as it drew every resolve that was seen.
    */
   if (dst->imported && blit.mask == PIPE_MASK_RGBA && src->res->nr_samples <= 1) {
      blit.swizzle_enable = true;
      blit.swizzle[0] = PIPE_SWIZZLE_X;
      blit.swizzle[1] = PIPE_SWIZZLE_Y;
      blit.swizzle[2] = PIPE_SWIZZLE_Z;
      blit.swizzle[3] = PIPE_SWIZZLE_W;
   }
   device->pipe->blit(device->pipe, &blit);
   device->pipe->flush(device->pipe, NULL, 0);
   return 0;
}

/* FD650 can sample a native S8 resource but cannot bind it as a Z/S surface.
 * Keep that allocation for sampling and uploads, and stage just the attached
 * slice through the combined target. The same byte view the FD6 blitter uses
 * for S8 copies works in both directions, including to an unbound S8 resource. */
static struct pipe_resource *
split_zs_stencil_plane(const struct rwa_texture *t)
{
#ifdef GALLIUM_FREEDRENO
   if (!t->device->software && !t->imported)
      return fd_resource_stencil_blit_plane(t->res);
#endif
   return NULL;
}

static bool
split_zs_stencil_can_stage(const struct rwa_texture *t)
{
   struct pipe_resource *res = t->res;
   return res->format == PIPE_FORMAT_S8_UINT && split_zs_stencil_plane(t) &&
          t->device->screen->is_format_supported(t->device->screen, PIPE_FORMAT_R8_UINT, res->target,
                                                  res->nr_samples, res->nr_storage_samples,
                                                  PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET);
}

/* The textures are already views of exactly the render pass's mip level and slice. */
static bool
split_zs_views(struct rwa_texture *depth, struct rwa_texture *stencil, char *why, size_t why_size)
{
   if (!depth || !stencil || depth->device != stencil->device || depth->res == stencil->res ||
       !split_zs_formats(depth->shape.pixel_format, stencil->shape.pixel_format)) {
      say(why, why_size, "separate depth/stencil requires distinct Depth32Float and Stencil8 textures of one device");
      return false;
   }
   unsigned samples = MAX2(depth->shape.sample_count, 1u);
   if (!attachment_shape_fits(depth, samples, "the separate depth attachment", why, why_size) ||
       !attachment_shape_fits(stencil, samples, "the separate stencil attachment", why, why_size))
      return false;
   bool z_bind = depth->res->bind & PIPE_BIND_DEPTH_STENCIL;
   bool s_bind = (stencil->res->bind & PIPE_BIND_DEPTH_STENCIL) || split_zs_stencil_can_stage(stencil);
   bool slices = depth->layers == 1 && stencil->layers == 1;
   unsigned zw = texture_width(depth), zh = texture_height(depth);
   unsigned sw = texture_width(stencil), sh = texture_height(stencil);
   bool dimensions = zw == sw && zh == sh;
   if (!z_bind || !s_bind || !slices || !dimensions) {
      say(why, why_size, "split depth/stencil:%s%s%s%s; "
                         "Z %ux%u level/slice %u/%u layers %u usage %#x bind %#x %s; "
                         "S %ux%u level/slice %u/%u layers %u usage %#x bind %#x %s",
          z_bind ? "" : " depth bind", s_bind ? "" : " stencil bind",
          slices ? "" : " layers", dimensions ? "" : " dimensions",
          zw, zh, depth->base_level, depth->base_layer, depth->layers, depth->shape.usage,
          depth->res->bind, util_format_short_name(depth->res->format),
          sw, sh, stencil->base_level, stencil->base_layer, stencil->layers, stencil->shape.usage,
          stencil->res->bind, util_format_short_name(stencil->res->format));
      return false;
   }
   return true;
}

static bool
split_zs_blit(struct pipe_blit_info *blit, struct rwa_texture *dst, struct rwa_texture *src,
              unsigned aspect, bool resolve, char *why, size_t why_size)
{
   bool depth = aspect == RWA_SPLIT_ZS_DEPTH;
   unsigned src_samples = MAX2(src->res->nr_samples, 1u);
   unsigned dst_samples = MAX2(dst->res->nr_samples, 1u);
   if (src->device != dst->device || src->tile_only_samples || dst->tile_only_samples ||
       src->layers != 1 || dst->layers != 1 ||
       texture_width(src) != texture_width(dst) || texture_height(src) != texture_height(dst) ||
       (resolve ? src_samples <= 1 || dst_samples != 1 : src_samples != dst_samples) ||
       (depth ? !format_has_depth(src->view_format) || !format_has_depth(dst->view_format) :
                !format_has_stencil(src->view_format) || !format_has_stencil(dst->view_format))) {
      say(why, why_size, "cannot %s the separate %s attachment: incompatible dimensions, samples or backing storage",
          resolve ? "resolve" : "copy", depth ? "depth" : "stencil");
      return false;
   }
   struct pipe_resource *src_plane = depth ? NULL : split_zs_stencil_plane(src);
   struct pipe_resource *dst_plane = depth ? NULL : split_zs_stencil_plane(dst);
   bool bytes = src_plane && dst_plane;
   struct pipe_resource *src_res = bytes ? src_plane : src->res;
   struct pipe_resource *dst_res = bytes ? dst_plane : dst->res;
   enum pipe_format src_format = bytes ? PIPE_FORMAT_R8_UINT : src->view_format;
   enum pipe_format dst_format = bytes ? PIPE_FORMAT_R8_UINT : dst->view_format;
   unsigned dst_bind = bytes ? PIPE_BIND_RENDER_TARGET : PIPE_BIND_DEPTH_STENCIL;
   struct pipe_screen *screen = src->device->screen;
   if ((!bytes && !(dst_res->bind & dst_bind)) ||
       !screen->is_format_supported(screen, src_format, src_res->target,
                                    src_res->nr_samples, src_res->nr_storage_samples, PIPE_BIND_SAMPLER_VIEW) ||
       !screen->is_format_supported(screen, dst_format, dst_res->target,
                                    dst_res->nr_samples, dst_res->nr_storage_samples, dst_bind)) {
      say(why, why_size, "%s cannot blit the separate %s aspect", rwa_device_name(src->device),
          depth ? "depth" : "stencil");
      return false;
   }
   *blit = (struct pipe_blit_info){
      .src = { .resource = src_res, .format = src_format, .level = src->base_level,
               .box = { .z = src->base_layer, .width = texture_width(src),
                        .height = texture_height(src), .depth = 1 } },
      .dst = { .resource = dst_res, .format = dst_format, .level = dst->base_level,
               .box = { .z = dst->base_layer, .width = texture_width(dst),
                        .height = texture_height(dst), .depth = 1 } },
      .mask = bytes ? PIPE_MASK_R : depth ? PIPE_MASK_Z : PIPE_MASK_S,
      .filter = PIPE_TEX_FILTER_NEAREST,
      .sample0_only = resolve,
   };
   return true;
}

static bool
split_zs_submit_blit(struct rwa_device *device, const struct pipe_blit_info *blit,
                     char *why, size_t why_size)
{
#ifdef GALLIUM_FREEDRENO
   if (blit->mask == PIPE_MASK_R) {
      /* AIR opens an unthreaded fd context. The pipe wrapper would discard the result. */
      if (fd_blit(device->pipe, blit))
         return true;
      say(why, why_size, "%s refused a split stencil byte-plane %s",
          rwa_device_name(device), blit->sample0_only ? "resolve" : "copy");
      return false;
   }
#endif
   device->pipe->blit(device->pipe, blit);
   return true;
}

struct rwa_texture *
rwa_split_zs_begin(struct rwa_texture *depth, struct rwa_texture *stencil,
                   unsigned load, char *why, size_t why_size)
{
   if (!split_zs_views(depth, stencil, why, why_size))
      return NULL;
   struct rwa_device *device = depth->device;
   struct rwa_texture *target;
   bool borrow = stencil->private_depth_plane && !stencil->tile_only_samples;

   if (borrow) {
      /* FD650 already backs Stencil8 render targets with Z32F/S8. Borrow its
       * unused depth plane, retaining the real stencil in place. No extra GPU
       * allocation or stencil copies. Neither original Metal view is mutated. */
      target = calloc(1, sizeof(*target));
      if (!target) {
         say(why, why_size, "out of memory preparing separate depth/stencil");
         return NULL;
      }
      target->device = device;
      pipe_resource_reference(&target->res, stencil->res);
      target->shape = stencil->shape;
      target->shape.pixel_format = METAL_DEPTH32_FLOAT_STENCIL8;
      target->format_name = "Depth32Float_Stencil8";
      target->view_format = stencil->view_format;
      target->view_target = stencil->view_target;
      target->base_level = stencil->base_level;
      target->base_layer = stencil->base_layer;
      target->levels = target->layers = 1;
      pipe_surface_reference(&target->surface, texture_surface(device, stencil));
   } else {
      /* Native S8, a view of visible depth, or tile-only stencil cannot lend depth. */
      const struct rwa_texture_shape shape = {
         .pixel_format = METAL_DEPTH32_FLOAT_STENCIL8, .type = depth->shape.type,
         .width = texture_width(depth), .height = texture_height(depth), .depth = 1,
         .mip_levels = 1, .array_length = 1, .sample_count = depth->shape.sample_count,
         .usage = RWA_USAGE_RENDER_TARGET,
      };
      target = rwa_texture_create(device, &shape, why, why_size);
      if (!target)
         return NULL;
   }
   target->split_zs = true;
   struct pipe_blit_info z, s;
   bool copy_z = load & RWA_SPLIT_ZS_DEPTH;
   bool copy_s = !borrow && (load & RWA_SPLIT_ZS_STENCIL);
   if ((copy_z && !split_zs_blit(&z, target, depth, RWA_SPLIT_ZS_DEPTH, false, why, why_size)) ||
       (copy_s && !split_zs_blit(&s, target, stencil, RWA_SPLIT_ZS_STENCIL, false, why, why_size)) ||
       (copy_z && !split_zs_submit_blit(device, &z, why, why_size)) ||
       (copy_s && !split_zs_submit_blit(device, &s, why, why_size))) {
      rwa_texture_destroy(target);
      return NULL;
   }
   return target;
}

int
rwa_split_zs_finish(struct rwa_texture *target, struct rwa_texture *depth, struct rwa_texture *stencil,
                    unsigned store, struct rwa_texture *depth_resolve, struct rwa_texture *stencil_resolve,
                    char *why, size_t why_size)
{
   if (!target && !depth_resolve && !stencil_resolve)
      return 0;
   if (!split_zs_views(depth, stencil, why, why_size))
      return -1;
   if ((depth_resolve && depth_resolve->shape.pixel_format != METAL_DEPTH32_FLOAT) ||
       (stencil_resolve && stencil_resolve->shape.pixel_format != METAL_STENCIL8)) {
      say(why, why_size, "separate depth/stencil resolve must preserve each aspect's pixel format");
      return -1;
   }
   struct pipe_blit_info blits[4];
   unsigned n = 0;
   if ((target && (store & RWA_SPLIT_ZS_DEPTH) &&
        !split_zs_blit(&blits[n++], depth, target, RWA_SPLIT_ZS_DEPTH, false, why, why_size)) ||
       (target && target->res != stencil->res && (store & RWA_SPLIT_ZS_STENCIL) &&
        !split_zs_blit(&blits[n++], stencil, target, RWA_SPLIT_ZS_STENCIL, false, why, why_size)) ||
       (depth_resolve && !split_zs_blit(&blits[n++], depth_resolve, target ? target : depth,
                                       RWA_SPLIT_ZS_DEPTH, true, why, why_size)) ||
       (stencil_resolve && !split_zs_blit(&blits[n++], stencil_resolve, target ? target : stencil,
                                         RWA_SPLIT_ZS_STENCIL, true, why, why_size)))
      return -1;
   for (unsigned i = 0; i < n; i++) {
      if (!split_zs_submit_blit(depth->device, &blits[i], why, why_size))
         return -1;
   }
   return 0;
}

/*
 * (the K40's) Metal's pipeline reflection (air_metal.h, struct rwa_argument), off the
 * arguments the frontend read -- names, indices, Apple's air.arg_unused, sizes and the
 * members of a buffer's struct. SpriteKit's renderer (Jet) and SceneKit look every
 * argument up BY NAME in -vertexArguments / -fragmentArguments and bind at the index it
 * reports; a pipeline with no reflection is one they bind nothing to, which is how
 * SpriteKit's FastSingle_FragFunc came to "read texture 0 and 0 textures were bound".
 */

/* what a texture argument's own declaration says (air.arg_type_name, e.g. "texture2d<float,
 * sample>" or "depth2d<float>"): MTLTextureType, enum rwa_element, its width, depth or not
 */
static bool
reflect_texture_name(const char *tn, unsigned *type, unsigned *element, unsigned *bits,
                     unsigned *depth)
{
   static const struct { const char *prefix; unsigned type; } kinds[] = {
      /* longest first: "texture2d" is a prefix of four of them */
      { "texture2d_ms_array", 8 }, { "texture2d_ms", 4 }, { "texture2d_array", 3 },
      { "texture2d", 2 }, { "texture1d_array", 1 }, { "texture1d", 0 },
      { "texturecube_array", 6 }, { "texturecube", 5 }, { "texture3d", 7 },
      { "texture_buffer", 9 }, { "depth2d_ms_array", 8 }, { "depth2d_ms", 4 },
      { "depth2d_array", 3 }, { "depth2d", 2 }, { "depthcube_array", 6 },
      { "depthcube", 5 },
   };
   if (!tn)
      return false;
   for (unsigned i = 0; i < ARRAY_SIZE(kinds); i++) {
      size_t n = strlen(kinds[i].prefix);
      if (strncmp(tn, kinds[i].prefix, n) || (tn[n] != '<' && tn[n] != '\0'))
         continue;
      *type = kinds[i].type;
      *depth = !strncmp(tn, "depth", 5);
      const char *e = tn[n] == '<' ? tn + n + 1 : "";
      *element = RWA_ELEMENT_UNKNOWN;
      *bits = 0;
      if (!strncmp(e, "float", 5)) { *element = RWA_ELEMENT_FLOAT; *bits = 32; }
      else if (!strncmp(e, "half", 4)) { *element = RWA_ELEMENT_FLOAT; *bits = 16; }
      else if (!strncmp(e, "uint", 4)) { *element = RWA_ELEMENT_UINT; *bits = 32; }
      else if (!strncmp(e, "ushort", 6)) { *element = RWA_ELEMENT_UINT; *bits = 16; }
      else if (!strncmp(e, "int", 3)) { *element = RWA_ELEMENT_INT; *bits = 32; }
      else if (!strncmp(e, "short", 5)) { *element = RWA_ELEMENT_INT; *bits = 16; }
      return true;
   }
   return false;
}

static int
reflect_arguments(const struct air_shader_info *info, void *mem_ctx, struct rwa_argument *out,
                  unsigned max, unsigned *count, char *why, size_t why_size)
{
   const char *fname = info->entry_point ? info->entry_point : "the function";
   unsigned n = 0;

   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];

      /* a member of an argument buffer is not an argument of its own, and a constexpr
       * sampler is nothing the API binds
       */
      if (r->argbuf_set != ~0u || r->inline_sampler)
         continue;
      /* Consecutive storage images expanded from one direct parameter
       * are one Metal argument. Its first resource carries the span. */
      if (i && r->kind == AIR_RESOURCE_IMAGE && r->write && r->array_length > 1 &&
          info->resources[i - 1].param == r->param)
         continue;
      if (n >= max) {
         say(why, why_size, "%s has more than %u arguments to reflect", fname, max);
         return -1;
      }
      struct rwa_argument *a = &out[n++];
      memset(a, 0, sizeof(*a));
      a->index = r->index;
      a->active = !r->unused;
      a->name = r->name ? r->name : "";
      a->type_name = r->type_name ? r->type_name : "";
      a->array_length = r->array_length ? r->array_length : 1;

      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER:
         a->kind = RWA_ARGUMENT_BUFFER;
         a->access = r->write ? (r->read ? 1 : 2) : 0;
         a->size = r->type_size ? r->type_size : r->size;
         a->align = r->type_align;
         if (r->num_members) {
            struct rwa_struct_member *m =
               ralloc_array(mem_ctx, struct rwa_struct_member, r->num_members);
            if (!m) {
               say(why, why_size, "out of memory reflecting %s", fname);
               return -1;
            }
            for (unsigned k = 0; k < r->num_members; k++)
               m[k] = (struct rwa_struct_member) {
                  .name = r->members[k].name, .type_name = r->members[k].type_name,
                  .offset = r->members[k].offset, .size = r->members[k].size,
                  .is_struct = r->members[k].is_struct,
               };
            a->members = m;
            a->member_count = r->num_members;
         }
         break;
      case AIR_RESOURCE_THREADGROUP_BUFFER:
         a->kind = RWA_ARGUMENT_THREADGROUP;
         a->access = 1;
         a->size = r->type_size;
         a->align = r->type_align;
         break;
      case AIR_RESOURCE_TEXTURE:
      case AIR_RESOURCE_IMAGE:
         a->kind = RWA_ARGUMENT_TEXTURE;
         /* (11-18) a read-only image (a cube the kernel reads) is MTLArgumentAccessReadOnly, as a texture is */
         a->access = r->kind == AIR_RESOURCE_IMAGE && r->write ? (r->read ? 1 : 2) : 0;
         a->type_known = reflect_texture_name(r->type_name, &a->texture_type, &a->element,
                                              &a->element_bits, &a->is_depth);
         break;
      case AIR_RESOURCE_SAMPLER:
         a->kind = RWA_ARGUMENT_SAMPLER;
         break;
      }
   }
   *count = n;
   return 0;
}

int
rwa_render_arguments(struct rwa_render *render, unsigned stage, struct rwa_argument *out,
                     unsigned max, unsigned *count, char *why, size_t why_size)
{
   if (count)
      *count = 0;
   if (!render || !count || (!out && max)) {
      say(why, why_size, "reflection needs a pipeline and somewhere to put it");
      return -1;
   }
   if (stage == 0)   /* the vertex stage; the generated one takes no arguments */
      return render->generated_vertex ? 0 : reflect_arguments(&render->vinfo, render->mem_ctx,
                                                              out, max, count, why, why_size);
   return reflect_arguments(&render->finfo, render->mem_ctx, out, max, count, why, why_size);
}

/*
 * (the K40's) A texture view: a second texture over the same memory, Metal's
 * -newTextureViewWithPixelFormat: and its textureType:levels:slices: form. The format may change
 * to one of the same texel size and kind -- the sRGB and linear twins SceneKit and CoreAnimation
 * reach for, or a cast between same-size colour formats -- or (12-18) to a stencil-only one, which
 * is the texture's stencil aspect (metal_stencil_only). The resource is shared by reference;
 * what changes is the format, target, levels and slices every view and surface of it is made in
 * (view_format, view_target, base_level/levels, base_layer/layers, and the shape Metal is
 * answered from).
 *
 * The type and the range by Metal's own rules (MTLTexture.h, on the textureType:levels:slices:
 * form): 1D and 1D arrays view as either; a 2D texture as 2D or a 2D array; a 2D array, a cube
 * and a cube array as any of those four; a 3D texture as 3D; a multisample texture as
 * multisample. A cube view takes six slices, a cube array a multiple of six, a 1D, 2D or 3D view
 * one. Levels and slices are counted in `texture`'s own, so a view of a view lands where its
 * parent does in their resource.
 */
static enum pipe_texture_target
view_target_of(unsigned type)
{
   switch (type) {
   case RWA_TYPE_1D: return PIPE_TEXTURE_1D;
   case RWA_TYPE_1D_ARRAY: return PIPE_TEXTURE_1D_ARRAY;
   case RWA_TYPE_2D_ARRAY: case RWA_TYPE_2D_MULTISAMPLE_ARRAY: return PIPE_TEXTURE_2D_ARRAY;
   case RWA_TYPE_CUBE: return PIPE_TEXTURE_CUBE;
   case RWA_TYPE_CUBE_ARRAY: return PIPE_TEXTURE_CUBE_ARRAY;
   case RWA_TYPE_3D: return PIPE_TEXTURE_3D;
   default: return PIPE_TEXTURE_2D;
   }
}

static bool
view_type_allowed(unsigned have, unsigned want)
{
   unsigned bit = 1u << want;
   const unsigned one_d = 1u << RWA_TYPE_1D | 1u << RWA_TYPE_1D_ARRAY;
   const unsigned layered = 1u << RWA_TYPE_2D | 1u << RWA_TYPE_2D_ARRAY | 1u << RWA_TYPE_CUBE |
                            1u << RWA_TYPE_CUBE_ARRAY;
   const unsigned ms = 1u << RWA_TYPE_2D_MULTISAMPLE | 1u << RWA_TYPE_2D_MULTISAMPLE_ARRAY;

   if (want > RWA_TYPE_2D_MULTISAMPLE_ARRAY)
      return false;
   switch (have) {
   case RWA_TYPE_1D: case RWA_TYPE_1D_ARRAY: return bit & one_d;
   case RWA_TYPE_2D: return bit & (1u << RWA_TYPE_2D | 1u << RWA_TYPE_2D_ARRAY);
   case RWA_TYPE_2D_ARRAY: case RWA_TYPE_CUBE: case RWA_TYPE_CUBE_ARRAY: return bit & layered;
   case RWA_TYPE_3D: return want == RWA_TYPE_3D;
   case RWA_TYPE_2D_MULTISAMPLE: case RWA_TYPE_2D_MULTISAMPLE_ARRAY: return bit & ms;
   default: return false;
   }
}

struct rwa_texture *
rwa_texture_subview(struct rwa_texture *texture, const struct rwa_texture_shape *shape,
                    unsigned base_level, unsigned levels, unsigned base_slice, unsigned slices,
                    char *why, size_t why_size)
{
   if (!texture || !shape) {
      say(why, why_size, "a view needs a texture and the shape it is to have");
      return NULL;
   }
   enum pipe_format from = texture->res->format;
   enum pipe_format view_format;
   const char *view_name;
   if (texture->private_depth_plane && !metal_stencil_only(shape->pixel_format)) {
      say(why, why_size, "a Stencil8 allocation has no visible depth plane to view");
      return NULL;
   }
   /* (the K40's, 12-18) a stencil-only format views the stencil aspect of whatever the texture is underneath --
    * Depth32Float_Stencil8, a Stencil8 made as one, or a Stencil8 of its own -- in the resource's own format, sampled
    * as that aspect (metal_stencil_only, sample_format) */
   if (metal_stencil_only(shape->pixel_format)) {
      if (!format_has_stencil(from)) {
         say(why, why_size, "a view of %s as %s: that texture has no stencil aspect to view",
             texture->format_name, metal_stencil_only_name(shape->pixel_format));
         return NULL;
      }
      view_format = from;
      view_name = metal_stencil_only_name(shape->pixel_format);
   } else {
      const struct rwa_pixel_format *fmt = pixel_format(shape->pixel_format);
      if (!fmt) {
         say(why, why_size, "a view as MTLPixelFormat %u, which has no translation here",
             shape->pixel_format);
         return NULL;
      }
      if (util_format_get_blocksize(fmt->pipe) != util_format_get_blocksize(from) ||
          util_format_get_blockwidth(fmt->pipe) != util_format_get_blockwidth(from) ||
          util_format_get_blockheight(fmt->pipe) != util_format_get_blockheight(from) ||
          util_format_is_depth_or_stencil(fmt->pipe) != util_format_is_depth_or_stencil(from)) {
         say(why, why_size, "a view of %s as %s: Metal views a texture only as a format of the "
                            "same texel size and kind", texture->format_name, fmt->name);
         return NULL;
      }
      view_format = fmt->pipe;
      view_name = fmt->name;
   }
   unsigned have = texture->shape.type, want = shape->type;
   const char *want_name = texture_type_name(want) ? texture_type_name(want) : "type nobody has";
   if (!view_type_allowed(have, want)) {
      say(why, why_size, "a view of a %s as a %s: Metal views a 1D texture as 1D types, a 2D "
                         "one as 2D or a 2D array, a 2D array or a cube as 2D, 2D arrays and "
                         "cubes, a 3D one as 3D and a multisample one as multisample",
          texture_type_name(have), want_name);
      return NULL;
   }
   if (levels == 0 || base_level >= texture->levels || levels > texture->levels - base_level) {
      say(why, why_size, "a view of levels %u+%u of a texture with %u", base_level, levels,
          texture->levels);
      return NULL;
   }
   if (slices == 0 || base_slice >= texture->layers || slices > texture->layers - base_slice) {
      say(why, why_size, "a view of slices %u+%u of a texture with %u", base_slice, slices,
          texture->layers);
      return NULL;
   }
   bool arrayed = want == RWA_TYPE_1D_ARRAY || want == RWA_TYPE_2D_ARRAY ||
                  want == RWA_TYPE_2D_MULTISAMPLE_ARRAY;
   if ((want == RWA_TYPE_CUBE && slices != 6) || (want == RWA_TYPE_CUBE_ARRAY && slices % 6) ||
       (!arrayed && want != RWA_TYPE_CUBE && want != RWA_TYPE_CUBE_ARRAY && slices != 1)) {
      say(why, why_size, "a %s view of %u slices: a cube takes six, a cube array a multiple of "
                         "six, and a texture that is not an array one", want_name, slices);
      return NULL;
   }
   struct rwa_texture *view = calloc(1, sizeof(*view));
   if (!view) {
      say(why, why_size, "out of memory making a texture view");
      return NULL;
   }
   *view = *texture;
   view->view = NULL;
   view->surface = NULL;   /* (its own, in its own format, level and slice) */
   view->tile_surface = NULL;
   view->res = NULL;
   pipe_resource_reference(&view->res, texture->res);
   view->format_name = view_name;
   view->view_format = view_format;
   view->base_level = texture->base_level + base_level;
   view->base_layer = texture->base_layer + base_slice;
   view->levels = levels;
   view->layers = slices;
   view->view_target = view_target_of(want);

   /* the shape it answers Metal from: its own level 0's size, levels and slices */
   const struct pipe_resource *res = texture->res;
   bool rows = res->target != PIPE_TEXTURE_1D && res->target != PIPE_TEXTURE_1D_ARRAY;
   view->shape.pixel_format = shape->pixel_format;
   view->shape.type = want;
   view->shape.width = u_minify(res->width0, view->base_level);
   view->shape.height = rows ? u_minify(res->height0, view->base_level) : 1;
   view->shape.depth = res->target == PIPE_TEXTURE_3D ? u_minify(res->depth0, view->base_level) : 1;
   view->shape.mip_levels = levels;
   view->shape.array_length = want == RWA_TYPE_CUBE_ARRAY ? slices / 6 : arrayed ? slices : 1;
   return view;
}

int
rwa_texture_swizzle(struct rwa_texture *texture, const unsigned char swizzle[4], char *why,
                    size_t why_size)
{
   if (!texture || !swizzle) {
      say(why, why_size, "a swizzle needs a texture and its four channels");
      return -1;
   }
   for (unsigned c = 0; c < 4; c++) {
      if (swizzle[c] > 5) {
         say(why, why_size, "a swizzle of %u for channel %u: MTLTextureSwizzle is 0 to 5",
             swizzle[c], c);
         return -1;
      }
   }
   bool identity = swizzle[0] == 2 && swizzle[1] == 3 && swizzle[2] == 4 && swizzle[3] == 5;
   texture->swizzled = !identity;
   memcpy(texture->swizzle, swizzle, 4);
   /* (a view made before reads the old channels: the next binding makes another. Metal sets a
    * swizzle when it makes the texture, before anything samples it, so there is none) */
   if (texture->view) {
      if (kept_holds(texture->device, texture->view, NULL))
         kept_drop(texture->device);   /* (the K40's, 11-16: rwa_device.kept) */
      view_let_go(texture);
   }
   return 0;
}

/* (the K40's) the whole of the texture: rwa_texture_subview over every level and slice */
struct rwa_texture *
rwa_texture_view(struct rwa_texture *texture, const struct rwa_texture_shape *shape, char *why,
                 size_t why_size)
{
   if (!texture) {
      say(why, why_size, "a view needs a texture and the shape it is to have");
      return NULL;
   }
   return rwa_texture_subview(texture, shape, 0, texture->levels, 0, texture->layers, why,
                              why_size);
}

int
rwa_compute_arguments(struct rwa_compute *compute, struct rwa_argument *out, unsigned max,
                      unsigned *count, char *why, size_t why_size)
{
   if (count)
      *count = 0;
   if (!compute || !count || (!out && max)) {
      say(why, why_size, "reflection needs a pipeline and somewhere to put it");
      return -1;
   }
   return reflect_arguments(&compute->info, compute->mem_ctx, out, max, count, why, why_size);
}
