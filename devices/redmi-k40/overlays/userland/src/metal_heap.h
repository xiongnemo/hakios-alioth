/*
 * Optional inspection of alioth_metal.m's OWN allocations. No allocator interposition.
 * A separate registry owns the lengths: a damaged prefix cannot steer a scan or free.
 * The driver and host fault-injection tests use the same code.
 */
#ifndef ALIOTH_METAL_HEAP_H
#define ALIOTH_METAL_HEAP_H
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

typedef struct {
	uint32_t version, size, flags, reserved;
	uint64_t allocs, frees, live, peak_live, scans, blocks_checked, bypassed, guard_errors;
	uint64_t zone_checks, zone_errors, refusals, silent, first_site, first_call;
} HMHeapV1;
_Static_assert(sizeof(HMHeapV1) == 128, "heap inspection ABI");

enum { HM_LIMIT = 4096, HM_CAP = 8192, HM_Q = 64, HM_EDGE = 16, HM_SAMPLE = 32 };
enum hm_op { HM_SNAPSHOT = 1, HM_BUFFER, HM_TEXTURE, HM_RENDER, HM_COMPUTE, HM_COMMIT, HM_RUN, HM_RELEASE };

struct hm_block {
	unsigned char *p;
	size_t size;
	uint64_t last_good;
	unsigned site;
	bool reported;
};

struct hm_error {
	const char *side;
	uint64_t call, prev, good, active, started;
	unsigned site, offset, changed, size_class, op;
	bool end;
};

static struct {
	HMHeapV1 s;
	struct hm_block *blocks;
	struct hm_block retired[HM_Q];
	unsigned ring, retired_count, cursor;
	uint64_t seq, active, sampled;
	int (*zone)(void);
} hm;
static pthread_mutex_t hm_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local bool hm_busy;
static bool hm_on;
static unsigned hm_zone_busy;

static bool
hm_selected(const char *args, const char *name)
{
	const char key[] = "metal_heap_check=";
	for (const char *at = args; (at = strstr(at, key)) != NULL; at++) {
		if (at != args && at[-1] != ' ')
			continue;
		const char *v = at + sizeof(key) - 1;
		size_t n = strcspn(v, " ");
		return (n == 1 && *v == '1') || (n && !(n == 1 && *v == '0') &&
		    name && n == strlen(name) && memcmp(name, v, n) == 0);
	}
	return false;
}

/* Called once before the device is published. Register only the capabilities in use. */
static void
hm_start(int (*zone)(void))
{
	hm.blocks = calloc(HM_CAP, sizeof(*hm.blocks));
	if (!hm.blocks) {
		rw_print("heap: no registry, disabled\n");
		return;
	}
	hm.zone = zone;
	hm.s.flags = zone ? 3 : 1;
	__atomic_store_n(&hm_on, true, __ATOMIC_RELEASE);
	rw_print("heap: enabled limit=%u slots=%u quarantine=%u sample=%u zone=%u\n",
	    HM_LIMIT, HM_CAP, HM_Q, HM_SAMPLE, !!zone);
}

static bool
hm_enabled(void)
{
	return __atomic_load_n(&hm_on, __ATOMIC_ACQUIRE);
}

/* Record only a rounded size, byte index on the named side and number of changed
 * bits. Neither the original nor the new byte can be recovered from the report. */
static void
hm_fault(struct hm_block *b, struct hm_error *e, const char *side, unsigned offset, unsigned delta)
{
	if (b) {
		if (b->reported)
			return;
		b->reported = true;
		hm.s.guard_errors++;
	}
	if (hm.s.first_call)
		return;
	e->site = b ? b->site : 65535;
	e->good = b ? b->last_good : 0;
	e->side = side;
	e->offset = offset;
	e->size_class = b ? (unsigned)((b->size + 15) & ~(size_t)15) : 0;
	e->changed = (unsigned)__builtin_popcount(delta);
	hm.s.first_site = e->site;
	hm.s.first_call = e->call;
}

static void
hm_report(const struct hm_error *e)
{
	if (e->side)
		rw_print("heap: FIRST site=%u size16=%u side=%s offset=%u changed_bits=%u good=%llu prev=%llu "
		    "call=%llu start=%llu op=%u end=%u active=%llu\n", e->site, e->size_class, e->side, e->offset,
		    e->changed, (unsigned long long)e->good, (unsigned long long)e->prev,
		    (unsigned long long)e->call, (unsigned long long)e->started, e->op, e->end,
		    (unsigned long long)e->active);
}

static struct hm_error
hm_event(enum hm_op op)
{
	struct hm_error e = { .prev = hm.seq, .op = op, .active = hm.active };
	e.call = ++hm.seq;
	return e;
}

static void
hm_inspect(struct hm_block *b, bool retired, struct hm_error *e)
{
	hm.s.blocks_checked++;
	for (int i = 0; i < HM_EDGE; i++) {
		unsigned d = b->p[-1-i] ^ 0xa6;
		if (d)
			return hm_fault(b, e, "before", i, d);
		d = b->p[b->size+i] ^ 0x5b;
		if (d)
			return hm_fault(b, e, "after", i, d);
	}
	if (retired) {
		for (size_t i = 0; i < b->size; i++) {
			unsigned d = b->p[i] ^ 0xcd;
			if (d)
				return hm_fault(b, e, "late", (unsigned)i, d);
		}
	}
	b->last_good = e->call;
}

/* Rotate over live + retired. Explicit snapshots always take the full set. */
static void
hm_scan(struct hm_error *e, bool full)
{
	unsigned live = (unsigned)hm.s.live, total = live + hm.retired_count;
	unsigned n = !full && total > HM_SAMPLE ? HM_SAMPLE : total;
	hm.s.scans++;
	hm.sampled += total - n;
	for (unsigned i = 0; i < n; i++) {
		if (hm.cursor >= total)
			hm.cursor = 0;
		unsigned j = hm.cursor++;
		hm_inspect(j < live ? &hm.blocks[j] : &hm.retired[j-live], j >= live, e);
	}
}

static void *
hm_alloc(unsigned site, size_t size, bool clear)
{
	if (!hm_enabled() || !size || size > HM_LIMIT)
		return clear ? calloc(1, size) : malloc(size);
	unsigned char *raw = malloc(size + HM_EDGE * 2);
	if (raw) {
		unsigned char *p = raw + HM_EDGE;
		memset(raw, 0xa6, HM_EDGE);
		memset(p + size, 0x5b, HM_EDGE);
		if (clear)
			memset(p, 0, size);
		pthread_mutex_lock(&hm_lock);
		if (hm.s.live < HM_CAP) {
			hm.blocks[hm.s.live++] = (struct hm_block){ p, size, ++hm.seq, site, false };
			hm.s.allocs++;
			if (hm.s.live > hm.s.peak_live)
				hm.s.peak_live = hm.s.live;
			pthread_mutex_unlock(&hm_lock);
			return p;
		}
		pthread_mutex_unlock(&hm_lock);
		free(raw);
	}
	pthread_mutex_lock(&hm_lock);
	hm.s.bypassed++;
	pthread_mutex_unlock(&hm_lock);
	return clear ? calloc(1, size) : malloc(size);
}

static void *
hm_malloc(unsigned site, size_t size)
{
	return hm_alloc(site, size, false);
}

static void *
hm_calloc(unsigned site, size_t n, size_t size)
{
	if (size && n > SIZE_MAX / size) {
		errno = ENOMEM;
		return NULL;
	}
	return hm_alloc(site, n * size, true);
}

static struct hm_block *
hm_find(const void *p)
{
	for (size_t i = hm.s.live; i; i--)
		if (hm.blocks[i-1].p == p)
			return &hm.blocks[i-1];
	return NULL;
}

static void
hm_free(void *p)
{
	if (!p || !hm_enabled())
		return free(p);
	pthread_mutex_lock(&hm_lock);
	struct hm_error e = hm_event(HM_RELEASE);
	struct hm_block *b = hm_find(p);
	if (b) {
		struct hm_block *q = &hm.retired[hm.ring];
		unsigned char *old = q->p;
		if (old)
			hm_inspect(q, true, &e);
		else
			hm.retired_count++;
		hm_inspect(b, false, &e);
		memset(p, 0xcd, b->size);
		*q = *b;
		hm.ring = (hm.ring + 1) % HM_Q;
		*b = hm.blocks[--hm.s.live];
		hm.s.frees++;
		pthread_mutex_unlock(&hm_lock);
		hm_report(&e);
		if (old)
			free(old - HM_EDGE);
		return;
	}
	for (unsigned i = 0; i < hm.retired_count; i++) {
		if (hm.retired[i].p == p) {
			hm_fault(&hm.retired[i], &e, "double", 0, 0);
			pthread_mutex_unlock(&hm_lock);
			hm_report(&e);
			return;
		}
	}
	pthread_mutex_unlock(&hm_lock);
	free(p);
}

static void *
hm_realloc(unsigned site, void *p, size_t size)
{
	if (!hm_enabled())
		return realloc(p, size);
	if (!p)
		return hm_malloc(site, size);
	pthread_mutex_lock(&hm_lock);
	struct hm_block *b = hm_find(p);
	size_t n = b ? b->size : 0;
	if (!b && size && size <= HM_LIMIT)
		hm.s.bypassed++;
	pthread_mutex_unlock(&hm_lock);
	if (!n)
		return realloc(p, size);
	void *next = hm_malloc(site, size);
	if (next) {
		memcpy(next, p, size < n ? size : n);
		hm_free(p);
	}
	return next;
}

static int
hm_snapshot(void *out, uint32_t bytes, uint32_t options)
{
	HMHeapV1 s = {0};
	if (!out || bytes != sizeof(s) || options > 1)
		return EINVAL;
	if (hm_enabled()) {
		if (hm_busy || (options && hm.zone && __atomic_exchange_n(&hm_zone_busy, 1, __ATOMIC_ACQUIRE)))
			return EBUSY;
		hm_busy = true;
		struct hm_error e = {0};
		/* No driver lock held across the allocator's check, and never on a draw path. */
		bool zone = options && hm.zone, bad = zone && !hm.zone();
		pthread_mutex_lock(&hm_lock);
		if (options) {
			e = hm_event(HM_SNAPSHOT);
			hm.s.zone_checks += zone;
			if (bad) {
				hm.s.zone_errors++;
				hm_fault(NULL, &e, "zone", 0, 0);
			}
			hm_scan(&e, true);
		}
		s = hm.s;
		pthread_mutex_unlock(&hm_lock);
		if (zone)
			__atomic_store_n(&hm_zone_busy, 0, __ATOMIC_RELEASE);
		hm_report(&e);
		hm_busy = false;
	}
	s.version = 1;
	s.size = sizeof(s);
	memcpy(out, &s, sizeof(s));
	return 0;
}

struct hm_scope {
	enum hm_op op;
	uint64_t start;
};

static struct hm_scope
hm_boundary(enum hm_op op, uint64_t start)
{
	struct hm_scope scope = { op, 0 };
	if (!hm_enabled() || hm_busy)
		return scope;
	hm_busy = true;
	pthread_mutex_lock(&hm_lock);
	if (!start)
		hm.active++;
	struct hm_error e = hm_event(op);
	e.started = start ? start : e.call;
	e.end = start != 0;
	hm_scan(&e, false);
	if (start)
		hm.active--;
	scope.start = e.call;
	HMHeapV1 s = hm.s;
	uint64_t skipped = hm.sampled;
	pthread_mutex_unlock(&hm_lock);
	hm_report(&e);
	if (!(s.scans & (s.scans - 1)))
		rw_print("heap: scans=%llu checked=%llu deferred=%llu allocs=%llu live=%llu bypassed=%llu errors=%llu\n",
		    (unsigned long long)s.scans, (unsigned long long)s.blocks_checked,
		    (unsigned long long)skipped, (unsigned long long)s.allocs, (unsigned long long)s.live,
		    (unsigned long long)s.bypassed, (unsigned long long)s.guard_errors);
	hm_busy = false;
	return scope;
}

static void
hm_end(struct hm_scope *scope)
{
	if (scope->start)
		(void)hm_boundary(scope->op, scope->start);
}

#define HM_SCOPE(op) struct hm_scope hm_scope_ __attribute__((cleanup(hm_end))) = hm_boundary((op), 0)

#endif
