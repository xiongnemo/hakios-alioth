/*
 * ca_metal_probe.m -- (2026-12-06, R-9 S1) CoreAnimation's own Metal renderer, offscreen, on this port's Metal device,
 * from a root shell. backboardd is not touched: this is the compositor's code (+[CARenderer rendererWithMTLTexture:options:]
 * -> -_initWithMTLTexture:options: -> [texture device] -> CA::OGL::new_metal_context -> CA::OGL::Renderer, R-9 section 0.5)
 * run in an ordinary process, into a 512x512 BGRA8 IOSurface, then read back and checked.
 *
 *   ca_metal_probe [FRAMES] [--png] [--queue] [--plain] [--no-filters] [--no-text] [--no-caps] [--precompiled]
 *                  [--dump-air] [--ycbcr | --gray] [--timeout=S] [--effects] [--size=WxH] [--gl] [--no-metal]
 *                  [--no-memoryless] [--psnr=DB]
 *
 *   FRAMES         frames rendered (default 120): frame 1 is timed apart (pipelines made on first use), 2..FRAMES timed
 *   --png          the first frame written to /private/var/tmp/ca_metal_probe.png (ImageIO), for the PC to fetch -- the
 *                  layer tree's way up (row 0 its top) whichever way CA drew it (12-12; the texture's rows before);
 *                  with --gl also ca_metal_probe-gl.png and ca_metal_probe-diff.png (|Metal - GL| x 4)
 *   --queue        CA given this program's own MTLCommandQueue (kCARendererMetalCommandQueue): CA then makes no queue
 *                  of its own and -endFrame only commits. Default: no queue, CA makes one -- backboardd's road
 *                  (newCommandQueue, setGPUPriority:, setSubmissionQueue:, -commitAndWaitUntilSubmitted per frame)
 *   --plain        the destination a plain texture instead of one over an IOSurface (Metal)
 *   --no-filters   no CAFilter layers (the gaussian blur and the colour inversion)
 *   --no-text      no CATextLayer
 *   --no-caps      the device's capability answers not printed (CA's new_metal_context asks them anyway)
 *   --precompiled  CA_DISABLE_PRECOMPILED_PIPELINES left unset (CA then parses default.pipelinelib)
 *   --dump-air     HAKIOS_AIR_DUMP=/private/var/tmp/ca_metal_probe-air/: CA's specialised stage modules, for the PC (G8)
 *   --ycbcr        (12-07) cell (3, 2) is a '420f' IOSurface of pure red instead of the colour inversion: format 500's
 *                  road, the wallpaper's (boot with metal_ycbcr=1; ca_metal=1 turns it on in backboardd only)
 *   --gray         (12-13) cell (3, 2) is a dark square with an 'LA08' IOSurface over it (a white ring, grey + alpha):
 *                  format 30's road, AssistiveTouch's rings (boot with metal_gray_surfaces=1; refused without it)
 *   --timeout=S    a step that has not returned in S s (default 60; the first frame's render 2xS) ends the program (exit 3)
 *   (2026-12-12, S2.0 c, research s23 sec. 5 / PLAN A1e:)
 *   --effects      the effects tree instead of the plain one: a 4x4 grid over the whole destination, on a patterned
 *                  full-size image (a wallpaper's upload) -- a backdrop blur, a variable blur, colour saturation, hue
 *                  rotation, a colour matrix; blend modes (multiply, overlay, soft light, colour dodge, plus-darker,
 *                  plus-lighter, difference in a group, vibrant colour matrix: the ones CA does in the shader, by
 *                  framebuffer fetch); a soft shadow, a gradient mask, a gaussian blur. Checked: two orientation
 *                  markers, nothing left unwritten, the last frame = the first; its pixels are for --gl's comparison
 *   --size=WxH     the destination's size (64..4096 each; default 512x512): 1125x2436 is the panel's, the compositor's
 *                  bins and memory. The plain tree keeps its 512x512 corner (W and H at least 512 then)
 *   --gl           the same tree a second time through OpenGL ES, as the compositor draws without ca_metal=1:
 *                  +[CARenderer rendererWithEAGLContext:options:] on libhakios.gl's EAGLContext of API 3 in the window
 *                  server's road (HAKIOS_GL_SERVER=1, eagl.c), into an IOSurface attached as the display's are
 *                  (-attachImage:toCoreSurface:invertedRender:); after the Metal arm, whose freedreno has by then read its
 *                  switches. Then a PSNR per region of Metal against OpenGL ES, and both arms' CPU and frame-1 times
 *   --no-metal     with --gl: the OpenGL ES arm only (no Metal device registered)
 *   --no-memoryless CA_ENABLE_MEMORYLESS=0 (CA's own switch): CA's second attachment is not memoryless
 *   --psnr=DB      the level a region's PSNR is called low below (default 40)
 *
 * The device: Metal's own discovery first (MTLAddDevice asserts the array it makes), then libhakios.metal.dylib's
 * AliothMetalDevice -initWithAcceleratorPort: on IOAcceleratorES and MTLAddDevice -- as inject_ui.c metal_for_allowed()
 * and alioth_metal.m's ca_metal=1 do it. The environment CA reads first (R-9 section 1), each only if not set already:
 * X_LOG_FILE=stdout (CA's own x_log lines -- "Failed to create MTLCommandQueue", "Metal failed to load pipeline library"
 * -- on this output instead of os_log), CA_DISABLE_PRECOMPILED_PIPELINES=1, CA_DISABLE_TILE_SHADERS=1.
 *
 * The plain layer tree: a white root; a 4x3 grid of 112-pt cells -- solid, gradient, rounded corners + border, an image
 * made in code (nearest filter), opacity, a rotation, a shape layer, a mask, a gaussian blur, a hard shadow, group
 * opacity, a colour inversion -- and a CATextLayer strip. Before CA draws, the texture is cleared to magenta by a render
 * pass of this program (OpenGL ES: the surface filled and cleared), so a pixel CA never wrote is seen. Pixels are
 * compared at known places (both row orders: the one with more passes is taken and named), per region PASS / FAIL; the
 * IOSurface's CPU view is compared with the GPU's; the last frame with the first. The driver's own lines
 * (aliothmetal[ca_metal_probe PID]: ..., refused pipelines among them) come on this output too.
 *
 * Exit: 0 every region PASS, 1 a region FAILED, 2 a step failed, 3 a step timed out (the Metal arm's, or with --no-metal
 * the OpenGL ES arm's; the comparison never changes it). A signal is said with the step.
 */
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* IOKit's matching calls, declared here (linked with -framework IOKit) */
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOObjectRelease(mach_port_t object);

/* CoreAnimation's CAColorMatrix (20 floats, rows of r g b a and an offset), as +[NSValue valueWithCAColorMatrix:] takes it */
typedef struct {
	float m[20];
} ProbeColorMatrix;

/* what is sent by name to objects this program has no header for */
@interface NSObject (CAMetalProbe)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;      /* AliothMetalDevice (libhakios.metal.dylib) */
- (void *)mesaDevice;                                           /* its compiler library's device, NULL without one */
+ (id)filterWithType:(NSString *)type;                          /* CAFilter (QuartzCore, private) */
- (BOOL)hasMissingContent;                                      /* CARenderer (private) */
+ (NSValue *)valueWithCAColorMatrix:(ProbeColorMatrix)matrix;   /* NSValue (QuartzCore's category) */
/* EAGLContext, as libhakios.gl.dylib answers it in the window server's road (eagl.c) */
- (instancetype)initWithAPI:(NSUInteger)api properties:(id)properties;
- (void *)getMacroContextPrivate;
- (BOOL)attachImage:(NSUInteger)target toCoreSurface:(IOSurfaceRef)surface invertedRender:(BOOL)inverted;
@end

#define METAL_DRIVER "/redwood/lib/libhakios.metal.dylib"
#define GL_DRIVER "/redwood/lib/libhakios.gl.dylib"
#define OPENGLES "/System/Library/Frameworks/OpenGLES.framework/OpenGLES"
#define PNG_PATH "/private/var/tmp/ca_metal_probe.png"
#define PNG_GL_PATH "/private/var/tmp/ca_metal_probe-gl.png"
#define PNG_DIFF_PATH "/private/var/tmp/ca_metal_probe-diff.png"
#define AIR_DIR "/private/var/tmp/ca_metal_probe-air"

/* the destination's size (--size=WxH), the bytes of one of its rows as read back (tight), and as the IOSurface has them */
static int W = 512, H = 512;
static size_t BPR = 512 * 4, SURFACE_BPR = 512 * 4;

static const char *volatile g_step = "start";
static volatile long g_frame;           /* the frame being drawn, 0 outside the frames */
static unsigned g_timeout = 60;
static mach_timebase_info_data_t g_tb;
static CGColorSpaceRef g_srgb;

/* ---- steps, signals, time ---- */

static void
say_raw(const char *s)
{
	(void)write(STDOUT_FILENO, s, strlen(s));
}

static void
say_long(long v)
{
	char b[24];
	int i = (int)sizeof(b) - 1;
	unsigned long u = v < 0 ? (unsigned long)-v : (unsigned long)v;

	b[i] = '\0';
	do {
		b[--i] = (char)('0' + u % 10);
		u /= 10;
	} while (u != 0 && i > 1);
	if (v < 0) {
		b[--i] = '-';
	}
	say_raw(b + i);
}

static void
say_where(void)
{
	if (g_frame != 0) {
		say_raw("frame ");
		say_long(g_frame);
		say_raw(", ");
	}
	say_raw("step \"");
	say_raw(g_step);
	say_raw("\"");
}

static void
on_fatal(int sig)
{
	const char *name = sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL" :
	    sig == SIGTRAP ? "SIGTRAP (a trap: brk -- an ir3 error traps, 11-18)" : sig == SIGABRT ? "SIGABRT (an assert or abort)" :
	    sig == SIGFPE ? "SIGFPE" : "a signal";

	say_raw("ca_metal_probe: DIED of ");
	say_raw(name);
	say_raw(" in ");
	say_where();
	say_raw("\n");
	signal(sig, SIG_DFL);
	raise(sig);
}

static void
on_alarm(int sig)
{
	(void)sig;
	say_raw("ca_metal_probe: TIMEOUT: ");
	say_where();
	say_raw(" did not return in time (a hang: a wait in the driver or on the GPU) -- ended, exit 3\n");
	_exit(3);
}

static void
step(const char *name, unsigned seconds)
{
	g_step = name;
	alarm(seconds != 0 ? seconds : g_timeout);
}

static double
now_ms(void)
{
	return (double)mach_absolute_time() * g_tb.numer / g_tb.denom / 1e6;
}

static double
thread_cpu_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static double
process_cpu_ms(void)
{
	struct rusage ru;

	getrusage(RUSAGE_SELF, &ru);
	return (double)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1e3 +
	    (double)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e3;
}

static int
by_value(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y;
}

/* ---- the device ---- */

static const char *
own_method(const char *class_name, const char *selector)
{
	Class cls = objc_getClass(class_name);
	unsigned n = 0;
	Method *methods;
	BOOL found = NO;

	if (cls == Nil) {
		return "(no such class)";
	}
	methods = class_copyMethodList(cls, &n);
	for (unsigned i = 0; i < n; i++) {
		found = found || method_getName(methods[i]) == sel_registerName(selector);
	}
	free(methods);
	return found ? "the driver's own" : "NOT the driver's (Apple's base runs)";
}

static id<MTLDevice>
get_device(void)
{
	id<MTLDevice> found, again;
	id device;
	void (*add)(id);
	Class cls;
	mach_port_t service;
	double t0 = now_ms();

	step("MTLCreateSystemDefaultDevice (Metal's own discovery)", 0);
	found = MTLCreateSystemDefaultDevice();
	if (found != nil) {
		printf("probe: device: Metal found one by itself (%s, %s) -- used as it is, nothing registered\n",
		    found.name.UTF8String, object_getClassName(found));
		return found;
	}
	step("dlopen " METAL_DRIVER, 0);
	if (dlopen(METAL_DRIVER, RTLD_NOW) == NULL) {
		printf("probe: FAILED: %s will not load: %s\n", METAL_DRIVER, dlerror());
		return nil;
	}
	if ((cls = objc_getClass("AliothMetalDevice")) == Nil) {
		printf("probe: FAILED: %s has no AliothMetalDevice\n", METAL_DRIVER);
		return nil;
	}
	if ((add = (void (*)(id))dlsym(RTLD_DEFAULT, "MTLAddDevice")) == NULL) {
		printf("probe: FAILED: Metal has no MTLAddDevice\n");
		return nil;
	}
	step("IOServiceGetMatchingService(IOAcceleratorES)", 0);
	if ((service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("IOAcceleratorES"))) == MACH_PORT_NULL) {
		printf("probe: FAILED: no IOAcceleratorES service to hand the device\n");
		return nil;
	}
	step("-[AliothMetalDevice initWithAcceleratorPort:]", 0);
	device = [[cls alloc] initWithAcceleratorPort:service];
	IOObjectRelease(service);
	if (device == nil) {
		printf("probe: FAILED: the device would not start (-initWithAcceleratorPort: gave nil)\n");
		return nil;
	}
	if ([device respondsToSelector:@selector(mesaDevice)] && [device mesaDevice] == NULL) {
		printf("probe: FAILED: the device has no compiler library (libhakios.air, a started GPU): CA would get no "
		       "pipeline and ends its process on one it does not get\n");
		return nil;
	}
	step("MTLAddDevice", 0);
	add(device);
	step("MTLCreateSystemDefaultDevice (after MTLAddDevice)", 0);
	again = MTLCreateSystemDefaultDevice();
	printf("probe: device: %s (%s) started and registered in %.1f ms; MTLCreateSystemDefaultDevice now answers %s\n",
	    ((id<MTLDevice>)device).name.UTF8String, object_getClassName(device), now_ms() - t0,
	    again == nil ? "nil" : again == (id<MTLDevice>)device ? "this device" : "ANOTHER object");
	return (id<MTLDevice>)device;
}

/* what CA's new_metal_context reads (R-9 section 1/3), as this device answers it */
static void
print_caps(id<MTLDevice> dev)
{
	static const long families[] = { 1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 3001, 3002, 3003, 5001 };
	static const char *const flags[] = {
		"supportsTileShaders", "supportsMemorylessRenderTargets", "supportsRasterOrderGroups",
		"areRasterOrderGroupsSupported", "supportsSIMDGroup", "supportsNativeHardwareFP16",
		"supportsYCBCRFormats12", "supportsYCBCRPackedFormats12", "supportsExtendedXR10Formats",
	};
	static const char *const counts[] = {
		"maxFragmentTextures", "maxFragmentSamplers", "maxColorAttachments", "maxTextureWidth2D",
		"maxTextureHeight2D", "minConstantBufferAlignmentBytes", "iosurfaceReadOnlyTextureAlignmentBytes",
		"deviceLinearReadOnlyTextureAlignmentBytes",
	};
	char line[1024];
	size_t n = 0;

	step("capability answers", 0);
	n += (size_t)snprintf(line + n, sizeof(line) - n, "probe: caps: supportsFamily:");
	for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
		n += (size_t)snprintf(line + n, sizeof(line) - n, " %ld=%s", families[i],
		    [dev supportsFamily:(MTLGPUFamily)families[i]] ? "YES" : "no");
	}
	printf("%s\n", line);
	n = 0;
	n += (size_t)snprintf(line + n, sizeof(line) - n, "probe: caps:");
	for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]) && n < sizeof(line); i++) {
		SEL sel = sel_registerName(flags[i]);

		if ([(id)dev respondsToSelector:sel]) {
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s=%s", flags[i],
			    ((BOOL (*)(id, SEL))objc_msgSend)(dev, sel) ? "YES" : "no");
		}
	}
	printf("%s\n", line);
	n = 0;
	n += (size_t)snprintf(line + n, sizeof(line) - n, "probe: caps:");
	for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]) && n < sizeof(line); i++) {
		SEL sel = sel_registerName(counts[i]);

		if ([(id)dev respondsToSelector:sel]) {
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s=%lu", counts[i],
			    (unsigned long)((NSUInteger (*)(id, SEL))objc_msgSend)(dev, sel));
		}
	}
	if ([(id)dev respondsToSelector:@selector(vendorName)] && n < sizeof(line)) {
		NSString *vendor = ((NSString * (*)(id, SEL))objc_msgSend)(dev, @selector(vendorName));

		snprintf(line + n, sizeof(line) - n, " vendorName=\"%s\"", vendor.UTF8String ?: "(nil)");
	}
	printf("%s\n", line);
}

/* ---- the layer trees ---- */

/* (12-12) the regions whose pixels the two arms' comparison takes apart (--gl): the cells of whichever tree was built */
typedef struct {
	const char *name;
	CGRect r;               /* in the layer tree: from the root's top-left, y down */
} Area;

static Area areas[24];
static int nareas;

static void
add_area(const char *name, CGRect r)
{
	if (nareas < (int)(sizeof(areas) / sizeof(areas[0]))) {
		areas[nareas++] = (Area){ name, r };
	}
}

static CGColorRef
rgb(int r, int g, int b)
{
	CGFloat c[4] = { r / 255.0, g / 255.0, b / 255.0, 1.0 };

	return (CGColorRef)CFAutorelease(CGColorCreate(g_srgb, c));
}

static CGRect
cell(int i, int j)
{
	return CGRectMake(14 + 124 * i, 14 + 124 * j, 112, 112);
}

/* a w x h RGBA picture of `fill(x, y, pixel)`'s pixels, premultiplied, row 0 the top */
static CGImageRef
image_of(int w, int h, void (^fill)(int x, int y, uint8_t *q))
{
	uint8_t *p = malloc((size_t)w * h * 4);
	CFDataRef data;
	CGDataProviderRef provider;
	CGImageRef image;

	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			fill(x, y, p + ((size_t)y * w + x) * 4);
		}
	}
	data = CFDataCreate(NULL, p, (CFIndex)w * h * 4);
	free(p);
	provider = CGDataProviderCreateWithCFData(data);
	image = CGImageCreate((size_t)w, (size_t)h, 8, 32, (size_t)w * 4, g_srgb,
	    (CGBitmapInfo)kCGImageAlphaPremultipliedLast, provider, NULL, false, kCGRenderingIntentDefault);
	CGDataProviderRelease(provider);
	CFRelease(data);
	return image;
}

/* 64x64, its quadrants red / green (top) and blue / black (bottom), row 0 the top */
static CGImageRef
quad_image(void)
{
	return image_of(64, 64, ^(int x, int y, uint8_t *q) {
		int top = y < 32, left = x < 32;

		q[0] = top && left ? 255 : 0;
		q[1] = top && !left ? 255 : 0;
		q[2] = !top && left ? 255 : 0;
		q[3] = 255;
	});
}

/* (12-12, --effects) bands of eight hues `band` pixels wide, every other `band`-high row of them at half brightness */
static CGImageRef
pattern_image(int w, int h, int band)
{
	static const uint8_t hues[8][3] = { { 230, 40, 40 }, { 240, 150, 30 }, { 230, 220, 40 }, { 60, 200, 70 },
					    { 40, 190, 200 }, { 50, 90, 230 }, { 150, 60, 220 }, { 220, 60, 160 } };

	return image_of(w, h, ^(int x, int y, uint8_t *q) {
		const uint8_t *c = hues[(x / band) % 8];
		int dark = (y / band) & 1;

		q[0] = dark ? c[0] / 2 : c[0];
		q[1] = dark ? c[1] / 2 : c[1];
		q[2] = dark ? c[2] / 2 : c[2];
		q[3] = 255;
	});
}

/* (12-12, --effects) 64x64 white whose opacity rises from 0 at the left to 255 at the right: a variable blur's mask */
static CGImageRef
ramp_image(void)
{
	return image_of(64, 64, ^(int x, int y, uint8_t *q) {
		(void)y;
		q[0] = q[1] = q[2] = q[3] = (uint8_t)(x * 255 / 63);
	});
}

static id
make_filter(const char *symbol, NSString *fallback)
{
	Class cls = NSClassFromString(@"CAFilter");
	__unsafe_unretained NSString *const *name = (__unsafe_unretained NSString *const *)dlsym(RTLD_DEFAULT, symbol);

	if (cls == Nil || ![cls respondsToSelector:@selector(filterWithType:)]) {
		return nil;
	}
	return [cls filterWithType:name != NULL && *name != nil ? *name : fallback];
}

static CALayer *
plain(CGRect frame, CGColorRef colour)
{
	CALayer *l = [CALayer layer];

	l.frame = frame;
	l.backgroundColor = colour;
	return l;
}

static CALayer *
picture(CGRect frame, CGImageRef image)
{
	CALayer *l = [CALayer layer];

	l.frame = frame;
	l.contents = (__bridge id)image;
	l.contentsGravity = kCAGravityResize;
	return l;
}

/*
 * (12-07, --ycbcr) A '420f' IOSurface (8-bit 4:2:0, full range, no matrix attached: BT.601) filled with pure red -- Y 76,
 * Cb 85, Cr 255 -- as a layer's contents: what CoreAnimation asks of the device as MTLPixelFormatYCBCR8_420_2P (500),
 * the wallpaper's road (alioth_metal.m metal_ycbcr=1). Rows at 64 bytes, as the GPU wants. NULL if it cannot be made.
 */
static IOSurfaceRef
ycbcr_red_surface(int w, int h)
{
	size_t luma_row = ((size_t)w + 63) & ~(size_t)63, chroma_row = ((size_t)w + 63) & ~(size_t)63;
	size_t luma_size = luma_row * (size_t)h, chroma_size = chroma_row * (size_t)(h / 2);
	NSDictionary *luma = @{ (id)kIOSurfacePlaneWidth: @(w), (id)kIOSurfacePlaneHeight: @(h),
		(id)kIOSurfacePlaneBytesPerElement: @1, (id)kIOSurfacePlaneBytesPerRow: @(luma_row),
		(id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneSize: @(luma_size) };
	NSDictionary *chroma = @{ (id)kIOSurfacePlaneWidth: @(w / 2), (id)kIOSurfacePlaneHeight: @(h / 2),
		(id)kIOSurfacePlaneBytesPerElement: @2, (id)kIOSurfacePlaneBytesPerRow: @(chroma_row),
		(id)kIOSurfacePlaneOffset: @(luma_size), (id)kIOSurfacePlaneSize: @(chroma_size) };
	NSDictionary *props = @{ (id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
		(id)kIOSurfacePixelFormat: @(0x34323066u /* '420f' */), (id)kIOSurfacePlaneInfo: @[ luma, chroma ],
		(id)kIOSurfaceAllocSize: @(luma_size + chroma_size) };
	IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);

	if (s == NULL) {
		printf("probe: tree: --ycbcr: IOSurfaceCreate ('420f' %dx%d) gave NULL\n", w, h);
		return NULL;
	}
	IOSurfaceLock(s, 0, NULL);
	uint8_t *y = IOSurfaceGetBaseAddressOfPlane(s, 0), *c = IOSurfaceGetBaseAddressOfPlane(s, 1);

	memset(y, 76, IOSurfaceGetBytesPerRowOfPlane(s, 0) * IOSurfaceGetHeightOfPlane(s, 0));
	for (size_t row = 0; row < IOSurfaceGetHeightOfPlane(s, 1); row++) {
		uint8_t *p = c + row * IOSurfaceGetBytesPerRowOfPlane(s, 1);

		for (size_t i = 0; i < IOSurfaceGetWidthOfPlane(s, 1); i++) {
			p[2 * i] = 85;          /* Cb */
			p[2 * i + 1] = 255;     /* Cr */
		}
	}
	IOSurfaceUnlock(s, 0, NULL);
	return s;
}

/*
 * (12-13, --gray) An 'LA08' IOSurface (grey + alpha, 2 bytes a pixel, rows at 64 bytes, as CoreUI's atlases) holding a
 * white ring, premultiplied (grey = alpha, so the byte order does not matter): what AssistiveTouch's button draws its
 * rings from, and what CoreAnimation asks of the device as MTLPixelFormatRG8Unorm (30) -- refused before
 * metal_gray_surfaces=1 (alioth_drawable.m), so under ca_metal=1 the rings were missing. NULL if it cannot be made.
 */
static IOSurfaceRef
la08_ring_surface(int w, int h)
{
	size_t row = ((size_t)w * 2 + 63) & ~(size_t)63;
	NSDictionary *props = @{ (id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @2,
		(id)kIOSurfaceBytesPerRow: @(row), (id)kIOSurfacePixelFormat: @(0x4c413038u /* 'LA08' */),
		(id)kIOSurfaceAllocSize: @(row * (size_t)h) };
	IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);

	if (s == NULL) {
		printf("probe: tree: --gray: IOSurfaceCreate ('LA08' %dx%d) gave NULL\n", w, h);
		return NULL;
	}
	IOSurfaceLock(s, 0, NULL);
	uint8_t *p = IOSurfaceGetBaseAddress(s);
	size_t bpr = IOSurfaceGetBytesPerRow(s);

	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			double r = hypot(x - w / 2.0 + 0.5, y - h / 2.0 + 0.5);
			uint8_t a = r > w * 0.30 && r < w * 0.42 ? 255 : 0;

			p[(size_t)y * bpr + 2 * (size_t)x] = a;
			p[(size_t)y * bpr + 2 * (size_t)x + 1] = a;
		}
	}
	IOSurfaceUnlock(s, 0, NULL);
	return s;
}

static BOOL g_gray;     /* --gray */
static BOOL g_ycbcr;    /* --ycbcr */
static BOOL g_quiet;    /* (12-12) the second arm's tree: what was made is not said again */

static CALayer *
build_tree(BOOL filters, BOOL text)
{
	CALayer *root = plain(CGRectMake(0, 0, W, H), rgb(255, 255, 255));
	CGColorRef white = rgb(255, 255, 255), black = rgb(0, 0, 0), red = rgb(255, 0, 0);
	static const char *const names[3][4] = { { "solid", "gradient", "rounded+border", "image" },
						 { "opacity", "transform", "shape", "mask" },
						 { "blur", "shadow", "group opacity", "colorInvert" } };

	nareas = 0;
	for (int j = 0; j < 3; j++) {
		for (int i = 0; i < 4; i++) {
			add_area(j == 2 && i == 3 && g_ycbcr ? "ycbcr 420f" : j == 2 && i == 3 && g_gray ? "gray la08" : names[j][i],
			    cell(i, j));
		}
	}
	if (text) {
		add_area("text", CGRectMake(14, 392, 484, 100));
	}
	root.opaque = YES;
	/* row 0: solid, gradient, rounded corners + border, image */
	[root addSublayer:plain(cell(0, 0), red)];

	CAGradientLayer *gradient = [CAGradientLayer layer];
	gradient.frame = cell(1, 0);
	gradient.colors = @[ (__bridge id)red, (__bridge id)rgb(0, 0, 255) ];
	gradient.startPoint = CGPointMake(0.5, 0);
	gradient.endPoint = CGPointMake(0.5, 1);
	[root addSublayer:gradient];

	CALayer *rounded = plain(cell(2, 0), rgb(0, 200, 0));
	rounded.cornerRadius = 28;
	rounded.borderWidth = 8;
	rounded.borderColor = rgb(255, 255, 0);
	rounded.masksToBounds = YES;
	[root addSublayer:rounded];

	CGImageRef image = quad_image();
	CALayer *pic = picture(cell(3, 0), image);
	pic.magnificationFilter = kCAFilterNearest;
	CGImageRelease(image);
	[root addSublayer:pic];

	/* row 1: opacity, rotation, shape, mask */
	CALayer *half = plain(cell(0, 1), rgb(0, 0, 255));
	half.opacity = 0.5f;
	[root addSublayer:half];

	CALayer *turned = [CALayer layer];
	turned.bounds = CGRectMake(0, 0, 80, 80);
	turned.position = CGPointMake(CGRectGetMidX(cell(1, 1)), CGRectGetMidY(cell(1, 1)));
	turned.backgroundColor = rgb(255, 128, 0);
	turned.transform = CATransform3DMakeRotation(M_PI_4, 0, 0, 1);
	[root addSublayer:turned];

	CAShapeLayer *shape = [CAShapeLayer layer];
	CGPathRef circle = CGPathCreateWithEllipseInRect(CGRectMake(16, 16, 80, 80), NULL);
	shape.frame = cell(2, 1);
	shape.path = circle;
	shape.fillColor = rgb(0, 255, 255);
	shape.strokeColor = NULL;
	CGPathRelease(circle);
	[root addSublayer:shape];

	CALayer *masked = plain(cell(3, 1), rgb(0, 128, 128));
	masked.mask = plain(CGRectMake(0, 0, 56, 112), black);
	[root addSublayer:masked];

	/* row 2: gaussian blur, hard shadow, group opacity, colour inversion */
	if (filters) {
		id blur = make_filter("kCAFilterGaussianBlur", @"gaussianBlur");
		CALayer *blurred = plain(cell(0, 2), white);

		[blurred addSublayer:plain(CGRectMake(28, 28, 56, 56), black)];
		[blur setValue:@8 forKey:@"inputRadius"];
		blurred.filters = blur != nil ? @[ blur ] : nil;
		[root addSublayer:blurred];
		if (!g_quiet) {
			printf("probe: tree: gaussianBlur filter %s\n", blur != nil ? "made (inputRadius 8)" : "NOT MADE (no CAFilter)");
		}
	}

	CALayer *shadowed = plain(CGRectMake(cell(1, 2).origin.x + 24, cell(1, 2).origin.y + 24, 64, 64), rgb(0, 160, 0));
	shadowed.shadowColor = black;
	shadowed.shadowOpacity = 1;
	shadowed.shadowRadius = 0;
	shadowed.shadowOffset = CGSizeMake(10, 0);
	[root addSublayer:shadowed];

	CALayer *group = [CALayer layer];
	group.frame = cell(2, 2);
	group.allowsGroupOpacity = YES;
	group.opacity = 0.5f;
	[group addSublayer:plain(CGRectMake(8, 8, 64, 64), red)];
	[group addSublayer:plain(CGRectMake(40, 40, 64, 64), red)];
	[root addSublayer:group];

	if (g_ycbcr) {
		/* (--ycbcr) cell (3, 2) is the '420f' surface instead of the colour inversion */
		IOSurfaceRef s = ycbcr_red_surface(112, 112);

		if (s != NULL) {
			CALayer *video = [CALayer layer];

			video.frame = cell(3, 2);
			video.contents = (__bridge id)s;
			video.contentsGravity = kCAGravityResize;
			[root addSublayer:video];
			CFRelease(s);
			if (!g_quiet) {
				printf("probe: tree: a '420f' IOSurface layer (Y 76, Cb 85, Cr 255: full-range BT.601 red) in cell (3, 2)\n");
			}
		}
	} else if (g_gray) {
		/* (--gray) cell (3, 2): the dark disc of AssistiveTouch's button, and over it the 'LA08' ring */
		IOSurfaceRef s = la08_ring_surface(112, 112);

		[root addSublayer:plain(cell(3, 2), rgb(30, 60, 120))];
		if (s != NULL) {
			CALayer *ring = [CALayer layer];

			ring.frame = cell(3, 2);
			ring.contents = (__bridge id)s;
			ring.contentsGravity = kCAGravityResize;
			[root addSublayer:ring];
			CFRelease(s);
			if (!g_quiet) {
				printf("probe: tree: an 'LA08' IOSurface layer (a white ring, grey + alpha) over a dark square in cell (3, 2)\n");
			}
		}
	} else if (filters) {
		id invert = make_filter("kCAFilterColorInvert", @"colorInvert");
		CALayer *inverted = plain(cell(3, 2), rgb(255, 255, 0));

		inverted.filters = invert != nil ? @[ invert ] : nil;
		[root addSublayer:inverted];
		if (!g_quiet) {
			printf("probe: tree: colorInvert filter %s\n", invert != nil ? "made" : "NOT MADE (no CAFilter)");
		}
	}

	/* the text strip */
	if (text) {
		CATextLayer *words = [CATextLayer layer];

		words.frame = CGRectMake(14, 392, 484, 100);
		words.backgroundColor = white;
		words.foregroundColor = black;
		words.string = @"CARenderer Metal 0123";
		words.fontSize = 44;
		words.contentsScale = 1;
		words.alignmentMode = kCAAlignmentLeft;
		[root addSublayer:words];
	}
	return root;
}

/* (12-12, --effects) cell (i, j) of a 4x4 grid over the whole destination, 12 pt apart */
static CGRect
fx_cell(int i, int j)
{
	CGFloat m = 12, cw = floor((W - 5 * m) / 4), ch = floor((H - 5 * m) / 4);

	return CGRectMake(m + i * (cw + m), m + j * (ch + m), cw, ch);
}

static void
fx_said(const char *name, const char *how)
{
	if (!g_quiet) {
		printf("probe: tree: effects: %-20s %s\n", name, how);
	}
}

/* a CAFilter with a colour matrix (inputColorMatrix), or nil */
static id
matrix_filter(const char *symbol, NSString *fallback, const float m[20])
{
	id filter = make_filter(symbol, fallback);
	ProbeColorMatrix cm;

	if (filter == nil || ![NSValue respondsToSelector:@selector(valueWithCAColorMatrix:)]) {
		return nil;
	}
	memcpy(cm.m, m, sizeof(cm.m));
	[filter setValue:[NSValue valueWithCAColorMatrix:cm] forKey:@"inputColorMatrix"];
	return filter;
}

/* a layer of `colour` over what is under it through blend mode `symbol` (its compositingFilter) */
static CALayer *
blend_layer(CGRect frame, CGColorRef colour, const char *symbol, NSString *fallback, const char *name)
{
	CALayer *l = plain(frame, colour);
	id f = make_filter(symbol, fallback);

	l.compositingFilter = f;
	fx_said(name, f != nil ? "made (compositingFilter)" : "NOT MADE (no such CAFilter): a plain layer");
	return l;
}

/*
 * (12-12, --effects) THE EFFECTS TREE: what makes CoreAnimation's Metal compositor do more than draw pictures -- passes
 * of its own (blurs, a backdrop), colour matrices, and blend modes it does in the shader by framebuffer fetch -- over a
 * patterned picture as large as the destination (a wallpaper). Each cell is a region of the comparison (--gl); two
 * markers (red at the top-left, blue at the bottom-right) say which way up each arm drew.
 */
static CALayer *
build_effects_tree(void)
{
	CGImageRef wall = pattern_image(W, H, 16), small = pattern_image(64, 64, 8), ramp = ramp_image();
	CALayer *root = picture(CGRectMake(0, 0, W, H), wall);
	CGRect c;
	id f;

	CGImageRelease(wall);
	root.magnificationFilter = kCAFilterNearest;
	root.opaque = YES;
	nareas = 0;
	[root addSublayer:plain(CGRectMake(0, 0, 6, 6), rgb(255, 0, 0))];
	[root addSublayer:plain(CGRectMake(W - 6, H - 6, 6, 6), rgb(0, 0, 255))];

	/* row 0: passes and colour matrices */
	c = fx_cell(0, 0);
	add_area("backdrop blur", c);
	{
		Class backdrop = NSClassFromString(@"CABackdropLayer");
		CALayer *b = backdrop != Nil ? [backdrop layer] : plain(c, rgb(128, 128, 128));

		f = make_filter("kCAFilterGaussianBlur", @"gaussianBlur");
		[f setValue:@12 forKey:@"inputRadius"];
		b.frame = c;
		b.filters = f != nil ? @[ f ] : nil;
		[root addSublayer:b];
		fx_said("backdrop blur", backdrop == Nil ? "NOT MADE (no CABackdropLayer): a grey layer" : f != nil ?
		    "made (CABackdropLayer, gaussianBlur 12)" : "a CABackdropLayer without its blur (no CAFilter)");
	}
	c = fx_cell(1, 0);
	add_area("variable blur", c);
	{
		CALayer *l = picture(c, small);

		f = make_filter("kCAFilterVariableBlur", @"variableBlur");
		[f setValue:@16 forKey:@"inputRadius"];
		[f setValue:(__bridge id)ramp forKey:@"inputMaskImage"];
		l.filters = f != nil ? @[ f ] : nil;
		[root addSublayer:l];
		fx_said("variable blur", f != nil ? "made (variableBlur 16, a left-to-right mask)" : "NOT MADE (no CAFilter)");
	}
	c = fx_cell(2, 0);
	add_area("saturate", c);
	{
		CALayer *l = picture(c, small);

		f = make_filter("kCAFilterColorSaturate", @"colorSaturate");
		[f setValue:@0.2 forKey:@"inputAmount"];
		l.filters = f != nil ? @[ f ] : nil;
		[root addSublayer:l];
		fx_said("saturate", f != nil ? "made (colorSaturate 0.2)" : "NOT MADE (no CAFilter)");
	}
	c = fx_cell(3, 0);
	add_area("hue rotate", c);
	{
		CALayer *l = picture(c, small);

		f = make_filter("kCAFilterColorHueRotate", @"colorHueRotate");
		[f setValue:@(M_PI_2) forKey:@"inputAngle"];
		l.filters = f != nil ? @[ f ] : nil;
		[root addSublayer:l];
		fx_said("hue rotate", f != nil ? "made (colorHueRotate pi/2)" : "NOT MADE (no CAFilter)");
	}

	/* row 1: blend modes over the picture */
	c = fx_cell(0, 1);
	add_area("multiply", c);
	[root addSublayer:blend_layer(CGRectInset(c, 8, 8), rgb(60, 160, 255), "kCAFilterMultiplyBlendMode",
	    @"multiplyBlendMode", "multiply")];
	c = fx_cell(1, 1);
	add_area("overlay", c);
	[root addSublayer:blend_layer(CGRectInset(c, 8, 8), rgb(200, 120, 40), "kCAFilterOverlayBlendMode",
	    @"overlayBlendMode", "overlay")];
	c = fx_cell(2, 1);
	add_area("soft light", c);
	[root addSublayer:blend_layer(CGRectInset(c, 8, 8), rgb(240, 240, 120), "kCAFilterSoftLightBlendMode",
	    @"softLightBlendMode", "soft light")];
	c = fx_cell(3, 1);
	add_area("colour dodge", c);
	[root addSublayer:blend_layer(CGRectInset(c, 8, 8), rgb(90, 90, 160), "kCAFilterColorDodgeBlendMode",
	    @"colorDodgeBlendMode", "colour dodge")];

	/* row 2: the vibrancy blends, a colour matrix */
	c = fx_cell(0, 2);
	add_area("plus darker", c);
	[root addSublayer:blend_layer(CGRectInset(c, 8, 8), rgb(150, 150, 150), "kCAFilterPlusD", @"plusD",
	    "plus darker")];
	c = fx_cell(1, 2);
	add_area("plus lighter", c);
	[root addSublayer:blend_layer(CGRectInset(c, 8, 8), rgb(70, 70, 70), "kCAFilterPlusL", @"plusL",
	    "plus lighter")];
	c = fx_cell(2, 2);
	add_area("colour matrix", c);
	{
		static const float swap[20] = { 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0 };
		CALayer *l = picture(c, small);

		f = matrix_filter("kCAFilterColorMatrix", @"colorMatrix", swap);
		l.filters = f != nil ? @[ f ] : nil;
		[root addSublayer:l];
		fx_said("colour matrix", f != nil ? "made (colorMatrix: red and blue swapped)" :
		    "NOT MADE (no CAFilter or no valueWithCAColorMatrix:)");
	}
	c = fx_cell(3, 2);
	add_area("vibrant matrix", c);
	{
		static const float grey[20] = { 0.30f, 0.59f, 0.11f, 0, 0, 0.30f, 0.59f, 0.11f, 0, 0,
						0.30f, 0.59f, 0.11f, 0, 0.10f, 0, 0, 0, 1, 0 };
		CALayer *l = plain(CGRectInset(c, 8, 8), rgb(230, 230, 230));

		f = matrix_filter("kCAFilterVibrantColorMatrix", @"vibrantColorMatrix", grey);
		l.compositingFilter = f;
		[root addSublayer:l];
		fx_said("vibrant matrix", f != nil ? "made (vibrantColorMatrix compositingFilter, a bluish grey)" :
		    "NOT MADE: a plain layer");
	}

	/* row 3: a soft shadow, a gradient mask, a gaussian blur, a blend inside a group */
	c = fx_cell(0, 3);
	add_area("soft shadow", c);
	{
		CALayer *l = plain(CGRectInset(c, c.size.width / 4, c.size.height / 4), rgb(250, 250, 250));

		l.shadowColor = rgb(0, 0, 0);
		l.shadowOpacity = 0.8f;
		l.shadowRadius = 10;
		l.shadowOffset = CGSizeMake(6, 6);
		[root addSublayer:l];
	}
	c = fx_cell(1, 3);
	add_area("gradient mask", c);
	{
		CALayer *l = picture(c, small);
		CAGradientLayer *mask = [CAGradientLayer layer];

		mask.frame = CGRectMake(0, 0, c.size.width, c.size.height);
		mask.colors = @[ (__bridge id)rgb(0, 0, 0), (__bridge id)CFAutorelease(CGColorCreate(g_srgb,
		    (const CGFloat[]){ 0, 0, 0, 0 })) ];
		mask.startPoint = CGPointMake(0, 0.5);
		mask.endPoint = CGPointMake(1, 0.5);
		l.mask = mask;
		[root addSublayer:l];
	}
	c = fx_cell(2, 3);
	add_area("gaussian blur", c);
	{
		CALayer *l = plain(c, rgb(255, 255, 255));

		[l addSublayer:plain(CGRectInset(CGRectMake(0, 0, c.size.width, c.size.height), c.size.width / 4,
		    c.size.height / 4), rgb(0, 0, 0))];
		f = make_filter("kCAFilterGaussianBlur", @"gaussianBlur");
		[f setValue:@6 forKey:@"inputRadius"];
		l.filters = f != nil ? @[ f ] : nil;
		[root addSublayer:l];
	}
	c = fx_cell(3, 3);
	add_area("difference group", c);
	{
		CALayer *group = [CALayer layer];
		CGFloat w = c.size.width, h = c.size.height;

		group.frame = c;
		group.allowsGroupOpacity = YES;
		group.opacity = 0.7f;
		[group addSublayer:plain(CGRectMake(0, 0, w * 0.6, h * 0.6), rgb(255, 40, 40))];
		[group addSublayer:blend_layer(CGRectMake(w * 0.4, h * 0.4, w * 0.6, h * 0.6), rgb(0, 200, 255),
		    "kCAFilterDifferenceBlendMode", @"differenceBlendMode", "difference group")];
		[root addSublayer:group];
	}
	CGImageRelease(small);
	CGImageRelease(ramp);
	return root;
}

/* ---- the checks ---- */

typedef struct {
	const char *region, *what;
	int x, y;               /* in the layer tree: from the root's top-left, y down */
	int luma;               /* 1: lo[0]..hi[0] is a range of luma; 0: lo..hi per channel r, g, b */
	int lo[3], hi[3];
} Check;

static Check checks[64];
static int nchecks;
static const char *regions[24];
static int nregions;

static void
add_region(const char *region)
{
	for (int i = 0; i < nregions; i++) {
		if (strcmp(regions[i], region) == 0) {
			return;
		}
	}
	regions[nregions++] = region;
}

static int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static void
want_range(const char *region, int x, int y, int rlo, int rhi, int glo, int ghi, int blo, int bhi, const char *what)
{
	checks[nchecks++] = (Check){ region, what, x, y, 0, { rlo, glo, blo }, { rhi, ghi, bhi } };
	add_region(region);
}

static void
want(const char *region, int x, int y, int r, int g, int b, int tol, const char *what)
{
	want_range(region, x, y, clamp8(r - tol), clamp8(r + tol), clamp8(g - tol), clamp8(g + tol), clamp8(b - tol),
	    clamp8(b + tol), what);
}

static void
want_luma(const char *region, int x, int y, int lo, int hi, const char *what)
{
	checks[nchecks++] = (Check){ region, what, x, y, 1, { lo, 0, 0 }, { hi, 0, 0 } };
	add_region(region);
}

static void
make_checks(BOOL filters, BOOL text)
{
	nchecks = nregions = 0;
	want("background", 6, 6, 255, 255, 255, 8, "root, top-left margin");
	want("background", 132, 132, 255, 255, 255, 8, "root, between cells");
	want("background", 505, 256, 255, 255, 255, 8, "root, right margin");
	want("background", 256, 380, 255, 255, 255, 8, "root, above the text strip");
	want("solid", 70, 70, 255, 0, 0, 16, "centre");
	want("solid", 18, 18, 255, 0, 0, 16, "near its corner");
	want("gradient", 194, 20, 242, 0, 13, 40, "top (red end)");
	want_range("gradient", 194, 70, 88, 212, 0, 40, 88, 212, "middle (mixed)");
	want("gradient", 194, 120, 13, 0, 242, 40, "bottom (blue end)");
	want("rounded+border", 318, 70, 0, 200, 0, 16, "centre");
	want("rounded+border", 265, 70, 255, 255, 0, 24, "left border");
	want("rounded+border", 318, 17, 255, 255, 0, 24, "top border");
	want("rounded+border", 264, 16, 255, 255, 255, 16, "corner cut away");
	want("image", 414, 42, 255, 0, 0, 16, "top-left quadrant");
	want("image", 470, 42, 0, 255, 0, 16, "top-right quadrant");
	want("image", 414, 98, 0, 0, 255, 16, "bottom-left quadrant");
	want("image", 470, 98, 0, 0, 0, 16, "bottom-right quadrant");
	want("opacity", 70, 194, 128, 128, 255, 14, "blue at 0.5 over white");
	want("transform", 194, 194, 255, 128, 0, 20, "centre");
	want("transform", 194, 150, 255, 128, 0, 24, "rotated corner reaches up");
	want("transform", 160, 160, 255, 255, 255, 16, "unrotated corner is empty");
	want("shape", 318, 194, 0, 255, 255, 16, "circle centre");
	want("shape", 318, 160, 0, 255, 255, 16, "inside the circle");
	want("shape", 268, 144, 255, 255, 255, 16, "outside the circle");
	want("mask", 414, 194, 0, 128, 128, 16, "inside the mask");
	want("mask", 470, 194, 255, 255, 255, 16, "masked out");
	if (filters) {
		want_luma("blur", 70, 318, 0, 60, "centre of the black square");
		want_luma("blur", 44, 318, 12, 200, "2.5 px inside the edge: lighter than black");
		want_luma("blur", 39, 318, 55, 243, "2.5 px outside the edge: darker than white");
		if (!g_ycbcr && !g_gray) {
			want("colorInvert", 442, 318, 0, 0, 255, 20, "yellow inverted to blue");
		}
	}
	if (g_gray) {
		want("gray la08", 442, 318, 30, 60, 120, 24, "the ring's hole: the dark square");
		want("gray la08", 482, 318, 255, 255, 255, 56, "on the ring, right of the centre: white (an 'LA08' surface, format 30)");
		want("gray la08", 442, 278, 255, 255, 255, 56, "on the ring, above the centre: white");
	}
	if (g_ycbcr) {
		want("ycbcr 420f", 442, 318, 255, 0, 0, 24, "full-range BT.601 red through format 500 (metal_ycbcr=1)");
		want("ycbcr 420f", 400, 276, 255, 0, 0, 24, "near its corner");
	}
	want("shadow", 194, 318, 0, 160, 0, 16, "the layer");
	want("shadow", 231, 318, 0, 0, 0, 30, "its shadow, 10 px right");
	want("shadow", 157, 318, 255, 255, 255, 16, "nothing on the left");
	want("group opacity", 282, 282, 255, 128, 128, 16, "one square");
	want("group opacity", 318, 318, 255, 128, 128, 16, "the overlap: the same, not darker");
	if (text) {
		add_region("text");
	}
}

/* (12-12, --effects) only the markers are known pixels; the cells are for the comparison of the two arms */
static void
make_effects_checks(void)
{
	nchecks = nregions = 0;
	want("markers", 2, 2, 255, 0, 0, 24, "the red marker, top-left");
	want("markers", W - 3, H - 3, 0, 0, 255, 24, "the blue marker, bottom-right");
}

static void
pixel(const uint8_t *bgra, int x, int y, BOOL flipped, int out[4])
{
	const uint8_t *p = bgra + (size_t)(flipped ? H - 1 - y : y) * BPR + (size_t)x * 4;

	out[0] = p[2];
	out[1] = p[1];
	out[2] = p[0];
	out[3] = p[3];
}

static int
luma_of(const int c[4])
{
	return (c[0] * 299 + c[1] * 587 + c[2] * 114) / 1000;
}

static BOOL
check_passes(const Check *c, const int got[4])
{
	if (c->luma) {
		int l = luma_of(got);

		return l >= c->lo[0] && l <= c->hi[0];
	}
	for (int k = 0; k < 3; k++) {
		if (got[k] < c->lo[k] || got[k] > c->hi[k]) {
			return NO;
		}
	}
	return YES;
}

/* dark pixels in the text strip (rows 392..491, columns 14..497) */
static long
text_dark(const uint8_t *bgra, BOOL flipped)
{
	long dark = 0;
	int c[4];

	for (int y = 392; y < 492; y++) {
		for (int x = 14; x < 498; x++) {
			pixel(bgra, x, y, flipped, c);
			dark += luma_of(c) < 100;
		}
	}
	return dark;
}

/* the checks against one frame: the number passed; with `say`, every check and every region printed (`tag` first) */
static int
evaluate(const char *tag, const uint8_t *bgra, BOOL flipped, BOOL say, int *regions_passed)
{
	int passed = 0, got[4];
	BOOL region_ok[24];

	for (int i = 0; i < nregions; i++) {
		region_ok[i] = YES;
	}
	for (int i = 0; i < nchecks; i++) {
		const Check *c = &checks[i];
		BOOL ok;
		int r;

		pixel(bgra, c->x, c->y, flipped, got);
		ok = check_passes(c, got);
		passed += ok;
		for (r = 0; r < nregions && strcmp(regions[r], c->region) != 0; r++) {
		}
		region_ok[r] = region_ok[r] && ok;
		if (!say) {
			continue;
		}
		if (c->luma) {
			printf("%s   %-15s (%3d,%3d) luma %3d..%-3d          got %02x%02x%02x a=%02x luma %3d  %s  %s\n", tag,
			    c->region, c->x, c->y, c->lo[0], c->hi[0], got[0], got[1], got[2], got[3], luma_of(got),
			    ok ? "PASS" : "FAIL", c->what);
		} else {
			printf("%s   %-15s (%3d,%3d) want %02x%02x%02x..%02x%02x%02x got %02x%02x%02x a=%02x            %s  %s\n",
			    tag, c->region, c->x, c->y, c->lo[0], c->lo[1], c->lo[2], c->hi[0], c->hi[1], c->hi[2], got[0], got[1],
			    got[2], got[3], ok ? "PASS" : "FAIL", c->what);
		}
	}
	for (int r = 0; r < nregions; r++) {
		if (strcmp(regions[r], "text") == 0) {
			long dark = text_dark(bgra, flipped);

			region_ok[r] = dark >= 300 && dark <= 484 * 100 / 2;
			passed += region_ok[r];
			if (say) {
				printf("%s   %-15s dark pixels in the strip: %ld (want 300..%d)  %s  glyphs drawn\n", tag, "text", dark,
				    484 * 100 / 2, region_ok[r] ? "PASS" : "FAIL");
			}
		}
	}
	*regions_passed = 0;
	for (int r = 0; r < nregions; r++) {
		*regions_passed += region_ok[r];
		if (say) {
			printf("%s region %-15s %s\n", tag, regions[r], region_ok[r] ? "PASS" : "FAIL");
		}
	}
	return passed;
}

/* ---- GPU work of this program's own ---- */

static BOOL
finished(id<MTLCommandBuffer> cb, const char *what)
{
	if (cb.status != MTLCommandBufferStatusCompleted) {
		printf("probe: FAILED: %s: command buffer status %ld%s%s\n", what, (long)cb.status, cb.error ? ", " : "",
		    cb.error ? cb.error.description.UTF8String : "");
		return NO;
	}
	return YES;
}

static BOOL
clear_to(id<MTLCommandQueue> queue, id<MTLTexture> texture, double r, double g, double b)
{
	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> encoder;

	pass.colorAttachments[0].texture = texture;
	pass.colorAttachments[0].loadAction = MTLLoadActionClear;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;
	pass.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1);
	encoder = [cb renderCommandEncoderWithDescriptor:pass];
	if (encoder == nil) {
		printf("probe: FAILED: no render encoder for the magenta clear\n");
		return NO;
	}
	[encoder endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	return finished(cb, "the magenta clear");
}

/* the texture into `buffer` by a blit on `queue` (after everything committed before it there -- one FIFO on this GPU) */
static BOOL
read_back(id<MTLCommandQueue> queue, id<MTLTexture> texture, id<MTLBuffer> buffer)
{
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

	if (blit == nil) {
		printf("probe: FAILED: no blit encoder for the read-back\n");
		return NO;
	}
	[blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
	    sourceSize:MTLSizeMake(W, H, 1) toBuffer:buffer destinationOffset:0 destinationBytesPerRow:BPR
	    destinationBytesPerImage:BPR * H];
	[blit endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	if (finished(cb, "the read-back blit")) {
		return YES;
	}
	printf("probe: read-back: the blit failed; -getBytes:bytesPerRow:fromRegion:mipmapLevel: instead\n");
	[texture getBytes:buffer.contents bytesPerRow:BPR fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
	return YES;
}

static long
count_unwritten(const uint8_t *bgra)
{
	long n = 0;

	for (size_t i = 0; i < (size_t)W * H * 4; i += 4) {
		n += bgra[i + 2] >= 240 && bgra[i + 1] <= 15 && bgra[i] >= 240;
	}
	return n;
}

static long
count_different(const uint8_t *a, size_t a_bpr, const uint8_t *b, int tolerance)
{
	long n = 0;

	for (int y = 0; y < H; y++) {
		const uint8_t *p = a + (size_t)y * a_bpr, *q = b + (size_t)y * BPR;

		for (int x = 0; x < W * 4; x += 4) {
			for (int k = 0; k < 4; k++) {
				if (abs((int)p[x + k] - (int)q[x + k]) > tolerance) {
					n++;
					break;
				}
			}
		}
	}
	return n;
}

/* the frame as a PNG, the layer tree's way up (row 0 its top): rows turned over when the arm drew bottom-up */
static BOOL
write_png(const uint8_t *bgra, BOOL flipped, const char *path)
{
	uint8_t *rows = malloc(BPR * H);
	CFDataRef data;
	CGDataProviderRef provider;
	CGImageRef image;
	CFURLRef url;
	CGImageDestinationRef out;
	BOOL ok = NO;

	if (rows == NULL) {
		return NO;
	}
	for (int y = 0; y < H; y++) {
		memcpy(rows + (size_t)y * BPR, bgra + (size_t)(flipped ? H - 1 - y : y) * BPR, BPR);
	}
	data = CFDataCreate(NULL, rows, (CFIndex)(BPR * H));
	free(rows);
	provider = CGDataProviderCreateWithCFData(data);
	image = CGImageCreate((size_t)W, (size_t)H, 8, 32, BPR, g_srgb,
	    (CGBitmapInfo)kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little, provider, NULL, false,
	    kCGRenderingIntentDefault);
	url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
	out = image != NULL && url != NULL ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
	if (out != NULL) {
		CGImageDestinationAddImage(out, image, NULL);
		ok = CGImageDestinationFinalize(out);
		CFRelease(out);
	}
	if (url != NULL) {
		CFRelease(url);
	}
	CGImageRelease(image);
	CGDataProviderRelease(provider);
	CFRelease(data);
	return ok;
}

/* ---- the program ---- */

static void
usage(void)
{
	printf("usage: ca_metal_probe [FRAMES] [--png] [--queue] [--plain] [--no-filters] [--no-text] [--no-caps]\n"
	       "                      [--precompiled] [--dump-air] [--ycbcr | --gray] [--timeout=S] [--effects] [--size=WxH]\n"
	       "                      [--gl] [--no-metal] [--no-memoryless] [--psnr=DB]\n");
}

static void
draw_frame(CARenderer *renderer, long n, double *render_ms, double *end_ms)
{
	double t;

	g_frame = n;
	step("-beginFrameAtTime:timeStamp:", 0);
	[renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
	step("-addUpdateRect:", 0);
	[renderer addUpdateRect:renderer.bounds];
	if (n == 1) {
		CGRect u = [renderer updateBounds];

		printf("probe: frame 1: updateBounds {%.0f, %.0f, %.0f, %.0f}\n", u.origin.x, u.origin.y, u.size.width,
		    u.size.height);
	}
	t = now_ms();
	step("-render (CA::OGL::render; pipelines made on first use)", n == 1 ? 2 * g_timeout : 0);
	[renderer render];
	if (render_ms != NULL) {
		*render_ms = now_ms() - t;
	}
	t = now_ms();
	step("-endFrame (the context's flush: -commitAndWaitUntilSubmitted unless --queue; glFlush on OpenGL ES)", 0);
	[renderer endFrame];
	if (end_ms != NULL) {
		*end_ms = now_ms() - t;
	}
	g_frame = 0;
}

/* (12-12) what one arm -- CA on Metal, or CA on OpenGL ES (--gl) -- gave */
typedef struct {
	const char *tag;        /* the start of its lines: "probe:" (Metal), "probe: gl:" */
	const char *name;
	BOOL ran;               /* it got as far as its checks */
	int status;             /* 0 PASS, 1 a check FAILED, 2 a step failed */
	uint8_t *first, *last;  /* frame 1 and the last frame, BGRA, W x H, BPR a row, as the destination holds them */
	BOOL flipped;           /* drawn bottom-up (CA's y up) */
	int regions_passed;
	long unwritten, unstable, surface_diff;
	double setup_ms, first_ms, render_ms, end_ms;
	BOOL timed;             /* frames 2..N ran */
	double wall_median, wall_p90, wall_mean, cpu_thread, cpu_process;
} Arm;

/* the options both arms are run with */
static long g_frames = 120;
static BOOL g_filters = YES, g_text = YES, g_effects;

/* frame 1, cold (pipelines made), timed; with an exception said and NO */
static BOOL
first_frame(Arm *a, CARenderer *renderer)
{
	double t0;

	@try {
		step("the layer tree (a CATransaction into the renderer's local CAContext)", 0);
		[CATransaction begin];
		[CATransaction setDisableActions:YES];
		renderer.layer = g_effects ? build_effects_tree() : build_tree(g_filters, g_text);
		renderer.bounds = CGRectMake(0, 0, W, H);
		[CATransaction commit];
		[CATransaction flush];
		g_quiet = YES;
		t0 = now_ms();
		draw_frame(renderer, 1, &a->render_ms, &a->end_ms);
		a->first_ms = now_ms() - t0;
		printf("%s frame 1 (cold): %.1f ms -- render %.1f ms, endFrame %.1f ms%s\n", a->tag, a->first_ms, a->render_ms,
		    a->end_ms, [renderer respondsToSelector:@selector(hasMissingContent)] && [renderer hasMissingContent] ?
		    "; CA says it has MISSING CONTENT" : "");
	} @catch (NSException *e) {
		printf("%s FAILED: exception in step \"%s\": %s: %s\n", a->tag, g_step, e.name.UTF8String,
		    e.reason.UTF8String ?: "");
		return NO;
	}
	return YES;
}

/* frames 2..N back to back, timed (wall, this thread's CPU, the process's CPU) */
static BOOL
later_frames(Arm *a, CARenderer *renderer, BOOL own_queue)
{
	long n = g_frames - 1;
	double *wall, cpu_thread, cpu_process, loop;

	if (n < 1) {
		return YES;
	}
	wall = calloc((size_t)n, sizeof(double));
	cpu_thread = thread_cpu_ms();
	cpu_process = process_cpu_ms();
	loop = now_ms();
	@try {
		for (long i = 2; i <= g_frames; i++) {
			@autoreleasepool {
				double t = now_ms();

				draw_frame(renderer, i, NULL, NULL);
				wall[i - 2] = now_ms() - t;
			}
		}
	} @catch (NSException *e) {
		printf("%s FAILED: exception in frame %ld, step \"%s\": %s: %s\n", a->tag, (long)g_frame, g_step,
		    e.name.UTF8String, e.reason.UTF8String ?: "");
		free(wall);
		return NO;
	}
	a->cpu_thread = (thread_cpu_ms() - cpu_thread) / (double)n;
	a->cpu_process = (process_cpu_ms() - cpu_process) / (double)n;
	loop = now_ms() - loop;
	qsort(wall, (size_t)n, sizeof(double), by_value);
	a->wall_median = wall[n / 2];
	a->wall_p90 = wall[(n * 9) / 10];
	a->wall_mean = loop / (double)n;
	a->timed = YES;
	printf("%s frames 2..%ld: ms a frame (wall, begin..endFrame): median %.2f p90 %.2f min %.2f max %.2f mean %.2f "
	       "(%.0f frames/s back to back)%s\n", a->tag, g_frames, a->wall_median, a->wall_p90, wall[0], wall[n - 1],
	    a->wall_mean, (double)n * 1000.0 / loop,
	    own_queue ? "; --queue: endFrame only commits, the GPU's time is not in it" : "");
	printf("%s frames 2..%ld: CPU ms a frame: this thread %.2f, the whole process %.2f (CA's queues and the driver's "
	       "threads included)\n", a->tag, g_frames, a->cpu_thread, a->cpu_process);
	free(wall);
	return YES;
}

/* the checks of one arm: the row order with more passes is the one CA drew in */
static void
check_arm(Arm *a)
{
	int passed_direct, passed_flipped;

	g_step = "the checks";
	passed_direct = evaluate(a->tag, a->first, NO, NO, &a->regions_passed);
	passed_flipped = evaluate(a->tag, a->first, YES, NO, &a->regions_passed);
	a->flipped = passed_flipped > passed_direct;
	a->unwritten = count_unwritten(a->first);
	printf("%s rows %s (%d vs %d checks pass the other way); pixels CA never wrote (still magenta): %ld\n", a->tag,
	    a->flipped ? "bottom-up: CA's y up, the texture's row 0 is the tree's bottom" :
	    "top-down: the texture's row 0 is the tree's top", a->flipped ? passed_flipped : passed_direct,
	    a->flipped ? passed_direct : passed_flipped, a->unwritten);
	evaluate(a->tag, a->first, a->flipped, YES, &a->regions_passed);
	a->ran = YES;
	a->status = a->regions_passed == nregions && a->unwritten == 0 && a->unstable == 0 && a->surface_diff <= 0 ? 0 : 1;
}

/* the Metal arm: CA's Metal renderer on this port's device (the probe as it was before 12-12) */
static void
run_metal(Arm *a, BOOL png, BOOL own_queue, BOOL plain_texture, BOOL caps)
{
	id<MTLDevice> device;
	id<MTLCommandQueue> queue;
	id<MTLTexture> texture;
	id<MTLBuffer> first, last;
	IOSurfaceRef surface = NULL;
	CARenderer *renderer = nil;
	double t0;

	a->status = 2;
	a->surface_diff = -1;
	if ((device = get_device()) == nil) {
		return;
	}
	printf("probe: driver: -[AliothMetalCommandBuffer commitAndWaitUntilSubmitted] %s; "
	       "-[AliothMetalCommandQueue setSubmissionQueue:] %s\n",
	    own_method("AliothMetalCommandBuffer", "commitAndWaitUntilSubmitted"),
	    own_method("AliothMetalCommandQueue", "setSubmissionQueue:"));
	if (caps) {
		print_caps(device);
	}

	/* the destination, this program's queue, the read-back buffers */
	step("the destination texture", 0);
	MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	    width:W height:H mipmapped:NO];
	desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
	desc.storageMode = MTLStorageModeShared;
	if (plain_texture) {
		texture = [device newTextureWithDescriptor:desc];
	} else {
		NSDictionary *props = @{
			(__bridge NSString *)kIOSurfaceWidth: @(W),
			(__bridge NSString *)kIOSurfaceHeight: @(H),
			(__bridge NSString *)kIOSurfaceBytesPerElement: @4,
			(__bridge NSString *)kIOSurfaceBytesPerRow: @(SURFACE_BPR),
			(__bridge NSString *)kIOSurfaceAllocSize: @(SURFACE_BPR * H),
			(__bridge NSString *)kIOSurfacePixelFormat: @(0x42475241u),        /* 'BGRA' */
		};

		if ((surface = IOSurfaceCreate((__bridge CFDictionaryRef)props)) == NULL) {
			printf("probe: FAILED: IOSurfaceCreate (%dx%d 'BGRA') gave NULL\n", W, H);
			return;
		}
		texture = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
	}
	queue = [device newCommandQueue];
	first = [device newBufferWithLength:BPR * H options:MTLResourceStorageModeShared];
	last = [device newBufferWithLength:BPR * H options:MTLResourceStorageModeShared];
	if (texture == nil || queue == nil || first == nil || last == nil) {
		printf("probe: FAILED: texture %p, queue %p, buffers %p %p\n", (__bridge void *)texture,
		    (__bridge void *)queue, (__bridge void *)first, (__bridge void *)last);
		return;
	}
	printf("probe: destination: %s (%s), IOSurface %s\n", object_getClassName(texture),
	    texture.pixelFormat == MTLPixelFormatBGRA8Unorm ? "BGRA8Unorm" : "OTHER FORMAT",
	    surface != NULL ? [NSString stringWithFormat:@"id %u, %zu bytes a row", IOSurfaceGetID(surface),
	    IOSurfaceGetBytesPerRow(surface)].UTF8String : "none");
	step("the magenta clear (this program's render pass)", 0);
	if (!clear_to(queue, texture, 1, 0, 1)) {
		return;
	}

	@try {
		NSMutableDictionary *options = [NSMutableDictionary dictionary];

		options[kCARendererColorSpace] = (__bridge id)g_srgb;
		if (own_queue) {
			options[kCARendererMetalCommandQueue] = queue;
		}
		t0 = now_ms();
		step("+[CARenderer rendererWithMTLTexture:options:] (CA::OGL::new_metal_context: QuartzCore's "
		     "default.metallib, its queues, the capability reads)", 0);
		renderer = [CARenderer rendererWithMTLTexture:texture options:options];
		a->setup_ms = now_ms() - t0;
		if (renderer == nil) {
			printf("probe: FAILED: +[CARenderer rendererWithMTLTexture:options:] gave nil after %.1f ms (CA's "
			       "\"Metal failed to ...\" line, if any, is above)\n", a->setup_ms);
			return;
		}
		printf("probe: +[CARenderer rendererWithMTLTexture:options:]: a renderer in %.1f ms\n", a->setup_ms);
	} @catch (NSException *e) {
		printf("probe: FAILED: exception in step \"%s\": %s: %s\n", g_step, e.name.UTF8String,
		    e.reason.UTF8String ?: "");
		return;
	}
	if (!first_frame(a, renderer)) {
		return;
	}

	t0 = now_ms();
	step("the read-back of frame 1 (this program's blit, -waitUntilCompleted)", 0);
	if (!read_back(queue, texture, first)) {
		return;
	}
	printf("probe: frame 1 read back in %.1f ms (the GPU's drain included)\n", now_ms() - t0);
	a->first = malloc(BPR * H);
	memcpy(a->first, first.contents, BPR * H);
	if (surface != NULL) {
		step("the IOSurface's CPU view", 0);
		if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == KERN_SUCCESS) {
			a->surface_diff = count_different(IOSurfaceGetBaseAddress(surface), IOSurfaceGetBytesPerRow(surface),
			    a->first, 2);
			IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
		}
		printf("probe: IOSurface memory (what a display would scan out) vs the GPU's read-back: %s\n",
		    a->surface_diff < 0 ? "NOT READ (IOSurfaceLock failed)" : a->surface_diff == 0 ? "the same" :
		    [NSString stringWithFormat:@"%ld pixels DIFFER", a->surface_diff].UTF8String);
	}

	/* frames 2..N, timed */
	if (!later_frames(a, renderer, own_queue)) {
		return;
	}
	if (a->timed) {
		t0 = now_ms();
		step("the read-back of the last frame", 0);
		if (!read_back(queue, texture, last)) {
			return;
		}
		printf("probe: last frame's drain + read-back %.1f ms\n", now_ms() - t0);
		a->last = malloc(BPR * H);
		memcpy(a->last, last.contents, BPR * H);
		a->unstable = count_different(a->last, BPR, a->first, 2);
		printf("probe: last frame vs frame 1: %s\n", a->unstable == 0 ? "the same" :
		    [NSString stringWithFormat:@"%ld pixels DIFFER", a->unstable].UTF8String);
	}
	alarm(0);
	check_arm(a);
	if (png) {
		step("the PNG", 0);
		printf("probe: png: %s %s\n", PNG_PATH, write_png(a->first, a->flipped, PNG_PATH) ? "written" : "NOT WRITTEN");
		alarm(0);
	}
	printf("ca_metal_probe: %s -- regions %d/%d, unwritten %ld, last frame %s, IOSurface %s, renderer %.0f ms, "
	       "frame 1 %.0f ms\n", a->status == 0 ? "PASS" : "FAIL", a->regions_passed, nregions, a->unwritten,
	    a->unstable == 0 ? "= frame 1" : "DIFFERS", surface == NULL ? "not used" : a->surface_diff == 0 ? "= GPU" :
	    "DIFFERS", a->setup_ms, a->first_ms);
	if (surface != NULL) {
		CFRelease(surface);
	}
}

/*
 * ---- (2026-12-12, S2.0 c) the OpenGL ES arm (--gl): the same tree as the compositor draws it without ca_metal=1 ----
 *
 * libhakios.gl.dylib loaded with HAKIOS_GL_SERVER=1 takes the window server's road (eagl.c): an EAGLContext of API 3
 * whose -getMacroContextPrivate table CoreAnimation calls, with its stand-ins and its frame-end blit. The destination is
 * an IOSurface attached to a texture as backboardd's display surfaces are (-attachImage:toCoreSurface:invertedRender:),
 * framebuffer and viewport set through that table (so that eagl.c knows the surface is drawn into); a glFinish through
 * it puts what was drawn into the surface, which is read from the CPU.
 */
#define GL_TEXTURE_2D_P         0x0de1
#define GL_FRAMEBUFFER_P        0x8d40
#define GL_COLOR_ATTACHMENT0_P  0x8ce0
#define GL_COLOR_BUFFER_BIT_P   0x4000

static void **g_gl;     /* the table: an entry is called as entry(g_gl[0], ...) at its byte offset (userland/src/eagl_slots.txt) */

#define GL_AT(offset, type) ((type)g_gl[(offset) / sizeof(void *)])
static void gl_gen_textures(int n, unsigned *t) { GL_AT(0x0318, void (*)(void *, int, unsigned *))(g_gl[0], n, t); }
static void gl_bind_texture(unsigned target, unsigned t)
{ GL_AT(0x0030, void (*)(void *, unsigned, unsigned))(g_gl[0], target, t); }
static void gl_gen_framebuffers(int n, unsigned *f) { GL_AT(0x1518, void (*)(void *, int, unsigned *))(g_gl[0], n, f); }
static void gl_bind_framebuffer(unsigned target, unsigned f)
{ GL_AT(0x1508, void (*)(void *, unsigned, unsigned))(g_gl[0], target, f); }
static void gl_framebuffer_texture(unsigned t)
{
	GL_AT(0x1530, void (*)(void *, unsigned, unsigned, unsigned, unsigned, int))(g_gl[0], GL_FRAMEBUFFER_P,
	    GL_COLOR_ATTACHMENT0_P, GL_TEXTURE_2D_P, t, 0);
}
static void gl_viewport(int w, int h) { GL_AT(0x0a80, void (*)(void *, int, int, int, int))(g_gl[0], 0, 0, w, h); }
static void gl_clear_magenta(void)
{
	GL_AT(0x0068, void (*)(void *, float, float, float, float))(g_gl[0], 1.0f, 0.0f, 1.0f, 1.0f);
	GL_AT(0x0058, void (*)(void *, unsigned))(g_gl[0], GL_COLOR_BUFFER_BIT_P);
}
static void gl_finish(void) { GL_AT(0x02d0, void (*)(void *))(g_gl[0]); }

/* what was drawn, in the surface's memory: eagl.c's glFinish waits for the GPU and THEN copies a drawn target into its
 * surface (frame_end: the frame-end blit, glblit=1, flushed and not waited for) -- so a second glFinish, which waits for
 * that copy (and finds nothing drawn since) */
static void gl_settle(void) { gl_finish(); gl_finish(); }
static unsigned gl_error(void) { return GL_AT(0x0338, unsigned (*)(void *))(g_gl[0]); }

/* the surface's pixels into a fresh BPR-a-row copy (after gl_finish); NULL if it cannot be locked */
static uint8_t *
surface_copy(IOSurfaceRef surface)
{
	uint8_t *out;

	if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != KERN_SUCCESS) {
		return NULL;
	}
	out = malloc(BPR * H);
	for (int y = 0; y < H; y++) {
		memcpy(out + (size_t)y * BPR, (const uint8_t *)IOSurfaceGetBaseAddress(surface) +
		    (size_t)y * IOSurfaceGetBytesPerRow(surface), BPR);
	}
	IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
	return out;
}

/*
 * freedreno's and ir3's switches in the environment before the Metal arm (env_before), so that the OpenGL ES arm's Mesa
 * reads what backboardd's would -- the gl_* boot-args as libhakios.gl sets them -- and not what the Metal driver set
 * for its own Mesa (metal_ir3_threads' HAKIOS_IR3_THREADS, metal_nodefer's HAKIOS_FD_NODEFER, FD_MESA_DEBUG ...)
 */
extern char **environ;
static char **env_before;

static BOOL
env_mesa_key(const char *entry)
{
	return strncmp(entry, "HAKIOS_FD", 9) == 0 || strncmp(entry, "HAKIOS_IR3", 10) == 0 || strncmp(entry, "FD_", 3) == 0 ||
	    strncmp(entry, "MESA_GPU_", 9) == 0 || strncmp(entry, "MESA_LOG", 8) == 0;
}

static void
env_snapshot(void)
{
	size_t n = 0, k = 0;

	while (environ[n] != NULL) {
		n++;
	}
	env_before = calloc(n + 1, sizeof(char *));
	for (size_t i = 0; i < n; i++) {
		if (env_mesa_key(environ[i])) {
			env_before[k++] = strdup(environ[i]);
		}
	}
}

static void
env_restore(void)
{
	char name[128];
	BOOL again = YES;

	while (again) {         /* (unsetenv moves environ's entries: start over after each) */
		again = NO;
		for (size_t i = 0; environ[i] != NULL; i++) {
			BOOL kept = NO;

			if (!env_mesa_key(environ[i])) {
				continue;
			}
			for (size_t j = 0; env_before != NULL && env_before[j] != NULL && !kept; j++) {
				kept = strcmp(env_before[j], environ[i]) == 0;
			}
			if (!kept) {
				size_t len = strcspn(environ[i], "=");

				snprintf(name, sizeof(name), "%.*s", (int)(len < sizeof(name) - 1 ? len : sizeof(name) - 1),
				    environ[i]);
				printf("probe: gl: %s left out of the environment (the Metal driver's, for its own Mesa)\n",
				    environ[i]);
				unsetenv(name);
				again = YES;
				break;
			}
		}
	}
	for (size_t j = 0; env_before != NULL && env_before[j] != NULL; j++) {
		putenv(strdup(env_before[j]));
	}
}

static void
run_gl(Arm *a, BOOL png)
{
	Class cls;
	id ctx;
	IOSurfaceRef surface;
	unsigned texture = 0, framebuffer = 0, error;
	CARenderer *renderer = nil;
	SEL make = sel_registerName("rendererWithEAGLContext:options:");
	double t0;

	a->status = 2;
	a->surface_diff = 0;
	/* EAGLContext's class first: libhakios.gl's constructor replaces its methods only if it is there (QuartzCore links
	 * OpenGLES, so it is; loaded again to be sure) */
	step("dlopen OpenGLES, then " GL_DRIVER " (HAKIOS_GL_SERVER=1: the window server's road)", 0);
	env_restore();
	dlopen(OPENGLES, RTLD_NOW);
	setenv("HAKIOS_GL_SERVER", "1", 1);
	if (dlopen(GL_DRIVER, RTLD_NOW) == NULL) {
		printf("%s FAILED: %s will not load: %s\n", a->tag, GL_DRIVER, dlerror());
		return;
	}
	if ((cls = objc_getClass("EAGLContext")) == Nil) {
		printf("%s FAILED: no EAGLContext class\n", a->tag);
		return;
	}
	step("-[EAGLContext initWithAPI:properties:] (API 3; libhakios.gl's)", 0);
	t0 = now_ms();
	ctx = [[cls alloc] initWithAPI:3 properties:nil];
	if (ctx == nil || (g_gl = [ctx getMacroContextPrivate]) == NULL) {
		printf("%s FAILED: %s\n", a->tag, ctx == nil ? "no OpenGL ES 3 context (its \"hakios-gl:\" line says why)" :
		    "the context has no function table (-getMacroContextPrivate: not libhakios.gl's?)");
		return;
	}

	step("the destination IOSurface, filled magenta", 0);
	NSDictionary *props = @{
		(__bridge NSString *)kIOSurfaceWidth: @(W),
		(__bridge NSString *)kIOSurfaceHeight: @(H),
		(__bridge NSString *)kIOSurfaceBytesPerElement: @4,
		(__bridge NSString *)kIOSurfaceBytesPerRow: @(SURFACE_BPR),
		(__bridge NSString *)kIOSurfaceAllocSize: @(SURFACE_BPR * H),
		(__bridge NSString *)kIOSurfacePixelFormat: @(0x42475241u),        /* 'BGRA' */
	};
	if ((surface = IOSurfaceCreate((__bridge CFDictionaryRef)props)) == NULL) {
		printf("%s FAILED: IOSurfaceCreate (%dx%d 'BGRA') gave NULL\n", a->tag, W, H);
		return;
	}
	if (IOSurfaceLock(surface, 0, NULL) == KERN_SUCCESS) {
		for (int y = 0; y < H; y++) {
			uint32_t *row = (uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(surface) +
			    (size_t)y * IOSurfaceGetBytesPerRow(surface));

			for (int x = 0; x < W; x++) {
				row[x] = 0xffff00ffu;   /* B 255, G 0, R 255, A 255 */
			}
		}
		IOSurfaceUnlock(surface, 0, NULL);
	}
	step("the destination: a texture attached to the IOSurface, a framebuffer, the magenta clear", 0);
	gl_gen_textures(1, &texture);
	gl_bind_texture(GL_TEXTURE_2D_P, texture);
	if (![ctx attachImage:GL_TEXTURE_2D_P toCoreSurface:surface invertedRender:NO]) {
		printf("%s FAILED: -attachImage:toCoreSurface:invertedRender: said no (its \"hakios-gl:\" line says why)\n",
		    a->tag);
		CFRelease(surface);
		return;
	}
	gl_gen_framebuffers(1, &framebuffer);
	gl_bind_framebuffer(GL_FRAMEBUFFER_P, framebuffer);
	gl_framebuffer_texture(texture);
	gl_viewport(W, H);
	gl_clear_magenta();
	gl_settle();
	error = gl_error();
	printf("%s destination: IOSurface id %u (%zu bytes a row) attached to texture %u, framebuffer %u%s; context in "
	       "%.1f ms\n", a->tag, IOSurfaceGetID(surface), IOSurfaceGetBytesPerRow(surface), texture, framebuffer,
	    error != 0 ? [NSString stringWithFormat:@", GL error %#x", error].UTF8String : "", now_ms() - t0);

	@try {
		if (![CARenderer respondsToSelector:make]) {
			printf("%s FAILED: CARenderer has no +rendererWithEAGLContext:options:\n", a->tag);
			CFRelease(surface);
			return;
		}
		t0 = now_ms();
		step("+[CARenderer rendererWithEAGLContext:options:] (CA::OGL::GLESContext over libhakios.gl)", 0);
		renderer = ((id (*)(Class, SEL, id, id))objc_msgSend)([CARenderer class], make, ctx,
		    @{ kCARendererColorSpace: (__bridge id)g_srgb });
		a->setup_ms = now_ms() - t0;
		if (renderer == nil) {
			printf("%s FAILED: +[CARenderer rendererWithEAGLContext:options:] gave nil after %.1f ms\n", a->tag,
			    a->setup_ms);
			CFRelease(surface);
			return;
		}
		printf("%s +[CARenderer rendererWithEAGLContext:options:]: a renderer in %.1f ms\n", a->tag, a->setup_ms);
	} @catch (NSException *e) {
		printf("%s FAILED: exception in step \"%s\": %s: %s\n", a->tag, g_step, e.name.UTF8String,
		    e.reason.UTF8String ?: "");
		CFRelease(surface);
		return;
	}
	if (!first_frame(a, renderer)) {
		CFRelease(surface);
		return;
	}
	t0 = now_ms();
	step("glFinish (twice: the frame-end copy) and the IOSurface's CPU view of frame 1", 0);
	gl_settle();
	if ((a->first = surface_copy(surface)) == NULL) {
		printf("%s FAILED: the IOSurface could not be locked\n", a->tag);
		CFRelease(surface);
		return;
	}
	printf("%s frame 1 read back in %.1f ms (glFinish, the surface's memory)\n", a->tag, now_ms() - t0);
	if (!later_frames(a, renderer, NO)) {
		CFRelease(surface);
		return;
	}
	if (a->timed) {
		t0 = now_ms();
		step("glFinish (twice: the frame-end copy) and the IOSurface's CPU view of the last frame", 0);
		gl_settle();
		a->last = surface_copy(surface);
		printf("%s last frame's glFinish + read-back %.1f ms\n", a->tag, now_ms() - t0);
		a->unstable = a->last == NULL ? -1 : count_different(a->last, BPR, a->first, 2);
		printf("%s last frame vs frame 1: %s\n", a->tag, a->unstable == 0 ? "the same" : a->unstable < 0 ?
		    "NOT READ" : [NSString stringWithFormat:@"%ld pixels DIFFER", a->unstable].UTF8String);
	}
	alarm(0);
	check_arm(a);
	if (png) {
		step("the PNG", 0);
		printf("%s png: %s %s\n", a->tag, PNG_GL_PATH, write_png(a->first, a->flipped, PNG_GL_PATH) ? "written" :
		    "NOT WRITTEN");
		alarm(0);
	}
	printf("ca_metal_probe: OpenGL ES arm: %s -- regions %d/%d, unwritten %ld, last frame %s, renderer %.0f ms, frame 1 "
	       "%.0f ms\n", a->status == 0 ? "PASS" : "FAIL", a->regions_passed, nregions, a->unwritten,
	    a->unstable == 0 ? "= frame 1" : "DIFFERS", a->setup_ms, a->first_ms);
	CFRelease(surface);
}

/*
 * (2026-12-12, S2.0 c) Metal against OpenGL ES, region by region (the cells of the tree, then the whole frame): the PSNR
 * of r, g, b (255 peak; identical: "same"), the largest difference of a channel, the pixels any channel of which differs
 * by more than 8. Each arm read the way up it drew. With --png, ca_metal_probe-diff.png: |Metal - GL| x 4.
 */
static void
compare_arms(const Arm *m, const Arm *g, double low, BOOL png)
{
	int lows = 0, same = 0, total = 0;
	double lowest = INFINITY;
	const char *lowest_name = "";

	printf("probe: compare: Metal against OpenGL ES, frame 1 (each the way up it drew): PSNR of r g b, largest "
	       "difference, pixels off by more than 8\n");
	for (int i = 0; i <= nareas; i++) {
		CGRect r = i < nareas ? areas[i].r : CGRectMake(0, 0, W, H);
		const char *name = i < nareas ? areas[i].name : "whole frame";
		int x0 = (int)fmax(0, r.origin.x), y0 = (int)fmax(0, r.origin.y);
		int x1 = (int)fmin(W, r.origin.x + r.size.width), y1 = (int)fmin(H, r.origin.y + r.size.height);
		double se = 0;
		long n = 0, off = 0;
		int largest = 0, pm[4], pg[4];

		for (int y = y0; y < y1; y++) {
			for (int x = x0; x < x1; x++) {
				BOOL far = NO;

				pixel(m->first, x, y, m->flipped, pm);
				pixel(g->first, x, y, g->flipped, pg);
				for (int k = 0; k < 3; k++) {
					int d = abs(pm[k] - pg[k]);

					se += (double)d * d;
					largest = d > largest ? d : largest;
					far = far || d > 8;
				}
				off += far;
				n += 3;
			}
		}
		double mse = n != 0 ? se / (double)n : 0, psnr = mse > 0 ? 10.0 * log10(255.0 * 255.0 / mse) : INFINITY;

		if (i < nareas) {
			total++;
			same += mse == 0;
			if (psnr < low) {
				lows++;
			}
			if (psnr < lowest) {
				lowest = psnr;
				lowest_name = name;
			}
		}
		if (mse == 0) {
			printf("probe: compare:   %-17s same      largest   0, off 0 of %ld\n", name, n / 3);
		} else {
			printf("probe: compare:   %-17s %6.2f dB  largest %3d, off %ld of %ld%s\n", name, psnr, largest, off,
			    n / 3, psnr < low ? "  LOW: look at the PNGs" : "");
		}
	}
	if (png) {
		uint8_t *diff = malloc(BPR * H);
		int pm[4], pg[4];

		for (int y = 0; y < H; y++) {
			for (int x = 0; x < W; x++) {
				uint8_t *q = diff + (size_t)y * BPR + (size_t)x * 4;

				pixel(m->first, x, y, m->flipped, pm);
				pixel(g->first, x, y, g->flipped, pg);
				q[0] = (uint8_t)clamp8(abs(pm[2] - pg[2]) * 4);
				q[1] = (uint8_t)clamp8(abs(pm[1] - pg[1]) * 4);
				q[2] = (uint8_t)clamp8(abs(pm[0] - pg[0]) * 4);
				q[3] = 255;
			}
		}
		printf("probe: png: %s %s\n", PNG_DIFF_PATH, write_png(diff, NO, PNG_DIFF_PATH) ? "written" : "NOT WRITTEN");
		free(diff);
	}
	printf("ca_metal_probe: GL vs Metal: %d of %d regions at %.0f dB or more (%d identical)%s%s%s; CPU ms a frame "
	       "(thread / process) Metal %.2f / %.2f, OpenGL ES %.2f / %.2f; frame 1 Metal %.0f ms, OpenGL ES %.0f ms\n",
	    total - lows, total, low, same, lows != 0 ? "; lowest " : "", lows != 0 ? lowest_name : "",
	    lows != 0 ? [NSString stringWithFormat:@" %.1f dB", lowest].UTF8String : "", m->cpu_thread, m->cpu_process,
	    g->cpu_thread, g->cpu_process, m->first_ms, g->first_ms);
}

int
main(int argc, char **argv)
{
	BOOL png = NO, own_queue = NO, plain_texture = NO, caps = YES, precompiled = NO;
	BOOL dump_air = NO, gl = NO, metal = YES, no_memoryless = NO;
	double low = 40;
	Arm m = { .tag = "probe:", .name = "Metal" }, g = { .tag = "probe: gl:", .name = "OpenGL ES" };

	setvbuf(stdout, NULL, _IOLBF, 0);
	mach_timebase_info(&g_tb);
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (strcmp(a, "--png") == 0) {
			png = YES;
		} else if (strcmp(a, "--queue") == 0) {
			own_queue = YES;
		} else if (strcmp(a, "--plain") == 0) {
			plain_texture = YES;
		} else if (strcmp(a, "--no-filters") == 0) {
			g_filters = NO;
		} else if (strcmp(a, "--no-text") == 0) {
			g_text = NO;
		} else if (strcmp(a, "--no-caps") == 0) {
			caps = NO;
		} else if (strcmp(a, "--precompiled") == 0) {
			precompiled = YES;
		} else if (strcmp(a, "--dump-air") == 0) {
			dump_air = YES;
		} else if (strcmp(a, "--ycbcr") == 0) {
			g_ycbcr = YES;
		} else if (strcmp(a, "--gray") == 0) {
			g_gray = YES;
		} else if (strncmp(a, "--timeout=", 10) == 0 && atoi(a + 10) > 0) {
			g_timeout = (unsigned)atoi(a + 10);
		} else if (strcmp(a, "--effects") == 0) {
			g_effects = YES;
		} else if (strncmp(a, "--size=", 7) == 0 && strchr(a + 7, 'x') != NULL) {
			W = atoi(a + 7);
			H = atoi(strchr(a + 7, 'x') + 1);
		} else if (strcmp(a, "--gl") == 0) {
			gl = YES;
		} else if (strcmp(a, "--no-metal") == 0) {
			metal = NO;
		} else if (strcmp(a, "--no-memoryless") == 0) {
			no_memoryless = YES;
		} else if (strncmp(a, "--psnr=", 7) == 0 && atof(a + 7) > 0) {
			low = atof(a + 7);
		} else if (a[0] >= '0' && a[0] <= '9') {
			g_frames = strtol(a, NULL, 10);
			g_frames = g_frames < 1 ? 1 : g_frames > 100000 ? 100000 : g_frames;
		} else {
			usage();
			return strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0 ? 0 : 2;
		}
	}
	if (W < 64 || H < 64 || W > 4096 || H > 4096 || (!g_effects && (W < 512 || H < 512))) {
		printf("ca_metal_probe: --size=%dx%d: 64..4096 each, and 512x512 at least for the plain tree (its cells are "
		       "where they were)\n", W, H);
		return 2;
	}
	if (!metal && !gl) {
		printf("ca_metal_probe: --no-metal without --gl: nothing to draw with\n");
		return 2;
	}
	BPR = (size_t)W * 4;
	SURFACE_BPR = (BPR + 63) & ~(size_t)63;         /* (rows at 64 bytes, as the GPU wants) */
	if (g_effects && g_ycbcr) {
		printf("probe: --ycbcr is a cell of the plain tree: not drawn with --effects\n");
		g_ycbcr = NO;
	}
	if (g_effects && g_gray) {
		printf("probe: --gray is a cell of the plain tree: not drawn with --effects\n");
		g_gray = NO;
	}
	if (g_ycbcr && g_gray) {
		printf("probe: --ycbcr and --gray both take cell (3, 2): --gray dropped\n");
		g_gray = NO;
	}
	{
		static const int fatal[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGABRT, SIGFPE };
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = on_fatal;
		sa.sa_flags = SA_RESETHAND;
		for (size_t i = 0; i < sizeof(fatal) / sizeof(fatal[0]); i++) {
			sigaction(fatal[i], &sa, NULL);
		}
		signal(SIGALRM, on_alarm);
	}
	/* CA's switches, read from the environment before its first use (init_debug, x_log_init: both once, lazily) */
	setenv("X_LOG_FILE", "stdout", 0);
	if (!precompiled) {
		setenv("CA_DISABLE_PRECOMPILED_PIPELINES", "1", 0);
	}
	setenv("CA_DISABLE_TILE_SHADERS", "1", 0);
	if (no_memoryless) {
		setenv("CA_ENABLE_MEMORYLESS", "0", 1);
	}
	if (dump_air) {
		mkdir(AIR_DIR, 0755);
		setenv("HAKIOS_AIR_DUMP", AIR_DIR "/", 1);
	}
	printf("probe: ca_metal_probe: %ld frames, %dx%d BGRA8 %s, queue %s, %s tree, filters %s, text %s, arms %s%s%s\n",
	    g_frames, W, H, plain_texture ? "plain texture" : "over an IOSurface", own_queue ?
	    "this program's (kCARendererMetalCommandQueue)" : "CA's own", g_effects ? "the effects" : "the plain",
	    g_filters ? "yes" : "no", g_text ? "yes" : "no", metal ? "Metal" : "", metal && gl ? " + " : "",
	    gl ? "OpenGL ES (libhakios.gl, the window server's road)" : "");
	printf("probe: env: X_LOG_FILE=%s CA_DISABLE_PRECOMPILED_PIPELINES=%s CA_DISABLE_TILE_SHADERS=%s "
	       "CA_ENABLE_MPS_BLURS=%s CA_ENABLE_MEMORYLESS=%s HAKIOS_AIR_DUMP=%s\n", getenv("X_LOG_FILE") ?: "",
	    getenv("CA_DISABLE_PRECOMPILED_PIPELINES") ?: "(unset)", getenv("CA_DISABLE_TILE_SHADERS") ?: "(unset)",
	    getenv("CA_ENABLE_MPS_BLURS") ?: "(unset)", getenv("CA_ENABLE_MEMORYLESS") ?: "(unset)",
	    getenv("HAKIOS_AIR_DUMP") ?: "(unset)");

	@autoreleasepool {
		g_srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
		if (g_effects) {
			make_effects_checks();
		} else {
			make_checks(g_filters, g_text);
		}
		env_snapshot();
		if (metal) {
			run_metal(&m, png, own_queue, plain_texture, caps);
		}
		if (gl) {
			/* (after the Metal arm: libhakios.gl sets freedreno's GL switches in the environment, which the Metal
			 * arm's freedreno has read by then) */
			g_quiet = metal;
			run_gl(&g, png);
		}
		if (metal && gl && m.first != NULL && g.first != NULL) {
			compare_arms(&m, &g, low, png);
		} else if (metal && gl) {
			printf("ca_metal_probe: GL vs Metal: not compared (%s gave no frame)\n", m.first == NULL ? "Metal" :
			    "OpenGL ES");
		}
	}
	return metal ? m.status : g.status;
}
