/* The K40's optional answer to SwapWait (selector 6). Includes no device state. */
#ifndef HAKIOS_MINI_FB_SWAP_H
#define HAKIOS_MINI_FB_SWAP_H

static inline bool
fbw_enabled(uint32_t mode, uint32_t async, bool direct, uint32_t slots, uint32_t width, uint32_t height,
    uint32_t rate, uint32_t published, uint64_t te_ns)
{
	return mode == 2 && async == 1 && direct && slots >= 3 && rate == 120 && published == 120 &&
	       te_ns >= 7800000 && te_ns <= 8800000 &&
	       ((width == 1125 && height == 2436) || (width == 1080 && height == 2400));
}

#define FBW_SHOWN  1u
#define FBW_NOWAIT 0x80000000u
#define FBW_MS     50u
enum fbw_reply { FBW_DONE, FBW_BUSY, FBW_SLEEP, FBW_EXPIRED };

/*
 * A shown query finishes at this flip. A retirement query needs a later one.
 * The first direct swap is pending even before any frame has retired. Keep
 * only recent requests in the same serial sequence as the last direct swap
 * queued. Do not infer a latch from the high-water mark of cancelled swaps.
 * The GPU reader guard is independent of this bounded scheduling hint.
 */
static inline enum fbw_reply
fbw_answer(uint32_t panel, uint32_t queued, uint32_t id, uint32_t flags, uint64_t age_us, bool timed_out)
{
	bool shown = (flags & FBW_SHOWN) != 0;
	uint32_t past = panel - id;

	if (!queued || !id || queued - id > 8u || (flags & ~(FBW_NOWAIT | FBW_SHOWN))) return FBW_DONE;
	if (panel && past < 0x80000000u && (shown || past != 0)) return FBW_DONE;
	if (timed_out || (shown && age_us > 100000)) return FBW_EXPIRED;
	return (flags & FBW_NOWAIT) ? FBW_BUSY : FBW_SLEEP;
}

/* Count consecutive confirmed flips. Distinct IDs alone do not show a rotation. */
struct fbw_turns {
	uint32_t a, b, c, frames, aba, abca;
};

static inline void
fbw_note(struct fbw_turns *t, uint32_t sid)
{
	if (!sid) {
		t->a = t->b = t->c = 0;
		return;
	}
	t->frames++;
	if (sid == t->b && sid != t->a) t->aba++;
	if (sid == t->c && sid != t->a && sid != t->b && t->a != t->b) t->abca++;
	t->c = t->b;
	t->b = t->a;
	t->a = sid;
}

#endif
