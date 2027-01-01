/*
 * replay_display (on by default since 2027-01-02, =0: off), 20F66. Limit the virtual display at its source. Keep the
 * system clone, security policy, IOSurface handoff, encoder and stop path.
 * No panel readback, no extra image or rescale on the CPU. Only the system's
 * request can create a controller. Smaller or slower requests stay that way.
 */
#include <CoreGraphics/CGGeometry.h>
#include <CoreMedia/CMTime.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int rp_cancel(id controller, uint64_t serial);
#include "replay_observe.h"
#include "replay_watch.h"
#include "avc_register.h"

static CGSize
replay_size(CGSize s)
{
	double w = s.width, h = s.height;
	double shorter = w < h ? w : h, longer = w < h ? h : w;
	double scale = 1;

	if (!(w >= 2 && w <= 16384 && h >= 2 && h <= 16384)) {
		return s;
	}
	if (shorter > 720) {
		scale = 720 / shorter;
	}
	if (longer * scale > 1600) {
		scale = 1600 / longer;
	}
	/* Round down to even dimensions for the 4:2:0 encoder, in either orientation. */
	unsigned x = (unsigned)(w * scale) & ~1u, y = (unsigned)(h * scale) & ~1u;
	return x && y ? (CGSize){ x, y } : s;
}

static CMTime
replay_interval(CMTime t)
{
	if (CMTIME_IS_NUMERIC(t) && t.epoch == 0 && t.timescale > 0 && t.value > 0 &&
	    t.value <= (t.timescale - 1) / 30) {
		return (CMTime){ 1, 30, kCMTimeFlags_Valid, 0 };
	}
	return t;
}

typedef id (*replay_factory)(id, SEL, CGSize, CMTime);
static replay_factory original;

static id
replay_controller(id self, SEL sel, CGSize size, CMTime interval)
{
	static dispatch_once_t once;
	dispatch_once_f(&once, NULL, trace_manager);
	bump(counts.starts);
	CGSize out = replay_size(size);
	CMTime period = replay_interval(interval);
	id result = original(self, sel, out, period);

	fprintf(stderr, "replay: native request %.1fx%.1f -> %.1fx%.1f period=%lld/%d controller=%d extra-copy=0\n",
	    size.width, size.height, out.width, out.height, (long long)period.value, period.timescale, result != nil);
	return result;
}

static void
replay_install(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	static int checked;
	if (checked) {
		return;
	}
	Class cls = objc_lookUpClass("FigScreenCaptureController");
	if (!cls) {
		return;
	}
	checked = 1;
	Method m = class_getClassMethod(cls, sel_registerName("screenCaptureControllerWithSize:minIntervalBetweenFrames:"));
	if (!m || strcmp(method_getTypeEncoding(m), "@56@0:8{CGSize=dd}16{?=qiIq}32") != 0) {
		fprintf(stderr, "replay: unexpected Fig controller ABI, using original size and rate\n");
		return;
	}
	original = (replay_factory)method_getImplementation(m);
	if (original) {
		fprintf(stderr, "replay: first sample watchdog armed=%d\n", rp_watch_install(cls));
		method_setImplementation(m, (IMP)replay_controller);
		fprintf(stderr, "replay: size limit 720x1600 at most 30 fps\n");
	}
}

__attribute__((constructor))
static void
replay_init(void)
{
	const char *name = getprogname();
	/* The three observers look at the system's counters once a second and say them, and do nothing else: asked for by replay_trace=1. */
	const bool watch = avc_boot_word(" replay_trace=1");
	if (name && !strcmp(name, "replayd")) {
		if (watch) begin_observation(1, 0);
		if (avc_wanted()) {
			avc_register();
		}
		replay_install(NULL, 0);
		if (!original) {
			_dyld_register_func_for_add_image(replay_install);
		}
	}
	if (watch && name && (!strcmp(name, "mediaserverd") || !strcmp(name, "backboardd"))) {
		begin_observation(0, !strcmp(name, "mediaserverd"));
	}
}
