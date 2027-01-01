/* K40, 20F66. One operation on two IOSurfaces already selected by the
 * screen recorder. No access to a panel or to an application layer. */
#ifndef HAKIOS_REPLAY_SCALE_H
#define HAKIOS_REPLAY_SCALE_H
#include <stdint.h>
#include <stddef.h>

#define RP_BGRA 0x42475241u
#define RP_420F 0x34323066u
#define RP_420V 0x34323076u

enum rp_result {
	RP_OK, RP_PROTECTED, RP_REQUEST, RP_FORMAT, RP_RATE, RP_BUSY, RP_NO_DRIVER,
	RP_PIPELINE, RP_IMPORT, RP_ENCODE, RP_FENCE, RP_EXCEPTION, RP_WARMING, RP_MAX
};

struct rp_image {
	void *surface;
	size_t w, h, planes;
	uint32_t id, format;
	uint64_t protection;
};

struct rp_pair {
	struct rp_image in, out;
	unsigned rotation;
};

static inline enum rp_result
rp_plan(const struct rp_pair *pair, unsigned remap, const void *rect, const void *stats, float scale)
{
	const struct rp_image *a = &pair->in, *b = &pair->out;
	unsigned r = pair->rotation;
	if (a->protection || b->protection) return RP_PROTECTED;
	if (!a->surface || !b->surface || !a->id || !b->id || a->id == b->id ||
	    a->surface == b->surface || remap || rect || stats || scale != 1 ||
	    (r != 0 && r != 3 && r != 4 && r != 7)) return RP_REQUEST;
	if (!a->w || !a->h || !b->w || !b->h || a->w > 4096 || a->h > 4096 ||
	    b->w > 4096 || b->h > 4096 || a->planes || a->format != RP_BGRA) return RP_FORMAT;
	if (b->format == RP_BGRA && !b->planes) return RP_OK;
	if ((b->format == RP_420F || b->format == RP_420V) && b->planes == 2 &&
	    ((b->w | b->h) & 1) == 0) return RP_OK;
	return RP_FORMAT;
}

/* No catch-up after a missed deadline. An unsuccessful attempt also costs
 * a slot, so failing to import a surface cannot spin at the display rate. */
static inline int
rp_due(uint64_t previous, uint64_t now, uint64_t ticks)
{
	return !previous || (now >= previous && now - previous >= ticks);
}

/* A capture that stopped, suspended, produced a sample/clear, or handed
 * back a native error can't have its old first-sample timer fire later. */
struct rp_watch {
	uintptr_t controller;
	uint64_t serial;
};

static inline uint64_t
rp_start(struct rp_watch *w, uintptr_t owner)
{
	w->controller = owner;
	return ++w->serial;
}

static inline int
rp_end(struct rp_watch *w, uintptr_t owner, uint64_t ticket)
{
	if (!owner || owner != w->controller || (ticket && ticket != w->serial)) return 0;
	w->controller = 0;
	return 1;
}
#endif
