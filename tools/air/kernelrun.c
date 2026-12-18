/*
 * kernelrun (the K40's, 12-09, W9 A1a): one kernel dispatched through libhakios.air on softpipe with the
 * inputs given in files, and what it left in its buffers and textures written back beside them -- the GPU
 * half of tools/air/kernelref.py, whose other half is the same kernel compiled by LLVM for this PC.
 *
 *     kernelrun FILE.bc ENTRY GX,GY,GZ TX,TY,TZ RESOURCE...
 *       b:INDEX:PATH                  a buffer [[buffer(INDEX)]] holding PATH's bytes; back into PATH.sp
 *       t:INDEX:FORMAT:W:H:USAGE:PATH a 2D texture of MTLPixelFormat FORMAT (MTLTextureUsage USAGE) holding
 *                                     PATH's texels, tightly packed; back into PATH.sp
 *       g:INDEX:BYTES                 [[threadgroup(INDEX)]] of BYTES
 *       s:INDEX                       a sampler (nearest, clamp to edge, normalised)
 *       z:INDEX:VIEW:W:H:SLICE:S0[,S1...]  (12-18) a Depth32Float_Stencil8 2D array of W x H, one slice per S, slice i
 *                                     cleared to depth 0.25 and stencil Si (rwa_render_clear through a view of that
 *                                     slice; both read back with rwa_depth_read, or "failed"), bound as a 2D view of
 *                                     slice SLICE in MTLPixelFormat VIEW (261: X32_Stencil8, its stencil aspect)
 * Prints "ok", or "refused: why" (rwa_compute_create) / "failed: why" (anything after), and exits 0 for all
 * three; a crash is a process that dies.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "air_metal.h"

static char why[1024];

static void *load(const char *path, size_t *n)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); exit(2); }
	fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
	void *b = malloc(*n ? *n : 1);
	if (*n && fread(b, 1, *n, f) != *n) exit(2);
	fclose(f);
	return b;
}

static void save(const char *path, const void *b, size_t n)
{
	char p[4096];
	snprintf(p, sizeof(p), "%s.sp", path);
	FILE *f = fopen(p, "wb");
	if (!f || fwrite(b, 1, n, f) != n) { perror(p); exit(2); }
	fclose(f);
}

static unsigned texel_bytes(unsigned fmt)
{
	switch (fmt) {
	case 10: case 13: return 1;                 /* R8Unorm, R8Uint */
	case 53: case 54: case 55: return 4;        /* R32Uint, R32Sint, R32Float */
	case 70: case 71: case 73: case 74: case 80: return 4;   /* RGBA8 Unorm/sRGB/Uint/Sint, BGRA8 */
	case 113: case 114: case 115: return 8;     /* RGBA16 Uint/Sint/Float */
	case 123: case 124: case 125: return 16;    /* RGBA32 Uint/Sint/Float */
	}
	return 0;
}

#define MAXR 32
int main(int argc, char **argv)
{
	if (argc < 5) {
		fprintf(stderr, "usage: kernelrun FILE.bc ENTRY GX,GY,GZ TX,TY,TZ RESOURCE...\n");
		return 2;
	}
	setenv("RWA_SOFTWARE", "1", 0);
	size_t n;
	void *bc = load(argv[1], &n);
	unsigned groups[3], gs[3];
	if (sscanf(argv[3], "%u,%u,%u", &groups[0], &groups[1], &groups[2]) != 3 ||
	    sscanf(argv[4], "%u,%u,%u", &gs[0], &gs[1], &gs[2]) != 3)
		return 2;
	struct rwa_device *d = rwa_device_open(why, sizeof(why));
	if (!d) { printf("failed: device: %s\n", why); return 0; }
	struct rwa_compute_info info;
	memset(&info, 0, sizeof(info));
	struct rwa_compute *c = rwa_compute_create(d, bc, n, argv[2], &info, why, sizeof(why));
	if (!c) { printf("refused: %s\n", why); return 0; }

	struct rwa_buffer *buf[MAXR] = { 0 };
	struct rwa_texture *tex[MAXR] = { 0 };
	struct rwa_sampler *samp[MAXR] = { 0 };
	struct rwa_buffer_bind table[MAXR];
	memset(table, 0, sizeof(table));
	const char *bpath[MAXR] = { 0 }, *tpath[MAXR] = { 0 };
	unsigned tw[MAXR], th[MAXR], tbytes[MAXR], nbuf = 0, ntex = 0, nsamp = 0;
	size_t blen[MAXR] = { 0 };
	for (int i = 5; i < argc; i++) {
		char kind = argv[i][0];
		unsigned idx = 0;
		if (kind == 'b') {
			char path[4096];
			if (sscanf(argv[i], "b:%u:%4095s", &idx, path) != 2 || idx >= MAXR) return 2;
			size_t len;
			void *bytes = load(path, &len);
			if (!(buf[idx] = rwa_buffer_create(d, len, why, sizeof(why)))) { printf("failed: %s\n", why); return 0; }
			memcpy(rwa_buffer_map(buf[idx]), bytes, len);
			free(bytes);
			blen[idx] = len;
			bpath[idx] = strdup(path);
			table[idx].buffer = buf[idx];
			if (idx + 1 > nbuf) nbuf = idx + 1;
		} else if (kind == 't') {
			unsigned fmt, w, h, usage;
			char path[4096];
			if (sscanf(argv[i], "t:%u:%u:%u:%u:%u:%4095s", &idx, &fmt, &w, &h, &usage, path) != 6 || idx >= MAXR)
				return 2;
			const struct rwa_texture_shape s = { .pixel_format = fmt, .type = 2, .width = w, .height = h,
							     .depth = 1, .array_length = 1, .mip_levels = 1,
							     .sample_count = 1, .usage = usage | 1 };
			if (!(tex[idx] = rwa_texture_create(d, &s, why, sizeof(why)))) { printf("failed: %s\n", why); return 0; }
			size_t len;
			void *bytes = load(path, &len);
			tbytes[idx] = texel_bytes(fmt);
			if (!tbytes[idx] || len != (size_t)w * h * tbytes[idx]) {
				printf("failed: texture %u: %zu bytes for %ux%u of format %u\n", idx, len, w, h, fmt);
				return 0;
			}
			const unsigned origin[3] = { 0, 0, 0 }, size[3] = { w, h, 1 };
			if (rwa_texture_write(tex[idx], 0, 0, origin, size, bytes, 0, why, sizeof(why)) != 0) {
				printf("failed: %s\n", why); return 0;
			}
			free(bytes);
			tpath[idx] = strdup(path); tw[idx] = w; th[idx] = h;
			if (idx + 1 > ntex) ntex = idx + 1;
		} else if (kind == 'g') {
			unsigned bytes;
			if (sscanf(argv[i], "g:%u:%u", &idx, &bytes) != 2) return 2;
			if (rwa_compute_set_threadgroup_bytes_at(c, idx, bytes, why, sizeof(why)) != 0) {
				printf("failed: %s\n", why); return 0;
			}
		} else if (kind == 'z') {
			unsigned vf, w, h, slice, st[16], ns = 0;
			char list[256];
			if (sscanf(argv[i], "z:%u:%u:%u:%u:%u:%255s", &idx, &vf, &w, &h, &slice, list) != 6 || idx >= MAXR ||
			    !w || !h || w > 4096 || h > 4096)
				return 2;
			for (char *s = strtok(list, ","); s != NULL && ns < 16; s = strtok(NULL, ","))
				st[ns++] = (unsigned)strtoul(s, NULL, 0) & 0xff;
			if (ns == 0 || slice >= ns)
				return 2;
			const struct rwa_texture_shape zs = { .pixel_format = 260, .type = 3, .width = w, .height = h,
							      .depth = 1, .array_length = ns, .mip_levels = 1,
							      .sample_count = 1, .usage = 1 | 4 };
			struct rwa_texture *z = rwa_texture_create(d, &zs, why, sizeof(why));
			if (!z) { printf("failed: the Depth32Float_Stencil8 texture: %s\n", why); return 0; }
			float *dv = calloc((size_t)w * h, sizeof(float));
			uint8_t *sv = calloc((size_t)w * h, 1);
			const unsigned origin[3] = { 0, 0, 0 }, size[3] = { w, h, 1 };
			const float depth = 0.25f;
			for (unsigned s = 0; s < ns; s++) {
				const struct rwa_texture_shape one = { .pixel_format = 260, .type = 2 };
				struct rwa_texture *v = rwa_texture_subview(z, &one, 0, 1, s, 1, why, sizeof(why));
				if (!v || rwa_render_clear(d, NULL, 0, NULL, v, &depth, &st[s], why, sizeof(why)) != 0) {
					printf("failed: clearing slice %u: %s\n", s, why); return 0;
				}
				rwa_texture_destroy(v);
				if (rwa_depth_read(z, 0, s, origin, size, dv, sv, why, sizeof(why)) != 0) {
					printf("failed: reading slice %u back: %s\n", s, why); return 0;
				}
				for (unsigned k = 0; k < w * h; k++)
					if (dv[k] != depth || sv[k] != st[s]) {
						printf("failed: slice %u texel %u holds depth %g, stencil %u after its clear to %g, %u\n",
						       s, k, dv[k], sv[k], depth, st[s]);
						return 0;
					}
			}
			free(dv);
			free(sv);
			const struct rwa_texture_shape view = { .pixel_format = vf, .type = 2 };
			if (!(tex[idx] = rwa_texture_subview(z, &view, 0, 1, slice, 1, why, sizeof(why)))) {
				printf("failed: the view of slice %u as MTLPixelFormat %u: %s\n", slice, vf, why); return 0;
			}
			rwa_texture_destroy(z);   /* (the view keeps the resource: either order, air_metal.h) */
			if (idx + 1 > ntex) ntex = idx + 1;
		} else if (kind == 's') {
			if (sscanf(argv[i], "s:%u", &idx) != 1 || idx >= MAXR) return 2;
			const struct rwa_sampler_state st = { .max_anisotropy = 1, .normalized_coordinates = 1,
							      .lod_min = 0.0f, .lod_max = 65504.0f };
			if (!(samp[idx] = rwa_sampler_create(d, &st, why, sizeof(why)))) { printf("failed: %s\n", why); return 0; }
			if (idx + 1 > nsamp) nsamp = idx + 1;
		} else
			return 2;
	}
	struct rwa_bindings b = { .buffers = buf, .buffer_count = nbuf, .textures = tex, .texture_count = ntex,
				  .samplers = samp, .sampler_count = nsamp };
	if (rwa_dispatch_buffers(c, &b, table, nbuf, groups, gs, why, sizeof(why)) != 0 ||
	    rwa_finish(d, why, sizeof(why)) != 0) {
		printf("failed: %s\n", why); return 0;
	}
	for (unsigned i = 0; i < nbuf; i++)
		if (bpath[i])
			save(bpath[i], rwa_buffer_map(buf[i]), blen[i]);
	for (unsigned i = 0; i < ntex; i++)
		if (tpath[i]) {
			size_t len = (size_t)tw[i] * th[i] * tbytes[i];
			void *out = calloc(1, len);
			const unsigned origin[3] = { 0, 0, 0 }, size[3] = { tw[i], th[i], 1 };
			if (rwa_texture_read(tex[i], 0, 0, origin, size, out, 0, why, sizeof(why)) != 0) {
				printf("failed: reading texture %u back: %s\n", i, why); return 0;
			}
			save(tpath[i], out, len);
			free(out);
		}
	printf("ok\n");
	return 0;
}
