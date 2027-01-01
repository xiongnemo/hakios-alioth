/* Host model of the actual CA handoff. No DAEMON, IOKit or GPU. */
#define REPLAY_COPY_HOST_TEST
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "../overlays/userland/src/replay_scale.h"
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
static uint64_t ticks = 100, slide;
static uint64_t mach_absolute_time(void) { return ticks; }
static unsigned lines;
#define say(...) ((void)snprintf(NULL, 0, __VA_ARGS__), lines++)
#include "../overlays/userland/src/replay_copy.h"

struct display { uintptr_t table, pad[28], scaler; };
struct surface { uintptr_t table; struct display *display; uintptr_t pad[6]; struct rp_image *image; };
_Static_assert(offsetof(struct display, scaler) == 0xe8, "display ABI");
_Static_assert(offsetof(struct surface, image) == 0x40, "surface ABI");

#define GET(t,k) static t k(void *s) { return ((struct rp_image *)s)->k; }
GET(size_t, w)
GET(size_t, h)
GET(size_t, planes)
GET(uint32_t, id)
GET(uint32_t, format)
GET(uint64_t, protection)
static int native, size_ok = 1, result;
static unsigned calls, attempts;
static int
stock(void *dst, void *src, unsigned rot, unsigned mode, void *rect, void *stats, float scale)
{
	assert(dst && src && rot < 4096 && mode < 16 && scale > 0);
	(void)rect;
	(void)stats;
	++calls;
	return native;
}

static int
supported(void *d, size_t a, size_t b, size_t c, size_t e)
{
	assert(d && a && b && c && e);
	return size_ok;
}

static int
convert(const struct rp_pair *pair, uint64_t *us)
{
	assert(rp_plan(pair, 0, NULL, NULL, 1) == RP_OK);
	++attempts;
	*us = 125;
	return result;
}

int
main(void)
{
	struct rp_image in = { NULL, 1125, 2436, 0, 11, RP_BGRA, 0 };
	struct rp_image out = { NULL, 720, 1558, 0, 12, RP_BGRA, 0 };
	struct display disp = { .table = RP_WIRELESS };
	struct surface dst = { .table = RP_SURFACE, .display = &disp, .image = &out };
	rp_base = (mach_timebase_info_data_t){ 1, 1 };
	rp_period = 33333334;
	rp_tried = 1;
	rp_stock = stock;
	rp_api.w = w;
	rp_api.h = h;
	rp_api.planes = planes;
	rp_api.id = id;
	rp_api.format = format;
	rp_api.protection = protection;
	rp_api.supports_size = supported;
	rp_api.convert = convert;
	uintptr_t pc = 0x18831fe04ULL;
#define COPY(r) rp_attempt(pc, &dst, &in, r, 0, NULL, NULL, 1)
	/* Stock failure used to reach SwapCancel even for this plain copy. */
	assert(COPY(0) && attempts == 1 && calls == 1 && rp_gpu_us == 125);
	ticks += rp_period - 1;
	assert(!COPY(0) && attempts == 1 && rp_n[RP_RATE] == 1);
	ticks++;
	assert(COPY(0) && rp_n[RP_OK] == 2);
	ticks += 1000000000;
	native = 1;
	assert(COPY(0) && rp_native == 1 && attempts == 2);
	native = 0;
	pc++;
	assert(!COPY(0));
	pc--;
	disp.table = 0;
	assert(!COPY(0));
	disp.table = RP_WIRELESS;
	disp.scaler = 1;
	assert(!COPY(0));
	disp.scaler = 0;
	size_ok = 0;
	assert(!COPY(0));
	size_ok = 1;
	assert(!COPY(0x400) && !COPY(0x200) && !COPY(2));
	assert(!rp_attempt(pc, &dst, &in, 0, 0, &disp, NULL, 1));
	assert(!rp_attempt(pc, &dst, &in, 0, 0, NULL, &disp, 1));
	assert(!rp_attempt(pc, &dst, &in, 0, 1, NULL, NULL, 1));
	in.protection = 1;
	assert(!COPY(0));
	in.protection = 0;
	out.protection = 1ULL << 35;
	assert(!COPY(0) && rp_n[RP_PROTECTED] == 2);
	out.protection = 0;
	out.id = in.id;
	assert(!COPY(0));
	out.id++;
	out.planes = 2;
	assert(!COPY(0));
	out.format = RP_420F;
	out.w = 719;
	assert(!COPY(0));
	out.w = 1558;
	out.h = 720;
	assert(attempts == 2 && lines == 2);
	assert(COPY(4));
	out.format = RP_420V;
	ticks += rp_period;
	assert(COPY(7));
	assert(!pthread_mutex_lock(&rp_lock));
	assert(!COPY(0) && rp_busy == 1);
	pthread_mutex_unlock(&rp_lock);
	result = RP_IMPORT;
	ticks += rp_period;
	assert(!COPY(3) && rp_n[RP_IMPORT] == 1);
	result = RP_FENCE;
	ticks += rp_period;
	assert(!COPY(0) && rp_n[RP_FENCE] == 1 && rp_gpu_us == 500);
	ticks += rp_period;
	result = RP_OK;
	unsigned before = attempts;
	for (unsigned i = 0; i < 120; ++i) {
		(void)COPY(0);
		ticks += 8333333;
	}
	assert(attempts > before && attempts <= before + 30);

	struct rp_watch watch = { 0 };
	uint64_t a = rp_start(&watch, 1);
	assert(!rp_end(&watch, 2, 0));
	assert(rp_end(&watch, 1, 0)); /* stop, suspend, clear, frame, or failure */
	assert(!rp_end(&watch, 1, a));
	a = rp_start(&watch, 1);
	uint64_t b = rp_start(&watch, 1);
	assert(!rp_end(&watch, 1, a) && rp_end(&watch, 1, b) && !rp_end(&watch, 1, b));
	puts("replay: Wireless fallback, failure, rate and first-sample tickets passed");
	return 0;
}
