/*
 * Made-up inputs for the DSP's byte comparison, the same on the Hexagon (qemu) and the computer: RAW10 frames from a
 * fixed generator (gradients, hard edges, noise, values under the black level and clipped ones), a gamma table, and
 * the cases both sides render. Integer only, no division by variables, no C library (the Hexagon build has none).
 */
#ifndef HKDSP_SYNTH_H
#define HKDSP_SYNTH_H

#include <stdint.h>

static inline uint32_t
synth_rand(uint32_t *s)
{
	uint32_t x = *s;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	return *s = x;
}

static inline void
synth_put(uint8_t *line, uint32_t x, uint32_t v)
{
	uint8_t *g = line + (x >> 2) * 5;
	uint32_t k = x & 3;

	g[k] = (uint8_t)(v >> 2);
	g[4] = (uint8_t)((g[4] & ~(3u << (2 * k))) | (v & 3) << (2 * k));
}

/* a frame: every byte written (the line's padding too) */
static inline void
synth_frame(uint8_t *raw, uint32_t width, uint32_t height, uint32_t stride, uint32_t seed)
{
	uint32_t s = seed | 1;

	for (uint32_t y = 0; y < height; y++) {
		uint8_t *line = raw + y * stride;

		for (uint32_t i = 0; i < stride; i++) {
			line[i] = (uint8_t)synth_rand(&s);
		}
		for (uint32_t x = 0; x < width; x++) {
			uint32_t site = (y & 1) * 2 + (x & 1), r = synth_rand(&s);
			int v = 40 + (int)((x * 3 + y * 2 + site * 97) & 511) + ((x >> 6 ^ y >> 6) & 1) * 330 + (int)(r & 63) - 32;

			if ((r >> 8 & 255) == 7) {
				v = 1023;               /* clipped */
			} else if ((r >> 8 & 255) == 9) {
				v = (int)(r >> 16 & 63);        /* under the black level */
			}
			synth_put(line, x, (uint32_t)(v < 0 ? 0 : v > 1023 ? 1023 : v));
		}
	}
}

/* a monotone 8-bit curve over 4096 steps (not sRGB's: any table goes; integer square root of i * 16) */
static inline void
synth_gamma(uint8_t *g)
{
	for (uint32_t i = 0; i < 4096; i++) {
		uint32_t v = i * 16, r = 0;

		for (uint32_t b = 1u << 15; b != 0; b >>= 1) {
			if ((r + b) * (r + b) <= v) {
				r += b;
			}
		}
		g[i] = (uint8_t)(r > 255 ? 255 : r);
	}
}

/* the cases: a frame, its Bayer order, the picture (its first cell and size: camera_isp.c's crop of it) */
struct synth_case {
	char            name;
	uint32_t        frame;          /* 0: 4000x3000 (the wide camera's), 1: 1000x752 */
	uint32_t        bayer, video;
	uint32_t        x0, y0, w, h;
	uint32_t        gain_q8[3];     /* m * 256 */
	uint32_t        float_gains;    /* the computer side takes wb = 1.8, 1, 1.55 as floats (not 1/1024 steps) */
};

static const uint32_t synth_frames[2][3] = { { 4000, 3000, 5000 }, { 1000, 752, 1264 } };     /* width, height, stride */

/*
 * A: the whole frame, 2000x1500 cells (15 x 128 + 80); B: the full width, a centred strip (y0 38); C: the full height,
 * x0 60 (the vector unpack's first pixel 120); D: x0 61 (pixel 122, not a multiple of 4: the plain unpack); E: A with
 * float gains on the computer's side (the DSP's are their nearest 1/256 steps: not exact, within 2 codes expected).
 */
static const struct synth_case synth_cases[] = {
	{ 'A', 0, 0, 0, 0, 0, 2000, 1500, { 1843, 1024, 1567 }, 0 },
	{ 'B', 1, 3, 1, 0, 38, 500, 300, { 2291, 1100, 1201 }, 0 },
	{ 'C', 1, 1, 0, 60, 0, 380, 376, { 1536, 1024, 2560 }, 0 },
	{ 'D', 1, 2, 1, 61, 0, 378, 376, { 4095, 2047, 3001 }, 0 },
	{ 'E', 0, 0, 0, 0, 0, 2000, 1500, { 1843, 1024, 1587 }, 1 },
};
#define SYNTH_CASES (sizeof(synth_cases) / sizeof(synth_cases[0]))
#define SYNTH_SEED(frame) (0x9e3779b9u + (frame) * 0x85ebca6bu)

/* the unpack's lines of frame 0: the first 64 and the last 8 (the frame's end: the vector road's tail) */
static const uint32_t synth_unpack_lines[2][2] = { { 0, 64 }, { 2992, 3000 } };

/* the stream both sides write: sections {"HKSEC", name[16], u32 length, bytes} */
struct synth_section {
	char            magic[8];
	char            name[20];
	uint32_t        length;
};

#endif
