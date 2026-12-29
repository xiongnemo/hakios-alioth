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

/* SWAP_QUEUE (two) plus one already returned early but not yet latched.
 * Never infer membership from contiguous IDs. A cancelled ID, a staged
 * swap or a timed-out enqueue can leave holes between two direct swaps. */
#define FBW_PENDING 3
struct fbw_flight {
	uint32_t queued[FBW_PENDING];
	bool failed;
};

static inline bool
fbw_has(const struct fbw_flight *f, uint32_t id)
{
	for (unsigned i = 0; i < FBW_PENDING; i++) if (id && f->queued[i] == id) return true;
	return false;
}

static inline void
fbw_queue(struct fbw_flight *f, uint32_t id, bool direct)
{
	if (direct && id && !f->failed && !fbw_has(f, id)) {
		for (unsigned i = 0; i < FBW_PENDING; i++) {
			if (!f->queued[i]) {
				f->queued[i] = id;
				break;
			}
		}
	}
}

static inline void
fbw_remove(struct fbw_flight *f, uint32_t id)
{
	for (unsigned i = 0; i < FBW_PENDING; i++) if (f->queued[i] == id) f->queued[i] = 0;
}

/* No more flips until reboot. Only the last confirmed surface and the
 * one that could still latch are in doubt, not any later queued requests. */
static inline void
fbw_failed(struct fbw_flight *f, uint32_t possible)
{
	f->failed = true;
	f->queued[0] = possible;
	for (unsigned i = 1; i < FBW_PENDING; i++) f->queued[i] = 0;
}

static inline enum fbw_reply
fbw_answer(uint32_t panel, const struct fbw_flight *f, uint32_t id, uint32_t flags, bool timed_out)
{
	if (!id || (flags & ~(FBW_NOWAIT | FBW_SHOWN))) return FBW_DONE;
	if (id == panel) {
		if ((flags & FBW_SHOWN) && !f->failed) return FBW_DONE;
	} else if (!fbw_has(f, id)) {
		return FBW_DONE;
	}
	if (timed_out) return FBW_EXPIRED;
	return (f->failed || (flags & FBW_NOWAIT)) ? FBW_BUSY : FBW_SLEEP;
}

static inline bool
fbw_reject(uint64_t blocked, uint32_t sid)
{
	return sid && (sid == (uint32_t)blocked || sid == (uint32_t)(blocked >> 32));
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
