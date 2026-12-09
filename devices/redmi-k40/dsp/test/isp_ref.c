/*
 * The computer's side of the DSP's byte comparison: camera_isp.c itself (the phone's CPU ISP,
 * devices/redmi-k40/overlays/userland/src/camera_isp.c -- included whole, for its static unpack_line()), on synth.h's
 * frames: the unpacked lines, and isp_render_nv12() of each case with the picture's size chosen so that its crop is
 * the case's cells one to one (camera_isp.c's own preview road, preview_row(): plain C on x86, NEON on arm64).
 * The white balance is camera_isp.c's float: gain_q8 / 1024 (the pipe multiplies by 4, LUT_WHITE / WHITE), or the
 * floats 1.8, 1, 1.55 for case E. Writes the sections to stdout, as isp_hvx_test does.
 * Build: cc -O2 -I<overlay src> -I<userland src> isp_ref.c -lm
 */
#include <stdio.h>
#include "camera_isp.c"
#include "synth.h"

static void
section(const char *name, const void *data, uint32_t length)
{
	struct synth_section h = { { 'H', 'K', 'S', 'E', 'C', 0, 0, 0 }, { 0 }, length };

	strncpy(h.name, name, sizeof(h.name) - 1);
	fwrite(&h, sizeof(h), 1, stdout);
	fwrite(data, 1, length, stdout);
}

int
main(void)
{
	static uint8_t frame[2][5000 * 3000 + 256];
	static uint8_t gamma[4096], y[2000 * 1500], uv[2000 * 750];
	static uint16_t lines[72 * 4000];
	static int line[4000];
	uint16_t *o = lines;

	synth_frame(frame[0], 4000, 3000, 5000, SYNTH_SEED(0));
	synth_frame(frame[1], 1000, 752, 1264, SYNTH_SEED(1));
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
	return 0;
}
