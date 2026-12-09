/*
 * The DSP side of the byte comparison, as a static Hexagon Linux program for qemu-hexagon (-cpu v66): the ISP kernels
 * of ../isp_hvx.c by the vector road, the plain road and vgather, and the skel's own entry point
 * (hakios_hvx_skel_handle_invoke) called with argument arrays laid out as the DSP's FastRPC lays them -- the method
 * table of ../hkdsp_abi.h tested without a phone. Writes synth.h's sections to stdout (test/compare.py reads them
 * beside isp_ref's); messages on stderr. Exit 0 when everything ran (the comparison is compare.py's).
 */
#include <stddef.h>
#include <stdint.h>
#include "../hkdsp_abi.h"
#include "../isp_hvx.h"
#include "../skel/hkdsp_rt.h"
#include "synth.h"

long hk_write(int fd, const void *p, size_t n);
void hk_say(const char *s);
void hk_say_hex(const char *label, uint32_t v);
void hk_exit(int code) __attribute__((noreturn));
int hakios_hvx_skel_handle_invoke(uint64_t handle, uint32_t sc, hkdsp_remote_arg *a);

/* the DSP process's functions, stood in for: qemu's linux-user has HVX without asking, and VTCM is plain memory */
static uint8_t fake_vtcm[16384] __attribute__((aligned(2048)));

int qurt_hvx_lock(int mode) { return mode == QURT_HVX_MODE_128B ? 0 : -1; }
int qurt_hvx_unlock(void) { return 0; }
int qurt_hvx_get_mode(void) { return QURT_HVX_MODE_128B; }
int qurt_hvx_get_units(void) { return 0x400; }
void *HAP_request_VTCM(unsigned int size, unsigned int single_page) { (void)single_page; return size <= sizeof(fake_vtcm) ? fake_vtcm : 0; }
int HAP_release_VTCM(void *p) { (void)p; return 0; }

#define F0_BYTES (5000u * 3000u)
#define F1_BYTES (1264u * 752u)
static uint8_t frame0[F0_BYTES + 256] __attribute__((aligned(128)));
static uint8_t frame1[F1_BYTES + 256] __attribute__((aligned(128)));
static uint8_t gamma[4096] __attribute__((aligned(128)));
static uint16_t gamma16[4096] __attribute__((aligned(128)));
static uint8_t ybuf[2000 * 1500] __attribute__((aligned(128)));
static uint8_t uvbuf[2000 * 750] __attribute__((aligned(128)));
static uint16_t lines[72 * 4000] __attribute__((aligned(128)));
static struct hkisp_scratch scratch;
static int failures;

static void
section(const char *name, const void *data, uint32_t length)
{
	struct synth_section h = { { 'H', 'K', 'S', 'E', 'C', 0, 0, 0 }, { 0 }, length };

	for (int i = 0; i < 19 && name[i] != 0; i++) {
		h.name[i] = name[i];
	}
	hk_write(1, &h, sizeof(h));
	hk_write(1, data, length);
}

static void
check(int rc, const char *what)
{
	if (rc != 0) {
		hk_say(what);
		hk_say_hex(": rc ", (uint32_t)rc);
		failures++;
	}
}

static void
name3(char *out, char c, const char *plane, const char *variant)
{
	int n = 0;

	out[n++] = c;
	out[n++] = '.';
	for (const char *s = plane; *s != 0; s++) {
		out[n++] = *s;
	}
	out[n++] = '.';
	for (const char *s = variant; *s != 0; s++) {
		out[n++] = *s;
	}
	out[n] = 0;
}

static void
emit(const struct synth_case *c, const char *variant)
{
	char name[20];

	name3(name, c->name, "y", variant);
	section(name, ybuf, c->w * c->h);
	name3(name, c->name, "uv", variant);
	section(name, uvbuf, c->w * (c->h >> 1));
}

static void
params(const struct synth_case *c, struct hkdsp_isp *p, uint32_t flags)
{
	const uint32_t *f = synth_frames[c->frame];

	p->width = f[0], p->height = f[1], p->stride = f[2];
	p->bayer = c->bayer;
	p->black = 64;
	for (int i = 0; i < 3; i++) {
		p->gain_q8[i] = c->gain_q8[i];
	}
	p->x0 = c->x0, p->y0 = c->y0;
	p->out_width = c->w;
	p->first_row = 0, p->end_row = c->h;
	p->y_stride = c->w, p->uv_stride = c->w;
	p->flags = (c->video ? HKDSP_ISP_VIDEO_RANGE : 0) | flags;
}

static void
clear_out(void)
{
	for (uint32_t i = 0; i < sizeof(ybuf); i++) {
		ybuf[i] = 0xa5;
	}
	for (uint32_t i = 0; i < sizeof(uvbuf); i++) {
		uvbuf[i] = 0x5a;
	}
}

static int
skel_preview(const struct hkdsp_isp *p, const uint8_t *raw, uint32_t raw_len, uint32_t y_len, uint32_t uv_len)
{
	hkdsp_remote_arg a[5];

	a[0].buf.pv = (void *)p, a[0].buf.len = sizeof(*p);
	a[1].buf.pv = (void *)raw, a[1].buf.len = raw_len;
	a[2].buf.pv = gamma, a[2].buf.len = sizeof(gamma);
	a[3].buf.pv = ybuf, a[3].buf.len = y_len;
	a[4].buf.pv = uvbuf, a[4].buf.len = uv_len;
	return hakios_hvx_skel_handle_invoke(0x484b0001, HKDSP_SC_PREVIEW_NV12, a);
}

int
main(int argc, char **argv)
{
	(void)argc, (void)argv;
	int rc = hkisp_init();

	hk_say_hex("hkisp_init ", (uint32_t)rc);
	if (rc != 0) {
		hk_exit(2);
	}
	synth_frame(frame0, 4000, 3000, 5000, SYNTH_SEED(0));
	synth_frame(frame1, 1000, 752, 1264, SYNTH_SEED(1));
	synth_gamma(gamma);
	for (int i = 0; i < 4096; i++) {
		gamma16[i] = gamma[i];
	}

	/* the module table's open: in int32 length + URI, out handle */
	{
		static const char uri[] = HKDSP_SKEL_URI;
		int32_t len = sizeof(uri);
		hkdsp_remote_arg a[3];

		a[0].buf.pv = &len, a[0].buf.len = 4;
		a[1].buf.pv = (void *)uri, a[1].buf.len = sizeof(uri);
		a[2].h64 = 0;
		check(hakios_hvx_skel_handle_invoke(0, HKDSP_SCALARS(0, HKDSP_M_OPEN, 2, 0, 0, 1), a), "open");
		if (a[2].h64 == 0) {
			hk_say("open: no handle\n");
			failures++;
		}
		hk_say_hex("open handle ", (uint32_t)a[2].h64);
	}
	/* hello */
	{
		struct hkdsp_info info;
		hkdsp_remote_arg a[1];

		a[0].buf.pv = &info, a[0].buf.len = sizeof(info);
		check(hakios_hvx_skel_handle_invoke(0x484b0001, HKDSP_SC_INFO, a), "info");
		hk_say_hex("info magic ", info.magic);
		hk_say_hex("info arch ", info.arch);
		hk_say_hex("info hvx_lock ", (uint32_t)info.hvx_lock);
		hk_say_hex("info hvx_mode ", info.hvx_mode);
		hk_say_hex("info imports ", info.imports);
		info.pcycles = info.utimer = 0;
		section("info.skel", &info, sizeof(info));
	}
	/* a method we do not have, and the wrong scalars: refused */
	{
		hkdsp_remote_arg a[1];

		if (hakios_hvx_skel_handle_invoke(0x484b0001, HKDSP_SCALARS(0, 17, 0, 0, 0, 0), a) != HKDSP_E_METHOD ||
		    hakios_hvx_skel_handle_invoke(0x484b0001, HKDSP_SCALARS(0, HKDSP_M_INFO, 1, 1, 0, 0), a) != HKDSP_E_SCALARS) {
			hk_say("refusals: wrong answer\n");
			failures++;
		}
	}
	/* add: 1000 bytes (7 vectors and a tail) */
	{
		static uint8_t x[1000], y[1000], z[1000];
		uint32_t s = 12345;
		hkdsp_remote_arg a[3];

		for (int i = 0; i < 1000; i++) {
			x[i] = (uint8_t)synth_rand(&s), y[i] = (uint8_t)synth_rand(&s);
		}
		a[0].buf.pv = x, a[0].buf.len = 1000;
		a[1].buf.pv = y, a[1].buf.len = 1000;
		a[2].buf.pv = z, a[2].buf.len = 1000;
		check(hakios_hvx_skel_handle_invoke(0x484b0001, HKDSP_SC_ADD_U8, a), "add");
		section("add.skel", z, 1000);
	}
	/* unpack: frame 0's first 64 lines and last 8, directly (vector and plain) and through the skel */
	for (int v = 0; v < 3; v++) {
		uint16_t *o = lines;

		for (int r = 0; r < 2; r++) {
			uint32_t y0 = synth_unpack_lines[r][0], y1 = synth_unpack_lines[r][1];

			if (v == 2) {
				struct hkdsp_isp p = { 0 };
				hkdsp_remote_arg a[3];

				p.width = 4000, p.height = 3000, p.stride = 5000, p.black = 64, p.first_row = y0, p.end_row = y1;
				a[0].buf.pv = &p, a[0].buf.len = sizeof(p);
				a[1].buf.pv = frame0, a[1].buf.len = F0_BYTES;
				a[2].buf.pv = o, a[2].buf.len = (y1 - y0) * 4000 * 2;
				check(hakios_hvx_skel_handle_invoke(0x484b0001, HKDSP_SC_RAW10_UNPACK, a), "unpack.skel");
				o += (y1 - y0) * 4000;
				continue;
			}
			for (uint32_t y = y0; y < y1; y++, o += 4000) {
				hkisp_unpack_raw10(frame0 + y * 5000, frame0 + F0_BYTES, 0, 4000, 64, o, v);
			}
		}
		section(v == 0 ? "unpack.hvx" : v == 1 ? "unpack.scalar" : "unpack.skel", lines, (uint32_t)(o - lines) * 2);
	}
	/* the pictures */
	for (uint32_t i = 0; i < SYNTH_CASES; i++) {
		const struct synth_case *c = &synth_cases[i];
		const uint8_t *raw = c->frame == 0 ? frame0 : frame1;
		uint32_t raw_len = c->frame == 0 ? F0_BYTES : F1_BYTES, y_len = c->w * c->h, uv_len = c->w * (c->h >> 1);
		struct hkdsp_isp p;

		hk_say("case ");
		hk_write(2, &c->name, 1);
		hk_say("\n");
		static const uint32_t variant_flags[3] = { 0, HKDSP_ISP_SCALAR, HKDSP_ISP_GATHER };
		static const char *const variant_name[3] = { "hvx", "scalar", "gather" };

		for (int v = 0; v < 3; v++) {
			clear_out();
			params(c, &p, variant_flags[v]);
			scratch.gamma16 = gamma16;
			scratch.gather16 = 0;
			check(hkisp_preview_nv12(&p, raw, raw_len, gamma, ybuf, y_len, uvbuf, uv_len, &scratch), variant_name[v]);
			emit(c, variant_name[v]);
		}
		/* through the skel (vgather from its "VTCM" for A and B), and A in four pieces of rows as the camera asks */
		clear_out();
		params(c, &p, c->name == 'A' || c->name == 'B' ? HKDSP_ISP_GATHER : 0);
		check(skel_preview(&p, raw, raw_len, y_len, uv_len), "skel");
		emit(c, "skel");
		if (c->name == 'A') {
			static const uint32_t cut[5] = { 0, 376, 750, 1124, 1500 };

			clear_out();
			for (int k = 0; k < 4; k++) {
				params(c, &p, 0);
				p.first_row = cut[k], p.end_row = cut[k + 1];
				check(skel_preview(&p, raw, raw_len, y_len, uv_len), "pieces");
			}
			emit(c, "pieces");
		}
	}
	/* a picture too wide, and buffers too small: refused, nothing written */
	{
		struct hkdsp_isp p;

		params(&synth_cases[0], &p, 0);
		p.out_width = 2002;
		if (skel_preview(&p, frame0, F0_BYTES, sizeof(ybuf), sizeof(uvbuf)) != HKDSP_E_PARAM) {
			hk_say("too wide: not refused\n");
			failures++;
		}
		params(&synth_cases[0], &p, 0);
		if (skel_preview(&p, frame0, F0_BYTES - 1, sizeof(ybuf), sizeof(uvbuf)) != HKDSP_E_SIZE ||
		    skel_preview(&p, frame0, F0_BYTES, sizeof(ybuf) - 1, sizeof(uvbuf)) != HKDSP_E_SIZE) {
			hk_say("too small: not refused\n");
			failures++;
		}
	}
	hk_say_hex("failures ", (uint32_t)failures);
	return failures != 0;
}
