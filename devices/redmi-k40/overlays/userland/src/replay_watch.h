/* replayd only. Cover the gap between a successful clone setup and the
 * first video sample. This timer cannot start or resume a recording. */
#include "replay_scale.h"
#include <objc/message.h>
#include <pthread.h>

static struct rp_watch rp_first;
static pthread_mutex_t rp_watch_lock = PTHREAD_MUTEX_INITIALIZER;
static void (*rp_begin_native)(id, SEL), (*rp_stop_native)(id, SEL), (*rp_suspend_native)(id, SEL);
struct rp_ticket {
	id ctl;
	uint64_t serial;
};

static int
rp_cancel(id controller, uint64_t serial)
{
	pthread_mutex_lock(&rp_watch_lock);
	int current = rp_end(&rp_first, (uintptr_t)controller, serial);
	pthread_mutex_unlock(&rp_watch_lock);
	return current;
}

static id
rp_get(id self, const char *what)
{
	return ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName(what));
}

static void
rp_deadline(void *arg)
{
	struct rp_ticket *t = arg;
	/* The delegate is weak. Check it again and only notify the stock
	 * manager if the very same start still owns the deadline. */
	/* Never clear a newer ticket if a stop/start raced this timer. */
	id owner = rp_get(t->ctl, "delegate");
	if (rp_cancel(t->ctl, t->serial) && owner &&
	    object_getClass(owner) == objc_lookUpClass("RPScreenCaptureManagerIOS")) {
		/* 20F66 FigScreenCaptureController source-terminated status.
		 * Call the original handler directly: trace_failure would also
		 * cancel a second start with the same controller. */
		fprintf(stderr, "replay: no first video sample after 6s, source failed -12078\n");
		bump(counts.errors);
		counts.delegate_err = -12078;
		failure(owner, sel_registerName("screenCaptureController:didFailWithStatus:"), t->ctl, -12078);
	}
	((void (*)(id, SEL))objc_msgSend)(t->ctl, sel_registerName("release"));
	free(t);
}

static void
rp_begin(id self, SEL sel)
{
	id manager = rp_get(self, "delegate");
	struct rp_ticket *t = NULL;
	if (deliver && clear_screen && failure && manager &&
	    object_getClass(manager) == objc_lookUpClass("RPScreenCaptureManagerIOS")) t = calloc(1, sizeof(*t));
	if (t) {
		t->ctl = rp_get(self, "retain");
		pthread_mutex_lock(&rp_watch_lock);
		t->serial = rp_start(&rp_first, (uintptr_t)self);
		pthread_mutex_unlock(&rp_watch_lock);
	}
	rp_begin_native(self, sel);
	if (t) dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 6 * NSEC_PER_SEC), dispatch_get_main_queue(), t, rp_deadline);
}

static void
rp_stop(id self, SEL sel)
{
	rp_cancel(self, 0);
	rp_stop_native(self, sel);
}

static void
rp_suspend(id self, SEL sel)
{
	rp_cancel(self, 0);
	rp_suspend_native(self, sel);
}

static int
rp_watch_install(Class cls)
{
	size_t len = 0;
	uintptr_t base = (uintptr_t)_dyld_get_shared_cache_range(&len);
	if (!base || len < 0x1506da80) return 0;
	uintptr_t delta = base - 0x180000000;
	Method delegate = class_getInstanceMethod(cls, sel_registerName("delegate"));
	if (!delegate || (uintptr_t)method_getImplementation(delegate) != delta + 0x19506da7c) return 0;
	unsigned n = 0;
	Method *list = class_copyMethodList(cls, &n);
	Method start = NULL, stop = NULL, suspend = NULL;
	for (unsigned i = 0; i < n; ++i) {
		if (!signature(list[i], "@:")) continue;
		switch ((uintptr_t)method_getImplementation(list[i]) - delta) {
		case 0x19506d54c: start = list[i]; break;
		case 0x19506d93c: stop = list[i]; break;
		case 0x19506d9e4: suspend = list[i]; break;
		}
	}
	free(list);
	if (!start || !stop || !suspend) return 0;
	rp_begin_native = (void *)method_getImplementation(start);
	rp_stop_native = (void *)method_getImplementation(stop);
	rp_suspend_native = (void *)method_getImplementation(suspend);
	method_setImplementation(stop, (IMP)rp_stop);
	method_setImplementation(suspend, (IMP)rp_suspend);
	method_setImplementation(start, (IMP)rp_begin);
	return 1;
}
