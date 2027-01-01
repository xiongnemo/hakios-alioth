/* Host checks for the native callback observers. Opaque identities only.
 * No media objects, surfaces, OS services, or runtime registration. */
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <string.h>
#include "../overlays/userland/src/replay_trace.h"

#define BOX_ARGS double a, double b, double c, double d, double e, double f, double g, double h
#define BOX -1.5, 2.25, 23.75, 17.125, -9.0, 6.5, 20.75, 3.0
#define WIDE ((Word)UINT64_C(0xabcde12300000000))
static int endpoint_id, processor_id, sink_id, image_id, extra_id;
static const Word flags = WIDE | 7;
static const uint64_t timestamp = UINT64_C(0xffeeddccbb000040);

static void
check_box(BOX_ARGS)
{
	const double expected[] = { BOX }, got[] = { a, b, c, d, e, f, g, h };
	for (unsigned i = 0; i < 8; i++) assert(got[i] == expected[i]);
}

/* Check exact argument identity including null output pointers. */
static struct {
	uint32_t *sid;
	void **surface;
	double width, height;
	Status status;
	unsigned calls;
} aq;

static Status
mock_acquire(void *obj, Word opt, Word t, Word flag, uint32_t *sid, void **surface, double w, double h)
{
	assert(obj == &endpoint_id && opt == (WIDE | 3) && t == timestamp && flag == flags);
	assert(sid == aq.sid && surface == aq.surface && w == aq.width && h == aq.height);
	aq.calls++;
	if (!aq.status && aq.calls == 2) {
		assert(!*sid && !*surface);
		*sid = 42;
		*surface = &image_id;
	}
	return aq.status;
}

static unsigned observed_acquires;

static void
observe_writeback(void *pixel)
{
	assert(local_port && pixel == &image_id);
	observed_acquires++;
}

static void
acquires(void)
{
	uint32_t sid = 0;
	void *surface = NULL;
	ep.acquire = mock_acquire;
	aq.width = 720.75;
	aq.height = 1558;
	aq.sid = &sid;
	aq.surface = &surface;
#define REQUEST() trace_acquire(&endpoint_id, WIDE | 3, timestamp, flags, \
    aq.sid, aq.surface, aq.width, aq.height)
	/* The original receives the caller's outputs directly. An error
	 * must not count a stale but nonempty pair as an acquisition. */
	local_port = 1;
	sid = 42;
	surface = &image_id;
	aq.status = -87;
	assert(REQUEST() == -87);
	assert(ep.aq_err == -87 && ep.unavailable == 1 && !ep.empty && !ep.acquired);
	assert(sid == 42 && surface == &image_id);
	aq.status = 0;
	sid = 0;
	surface = NULL;
	assert(REQUEST() == 0 && sid == 42 && surface == &image_id);
	assert(ep.width == 720 && ep.height == 1558 && ep.acquired == 1);
	assert(observed_acquires == 1);
	sid = 0;
	assert(REQUEST() == 0 && ep.empty == 1);
	sid = 42;
	surface = NULL;
	/* x5 is an optional refcon value. x4 carries the acquired ID. */
	assert(REQUEST() == 0 && ep.empty == 1 && ep.acquired == 2);
	aq.sid = NULL;
	assert(REQUEST() == 0);
	aq.surface = NULL;
	aq.sid = &sid;
	aq.width = -1;
	aq.height = 65537;
	assert(REQUEST() == 0 && !ep.width && !ep.height);
	assert(ep.asks == 6 && aq.calls == 6 && ep.acquired == 2 && ep.empty == 1 && ep.unavailable == 1);
	assert(!dimension(NAN) && !dimension(INFINITY) && !dimension(0) && dimension(65536) == 65536);
	assert(observed_acquires == 1);
	/* Successful remote reply with a non-zero opaque refcon. It is not
	 * a local CVPixelBuffer and must never go to observe_writeback. */
	local_port = 0;
	aq.surface = &surface;
	surface = &extra_id;
	assert(REQUEST() == 0 && ep.acquired == 3 && surface == &extra_id);
	assert(observed_acquires == 1);
#undef REQUEST
}

static Word release_status;
static unsigned releases;

static Status
mock_relinquish(void *obj, Word sid, Word cookie, Word status)
{
	assert(obj == &endpoint_id && sid == (WIDE | 42) && cookie == timestamp);
	assert(status == release_status);
	releases++;
	return releases == 3 ? -12070 : 0;
}

static void
returns(void)
{
	Word methods[19] = { [3] = (Word)trace_submit, [14] = (Word)trace_acquire,
	    [15] = (Word)mock_relinquish };
	/* Never attach to the remote slot or to a different implementation.
	 * The original acquire and submit observers must remain usable. */
	local_port = 0;
	watch_relinquish(methods, (Word)mock_relinquish);
	assert(!ep.relinquish && methods[15] == (Word)mock_relinquish);
	local_port = 1;
	watch_relinquish(methods, (Word)mock_relinquish + 1);
	assert(!ep.relinquish && methods[15] == (Word)mock_relinquish);
	assert(methods[3] == (Word)trace_submit && methods[14] == (Word)trace_acquire);
	watch_relinquish(methods, (Word)mock_relinquish);
	assert(ep.relinquish == mock_relinquish && methods[15] == (Word)trace_relinquish);
	Relinquish release = (Relinquish)methods[15];
#define RELEASE() release(&endpoint_id, WIDE | 42, timestamp, release_status)
	release_status = WIDE;
	assert(RELEASE() == 0 && !ep.status2bc && !ep.other);
	release_status = WIDE | 0xe00002bcu;
	assert(RELEASE() == 0 && ep.status2bc == 1 && ep.rel_status == 0xe00002bcu);
	release_status = WIDE | 0xe00002d8u;
	assert(RELEASE() == -12070 && ep.other == 1 && ep.rel_status == 0xe00002d8u);
	assert(releases == 3 && ep.rel == 3 && ep.rel_failed == 1 && !ep.calls);
#undef RELEASE
}

static void
rates(void)
{
	assert(submit_rate(1, 0) == 0);
	assert(submit_rate(0, 1000000000) == 0);
	assert(submit_rate(30, 1000000000) == 30);
	assert(submit_rate(45, 1500000000) == 30);
	assert(submit_rate(121, 1002000000) == 121);
}

enum route { Silent, Forward, OtherThread };
static struct {
	unsigned state, probes, submits, processes, observed;
	int linked;
	Word reserved, sid;
	uint64_t t;
	void *pixel;
	Status result;
	enum route route;
} path;

static unsigned
local_state(void *obj, int *linked)
{
	assert(obj == &endpoint_id);
	path.probes++;
	*linked = path.linked;
	return path.state;
}

static Status
mock_process(void *obj, void *pixel, uint64_t t, Word flag, void *extra, BOX_ARGS)
{
	assert(obj == &processor_id && pixel == path.pixel && extra == &extra_id);
	assert(t == path.t && flag == flags);
	check_box(a,b,c,d,e,f,g,h);
	path.processes++;
	return path.result;
}

static void
observe_processor(void *obj, void *pixel, uint64_t t)
{
	assert(obj == &processor_id && pixel == path.pixel && t == path.t);
	assert(!path.result && path.processes > path.observed);
	path.observed++;
}

static void *
independent_process(void *unused)
{
	assert(!unused && !forwarded);
	assert(trace_process(&processor_id, path.pixel, path.t, flags, &extra_id, BOX) == 0);
	assert(forwarded == 1);
	return NULL;
}

static Status
mock_submit(void *obj, Word reserved, Word sid, Word swap, uint64_t t, Word flag, BOX_ARGS)
{
	assert(obj == &endpoint_id && reserved == path.reserved && sid == path.sid);
	assert(swap == (WIDE | 17) && t == path.t && flag == flags);
	check_box(a,b,c,d,e,f,g,h);
	path.submits++;
	if (path.route == Forward)
		return trace_process(&processor_id, path.pixel, t, flag, &extra_id, BOX);
	if (path.route == OtherThread) {
		pthread_t worker;
		assert(!pthread_create(&worker, NULL, independent_process, NULL));
		assert(!pthread_join(worker, NULL));
	}
	return path.result;
}

static void
submit(enum route route, Word reserved, Word sid, uint64_t t, Status result)
{
	unsigned prior = path.submits;
	path.route = route;
	path.reserved = reserved;
	path.sid = sid;
	path.t = t;
	path.result = result;
	path.pixel = sid ? &image_id : NULL;
	assert(trace_submit(&endpoint_id, reserved, sid, WIDE | 17, t, flags, BOX) == result);
	assert(path.submits == prior + 1 && ep.calls == path.submits && ep.last == t);
}

static void
submissions(void)
{
	ep.submit = mock_submit;
	process = mock_process;
	local_port = 0;
	submit(Silent, 0, WIDE | 6, timestamp, 0);
	submit(Silent, 3, 0, timestamp, -12070);
	submit(Silent, 0, 1, timestamp - 1, 0);
	submit(Silent, WIDE, WIDE, 0, 0); /* low words zero, high bits forwarded intact */
	assert(ep.picture == 2 && ep.clear == 2 && ep.reserved == 1);
	assert(ep.zero_ts == 1 && ep.back_ts == 2 && ep.failed == 1 && ep.error == -12070);
	assert(!path.probes && !counts.silent && !counts.bad_arg);

	local_port = 1;
	submit(Silent, 0, 1, 1, 0);       /* inactive */
	path.state = 2;
	submit(Silent, 0, 1, 2, 0);       /* unplugged */
	path.linked = 1;
	path.state = 1;
	submit(Silent, 0, 1, 3, 0);       /* paused */
	path.state = 2;
	submit(Silent, 0, 1, 4, 0);       /* unexplained success */
	assert(counts.silent == 4 && counts.inactive == 1 && counts.unplugged == 1 && counts.paused == 1);
	submit(Silent, 1, 9, 5, -12070);
	submit(Silent, 0, 9, 6, -12070);
	submit(Silent, 0, 0, 7, -12070);
	path.linked = -1;                  /* foreign table, cannot infer lookup failure */
	submit(Silent, 0, 9, 8, -12070);
	submit(Silent, 0, 9, 9, -19);
	assert(counts.bad_arg == 1 && counts.unknown_surface == 1 && counts.silent == 4);
	assert(ep.error == -19 && ep.failed == 6 && !counts.proc);

	path.linked = 1;
	submit(Forward, 0, 9, timestamp, 0);
	submit(Forward, 0, 0, timestamp + 1, 0);
	submit(Forward, 0, 9, timestamp + 2, -12070);
	submit(Forward, 0, 9, timestamp + 3, -12072);
	submit(Forward, 0, 9, timestamp + 4, 17);
	assert(counts.silent == 4 && counts.bad_arg == 1 && counts.unknown_surface == 1);
	assert(counts.proc == 5 && counts.accepted == 2 && counts.rejected == 3 && counts.no_image == 1);
	assert(counts.attachment == 1 && counts.not_running == 1 && counts.proc_err == 17);
	assert(ep.failed == 9 && ep.error == 17 && path.observed == 2 && path.processes == 5);
	/* An unrelated callback cannot explain a silent local submission. */
	submit(OtherThread, 0, 9, timestamp + 5, 0);
	assert(forwarded == 5 && path.processes == 6 && path.observed == 3);
	assert(counts.proc == 6 && counts.silent == 5 && path.probes == 15);
	assert(ep.picture + ep.clear == ep.calls && ep.calls == 19);
	submit(Silent, WIDE, WIDE | 9, 77, -12070);
	submit(Silent, WIDE, WIDE, 78, -12070);
	assert(counts.bad_arg == 1 && counts.unknown_surface == 2);
	path.linked = -1;
	submit(Silent, 0, 9, 79, 0);
	assert(counts.silent == 5 && counts.unobserved == 3);
}

static unsigned sink_observed, pushes, vetoes;
static int decision;
static void *sample;
static Status push_result;

static int
mock_veto(void *obj)
{
	assert(obj == &sink_id);
	vetoes++;
	return decision;
}

static void
observe_sink(void *obj, void *input)
{
	assert(obj == &sink_id && input == sample);
	sink_observed++;
}

static Status
mock_push(void *obj, void *input, Word flag, BOX_ARGS)
{
	assert(obj == &sink_id && input == sample && flag == flags);
	check_box(a,b,c,d,e,f,g,h);
	pushes++;
	assert(pushes == sink_observed);
	return push_result;
}

static void
sinks(void)
{
	veto = mock_veto;
	push = mock_push;
	assert(trace_veto(&sink_id) == 0);
	decision = -3;
	assert(trace_veto(&sink_id) == -3);
	assert(vetoes == 2 && counts.sink_asked == 2 && counts.sink_drop == 1);
	assert(!counts.sink_push && !pushes);
	sample = &image_id;
	assert(trace_push(&sink_id, sample, flags, BOX) == 0);
	sample = NULL;
	push_result = -99;
	assert(trace_push(&sink_id, NULL, flags, BOX) == -99);
	assert(sink_observed == 2 && pushes == 2);
	assert(counts.sink_push == 2 && counts.sink_null == 1 && counts.sink_failed == 1);
}

static void
tables(void)
{
	Word methods[19] = { 1, 7, 23 };
	struct table stock = { 47, 61, methods }, other = stock;
	struct observer o = { .stock = &stock, .copy = stock };
	memcpy(o.methods, methods, sizeof methods);
	o.methods[3] = 88;
	o.copy.methods = o.methods;
	_Atomic(struct table *) slot = &stock, sibling = &stock;
	assert(attach(&o, &slot) && atomic_load(&slot) == &o.copy);
	assert(attach(&o, &slot) && atomic_load(&slot) == &o.copy);
	assert(atomic_load(&sibling) == &stock && stock.methods == methods && methods[3] == 0);
	assert(o.copy.reserved == 47 && o.copy.base == 61 && o.copy.methods[3] == 88);
	/* A replacement table with identical contents still belongs to someone else. */
	atomic_store(&slot, &other);
	assert(!attach(&o, &slot) && atomic_load(&slot) == &other);
	atomic_store(&slot, NULL);
	assert(!attach(&o, &slot) && !atomic_load(&slot));
	assert(attach(&o, &sibling) && atomic_load(&sibling) == &o.copy);
}

int
main(void)
{
	tables();
	acquires();
	returns();
	rates();
	submissions();
	sinks();
	return 0;
}
