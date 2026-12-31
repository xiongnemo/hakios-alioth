/*
 * Read the scalar milestones of the native 20F66 virtual-display session.
 * Observers only live in the process that owns the instance. Verify image
 * UUIDs, addresses, version and dispatch slots before publishing a table.
 * Never open a port, request a surface or start a controller here.
 */
#include "replay_trace.h"
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CMSampleBuffer.h>
#include <CoreVideo/CVPixelBuffer.h>
#include <dispatch/dispatch.h>
#include <mach-o/loader.h>
#include <mach/mach_time.h>
#include <time.h>

extern const void *_dyld_get_shared_cache_range(size_t *);
static uintptr_t bias;
static struct observer port, processor, conduit;
static atomic_int port_ready, processor_ready, sink_ready;
static unsigned consumer;
static atomic_uint observed, progress, sent, mode_w, mode_h, rate_ms, leftover;
static atomic_uint current_state, pstate, wb, pool_w, pool_h, sample_missing;
static atomic_uint sink_due = 1;
static atomic_uint pending, drops_remaining, got_sample, got_clear, got_error;

static int
image(uintptr_t base, const char *uuid)
{
	/* Don't touch an address just because it's in the cache's range. */
	for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
		const struct mach_header_64 *mh = (const void *)_dyld_get_image_header(i);
		if ((uintptr_t)mh != bias + base || mh->magic != MH_MAGIC_64) {
			continue;
		}
		const struct load_command *lc = (const void *)(mh + 1);
		for (uint32_t j = 0; j < mh->ncmds; j++) {
			if (lc->cmd == LC_UUID && lc->cmdsize == sizeof(struct uuid_command)) {
				return !memcmp(((const struct uuid_command *)lc)->uuid, uuid, 16);
			}
			lc = (const void *)((const char *)lc + lc->cmdsize);
		}
	}
	return 0;
}

static int
copy_methods(struct observer *o, Word vt, Word methods, size_t entries)
{
	o->stock = (struct table *)(bias + vt);
	if (entries > 19 || (Word)o->stock->methods != bias + methods ||
	    o->stock->methods[0] != 1) {
		return 0;
	}
	o->copy = *o->stock;
	memcpy(o->methods, o->stock->methods, entries * sizeof(Word));
	o->copy.methods = o->methods;
	return 1;
}

static int
prepare_callbacks(void)
{
	if (!copy_methods(&port, local_port ? 0x1d6a25f60 : 0x1d6a102d0,
	    local_port ? 0x1d6a25ff0 : 0x1d6a10360, 19) ||
	    port.methods[3] != bias + (local_port ? 0x195456e18 : 0x1951d7dd4) ||
	    port.methods[14] != bias + (local_port ? 0x195457174 : 0x1951d836c)) {
		return 0;
	}
	ep.submit = (Submit)port.methods[3];
	ep.acquire = (Acquire)port.methods[14];
	port.methods[3] = (Word)trace_submit;
	port.methods[14] = (Word)trace_acquire;
	if (!local_port) {
		return 1;
	}
	/* A different optional release slot must not disarm [3] or [14]. */
	watch_relinquish(port.methods, bias + 0x195457304);
	if (!copy_methods(&processor, 0x1d6a1fa80, 0x1d6a1fbe8, 12) ||
	    processor.methods[10] != bias + 0x1953501b4 ||
	    !copy_methods(&conduit, 0x1d6a25d68, 0x1d6a25dd8, 11) ||
	    conduit.methods[3] != bias + 0x195454e5c ||
	    conduit.methods[10] != bias + 0x19545528c) {
		return 0;
	}
	process = (Process)processor.methods[10];
	push = (Push)conduit.methods[3];
	veto = (Veto)conduit.methods[10];
	processor.methods[10] = (Word)trace_process;
	conduit.methods[3] = (Word)trace_push;
	conduit.methods[10] = (Word)trace_veto;
	return 1;
}

/* CMBaseObjectGetVTable / GetDerivedStorage on the checked cache. */
static _Atomic(struct table *) *
instance(void *obj)
{
	return (void *)((char *)obj + 0x18);
}

#define FIELD(obj,off,type) (*(type *)((char *)(obj) + 0x20 + (off)))
/* _fvdp_finalize synchronously drains both queues. Transfer the last
 * observer reference off both queues, even if unplug races with the tick.
 * Limit held references to one per queue until the release finishes. */
static void
drop_control_ref(void *p)
{
	CFRelease(p);
	atomic_store(&pending, 0);
}

static void
drop_frame_ref(void *p)
{
	CFRelease(p);
	atomic_store(&sample_missing, 0);
}

static void
sink_on_control_queue(void *proc)
{
	/* Same serial queue that owns plugSink and unplugSink. */
	void *sink = FIELD(proc, 0x40, void *);
	sink_ready = !sink ? 0 : attach(&conduit, instance(sink)) ? 1 : -1;
	dispatch_async_f(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), proc, drop_control_ref);
}

static unsigned
local_state(void *obj, int *linked)
{
	void *mutex = FIELD(obj, 0x10, void *);
	void (*lock)(void *) = (void (*)(void *))(bias + 0x19159d00c);
	void (*unlock)(void *) = (void (*)(void *))(bias + 0x19159d010);
	if (!mutex) {
		*linked = -1;
		return 0;
	}
	lock(mutex);
	unsigned state = FIELD(obj, 0, unsigned);
	void *p = FIELD(obj, 8, void *);
	*linked = !p ? 0 : attach(&processor, instance(p)) ? 1 : -1;
	if (*linked != 1 || state != 2) {
		sink_ready = 0;
		sink_due = 1;
	} else if (atomic_exchange(&sink_due, 0)) {
		dispatch_queue_t q = FIELD(p, 0, dispatch_queue_t);
		if (q && !atomic_exchange(&pending, 1)) {
			dispatch_async_f(q, (void *)CFRetain(p), sink_on_control_queue);
		}
	}
	unlock(mutex);
	current_state = state;
	processor_ready = *linked;
	return state;
}

/* Borrow the typed local result before returning to the XPC sender.
 * No retention, base address access, or mapping. */
static void
observe_writeback(void *pixel)
{
	if (CFGetTypeID(pixel) == CVPixelBufferGetTypeID()) {
		ep.actual_w = (unsigned)CVPixelBufferGetWidth(pixel);
		ep.actual_h = (unsigned)CVPixelBufferGetHeight(pixel);
		ep.actual_fmt = CVPixelBufferGetPixelFormatType(pixel);
		bump(ep.valid);
	}
}

static void
observe_sink(void *obj, void *sample)
{
	if (!FIELD(obj, 0x20, void *)) {
		bump(counts.no_callback);
	}
	if (sample) {
		CVImageBufferRef buffer = CMSampleBufferGetImageBuffer(sample);
		if (!buffer) {
			bump(counts.no_buffer);
		} else if (!CVPixelBufferGetIOSurface(buffer)) {
			bump(counts.no_surface);
		}
	}
}

/* Take one progress sample after a submit, on the consumeFrame queue.
 * A timestamp that doesn't advance is a clue, not an error return. */
static void
on_frame_queue(void *p)
{
	pstate = FIELD(p, 0x18, unsigned);
	mode_w = dimension(FIELD(p, 0x78, double));
	mode_h = dimension(FIELD(p, 0x80, double));
	pool_w = dimension(FIELD(p, 0xf0, double));
	pool_h = dimension(FIELD(p, 0xf8, double));
	rate_ms = (unsigned)(FIELD(p, 0x180, uint64_t) / 1000000);
	drops_remaining = FIELD(p, 0x1b4, unsigned);
	static _Atomic uint64_t gated, encoded;
	uint64_t gate = FIELD(p, 0x188, uint64_t), send = FIELD(p, 0x190, uint64_t);
	if (gate && atomic_exchange(&gated, gate) != gate) {
		bump(progress);
	}
	if (send && atomic_exchange(&encoded, send) != send) {
		bump(sent);
	}
	if (FIELD(p, 0x38, void *)) {
		bump(leftover);
	}
	bump(observed);
	dispatch_async_f(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), p, drop_frame_ref);
}

static void
observe_processor(void *p, void *pixel, uint64_t t)
{
	(void)t;
	if (pixel) {
		unsigned fmt = CVPixelBufferGetPixelFormatType(pixel);
		counts.fmt = fmt;
		counts.width = (unsigned)CVPixelBufferGetWidth(pixel);
		counts.height = (unsigned)CVPixelBufferGetHeight(pixel);
		counts.expected = FIELD(p, 0x25c, unsigned);
		counts.codec = FIELD(p, 0x140, unsigned);
		counts.dst = FIELD(p, 0x144, unsigned);
		wb = FIELD(p, 0x258, unsigned);
		if (wb == 1 && fmt != counts.expected) {
			bump(counts.mismatch);
		} else if (fmt != counts.dst || FIELD(p, 0x26c, uint8_t)) {
			bump(counts.conversion);
		}
	}
	dispatch_queue_t q = FIELD(p, 8, dispatch_queue_t);
	if (q && !atomic_exchange(&sample_missing, 1)) {
		dispatch_async_f(q, (void *)CFRetain(p), on_frame_queue);
	}
}

#undef FIELD

/* The manager belongs to replayd. Only replace its own exact delegate
 * signatures. Forward nil buffers and all the flags without interpretation. */
static void (*deliver)(id, SEL, id, void *, Word);
static void (*clear_screen)(id, SEL, id);
static void (*failure)(id, SEL, id, int);

static void
trace_deliver(id self, SEL sel, id ctl, void *sample, Word flags)
{
	if (sample) {
		rp_cancel(ctl, 0);
		bump(counts.samples);
	} else {
		bump(counts.empty_sample);
	}
	deliver(self, sel, ctl, sample, flags);
}

static void
trace_clear(id self, SEL sel, id ctl)
{
	rp_cancel(ctl, 0);
	bump(counts.cleared);
	clear_screen(self, sel, ctl);
}

static void
trace_failure(id self, SEL sel, id ctl, int status)
{
	rp_cancel(ctl, 0);
	bump(counts.errors);
	counts.delegate_err = status;
	failure(self, sel, ctl, status);
}

static int
signature(Method m, const char *args)
{
	char type[64];
	if (!m || !method_getImplementation(m) || method_getNumberOfArguments(m) != strlen(args)) {
		return 0;
	}
	method_getReturnType(m, type, sizeof(type));
	if (*type != 'v') {
		return 0;
	}
	for (unsigned i = 0; args[i]; i++) {
		method_getArgumentType(m, i, type, sizeof(type));
		if (*type != args[i]) {
			return 0;
		}
	}
	return 1;
}

static void
trace_manager(void *unused)
{
	(void)unused;
	Class cls = objc_lookUpClass("RPScreenCaptureManagerIOS");
	if (!cls) {
		return;
	}
	unsigned n = 0;
	Method *list = class_copyMethodList(cls, &n);
	for (unsigned i = 0; i < n; i++) {
		Method m = list[i];
		const char *s = sel_getName(method_getName(m));
		if (!deliver && !strcmp(s, "screenCaptureController:didReceiveSampleBuffer:transformFlags:") &&
		    signature(m, "@:@^Q")) {
			deliver = (void *)method_getImplementation(m);
			method_setImplementation(m, (IMP)trace_deliver);
			got_sample = 1;
		} else if (!clear_screen && !strcmp(s, "screenCaptureControllerDidReceiveClearScreen:") &&
		    signature(m, "@:@")) {
			clear_screen = (void *)method_getImplementation(m);
			method_setImplementation(m, (IMP)trace_clear);
			got_clear = 1;
		} else if (!failure && !strcmp(s, "screenCaptureController:didFailWithStatus:") &&
		    signature(m, "@:@i")) {
			failure = (void *)method_getImplementation(m);
			method_setImplementation(m, (IMP)trace_failure);
			got_error = 1;
		}
	}
	free(list);
	fprintf(stderr, "replay: delegate armed sample=%u clear=%u error=%u\n",
	    got_sample, got_clear, got_error);
}

static void *
find_port(void)
{
	/* Both arrays are published once and hold their instances for the
	 * lifetime of the process. Never cause dispatch_once to run. */
	Word addr = bias + (local_port ? 0x1dd424830 : 0x1dd422590);
	if (__atomic_load_n((Word *)addr, __ATOMIC_ACQUIRE) != UINTPTR_MAX) {
		return NULL;
	}
	void **items = *(void ***)(addr + 8);
	if (!items || *(Word *)(addr + 16) != 1 || !items[0]) {
		port_ready = -1;
		return NULL;
	}
	return items[0];
}

static void
report(void)
{
	static unsigned last, ticks, prior_calls;
	static uint64_t prior_ns;
	uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	unsigned calls = ep.calls;
	unsigned rate = submit_rate(calls - prior_calls, prior_ns && ns > prior_ns ? ns - prior_ns : 0);
	prior_calls = calls;
	prior_ns = ns;
	unsigned now = consumer ? counts.starts + counts.samples + counts.empty_sample + counts.cleared + counts.errors :
	    ep.asks + calls + ep.rel + counts.proc + counts.sink_push + counts.sink_asked;
	if (now != last) {
		ticks = consumer ? 13 : 2;
	}
	last = now;
	if (!ticks && !current_state) {
		return;
	}
	if (ticks) {
		ticks--;
	}
	if (consumer) {
		fprintf(stderr, "replay: client armed=%u start=%u video=%u nil=%u clear=%u fail=%u last=%d\n",
		    got_sample, counts.starts, counts.samples, counts.empty_sample,
		    counts.cleared, counts.errors, counts.delegate_err);
		return;
	}
	fprintf(stderr, "replay: %s ask=%u size=%ux%u got=%u empty=%u denied=%u aqerr=%d submit=%u pic=%u clear=%u reserved=%u zeroTs=%u staleTs=%u fail=%u last=%d submit_s=%u\n",
	    local_port ? "local" : "remote", ep.asks, ep.width, ep.height, ep.acquired, ep.empty,
	    ep.unavailable, ep.aq_err, calls, ep.picture, ep.clear, ep.reserved, ep.zero_ts, ep.back_ts, ep.failed, ep.error, rate);
	if (!local_port) {
		return;
	}
	fprintf(stderr, "replay: writeback actual=%ux%u fmt=%08x valid=%u rel_armed=%d rel=%u status2bc=%u other=%u last=%08x failed=%u\n",
	    ep.actual_w, ep.actual_h, ep.actual_fmt, ep.valid, !!ep.relinquish,
	    ep.rel, ep.status2bc, ep.other, ep.rel_status, ep.rel_failed);
	fprintf(stderr, "replay: route state=%u proc=%d silent=%u unknown=%u inactive=%u unplugged=%u paused=%u arg=%u unknownID=%u in=%u blank=%u queued=%u rejected=%u tag=%u stopped=%u last=%d\n",
	    current_state, processor_ready, counts.silent, counts.unobserved, counts.inactive, counts.unplugged, counts.paused,
	    counts.bad_arg, counts.unknown_surface, counts.proc, counts.no_image, counts.accepted,
	    counts.rejected, counts.attachment, counts.not_running, counts.proc_err);
	fprintf(stderr, "replay: processor state=%u wb=%u image=%ux%u fmt=%08x want=%08x dst=%08x codec=%08x mismatch=%u needVT=%u mode=%ux%u pool=%ux%u\n",
	    pstate, wb, counts.width, counts.height, counts.fmt, counts.expected, counts.dst,
	    counts.codec, counts.mismatch, counts.conversion, mode_w, mode_h, pool_w, pool_h);
	fprintf(stderr, "replay: gate ms=%u samples=%u latest=%u pass=%u send=%u preDrop=%u\n",
	    rate_ms, observed, leftover, progress, sent, drops_remaining);
	fprintf(stderr, "replay: sink armed=%d ask=%u veto=%u push=%u nil=%u noCB=%u noBuffer=%u noSurface=%u fail=%u\n",
	    sink_ready, counts.sink_asked, counts.sink_drop, counts.sink_push, counts.sink_null,
	    counts.no_callback, counts.no_buffer, counts.no_surface, counts.sink_failed);
}

static void
replay_tick(void *unused)
{
	(void)unused;
	static int prepared;
	if (!consumer && !prepared) {
		if (!image(0x194fc8000, "\xac\xc6\x7e\xe8\xd3\x0f\x31\xa1\xab\xd7\x4a\x19\x11\x75\x75\x1c") ||
		    !image(0x19159b000, "\xaf\x0c\x36\x1d\x9c\xe7\x37\x01\x90\x7c\xeb\xfb\xc1\x33\xa7\x02")) {
			/* MediaToolbox can be loaded after our constructor. */
			static int warned;
			if (!warned++) {
				fprintf(stderr, "replay: %s waiting for 20F66 media images\n", getprogname());
			}
			goto next;
		}
		if (!prepare_callbacks()) {
			fprintf(stderr, "replay: %s unexpected 20F66 tables, stopped observing\n", getprogname());
			return;
		}
		prepared = 1;
		fprintf(stderr, "replay: %s observer ready, waiting for native port\n", getprogname());
	}
	if (!consumer) {
		void *obj = find_port();
		/* "observer ready" validates the image, not a remote instance.
		 * Don't walk the array or force creation while once is pending. */
		if (!local_port && !obj && !port_ready) {
			static unsigned polls;
			polls++;
			if (polls == 1 || polls == 5 || polls % 30 == 0) {
				fprintf(stderr, "replay: remote waiting for port publication polls=%u\n", polls);
			}
		}
		if (obj && port_ready == 0) {
			port_ready = attach(&port, instance(obj)) ? 1 : -1;
			fprintf(stderr, "replay: %s armed=%d\n", local_port ? "local" : "remote", port_ready);
		}
		if (port_ready < 0) {
			fprintf(stderr, "replay: %s unsupported port, stopped observing\n", getprogname());
			return;
		}
		if (obj && local_port) {
			int linked;
			sink_due = 1; /* also check an already attached, then replaced sink */
			local_state(obj, &linked);
		}
	}
	report();
next:
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
	    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), NULL, replay_tick);
}

static void
begin_observation(int client, int local)
{
	consumer = client;
	local_port = local;
	if (!client) {
		size_t len = 0;
		uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&len);
		if (!cache || len < 0x5d424848) {
			fprintf(stderr, "replay: missing 20F66 cache\n");
			return;
		}
		bias = cache - 0x180000000;
	}
	dispatch_async_f(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), NULL, replay_tick);
}
