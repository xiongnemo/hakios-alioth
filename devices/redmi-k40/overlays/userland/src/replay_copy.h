/* Included by inject.c next to the K40 window-server adapters. Only a
 * native Wireless clone may request this operation. The borrowed surfaces
 * belong to CA until the synchronous copy returns. Never submit them here:
 * the original caller alone chooses SwapEnd or SwapCancel. */
#include "replay_scale.h"
#ifndef REPLAY_COPY_HOST_TEST
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#endif

#define RP_WIRELESS 0x1d5b37830UL
#define RP_SURFACE  0x1d5b38a38UL
static int (*rp_stock)(void *, void *, unsigned, unsigned, void *, void *, float);
static struct {
	size_t (*w)(void *), (*h)(void *), (*planes)(void *);
	uint32_t (*id)(void *), (*format)(void *);
	uint64_t (*protection)(void *);
	int (*supports_size)(void *, size_t, size_t, size_t, size_t);
	int (*convert)(const struct rp_pair *, uint64_t *);
} rp_api;

static struct rp_image
rp_image_of(void *s)
{
	return (struct rp_image){ s, rp_api.w(s), rp_api.h(s), rp_api.planes(s),
	    rp_api.id(s), rp_api.format(s), rp_api.protection(s) };
}

static pthread_mutex_t rp_lock = PTHREAD_MUTEX_INITIALIZER;
static mach_timebase_info_data_t rp_base;
static uint64_t rp_period, rp_last, rp_report;
static unsigned rp_busy;
static unsigned rp_n[RP_MAX], rp_native, rp_timed;
static uint64_t rp_gpu_us, rp_wall_us;
static int rp_tried;

static uint64_t
rp_ticks_us(uint64_t ticks)
{
	return (uint64_t)((__uint128_t)ticks * rp_base.numer / (1000ULL * rp_base.denom));
}

static void
rp_summary(uint64_t now, const struct rp_pair *pair, unsigned mode)
{
	static unsigned last_gpu, last_timed;
	static uint64_t last_us;
	uint64_t span = rp_report ? rp_ticks_us(now - rp_report) : 0;
	if (rp_report && span < 1000000) return;
	unsigned rate = span ? (unsigned)((rp_n[RP_OK] - last_gpu) * 1000000ULL / span) : 0;
	unsigned sampled = rp_timed - last_timed;
	unsigned mean = sampled ? (unsigned)((rp_gpu_us - last_us) / sampled) : 0;
	last_gpu = rp_n[RP_OK];
	last_us = rp_gpu_us;
	last_timed = rp_timed;
	rp_report = now;
	say("replay: scale %zux%zu/%08x -> %zux%zu/%08x rot=%u remap=%u native=%u gpu=%u "
	    "gpu_s=%u mean_gpu_us=%u timed=%u gpu_us=%llu wall_us=%llu rate=%u busy=%u protected=%u request=%u "
	    "format=%u driver=%u pipeline=%u import=%u encode=%u fence=%u exception=%u warming=%u\n",
	    pair->in.w, pair->in.h, pair->in.format, pair->out.w, pair->out.h, pair->out.format,
	    pair->rotation, mode, rp_native, rp_n[RP_OK], rate, mean, rp_timed, (unsigned long long)rp_gpu_us,
	    (unsigned long long)rp_wall_us, rp_n[RP_RATE], __atomic_load_n(&rp_busy, __ATOMIC_RELAXED),
	    rp_n[RP_PROTECTED], rp_n[RP_REQUEST], rp_n[RP_FORMAT], rp_n[RP_NO_DRIVER],
	    rp_n[RP_PIPELINE], rp_n[RP_IMPORT], rp_n[RP_ENCODE], rp_n[RP_FENCE], rp_n[RP_EXCEPTION], rp_n[RP_WARMING]);
}

/* 20F66: 188526744 (clone_update, main) calls copy_surface directly.
 * Its call to the destination at 18831fe00 has already selected the source.
 * The stock fallback needs bit 10, a Metal compositor, no rotation and no
 * remap. Never turn a native error AFTER scaler creation into success. */
static int
rp_attempt(uintptr_t pc, void *dst, void *src, unsigned flags, unsigned mode, void *rect, void *stats, float scale)
{
	int ok = rp_stock(dst, src, flags, mode, rect, stats, scale);
	if (pc != slide + 0x18831fe04UL || !src || !dst || (flags & 0x400)) return ok;
	void *display = *(void **)((char *)dst + 8);
	if (!display || *(uintptr_t *)display != slide + RP_WIRELESS) return ok;
	void *out = *(void **)((char *)dst + 0x40);
	if (!out) return ok;
	if (pthread_mutex_trylock(&rp_lock)) {
		__atomic_add_fetch(&rp_busy, 1, __ATOMIC_RELAXED);
		return ok;
	}
	struct rp_pair pair = { rp_image_of(src), rp_image_of(out), flags };
	uint64_t now = mach_absolute_time();
	if (ok) {
		++rp_native;
	} else {
		enum rp_result result = rp_plan(&pair, mode, rect, stats, scale);
		if (result == RP_OK && (*(void **)((char *)display + 0xe8) ||
		    !rp_api.supports_size(display, pair.in.w, pair.in.h, pair.out.w, pair.out.h))) result = RP_REQUEST;
		if (result == RP_OK && !rp_due(rp_last, now, rp_period)) result = RP_RATE;
		if (result == RP_OK) {
			rp_last = now;
			if (!rp_tried) {
				rp_tried = 1;
				/* The driver does not register a system Metal device on the
				 * default GLES compositor. Keep this queue private. */
				void *m = dlopen("/redwood/lib/libhakios.metal.dylib", RTLD_NOW | RTLD_LOCAL);
				if (m) rp_api.convert = dlsym(m, "alioth_replay_convert");
			}
			uint64_t us = 0;
			int rc = rp_api.convert ? rp_api.convert(&pair, &us) : RP_NO_DRIVER;
			result = rc >= 0 && rc < RP_MAX ? (enum rp_result)rc : RP_EXCEPTION;
			ok = result == RP_OK;
			rp_wall_us += rp_ticks_us(mach_absolute_time() - now);
			if (ok && us) {
				++rp_timed;
				rp_gpu_us += us;
			}
		}
		++rp_n[result];
	}
	rp_summary(now, &pair, mode);
	pthread_mutex_unlock(&rp_lock);
	return ok;
}

#ifndef REPLAY_COPY_HOST_TEST
static int __attribute__((noinline))
rp_copy(void *dst, void *src, unsigned flags, unsigned mode, void *rect, void *stats, float scale)
{
	return rp_attempt((uintptr_t)__builtin_return_address(0), dst, src, flags, mode, rect, stats, scale);
}

static int
rp_quartz(void)
{
	/* Match the build as well as the slots. Do not inspect the offsets in
	 * another build, even one exporting the same C++ names. */
	for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
		const struct mach_header_64 *h = (const void *)_dyld_get_image_header(i);
		if ((uintptr_t)h != slide + 0x18827b000UL || h->magic != MH_MAGIC_64) continue;
		const struct load_command *c = (const void *)(h + 1);
		for (uint32_t j = 0; j < h->ncmds; ++j) {
			if (c->cmd == LC_UUID && c->cmdsize == sizeof(struct uuid_command))
				return !memcmp(((const struct uuid_command *)c)->uuid,
				    "\xdc\x2d\xd4\xc1\x78\x66\x34\x43\x80\x50\xfc\x91\x5a\x02\x04\xc1", 16);
			c = (const void *)((const char *)c + c->cmdsize);
		}
	}
	return 0;
}

static void
rp_install(size_t length)
{
	/* init can decline the wireless slot (e.g. missing library or an
	 * unknown retained preference). Never create another display. */
	void *replay = dlopen("/redwood/lib/libhakios.replay.dylib", RTLD_NOLOAD | RTLD_LAZY);
	if (!replay) {
		say("replay: scale armed=0 no replay adapter\n");
		return;
	}
	dlclose(replay);
	if (length < RP_SURFACE + 0xa8 - CACHE_BASE || !rp_quartz() ||
	    *(uintptr_t *)(slide + RP_WIRELESS + 0x80) != slide + 0x188371510UL ||
	    *(uintptr_t *)(slide + RP_SURFACE + 0x98) != slide + 0x1882d82f0UL ||
	    *(uintptr_t *)(slide + RP_SURFACE + 0xa0) != slide + 0x188321ff0UL ||
	    mach_timebase_info(&rp_base) != KERN_SUCCESS || !rp_base.numer || !rp_base.denom) {
		say("replay: scale armed=0 unsupported build or clock\n");
		return;
	}
	rp_period = (1000000000ULL * rp_base.denom + 30ULL * rp_base.numer - 1) / (30ULL * rp_base.numer);
	rp_api.supports_size = (void *)(slide + 0x188371510UL);
	rp_api.w = dlsym(RTLD_DEFAULT, "IOSurfaceGetWidth");
	rp_api.h = dlsym(RTLD_DEFAULT, "IOSurfaceGetHeight");
	rp_api.id = dlsym(RTLD_DEFAULT, "IOSurfaceGetID");
	rp_api.planes = dlsym(RTLD_DEFAULT, "IOSurfaceGetPlaneCount");
	rp_api.format = dlsym(RTLD_DEFAULT, "IOSurfaceGetPixelFormat");
	rp_api.protection = dlsym(RTLD_DEFAULT, "IOSurfaceGetProtectionOptions");
	if (!rp_api.w || !rp_api.h || !rp_api.id || !rp_api.planes || !rp_api.format || !rp_api.protection) {
		say("replay: scale armed=0 missing surface API\n");
		return;
	}
	rp_stock = (void *)(slide + 0x188321ff0UL);
	void *installed = replace_virtual("replay_copy", RP_SURFACE + 0xa0, 0x188321ff0UL, rp_copy);
	say("replay: scale armed=%d wireless only 30 fps\n", installed != NULL);
}

#endif
