/*
 * fb_compose=1 (iokit/Kernel/MiniFBCompose.h, 2026-12-21): two whole-display layers put on the panel in one pass,
 * layer 1 (CoreAnimation's frame) over layer 0 (an application's CAMetalLayer), each panel row written once and layer 1
 * blended only where it has something to show. The header is compiled as committed; the reference here is what
 * MiniIOMobileFramebuffer.cpp did with fb_layers_up=1 -- layer 0 scaled onto the panel, then layer 1 scaled and blended
 * over EVERY pixel of it (pixel_over(value, to[x])) -- written out plainly, pixel by pixel, from the same arithmetic
 * (blend(), sample_at(), pixel_over(), fbc_columns()).
 *
 *   fb_compose_test SCENARIO     (no argument: the list)
 */
#include "fakekernel.h"

#include "iokit/Kernel/MiniFBCompose.h"

/* ---- pixels ------------------------------------------------------------------------------------------------------------ */

static uint64_t rng = 0x9e3779b97f4a7c15ull;

static uint32_t
rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (uint32_t) (rng >> 16);
}

/* a premultiplied pixel of alpha `a` (each colour at most a) */
static uint32_t
premul(uint32_t a)
{
	uint32_t r = a ? rnd() % (a + 1) : 0, g = a ? rnd() % (a + 1) : 0, b = a ? rnd() % (a + 1) : 0;

	return a << 24 | r << 16 | g << 8 | b;
}

struct layer {
	uint32_t w, h, stride;          /* stride in bytes (rows a little longer than the picture, as CoreAnimation's are) */
	uint8_t *pixels;
};

static struct layer
layer_new(uint32_t w, uint32_t h)
{
	struct layer l = { w, h, (w + 16) * 4, NULL };

	l.pixels = calloc((size_t) l.stride * h, 1);
	return l;
}

static uint32_t *
px(struct layer *l, uint32_t x, uint32_t y)
{
	return (uint32_t *) (l->pixels + (size_t) y * l->stride) + x;
}

/* layer 0: a game's picture -- opaque noise with smooth stretches, and here and there alpha under 255 (Unity's) */
static void
fill_game(struct layer *l)
{
	for (uint32_t y = 0; y < l->h; y++) {
		for (uint32_t x = 0; x < l->w; x++) {
			uint32_t v = rnd() % 4 == 0 ? premul(255) : (x / 7 * 0x030201u + y / 5 * 0x010302u) & 0xffffffu;

			*px(l, x, y) = rnd() % 50 == 0 ? premul(rnd() % 256) : (v | 0xff000000u);
		}
	}
}

/* a rectangle of layer 1: premultiplied pixels of alpha 1..255, or all 255 */
static void
put_rect(struct layer *l, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, bool opaque)
{
	for (uint32_t y = y0; y < y1 && y < l->h; y++) {
		for (uint32_t x = x0; x < x1 && x < l->w; x++) {
			*px(l, x, y) = premul(opaque ? 255 : 1 + rnd() % 255);
		}
	}
}

/* ---- the reference: the two passes of fb_layers_up=1, pixel by pixel ---------------------------------------------- */

static uint32_t
sample_ref(const struct layer *l, const uint32_t *column, const uint16_t *weight, bool filter, int32_t y, int32_t ph,
    int32_t x)
{
	if (!filter) {
		uint32_t row = (uint32_t) ((int64_t) y * l->h / ph);

		return ((const uint32_t *) (l->pixels + (size_t) row * l->stride))[column[x]];
	}
	int64_t at = sample_at(y, l->h, ph);
	uint32_t row = (uint32_t) (at >> 8), wy = (uint32_t) (at & 255), c = column[x], wx = weight[x];
	const uint32_t *upper = (const uint32_t *) (l->pixels + (size_t) row * l->stride);
	const uint32_t *lower = (const uint32_t *) (l->pixels + (size_t) (row + 1) * l->stride);
	bool two = wy != 0 && row + 1 < l->h;
	uint32_t a = two ? (upper[c] == lower[c] ? upper[c] : blend(upper[c], lower[c], wy)) : upper[c];
	uint32_t b;

	if (wx == 0) {
		return a;
	}
	b = two ? (upper[c + 1] == lower[c + 1] ? upper[c + 1] : blend(upper[c + 1], lower[c + 1], wy)) : upper[c + 1];
	return a == b ? a : blend(a, b, wx);
}

/* ---- the one pass, as the driver's pairRows() does it ------------------------------------------------------------- */

struct pass {
	uint32_t pw, ph;
	uint32_t *column;
	uint16_t *weight;
	struct fbc_span *spans;
	uint32_t *mix;
	uint32_t *out, *ref;
	int rows[3];                    /* FBC_ROW_UNDER, _OVER, _TOP */
};

/* both: the reference into p->ref, the pass into p->out (poisoned first: every pixel must be written) */
static void
compose(struct pass *p, struct layer *l0, struct layer *l1, uint32_t pw, uint32_t ph, bool filter)
{
	memset(p, 0, sizeof(*p));
	p->pw = pw;
	p->ph = ph;
	p->column = calloc(pw, sizeof(uint32_t));
	p->weight = calloc(pw, sizeof(uint16_t));
	p->spans = calloc(l1->h, sizeof(struct fbc_span));
	p->mix = calloc(2 * (size_t) l0->w, sizeof(uint32_t));
	p->out = malloc((size_t) pw * ph * 4);
	p->ref = malloc((size_t) pw * ph * 4);
	fbc_columns(p->column, p->weight, 0, (int32_t) pw, 0, (int32_t) pw, 0, (int32_t) l0->w, filter);
	for (uint32_t y = 0; y < l1->h; y++) {
		p->spans[y] = fbc_scan_row(px(l1, 0, y), l1->w);
	}
	for (size_t i = 0; i < (size_t) pw * ph; i++) {
		p->out[i] = 0xdeadbeefu;
	}
	for (uint32_t y = 0; y < ph; y++) {
		int64_t at = filter ? sample_at(y, l0->h, ph) : ((int64_t) y * l0->h / ph) << 8;
		int done = fbc_pair_row(p->out + (size_t) y * pw, 0, (int32_t) pw, p->column, p->weight, filter, l0->pixels,
		    l0->stride, l1->pixels, l1->stride, l0->w, l0->h, at, p->spans, p->mix, p->mix + l0->w);

		p->rows[done]++;
		for (uint32_t x = 0; x < pw; x++) {
			uint32_t under = sample_ref(l0, p->column, p->weight, filter, (int32_t) y, (int32_t) ph, (int32_t) x);

			p->ref[(size_t) y * pw + x] = pixel_over(sample_ref(l1, p->column, p->weight, filter, (int32_t) y,
			    (int32_t) ph, (int32_t) x), under);
		}
	}
}

static unsigned
differences(const struct pass *p)
{
	unsigned n = 0;

	for (uint32_t y = 0; y < p->ph; y++) {
		for (uint32_t x = 0; x < p->pw; x++) {
			size_t i = (size_t) y * p->pw + x;

			if (p->out[i] != p->ref[i]) {
				if (n++ < 5) {
					fprintf(stderr, "  at %u,%u: %08x, the two passes give %08x\n", x, y, p->out[i], p->ref[i]);
				}
			}
		}
	}
	return n;
}

static void
pass_free(struct pass *p)
{
	free(p->column);
	free(p->weight);
	free(p->spans);
	free(p->mix);
	free(p->out);
	free(p->ref);
}

/* a game with CoreAnimation's frame over it: the dot, the home bar, a one-pixel speck at each edge, a see-through band */
static void
game_overlays(struct layer *l0, struct layer *l1)
{
	uint32_t w = l1->w, h = l1->h;

	fill_game(l0);
	put_rect(l1, w * 4 / 5, h / 3, w * 4 / 5 + w / 7, h / 3 + w / 7, false);       /* AssistiveTouch's dot */
	put_rect(l1, w * 3 / 10, h - h / 60, w * 7 / 10, h - h / 120, false);          /* the home indicator */
	put_rect(l1, 0, h / 2, 1, h / 2 + 1, false);                                    /* a speck at the left edge */
	put_rect(l1, w - 1, h / 2 + 3, w, h / 2 + 4, false);                            /* ... at the right edge */
	put_rect(l1, 0, 0, w, 1, false);                                                /* the first row all along */
	put_rect(l1, 0, h - 1, w, h, false);                                            /* the last */
}

static void
check_sizes(uint32_t w, uint32_t h, uint32_t pw, uint32_t ph, bool filter, bool real)
{
	struct layer l0 = layer_new(w, h), l1 = layer_new(w, h);
	struct pass p;
	unsigned n;

	game_overlays(&l0, &l1);
	if (!real) {
		for (int i = 0; i < 12; i++) {                                          /* and more, anywhere */
			uint32_t x = rnd() % w, y = rnd() % h;

			put_rect(&l1, x, y, x + 1 + rnd() % 9, y + 1 + rnd() % 5, rnd() % 3 == 0);
		}
		put_rect(&l1, 0, h / 4, w, h / 4 + 3, true);                            /* an opaque band */
	}
	compose(&p, &l0, &l1, pw, ph, filter);
	n = differences(&p);
	CHECK(n == 0, "%ux%u on %ux%u (%s): %u pixels differ from the two passes", w, h, pw, ph,
	    filter ? "bilinear" : "nearest", n);
	if (real) {
		/* (the dot and the home bar: a few rows with layer 1 over layer 0, the most of layer 0 alone) */
		CHECK(p.rows[FBC_ROW_OVER] > 0 && p.rows[FBC_ROW_UNDER] > (int) ph / 2, "rows: %d layer 0 alone, %d with layer 1 "
		    "over it, %d layer 1 alone", p.rows[FBC_ROW_UNDER], p.rows[FBC_ROW_OVER], p.rows[FBC_ROW_TOP]);
	} else {
		CHECK(p.rows[FBC_ROW_TOP] > 0, "the opaque band: no row of layer 1 alone");
	}
	pass_free(&p);
	free(l0.pixels);
	free(l1.pixels);
}

/* ---- the scenarios ----------------------------------------------------------------------------------------------------- */

/* fbc_scan_row(): the first and last pixel with any alpha, and "opaque" exactly when every alpha is 255 */
static void
scan_rows_as_counted(void)
{
	static uint32_t row[1200];

	for (int round = 0; round < 20000; round++) {
		uint32_t width = round < 10000 ? 1 + rnd() % 40 : 1 + rnd() % 1200, lo = width, hi = 0;
		bool all = true;
		int kind = (int) (rnd() % 6);
		struct fbc_span s;

		for (uint32_t x = 0; x < width; x++) {
			uint32_t a = kind == 0 ? 0 : kind == 1 ? 255 : kind == 2 ? (rnd() % 97 == 0 ? 1 + rnd() % 255 : 0) :
			    kind == 3 ? (x == width - 1 || x == 0 ? 1 + rnd() % 255 : 0) : kind == 4 ? (rnd() % 1000 ? 255 : 254) :
			    rnd() % 256;

			row[x] = a << 24 | (rnd() & 0xffffff);          /* (colour under alpha 0 too: only alpha counts) */
			if (a != 0) {
				lo = x < lo ? x : lo;
				hi = x + 1;
			}
			all = all && a == 255;
		}
		s = fbc_scan_row(row, width);
		if (lo >= hi) {
			CHECK(s.lo >= s.hi && !s.opaque, "width %u, nothing to show: [%u, %u) opaque %u", width, s.lo, s.hi, s.opaque);
		} else {
			CHECK(s.lo == lo && s.hi == hi, "width %u: [%u, %u), counted [%u, %u)", width, s.lo, s.hi, lo, hi);
		}
		CHECK(!!s.opaque == all, "width %u: opaque %u, counted %d", width, s.opaque, all);
		if (fake_failures > 5) {
			return;
		}
	}
}

/* fbc_reach(): exactly the panel columns whose pixels take a source column of [lo, hi) */
static void
reach_as_counted(void)
{
	static const uint32_t sizes[][2] = { { 1125, 1080 }, { 75, 72 }, { 40, 97 }, { 1080, 1080 }, { 7, 3 }, { 1, 5 } };

	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		for (int f = 0; f < 2; f++) {
			uint32_t sw = sizes[i][0], pw = sizes[i][1];
			uint32_t *column = calloc(pw, sizeof(uint32_t));
			uint16_t *weight = calloc(pw, sizeof(uint16_t));

			fbc_columns(column, weight, 0, (int32_t) pw, 0, (int32_t) pw, 0, (int32_t) sw, f != 0);
			for (int round = 0; round < 3000; round++) {
				uint32_t lo = rnd() % sw, hi = lo + 1 + rnd() % (sw - lo);
				int32_t x0, x1, first = -1, last = -1;

				for (uint32_t x = 0; x < pw; x++) {
					uint32_t c = column[x];
					bool takes = (c >= lo && c < hi) || (f && weight[x] != 0 && c + 1 >= lo && c + 1 < hi);

					if (takes) {
						first = first < 0 ? (int32_t) x : first;
						CHECK(last < 0 || last == (int32_t) x - 1, "%u on %u: the columns taking [%u, %u) are not one stretch",
						    sw, pw, lo, hi);
						last = (int32_t) x;
					}
				}
				fbc_reach(column, 0, (int32_t) pw, lo, hi, f != 0, &x0, &x1);
				if (first < 0) {
					CHECK(x0 >= x1 || f, "%u on %u (%s): [%u, %u) reaches no column, fbc_reach says [%d, %d)", sw, pw,
					    f ? "bilinear" : "nearest", lo, hi, x0, x1);
				} else {
					/* (bilinear: a column next to the stretch whose second sample has weight 0 may be in: harmless) */
					CHECK(x0 <= first && x1 >= last + 1 && x0 >= first - 1 && x1 <= last + 2, "%u on %u (%s): [%u, %u) "
					    "is panel [%d, %d], fbc_reach says [%d, %d)", sw, pw, f ? "bilinear" : "nearest", lo, hi, first,
					    last, x0, x1);
					if (!f) {
						CHECK(x0 == first && x1 == last + 1, "nearest %u on %u: [%u, %u) is [%d, %d], fbc_reach [%d, %d)",
						    sw, pw, lo, hi, first, last, x0, x1);
					}
				}
				if (fake_failures > 5) {
					break;
				}
			}
			free(column);
			free(weight);
		}
	}
}

/* the phone's sizes, bilinear: the iPhone X's 1125 x 2436 on the K40's 1080 x 2400 */
static void
phone_bilinear_as_two_passes(void)
{
	check_sizes(1125, 2436, 1080, 2400, true, true);
}

/* ... nearest neighbour (fb_filter=0, the daily line's) */
static void
phone_nearest_as_two_passes(void)
{
	check_sizes(1125, 2436, 1080, 2400, false, true);
}

/* smaller pictures and more overlays, every way of scaling */
static void
small_as_two_passes(void)
{
	static const uint32_t sizes[][4] = { { 75, 162, 72, 160 }, { 75, 162, 75, 162 }, { 40, 60, 97, 131 }, { 33, 47, 16, 20 },
	    { 9, 9, 3, 4 } };

	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		for (int round = 0; round < 40; round++) {
			check_sizes(sizes[i][0], sizes[i][1], sizes[i][2], sizes[i][3], round % 2 == 0, false);
			if (fake_failures != 0) {
				return;
			}
		}
	}
}

/* nothing in layer 1: every row is layer 0's alone, exactly as one layer scaled */
static void
empty_layer1_is_layer0(void)
{
	struct layer l0 = layer_new(75, 162), l1 = layer_new(75, 162);
	struct pass p;

	fill_game(&l0);
	compose(&p, &l0, &l1, 72, 160, true);
	CHECK(differences(&p) == 0, "differs");
	CHECK(p.rows[FBC_ROW_UNDER] == 160 && p.rows[FBC_ROW_OVER] == 0 && p.rows[FBC_ROW_TOP] == 0, "rows %d %d %d",
	    p.rows[FBC_ROW_UNDER], p.rows[FBC_ROW_OVER], p.rows[FBC_ROW_TOP]);
	pass_free(&p);
	free(l0.pixels);
	free(l1.pixels);
}

/*
 * A speck alone in source row 80 of layer 1: the panel rows that take that row -- panel row 79 only as the LOWER of its
 * two (162 rows on 160: rows 79 and 80, 254 of 256 of the lower) -- have layer 1 over layer 0, and no other row.
 */
static void
speck_in_the_next_row_counts(void)
{
	struct layer l0 = layer_new(75, 162), l1 = layer_new(75, 162);
	struct pass p;
	int expected = 0, as_lower = 0;

	fill_game(&l0);
	*px(&l1, 40, 80) = 0xff102030u;
	for (int32_t y = 0; y < 160; y++) {
		int64_t at = sample_at(y, 162, 160);
		uint32_t row = (uint32_t) (at >> 8);
		bool lower = (at & 255) != 0 && row + 1 == 80;

		expected += row == 80 || lower;
		as_lower += lower && row != 80;
	}
	compose(&p, &l0, &l1, 72, 160, true);
	CHECK(differences(&p) == 0, "differs");
	CHECK(as_lower > 0, "(the test: no panel row takes source row 80 as the lower one)");
	CHECK(p.rows[FBC_ROW_OVER] == expected, "%d rows with layer 1 over layer 0, %d take source row 80",
	    p.rows[FBC_ROW_OVER], expected);
	pass_free(&p);
	free(l0.pixels);
	free(l1.pixels);
}

/* layer 1 opaque all over: every row is layer 1's alone, and layer 0 is not even read (here: not there at all) */
static void
opaque_layer1_alone(void)
{
	struct layer l0 = layer_new(75, 162), l1 = layer_new(75, 162);
	struct pass p;
	uint32_t *again = malloc(72 * 4);

	fill_game(&l0);
	put_rect(&l1, 0, 0, 75, 162, true);
	compose(&p, &l0, &l1, 72, 160, true);
	CHECK(differences(&p) == 0, "differs");
	CHECK(p.rows[FBC_ROW_TOP] == 160, "%d rows of layer 1 alone of 160", p.rows[FBC_ROW_TOP]);
	for (uint32_t y = 0; y < 160; y++) {
		int done = fbc_pair_row(again, 0, 72, p.column, p.weight, true, NULL, 0, l1.pixels, l1.stride, 75, 162,
		    sample_at(y, 162, 160), p.spans, p.mix, p.mix + 75);

		CHECK(done == FBC_ROW_TOP && memcmp(again, p.ref + (size_t) y * 72, 72 * 4) == 0, "row %u without layer 0", y);
	}
	free(again);
	pass_free(&p);
	free(l0.pixels);
	free(l1.pixels);
}

/* A frame that shows nothing is black, whichever way iOS says so; the old rule knew one of them (issue 20). */
static void
a_frame_without_layers_is_black(void)
{
	/* (layer 0 set to none: both rules) */
	CHECK(fb_starts_black(false, true, false, 1, 0, 0) && fb_starts_black(true, true, false, 1, 0, 0), "layer 0 set to none");
	/* (the layers cleared, none set, as iOS goes dark) */
	CHECK(!fb_starts_black(false, true, false, 0, 0, 0), "the old rule knows this one already");
	CHECK(fb_starts_black(true, true, false, 0, 0, 0), "the layers cleared");
	/* (layer 1 alone set to none) */
	CHECK(fb_starts_black(true, true, false, 2, 0, 0), "layer 1 set to none, no other there");
	/* (a surface named that is gone: nothing can be drawn) */
	CHECK(!fb_starts_black(false, true, false, 1, 1, 0) && fb_starts_black(true, true, false, 1, 1, 0), "the surface is gone");
	/* (a layer there is drawn as ever, and nothing wiped first) */
	for (uint32_t there = 1; there < 16; there++) {
		CHECK(!fb_starts_black(true, true, false, there, there, there) && !fb_starts_black(false, true, false, there, there, there), "layers %#x wiped", there);
	}
	CHECK(!fb_starts_black(true, true, false, 0, 1, 1), "a layer kept from the swap before");
	/* (every frame so far scanned out of its surface, none put together here: the K40 from its first frame on) */
	CHECK(fb_starts_black(true, false, true, 0, 0, 0), "after frames that were all scanned out");
	CHECK(!fb_starts_black(false, false, true, 1, 0, 0), "the old rule wipes here already");
	CHECK(!fb_starts_black(true, false, true, 1, 1, 1), "a layer there, after such frames, wiped");
	/* (no picture yet: the kernel's text stays) */
	CHECK(!fb_starts_black(true, false, false, 0, 0, 0) && !fb_starts_black(false, false, false, 1, 0, 0), "the boot's text wiped");
}

static const struct fake_scenario scenarios[] = {
	{ "scan_rows_as_counted", scan_rows_as_counted },
	{ "reach_as_counted", reach_as_counted },
	{ "phone_bilinear_as_two_passes", phone_bilinear_as_two_passes },
	{ "phone_nearest_as_two_passes", phone_nearest_as_two_passes },
	{ "small_as_two_passes", small_as_two_passes },
	{ "empty_layer1_is_layer0", empty_layer1_is_layer0 },
	{ "speck_in_the_next_row_counts", speck_in_the_next_row_counts },
	{ "opaque_layer1_alone", opaque_layer1_alone },
	{ "a_frame_without_layers_is_black", a_frame_without_layers_is_black },
};
FAKE_MAIN(scenarios)
