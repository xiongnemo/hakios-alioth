/* Host-only fault injection. No invalid writes go into the driver. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <stdint.h>
#include <errno.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdarg.h>

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static char line[512];
static void
rw_print(const char *fmt, ...)
{
	va_list ap;
	pthread_mutex_lock(&log_lock);
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	pthread_mutex_unlock(&log_lock);
}

#include "../src/metal_heap.h"

static int
check_zone(void)
{
	HMHeapV1 s;
	assert(hm_snapshot(&s, sizeof(s), 1) == EBUSY);
	return 0;
}

static void *
churn(void *arg)
{
	for (unsigned i = 1; i < 1000; i++) {
		HM_SCOPE(HM_BUFFER);
		unsigned char *p = hm_calloc(10, i, 1);
		assert(p && !((uintptr_t)p % 16));
		assert(p[i-1] == 0);
		p[i-1] = 42;
		p = hm_realloc(11, p, i + 8);
		assert(p && p[i-1] == 42);
		hm_free(p);
	}
	return arg;
}

int
main(int argc, char **argv)
{
	HMHeapV1 s = {0};
	assert(argc == 2);
	assert(hm_selected("metal_heap_check=1 x", "Game"));
	assert(hm_selected("x metal_heap_check=Game", "Game"));
	assert(!hm_selected("metal_heap_check=Game2", "Game"));
	assert(!hm_selected("metal_heap_check=10", "Game"));
	assert(!hm_selected("xmetal_heap_check=1", "Game"));
	assert(!hm_selected("metal_heap_check=0", "Game"));
	assert(hm_snapshot(&s, sizeof(s), 1) == 0 && !s.flags && !s.scans);
	assert(s.version == 1 && s.size == 128 && s.reserved == 0);
	assert(hm_snapshot(NULL, sizeof(s), 0) == EINVAL);
	assert(hm_snapshot(&s, sizeof(s)-1, 1) == EINVAL && s.version == 1);
	assert(hm_snapshot(&s, sizeof(s), 2) == EINVAL && s.version == 1);
	bool zone = !strcmp(argv[1], "zone");
	hm_start(zone ? check_zone : NULL);
	assert(!hm_calloc(1, SIZE_MAX, 2));
	if (!strcmp(argv[1], "clean")) {
		pthread_t t[4];
		for (unsigned i = 0; i < 4; i++)
			assert(!pthread_create(&t[i], NULL, churn, NULL));
		for (unsigned i = 0; i < 4; i++)
			assert(!pthread_join(t[i], NULL));
		unsigned char *q = hm_malloc(12, 73);
		q[72] = 77;
		q = hm_realloc(13, q, HM_LIMIT + 17);
		assert(q && q[72] == 77);
		hm_free(q);
		assert(hm_snapshot(&s, 128, 1) == 0 && s.allocs == 7993);
		assert(s.frees == s.allocs && !s.live && !s.guard_errors && !s.bypassed);
		assert(s.scans && s.blocks_checked && s.peak_live && s.flags == 1);
		uint64_t n = s.scans;
		assert(!hm_snapshot(&s, 128, 0) && s.scans == n);
		return 0;
	}
	if (zone) {
		assert(hm_snapshot(&s, 128, 1) == 0 && s.flags == 3);
		assert(s.zone_errors == 1 && s.zone_checks == 1 && s.first_site && s.first_call);
		return 0;
	}
	unsigned char *p = hm_malloc(17, 37);
	assert(p && !hm_snapshot(&s, 128, 1) && s.live == 1 && !s.guard_errors);
	if (!strcmp(argv[1], "before"))
		p[-1] ^= 1;
	else if (!strcmp(argv[1], "after"))
		p[37] ^= 1;
	else if (!strcmp(argv[1], "late")) {
		hm_free(p);
		p[11] ^= 1;
	} else if (!strcmp(argv[1], "double")) {
		hm_free(p);
		hm_free(p);
	} else
		return 2;
	assert(hm_snapshot(&s, 128, 1) == 0);
	assert(s.guard_errors == 1 && s.first_site == 17 && s.first_call);
	assert(strstr(line, argv[1]) && strstr(line, "site=17 ") && !strstr(line, "0x"));
	fputs(line, stdout);
	uint64_t first = s.first_call;
	if (s.live)
		hm_free(p);
	assert(!hm_snapshot(&s, 128, 1) && s.guard_errors == 1 && first == s.first_call && !s.live);
	return 0;
}
