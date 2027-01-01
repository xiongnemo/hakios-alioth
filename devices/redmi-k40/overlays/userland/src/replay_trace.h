/*
 * 20F66 K40 virtual display diagnostics. Included only by inject_replay.c.
 * Observe the native callbacks, never retain a sample, map a surface, change
 * a flag, or manufacture a successful return. No code or class table writes
 * in the shared cache. Unsupported layouts keep their original callbacks.
 */
#include <stdint.h>
#include <stdatomic.h>

typedef uintptr_t Word;
typedef int32_t Status;
#define RECT_ARGS double a, double b, double c, double d, double e, double f, double g, double h
#define RECTS a, b, c, d, e, f, g, h
typedef Status (*Acquire)(void *, Word, Word, Word, uint32_t *, void **, double, double);
typedef Status (*Relinquish)(void *, Word, Word, Word);
typedef Status (*Submit)(void *, Word, Word, Word, uint64_t, Word, RECT_ARGS);
typedef Status (*Process)(void *, void *, uint64_t, Word, void *, RECT_ARGS);
typedef Status (*Push)(void *, void *, Word, RECT_ARGS);
typedef int (*Veto)(void *);

struct endpoint {
	Acquire acquire;
	Submit submit;
	Relinquish relinquish;
	atomic_uint rel, status2bc, other, rel_status, rel_failed;
	atomic_uint actual_w, actual_h, actual_fmt, valid;
	atomic_uint asks, acquired, unavailable, empty, width, height;
	atomic_uint calls, picture, clear, failed, reserved, zero_ts, back_ts;
	atomic_int aq_err, error;
	_Atomic uint64_t last;
};
static struct endpoint ep;
static Process process;
static Push push;
static Veto veto;
static struct {
	atomic_uint inactive, unplugged, paused, silent, unobserved, bad_arg, unknown_surface;
	atomic_uint proc, no_image, accepted, rejected, attachment, not_running;
	atomic_uint fmt, expected, dst, mismatch, conversion, width, height, codec;
	atomic_uint sink_asked, sink_drop, sink_push, sink_null, no_callback;
	atomic_uint no_buffer, no_surface, sink_failed;
	atomic_uint samples, empty_sample, cleared, errors, starts;
	atomic_int proc_err, delegate_err;
} counts;
#define bump(x) ((void)atomic_fetch_add_explicit(&(x), 1, memory_order_relaxed))

static unsigned
dimension(double v)
{
	return v > 0 && v <= 65536 ? (unsigned)v : 0;
}

static int local_port;
static void observe_writeback(void *);

/* Count callbacks even when a delayed dispatch timer covers more than
 * one second. The running submit count remains independent of this rate. */
static unsigned
submit_rate(unsigned calls, uint64_t ns)
{
	return ns ? (unsigned)((calls * UINT64_C(1000000000) + ns / 2) / ns) : 0;
}

/* 20F66 srel carries the sender's status in w3. SwapCancel and a failed
 * surface lookup in SwapEnd both send 0xe00002bc. Do not call it a count
 * of cancellations, or confuse it with the result of returning the loan. */
static Status
trace_relinquish(void *obj, Word sid, Word cookie, Word status)
{
	bump(ep.rel);
	ep.rel_status = (uint32_t)status;
	if ((uint32_t)status == 0xe00002bcu) {
		bump(ep.status2bc);
	} else if ((uint32_t)status) {
		bump(ep.other);
	}
	Status r = ep.relinquish(obj, sid, cookie, status);
	if (r) {
		bump(ep.rel_failed);
	}
	return r;
}

static void
watch_relinquish(Word *methods, Word expected)
{
	if (local_port && expected && methods[15] == expected) {
		ep.relinquish = (Relinquish)expected;
		methods[15] = (Word)trace_relinquish;
	}
}

static Status
trace_acquire(void *obj, Word opt, Word t, Word flag, uint32_t *sid, void **surface, double w, double h)
{
	bump(ep.asks);
	ep.width = dimension(w);
	ep.height = dimension(h);
	Status r = ep.acquire(obj, opt, t, flag, sid, surface, w, h);
	if (r) {
		bump(ep.unavailable);
		ep.aq_err = r;
	} else if (sid && surface) {
		/* 20F66: only the checked local acquire returns a retained
		 * CVPixelBuffer through x5. Remote x5 is an opaque refcon. */
		if (*sid) {
			bump(ep.acquired);
			if (local_port && *surface) {
				observe_writeback(*surface);
			}
		} else {
			bump(ep.empty);
		}
	}
	return r;
}

static void observe_processor(void *, void *, uint64_t);
static void observe_sink(void *, void *);
static unsigned local_state(void *, int *);
static _Thread_local unsigned forwarded;

static Status
trace_submit(void *obj, Word reserved, Word surface, Word swap, uint64_t t, Word flags, RECT_ARGS)
{
	unsigned before = forwarded;
	int linked = 0;
	unsigned state = local_port ? local_state(obj, &linked) : 0;

	bump(ep.calls);
	if ((uint32_t)surface) {
		bump(ep.picture);
	} else {
		bump(ep.clear);
	}
	if ((uint32_t)reserved) {
		bump(ep.reserved);
	}
	uint64_t old = atomic_exchange(&ep.last, t);
	if (!t) {
		bump(ep.zero_ts);
	} else if (old && t <= old) {
		bump(ep.back_ts);
	}
	Status r = ep.submit(obj, reserved, surface, swap, t, flags, RECTS);
	if (r) {
		bump(ep.failed);
		ep.error = r;
	}
	/* 20F66 calls submitPixelBuffer synchronously under the local lock.
	 * A return of zero can also mean no processor was called. State is
	 * sampled just before submit, so keep unmatched cases separate. */
	if (local_port && before == forwarded) {
		if (linked < 0) {
			bump(counts.unobserved);
		} else if (!r) {
			bump(counts.silent);
			if (!state) {
				bump(counts.inactive);
			} else if (!linked) {
				bump(counts.unplugged);
			} else if (state != 2) {
				bump(counts.paused);
			}
		} else if (r == -12070 && (uint32_t)reserved) {
			bump(counts.bad_arg);
		} else if (r == -12070 && (uint32_t)surface && linked == 1) {
			bump(counts.unknown_surface);
		}
	}
	return r;
}

static Status
trace_process(void *obj, void *pixel, uint64_t time, Word flags, void *extra, RECT_ARGS)
{
	forwarded++;
	bump(counts.proc);
	if (!pixel) {
		bump(counts.no_image);
	}
	Status r = process(obj, pixel, time, flags, extra, RECTS);
	if (r) {
		bump(counts.rejected);
		counts.proc_err = r;
		if (r == -12070) {
			bump(counts.attachment);
		} else if (r == -12072) {
			bump(counts.not_running);
		}
	} else {
		bump(counts.accepted);
		observe_processor(obj, pixel, time);
	}
	return r;
}

static int
trace_veto(void *obj)
{
	bump(counts.sink_asked);
	int r = veto(obj);
	if (r) {
		bump(counts.sink_drop);
	}
	return r;
}

static Status
trace_push(void *obj, void *sample, Word flags, RECT_ARGS)
{
	bump(counts.sink_push);
	if (!sample) {
		bump(counts.sink_null);
	}
	observe_sink(obj, sample);
	Status r = push(obj, sample, flags, RECTS);
	if (r) {
		bump(counts.sink_failed);
	}
	return r;
}

/* Three-word CMBaseObject table. The immutable class follows a separate
 * pointer. Publish private copies once, only on instances of the exact
 * expected type. Never change another observer's callbacks. */
struct table { Word reserved, base; Word *methods; };
struct observer { struct table *stock, copy; Word methods[19]; };
static int
attach(struct observer *observer, _Atomic(struct table *) *slot)
{
	struct table *old = observer->stock;
	return atomic_compare_exchange_strong(slot, &old, &observer->copy) || old == &observer->copy;
}

#undef RECT_ARGS
#undef RECTS
