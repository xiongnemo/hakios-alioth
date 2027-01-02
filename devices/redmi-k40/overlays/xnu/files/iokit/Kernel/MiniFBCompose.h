/*
 * The pixel arithmetic of MiniIOMobileFramebuffer.cpp -- two pixels mixed, where a panel pixel falls in a surface, one
 * premultiplied pixel over another -- and (the K40's, 2026-12-21, boot-arg fb_compose=1) two layers of the display's
 * size put on the panel in ONE pass: layer 1 (CoreAnimation's own frame) over layer 0 (an application's CAMetalLayer that
 * CoreAnimation hands the display as a layer of its own), blended only where layer 1 has something to show.
 *
 * Pure functions on rows of 32-bit pixels (B G R A in memory, premultiplied): no kernel and no state, so that
 * devices/redmi-k40/hosttests/fb_compose_test.c can check them on the PC against the plain per-pixel composition. The
 * includer provides uint8_t ... uint64_t, int32_t, int64_t, size_t, bool and memcpy.
 */
#ifndef MINI_FB_COMPOSE_H
#define MINI_FB_COMPOSE_H

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w) & 0xff00ff00;

	return rb | ga;
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * One premultiplied pixel over another (source over, as CoreAnimation means its layers). A layer above another --
 * CoreAnimation's frame over an application's CAMetalLayer, which it hands the display as a layer of its own and leaves
 * a transparent hole for (2026-11-08) -- was copied over it, and the hole showed black.
 */
static inline uint32_t
pixel_over(uint32_t s, uint32_t d)
{
	uint32_t ia = 255 - (s >> 24), rb, ag;

	if (ia == 0) {
		return s;
	}
	if (ia == 255) {
		return d;               /* (alpha 0: nothing of it) */
	}
	rb = (d & 0x00ff00ff) * ia;
	ag = ((d >> 8) & 0x00ff00ff) * ia;
	rb = ((rb + 0x00800080 + ((rb >> 8) & 0x00ff00ff)) >> 8) & 0x00ff00ff;
	ag = (ag + 0x00800080 + ((ag >> 8) & 0x00ff00ff)) & 0xff00ff00;
	return s + (rb | ag);
}

/*
 * Which column of a source row each panel column [cx0, cx1) takes (the panel's [px0, px1) showing `sw` source columns
 * from `sx` on): with `filter` (bilinear) the column from sx on and, in `weight`, how much of the one after it, of 256 (0
 * at the last); without, the column itself (sx included), nearest neighbour. `column` never goes down along a row.
 */
static inline void
fbc_columns(uint32_t * column, uint16_t * weight, int32_t cx0, int32_t cx1, int32_t px0, int32_t px1, int32_t sx, int32_t sw,
    bool filter)
{
	for (int32_t x = cx0; x < cx1; x++) {
		if (filter) {
			int64_t at = sample_at(x - px0, sw, px1 - px0);

			column[x] = (uint32_t) (at >> 8);               /* (in the blended row: from sx on) */
			weight[x] = (uint16_t) (column[x] + 1 < (uint32_t) sw ? at & 255 : 0);
		} else {
			column[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
		}
	}
}

/* ---- fb_compose=1: two whole-display layers in one pass ------------------------------------------------------------- */

#define FBC_ALPHA       0xff000000u
#define FBC_ALPHA2      0xff000000ff000000ull

/* What a row of layer 1 has to show: every pixel of it whose alpha is not 0 lies in [lo, hi) (lo == hi: none). */
struct fbc_span {
	uint16_t lo, hi;
	uint16_t opaque;                /* every pixel of the row has alpha 255 (then lo = 0 and hi = the width) */
	uint16_t unused;
};

/*
 * A row of `width` pixels (width < 65536) looked over: from the left to its first pixel with any alpha, from the right
 * to its last, eight pixels a step while none has any; a row with something everywhere is also read for opacity. Most
 * rows of CoreAnimation's frame over a game are transparent all along: 4.5 KB read and nothing found.
 */
static inline struct fbc_span
fbc_scan_row(const uint32_t * row, uint32_t width)
{
	struct fbc_span s = { 0, 0, 0, 0 };
	uint32_t lo = 0, hi = width;
	uint64_t q[4];

	while (lo + 8 <= width) {
		memcpy(q, row + lo, sizeof(q));
		if (((q[0] | q[1] | q[2] | q[3]) & FBC_ALPHA2) != 0) {
			break;
		}
		lo += 8;
	}
	while (lo < width && (row[lo] & FBC_ALPHA) == 0) {
		lo++;
	}
	if (lo == width) {
		return s;
	}
	/* (row[lo] has alpha: the blocks from the right stop short of it, and so does the last loop) */
	while (hi >= lo + 9) {
		memcpy(q, row + hi - 8, sizeof(q));
		if (((q[0] | q[1] | q[2] | q[3]) & FBC_ALPHA2) != 0) {
			break;
		}
		hi -= 8;
	}
	while ((row[hi - 1] & FBC_ALPHA) == 0) {
		hi--;
	}
	s.lo = (uint16_t) lo;
	s.hi = (uint16_t) hi;
	if (lo == 0 && hi == width) {
		uint32_t all = FBC_ALPHA;

		for (uint32_t x = 0; x < width; x++) {
			all &= row[x];
		}
		s.opaque = (all & FBC_ALPHA) == FBC_ALPHA;
	}
	return s;
}

/*
 * The panel columns [*x0, *x1) of [cx0, cx1) whose pixels take anything of source columns [lo, hi) (lo < hi): a panel
 * pixel takes its column and, with `filter`, the one after it. Outside them a panel pixel of layer 1 is made of pixels
 * of alpha 0 only, which over layer 0 leave it as it is (pixel_over()).
 */
static inline void
fbc_reach(const uint32_t * column, int32_t cx0, int32_t cx1, uint32_t lo, uint32_t hi, bool filter, int32_t * x0, int32_t * x1)
{
	uint32_t r = filter ? 1 : 0;
	int32_t a = cx0, b = cx1;

	while (a < b) {                 /* the first x with column[x] + r >= lo */
		int32_t m = a + (b - a) / 2;

		if (column[m] + r >= lo) {
			b = m;
		} else {
			a = m + 1;
		}
	}
	*x0 = a;
	b = cx1;
	while (a < b) {                 /* ... and from there the first with column[x] >= hi */
		int32_t m = a + (b - a) / 2;

		if (column[m] >= hi) {
			b = m;
		} else {
			a = m + 1;
		}
	}
	*x1 = a;
}

/*
 * A source row as a panel row samples it: with `two` (bilinear, the panel row falling between source rows `row` and
 * row + 1) the two mixed, `w` of 256 of the lower, over columns [c0, c1] into `mix`; else the row itself.
 */
static inline const uint32_t *
fbc_source_row(const uint8_t * pixels, uint32_t stride, uint32_t row, uint32_t w, bool two, uint32_t c0, uint32_t c1,
    uint32_t * mix)
{
	const uint32_t * upper = (const uint32_t *) (pixels + (size_t) row * stride), * lower;

	if (!two) {
		return upper;
	}
	lower = (const uint32_t *) (pixels + (size_t) (row + 1) * stride);
	for (uint32_t c = c0; c <= c1; c++) {
		uint32_t a = upper[c], b = lower[c];

		mix[c] = a == b ? a : blend(a, b, w);           /* (most of a screen is the same as next to it) */
	}
	return mix;
}

/* Panel pixel x of a source row `from` (as fbc_columns() said; with `filter` mixed with the column after its own). */
static inline uint32_t
fbc_sample(const uint32_t * from, const uint32_t * column, const uint16_t * weight, bool filter, int32_t x)
{
	uint32_t c = column[x], a = from[c], w;

	if (!filter) {
		return a;
	}
	w = weight[x];
	return w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);
}

/* Panel pixels [x0, x1) of a source row, written into `to`. */
static inline void
fbc_row_out(uint32_t * __restrict to, int32_t x0, int32_t x1, const uint32_t * from, const uint32_t * __restrict column,
    const uint16_t * __restrict weight, bool filter)
{
	if (filter) {
		for (int32_t x = x0; x < x1; x++) {
			uint32_t c = column[x], w = weight[x], a = from[c];

			to[x] = w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);
		}
	} else {
		for (int32_t x = x0; x < x1; x++) {
			to[x] = from[column[x]];
		}
	}
}

/* what fbc_pair_row() did with a row */
#define FBC_ROW_UNDER   0               /* layer 0 alone: layer 1 has nothing there */
#define FBC_ROW_OVER    1               /* layer 1 over layer 0 in part of the row, layer 0 alone in the rest */
#define FBC_ROW_TOP     2               /* layer 1 alone: opaque all along */

/*
 * One panel row of two layers of the same size and place (sw x sh source pixels each, the same columns): layer 1 over
 * layer 0, every pixel of `to` written once with what it is to show and never read -- the panel's memory is mapped
 * write-combined, through which a read is uncached (the 240 ms a frame of fb_layers_up=1, which read every pixel of
 * it back to blend over), and the panel may be sent that memory at any moment (fb_layers_up=1 drew layer 0 over the
 * whole of it first and layer 1 back over it a quarter of a second later: the overlays blinked).
 *   at       where the panel row falls among the source rows, in 256ths (sample_at(); nearest neighbour: the row << 8)
 *   spans    layer 1's rows (fbc_scan_row())
 *   mix0/1   room for a row of sw pixels each (with `filter`)
 */
static inline int
fbc_pair_row(uint32_t * __restrict to, int32_t cx0, int32_t cx1, const uint32_t * column, const uint16_t * weight,
    bool filter, const uint8_t * pixels0, uint32_t stride0, const uint8_t * pixels1, uint32_t stride1, uint32_t sw,
    uint32_t sh, int64_t at, const struct fbc_span * spans, uint32_t * mix0, uint32_t * mix1)
{
	uint32_t row = (uint32_t) (at >> 8), w = (uint32_t) (at & 255);
	bool two = filter && w != 0 && row + 1 < sh;
	struct fbc_span s = spans[row];
	uint32_t first, last, m0, m1;
	const uint32_t * f0, * f1;
	int32_t x0, x1, x;

	if (cx1 <= cx0) {
		return FBC_ROW_UNDER;
	}
	first = column[cx0];
	last = column[cx1 - 1];
	last += (filter && last + 1 < sw) ? 1 : 0;
	if (two) {
		const struct fbc_span * t = &spans[row + 1];

		if (t->lo < t->hi) {
			if (s.lo >= s.hi) {
				s.lo = t->lo;
				s.hi = t->hi;
			} else {
				s.lo = t->lo < s.lo ? t->lo : s.lo;
				s.hi = t->hi > s.hi ? t->hi : s.hi;
			}
		}
		s.opaque = s.opaque && t->opaque;
	}
	if (s.opaque) {
		f1 = fbc_source_row(pixels1, stride1, row, w, two, first, last, mix1);
		fbc_row_out(to, cx0, cx1, f1, column, weight, filter);
		return FBC_ROW_TOP;
	}
	f0 = fbc_source_row(pixels0, stride0, row, w, two, first, last, mix0);
	x0 = x1 = cx1;
	if (s.lo < s.hi) {
		fbc_reach(column, cx0, cx1, s.lo, s.hi, filter, &x0, &x1);
	}
	if (x0 >= x1) {
		fbc_row_out(to, cx0, cx1, f0, column, weight, filter);
		return FBC_ROW_UNDER;
	}
	m0 = column[x0];
	m1 = column[x1 - 1];
	m1 += (filter && m1 + 1 < sw) ? 1 : 0;
	f1 = fbc_source_row(pixels1, stride1, row, w, two, m0, m1, mix1);
	fbc_row_out(to, cx0, x0, f0, column, weight, filter);
	for (x = x0; x < x1; x++) {
		to[x] = pixel_over(fbc_sample(f1, column, weight, filter, x), fbc_sample(f0, column, weight, filter, x));
	}
	fbc_row_out(to, x1, cx1, f0, column, weight, filter);
	return FBC_ROW_OVER;
}

/*
 * Whether a frame that is put together here starts on black: it shows nothing. NAMED are the layers the swap names a surface
 * for, THERE those whose surface is still there, SET its SWAP_LAYERS_SET. Until 2027-01 only a swap that set layer 0 to none
 * counted. iOS going dark clears the layers instead (SWAP_LAYERS_CLEARED, none set): then the buffer went to the panel as it
 * was, which with direct scan-out is the boot logo, for no frame is ever drawn into it. With the panel asleep nobody sees
 * it; with panel_sleep=0 it is what a wake shows first (issue 20).
 *
 * Before the first picture of all nothing is wiped: the buffer holds the kernel's text then. DRAWN says that one was put
 * together here, SCANNED that one was scanned out of its own surface. The old rule knows only the first, and where every
 * frame is scanned out, from the first on, it never wiped anything (seen on the phone, 2027-01-02).
 */
static inline bool
fb_starts_black(bool blank_black, bool drawn, bool scanned, uint32_t set, uint32_t named, uint32_t there)
{
	return blank_black ? (drawn || scanned) && (named & there) == 0 : drawn && (set & 1) != 0 && named == 0;
}

#endif /* MINI_FB_COMPOSE_H */
