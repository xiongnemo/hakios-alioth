/*
 * The computer's side of the DSP's comparison: camera_isp.c itself (the phone's CPU ISP,
 * devices/redmi-k40/overlays/userland/src/camera_isp.c -- included whole, for its static unpack_line()), on synth.h's
 * frames: the unpacked lines, and isp_render_nv12() of each case with the picture's size chosen so that its crop is
 * the case's cells one to one (camera_isp.c's own preview road, preview_row(): plain C on x86, NEON on arm64).
 * The white balance is camera_isp.c's float: gain_q8 / 1024 (the pipe multiplies by 4, LUT_WHITE / WHITE), or the
 * floats 1.8, 1, 1.55 for case E. Writes the sections to stdout, as isp_hvx_test does.
 *
 * (P6.4) PREVIEW2's cases F-M: camera_isp.c's preview road as the camera runs it -- a colour matrix, lens shading,
 * white balance, digital gain, saturation, the tone curve, turned or not, both ranges, Camera.app's 1504x1128 and
 * Nagram's 1920x1080 (and a zoom, a 1:1 crop, a 3:1 one) -- on synth_scene() and synth_frame()'s frames. Each case's
 * picture goes to stdout ("X.y.ref", "X.uv.ref", "X.desc"); its PREVIEW2 parameters, as camera_isp.c's
 * isp_dsp_preview2() makes them, to PARAMS ("X.p2", "X.gamma", "X.f": isp_hvx_test reads them on its stdin).
 * The matrices and grids here are made up (real-looking: a sensor's matrices have rows summing to 1 with -0.1..-0.9
 * off the diagonal; lens shading 3.4-4x in the corners). TUNING (tools/alioth-camtuning.py's file of the phone's own
 * tuning; local only, never in the repository or CI) adds cases R-U with its matrices, grids and reference lights.
 * usage: isp_ref PARAMS [TUNING] > REF
 * Build: cc -O2 -I<dsp> -I<overlay src> -I<userland src> -I<dsp/test> isp_ref.c -lm
 */
#include <stdio.h>
#include "hkdsp_abi.h"
#include "camera_isp.c"
#include "synth.h"

static void
section_to(FILE *to, const char *name, const void *data, uint32_t length)
{
	struct synth_section h = { { 'H', 'K', 'S', 'E', 'C', 0, 0, 0 }, { 0 }, length };

	strncpy(h.name, name, sizeof(h.name) - 1);
	fwrite(&h, sizeof(h), 1, to);
	fwrite(data, 1, length, to);
}

static void
section(const char *name, const void *data, uint32_t length)
{
	section_to(stdout, name, data, length);
}

/* ---- PREVIEW2's cases ---------------------------------------------------------------------------------------- */

static const float ccm_day[9] = { 1.62f, -0.55f, -0.07f, -0.27f, 1.45f, -0.18f, 0.03f, -0.66f, 1.63f };
static const float ccm_lamp[9] = { 1.55f, -0.42f, -0.13f, -0.26f, 1.41f, -0.15f, -0.08f, -0.93f, 2.01f };

struct p2_case {
	char            name;
	uint32_t        frame;          /* 0, 1: synth_frame()'s 4000x3000 and 1000x752; 2: synth_scene()'s 4000x3000 */
	uint32_t        bayer, width, height, video, turned, gather, pad;   /* pad: the output lines' extra bytes */
	float           zoom, wb[3], digital;
	const float     *ccm;           /* NULL: identity */
	int             lsc;            /* 0 none, 1 made up (radial), 2 TUNING's */
	unsigned        tone, sat;
	float           lux, cct;       /* (TUNING's cases: isp_tune()'s, and the white balance at cct's reference light) */
};

static const struct p2_case p2_cases[] = {
	/* Camera.app's preview: 1504x1128 420f, turned */
	{ 'F', 2, 0, 1504, 1128, 0, 1, 1, 32, 1, { 1.9f, 1, 1.6f }, 1, ccm_day, 1, 0, 100, 0, 0 },
	/* Nagram's camera cell: 1920x1080 420v; a lamp's matrix and white balance, digital gain, the look (cam_tone, cam_sat) */
	{ 'G', 2, 0, 1920, 1080, 1, 0, 1, 0, 1, { 1.35f, 1, 2.5f }, 1.6f, ccm_lamp, 1, 60, 125, 0, 0 },
	/* zoomed 1.2x (the crop's first cell odd), 420v, turned */
	{ 'H', 2, 0, 1504, 1128, 1, 1, 1, 0, 1.2f, { 2.0f, 1, 1.45f }, 1, ccm_day, 1, 30, 100, 0, 0 },
	/* the maps alone on the made-up noise frame (every level, clipped and black ones): identity matrix, no shading */
	{ 'I', 0, 1, 1920, 1080, 0, 0, 1, 0, 1, { 1.8f, 1, 1.53f }, 1, NULL, 0, 0, 100, 0, 0 },
	/* 1:1 cells (the strips' cells consecutive: no gather), shading and a matrix */
	{ 'J', 1, 3, 500, 376, 0, 0, 1, 0, 1, { 1.7f, 1, 1.5f }, 1, ccm_day, 1, 0, 100, 0, 0 },
	/* 1:1 turned (consecutive backwards), 420v, saturation down, digital gain */
	{ 'K', 1, 2, 500, 376, 1, 1, 1, 0, 1, { 1.6f, 1, 1.7f }, 2, ccm_lamp, 1, 0, 80, 0, 0 },
	/* 640x480 of 2000x1500 cells (cam_gather=2's road: a strip spans ~400 cells), turned */
	{ 'L', 2, 0, 640, 480, 0, 1, 2, 0, 1, { 1.9f, 1, 1.6f }, 1, ccm_day, 1, 0, 100, 0, 0 },
	/* everything on the noise frame (most of it clipping: the clamps), 420v, turned */
	{ 'M', 0, 0, 1504, 1128, 1, 1, 1, 0, 1, { 1.9f, 1, 1.6f }, 1, ccm_lamp, 1, 0, 140, 0, 0 },
	/* with TUNING only: the phone's own matrices and shading grids (isp_tune()) and reference lights */
	{ 'R', 2, 0, 1504, 1128, 0, 1, 1, 0, 1, { 0 }, 1, NULL, 2, 0, 100, 200, 5000 },
	{ 'S', 2, 0, 1920, 1080, 1, 0, 1, 0, 1, { 0 }, 1.5f, NULL, 2, 60, 130, 400, 2800 },
	{ 'T', 2, 0, 1504, 1128, 1, 1, 1, 0, 1, { 0 }, 1, NULL, 2, 0, 100, 300, 4000 },
	{ 'U', 2, 0, 1920, 1080, 0, 1, 1, 0, 1, { 0 }, 1, NULL, 2, 30, 120, 150, 6500 },
};

/* lens shading 1 + a r^2 + b r^4 per colour about a centre a little off the grid's (corners: R 4.0, G 3.5, B 3.4) */
static void
radial_lsc(struct isp *isp)
{
	static const float a[3] = { 0.62f, 0.55f, 0.50f }, b[3] = { 0.44f, 0.35f, 0.36f };

	for (int c = 0; c < 3; c++) {
		for (int gy = 0; gy < LSC_H; gy++) {
			for (int gx = 0; gx < LSC_W; gx++) {
				float u = (gx - 8.3f) / 8, v = (gy - 5.8f) / 6, r2 = u * u + v * v;

				isp->lsc.gain[c][gy][gx] = 1 + a[c] * r2 + b[c] * r2 * r2;
			}
		}
	}
	isp->lsc.on = true;
}

/* the white balance that makes grey the tuning's reference light at cct (between its two nearest) */
static void
reference_wb(const struct isp_tuning *t, float cct, float wb[3])
{
	uint32_t i = 0;
	float u = 0;

	for (; i + 2 < t->refs && !(cct <= t->ref[i][2] && cct >= t->ref[i + 1][2]); i++) {
	}
	if (t->ref[i][2] != t->ref[i + 1][2]) {
		u = (t->ref[i][2] - cct) / (t->ref[i][2] - t->ref[i + 1][2]);
		u = u < 0 ? 0 : u > 1 ? 1 : u;
	}
	wb[0] = 1 / (t->ref[i][0] + u * (t->ref[i + 1][0] - t->ref[i][0]));
	wb[1] = 1;
	wb[2] = 1 / (t->ref[i][1] + u * (t->ref[i + 1][1] - t->ref[i][1]));
}

static int
p2_case(const struct p2_case *c, uint8_t *const frames[3], const uint8_t *gamma, const char *tuning, FILE *params)
{
	static const uint32_t sizes[3][3] = { { 4000, 3000, 5000 }, { 1000, 752, 1264 }, { 4000, 3000, 5000 } };
	static uint8_t y[2000 * 1500], uv[2000 * 750];
	static uint8_t blob[sizeof(struct hkdsp_isp2) + 2 * (4096 + 8192)];
	struct hakios_camera_frame f = { .width = sizes[c->frame][0], .height = sizes[c->frame][1],
		                         .stride = sizes[c->frame][2], .format = 1, .bayer = c->bayer, .black = 64 };
	struct hkdsp_isp2 *p = (struct hkdsp_isp2 *)blob;
	uint16_t *colmap = (uint16_t *)(blob + sizeof(*p)), *rowmap = colmap + c->width;
	struct isp isp;
	char name[20], desc[160];
	uint32_t frame = c->frame;

	isp_init(&isp);
	isp_set_look(&isp, c->tone, c->sat);
	if (gamma != NULL && c->tone == 0) {
		memcpy(isp.gamma, gamma, sizeof(isp.gamma));   /* (I: synth_gamma's, as A-E) */
	}
	isp.turned = c->turned != 0;
	isp.gather = c->gather;
	isp.zoom = c->zoom;
	isp.digital = c->digital;
	for (int k = 0; k < 3; k++) {
		isp.wb[k] = c->wb[k];
	}
	if (c->ccm != NULL) {
		isp_set_ccm(&isp, c->ccm);
	}
	if (c->lsc == 1) {
		radial_lsc(&isp);
	} else if (c->lsc == 2) {
		if (tuning == NULL) {
			return 0;
		}
		if (!isp_load_tuning(&isp, tuning) || isp.tuning->refs < 2) {
			fprintf(stderr, "isp_ref: %s: not a tuning with reference lights\n", tuning);
			return 1;
		}
		isp_tune(&isp, c->lux, c->cct);
		reference_wb(isp.tuning, c->cct, isp.wb);
	}
	memset(y, 0xa5, sizeof(y));
	memset(uv, 0x5a, sizeof(uv));
	isp_render_nv12(&isp, &f, frames[frame], y, c->width, uv, c->width, c->width, c->height, 0, c->height, c->video != 0);
	if (!isp_dsp_preview2(&isp, &f, c->width, c->height, c->video != 0, p, colmap, rowmap)) {
		fprintf(stderr, "isp_ref: case %c: isp_dsp_preview2 refused it\n", c->name);
		return 1;
	}
	p->y_stride = p->uv_stride = c->width + c->pad;
	snprintf(name, sizeof(name), "%c.y.ref", c->name);
	section(name, y, c->width * c->height);
	snprintf(name, sizeof(name), "%c.uv.ref", c->name);
	section(name, uv, c->width * (c->height / 2));
	snprintf(desc, sizeof(desc), "%ux%u %s%s%s of %ux%u %s; %s, %s; wb %.2f/%.2f, digital %.1f, tone %u, sat %u",
	    c->width, c->height, c->video ? "420v" : "420f", c->turned ? " turned" : "", c->zoom != 1 ? " zoom 1.2" : "",
	    f.width, f.height, c->frame == 2 ? "scene" : "noise", c->ccm != NULL || c->lsc == 2 ? "CCM" : "no CCM",
	    c->lsc == 0 ? "no LSC" : c->lsc == 1 ? "LSC to 4x" : "phone's LSC", isp.wb[0], isp.wb[2], c->digital, c->tone,
	    c->sat);
	snprintf(name, sizeof(name), "%c.desc", c->name);
	section(name, desc, (uint32_t)strlen(desc));
	snprintf(name, sizeof(name), "%c.p2", c->name);
	section_to(params, name, blob, (uint32_t)(sizeof(*p) + 2 * (c->width + c->height)));
	snprintf(name, sizeof(name), "%c.gamma", c->name);
	section_to(params, name, isp.gamma, sizeof(isp.gamma));
	snprintf(name, sizeof(name), "%c.f", c->name);
	section_to(params, name, &frame, sizeof(frame));
	return 0;
}

int
main(int argc, char **argv)
{
	static uint8_t frame[3][5000 * 3000 + 256];
	static uint8_t gamma[4096], y[2000 * 1500], uv[2000 * 750];
	static uint16_t lines[72 * 4000];
	static int line[4000];
	uint16_t *o = lines;
	FILE *params = argc > 1 ? fopen(argv[1], "wb") : NULL;
	const char *tuning = argc > 2 ? argv[2] : NULL;
	int bad = 0;

	if (params == NULL) {
		fprintf(stderr, "usage: isp_ref PARAMS [TUNING] > REF\n");
		return 2;
	}
	synth_frame(frame[0], 4000, 3000, 5000, SYNTH_SEED(0));
	synth_frame(frame[1], 1000, 752, 1264, SYNTH_SEED(1));
	synth_scene(frame[2], SYNTH_SEED(2));
	synth_gamma(gamma);
	{
		uint32_t s = 12345;
		uint8_t a[1000], b[1000], z[1000];

		for (int i = 0; i < 1000; i++) {
			a[i] = (uint8_t)synth_rand(&s), b[i] = (uint8_t)synth_rand(&s);
			z[i] = (uint8_t)(a[i] + b[i] > 255 ? 255 : a[i] + b[i]);
		}
		section("add.ref", z, 1000);
	}
	{
		struct hakios_camera_frame f = { .width = 4000, .height = 3000, .stride = 5000, .format = 1, .black = 64 };

		for (int r = 0; r < 2; r++) {
			for (uint32_t yy = synth_unpack_lines[r][0]; yy < synth_unpack_lines[r][1]; yy++) {
				unpack_line(&f, frame[0], (int)yy, line);
				for (int x = 0; x < 4000; x++) {
					*o++ = (uint16_t)line[x];
				}
			}
		}
		section("unpack.ref", lines, (uint32_t)(o - lines) * 2);
	}
	for (uint32_t i = 0; i < SYNTH_CASES; i++) {
		const struct synth_case *c = &synth_cases[i];
		const uint32_t *fs = synth_frames[c->frame];
		struct hakios_camera_frame f = { .width = fs[0], .height = fs[1], .stride = fs[2], .format = 1,
			                         .bayer = c->bayer, .black = 64 };
		struct isp isp;
		char name[20];

		isp_init(&isp);
		memcpy(isp.gamma, gamma, sizeof(gamma));
		for (int k = 0; k < 3; k++) {
			isp.wb[k] = c->float_gains ? (k == 0 ? 1.8f : k == 1 ? 1.0f : 1.55f) : c->gain_q8[k] / 1024.0f;
		}
		memset(y, 0xa5, sizeof(y));
		memset(uv, 0x5a, sizeof(uv));
		isp_render_nv12(&isp, &f, frame[c->frame], y, c->w, uv, c->w, c->w, c->h, 0, c->h, c->video != 0);
		snprintf(name, sizeof(name), "%c.y.ref", c->name);
		section(name, y, c->w * c->h);
		snprintf(name, sizeof(name), "%c.uv.ref", c->name);
		section(name, uv, c->w * (c->h / 2));
	}
	{
		uint8_t *const frames[3] = { frame[0], frame[1], frame[2] };

		for (uint32_t i = 0; i < sizeof(p2_cases) / sizeof(p2_cases[0]); i++) {
			bad |= p2_case(&p2_cases[i], frames, p2_cases[i].name == 'I' ? gamma : NULL, tuning, params);
		}
	}
	fclose(params);
	return bad;
}
