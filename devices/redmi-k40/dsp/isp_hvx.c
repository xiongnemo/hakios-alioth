/*
 * camera_isp.c's preview road with HVX (see isp_hvx.h). Each stage keeps camera_isp.c's integer meaning exactly:
 *   unpack     ((msb << 2) | lsb bits) - black, not below 0          (unpack_raw10 / unpack_line)
 *   cells      R, (G0 + G1) / 2, B of each 2x2 cell                  (preview_row)
 *   gains      step = floor(value * m + 0.5), at most 4095, m = gain_q8 / 256: camera_isp.c computes it in float,
 *              which is exact for such m (value * gain_q8 + 256 < 2^24, i.e. m below ~34): no rounding anywhere
 *   gamma      the 4096-entry table (scalar loads, or vgather of a halfword copy in VTCM)
 *   NV12       BT.601, nv12_planes()'s 1/65536 and 1/262144 integer arithmetic
 *
 * RAW10 (four pixels in five bytes: four high bytes, then a byte of the four pairs of low bits) is unpacked 128 pixels
 * (160 bytes) at a time without a table: the high bytes are compacted by a network of five conditional byte shifts
 * (1, 2, 4, 8, 16: pixel k sits at byte k + k/4, so it moves left by k/4, bit by bit from the lowest -- the shifts
 * only grow along the line, so no byte is ever overwritten before it has moved: hkisp_init() simulates it and checks),
 * the low-bit bytes by another (4, then 4, 8, 16, 32, 64), spread to their four pixels by widening, shifted into place
 * per lane. valign + vmux per stage and vector, the masks built once.
 */
#include "isp_hvx.h"

#if defined(__HVX__) && __HVX_LENGTH__ == 128
#include <hexagon_types.h>
#include <hvx_hexagon_protos.h>
#define HKISP_HVX 1
#else
#define HKISP_HVX 0
#endif

/* where red and blue are in a cell (0 top left, 1 top right, 2 bottom left, 3 bottom right): camera_isp.c's */
static void
cell_sites(uint32_t bayer, int site[4])
{
	static const int red[4] = { 0, 1, 2, 3 }, blue[4] = { 3, 2, 1, 0 };
	int r = red[bayer & 3], b = blue[bayer & 3], g0 = -1, g1 = -1;

	for (int j = 0; j < 4; j++) {
		if (j != r && j != b) {
			if (g0 < 0) {
				g0 = j;
			} else {
				g1 = j;
			}
		}
	}
	site[0] = r, site[1] = g0, site[2] = g1, site[3] = b;
}

static void
unpack_scalar(const uint8_t *line, uint32_t first, uint32_t n, uint32_t black, uint16_t *out)
{
	for (uint32_t i = 0; i < n; i++) {
		uint32_t x = first + i, k = x & 3;
		const uint8_t *g = line + (size_t)(x >> 2) * 5;
		int v = (int)((uint32_t)g[k] << 2 | ((uint32_t)g[4] >> (k * 2) & 3)) - (int)black;

		out[i] = (uint16_t)(v < 0 ? 0 : v);
	}
}

/* one cell's gamma table steps, as camera_isp.c's float road gives them for m = gain_q8 / 256 */
static inline uint32_t
step_of(uint32_t v, uint32_t gain_q8, unsigned shift)
{
	uint32_t s = (v * gain_q8 + (1u << (shift - 1))) >> shift;

	return s > 4095 ? 4095 : s;
}

static void
cells_scalar(const uint16_t *l0, const uint16_t *l1, uint32_t c, uint32_t n, const int site[4], const uint32_t gain[3],
    const uint8_t *gamma, uint8_t *R8, uint8_t *G8, uint8_t *B8)
{
	for (; c < n; c++) {
		uint32_t v[4] = { l0[2 * c], l0[2 * c + 1], l1[2 * c], l1[2 * c + 1] };

		R8[c] = gamma[step_of(v[site[0]], gain[0], 8)];
		G8[c] = gamma[step_of(v[site[1]] + v[site[2]], gain[1], 9)];
		B8[c] = gamma[step_of(v[site[3]], gain[2], 8)];
	}
}

static const int32_t nv12_full[9] = { 19595, 38470, 7471, -11058, -21710, 32768, 32768, -27439, -5329 };
static const int32_t nv12_video[9] = { 16829, 33039, 6416, -9714, -19070, 28784, 28784, -24103, -4681 };

static void
nv12_scalar(const uint8_t *const p0[3], const uint8_t *const p1[3], uint32_t x, uint32_t n, uint8_t *y0, uint8_t *y1,
    uint8_t *uv, int video)
{
	const int32_t *k = video ? nv12_video : nv12_full;
	int32_t oy = (video ? 16 << 16 : 0) + (1 << 15);

	for (int l = 0; l < 2; l++) {
		const uint8_t *const *p = l ? p1 : p0;
		uint8_t *out = l ? y1 : y0;

		for (uint32_t i = x; out != NULL && i < n; i++) {
			out[i] = (uint8_t)((k[0] * p[0][i] + k[1] * p[1][i] + k[2] * p[2][i] + oy) >> 16);
		}
	}
	for (uint32_t i = x; i < n; i += 2) {
		uint32_t i1 = i + 1 < n ? i + 1 : i;
		int32_t R = p0[0][i] + p0[0][i1] + p1[0][i] + p1[0][i1];
		int32_t G = p0[1][i] + p0[1][i1] + p1[1][i] + p1[1][i1];
		int32_t B = p0[2][i] + p0[2][i1] + p1[2][i] + p1[2][i1];
		int32_t cb = (k[3] * R + k[4] * G + k[5] * B + (128 << 18) + (1 << 17) - 1) >> 18;
		int32_t cr = (k[6] * R + k[7] * G + k[8] * B + (128 << 18) + (1 << 17) - 1) >> 18;

		uv[i] = (uint8_t)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
		uv[i + 1] = (uint8_t)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
	}
}

/* ---- the vector road ----------------------------------------------------------------------------------------- */

static uint8_t msb_mask[5][2][128] __attribute__((aligned(128)));
static uint8_t lsb_mask[5][2][128] __attribute__((aligned(128)));
static uint16_t lsb_shift[64] __attribute__((aligned(128)));
static int net_ready;

/*
 * The network for `count' kept bytes at pos[e] that must end at e: stage j moves every byte whose shift has bit
 * (first_bit + j) set left by that much; mask[j][v][i] = 1 where a byte lands (vector v, byte i). Checks that the kept
 * bytes stay in order at every stage and end where they should (0 if so).
 */
static int
net_build(uint8_t (*mask)[2][128], int stages, int first_bit, int count, int lsb)
{
	int pos[128], d[128];

	for (int e = 0; e < count; e++) {
		pos[e] = lsb ? 5 * e : e + (e >> 2);    /* (lsb: after the shift by 4 that every byte takes first) */
		d[e] = lsb ? 4 * e : e >> 2;
	}
	for (int j = 0; j < stages; j++) {
		int bit = first_bit + j, s = 1 << bit;

		for (int i = 0; i < 2 * 128; i++) {
			mask[j][i >> 7][i & 127] = 0;
		}
		for (int e = 0; e < count; e++) {
			if (d[e] >> bit & 1) {
				pos[e] -= s;
				if (pos[e] < 0) {
					return 1;
				}
				mask[j][pos[e] >> 7][pos[e] & 127] = 1;
			}
			if (e > 0 && pos[e] <= pos[e - 1]) {
				return 2;
			}
		}
	}
	for (int e = 0; e < count; e++) {
		if (pos[e] != e) {
			return 3;
		}
	}
	return 0;
}

int
hkisp_init(void)
{
	int rc;

	if (net_ready) {
		return 0;
	}
	rc = net_build(msb_mask, 5, 0, 128, 0);
	if (rc == 0) {
		rc = net_build(lsb_mask, 5, 2, 32, 1) << 4;
	}
	for (int i = 0; i < 64; i++) {
		lsb_shift[i] = (uint16_t)((i & 3) * 2);
	}
	net_ready = rc == 0;
	return rc;
}

#if HKISP_HVX
static inline HVX_Vector
vload(const void *p)
{
	return *(const HVX_UVector *)p;
}

static inline void
vstore(void *p, HVX_Vector v)
{
	*(HVX_UVector *)p = v;
}

static inline void
net_apply(HVX_Vector *v0, HVX_Vector *v1, uint8_t (*mask)[2][128], int stages, int first_bit)
{
	HVX_Vector z = Q6_V_vzero();

	for (int j = 0; j < stages; j++) {
		int s = 1 << (first_bit + j);
		HVX_Vector a0 = Q6_V_valign_VVR(*v1, *v0, s), a1 = Q6_V_valign_VVR(z, *v1, s);
		HVX_VectorPred q0 = Q6_Q_vand_VR(*(const HVX_Vector *)mask[j][0], 0x01010101);
		HVX_VectorPred q1 = Q6_Q_vand_VR(*(const HVX_Vector *)mask[j][1], 0x01010101);

		*v0 = Q6_V_vmux_QVV(q0, a0, *v0);
		*v1 = Q6_V_vmux_QVV(q1, a1, *v1);
	}
}

/* 128 pixels from the 160 bytes at q (256 read) */
static inline void
unpack128(const uint8_t *q, uint32_t black, uint16_t *out)
{
	HVX_Vector v0 = vload(q), v1 = vload(q + 128), z = Q6_V_vzero();
	HVX_Vector m0 = v0, m1 = v1;
	HVX_Vector l0 = Q6_V_valign_VVR(v1, v0, 4), l1 = Q6_V_valign_VVR(z, v1, 4);

	net_apply(&m0, &m1, msb_mask, 5, 0);            /* m0: pixel k's high byte at k */
	net_apply(&l0, &l1, lsb_mask, 5, 2);            /* l0: group g's low bits at g (g < 32) */
	/* each group's byte to its four pixels: widened to words (sequential), the byte copied into the word's four */
	HVX_Vector w = Q6_V_lo_W(Q6_Wuw_vunpack_Vuh(Q6_V_lo_W(Q6_Wuh_vunpack_Vub(l0))));

	w = Q6_V_vor_VV(w, Q6_Vw_vasl_VwR(w, 8));
	w = Q6_V_vor_VV(w, Q6_Vw_vasl_VwR(w, 16));
	HVX_VectorPair mw = Q6_Wuh_vunpack_Vub(m0), lw = Q6_Wuh_vunpack_Vub(w);
	HVX_Vector sh = *(const HVX_Vector *)lsb_shift, three = Q6_Vh_vsplat_R(3), blk = Q6_Vh_vsplat_R((int)black);

	for (int h = 0; h < 2; h++) {
		HVX_Vector hi = h ? Q6_V_hi_W(mw) : Q6_V_lo_W(mw), lo = h ? Q6_V_hi_W(lw) : Q6_V_lo_W(lw);
		HVX_Vector px = Q6_V_vor_VV(Q6_Vh_vasl_VhR(hi, 2), Q6_V_vand_VV(Q6_Vh_vlsr_VhVh(lo, sh), three));

		vstore(out + 64 * h, Q6_Vuh_vsub_VuhVuh_sat(px, blk));
	}
}

/* 64 cells' steps of one colour: (v * gain + half) >> shift, at most 4095 */
static inline HVX_Vector
steps64(HVX_Vector v, uint32_t gain, unsigned shift)
{
	HVX_VectorPair p = Q6_Wuw_vmpy_VuhRuh(v, (int)(gain | gain << 16));
	HVX_Vector half = Q6_V_vsplat_R((int)(1u << (shift - 1)));
	HVX_Vector ev = Q6_Vuw_vlsr_VuwR(Q6_Vw_vadd_VwVw(Q6_V_lo_W(p), half), (int)shift);
	HVX_Vector od = Q6_Vuw_vlsr_VuwR(Q6_Vw_vadd_VwVw(Q6_V_hi_W(p), half), (int)shift);

	return Q6_Vuh_vmin_VuhVuh(Q6_Vuh_vsat_VuwVuw(od, ev), Q6_Vh_vsplat_R(4095));
}

/* 128 cells from c */
static void
cells128(const uint16_t *l0, const uint16_t *l1, uint32_t c, const int site[4], const uint32_t gain[3],
    const uint8_t *gamma, const uint16_t *gamma16, struct hkisp_scratch *s, uint8_t *const out[3])
{
	HVX_Vector st[3][2];

	for (int h = 0; h < 2; h++) {
		const uint16_t *a = l0 + 2 * (c + 64 * h), *b = l1 + 2 * (c + 64 * h);
		HVX_Vector alo = vload(a), ahi = vload(a + 64), blo = vload(b), bhi = vload(b + 64);
		HVX_Vector v[4] = { Q6_Vh_vpacke_VwVw(ahi, alo), Q6_Vh_vpacko_VwVw(ahi, alo), Q6_Vh_vpacke_VwVw(bhi, blo),
			            Q6_Vh_vpacko_VwVw(bhi, blo) };

		st[0][h] = steps64(v[site[0]], gain[0], 8);
		st[1][h] = steps64(Q6_Vh_vadd_VhVh(v[site[1]], v[site[2]]), gain[1], 9);
		st[2][h] = steps64(v[site[3]], gain[2], 8);
	}
	if (gamma16 != NULL) {
		/* vgather: halfword j of the destination = the halfword at gamma16 + offset j (bytes, at most 8191) */
		HVX_Vector *dst = (HVX_Vector *)(s->gather16 != NULL ? s->gather16 : s->gath);

		for (int k = 0; k < 3; k++) {
			HVX_Vector g[2];

			for (int h = 0; h < 2; h++) {
				Q6_vgather_ARMVh(dst, (int)(uintptr_t)gamma16, 8191, Q6_Vh_vasl_VhR(st[k][h], 1));
				g[h] = *dst;
			}
			vstore(out[k] + c, Q6_Vb_vpacke_VhVh(g[1], g[0]));
		}
		return;
	}
	for (int k = 0; k < 3; k++) {
		*(HVX_Vector *)s->step[k] = st[k][0];
		*(HVX_Vector *)(s->step[k] + 64) = st[k][1];
		for (int i = 0; i < 128; i++) {
			out[k][c + i] = gamma[s->step[k][i]];
		}
	}
}

/* coefficient k of signed halfwords: one multiply, two when it is outside int16 (32768) */
static inline HVX_VectorPair
mac(HVX_VectorPair acc, int first, HVX_Vector v, int32_t k)
{
	int split = k > 32767 || k < -32768;
	int32_t a = split ? k >> 1 : k, b = k - a;      /* (a shift: no division on Hexagon) */
	HVX_VectorPair r;

	if (first) {
		r = Q6_Ww_vmpy_VhRh(v, (int)((uint32_t)a << 16 | ((uint32_t)a & 0xffff)));
	} else {
		r = Q6_Ww_vmpyacc_WwVhRh(acc, v, (int)((uint32_t)a << 16 | ((uint32_t)a & 0xffff)));
	}
	if (split) {
		r = Q6_Ww_vmpyacc_WwVhRh(r, v, (int)((uint32_t)b << 16 | ((uint32_t)b & 0xffff)));
	}
	return r;
}

/* 64 chroma values (Cb or Cr) from the 2x2 sums R, G, B: (k . sums + bias) >> 18, 0..255 */
static inline HVX_Vector
chroma64(HVX_Vector R, HVX_Vector G, HVX_Vector B, const int32_t *k)
{
	HVX_VectorPair acc = mac(Q6_W_vcombine_VV(Q6_V_vzero(), Q6_V_vzero()), 1, R, k[0]);
	HVX_Vector bias = Q6_V_vsplat_R((128 << 18) + (1 << 17) - 1);

	acc = mac(acc, 0, G, k[1]);
	acc = mac(acc, 0, B, k[2]);
	HVX_Vector ev = Q6_Vw_vasr_VwR(Q6_Vw_vadd_VwVw(Q6_V_lo_W(acc), bias), 18);
	HVX_Vector od = Q6_Vw_vasr_VwR(Q6_Vw_vadd_VwVw(Q6_V_hi_W(acc), bias), 18);
	HVX_Vector v = Q6_Vh_vsat_VwVw(od, ev);

	return Q6_Vh_vmin_VhVh(Q6_Vh_vmax_VhVh(v, Q6_V_vzero()), Q6_Vh_vsplat_R(255));
}

static uint32_t
nv12_hvx(const uint8_t *const p0[3], const uint8_t *const p1[3], uint32_t n, uint8_t *y0, uint8_t *y1, uint8_t *uv,
    int video)
{
	const int32_t *k = video ? nv12_video : nv12_full;
	HVX_Vector oy = Q6_V_vsplat_R((video ? 16 << 16 : 0) + (1 << 15));
	uint32_t x = 0;

	for (; x + 128 <= n; x += 128) {
		for (int l = 0; l < 2; l++) {
			const uint8_t *const *p = l ? p1 : p0;
			uint8_t *out = l ? y1 : y0;
			HVX_Vector y16[2];

			if (out == NULL) {
				continue;
			}
			HVX_VectorPair r = Q6_Wuh_vunpack_Vub(vload(p[0] + x)), g = Q6_Wuh_vunpack_Vub(vload(p[1] + x));
			HVX_VectorPair b = Q6_Wuh_vunpack_Vub(vload(p[2] + x));

			for (int h = 0; h < 2; h++) {
				HVX_Vector vr = h ? Q6_V_hi_W(r) : Q6_V_lo_W(r), vg = h ? Q6_V_hi_W(g) : Q6_V_lo_W(g);
				HVX_Vector vb = h ? Q6_V_hi_W(b) : Q6_V_lo_W(b);
				HVX_VectorPair a = Q6_Wuw_vmpy_VuhRuh(vr, (int)((uint32_t)k[0] << 16 | (uint32_t)k[0]));

				a = Q6_Wuw_vmpyacc_WuwVuhRuh(a, vg, (int)((uint32_t)k[1] << 16 | (uint32_t)k[1]));
				a = Q6_Wuw_vmpyacc_WuwVuhRuh(a, vb, (int)((uint32_t)k[2] << 16 | (uint32_t)k[2]));
				HVX_Vector ev = Q6_Vuw_vlsr_VuwR(Q6_Vw_vadd_VwVw(Q6_V_lo_W(a), oy), 16);
				HVX_Vector od = Q6_Vuw_vlsr_VuwR(Q6_Vw_vadd_VwVw(Q6_V_hi_W(a), oy), 16);

				y16[h] = Q6_Vuh_vsat_VuwVuw(od, ev);
			}
			vstore(out + x, Q6_Vub_vpack_VhVh_sat(y16[1], y16[0]));
		}
		/* each colour's 2x2 sums: the two lines added, then each pixel pair (even + odd lanes) */
		HVX_Vector sum[3];

		for (int c = 0; c < 3; c++) {
			HVX_VectorPair a = Q6_Wuh_vunpack_Vub(vload(p0[c] + x)), b = Q6_Wuh_vunpack_Vub(vload(p1[c] + x));
			HVX_Vector lo = Q6_Vh_vadd_VhVh(Q6_V_lo_W(a), Q6_V_lo_W(b)), hi = Q6_Vh_vadd_VhVh(Q6_V_hi_W(a), Q6_V_hi_W(b));

			sum[c] = Q6_Vh_vadd_VhVh(Q6_Vh_vpacke_VwVw(hi, lo), Q6_Vh_vpacko_VwVw(hi, lo));
		}
		HVX_Vector cb = chroma64(sum[0], sum[1], sum[2], k + 3), cr = chroma64(sum[0], sum[1], sum[2], k + 6);

		vstore(uv + x, Q6_V_vor_VV(cb, Q6_Vh_vasl_VhR(cr, 8)));
	}
	return x;
}
#endif

void
hkisp_unpack_raw10(const uint8_t *line, const uint8_t *end, uint32_t first, uint32_t n, uint32_t black, uint16_t *out,
    int scalar)
{
	uint32_t i = 0;

#if HKISP_HVX
	if (!scalar && net_ready && (first & 3) == 0) {
		const uint8_t *q = line + (size_t)(first >> 2) * 5;

		for (; i + 128 <= n && q + 256 <= end; i += 128, q += 160) {
			unpack128(q, black, out + i);
		}
	}
#else
	(void)end;
	(void)scalar;
#endif
	unpack_scalar(line, first + i, n - i, black, out + i);
}

void
hkisp_cell_sites(uint32_t bayer, int site[4])
{
	cell_sites(bayer, site);
}

void
hkisp_nv12(const uint8_t *const p0[3], const uint8_t *const p1[3], uint32_t n, uint8_t *y0, uint8_t *y1, uint8_t *uv,
    int video, int scalar)
{
	uint32_t x = 0;

#if HKISP_HVX
	if (!scalar) {
		x = nv12_hvx(p0, p1, n, y0, y1, uv, video);
	}
#else
	(void)scalar;
#endif
	nv12_scalar(p0, p1, x, n, y0, y1, uv, video);
}

void
hkisp_add_u8(const uint8_t *a, const uint8_t *b, uint8_t *out, uint32_t n, int scalar)
{
	uint32_t i = 0;

#if HKISP_HVX
	for (; !scalar && i + 128 <= n; i += 128) {
		vstore(out + i, Q6_Vub_vadd_VubVub_sat(vload(a + i), vload(b + i)));
	}
#else
	(void)scalar;
#endif
	for (; i < n; i++) {
		uint32_t v = (uint32_t)a[i] + b[i];

		out[i] = (uint8_t)(v > 255 ? 255 : v);
	}
}

int
hkisp_preview_nv12(const struct hkdsp_isp *p, const uint8_t *raw, size_t raw_len, const uint8_t *gamma, uint8_t *y,
    size_t y_len, uint8_t *uv, size_t uv_len, struct hkisp_scratch *s)
{
	uint32_t n = p->out_width, cells_w = p->width >> 1, cells_h = p->height >> 1;
	int scalar = (p->flags & HKDSP_ISP_SCALAR) != 0, video = (p->flags & HKDSP_ISP_VIDEO_RANGE) != 0, site[4];
	const uint8_t *end = raw + raw_len;

	if (p->width == 0 || p->height == 0 || (p->width & 3) != 0 || (p->height & 1) != 0 || p->width > 16384 ||
	    p->height > 16384 || p->bayer > 3 || p->black > 1023 || n < 2 || (n & 1) != 0 || n > HKISP_MAX_CELLS ||
	    p->x0 + n > cells_w || (p->first_row & 1) != 0 || p->end_row <= p->first_row || p->y0 + p->end_row > cells_h ||
	    p->gain_q8[0] > 65535 || p->gain_q8[1] > 65535 || p->gain_q8[2] > 65535 || p->stride < (p->width >> 2) * 5 ||
	    p->y_stride < n || p->uv_stride < n) {
		return HKDSP_E_PARAM;
	}
	if ((uint64_t)(p->y0 + p->end_row) * 2 * p->stride > raw_len ||
	    (uint64_t)(p->end_row - 1) * p->y_stride + n > y_len || (uint64_t)((p->end_row - 1) >> 1) * p->uv_stride + n > uv_len) {
		return HKDSP_E_SIZE;
	}
	if (!net_ready && hkisp_init() != 0) {
		scalar = 1;
	}
	const uint16_t *gamma16 = (p->flags & HKDSP_ISP_GATHER) != 0 ? s->gamma16 : NULL;

	(void)gamma16;
	cell_sites(p->bayer, site);
	for (uint32_t row = p->first_row; row < p->end_row; row += 2) {
		int second = row + 1 < p->end_row;

		for (int k = 0; k < 2; k++) {
			uint32_t prow = k && second ? row + 1 : row;
			const uint8_t *top = raw + (size_t)(p->y0 + prow) * 2 * p->stride;
			uint8_t *const out[3] = { s->plane[k][0], s->plane[k][1], s->plane[k][2] };
			uint32_t c = 0;

			hkisp_unpack_raw10(top, end, 2 * p->x0, 2 * n, p->black, s->l0, scalar);
			hkisp_unpack_raw10(top + p->stride, end, 2 * p->x0, 2 * n, p->black, s->l1, scalar);
#if HKISP_HVX
			for (; !scalar && c + 128 <= n; c += 128) {
				cells128(s->l0, s->l1, c, site, p->gain_q8, gamma, gamma16, s, out);
			}
#endif
			cells_scalar(s->l0, s->l1, c, n, site, p->gain_q8, gamma, out[0], out[1], out[2]);
		}
		const uint8_t *const p0[3] = { s->plane[0][0], s->plane[0][1], s->plane[0][2] };
		const uint8_t *const p1[3] = { s->plane[1][0], s->plane[1][1], s->plane[1][2] };
		uint8_t *y0 = y + (size_t)row * p->y_stride, *y1 = second ? y0 + p->y_stride : NULL;
		uint8_t *uvl = uv + (size_t)(row >> 1) * p->uv_stride;
		uint32_t x = 0;

#if HKISP_HVX
		if (!scalar) {
			x = nv12_hvx(p0, p1, n, y0, y1, uvl, video);
		}
#endif
		nv12_scalar(p0, p1, x, n, y0, y1, uvl, video);
	}
	return 0;
}
