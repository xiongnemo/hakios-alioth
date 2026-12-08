/*
 * from oosexgang/hakios-xnu-kernel common e72c3edd: components/metal/tools/air/softpipesweep.c (MIT)
 *
 * softpipesweep: one function made into a pipeline through libhakios.air on softpipe (RWA_SOFTWARE=1) -- and,
 * the K40's addition (12-09, W9 A1a), then RUN once with dummy inputs: a kernel dispatched over a small grid,
 * a fragment function drawn over the library's generated quad, a vertex function drawn as one triangle with
 * tools/air/rast_frag.ll's red for its fragment stage. Every resource the function declares is made from the
 * library's own reflection (rwa_compute_arguments / rwa_render_arguments, rwa_module_textures,
 * rwa_module_argbufs): buffers of zeros, textures of the declared type and element kind, default samplers,
 * argument buffers encoded with such members, threadgroup memory for every [[threadgroup(n)]].
 *
 * One line on stdout, the last one is the verdict:
 *     refused NAME: why        rwa_*_create said no (a sentence: not a failure of this check)
 *     made NAME                the pipeline exists (printed, flushed, before the run)
 *     ran NAME                 ... and the dispatch / draw finished (rwa_finish)
 *     notrun NAME: why         ... and the run was refused by name (an input this driver could not make)
 * A crash -- NIR validation, an assertion, nir_to_tgsi, softpipe itself -- is a process that dies; the sweep
 * (softpipesweep.sh) names it, and whether "made" came first says whether it died making or running.
 *
 *     softpipesweep [-m] [-c FORMATS] fragment|kernel FILE.bc ENTRY
 *     softpipesweep [-m] vertex FILE.bc ENTRY FRAGMENT.bc FRAGMENT_ENTRY
 *   -m          make only (upstream's sweep)
 *   -c 80,80,55 colour attachment MTLPixelFormats (default 80, BGRA8Unorm)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include "air_metal.h"

enum { BGRA8 = 80, RGBA8 = 70, RGBA16F = 115, RGBA32F = 125, RGBA16U = 113, RGBA16S = 114, RGBA32U = 123,
       RGBA32S = 124, D32F = 252 };
enum { TT_1D = 0, TT_1DA = 1, TT_2D = 2, TT_2DA = 3, TT_2DMS = 4, TT_CUBE = 5, TT_CUBEA = 6, TT_3D = 7,
       TT_2DMSA = 8, TT_BUF = 9 };
enum { U_READ = 1, U_WRITE = 2, U_RT = 4 };
enum { VF_FLOAT4 = 31, VF_INT4 = 35, VF_UINT4 = 39 };
#define SIDE 8              /* attachments and textures are 8x8 */
#define BUF_BYTES (1 << 20) /* every buffer argument, zeros (QuartzCore's compute_apl declares 131072) */
#define TG_BYTES 4096       /* every [[threadgroup(n)]] */
#define MAXA 128
#define STREAM 30           /* the vertex stream's buffer index, as upstream's sweep */

static char why[1024];
static const char *entry_name;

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

static void verdict(const char *what, const char *reason)
{
	if (reason)
		printf("%s %s: %s\n", what, entry_name, reason);
	else
		printf("%s %s\n", what, entry_name);
	fflush(stdout);
}

static struct rwa_buffer *zeros(struct rwa_device *d, size_t n)
{
	struct rwa_buffer *b = rwa_buffer_create(d, n, why, sizeof(why));
	if (b)
		memset(rwa_buffer_map(b), 0, rwa_buffer_size(b));
	return b;
}

/* A texture for one declared slot: the declared type, a format of the declared element kind. */
static struct rwa_texture *texture_for(struct rwa_device *d, unsigned type, unsigned type_known,
				       unsigned element, unsigned bits, unsigned depth, unsigned usage)
{
	struct rwa_texture_shape s = { .type = type_known ? type : TT_2D, .width = SIDE, .height = SIDE,
				       .depth = 1, .array_length = 1, .mip_levels = 1, .sample_count = 1,
				       .usage = usage | U_READ };
	if (depth)
		s.pixel_format = D32F;
	else if (element == RWA_ELEMENT_INT)
		s.pixel_format = bits == 16 ? RGBA16S : RGBA32S;
	else if (element == RWA_ELEMENT_UINT)
		s.pixel_format = bits == 16 ? RGBA16U : RGBA32U;
	else
		s.pixel_format = bits == 16 ? RGBA16F : RGBA8;
	switch (s.type) {
	case TT_1D: s.height = 1; break;
	case TT_1DA: s.height = 1; s.array_length = 2; break;
	case TT_2DA: case TT_CUBEA: s.array_length = 2; break;
	case TT_3D: s.depth = 4; break;
	case TT_2DMS: case TT_2DMSA:
		s.sample_count = 4; s.usage |= U_RT; s.usage &= ~U_WRITE;
		if (s.type == TT_2DMSA)
			s.array_length = 2;
		break;
	case TT_BUF: s.width = 256; s.height = 1; break;
	}
	return rwa_texture_create(d, &s, why, sizeof(why));
}

/* What one stage is bound with. */
struct stage {
	struct rwa_buffer *buf[64];
	struct rwa_buffer_bind table[64];
	unsigned nbuf;
	struct rwa_texture *tex[32];
	unsigned ntex;
	struct rwa_sampler *samp[16];
	unsigned nsamp;
};

static struct rwa_sampler *default_sampler(struct rwa_device *d)
{
	const struct rwa_sampler_state st = { .max_anisotropy = 1, .normalized_coordinates = 1,
					      .lod_min = 0.0f, .lod_max = 65504.0f };
	return rwa_sampler_create(d, &st, why, sizeof(why));
}

/* The arguments of one stage, as the library reflects them, made into resources. -1 and `why` when one
 * cannot be made. Textures are taken from rwa_module_textures where it answers (it carries the usage). */
static int bind_stage(struct rwa_device *d, const void *bc, size_t n, const char *entry,
		      const struct rwa_argument *a, unsigned na, unsigned argbuf_mask, struct stage *s)
{
	struct rwa_texture_decl decl[32];
	unsigned ndecl = 0;
	if (rwa_module_textures(d, bc, n, entry, decl, 32, &ndecl, why, sizeof(why)) != 0)
		ndecl = 0;
	for (unsigned i = 0; i < na; i++) {
		unsigned len = a[i].array_length ? a[i].array_length : 1;
		for (unsigned k = 0; k < len; k++) {
			unsigned at = a[i].index + k;
			switch (a[i].kind) {
			case RWA_ARGUMENT_BUFFER:
				if (at >= 64) { snprintf(why, sizeof(why), "buffer index %u", at); return -1; }
				if (argbuf_mask & (1u << at))
					break;   /* below */
				if (!s->buf[at] && !(s->buf[at] = zeros(d, BUF_BYTES)))
					return -1;
				s->table[at].buffer = s->buf[at];
				if (at + 1 > s->nbuf) s->nbuf = at + 1;
				break;
			case RWA_ARGUMENT_TEXTURE: {
				if (at >= 32) { snprintf(why, sizeof(why), "texture index %u", at); return -1; }
				unsigned usage = a[i].access ? U_WRITE : 0, type = a[i].texture_type,
					 known = a[i].type_known, el = a[i].element, bits = a[i].element_bits;
				for (unsigned j = 0; j < ndecl; j++)
					if (decl[j].index == at) {
						usage = decl[j].usage; type = decl[j].type; known = decl[j].type_known;
						el = decl[j].element; bits = decl[j].element_bits;
					}
				if (!s->tex[at] && !(s->tex[at] = texture_for(d, type, known, el, bits, a[i].is_depth, usage)))
					return -1;
				if (at + 1 > s->ntex) s->ntex = at + 1;
				break;
			}
			case RWA_ARGUMENT_SAMPLER:
				if (at >= 16) { snprintf(why, sizeof(why), "sampler index %u", at); return -1; }
				if (!s->samp[at] && !(s->samp[at] = default_sampler(d)))
					return -1;
				if (at + 1 > s->nsamp) s->nsamp = at + 1;
				break;
			default:
				break;
			}
		}
	}
	/* the textures rwa_module_textures declares and the arguments did not list */
	for (unsigned j = 0; j < ndecl; j++) {
		unsigned at = decl[j].index;
		if (at < 32 && !s->tex[at]) {
			int dep = strstr(decl[j].metal_type, "depth") != NULL;
			if (!(s->tex[at] = texture_for(d, decl[j].type, decl[j].type_known, decl[j].element,
						       decl[j].element_bits, dep, decl[j].usage)))
				return -1;
			if (at + 1 > s->ntex) s->ntex = at + 1;
		}
	}
	/* argument buffers: each set encoded with a buffer of zeros, a 2D texture or a default sampler per member */
	if (argbuf_mask) {
		static struct rwa_argbuf_layout sets[16];
		unsigned nsets = 0;
		if (rwa_module_argbufs(d, bc, n, entry, sets, 16, &nsets, why, sizeof(why)) != 0)
			return -1;
		for (unsigned i = 0; i < nsets; i++) {
			unsigned at = sets[i].metal_index;
			if (at >= 64) { snprintf(why, sizeof(why), "argument buffer index %u", at); return -1; }
			struct rwa_buffer *set = zeros(d, sets[i].encoded_length > 64 ? sets[i].encoded_length : 64);
			if (!set)
				return -1;
			for (unsigned m = 0; m < sets[i].member_count; m++) {
				const struct rwa_argbuf_member *mb = &sets[i].members[m];
				int rc = 0;
				if (mb->kind == RWA_ARGBUF_BUFFER) {
					struct rwa_buffer *b = zeros(d, BUF_BYTES);
					rc = b ? rwa_argbuf_encode_buffer(set, 0, mb->id, b, 0, why, sizeof(why)) : -1;
				} else if (mb->kind == RWA_ARGBUF_TEXTURE) {
					struct rwa_texture *t = texture_for(d, TT_2D, 1, RWA_ELEMENT_FLOAT, 32, 0,
									    mb->write ? U_WRITE : 0);
					rc = t ? rwa_argbuf_encode_texture(set, 0, mb->id, t, why, sizeof(why)) : -1;
				} else {
					struct rwa_sampler *sp = default_sampler(d);
					rc = sp ? rwa_argbuf_encode_sampler(set, 0, mb->id, sp, why, sizeof(why)) : -1;
				}
				if (rc)
					return -1;
			}
			s->buf[at] = set;
			s->table[at].buffer = set;
			if (at + 1 > s->nbuf) s->nbuf = at + 1;
		}
	}
	return 0;
}

static int run_kernel(struct rwa_device *d, const void *bc, size_t n, const char *entry, int make_only)
{
	struct rwa_compute_info info;
	memset(&info, 0, sizeof(info));
	struct rwa_compute *c = rwa_compute_create(d, bc, n, entry, &info, why, sizeof(why));
	if (!c) { verdict("refused", why); return 0; }
	verdict("made", NULL);
	if (make_only) return 0;

	static struct rwa_argument a[MAXA];
	unsigned na = 0;
	if (rwa_compute_arguments(c, a, MAXA, &na, why, sizeof(why)) != 0) { verdict("notrun", why); return 0; }
	static struct stage s;
	if (bind_stage(d, bc, n, entry, a, na, info.argbuf_mask, &s) != 0) { verdict("notrun", why); return 0; }
	/* the samplers and buffers the counts say, where the reflection listed none (constexpr samplers are
	 * the library's own) */
	for (unsigned i = 0; i < na; i++)
		if (a[i].kind == RWA_ARGUMENT_THREADGROUP &&
		    rwa_compute_set_threadgroup_bytes_at(c, a[i].index, TG_BYTES, why, sizeof(why)) != 0) {
			verdict("notrun", why); return 0;
		}
	unsigned gs[3] = { 4, 4, 1 }, groups[3] = { 2, 2, 1 };
	if (info.max_threads_per_group && info.max_threads_per_group < 16) {
		gs[0] = info.max_threads_per_group; gs[1] = 1;
	}
	struct rwa_bindings b = { .buffers = s.buf, .buffer_count = s.nbuf, .textures = s.tex,
				  .texture_count = s.ntex, .samplers = s.samp, .sampler_count = s.nsamp };
	if (rwa_dispatch_buffers(c, &b, s.table, s.nbuf, groups, gs, why, sizeof(why)) != 0 ||
	    rwa_finish(d, why, sizeof(why)) != 0) {
		verdict("notrun", why); return 0;
	}
	verdict("ran", NULL);
	return 0;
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

static int run_render(struct rwa_device *d, const void *vbc, size_t vn, const char *ventry,
		      const void *fbc, size_t fn, const char *fentry, const unsigned *formats, unsigned nformats,
		      int make_only)
{
	struct rwa_render_shape shape;
	memset(&shape, 0, sizeof(shape));
	shape.color_count = nformats;
	shape.sample_count = 1;
	for (unsigned i = 0; i < nformats; i++)
		shape.color_format[i] = formats[i];
	if (vbc) {
		for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
			shape.vertex_attribute[i].format = VF_FLOAT4;
			shape.vertex_attribute[i].offset = 16 * i;
			shape.vertex_attribute[i].buffer_index = STREAM;
		}
		shape.vertex_layout[STREAM].stride = 512;
		shape.vertex_layout[STREAM].step_function = 1;   /* per vertex */
	}
	struct rwa_render_info info;
	struct rwa_render *r = NULL;
	for (int tries = 0; tries < 40 && !r; tries++) {
		memset(&info, 0, sizeof(info));
		why[0] = 0;
		r = rwa_render_create(d, vbc, vn, ventry, fbc, fn, fentry, &shape, &info, why, sizeof(why));
		if (r)
			break;
		if (vbc && fix_attribute(&shape))
			continue;
		if (!shape.depth_format && strstr(why, "stores to [[depth]]")) {
			shape.depth_format = D32F;
			continue;
		}
		break;
	}
	if (!r) { verdict("refused", why); return 0; }
	verdict("made", NULL);
	if (make_only) return 0;

	static struct rwa_argument va[MAXA], fa[MAXA];
	unsigned nva = 0, nfa = 0;
	static struct stage vs, fs;
	if (vbc && (rwa_render_arguments(r, 0, va, MAXA, &nva, why, sizeof(why)) != 0 ||
		    bind_stage(d, vbc, vn, ventry, va, nva, info.vertex_argbuf_mask, &vs) != 0)) {
		verdict("notrun", why); return 0;
	}
	if (rwa_render_arguments(r, 1, fa, MAXA, &nfa, why, sizeof(why)) != 0 ||
	    bind_stage(d, fbc, fn, fentry, fa, nfa, info.fragment_argbuf_mask, &fs) != 0) {
		verdict("notrun", why); return 0;
	}
	/* the vertex streams the pipeline fetches from */
	static struct rwa_vertex_stream streams[RWA_MAX_VERTEX_BUFFERS];
	for (unsigned i = 0; i < info.vertex_streams && i < RWA_MAX_VERTEX_BUFFERS; i++)
		if (info.vertex_stream_mask & (1u << i)) {
			streams[i].buffer = zeros(d, 4096);
			if (!streams[i].buffer) { verdict("notrun", why); return 0; }
		}
	struct rwa_texture *color[8] = { 0 };
	for (unsigned i = 0; i < nformats; i++) {
		const struct rwa_texture_shape ts = { .pixel_format = formats[i], .type = TT_2D, .width = SIDE,
						      .height = SIDE, .depth = 1, .array_length = 1, .mip_levels = 1,
						      .sample_count = 1, .usage = U_READ | U_RT };
		if (!(color[i] = rwa_texture_create(d, &ts, why, sizeof(why)))) { verdict("notrun", why); return 0; }
	}
	struct rwa_texture *depth = NULL;
	if (shape.depth_format) {
		const struct rwa_texture_shape ts = { .pixel_format = shape.depth_format, .type = TT_2D, .width = SIDE,
						      .height = SIDE, .depth = 1, .array_length = 1, .mip_levels = 1,
						      .sample_count = 1, .usage = U_RT };
		if (!(depth = rwa_texture_create(d, &ts, why, sizeof(why)))) { verdict("notrun", why); return 0; }
	}
	static const float clear[4] = { 0, 0, 0, 0 }, one = 1.0f;
	struct rwa_draw draw;
	memset(&draw, 0, sizeof(draw));
	draw.color = color;
	draw.color_count = nformats;
	draw.clear_color = clear;
	draw.depth = depth;
	draw.clear_depth = depth ? &one : NULL;
	draw.vertex = (struct rwa_bindings){ .buffers = vs.buf, .buffer_count = vs.nbuf };
	draw.fragment = (struct rwa_bindings){ .buffers = fs.buf, .buffer_count = fs.nbuf, .textures = fs.tex,
					       .texture_count = fs.ntex, .samplers = fs.samp, .sampler_count = fs.nsamp };
	draw.primitive = info.generated_vertex_stage ? 4 : 3;     /* strip over the quad / one triangle */
	draw.vertex_count = info.generated_vertex_stage ? 4 : 3;
	draw.vertex_streams = streams;
	draw.vertex_stream_count = info.vertex_streams;
	draw.vertex_buffer_table = vs.table;
	draw.vertex_buffer_table_count = vs.nbuf;
	draw.fragment_buffer_table = fs.table;
	draw.fragment_buffer_table_count = fs.nbuf;
	if (rwa_render_draw(r, &draw, why, sizeof(why)) != 0 || rwa_finish(d, why, sizeof(why)) != 0) {
		verdict("notrun", why); return 0;
	}
	verdict("ran", NULL);
	return 0;
}

int main(int argc, char **argv)
{
	int make_only = 0, opt;
	unsigned formats[8] = { BGRA8 }, nformats = 1;
	while ((opt = getopt(argc, argv, "mc:")) != -1) {
		if (opt == 'm')
			make_only = 1;
		else if (opt == 'c') {
			nformats = 0;
			for (char *p = optarg; *p && nformats < 8;) {
				formats[nformats++] = (unsigned)strtoul(p, &p, 0);
				if (*p == ',') p++;
				else break;
			}
		} else
			return 2;
	}
	argc -= optind; argv += optind;
	if (argc < 3 || (!strcmp(argv[0], "vertex") && argc < 5)) {
		fprintf(stderr, "usage: softpipesweep [-m] [-c FORMATS] fragment|kernel FILE.bc ENTRY\n"
				"       softpipesweep [-m] vertex FILE.bc ENTRY FRAGMENT.bc FRAGMENT_ENTRY\n");
		return 2;
	}
	setenv("RWA_SOFTWARE", "1", 0);
	size_t n, fn = 0;
	void *bc = load(argv[1], &n);
	entry_name = argv[2];
	struct rwa_device *d = rwa_device_open(why, sizeof(why));
	if (!d) { printf("device: %s\n", why); return 2; }
	if (!strcmp(argv[0], "kernel"))
		return run_kernel(d, bc, n, argv[2], make_only);
	if (!strcmp(argv[0], "vertex")) {
		void *fb = load(argv[3], &fn);
		return run_render(d, bc, n, argv[2], fb, fn, argv[4], formats, nformats, make_only);
	}
	return run_render(d, NULL, 0, NULL, bc, n, argv[2], formats, nformats, make_only);
}
