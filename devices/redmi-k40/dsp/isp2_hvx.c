/*
 * PREVIEW2 (P6.4 S0): camera_isp.c's preview road by cells, whole, on the compute DSP -- hkdsp_abi.h's struct
 * hkdsp_isp2 says what the CPU sends, notes/cdsp-camera-p64-design.md why. Per picture row (two at a time, for NV12's
 * chroma):
 *   1. the cell row's two RAW10 lines unpacked (isp_hvx.c), from the lowest cell the picture takes;
 *   2. per strip of 128 picture pixels, each pixel's cell: R, G0 + G1, B -- by vgather from windows of the row's cells
 *      formed in VTCM, by plain vector loads where the strip's cells follow one another, by plain C loads where there
 *      is no VTCM (or a strip spans more cells than a window holds);
 *   3. the lens shading gain per colour, g = h0 + d * fy: h0 and d are the grid's two rows around the picture row,
 *      interpolated along the row once per lane (again only when the rows reach the next grid row: 13 times a frame),
 *      fy how far between them; Q20, rounded to Q16;
 *   4. u = (v * g) >> 8 (Q8 of the gamma table's steps' input, an exact product truncated), t = 0.5 + sum over j of
 *      u_j * m_cj (m = mh + ml / 65536: vmpyi for the whole part, vmpye for the 1/65536ths), the step t >> 8 within
 *      0..4095, the gamma table (vgather from VTCM, or plain loads);
 *   5. NV12 of the two rows (isp_hvx.c: camera_isp.c's nv12_planes() arithmetic).
 * HKDSP_ISP_SCALAR: the same integer arithmetic in plain C, pixel by pixel -- what the vector road must equal byte for
 * byte, and the road where HVX is not ours.
 *
 * Against camera_isp.c's float: g's relative error is ~1e-5, the matrix's 1/131072, u's truncation 1/256 of a step;
 * for any pixel not clipped that keeps the step within ~0.1 of the float road's, so a step differs by one at most and
 * a picture value by a code or so (compare.py measures it).
 *
 * Speed (the owner: as fast as it can be; S3 measures and splits): everything per pixel is HVX, 64 lanes of halfwords
 * or 2 x 32 of words (even and odd pixels, the order vmpyie / vmpyio / vasr-pack keep without a shuffle). A lane
 * (struct hkisp2_lane) holds all one worker writes and takes a band of rows; the call (struct hkisp2_call) is read-only
 * while lanes run -- S3's four HVX threads take one lane each. VTCM: the gamma table (8 KB, shared), then per lane its
 * vgather destinations and three windows of cells (hkisp2_lane_vtcm: as many cells as its share holds).
 */
#include "isp_hvx.h"

#if defined(__HVX__) && __HVX_LENGTH__ == 128
#include <hexagon_types.h>
#include <hvx_hexagon_protos.h>
#define HKISP_HVX 1
#else
#define HKISP_HVX 0
#endif

#define GRID_W  17
#define GRID_H  13
#define STRIP   HKISP2_STRIP

/* where picture column x's lens shading is in a lane's tables: per 64 columns, the 32 even ones, then the 32 odd */
static inline uint32_t
eo(uint32_t x)
{
	return (x & ~63u) | (x & 1) << 5 | (x & 63) >> 1;
}

static void
copy_bytes(void *to, const void *from, size_t n)
{
	uint8_t *t = to;
	const uint8_t *f = from;

	while (n-- > 0) {
		*t++ = *f++;
	}
}

/* a + (b - a) * f, f in 1/65536ths (floor) */
static inline int32_t
lerp(uint32_t a, uint32_t b, uint32_t f)
{
	return (int32_t)a + (int32_t)(((int64_t)((int32_t)b - (int32_t)a) * f) >> 16);
}

int
hkisp2_prepare(struct hkisp2_call *k, const void *params, size_t params_len, const uint8_t *gamma, size_t raw_len,
    size_t y_len, size_t uv_len, uint16_t *gamma16, int scalar)
{
	struct hkdsp_isp2 *p = &k->p;
	uint32_t w, h, cells_w, cells_h, lo = 0xffff, hi = 0, ymax = 0;
	const uint32_t known = HKDSP_ISP_VIDEO_RANGE | HKDSP_ISP_SCALAR | HKDSP_ISP2_LSC | HKDSP_ISP2_NO_VTCM;

	if (params_len < sizeof(*p)) {
		return HKDSP_E_SIZE;
	}
	copy_bytes(p, params, sizeof(*p));
	w = p->out_width, h = p->out_height;
	cells_w = p->width >> 1, cells_h = p->height >> 1;
	if (p->size != sizeof(*p) || p->width == 0 || (p->width & 3) != 0 || (p->height & 1) != 0 || p->width > 16384 ||
	    p->height > 16384 || cells_w < 32 || cells_h < 32 || p->bayer > 3 || p->black > 1023 ||
	    p->stride < (p->width >> 2) * 5 || w < 2 || (w & 1) != 0 || w > HKISP2_MAX_WIDTH || h == 0 ||
	    h > HKISP2_MAX_HEIGHT || (p->first_row & 1) != 0 || p->end_row <= p->first_row || p->end_row > h ||
	    ((p->end_row & 1) != 0 && p->end_row != h) || p->y_stride < w || p->uv_stride < w || (p->flags & ~known) != 0) {
		return HKDSP_E_PARAM;
	}
	if ((uint64_t)p->size + 2 * ((uint64_t)w + h) > params_len || (uint64_t)(p->end_row - 1) * p->y_stride + w > y_len ||
	    (uint64_t)((p->end_row - 1) >> 1) * p->uv_stride + w > uv_len) {
		return HKDSP_E_SIZE;
	}
	/* the matrix: |m| < 128 (column 1, G0 + G1: 64) keeps every sum of u * m within 31 bits (u < 2^23) */
	for (int c = 0; c < 3; c++) {
		for (int j = 0; j < 3; j++) {
			int32_t m = p->m[c][j], lim = j == 1 ? 64 << 16 : 128 << 16;

			if (m <= -lim || m >= lim) {
				return HKDSP_E_PARAM;
			}
			k->mh[c][j] = m >> 16;
			k->ml[c][j] = (uint32_t)m & 0xffff;
		}
	}
	k->lsc = (p->flags & HKDSP_ISP2_LSC) != 0;
	for (int c = 0; k->lsc && c < 3; c++) {
		for (int y = 0; y < GRID_H; y++) {
			for (int x = 0; x < GRID_W; x++) {
				if (p->lsc[c][y][x] >= 16u << 20) {
					return HKDSP_E_PARAM;
				}
			}
		}
	}
	/* the maps: every cell in the frame, the rows' within the buffer */
	const uint16_t *colmap = (const uint16_t *)((const uint8_t *)params + p->size);

	k->rowmap = colmap + w;
	for (uint32_t x = 0; x < w; x++) {
		uint32_t c = colmap[x];

		if (c >= cells_w) {
			return HKDSP_E_PARAM;
		}
		lo = c < lo ? c : lo;
		hi = c > hi ? c : hi;
		k->col[x] = (uint16_t)c;
	}
	k->cmin = lo, k->cmax = hi, k->xa = lo & ~1u;
	if (hi + 1 - k->xa > HKISP_MAX_CELLS) {
		return HKDSP_E_PARAM;
	}
	for (uint32_t r = p->first_row; r < p->end_row; r++) {
		uint32_t cy = k->rowmap[r];

		if (cy >= cells_h) {
			return HKDSP_E_PARAM;
		}
		ymax = cy > ymax ? cy : ymax;
	}
	if ((uint64_t)(ymax + 1) * 2 * p->stride > raw_len) {
		return HKDSP_E_SIZE;
	}
	k->raw_len = raw_len;
	k->strips = (w + STRIP - 1) / STRIP;
	k->wpad = k->strips * STRIP;
	for (uint32_t x = w; x < k->wpad; x++) {
		k->col[x] = k->col[w - 1];
	}
	k->ascending = k->col[0] <= k->col[w - 1];
	for (uint32_t s = 0; s < k->strips; s++) {
		const uint16_t *c = k->col + s * STRIP;
		uint32_t n = w - s * STRIP < STRIP ? w - s * STRIP : STRIP, smin = c[0], smax = c[0];
		int run = n == STRIP;

		for (uint32_t i = 1; i < n; i++) {
			smin = c[i] < smin ? c[i] : smin;
			smax = c[i] > smax ? c[i] : smax;
			run = run && c[i] == c[0] + i;
		}
		k->smin[s] = (uint16_t)smin, k->smax[s] = (uint16_t)smax, k->direct[s] = (uint8_t)run;
	}
	/* each column's place on the lens shading grid: lx and fx (lx 16 = the last column; the grid is padded with it) */
	for (uint32_t i = 0; i < k->wpad / 32; i++) {
		k->lxlo[i] = GRID_W - 1, k->lxhi[i] = 0;
	}
	for (uint32_t x = 0; x < k->wpad; x++) {
		uint64_t gx = (uint64_t)k->col[x] * p->lsc_dx;
		uint32_t g16 = (uint32_t)((gx + 0x8000) >> 16), lx = g16 >> 16, at = eo(x);

		lx = lx > GRID_W - 1 ? GRID_W - 1 : lx;
		k->lxfx[at] = lx << 16 | (lx == GRID_W - 1 ? 0 : g16 & 0xffff);
		k->lxlo[at / 32] = lx < k->lxlo[at / 32] ? (uint8_t)lx : k->lxlo[at / 32];
		k->lxhi[at / 32] = lx > k->lxhi[at / 32] ? (uint8_t)lx : k->lxhi[at / 32];
	}
	hkisp_cell_sites(p->bayer, k->site);
	k->scalar = scalar || (p->flags & HKDSP_ISP_SCALAR) != 0 || !HKISP_HVX || hkisp_init() != 0;
	k->video = (p->flags & HKDSP_ISP_VIDEO_RANGE) != 0;
	k->gamma = gamma;
	k->gamma16 = NULL;
	k->no_vtcm = (p->flags & HKDSP_ISP2_NO_VTCM) != 0;
	if (gamma16 != NULL && !k->scalar && !k->no_vtcm) {
		uint32_t i = 0;

#if HKISP_HVX
		for (; i < 4096; i += 128) {
			HVX_VectorPair g = Q6_Wuh_vunpack_Vub(*(const HVX_UVector *)(gamma + i));

			*(HVX_Vector *)(gamma16 + i) = Q6_V_lo_W(g);
			*(HVX_Vector *)(gamma16 + i + 64) = Q6_V_hi_W(g);
		}
#endif
		for (; i < 4096; i++) {
			gamma16[i] = gamma[i];
		}
		k->gamma16 = gamma16;
	}
	return 0;
}

void
hkisp2_lane_vtcm(struct hkisp2_lane *lane, uint8_t *vtcm, uint32_t bytes)
{
	uint32_t cells = 0;

	lane->dst = NULL;
	for (int c = 0; c < 3; c++) {
		lane->win[c] = NULL;
	}
	if (vtcm != NULL && ((uintptr_t)vtcm & 127) == 0 && bytes >= HKISP2_DSTS * 128 + 6 * 64) {
		cells = ((bytes - HKISP2_DSTS * 128) / 6) & ~63u;
		lane->dst = vtcm;
		for (int c = 0; c < 3; c++) {
			lane->win[c] = (uint16_t *)(vtcm + HKISP2_DSTS * 128 + (size_t)c * cells * 2);
		}
	}
	lane->win_cells = cells;
	lane->w0 = lane->w1 = 0;
	lane->ly = -1;
}

/*
 * The lens shading along the picture's row between grid rows ly and ly + 1 (the last row: padded with itself), per
 * column: h0 = the gain at ly (+ 8: Q20 -> Q16 rounded by >> 4 later), d = the step on to ly + 1
 */
static void
shading_scalar(const struct hkisp2_call *k, struct hkisp2_lane *lane, uint32_t ly, uint32_t ly1)
{
	for (int j = 0; j < 3; j++) {
		const uint32_t *g0 = k->p.lsc[j][ly], *g1 = k->p.lsc[j][ly1];

		for (uint32_t at = 0; at < k->wpad; at++) {
			uint32_t lx = k->lxfx[at] >> 16, lx1 = lx + 1 < GRID_W ? lx + 1 : lx, f = k->lxfx[at] & 0xffff;
			int32_t a = lerp(g0[lx], g0[lx1], f), b = lerp(g1[lx], g1[lx1], f);

			lane->h0[j][at] = a + 8;
			lane->d[j][at] = b - a;
		}
	}
}

#if HKISP_HVX
/*
 * The same, 32 columns a vector: each column's grid point and step to the next picked from the grid's 17 by its lx --
 * a compare and a mux per lx the 32 have (one or two: the map is monotonic, a grid column ~125 cells), then
 * a + (step * fx) >> 16 by vmpye, as lerp()
 */
static void
shading_hvx(const struct hkisp2_call *k, struct hkisp2_lane *lane, uint32_t ly, uint32_t ly1)
{
	HVX_Vector zero = Q6_V_vzero(), eight = Q6_V_vsplat_R(8);

	for (int j = 0; j < 3; j++) {
		const uint32_t *g0 = k->p.lsc[j][ly], *g1 = k->p.lsc[j][ly1];

		for (uint32_t v = 0; v < k->wpad / 32; v++) {
			HVX_Vector w = *(const HVX_Vector *)(k->lxfx + 32 * v), lx = Q6_Vuw_vlsr_VuwR(w, 16);
			HVX_Vector a0 = zero, s0 = zero, a1 = zero, s1 = zero;

			for (uint32_t i = k->lxlo[v]; i <= k->lxhi[v]; i++) {
				HVX_VectorPred q = Q6_Q_vcmp_eq_VwVw(lx, Q6_V_vsplat_R((int)i));
				uint32_t i1 = i + 1 < GRID_W ? i + 1 : i;

				a0 = Q6_V_vmux_QVV(q, Q6_V_vsplat_R((int)g0[i]), a0);
				s0 = Q6_V_vmux_QVV(q, Q6_V_vsplat_R((int)(g0[i1] - g0[i])), s0);
				a1 = Q6_V_vmux_QVV(q, Q6_V_vsplat_R((int)g1[i]), a1);
				s1 = Q6_V_vmux_QVV(q, Q6_V_vsplat_R((int)(g1[i1] - g1[i])), s1);
			}
			HVX_Vector a = Q6_Vw_vadd_VwVw(a0, Q6_Vw_vmpye_VwVuh(s0, w));
			HVX_Vector b = Q6_Vw_vadd_VwVw(a1, Q6_Vw_vmpye_VwVuh(s1, w));

			*(HVX_Vector *)(lane->h0[j] + 32 * v) = Q6_Vw_vadd_VwVw(a, eight);
			*(HVX_Vector *)(lane->d[j] + 32 * v) = Q6_Vw_vsub_VwVw(b, a);
		}
	}
}
#endif

static void
lane_shading(const struct hkisp2_call *k, struct hkisp2_lane *lane, uint32_t ly)
{
	uint32_t ly1 = ly + 1 < GRID_H ? ly + 1 : ly;

#if HKISP_HVX
	if (!k->scalar) {
		shading_hvx(k, lane, ly, ly1);
	} else
#endif
	{
		shading_scalar(k, lane, ly, ly1);
	}
	lane->ly = (int32_t)ly;
}

/* the plain road: one row's R, G, B planes, pixel by pixel */
static void
row_scalar(const struct hkisp2_call *k, const struct hkisp2_lane *lane, uint32_t fy, uint8_t *const out[3])
{
	const int *site = k->site;

	for (uint32_t x = 0; x < k->p.out_width; x++) {
		uint32_t c = k->col[x] - k->xa, at = eo(x);
		uint32_t v4[4] = { lane->l0[2 * c], lane->l0[2 * c + 1], lane->l1[2 * c], lane->l1[2 * c + 1] };
		uint32_t v[3] = { v4[site[0]], v4[site[1]] + v4[site[2]], v4[site[3]] };
		int32_t u[3];

		for (int j = 0; j < 3; j++) {
			uint32_t g = 65536;

			if (k->lsc) {
				g = (uint32_t)((lane->h0[j][at] + (int32_t)(((int64_t)lane->d[j][at] * fy) >> 16)) >> 4);
			}
			u[j] = (int32_t)(g * v[j]) >> 8;
		}
		for (int i = 0; i < 3; i++) {
			int32_t t = 128;

			for (int j = 0; j < 3; j++) {
				t += u[j] * k->mh[i][j] + (int32_t)(((int64_t)u[j] * k->ml[i][j]) >> 16);
			}
			t >>= 8;
			out[i][x] = k->gamma[t < 0 ? 0 : t > 4095 ? 4095 : t];
		}
	}
}

/* a strip's cells by plain loads: R, G0 + G1, B of pixels x .. x + 127 */
static void
plain_cells(const struct hkisp2_call *k, struct hkisp2_lane *lane, uint32_t x)
{
	const int *site = k->site;

	for (uint32_t i = 0; i < STRIP; i++) {
		uint32_t c = k->col[x + i] - k->xa;
		uint16_t v4[4] = { lane->l0[2 * c], lane->l0[2 * c + 1], lane->l1[2 * c], lane->l1[2 * c + 1] };

		lane->cells[0][i] = v4[site[0]];
		lane->cells[1][i] = (uint16_t)(v4[site[1]] + v4[site[2]]);
		lane->cells[2][i] = v4[site[3]];
	}
}

#if HKISP_HVX
static inline HVX_Vector
vload(const void *p)
{
	return *(const HVX_UVector *)p;
}

/* R, G0 + G1, B of the 64 cells from cell c, from the unpacked lines (ordinary memory: unaligned loads) */
static inline void
cells64(const struct hkisp2_call *k, const struct hkisp2_lane *lane, uint32_t c, HVX_Vector V[3])
{
	const int *site = k->site;
	const uint16_t *a = lane->l0 + 2 * (c - k->xa), *b = lane->l1 + 2 * (c - k->xa);
	HVX_Vector a0 = vload(a), a1 = vload(a + 64), b0 = vload(b), b1 = vload(b + 64);
	HVX_Vector v[4] = { Q6_Vh_vpacke_VwVw(a1, a0), Q6_Vh_vpacko_VwVw(a1, a0), Q6_Vh_vpacke_VwVw(b1, b0),
		            Q6_Vh_vpacko_VwVw(b1, b0) };

	V[0] = v[site[0]];
	V[1] = Q6_Vh_vadd_VhVh(v[site[1]], v[site[2]]);
	V[2] = v[site[3]];
}

/* the cells w0 .. w1 - 1 of the row into the lane's VTCM windows (aligned stores only), 64 at a time */
static void
form_window(const struct hkisp2_call *k, struct hkisp2_lane *lane, uint32_t w0, uint32_t w1)
{
	for (uint32_t c = w0; c < w1; c += 64) {
		HVX_Vector V[3];

		cells64(k, lane, c, V);
		for (int j = 0; j < 3; j++) {
			*(HVX_Vector *)(lane->win[j] + (c - w0)) = V[j];
		}
	}
	lane->w0 = w0, lane->w1 = w1;
}

/* strip s's cells in the windows (formed again if they are not there): 1, or 0 when the windows cannot hold them */
static int
strip_window(const struct hkisp2_call *k, struct hkisp2_lane *lane, uint32_t s)
{
	uint32_t lo = k->smin[s], hi = k->smax[s], cap = lane->win_cells;

	if (cap == 0 || k->no_vtcm || hi + 1 - lo > cap) {
		return 0;
	}
	if (lo < lane->w0 || hi >= lane->w1) {
		if (k->ascending) {
			form_window(k, lane, lo, lo + cap < k->cmax + 1 ? lo + cap : k->cmax + 1);
		} else {
			form_window(k, lane, hi + 1 - k->cmin > cap ? hi + 1 - cap : k->cmin, hi + 1);
		}
	}
	return 1;
}

/* m's row c applied to u (32 words of Q8): 128 + sum of u_j * m_cj, Q8 */
static inline HVX_Vector
mrow(const struct hkisp2_call *k, int c, const HVX_Vector u[3])
{
	HVX_Vector t = Q6_V_vsplat_R(128);

	for (int j = 0; j < 3; j++) {
		uint32_t mh = (uint32_t)k->mh[c][j] & 0xffff, ml = k->ml[c][j];

		if (mh != 0) {
			t = Q6_Vw_vmpyiacc_VwVwRh(t, u[j], (int)(mh | mh << 16));
		}
		if (ml != 0) {
			t = Q6_Vw_vadd_VwVw(t, Q6_Vw_vmpye_VwVuh(u[j], Q6_V_vsplat_R((int)(ml | ml << 16))));
		}
	}
	return t;
}

/* 64 pixels' steps (0..4095) of R, G, B from their cells V (R, G0 + G1, B as halfwords) at column x (a multiple of 64) */
static inline void
steps64(const struct hkisp2_call *k, const struct hkisp2_lane *lane, uint32_t x, const HVX_Vector V[3], HVX_Vector fyv,
    HVX_Vector st[3])
{
	HVX_Vector ue[3], uo[3];

	for (int j = 0; j < 3; j++) {
		if (k->lsc) {
			const HVX_Vector *h0 = (const HVX_Vector *)(lane->h0[j] + x), *d = (const HVX_Vector *)(lane->d[j] + x);
			HVX_Vector ge = Q6_Vw_vasr_VwR(Q6_Vw_vadd_VwVw(h0[0], Q6_Vw_vmpye_VwVuh(d[0], fyv)), 4);
			HVX_Vector go = Q6_Vw_vasr_VwR(Q6_Vw_vadd_VwVw(h0[1], Q6_Vw_vmpye_VwVuh(d[1], fyv)), 4);

			ue[j] = Q6_Vw_vasr_VwR(Q6_Vw_vmpyie_VwVuh(ge, V[j]), 8);
			uo[j] = Q6_Vw_vasr_VwR(Q6_Vw_vmpyio_VwVh(go, V[j]), 8);
		} else {
			HVX_Vector k256 = Q6_V_vsplat_R(256);

			ue[j] = Q6_Vw_vmpyie_VwVuh(k256, V[j]);
			uo[j] = Q6_Vw_vmpyio_VwVh(k256, V[j]);
		}
	}
	for (int c = 0; c < 3; c++) {
		HVX_Vector s = Q6_Vh_vasr_VwVwR_sat(mrow(k, c, uo), mrow(k, c, ue), 8);

		st[c] = Q6_Vh_vmin_VhVh(Q6_Vh_vmax_VhVh(s, Q6_V_vzero()), Q6_Vh_vsplat_R(4095));
	}
}

/* the vector road: one row's R, G, B planes, a strip of 128 pixels at a time */
static void
row_hvx(const struct hkisp2_call *k, struct hkisp2_lane *lane, uint32_t fy, uint8_t *const out[3])
{
	HVX_Vector fyv = Q6_V_vsplat_R((int)(fy | fy << 16)), *dst = lane->dst;
	int gather_gamma = k->gamma16 != NULL && dst != NULL;

	lane->w0 = lane->w1 = 0;                /* (a new row: the windows hold nothing of it) */
	for (uint32_t s = 0; s < k->strips; s++) {
		uint32_t x = s * STRIP;
		int direct = k->direct[s], win = !direct && strip_window(k, lane, s);
		HVX_Vector g[3][2];

		if (!direct && !win) {
			plain_cells(k, lane, x);
		}
		for (int hh = 0; hh < 2; hh++) {
			uint32_t xh = x + 64 * hh;
			HVX_Vector V[3], st[3];

			if (direct) {
				cells64(k, lane, k->smin[s] + 64 * hh, V);      /* (consecutive cells: no gather) */
			} else if (win) {
				HVX_Vector off = Q6_Vh_vasl_VhR(Q6_Vh_vsub_VhVh(*(const HVX_Vector *)(k->col + xh),
				    Q6_Vh_vsplat_R((int)lane->w0)), 1);

				for (int j = 0; j < 3; j++) {
					Q6_vgather_ARMVh(dst + j, (int)(uintptr_t)lane->win[j], (int)(lane->win_cells * 2 - 1), off);
				}
				for (int j = 0; j < 3; j++) {
					V[j] = dst[j];
				}
			} else {
				for (int j = 0; j < 3; j++) {
					V[j] = *(const HVX_Vector *)(lane->cells[j] + 64 * hh);
				}
			}
			steps64(k, lane, xh, V, fyv, st);
			for (int c = 0; c < 3; c++) {
				if (gather_gamma) {
					Q6_vgather_ARMVh(dst + 3 + c, (int)(uintptr_t)k->gamma16, 8191, Q6_Vh_vasl_VhR(st[c], 1));
				} else {
					*(HVX_Vector *)(lane->step[c] + 64 * hh) = st[c];
				}
			}
			for (int c = 0; gather_gamma && c < 3; c++) {
				g[c][hh] = dst[3 + c];
			}
		}
		for (int c = 0; c < 3; c++) {
			if (gather_gamma) {
				*(HVX_Vector *)(out[c] + x) = Q6_Vb_vpacke_VhVh(g[c][1], g[c][0]);
			} else {
				for (int i = 0; i < STRIP; i++) {
					out[c][x + i] = k->gamma[lane->step[c][i]];
				}
			}
		}
	}
}
#endif

/* picture row r's R, G, B planes */
static void
render_row(const struct hkisp2_call *k, struct hkisp2_lane *lane, const uint8_t *raw, uint32_t r, uint8_t *const out[3])
{
	const struct hkdsp_isp2 *p = &k->p;
	uint32_t cy = k->rowmap[r], n = k->cmax + 1 - k->xa, fy = 0;
	const uint8_t *top = raw + (size_t)cy * 2 * p->stride;

	if (k->lsc) {
		uint32_t g16 = (uint32_t)(((uint64_t)cy * p->lsc_dy + 0x8000) >> 16), ly = g16 >> 16;

		ly = ly > GRID_H - 1 ? GRID_H - 1 : ly;
		fy = g16 - (ly << 16);
		fy = fy > 0xffff ? 0xffff : fy;
		if (lane->ly != (int32_t)ly) {
			lane_shading(k, lane, ly);
		}
	}
	hkisp_unpack_raw10(top, raw + k->raw_len, 2 * k->xa, 2 * n, p->black, lane->l0, k->scalar);
	hkisp_unpack_raw10(top + p->stride, raw + k->raw_len, 2 * k->xa, 2 * n, p->black, lane->l1, k->scalar);
#if HKISP_HVX
	if (!k->scalar) {
		row_hvx(k, lane, fy, out);
		return;
	}
#endif
	row_scalar(k, lane, fy, out);
}

void
hkisp2_rows(const struct hkisp2_call *k, struct hkisp2_lane *lane, const uint8_t *raw, uint8_t *y, uint8_t *uv,
    uint32_t row0, uint32_t row1)
{
	const struct hkdsp_isp2 *p = &k->p;
	uint8_t *const p0[3] = { lane->plane[0][0], lane->plane[0][1], lane->plane[0][2] };
	uint8_t *const p1[3] = { lane->plane[1][0], lane->plane[1][1], lane->plane[1][2] };

	lane->ly = -1;                          /* (the tables are the last call's) */
	for (uint32_t row = row0 & ~1u; row < row1; row += 2) {
		int second = row + 1 < p->out_height;

		render_row(k, lane, raw, row, p0);
		if (second) {
			render_row(k, lane, raw, row + 1, p1);
		}
		hkisp_nv12((const uint8_t *const *)p0, (const uint8_t *const *)(second ? p1 : p0), p->out_width,
		    y + (size_t)row * p->y_stride, second ? y + (size_t)(row + 1) * p->y_stride : NULL,
		    uv + (size_t)(row >> 1) * p->uv_stride, k->video, k->scalar);
	}
}
