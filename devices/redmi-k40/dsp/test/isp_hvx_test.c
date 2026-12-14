/*
 * The DSP side of the byte comparison, as a static Hexagon Linux program for qemu-hexagon (-cpu v66): the ISP kernels
 * of ../isp_hvx.c by the vector road, the plain road and vgather, and the skel's own entry point
 * (hakios_hvx_skel_handle_invoke) called with argument arrays laid out as the DSP's FastRPC lays them -- the method
 * table of ../hkdsp_abi.h tested without a phone. Writes synth.h's sections to stdout (test/compare.py reads them
 * beside isp_ref's); messages on stderr. Exit 0 when everything ran (the comparison is compare.py's).
 * (P6.4) PREVIEW2: isp_ref's cases come on stdin (each one's parameters as camera_isp.c makes them, its gamma table
 * and frame); each is rendered by the vector road (16 KB of "VTCM"), and by every other road -- plain gathers, plain
 * C, the skel's entry, four lanes on four bands of rows with 2 KB of VTCM each, 256 KB of VTCM, four calls of rows --
 * which must give the same bytes: "X.p2check" counts the bytes that differ, "X.y.p2" / "X.uv.p2" are the picture.
 */
#include <stddef.h>
#include <stdint.h>
#include "../hkdsp_abi.h"
#include "../isp_hvx.h"
#include "../skel/hkdsp_rt.h"
#include "synth.h"

long hk_write(int fd, const void *p, size_t n);
long hk_read_all(int fd, void *p, size_t n);
void hk_say(const char *s);
void hk_say_hex(const char *label, uint32_t v);
void hk_exit(int code) __attribute__((noreturn));
int hakios_hvx_skel_handle_invoke(uint64_t handle, uint32_t sc, hkdsp_remote_arg *a);

/* the DSP process's functions, stood in for: qemu's linux-user has HVX without asking, and VTCM is plain memory */
static uint8_t fake_vtcm[256 << 10] __attribute__((aligned(2048)));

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

static uint8_t frame2[F0_BYTES + 256] __attribute__((aligned(128)));       /* synth_scene() */
static uint8_t inbuf[1 << 20] __attribute__((aligned(128)));               /* isp_ref's parameters */
static uint32_t in_len;
static uint8_t pbuf[sizeof(struct hkdsp_isp2) + 2 * (HKISP2_MAX_WIDTH + HKISP2_MAX_HEIGHT)] __attribute__((aligned(128)));
static uint8_t gbuf[4096] __attribute__((aligned(128)));
static uint8_t y0buf[2000 * 1500] __attribute__((aligned(128)));          /* the vector road's picture */
static uint8_t uv0buf[2000 * 750] __attribute__((aligned(128)));
static struct hkisp2_call call2;
static struct hkisp2_lane lanes2[4];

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

/* ---- PREVIEW2 ------------------------------------------------------------------------------------------------ */

static int
same(const char *a, const char *b)
{
	while (*a != 0 && *a == *b) {
		a++, b++;
	}
	return *a == *b;
}

/* the stdin section at byte i: its name (NULL: none there), its length */
static const char *
section_at(uint32_t i, uint32_t *length)
{
	const uint8_t *h = inbuf + i;

	if (i + sizeof(struct synth_section) > in_len || h[0] != 'H' || h[4] != 'C') {
		return 0;
	}
	*length = (uint32_t)h[28] | (uint32_t)h[29] << 8 | (uint32_t)h[30] << 16 | (uint32_t)h[31] << 24;
	return (const char *)h + 8;
}

/* isp_ref's section `case'.`what' (NULL: none) */
static const uint8_t *
param(char c, const char *what, uint32_t *length)
{
	char name[20] = { c, '.' };
	const char *at;

	for (int i = 0; what[i] != 0 && i < 16; i++) {
		name[2 + i] = what[i];
	}
	for (uint32_t i = 0; (at = section_at(i, length)) != 0; i += (uint32_t)sizeof(struct synth_section) + *length) {
		if (same(at, name)) {
			return inbuf + i + sizeof(struct synth_section);
		}
	}
	return 0;
}

static int
skel_preview2(uint32_t params_len, const uint8_t *raw, uint32_t raw_len, uint32_t y_len, uint32_t uv_len)
{
	hkdsp_remote_arg a[5];

	a[0].buf.pv = pbuf, a[0].buf.len = params_len;
	a[1].buf.pv = (void *)raw, a[1].buf.len = raw_len;
	a[2].buf.pv = gbuf, a[2].buf.len = sizeof(gbuf);
	a[3].buf.pv = ybuf, a[3].buf.len = y_len;
	a[4].buf.pv = uvbuf, a[4].buf.len = uv_len;
	return hakios_hvx_skel_handle_invoke(0x484b0001, HKDSP_SC_PREVIEW2, a);
}

enum { V_HVX, V_PLAIN, V_SCALAR, V_SKEL, V_LANES, V_BIG, V_PIECES, V_COUNT };

/* the picture by road v into ybuf / uvbuf (the parameters in pbuf, as isp_ref made them): 0 or an HKDSP_E_* */
static int
p2_road(int v, uint32_t params_len, const uint8_t *raw, uint32_t raw_len, uint32_t y_len, uint32_t uv_len)
{
	struct hkdsp_isp2 *p = (struct hkdsp_isp2 *)pbuf;
	uint32_t h = p->out_height, cut[5] = { 0, (h / 4) & ~1u, (h / 2) & ~1u, (3 * h / 4) & ~1u, h }, first = p->first_row;
	uint32_t end = p->end_row, flags = p->flags;
	int rc = 0;

	clear_out();
	p->flags |= v == V_PLAIN ? HKDSP_ISP2_NO_VTCM : v == V_SCALAR ? HKDSP_ISP_SCALAR : 0;
	if (v == V_SKEL) {
		rc = skel_preview2(params_len, raw, raw_len, y_len, uv_len);
	} else if (v == V_PIECES) {
		for (int k = 0; k < 4 && rc == 0; k++) {
			p->first_row = cut[k], p->end_row = cut[k + 1];
			rc = skel_preview2(params_len, raw, raw_len, y_len, uv_len);
		}
	} else {
		rc = hkisp2_prepare(&call2, pbuf, params_len, gbuf, raw_len, y_len, uv_len, (uint16_t *)fake_vtcm, 0);
		if (rc == 0 && v == V_LANES) {
			/* (four lanes, as S3's four HVX threads will have them: 16 KB of VTCM, 2 KB each after the gamma table) */
			for (int l = 0; l < 4; l++) {
				hkisp2_lane_vtcm(&lanes2[l], fake_vtcm + HKISP2_VTCM_GAMMA + 2048 * l, 2048);
			}
			for (int l = 0; l < 4; l++) {
				hkisp2_rows(&call2, &lanes2[l], raw, ybuf, uvbuf, cut[l], cut[l + 1]);
			}
		} else if (rc == 0) {
			uint32_t vt = v == V_BIG ? sizeof(fake_vtcm) : 16384;

			hkisp2_lane_vtcm(&lanes2[0], fake_vtcm + HKISP2_VTCM_GAMMA, vt - HKISP2_VTCM_GAMMA);
			hkisp2_rows(&call2, &lanes2[0], raw, ybuf, uvbuf, first, end);
		}
	}
	p->flags = flags, p->first_row = first, p->end_row = end;
	return rc;
}

/* bytes of the picture in ybuf / uvbuf that differ from the vector road's (y0buf / uv0buf, packed) */
static uint32_t
p2_differ(const struct hkdsp_isp2 *p)
{
	uint32_t n = 0, w = p->out_width;

	for (uint32_t r = 0; r < p->out_height; r++) {
		for (uint32_t x = 0; x < w; x++) {
			n += ybuf[r * p->y_stride + x] != y0buf[r * w + x];
			n += r % 2 == 0 && uvbuf[r / 2 * p->uv_stride + x] != uv0buf[r / 2 * w + x];
		}
	}
	return n;
}

static void
p2_case(char c)
{
	static const char *const road_name[V_COUNT] = { "hvx", "plain", "scalar", "skel", "4 lanes", "256K VTCM", "4 calls" };
	uint32_t params_len, glen, flen, check[8] = { 0 }, frame;
	const uint8_t *params = param(c, "p2", &params_len), *gamma = param(c, "gamma", &glen), *f = param(c, "f", &flen);
	struct hkdsp_isp2 *p = (struct hkdsp_isp2 *)pbuf;

	if (params == 0 || gamma == 0 || f == 0 || glen != 4096 || flen != 4 || params_len > sizeof(pbuf)) {
		hk_say("PREVIEW2: a case's parameters missing\n");
		failures++;
		return;
	}
	for (uint32_t i = 0; i < params_len; i++) {
		pbuf[i] = params[i];
	}
	for (uint32_t i = 0; i < 4096; i++) {
		gbuf[i] = gamma[i];
	}
	frame = (uint32_t)f[0] | (uint32_t)f[1] << 8;
	const uint8_t *raw = frame == 0 ? frame0 : frame == 1 ? frame1 : frame2;
	uint32_t raw_len = frame == 1 ? F1_BYTES : F0_BYTES, w = p->out_width, h = p->out_height;
	uint32_t y_len = (h - 1) * p->y_stride + w, uv_len = ((h - 1) >> 1) * p->uv_stride + w;

	hk_say("PREVIEW2 case ");
	hk_write(2, &c, 1);
	hk_say("\n");
	for (int v = 0; v < V_COUNT; v++) {
		int rc = p2_road(v, params_len, raw, raw_len, y_len, uv_len);

		if (rc != 0) {
			hk_say(road_name[v]);
			hk_say_hex(": rc ", (uint32_t)rc);
			check[7]++;
			continue;
		}
		if (v == V_HVX) {
			/* the picture, packed; and nothing written beyond its lines (the padding, the bytes after) */
			for (uint32_t r = 0; r < h; r++) {
				for (uint32_t x = 0; x < p->y_stride; x++) {
					if (x < w) {
						y0buf[r * w + x] = ybuf[r * p->y_stride + x];
					} else {
						check[6] += ybuf[r * p->y_stride + x] != 0xa5;
					}
					if (r % 2 == 0 && x < w) {
						uv0buf[r / 2 * w + x] = uvbuf[r / 2 * p->uv_stride + x];
					} else if (r % 2 == 0) {
						check[6] += uvbuf[r / 2 * p->uv_stride + x] != 0x5a;
					}
				}
			}
			for (uint32_t i = y_len; i < y_len + 256 && i < sizeof(ybuf); i++) {
				check[6] += ybuf[i] != 0xa5;
			}
			for (uint32_t i = uv_len; i < uv_len + 256 && i < sizeof(uvbuf); i++) {
				check[6] += uvbuf[i] != 0x5a;
			}
			continue;
		}
		check[v - 1] = p2_differ(p);
		if (check[v - 1] != 0) {
			hk_say(road_name[v]);
			hk_say_hex(": bytes not the vector road's ", check[v - 1]);
		}
	}
	char name[20] = { c, '.', 'y', '.', 'p', '2' };

	section(name, y0buf, w * h);
	name[2] = 'u', name[3] = 'v', name[4] = '.', name[5] = 'p', name[6] = '2';
	section(name, uv0buf, w * (h >> 1));
	char cname[20] = { c, '.', 'p', '2', 'c', 'h', 'e', 'c', 'k' };

	section(cname, check, sizeof(check));
	for (int i = 0; i < 8; i++) {
		failures += check[i] != 0;
	}
}

/* parameters PREVIEW2 must refuse (on case c's): each an HKDSP_E_*, nothing written */
static void
p2_refusals(char c)
{
	uint32_t params_len, glen;
	const uint8_t *params = param(c, "p2", &params_len), *gamma = param(c, "gamma", &glen);
	struct hkdsp_isp2 *p = (struct hkdsp_isp2 *)pbuf;
	uint16_t *colmap = (uint16_t *)(pbuf + sizeof(*p));
	int bad = 0;

	if (params == 0 || gamma == 0) {
		return;
	}
	for (int t = 0; t < 7; t++) {
		uint32_t len = params_len, w, h, y_len, uv_len, want = HKDSP_E_PARAM;

		for (uint32_t i = 0; i < params_len; i++) {
			pbuf[i] = params[i];
		}
		w = p->out_width, h = p->out_height;
		y_len = (h - 1) * p->y_stride + w, uv_len = ((h - 1) >> 1) * p->uv_stride + w;
		switch (t) {
		case 0: p->out_width = w + 1; break;                    /* odd */
		case 1: colmap[w / 2] = (uint16_t)(p->width / 2); break;        /* a cell past the frame */
		case 2: p->m[0][0] = 128 << 16; break;                  /* the matrix out of range */
		case 3: p->first_row = 1; break;                        /* odd */
		case 4: y_len--, want = HKDSP_E_SIZE; break;            /* the Y buffer a byte short */
		case 5: len--, want = HKDSP_E_SIZE; break;              /* the maps a byte short */
		case 6: p->lsc[2][12][16] = 16u << 20, p->flags |= HKDSP_ISP2_LSC; break;     /* a gain of 16 */
		}
		clear_out();
		if (skel_preview2(len, frame2, F0_BYTES, y_len, uv_len) != (int)want || ybuf[0] != 0xa5 || uvbuf[0] != 0x5a) {
			hk_say_hex("PREVIEW2: not refused: test ", (uint32_t)t);
			bad++;
		}
	}
	failures += bad;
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
	/* PREVIEW2: isp_ref's cases, from stdin */
	{
		uint32_t n = 0, length;
		const char *at;

		in_len = (uint32_t)hk_read_all(0, inbuf, sizeof(inbuf));
		synth_scene(frame2, SYNTH_SEED(2));
		for (uint32_t i = 0; (at = section_at(i, &length)) != 0; i += (uint32_t)sizeof(struct synth_section) + length) {
			if (at[1] == '.' && at[2] == 'p' && at[3] == '2' && at[4] == 0) {
				p2_case(at[0]);
				n++;
			}
		}
		p2_refusals('F');
		hk_say_hex("PREVIEW2 cases ", n);
		if (n == 0) {
			hk_say("PREVIEW2: no parameters on stdin\n");
			failures++;
		}
	}
	/* (P6.4 S1) the kernel's self-test picture (hkdsp_abi.h): what the phone's DSP must give, by its checksum */
	{
		uint32_t sum = HKDSP_FNV1A_START, y_len = HKDSP_SELFTEST_W * HKDSP_SELFTEST_H, uv_len = y_len / 2;
		int rc2;

		hkdsp_selftest_params(pbuf);
		for (uint32_t i = 0; i < 4096; i++) {
			gbuf[i] = gamma[i];
		}
		clear_out();
		rc2 = skel_preview2(HKDSP_SELFTEST_PARAMS, frame0, F0_BYTES, y_len, uv_len);
		check(rc2, "self-test picture");
		sum = hkdsp_fnv1a(hkdsp_fnv1a(sum, ybuf, y_len), uvbuf, uv_len);
		hk_say_hex("self-test picture's checksum ", sum);
		section("selftest.sum", &sum, sizeof(sum));
	}
	/* CLOCK: under qemu the timer stands still, so the loop ends at loops_max */
	{
		struct hkdsp_clock_ask ask = { 1000, 5000 };
		struct hkdsp_clock out = { 0, 0, 0, 0 };
		hkdsp_remote_arg a[2];

		a[0].buf.pv = &ask, a[0].buf.len = sizeof(ask);
		a[1].buf.pv = &out, a[1].buf.len = sizeof(out);
		check(hakios_hvx_skel_handle_invoke(0x484b0001, HKDSP_SC_CLOCK, a), "clock");
		if (out.loops != 5000) {
			hk_say_hex("clock: loops ", out.loops);
			failures++;
		}
	}
	hk_say_hex("failures ", (uint32_t)failures);
	return failures != 0;
}
