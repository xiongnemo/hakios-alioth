/*
 * cadraws (2026-12-15, ca-fastdraw): a CoreAnimation-shaped command stream replayed through libhakios.air, the way
 * alioth_metal.m's run thread replays one (rwa_render_draw with keep_bound, rwa_flush + rwa_fence_wait at the end of
 * each command buffer), with every draw TIMED -- the per-draw processor cost of the library and the Gallium driver
 * under it, which metal_stats measures on the phone as "run ... (N draws, M ms of them in the library)".
 *
 * The stream (what metal_stats says the compositor asks for under ca_metal=1, 12-13/12-14): a few pipelines, each with
 * two BGRA8 colour attachments (the second not written), source-over blending; every draw a quad of four vertices out
 * of a ring of vertex memory at a new offset, its constant buffers at new offsets in a ring of uniforms (every Nth
 * one at an offset that is not a multiple of 16: a copy), one or two textures out of a pool, one of two samplers,
 * a scissor that moves; the passes alternate between the "screen" and small offscreen targets, and the first draw
 * of a pass samples what the pass before drew (CA's backdrop / blur passes), so every pass switch is a batch flushed
 * by a read dependency inside a draw.
 *
 *   cadraws [-f FRAMES] [-w WARMUP] [-p PASSES] [-d DRAWS] [-t TEXTURES] [-u N] [-W W -H H] [-c] [-q] PIPE...
 *     PIPE   VERT.bc:VENTRY:FRAG.bc:FENTRY (a pipeline; draws cycle through them in runs of -r draws)
 *     -f 60  frames measured, after -w 5 warm-up frames (pipelines' first draws compile variants)
 *     -p 8   passes a frame, -d 16 draws a pass, -t 48 textures in each slot's pool, -r 3 draws a run of one pipeline
 *     -u 8   every 8th constant buffer bound at an offset that is not a multiple of 16, a copy (0: none; the phone's
 *            compositor: 14 % of its constant buffers copied, ~370 bytes each)
 *     -W 1080 -H 2400  the screen's size (the offscreen targets are a quarter of it each way)
 *     -c     after the last frame, a checksum of every target (FNV-1a of its bytes): an A/B of two library settings
 *            on the same stream must print the same line
 *     -q     only the result lines
 *     -n     no pass reads what the pass before drew (no flush of the batch before inside a draw)
 *     -x     each quad a triangle strip of four vertices, not indexed (the first vertex's road, not the index bias)
 * The library's own switches come from the environment as on the phone (HAKIOS_METAL_*); RWA_SOFTWARE=1 is softpipe,
 * otherwise freedreno on whatever msm device opens (on the PC: Mesa's noop drm-shim, FD_GPU_ID=650, LD_PRELOAD).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "air_metal.h"

enum { BGRA8 = 80, RGBA8 = 70, RGBA16F = 115, RGBA16U = 113, RGBA16S = 114, RGBA32U = 123, RGBA32S = 124 };
enum { TT_2D = 2 };
enum { U_READ = 1, U_WRITE = 2, U_RT = 4 };
enum { VF_FLOAT4 = 31, VF_INT4 = 35, VF_UINT4 = 39 };
/* the vertex descriptor: CA's configures 2 or 4 attributes from buffer indices 0 and 1 (the phone's log, 12-13), so
 * here attribute i is a float4 in buffer i & 1 at 16 * (i >> 1) -- two streams, each a ring of its own */
#define NSTREAM 2
#define VSTRIDE 128
#define VRING (1u << 20)     /* each stream: 2048 draws of four vertices before it wraps */
#define URING (8u << 10)     /* each stage's and index's uniform ring (a copy of "the rest" of it stays small) */
#define MAXP 16
#define POOL 64
#define MAXA 64

static char why[1024];

#ifdef CADRAWS_SHIM_OPEN
/* (the PC: Mesa's noop drm-shim answers an open() of /dev/dri/renderD128, and libdrm's drmOpenWithType passes that
 * node over -- so this program, linked -rdynamic, is the library's drmOpenWithType) */
#include <fcntl.h>
int drmOpenWithType(const char *name, const char *busid, int type);
int drmOpenWithType(const char *name, const char *busid, int type)
{
	(void)name; (void)busid; (void)type;
	return open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
}
#endif

struct pipe {
	struct rwa_render *r;
	struct rwa_render_info info;
	struct rwa_argument va[MAXA], fa[MAXA];
	unsigned nva, nfa;
	/* per stage: which buffer indices are constant arguments (with their sizes), which texture slots, samplers */
	unsigned vbuf_mask, fbuf_mask, vsize[32], fsize[32];
	unsigned ftex_mask, fsamp_mask, vtex_mask;
	struct rwa_texture *pool[32][POOL];   /* each fragment texture slot's pool (element kind as declared) */
	int dep_ok[32];                        /* a slot a pass's target (BGRA8 2D, float) may be bound at */
};

static void *load(const char *path, size_t *n)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); exit(2); }
	fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
	void *b = malloc(*n);
	if (fread(b, 1, *n, f) != *n) exit(2);
	fclose(f);
	return b;
}

static double clock_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/* the per-draw clock: the processor's cycle counter where there is one (WSL 1's clock_gettime is a system call, ~1 us
 * a draw of its own), in its own ticks -- turned into microseconds at the end against clock_us over the whole run */
#if defined(__x86_64__)
static double now_us(void) { return (double)__builtin_ia32_rdtsc(); }
#elif defined(__aarch64__)
static double now_us(void) { uint64_t v; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v)); return (double)v; }
#else
static double now_us(void) { return clock_us(); }
#endif

static struct rwa_texture *tex2d(struct rwa_device *d, unsigned format, unsigned w, unsigned h, unsigned usage)
{
	struct rwa_texture_shape s = { .pixel_format = format, .type = TT_2D, .width = w, .height = h, .depth = 1,
				       .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = usage };
	struct rwa_texture *t = rwa_texture_create(d, &s, why, sizeof(why));
	if (!t) { fprintf(stderr, "cadraws: texture %u %ux%u: %s\n", format, w, h, why); exit(1); }
	return t;
}

/* "vertex attribute N of F is T, which wants signed integer components ..." -> attribute N wants Int4 */
static int fix_attribute(struct rwa_render_shape *shape)
{
	unsigned idx;
	const char *p = strstr(why, "vertex attribute ");
	if (!p || sscanf(p, "vertex attribute %u", &idx) != 1 || idx >= RWA_MAX_VERTEX_ATTRIBUTES)
		return 0;
	const char *w = strstr(p, "which wants ");
	if (!w) return 0;
	unsigned want = !strncmp(w + 12, "signed integer", 14) ? VF_INT4 :
			!strncmp(w + 12, "unsigned integer", 16) ? VF_UINT4 :
			!strncmp(w + 12, "floating-point", 14) ? VF_FLOAT4 : 0;
	if (!want || shape->vertex_attribute[idx].format == want)
		return 0;
	shape->vertex_attribute[idx].format = want;
	return 1;
}

static int make_pipe(struct rwa_device *d, struct pipe *p, const char *spec, unsigned ntex, unsigned texw)
{
	char vpath[512], ventry[256], fpath[512], fentry[256];
	if (sscanf(spec, "%511[^:]:%255[^:]:%511[^:]:%255s", vpath, ventry, fpath, fentry) != 4) {
		fprintf(stderr, "cadraws: %s: not VERT.bc:VENTRY:FRAG.bc:FENTRY\n", spec);
		return -1;
	}
	size_t vn = 0, fn = 0;
	void *vbc = strcmp(vpath, "-") ? load(vpath, &vn) : NULL;
	void *fbc = load(fpath, &fn);
	struct rwa_render_shape shape;
	memset(&shape, 0, sizeof(shape));
	shape.color_count = 2;
	shape.color_format[0] = shape.color_format[1] = BGRA8;
	shape.sample_count = 1;
	/* source-over, premultiplied (CA's "sov"): One, OneMinusSourceAlpha; the second attachment not written */
	shape.color_blend[0] = (struct rwa_color_blend){ .blending_enabled = 1, .source_rgb_blend_factor = 1,
		.destination_rgb_blend_factor = 5, .source_alpha_blend_factor = 1, .destination_alpha_blend_factor = 5,
		.write_mask = 0xf };
	shape.color_blend[1] = (struct rwa_color_blend){ .source_rgb_blend_factor = 1, .source_alpha_blend_factor = 1,
		.write_mask = 0 };
	shape.color_blend_count = 2;
	if (vbc) {
		for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
			shape.vertex_attribute[i].format = VF_FLOAT4;
			shape.vertex_attribute[i].offset = 16 * (i >> 1);
			shape.vertex_attribute[i].buffer_index = i & 1;
		}
		for (unsigned k = 0; k < NSTREAM; k++) {
			shape.vertex_layout[k].stride = VSTRIDE;
			shape.vertex_layout[k].step_function = 1;
		}
	}
	for (int tries = 0; tries < 40; tries++) {
		memset(&p->info, 0, sizeof(p->info));
		why[0] = 0;
		p->r = rwa_render_create(d, vbc, vn, vbc ? ventry : NULL, fbc, fn, fentry, &shape, &p->info, why,
					 sizeof(why));
		if (p->r || !vbc || !fix_attribute(&shape))
			break;
	}
	if (!p->r) {
		fprintf(stderr, "cadraws: %s: refused: %s\n", fentry, why);
		return -1;
	}
	if (p->info.vertex_argbuf_mask || p->info.fragment_argbuf_mask) {
		fprintf(stderr, "cadraws: %s: has argument buffers (not in this stream)\n", fentry);
		return -1;
	}
	if ((vbc && rwa_render_arguments(p->r, 0, p->va, MAXA, &p->nva, why, sizeof(why)) != 0) ||
	    rwa_render_arguments(p->r, 1, p->fa, MAXA, &p->nfa, why, sizeof(why)) != 0) {
		fprintf(stderr, "cadraws: %s: arguments: %s\n", fentry, why);
		return -1;
	}
	for (unsigned i = 0; i < p->nva; i++) {
		const struct rwa_argument *a = &p->va[i];
		if (a->kind == RWA_ARGUMENT_BUFFER && a->index < 32 && a->index >= NSTREAM) {
			p->vbuf_mask |= 1u << a->index;
			p->vsize[a->index] = a->size ? a->size : 256;
		} else if (a->kind == RWA_ARGUMENT_TEXTURE) {
			p->vtex_mask |= 1u << a->index;
		}
	}
	struct rwa_texture_decl decl[32];
	unsigned ndecl = 0;
	if (rwa_module_textures(d, fbc, fn, fentry, decl, 32, &ndecl, why, sizeof(why)) != 0)
		ndecl = 0;
	for (unsigned i = 0; i < p->nfa; i++) {
		const struct rwa_argument *a = &p->fa[i];
		if (a->kind == RWA_ARGUMENT_BUFFER && a->index < 32) {
			p->fbuf_mask |= 1u << a->index;
			p->fsize[a->index] = a->size ? a->size : 256;
		} else if (a->kind == RWA_ARGUMENT_SAMPLER && a->index < 16) {
			p->fsamp_mask |= 1u << a->index;
		} else if (a->kind == RWA_ARGUMENT_TEXTURE && a->index < 32) {
			unsigned el = a->element, bits = a->element_bits, type = a->type_known ? a->texture_type : TT_2D;
			unsigned usage = U_READ;
			for (unsigned j = 0; j < ndecl; j++)
				if (decl[j].index == a->index) {
					el = decl[j].element; bits = decl[j].element_bits; usage |= decl[j].usage;
					type = decl[j].type_known ? decl[j].type : TT_2D;
				}
			if (type != TT_2D || a->is_depth) {
				fprintf(stderr, "cadraws: %s: texture %u is not a plain 2D one (not in this stream)\n",
					fentry, a->index);
				return -1;
			}
			unsigned fmt = el == RWA_ELEMENT_INT ? (bits == 16 ? RGBA16S : RGBA32S) :
				       el == RWA_ELEMENT_UINT ? (bits == 16 ? RGBA16U : RGBA32U) : BGRA8;
			p->ftex_mask |= 1u << a->index;
			p->dep_ok[a->index] = fmt == BGRA8;
			for (unsigned k = 0; k < ntex; k++) {
				p->pool[a->index][k] = tex2d(d, fmt, texw + 4 * (k % 5), texw + 8 * (k % 3), usage | U_READ);
				/* a pattern, so that a draw that samples it draws something an A/B can tell apart */
				unsigned tw = texw + 4 * (k % 5), th = texw + 8 * (k % 3);
				size_t px = fmt == BGRA8 ? 4 : bits == 16 ? 8 : 16;
				uint8_t *bytes = malloc((size_t)tw * th * px);
				for (size_t b = 0; b < (size_t)tw * th * px; b++)
					bytes[b] = (uint8_t)(b * 7 + k * 31 + a->index * 13);
				const unsigned o[3] = { 0, 0, 0 }, e[3] = { tw, th, 1 };
				if (rwa_texture_write(p->pool[a->index][k], 0, 0, o, e, bytes, 0, why, sizeof(why)) != 0) {
					fprintf(stderr, "cadraws: texture write: %s\n", why);
					return -1;
				}
				free(bytes);
			}
		}
	}
	if (getenv("CADRAWS_VERBOSE")) {
		fprintf(stderr, "cadraws: %s / %s: vertex buffers", ventry, fentry);
		for (unsigned i = 0; i < 32; i++)
			if (p->vbuf_mask & (1u << i)) fprintf(stderr, " %u(%u)", i, p->vsize[i]);
		fprintf(stderr, ", fragment buffers");
		for (unsigned i = 0; i < 32; i++)
			if (p->fbuf_mask & (1u << i)) fprintf(stderr, " %u(%u)", i, p->fsize[i]);
		fprintf(stderr, ", textures %#x samplers %#x, streams %u mask %#x\n", p->ftex_mask, p->fsamp_mask,
			p->info.vertex_streams, p->info.vertex_stream_mask);
	}
	if (p->vtex_mask) {
		fprintf(stderr, "cadraws: %s: the vertex stage samples textures (not in this stream)\n", ventry);
		return -1;
	}
	return 0;
}

static uint32_t fnv(uint32_t h, const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i++)
		h = (h ^ b[i]) * 16777619u;
	return h;
}

int main(int argc, char **argv)
{
	unsigned frames = 60, warm = 5, passes = 8, draws = 16, ntex = 48, unaligned = 8, run = 3, W = 1080, H = 2400;
	int checksum = 0, quiet = 0, nodep = 0, strips = 0, opt;
	while ((opt = getopt(argc, argv, "f:w:p:d:t:u:r:W:H:cqnx")) != -1) {
		switch (opt) {
		case 'f': frames = atoi(optarg); break;
		case 'w': warm = atoi(optarg); break;
		case 'p': passes = atoi(optarg); break;
		case 'd': draws = atoi(optarg); break;
		case 't': ntex = atoi(optarg); break;
		case 'u': unaligned = atoi(optarg); break;
		case 'r': run = atoi(optarg); break;
		case 'W': W = atoi(optarg); break;
		case 'H': H = atoi(optarg); break;
		case 'c': checksum = 1; break;
		case 'q': quiet = 1; break;
		case 'n': nodep = 1; break;
		case 'x': strips = 1; break;
		default: return 2;
		}
	}
	argc -= optind; argv += optind;
	if (argc < 1 || argc > MAXP || ntex < 1 || ntex > POOL || passes < 1 || draws < 1 || run < 1) {
		fprintf(stderr, "usage: cadraws [-f FRAMES] [-w WARMUP] [-p PASSES] [-d DRAWS] [-t TEXTURES] [-u N] "
				"[-r RUN] [-W W -H H] [-c] [-q] VERT.bc:VENTRY:FRAG.bc:FENTRY...\n");
		return 2;
	}
	struct rwa_device *d = rwa_device_open(why, sizeof(why));
	if (!d) { printf("cadraws: device: %s\n", why); return 1; }
	rwa_device_set_deferred(d, 1);
	if (!quiet)
		printf("cadraws: device \"%s\"\n", rwa_device_name(d));
	static struct pipe pipes[MAXP];
	unsigned np = 0;
	for (int i = 0; i < argc; i++)
		if (make_pipe(d, &pipes[np], argv[i], ntex, 32) == 0)
			np++;
	if (np == 0) { printf("cadraws: no pipeline\n"); return 1; }

	/* the targets: the screen, and three offscreen pairs a quarter of it each way */
	enum { NOFF = 3 };
	struct rwa_texture *screen[2], *off[NOFF][2];
	for (int i = 0; i < 2; i++)
		screen[i] = tex2d(d, BGRA8, W, H, U_READ | U_RT);
	for (int k = 0; k < NOFF; k++)
		for (int i = 0; i < 2; i++)
			off[k][i] = tex2d(d, BGRA8, W / 4, H / 4, U_READ | U_RT);
	/* vertex memory: vertex n is corner n % 4 of a quad, every attribute the same float4 */
	struct rwa_buffer *vring[NSTREAM];
	struct rwa_buffer *index = rwa_buffer_create(d, 64, why, sizeof(why));
	struct rwa_buffer *uring[2][32] = { { 0 } };   /* [vertex, fragment][buffer index] */
	for (unsigned k = 0; k < NSTREAM; k++)
		if (!(vring[k] = rwa_buffer_create(d, VRING, why, sizeof(why)))) { printf("cadraws: buffer: %s\n", why); return 1; }
	if (!index) { printf("cadraws: buffer: %s\n", why); return 1; }
	for (unsigned k = 0; k < NSTREAM; k++) {
		float *v = rwa_buffer_map(vring[k]);
		static const float corner[4][2] = { { -1, -1 }, { 1, -1 }, { -1, 1 }, { 1, 1 } };
		for (unsigned n = 0; n < VRING / VSTRIDE; n++) {
			float s = 0.3f + 0.6f * (float)((n / 4) % 7) / 7.0f, x = 0.1f * (float)((n / 4) % 5) - 0.2f;
			for (unsigned a = 0; a < VSTRIDE / 16; a++) {
				float *f = v + (n * VSTRIDE + a * 16) / 4;
				f[0] = x + s * corner[n % 4][0];
				f[1] = s * corner[n % 4][1];
				f[2] = 0.0f;
				f[3] = 1.0f;
			}
		}
	}
	{
		uint16_t *ix = rwa_buffer_map(index);
		const uint16_t q[6] = { 0, 1, 2, 2, 1, 3 };
		memcpy(ix, q, sizeof(q));
	}
	for (unsigned p = 0; p < np; p++)
		for (unsigned st = 0; st < 2; st++) {
			unsigned mask = st ? pipes[p].fbuf_mask : pipes[p].vbuf_mask;
			for (unsigned i = 0; i < 32; i++) {
				if (!(mask & (1u << i)) || uring[st][i])
					continue;
				uring[st][i] = rwa_buffer_create(d, URING, why, sizeof(why));
				if (!uring[st][i]) { printf("cadraws: buffer: %s\n", why); return 1; }
				/* a near-identity matrix over and over (1 on the diagonal, 0.25 elsewhere): a float4x4 at a 64-byte
				 * offset keeps the quad on the screen, and a scalar (an opacity, a colour) is never 0 */
				float *f = rwa_buffer_map(uring[st][i]);
				for (unsigned k = 0; k < URING / 4; k++)
					f[k] = (k % 16) % 5 == 0 ? 1.0f : 0.25f;
			}
		}
	struct rwa_sampler *samp[2];
	for (int i = 0; i < 2; i++) {
		const struct rwa_sampler_state st = { .min_filter = i, .mag_filter = i, .max_anisotropy = 1,
						      .normalized_coordinates = 1, .lod_min = 0.0f, .lod_max = 65504.0f };
		samp[i] = rwa_sampler_create(d, &st, why, sizeof(why));
		if (!samp[i]) { printf("cadraws: sampler: %s\n", why); return 1; }
	}

	const double c0 = clock_us(), k0 = now_us();
	size_t vpos = 0, upos[2][32] = { { 0 } };
	unsigned seq = 0, ubinds = 0;
	double t_draw = 0, t_first = 0, t_flush = 0, t_frame = 0, worst = 0;
	unsigned n_draw = 0, n_first = 0;
	static const float clear[2][4] = { { 0, 0, 0, 0 }, { 0, 0, 0, 0 } };
	for (unsigned frame = 0; frame < warm + frames; frame++) {
		const int measured = frame >= warm;
		double f0 = now_us();
		int cleared_screen = 0, cleared_off[NOFF] = { 0 };
		struct rwa_texture *prev = NULL;
		for (unsigned pass = 0; pass < passes; pass++) {
			int on_screen = pass % 2 == 0;
			unsigned k = (pass / 2) % NOFF;
			struct rwa_texture *color[2] = { on_screen ? screen[0] : off[k][0], on_screen ? screen[1] : off[k][1] };
			int *cleared = on_screen ? &cleared_screen : &cleared_off[k];
			unsigned tw = on_screen ? W : W / 4, th = on_screen ? H : H / 4;
			for (unsigned dn = 0; dn < draws; dn++, seq++) {
				struct pipe *p = &pipes[(seq / run) % np];
				struct rwa_buffer *vb[32] = { 0 }, *fb[32] = { 0 };
				struct rwa_buffer_bind vt[32], ft[32];
				memset(vt, 0, sizeof(vt));
				memset(ft, 0, sizeof(ft));
				unsigned nvb = 0, nfb = 0;
				for (unsigned st = 0; st < 2; st++) {
					unsigned mask = st ? p->fbuf_mask : p->vbuf_mask;
					for (unsigned i = 0; i < 32; i++) {
						if (!(mask & (1u << i)))
							continue;
						unsigned size = st ? p->fsize[i] : p->vsize[i];
						size_t at = upos[st][i];
						if (at + size + 64 > URING)
							at = 0;
						if (unaligned && ++ubinds % unaligned == 0)
							at += 4;   /* (a multiple of 4, as Metal allows, and not of 16) */
						upos[st][i] = (at + size + 15) & ~(size_t)15;
						if (st) {
							fb[i] = uring[1][i]; ft[i] = (struct rwa_buffer_bind){ fb[i], at };
							nfb = i + 1 > nfb ? i + 1 : nfb;
						} else {
							vb[i] = uring[0][i]; vt[i] = (struct rwa_buffer_bind){ vb[i], at };
							nvb = i + 1 > nvb ? i + 1 : nvb;
						}
					}
				}
				struct rwa_texture *tex[32] = { 0 };
				struct rwa_sampler *sm[16] = { 0 };
				unsigned ntx = 0, nsm = 0;
				for (unsigned i = 0; i < 32; i++) {
					if (!(p->ftex_mask & (1u << i)))
						continue;
					/* the pass's first draw reads what the pass before drew (a dependency) */
					tex[i] = dn == 0 && prev && !nodep && p->dep_ok[i] ? prev : p->pool[i][(seq * 5 + i * 3) % ntex];
					ntx = i + 1;
				}
				for (unsigned i = 0; i < 16; i++)
					if (p->fsamp_mask & (1u << i)) {
						sm[i] = samp[(seq / 4 + i) % 2];
						nsm = i + 1;
					}
				struct rwa_vertex_stream streams[RWA_MAX_VERTEX_BUFFERS];
				memset(streams, 0, sizeof(streams));
				if (vpos + 4 * VSTRIDE > VRING)
					vpos = 0;
				for (unsigned i = 0; i < p->info.vertex_streams && i < RWA_MAX_VERTEX_BUFFERS; i++)
					if (p->info.vertex_stream_mask & (1u << i))
						streams[i] = (struct rwa_vertex_stream){ .buffer = vring[i % NSTREAM], .offset = vpos };
				vpos += 4 * VSTRIDE;
				const unsigned sc[4] = { (seq * 37) % (tw / 2), (seq * 53) % (th / 2), tw / 2, th / 2 };
				const float vp[4] = { 0, 0, (float)tw, (float)th };
				const int clears = !*cleared;
				struct rwa_draw dr = {
					.color = color, .color_count = 2,
					.vertex = { .buffers = vb, .buffer_count = nvb },
					.fragment = { .buffers = fb, .buffer_count = nfb, .textures = tex, .texture_count = ntx,
						      .samplers = sm, .sampler_count = nsm },
					.primitive = p->info.generated_vertex_stage || strips ? 4 : 3,
					.vertex_count = p->info.generated_vertex_stage || strips ? 4 : 6,
					.index_buffer = p->info.generated_vertex_stage || strips ? NULL : index,
					.index_type = 0,
					.vertex_streams = streams, .vertex_stream_count = p->info.vertex_streams,
					.vertex_buffer_table = vt, .vertex_buffer_table_count = nvb,
					.fragment_buffer_table = ft, .fragment_buffer_table_count = nfb,
					.viewport = vp, .scissor = sc,
					.keep_bound = 1,
					.clear_colors = clears ? &clear[0][0] : NULL, .clear_color_mask = clears ? 3u : 0u,
				};
				double t0 = now_us();
				if (rwa_render_draw(p->r, &dr, why, sizeof(why)) != 0) {
					printf("cadraws: draw %u of pass %u of frame %u refused: %s\n", dn, pass, frame, why);
					return 1;
				}
				double dt = now_us() - t0;
				*cleared = 1;
				if (measured) {
					if (dn == 0) { t_first += dt; n_first++; }
					else { t_draw += dt; n_draw++; }
					worst = dt > worst ? dt : worst;
				}
			}
			prev = color[0];
		}
		double fl0 = now_us();
		void *fence = rwa_flush(d, 1);
		if (fence && rwa_fence_wait(d, fence, why, sizeof(why)) != 0) {
			printf("cadraws: fence: %s\n", why);
			return 1;
		}
		double f1 = now_us();
		if (measured) {
			t_flush += f1 - fl0;
			t_frame += f1 - f0;
		}
	}
	/* ticks -> microseconds */
	const double scale = (clock_us() - c0) / (now_us() - k0);
	t_draw *= scale; t_first *= scale; t_flush *= scale; t_frame *= scale; worst *= scale;
	unsigned all = n_draw + n_first;
	printf("cadraws: %u pipelines, %u frames of %u passes x %u draws: a draw %.2f us (a pass's first %.2f us, the "
	       "others %.2f us, the longest %.1f us); the flush %.1f us a frame; a frame %.1f us\n", np, frames, passes,
	       draws, all ? (t_draw + t_first) / all : 0.0, n_first ? t_first / n_first : 0.0,
	       n_draw ? t_draw / n_draw : 0.0, worst, frames ? t_flush / frames : 0.0, frames ? t_frame / frames : 0.0);
	uint64_t bc[64] = { 0 };
	unsigned nbc = rwa_device_bind_counts(d, bc, 64);
	if (!quiet && nbc > RWA_BC_SAMPLERS_SAME)
		printf("cadraws: binds: draws %llu, constant buffers %llu (same %llu), copies %llu (%.1f KB, %.1f KB left out), "
		       "vertex buffers %llu (same %llu), views %llu (kept %llu), samplers %llu (kept %llu)\n",
		       (unsigned long long)bc[RWA_BC_DRAWS], (unsigned long long)bc[RWA_BC_CB],
		       (unsigned long long)bc[RWA_BC_CB_SAME], (unsigned long long)bc[RWA_BC_COPY_OFFSET],
		       bc[RWA_BC_COPY_OFFSET_BYTES] / 1024.0, bc[RWA_BC_COPY_TRIMMED_BYTES] / 1024.0,
		       (unsigned long long)bc[RWA_BC_VB], (unsigned long long)bc[RWA_BC_VB_SAME],
		       (unsigned long long)bc[RWA_BC_VIEWS], (unsigned long long)bc[RWA_BC_VIEWS_SAME],
		       (unsigned long long)bc[RWA_BC_SAMPLERS], (unsigned long long)bc[RWA_BC_SAMPLERS_SAME]);
	if (!quiet && nbc > RWA_BC_FAST_VELEM_SHARED && bc[RWA_BC_FAST_DRAWS])
		printf("cadraws: fast: %llu draws, %llu folded, %llu framebuffers kept, %llu vertex elements shared; checks "
		       "skipped: %llu attachments, %llu stages\n", (unsigned long long)bc[RWA_BC_FAST_DRAWS],
		       (unsigned long long)bc[RWA_BC_FAST_FOLDED], (unsigned long long)bc[RWA_BC_FAST_FB_KEPT],
		       (unsigned long long)bc[RWA_BC_FAST_VELEM_SHARED], (unsigned long long)bc[RWA_BC_LEAN_ATTACH],
		       (unsigned long long)bc[RWA_BC_LEAN_CHECKS]);
	if (checksum) {
		if (rwa_finish(d, why, sizeof(why)) != 0) { printf("cadraws: finish: %s\n", why); return 1; }
		struct rwa_texture *all_t[2 + 2 * NOFF] = { screen[0], screen[1] };
		for (int k = 0; k < NOFF; k++) { all_t[2 + 2 * k] = off[k][0]; all_t[3 + 2 * k] = off[k][1]; }
		printf("cadraws: checksum");
		for (unsigned i = 0; i < 2 + 2 * NOFF; i++) {
			unsigned w = i < 2 ? W : W / 4, h = i < 2 ? H : H / 4;
			uint8_t *px = malloc((size_t)w * h * 4);
			const unsigned o[3] = { 0, 0, 0 }, e[3] = { w, h, 1 };
			if (rwa_texture_read(all_t[i], 0, 0, o, e, px, 0, why, sizeof(why)) != 0) {
				printf("\ncadraws: read: %s\n", why);
				return 1;
			}
			size_t nonzero = 0;
			for (size_t b = 0; b < (size_t)w * h * 4; b++)
				nonzero += px[b] != 0;
			printf(" %08x/%zu", fnv(2166136261u, px, (size_t)w * h * 4), nonzero);
			free(px);
		}
		printf("\n");
	}
	rwa_device_close(d);
	return 0;
}
