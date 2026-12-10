/*
 * metal_test: what iOS here believes about Metal, and what it does with the answer.
 *
 * Nothing in iOS says a word when Metal is missing. A program asks for the system's device with
 * MTLCreateSystemDefaultDevice(); if there is none it gets nil, with no log line, no error and no
 * reason, and whatever the caller does next -- fall back, draw nothing, or stop at an assertion --
 * is all that is ever seen. This prints the whole chain instead, so that a failure somewhere above
 * can be told from a failure here.
 *
 * The chain is short, and every step of it is checked below:
 *
 *   1. Metal's MTLRegisterDevices() asks IOKit for the services of class "IOAcceleratorES" --
 *      that name, and no other, is the whole of how a GPU is found;
 *   2. of each such service it reads two string properties, "MetalPluginName" and
 *      "MetalPluginClassName";
 *   3. it loads /System/Library/Extensions/<MetalPluginName>.bundle and takes the class named by
 *      MetalPluginClassName, or the bundle's principal class;
 *   4. the class must be a subclass of Metal's own private _MTLDevice, or it is dropped;
 *   5. it is sent -initWithAcceleratorPort: with the service, and that object is the device.
 *      MTLCreateSystemDefaultDevice() hands out the one device of that list, under a dispatch_once:
 *      an empty list is an answer given once and kept, silently, for the life of the process.
 *
 * So the question "is there Metal" has exactly one answer, and no capability bit anywhere stands
 * in for it. What iOS publishes about graphics besides -- MobileGestalt's GraphicsFeatureSetClass
 * and GraphicsFeatureSetFallbacks, from the device tree's "graphics-featureset-class" and
 * "graphics-featureset-fallbacks" -- is read by CoreUI and CoreThemeDefinition to choose which
 * compiled artwork to take out of an asset catalog, not by anything that decides how to draw; it
 * is printed here to show that it says the iPhone X's "APPLE4" whether or not a device exists.
 *
 * The last part asks a framework that has a path without Metal whether that path works: CoreImage
 * runs a filter kernel over four pixels and the result is read back. It is the one thing here that
 * can answer "can this system process an image at all", which the camera and Photos both need.
 *
 *   usage: metal_test
 *          metal_test classes    what a Metal driver over Metal's private classes stands on (the K40's M0)
 *          metal_test gpu        the GPU's kernel service, and what it says of the GPU (the K40's M0)
 *          metal_test draws200 [N] [ROUNDS]
 *                                hakios-metal's own microbenchmark (the K40's W11): N additive draws (200) into one
 *                                64x64 target, as one command buffer and as N, each timed over ROUNDS rounds (10)
 */
#import <CoreFoundation/CoreFoundation.h>
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <OpenGLES/EAGL.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import <mach/mach_time.h>
#import <signal.h>
#import <stdio.h>
#import <stdlib.h>
#import <spawn.h>
#import <sys/wait.h>
#import <time.h>
#import <unistd.h>

extern CFTypeRef MGCopyAnswer(CFStringRef key);
extern const void *_dyld_get_shared_cache_range(size_t *length);

#define EXTENSIONS      "/System/Library/Extensions"

/*
 * Where a crash happened, in the addresses of the dyld shared cache as ipsw prints them.
 *
 * The cache is loaded at a sliding address, so a program counter means nothing by itself. The slide
 * is worked out from one symbol whose unslid address is known from the cache
 * (MTLCreateSystemDefaultDevice, 0x181a34b3c in 20F66 for iPhone10,3): slide = where it is now
 * minus where the cache says it is. Subtracting that from a program counter gives an address
 * `ipsw dyld a2s <cache> <address>` can name. The same trick is what src/inject.c does in reverse.
 */
#define MTL_CREATE_DEVICE_UNSLID 0x181a34b3cUL

static uintptr_t
cache_slide(void)
{
	return (uintptr_t)&MTLCreateSystemDefaultDevice - MTL_CREATE_DEVICE_UNSLID;
}

static void
fault(int sig, siginfo_t *info, void *uap)
{
	ucontext_t *uc = uap;
	uintptr_t slide = cache_slide();
	uintptr_t pc = 0, lr = 0, fp = 0;

	if (uc != NULL && uc->uc_mcontext != NULL) {
		pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
		lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
		fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
	}
	/* async-signal-safe enough for a diagnostic that is about to exit anyway */
	printf("metal_test:     signal %d at address %p\n", sig, info != NULL ? info->si_addr : NULL);
	printf("metal_test:     pc  %#lx unslid (cache slide %#lx)\n", pc - slide, slide);
	printf("metal_test:     lr  %#lx unslid\n", lr - slide);
	for (int i = 0; i < 8 && fp > 0x1000; i++) {
		uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];

		if (ret == 0) {
			break;
		}
		printf("metal_test:     #%d  %#lx unslid\n", i, ret - slide);
		if (next <= fp) {
			break;
		}
		fp = next;
	}
	_exit(99);
}

/*
 * Some of what is asked below can take the process down with it, so each such question is asked by
 * a fresh process: metal_test re-executes itself with the question as its argument (see main()).
 *
 * It must be a new process and not just a forked one. A forked child may not use Objective-C at
 * all when the parent had more than one thread, and metal_test does -- linking CoreImage and
 * OpenGLES is enough. A first attempt did fork, and every probe then died of SIGABRT inside the
 * runtime itself:
 *
 *   objc[98]: +[__NSCFNumber initialize] may have been in progress in another thread when fork()
 *   was called. We cannot safely call it or ignore it in the fork() child process. Crashing
 *   instead.
 *
 * -- objc_initializeAfterForkError, which says nothing whatever about CoreImage. exec() clears
 * that, because the runtime starts afresh.
 */
static void
in_a_new_process(const char *what, const char *argument, int secs)
{
	extern char **environ;
	char *const argv[] = { (char *)"/redwood/bin/metal_test", (char *)argument, NULL };
	pid_t pid;
	int status = 0, waited = 0;

	printf("metal_test: %s (asked by a process of its own)\n", what);
	if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) != 0) {
		printf("metal_test:   cannot start %s %s\n", argv[0], argument);
		return;
	}
	while (waitpid(pid, &status, WNOHANG) == 0) {
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 100 * 1000 * 1000 };

		nanosleep(&ts, NULL);
		if (++waited > secs * 10) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			printf("metal_test:   %s: still going after %d s, killed (it wedges here)\n", what, secs);
			return;
		}
	}
	if (WIFSIGNALED(status)) {
		printf("metal_test:   %s: died of signal %d\n", what, WTERMSIG(status));
	} else if (WEXITSTATUS(status) == 99) {
		printf("metal_test:   %s: it faulted, and said above where\n", what);
	} else if (WEXITSTATUS(status) != 0) {
		printf("metal_test:   %s: ended with status %d\n", what, WEXITSTATUS(status));
	}
}

/* A string property of an IOKit service, or NULL; the caller frees it. */
static char *
service_string(io_service_t service, const char *name)
{
	CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef value = IORegistryEntryCreateCFProperty(service, key, NULL, 0);
	char *text = NULL;

	CFRelease(key);
	if (value != NULL) {
		if (CFGetTypeID(value) == CFStringGetTypeID()) {
			text = calloc(1, 256);
			if (text != NULL && !CFStringGetCString(value, text, 256, kCFStringEncodingUTF8)) {
				free(text);
				text = NULL;
			}
		}
		CFRelease(value);
	}
	return text;
}

/* Step 1 and 2: the services Metal looks for, and the two properties it reads of each. */
static int
accelerators(void)
{
	io_iterator_t it = IO_OBJECT_NULL;
	CFMutableDictionaryRef matching = IOServiceMatching("IOAcceleratorES");
	kern_return_t kr;
	io_service_t service;
	int found = 0;

	if (matching == NULL) {
		printf("metal_test: IOServiceMatching(\"IOAcceleratorES\") failed\n");
		return 0;
	}
	/* IOServiceGetMatchingServices consumes the dictionary. */
	kr = IOServiceGetMatchingServices(MACH_PORT_NULL, matching, &it);
	if (kr != KERN_SUCCESS) {
		printf("metal_test: IOServiceGetMatchingServices failed, %#x\n", kr);
		return 0;
	}
	while ((service = IOIteratorNext(it)) != IO_OBJECT_NULL) {
		io_name_t name = { 0 };
		char *plugin = service_string(service, "MetalPluginName");
		char *class_name = service_string(service, "MetalPluginClassName");

		IORegistryEntryGetName(service, name);
		printf("metal_test:   IOAcceleratorES \"%s\": MetalPluginName %s, MetalPluginClassName %s\n",
		    name, plugin ? plugin : "(none)", class_name ? class_name : "(none)");
		free(plugin);
		free(class_name);
		IOObjectRelease(service);
		found++;
	}
	IOObjectRelease(it);
	if (found == 0) {
		printf("metal_test:   none: Metal will find no device at all\n");
	}
	return found;
}

/* What the registry does have that looks like a GPU, whatever its class is called. */
static void
gpu_services(void)
{
	static const char *const classes[] = { "HakiosGPU", "IOGPU", "AGXAccelerator", "IOAccelerator" };
	int found = 0;

	for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
		CFMutableDictionaryRef matching = IOServiceMatching(classes[i]);
		io_iterator_t it = IO_OBJECT_NULL;
		io_service_t service;

		if (matching == NULL || IOServiceGetMatchingServices(MACH_PORT_NULL, matching, &it) != KERN_SUCCESS) {
			continue;
		}
		while ((service = IOIteratorNext(it)) != IO_OBJECT_NULL) {
			io_name_t name = { 0 };
			char *client = service_string(service, "IOUserClientClass");

			IORegistryEntryGetName(service, name);
			printf("metal_test:   %s \"%s\": IOUserClientClass %s\n", classes[i], name,
			    client ? client : "(none)");
			free(client);
			IOObjectRelease(service);
			found++;
		}
		IOObjectRelease(it);
	}
	if (found == 0) {
		printf("metal_test:   none\n");
	}
}

/* Steps 3 and 4: could a plug-in bundle in this image be loaded and taken for a device at all. */
static void
plugins(void)
{
	NSFileManager *files = [NSFileManager defaultManager];
	NSArray<NSString *> *entries = [files contentsOfDirectoryAtPath:@EXTENSIONS error:NULL];
	Class device_class = objc_getClass("_MTLDevice");
	int bundles = 0;

	printf("metal_test:   Metal's own base class _MTLDevice: %s\n", device_class ? "there" : "not there");
	if (entries == nil) {
		printf("metal_test:   %s is not in this image: no plug-in could be loaded\n", EXTENSIONS);
		return;
	}
	for (NSString *entry in entries) {
		if (![entry hasSuffix:@".bundle"]) {
			continue;
		}
		NSString *path = [@EXTENSIONS stringByAppendingPathComponent:entry];
		NSBundle *bundle = [NSBundle bundleWithPath:path];
		NSString *executable = [bundle objectForInfoDictionaryKey:@"CFBundleExecutable"];
		NSString *principal = [bundle objectForInfoDictionaryKey:@"NSPrincipalClass"];
		Class loaded = Nil;
		const char *verdict;

		bundles++;
		/* Taking the class is what loads the bundle's code; it is the step that fails first. */
		loaded = principal != nil ? [bundle classNamed:principal] : [bundle principalClass];
		if (loaded == Nil) {
			verdict = "the class does not load";
		} else if (device_class == Nil) {
			verdict = "loaded, but there is no _MTLDevice to compare it with";
		} else if ([loaded isSubclassOfClass:device_class]) {
			verdict = "loaded, and a _MTLDevice: Metal would take it";
		} else {
			verdict = "loaded, but not a _MTLDevice: Metal would drop it";
		}
		printf("metal_test:   %s: executable %s, principal class %s -- %s\n", [entry UTF8String],
		    executable ? [executable UTF8String] : "(none)",
		    principal ? [principal UTF8String] : "(none)", verdict);
	}
	if (bundles == 0) {
		printf("metal_test:   no .bundle in %s\n", EXTENSIONS);
	}
}

/* Step 5, as a program sees it. */
static void
the_device(void)
{
	id<MTLDevice> device = MTLCreateSystemDefaultDevice();

	if (device == nil) {
		printf("metal_test:   MTLCreateSystemDefaultDevice() = nil (and says nothing about why)\n");
		return;
	}
	printf("metal_test:   MTLCreateSystemDefaultDevice() = \"%s\", class %s\n",
	    [[device name] UTF8String], class_getName([(id)device class]));
	printf("metal_test:   registry id %llu, unified memory %d, max threads per group %lu, "
	    "Apple family 1/4 %d/%d\n", (unsigned long long)[device registryID], (int)[device hasUnifiedMemory],
	    (unsigned long)[device maxThreadsPerThreadgroup].width,
	    (int)[device supportsFamily:MTLGPUFamilyApple1], (int)[device supportsFamily:MTLGPUFamilyApple4]);
}

/* What iOS publishes about graphics besides: artwork, not rendering (see the note above). */
static void
gestalt(void)
{
	static const char *const keys[] = {
		"GraphicsFeatureSetClass", "GraphicsFeatureSetFallbacks", "ArtworkDeviceSubType",
		"HasExtendedColorDisplay", "main-screen-class", "DeviceSupportsMetal",
	};

	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		CFStringRef key = CFStringCreateWithCString(NULL, keys[i], kCFStringEncodingUTF8);
		CFTypeRef answer = MGCopyAnswer(key);
		CFStringRef text = answer ? CFCopyDescription(answer) : NULL;
		char line[256] = "(none)";

		if (text != NULL) {
			CFStringGetCString(text, line, sizeof(line), kCFStringEncodingUTF8);
			CFRelease(text);
		}
		printf("metal_test:   %s = %s\n", keys[i], line);
		if (answer != NULL) {
			CFRelease(answer);
		}
		CFRelease(key);
	}
}

/*
 * A framework that has a path without Metal: CoreImage. A filter kernel is run over four pixels
 * and the result read back, which tells whether this system can process an image at all.
 */
/* `options` is nil for the default context, or a dictionary to ask for something else. */
static NSDictionary *coreimage_options;
/* ... or the context is made over an EAGLContext of ours instead (coreimage_eagl). */
static int coreimage_over_eagl;

/*
 * The way back for CoreImage, if there is one. iOS 16.5's CoreImage carries a whole second back
 * end on OpenGL ES -- CI::GLContext, CI::GLMainProgram, CI::GLTextureManager beside the
 * CI::MetalContext family -- it is linked against OpenGLES, it compiles its shaders as GLSL (not
 * AIR), and CIGLIsUsable() is compiled to "return 1". The public way in is
 * +[CIContext contextWithEAGLContext:], and the one thing it wants of the library underneath,
 * CIEAGLContextTexImageIOSurface, is a call src/eagl.c already answers for CoreAnimation. So: make
 * an EAGLContext (which on an image built with GL=1, on a phone with gpu=1, is our Mesa behind
 * src/eagl.c) and hand it over.
 */
#define HAKIOS_GL      "/redwood/lib/libhakios.gl.dylib"

static EAGLContext *
make_eagl(void)
{
	EAGLContext *gl;

	/*
	 * Our OpenGL ES has to be put behind EAGLContext in THIS process first. libhakios.dylib does
	 * it only for backboardd (src/inject.c, opengl_es(), which is called for that name alone), and
	 * the way it does it -- replacing methods of EAGLContext through the ObjC runtime -- is local
	 * to a process. The library installs itself from a constructor, so loading it is enough; what
	 * it replaced it says itself in lines "hakios-gl:". Without this, EAGLContext here would be
	 * iOS's own, which is AppleMetalGLRenderer over Metal -- the thing that is missing.
	 */
	if (access(HAKIOS_GL, R_OK) != 0) {
		printf("metal_test:   %s is not in this image: build it with GL=1\n", HAKIOS_GL);
		return nil;
	}
	/*
	 * coreimage_over_eagl == 2: Mesa's software driver instead of the phone's GPU. Worth asking
	 * separately, because the window server already holds the GPU while this runs: if freedreno
	 * cannot have it too, softpipe still answers the question that matters -- whether CoreImage's
	 * OpenGL ES back end works at all behind an EAGLContext of ours.
	 */
	if (coreimage_over_eagl == 2) {
		setenv("OSMESA_SOFTWARE", "1", 1);
		printf("metal_test:   OSMESA_SOFTWARE=1: Mesa's software driver, not the GPU\n");
	}
	if (dlopen(HAKIOS_GL, RTLD_NOW) == NULL) {
		printf("metal_test:   %s: %s\n", HAKIOS_GL, dlerror());
		return nil;
	}
	printf("metal_test:   %s loaded; EAGLContext is ours now\n", HAKIOS_GL);
	gl = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES3];

	if (gl == nil) {
		printf("metal_test:   no OpenGL ES 3 context; trying 2\n");
		gl = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
	}
	if (gl == nil) {
		printf("metal_test:   no EAGLContext at all: this image has no OpenGL ES\n");
		return nil;
	}
	printf("metal_test:   EAGLContext: %s, API %d\n", class_getName([gl class]), (int)[gl API]);
	if (![EAGLContext setCurrentContext:gl]) {
		printf("metal_test:   the EAGLContext would not become current\n");
	}
	return gl;
}

static void
coreimage(void)
{
	@autoreleasepool {
		CIContext *context;
		CIImage *source, *result;
		CIFilter *filter;
		CGImageRef image;
		CGRect rect = CGRectMake(0, 0, 4, 4);
		unsigned char pixels[4 * 4 * 4];
		CGColorSpaceRef space;
		CGContextRef bitmap;

		/* said before the call, not after: this is the call that was dying */
		printf("metal_test:   asking for a CIContext (%s)...\n", coreimage_over_eagl ? "over an EAGLContext"
		    : coreimage_options == nil ? "the default one" : "software renderer");
		if (coreimage_over_eagl) {
			EAGLContext *gl = make_eagl();

			if (gl == nil) {
				return;
			}
			context = [CIContext contextWithEAGLContext:gl];
		} else {
			context = [CIContext contextWithOptions:coreimage_options];
		}
		if (context == nil) {
			printf("metal_test:   no CIContext: CoreImage cannot work here\n");
			return;
		}
		/*
		 * Which of CoreImage's two backends the default context took. iOS 16.5 has both:
		 * CI::GLContext (with CI::GLMainProgram, CI::GLTextureManager) and CI::MetalContext
		 * (with CI::MetalDAG, CI::MetalKernel); -[CIContext initWithOptions:] chooses between
		 * them by CIGLIsUsable(). -isOpenGLBased and -device are private, so they are asked for
		 * only if they are there.
		 */
		printf("metal_test:   CIContext: %s\n", class_getName([context class]));
		/*
		 * Sent through a typed objc_msgSend, not -performSelector:, because -isOpenGLBased
		 * returns a BOOL and not an object: ARC would take the return value for one.
		 */
		SEL gl_sel = @selector(isOpenGLBased);
		if ([context respondsToSelector:gl_sel]) {
			BOOL (*ask)(id, SEL) = (BOOL (*)(id, SEL))objc_msgSend;
			printf("metal_test:   backend: %s\n", ask(context, gl_sel)
			    ? "OpenGL ES (CI::GLContext)" : "Metal (CI::MetalContext)");
		} else {
			printf("metal_test:   backend: -isOpenGLBased is not there to ask\n");
		}
		SEL dev_sel = @selector(device);
		if ([context respondsToSelector:dev_sel]) {
			id (*ask_device)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
			id device = ask_device(context, dev_sel);
			printf("metal_test:   the context's Metal device: %s\n",
			    device ? class_getName([device class]) : "nil");
		}
		/* orange, inverted by a kernel: 1, 0.5, 0 -> 0, 0.5, 1 */
		source = [[CIImage imageWithColor:[CIColor colorWithRed:1.0 green:0.5 blue:0.0]]
		    imageByCroppingToRect:rect];
		filter = [CIFilter filterWithName:@"CIColorInvert"];
		if (filter == nil) {
			printf("metal_test:   no CIColorInvert filter\n");
			return;
		}
		[filter setValue:source forKey:kCIInputImageKey];
		result = [filter valueForKey:kCIOutputImageKey];
		if (result == nil) {
			printf("metal_test:   the filter gave no image\n");
			return;
		}
		printf("metal_test:   running the filter kernel...\n");
		image = [context createCGImage:result fromRect:rect];
		if (image == NULL) {
			printf("metal_test:   CoreImage did not render: a filter kernel cannot run here\n");
			return;
		}
		memset(pixels, 0, sizeof(pixels));
		space = CGColorSpaceCreateDeviceRGB();
		bitmap = CGBitmapContextCreate(pixels, 4, 4, 8, 4 * 4, space,
		    kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
		if (bitmap != NULL) {
			CGContextDrawImage(bitmap, rect, image);
			printf("metal_test:   CoreImage rendered: first pixel %u %u %u %u (inverted orange is about 0 128 255 255)\n",
			    pixels[0], pixels[1], pixels[2], pixels[3]);
			CGContextRelease(bitmap);
		} else {
			printf("metal_test:   CoreImage rendered, but the pixels could not be read back\n");
		}
		CGColorSpaceRelease(space);
		CGImageRelease(image);
	}
}

/*
 * The K40's M0 (2026-11-08): what the Metal driver this port is to borrow -- hackios-xnu-userland a79ff07's
 * redwoodmetal.m, written for this same iOS (20F66) -- stands on, checked in this Metal before a line of it is built:
 * the private base classes and the designated initialisers Apple's own drivers send to super, the three ivars it
 * finds by name (the queue's command-buffer semaphore, which it gives back), the protocol it declares, and
 * MTLAddDevice, which Metal does not export and which is called by its address in the 20F66 cache -- so its first
 * instructions are compared with that cache's here, before anything may call it. Nothing is called; only looked at.
 */
#define DSC_UNSLID_BASE         0x180000000UL   /* where the arm64 cache starts unslid */
#define MTL_ADD_DEVICE_UNSLID   0x181a1875cUL   /* MTLAddDevice in 20F66 (a79ff07; ipsw: sub_181a1875c, no export) */

/* MTLAddDevice's first eight instructions in 20F66 (ipsw dyld dump): the same bytes at any slide (adrp's page
 * distance does not change when the whole cache moves) */
static const unsigned char add_device_20f66[32] = {
	0xff, 0x03, 0x02, 0xd1, 0xf4, 0x4f, 0x06, 0xa9, 0xfd, 0x7b, 0x07, 0xa9, 0xfd, 0xc3, 0x01, 0x91,
	0xe8, 0xc3, 0x00, 0x91, 0xff, 0x23, 0x03, 0xa9, 0x88, 0x09, 0x00, 0x90, 0x00, 0xd9, 0x41, 0xfd,
};

static void
metal_classes(void)
{
	static const struct {
		const char *cls, *sel;
		uintptr_t unslid;               /* where a79ff07 read it in 20F66 (0: not written down) */
	} inits[] = {
		{ "_MTLDevice", "init", 0 },
		{ "_MTLDevice", "initWithAcceleratorPort:", 0 },
		{ "_MTLObjectWithLabel", "init", 0 },
		{ "_MTLResource", NULL, 0 },
		{ "_MTLCommandQueue", "initWithDevice:descriptor:", 0x181a1d1fc },
		{ "_MTLCommandBuffer", "initWithQueue:retainedReferences:synchronousDebugMode:", 0 },
		{ "_MTLCommandEncoder", "initWithCommandBuffer:", 0 },
		{ "_MTLComputePipelineState", "initWithDevice:pipelineStateDescriptor:", 0 },
		{ "_MTLRenderPipelineState", "initWithDevice:pipelineStateDescriptor:", 0 },
		{ "_MTLDepthStencilState", "initWithDevice:depthStencilDescriptor:", 0x181a29b38 },
		{ "_MTLSamplerState", "initWithDevice:samplerDescriptor:", 0x181a2d414 },
		{ "_MTLFunction", "bitcodeData", 0 },
		{ "MTLComputePipelineDescriptorInternal", NULL, 0 },
		{ "MTLDepthStencilDescriptorInternal", NULL, 0 },
		{ "CAMetalLayer", "setDevice:", 0 },
	};
	static const struct {
		const char *cls, *ivar;
	} ivars[] = {
		{ "_MTLCommandQueue", "_commandBufferSemaphore" },
		{ "_MTLCommandQueue", "_completionQueue" },
		{ "_MTLCommandBuffer", "_needsCommandBufferSemaphoreSignal" },
	};
	static const char *const protocols[] = { "MTLDevice", "MTLDeviceSPI", "MTLCommandQueue", "MTLCommandBuffer" };
	uintptr_t slide = cache_slide(), base_slide;
	size_t length = 0;
	const void *start = _dyld_get_shared_cache_range(&length);
	const unsigned char *add;
	unsigned missing = 0;

	(void)dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_LAZY);    /* (CAMetalLayer's) */
	base_slide = start != NULL ? (uintptr_t)start - DSC_UNSLID_BASE : 0;
	printf("metal_test:   the cache at %p (%zu MB), slide %#lx; by MTLCreateSystemDefaultDevice %#lx: %s\n", start,
	    length >> 20, base_slide, slide, base_slide == slide ? "the same -- this is 20F66's cache" :
	    "NOT THE SAME -- this is not the cache the addresses below are of");
	for (size_t i = 0; i < sizeof(inits) / sizeof(inits[0]); i++) {
		Class cls = objc_getClass(inits[i].cls);
		Method m = cls != Nil && inits[i].sel != NULL ? class_getInstanceMethod(cls, sel_registerName(inits[i].sel)) : NULL;
		uintptr_t at = m != NULL ? (uintptr_t)method_getImplementation(m) - slide : 0;

		if (cls == Nil || (inits[i].sel != NULL && m == NULL)) {
			missing++;
		}
		printf("metal_test:   %s%s%s: %s", inits[i].cls, inits[i].sel != NULL ? " -" : "", inits[i].sel != NULL ?
		    inits[i].sel : "", cls == Nil ? "NO SUCH CLASS" : inits[i].sel == NULL ? "there" : m == NULL ? "NO SUCH METHOD" :
		    "there");
		if (cls != Nil) {
			printf(" (superclass %s, %zu bytes)", class_getSuperclass(cls) != Nil ? class_getName(class_getSuperclass(cls)) :
			    "none", class_getInstanceSize(cls));
		}
		if (m != NULL) {
			printf(", at %#lx%s", at, inits[i].unslid == 0 ? "" : at == inits[i].unslid ? " as a79ff07 read it" :
			    " -- a79ff07 read ANOTHER address");
		}
		printf("\n");
	}
	for (size_t i = 0; i < sizeof(ivars) / sizeof(ivars[0]); i++) {
		Class cls = objc_getClass(ivars[i].cls);
		Ivar ivar = cls != Nil ? class_getInstanceVariable(cls, ivars[i].ivar) : NULL;

		if (ivar == NULL) {
			missing++;
			printf("metal_test:   %s.%s: NOT THERE\n", ivars[i].cls, ivars[i].ivar);
		} else {
			printf("metal_test:   %s.%s: at +%#tx, %s\n", ivars[i].cls, ivars[i].ivar, ivar_getOffset(ivar),
			    ivar_getTypeEncoding(ivar) != NULL ? ivar_getTypeEncoding(ivar) : "(no type)");
		}
	}
	for (size_t i = 0; i < sizeof(protocols) / sizeof(protocols[0]); i++) {
		Protocol *p = objc_getProtocol(protocols[i]);

		missing += p == NULL;
		printf("metal_test:   protocol %s: %s\n", protocols[i], p != NULL ? "there" : "NOT THERE");
	}
	printf("metal_test:   MTLAddDevice by name (dlsym): %s\n", dlsym(RTLD_DEFAULT, "MTLAddDevice") != NULL ? "exported" :
	    "not exported, as in 20F66: by its address");
	add = (const unsigned char *)(slide + MTL_ADD_DEVICE_UNSLID);
	if (base_slide != slide || (uintptr_t)add < (uintptr_t)start || (uintptr_t)add >= (uintptr_t)start + length) {
		missing++;
		printf("metal_test:   MTLAddDevice at %#lx: not looked at (not this cache's address)\n", MTL_ADD_DEVICE_UNSLID);
	} else if (memcmp(add, add_device_20f66, sizeof(add_device_20f66)) == 0) {
		printf("metal_test:   MTLAddDevice at %#lx (%p): its first 8 instructions are 20F66's -- callable by address\n",
		    MTL_ADD_DEVICE_UNSLID, (const void *)add);
	} else {
		missing++;
		printf("metal_test:   MTLAddDevice at %#lx (%p): OTHER INSTRUCTIONS (%02x %02x %02x %02x ...) -- do not call it\n",
		    MTL_ADD_DEVICE_UNSLID, (const void *)add, add[0], add[1], add[2], add[3]);
	}
	printf("metal_test: classes: %s\n", missing == 0 ? "everything the borrowed driver stands on is there" :
	    "SOMETHING IS MISSING (above): the borrowed driver would not stand");
}

/*
 * The GPU's kernel service a Metal driver opens: a79ff07's RedwoodGPU is this port's HakiosGPU, with the same
 * interface -- Linux's msm requests as calls of its user client, a request's number its selector (0x40 GET_PARAM,
 * struct msm_param; tools/mesa/hakios-drm) -- and what it says of the GPU: the parameters a device describes itself
 * with (CHIP_ID with the speed bin above it, GMEM_SIZE, MAX_FREQ ...). A connection of its own, closed again.
 */
static void
gpu_params(void)
{
	static const struct {
		uint32_t param;
		const char *name;
	} params[] = {
		{ 0x01, "GPU_ID" }, { 0x02, "GMEM_SIZE" }, { 0x03, "CHIP_ID" }, { 0x04, "MAX_FREQ" }, { 0x05, "TIMESTAMP" },
		{ 0x06, "GMEM_BASE" }, { 0x07, "PRIORITIES" }, { 0x08, "PP_PGTABLE" }, { 0x09, "FAULTS" },
		{ 0x0a, "SUSPENDS" }, { 0x0e, "VA_START" }, { 0x0f, "VA_SIZE" }, { 0x10, "HIGHEST_BANK_BIT" },
		{ 0x12, "UBWC_SWIZZLE" }, { 0x13, "MACROTILE_MODE" },
	};
	io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("HakiosGPU"));
	io_connect_t gpu = IO_OBJECT_NULL;
	kern_return_t kr;
	unsigned answered = 0;

	if (service == IO_OBJECT_NULL) {
		printf("metal_test:   no HakiosGPU service: the kernel started no GPU\n");
		return;
	}
	kr = IOServiceOpen(service, mach_task_self(), 0, &gpu);
	IOObjectRelease(service);
	if (kr != KERN_SUCCESS) {
		printf("metal_test:   HakiosGPU would not open: %#x\n", kr);
		return;
	}
	for (size_t i = 0; i < sizeof(params) / sizeof(params[0]); i++) {
		struct {
			uint32_t pipe, param;
			uint64_t value;
			uint32_t len, pad;
		} request = { 1, params[i].param, 0, 0, 0 };    /* (pipe 1: MSM_PIPE_3D0, which Linux's asks for) */
		size_t size = sizeof(request);

		kr = IOConnectCallStructMethod(gpu, 0x40, &request, sizeof(request), &request, &size);
		if (kr == KERN_SUCCESS) {
			answered++;
			printf("metal_test:   GET_PARAM %-16s = %#llx (%llu)\n", params[i].name, (unsigned long long)request.value,
			    (unsigned long long)request.value);
		} else {
			printf("metal_test:   GET_PARAM %-16s : no answer (%#x)\n", params[i].name, kr);
		}
	}
	IOServiceClose(gpu);
	printf("metal_test: gpu: HakiosGPU opened, %u of %zu parameters answered\n", answered,
	    sizeof(params) / sizeof(params[0]));
}

/*
 * (the K40's W11, 2026-12-11) draws200: hakios-metal's own microbenchmark, run on this port's Metal. Upstream HakiOS's
 * Metal core (oosexgang/hakios-metal) says of it in its README: 200 identical additive draws into one 64x64 target
 * leave every pixel at exactly 200, in 591 us of GPU time as one command buffer against 8576 us as 200 command
 * buffers, and the 200 take 2.6 ms from the first call to the last pixel read, 419 us of it the GPU's -- so no more
 * than about 11 us of CPU a draw. Whether this stack (our runtime, src/alioth_metal.m, over Gallium and freedreno) is
 * at or under that is the question work/out/w11/b-pm4-eval.md section 6 asks before a second backend is worth porting.
 *
 * The same case here: one triangle over the whole target, a fragment of 1/255 in every channel, blending on (add,
 * one + one), RGBA8Unorm, 64x64. Case A draws N times into one command buffer (one encoder, cleared to 0, N times
 * -setRenderPipelineState: and a draw); case B the same N draws as N command buffers of one draw each, into the same
 * texture (the first clears, the others load), each committed, the last waited for. Per round, in mach_absolute_time:
 *
 *   encode   the first call (-commandBuffer) to -endEncoding returned. Only a RECORDING here: this runtime replays
 *            the draws into Gallium at -commit (-[AliothMetalCommandBuffer aliothRun]), so
 *   commit   -commit called to returned holds the replay, freedreno's flush and the submit -- the CPU work
 *            hakios-metal does while encoding. "cpu" below is the two together;
 *   wait     -commit returned to -waitUntilCompleted returned;
 *   total    the first call to the last pixel read and checked (hakios-metal's "first call to last pixel read");
 *   GPU      GPUEndTime - GPUStartTime, when the runtime fills them in ("n/a" when 0). Ours are host times -- the
 *            flush, or the queue's buffer before seen done, to this one seen done (alioth_metal.m) -- not the GPU's
 *            own counters; for B the buffers' own summed, and the first start to the last end beside it.
 *
 * One warm-up round of each case is not counted (the pipeline's first use makes its variants); then the median and
 * the minimum over ROUNDS. Every round's pixels are checked: all four channels of every pixel equal to min(N, 255),
 * N additions of 1/255. Exit 0 when every pixel of every round was right, 1 when not, 2 when it could not run.
 */
#define DRAWS_SIZE              64      /* the target's width and height */
#define DRAWS_PIXELS            (DRAWS_SIZE * DRAWS_SIZE)
#define DRAWS_METAL_DRIVER      "/redwood/lib/libhakios.metal.dylib"
#define DRAWS_GL_LIBRARY        "/System/Library/Extensions/AppleMetalGLRenderer.bundle/default.metallib"

/* sent by name to the port's driver, which has no header here (as src/ca_metal_probe.m does) */
@interface NSObject (MetalTestDriver)
- (instancetype)initWithAcceleratorPort:(io_service_t)port;    /* AliothMetalDevice (libhakios.metal.dylib) */
- (void *)mesaDevice;                                           /* its compiler library's device, NULL without one */
@end

/* the vertex stage makes its one triangle out of the vertex number: (-1,-1) (3,-1) (-1,3) covers the target */
static NSString *const draws_source = @
	"#include <metal_stdlib>\n"
	"using namespace metal;\n"
	"struct DrawsOut { float4 position [[position]]; };\n"
	"vertex DrawsOut draws_vertex(uint vid [[vertex_id]]) {\n"
	"    DrawsOut o;\n"
	"    float2 p = float2((vid << 1) & 2, vid & 2);\n"
	"    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
	"    return o;\n"
	"}\n"
	"fragment float4 draws_fragment() { return float4(1.0 / 255.0); }\n";

static id<MTLDevice> draws_dev;
static id draws_registered;                     /* the port's device, when this process registered it */
static id<MTLCommandQueue> draws_queue;
static id<MTLRenderPipelineState> draws_pipeline;
static id<MTLTexture> draws_target;
static id<MTLBuffer> draws_readback;            /* a private target is read through a blit into this */
static id<MTLBuffer> draws_colour;              /* the fallback's: clearFragment01 fills with the float4 of its buffer */
static MTLRenderPassDescriptor *draws_clear, *draws_load;
static MTLPrimitiveType draws_primitive = MTLPrimitiveTypeTriangle;
static NSUInteger draws_vertices = 3;
static unsigned draws_n, draws_want;
static mach_timebase_info_data_t draws_tb;

/* one round's numbers, in microseconds */
struct draws_round {
	double total, cpu, encode, commit, wait;
	double gpu, span;                       /* < 0: the runtime did not fill them in */
	unsigned good;                          /* pixels at the value wanted */
	unsigned char bad[4];                   /* the first that was not */
	int failed;                             /* a command buffer did not end Completed */
};

/* the rounds of one case: medians, and the minima of the two that matter */
struct draws_summary {
	double total, cpu, encode, commit, wait, gpu, span;
	double total_min, cpu_min;
	unsigned good, failed;                  /* the fewest right pixels of a round; rounds that failed */
	unsigned char bad[4];                   /* a wrong pixel, of the first round that had one */
};

static double
draws_us(uint64_t from, uint64_t to)
{
	return (double)(to - from) * draws_tb.numer / draws_tb.denom / 1000.0;
}

/*
 * The device. MTLCreateSystemDefaultDevice() first, and that is what a program of /redwood/bin usually gets nil from:
 * the port's driver is registered only in the applications inject_ui.c allows (metal_for_allowed) and, with ca_metal=1,
 * in backboardd. Then it is registered in this process the same way ca_metal_probe does it -- Metal's own discovery
 * asked first (MTLAddDevice asserts the array it makes: the call above), libhakios.metal.dylib's AliothMetalDevice
 * started on IOAcceleratorES and handed to MTLAddDevice -- and MTLCreateSystemDefaultDevice() asked again.
 */
static id<MTLDevice>
draws_device(void)
{
	id<MTLDevice> device = MTLCreateSystemDefaultDevice();
	void (*add)(id);
	io_service_t service;
	Class cls;
	id mine;

	if (device != nil) {
		printf("metal_test: draws200: device \"%s\" (%s), Metal's own answer\n", [[device name] UTF8String],
		    class_getName([(id)device class]));
		return device;
	}
	if (dlopen(DRAWS_METAL_DRIVER, RTLD_NOW) == NULL) {
		printf("metal_test: draws200: MTLCreateSystemDefaultDevice() = nil, and %s will not load (%s): no Metal "
		    "here (an image without METAL=1?)\n", DRAWS_METAL_DRIVER, dlerror());
		return nil;
	}
	if ((cls = objc_getClass("AliothMetalDevice")) == Nil ||
	    (add = (void (*)(id))dlsym(RTLD_DEFAULT, "MTLAddDevice")) == NULL) {
		printf("metal_test: draws200: MTLCreateSystemDefaultDevice() = nil, and %s\n", cls == Nil ?
		    DRAWS_METAL_DRIVER " has no AliothMetalDevice" : "Metal has no MTLAddDevice");
		return nil;
	}
	if ((service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("IOAcceleratorES"))) == IO_OBJECT_NULL) {
		printf("metal_test: draws200: MTLCreateSystemDefaultDevice() = nil, and no IOAcceleratorES service to hand "
		    "the port's device (the kernel started no GPU?)\n");
		return nil;
	}
	mine = [[cls alloc] initWithAcceleratorPort:service];
	IOObjectRelease(service);       /* (the device keeps its own reference) */
	if (mine == nil || ([mine respondsToSelector:@selector(mesaDevice)] && [mine mesaDevice] == NULL)) {
		printf("metal_test: draws200: MTLCreateSystemDefaultDevice() = nil, and the port's device %s\n", mine == nil ?
		    "would not start (-initWithAcceleratorPort: gave nil)" :
		    "has no compiler library (libhakios.air, a started GPU: boot-arg gpu=1)");
		return nil;
	}
	add(mine);
	draws_registered = mine;        /* (kept for the process's life, as in an application) */
	device = MTLCreateSystemDefaultDevice();
	printf("metal_test: draws200: device \"%s\" (%s), the port's driver registered in this process (MTLAddDevice); "
	    "MTLCreateSystemDefaultDevice() now answers %s\n", [[(id<MTLDevice>)mine name] UTF8String],
	    class_getName([mine class]), device == nil ? "nil still: the device itself is used" :
	    device == (id<MTLDevice>)mine ? "it" : "ANOTHER object: that one is used");
	return device != nil ? device : (id<MTLDevice>)mine;
}

/*
 * The pipeline: the shaders compiled here from MSL (-newLibraryWithSource:, Metal's compiler service -- System Check's
 * source-built tests and src/alioth_mps.m's kernels use it every round). If that is not to be had in this process,
 * the road System Check took before it was (its triangle_pipeline): Apple's clearFragment01 out of
 * AppleMetalGLRenderer's library, which fills with the float4 at the start of its buffer 14, and no vertex function --
 * the driver's cue to supply its full-screen quad, drawn as a strip of its four corners. Blending: add, one + one.
 */
static BOOL
draws_make_pipeline(void)
{
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	MTLRenderPipelineColorAttachmentDescriptor *c;
	id<MTLLibrary> library;
	NSError *error = nil;

	library = [draws_dev newLibraryWithSource:draws_source options:nil error:&error];
	if (library != nil) {
		d.vertexFunction = [library newFunctionWithName:@"draws_vertex"];
		d.fragmentFunction = [library newFunctionWithName:@"draws_fragment"];
		if (d.vertexFunction == nil || d.fragmentFunction == nil) {
			printf("metal_test: draws200: the library compiled, but has no draws_vertex / draws_fragment\n");
			return NO;
		}
		printf("metal_test: draws200: shaders compiled here from MSL (-newLibraryWithSource:)\n");
	} else {
		NSData *data = [NSData dataWithContentsOfFile:@DRAWS_GL_LIBRARY];
		id<MTLFunction> fragment = nil;
		float *f;

		printf("metal_test: draws200: run-time MSL is NOT available in this process (-newLibraryWithSource: gave nil: "
		    "%s) -- falling back to AppleMetalGLRenderer's clearFragment01 and the driver's own full-screen quad\n",
		    error != nil ? [[error localizedDescription] UTF8String] : "no error");
		error = nil;
		library = data == nil ? nil : [draws_dev newLibraryWithData:dispatch_data_create([data bytes], [data length],
		    NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&error];
		if (library != nil) {
			fragment = [library newFunctionWithName:@"clearFragment01"];
		}
		if (fragment == nil) {
			printf("metal_test: draws200: and the fallback is not there either (%s): no shaders, nothing drawn\n",
			    data == nil ? "no " DRAWS_GL_LIBRARY : library == nil ? "-newLibraryWithData: gave nil" :
			    "no clearFragment01 in it");
			return NO;
		}
		d.vertexFunction = nil;
		d.fragmentFunction = fragment;
		draws_primitive = MTLPrimitiveTypeTriangleStrip;
		draws_vertices = 4;
		draws_colour = [draws_dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
		if (draws_colour == nil || (f = [draws_colour contents]) == NULL) {
			printf("metal_test: draws200: no buffer for the fallback's colour\n");
			return NO;
		}
		memset(f, 0, 256);
		f[0] = f[1] = f[2] = f[3] = 1.0f / 255.0f;
	}
	c = d.colorAttachments[0];
	c.pixelFormat = MTLPixelFormatRGBA8Unorm;
	c.blendingEnabled = YES;
	c.rgbBlendOperation = MTLBlendOperationAdd;
	c.alphaBlendOperation = MTLBlendOperationAdd;
	c.sourceRGBBlendFactor = MTLBlendFactorOne;
	c.sourceAlphaBlendFactor = MTLBlendFactorOne;
	c.destinationRGBBlendFactor = MTLBlendFactorOne;
	c.destinationAlphaBlendFactor = MTLBlendFactorOne;
	@try {
		draws_pipeline = [draws_dev newRenderPipelineStateWithDescriptor:d error:&error];
	} @catch (NSException *exception) {
		printf("metal_test: draws200: the pipeline was refused: %s\n", [[exception reason] UTF8String]);
		return NO;
	}
	if (draws_pipeline == nil) {
		printf("metal_test: draws200: no pipeline (%s)\n", error != nil ? [[error localizedDescription] UTF8String] :
		    "nil, no error");
		return NO;
	}
	return YES;
}

/* the fallback's colour at every fragment buffer index of an encoder (the shader's is 14; every one, as System Check) */
static void
draws_bind(id<MTLRenderCommandEncoder> encoder)
{
	if (draws_colour == nil) {
		return;
	}
	for (NSUInteger i = 0; i < 16; i++) {
		[encoder setFragmentBuffer:draws_colour offset:0 atIndex:i];
	}
}

/* 1 when a command buffer did not end Completed (the first few said) */
static int
draws_failed(id<MTLCommandBuffer> buffer)
{
	static unsigned said;

	if ([buffer status] == MTLCommandBufferStatusCompleted) {
		return 0;
	}
	if (said++ < 5) {
		printf("metal_test: draws200:   a command buffer ended with status %ld%s%s\n", (long)[buffer status],
		    [buffer error] != nil ? ": " : "", [buffer error] != nil ? [[[buffer error] localizedDescription] UTF8String] :
		    "");
	}
	return 1;
}

/* every pixel of the target read back and checked: how many have draws_want in all four channels */
static unsigned
draws_pixels(unsigned char bad[4])
{
	static unsigned char px[DRAWS_SIZE * DRAWS_SIZE * 4];
	unsigned good = 0, first = 1;

	if (draws_readback != nil) {
		id<MTLCommandBuffer> buffer = [draws_queue commandBuffer];
		id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];

		[blit copyFromTexture:draws_target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
		    sourceSize:MTLSizeMake(DRAWS_SIZE, DRAWS_SIZE, 1) toBuffer:draws_readback destinationOffset:0
		    destinationBytesPerRow:DRAWS_SIZE * 4 destinationBytesPerImage:sizeof(px)];
		[blit endEncoding];
		[buffer commit];
		[buffer waitUntilCompleted];
		memcpy(px, [draws_readback contents], sizeof(px));
	} else {
		[draws_target getBytes:px bytesPerRow:DRAWS_SIZE * 4 fromRegion:MTLRegionMake2D(0, 0, DRAWS_SIZE, DRAWS_SIZE)
		    mipmapLevel:0];
	}
	for (unsigned i = 0; i < DRAWS_SIZE * DRAWS_SIZE; i++) {
		const unsigned char *p = px + i * 4;

		if (p[0] == draws_want && p[1] == draws_want && p[2] == draws_want && p[3] == draws_want) {
			good++;
		} else if (first) {
			memcpy(bad, p, 4);
			first = 0;
		}
	}
	return good;
}

/* a command buffer's GPUEndTime - GPUStartTime in us, or -1 when the runtime left them 0 */
static double
draws_gpu_us(id<MTLCommandBuffer> buffer)
{
	CFTimeInterval start = [buffer GPUStartTime], end = [buffer GPUEndTime];

	return start > 0 && end >= start ? (end - start) * 1e6 : -1;
}

/* case A: the N draws in one command buffer */
static void
draws_one_buffer(struct draws_round *r)
{
	memset(r, 0, sizeof(*r));
	@autoreleasepool {
		uint64_t t0, t1, t2, t3, t4;
		id<MTLCommandBuffer> buffer;
		id<MTLRenderCommandEncoder> encoder;

		t0 = mach_absolute_time();
		buffer = [draws_queue commandBuffer];
		encoder = [buffer renderCommandEncoderWithDescriptor:draws_clear];
		if (encoder == nil) {
			printf("metal_test: draws200:   no command buffer or render encoder\n");
			r->failed = 1;
			r->gpu = r->span = -1;
			return;
		}
		draws_bind(encoder);
		for (unsigned i = 0; i < draws_n; i++) {
			[encoder setRenderPipelineState:draws_pipeline];
			[encoder drawPrimitives:draws_primitive vertexStart:0 vertexCount:draws_vertices];
		}
		[encoder endEncoding];
		t1 = mach_absolute_time();
		[buffer commit];
		t2 = mach_absolute_time();
		[buffer waitUntilCompleted];
		t3 = mach_absolute_time();
		r->good = draws_pixels(r->bad);
		t4 = mach_absolute_time();
		r->failed = draws_failed(buffer);
		r->encode = draws_us(t0, t1);
		r->commit = draws_us(t1, t2);
		r->cpu = draws_us(t0, t2);
		r->wait = draws_us(t2, t3);
		r->total = draws_us(t0, t4);
		r->gpu = r->span = draws_gpu_us(buffer);
	}
}

/* case B: the same N draws as N command buffers of one draw each, the last one waited for (one queue, in order) */
static void
draws_many_buffers(struct draws_round *r)
{
	memset(r, 0, sizeof(*r));
	@autoreleasepool {
		NSMutableArray<id<MTLCommandBuffer>> *buffers = [NSMutableArray arrayWithCapacity:draws_n];
		uint64_t t0, t1, t2, t3, encode = 0, commit = 0;
		CFTimeInterval first = 0, last = 0;
		double sum = 0;
		int known = 1;

		t0 = mach_absolute_time();
		for (unsigned i = 0; i < draws_n; i++) {
			uint64_t a = mach_absolute_time(), b, c;
			id<MTLCommandBuffer> buffer = [draws_queue commandBuffer];
			id<MTLRenderCommandEncoder> encoder = [buffer renderCommandEncoderWithDescriptor:i == 0 ? draws_clear :
			    draws_load];

			if (encoder == nil) {
				printf("metal_test: draws200:   no command buffer or render encoder for draw %u\n", i);
				r->failed = 1;
				break;
			}
			draws_bind(encoder);
			[encoder setRenderPipelineState:draws_pipeline];
			[encoder drawPrimitives:draws_primitive vertexStart:0 vertexCount:draws_vertices];
			[encoder endEncoding];
			b = mach_absolute_time();
			[buffer commit];
			c = mach_absolute_time();
			encode += b - a;
			commit += c - b;
			[buffers addObject:buffer];
		}
		t1 = mach_absolute_time();
		[[buffers lastObject] waitUntilCompleted];
		t2 = mach_absolute_time();
		r->good = draws_pixels(r->bad);
		t3 = mach_absolute_time();
		r->encode = draws_us(0, encode);
		r->commit = draws_us(0, commit);
		r->cpu = draws_us(t0, t1);
		r->wait = draws_us(t1, t2);
		r->total = draws_us(t0, t3);
		/* (done already, the last one being: waited for again only so that a status is final) */
		for (id<MTLCommandBuffer> buffer in buffers) {
			CFTimeInterval start, end;

			[buffer waitUntilCompleted];
			r->failed |= draws_failed(buffer);
			start = [buffer GPUStartTime];
			end = [buffer GPUEndTime];
			if (start <= 0 || end < start) {
				known = 0;
				continue;
			}
			sum += end - start;
			first = first == 0 || start < first ? start : first;
			last = end > last ? end : last;
		}
		r->gpu = known && [buffers count] != 0 ? sum * 1e6 : -1;
		r->span = known && [buffers count] != 0 ? (last - first) * 1e6 : -1;
	}
}

static int
draws_by_value(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y;
}

/* the median of one field of the rounds (its minimum into *min); -1 if any round has it < 0 (not filled in) */
static double
draws_median(const struct draws_round *rounds, unsigned count, size_t field, double *min)
{
	double *v = calloc(count, sizeof(double)), median;

	for (unsigned i = 0; i < count; i++) {
		v[i] = *(const double *)((const char *)&rounds[i] + field);
	}
	qsort(v, count, sizeof(double), draws_by_value);
	median = count % 2 != 0 ? v[count / 2] : (v[count / 2 - 1] + v[count / 2]) / 2;
	if (min != NULL) {
		*min = v[0];
	}
	if (v[0] < 0) {
		median = -1;
	}
	free(v);
	return median;
}

/* one warm-up round (not counted), then `count` rounds of a case, summed up */
static void
draws_case(void (*run)(struct draws_round *), unsigned count, struct draws_summary *s)
{
	struct draws_round warm, *rounds = calloc(count, sizeof(*rounds));

	memset(s, 0, sizeof(*s));
	run(&warm);
	s->good = DRAWS_PIXELS;
	for (unsigned i = 0; i < count; i++) {
		run(&rounds[i]);
		s->failed += rounds[i].failed != 0;
		if (rounds[i].good < DRAWS_PIXELS && s->good == DRAWS_PIXELS) {
			memcpy(s->bad, rounds[i].bad, 4);
		}
		s->good = rounds[i].good < s->good ? rounds[i].good : s->good;
	}
	s->total = draws_median(rounds, count, offsetof(struct draws_round, total), &s->total_min);
	s->cpu = draws_median(rounds, count, offsetof(struct draws_round, cpu), &s->cpu_min);
	s->encode = draws_median(rounds, count, offsetof(struct draws_round, encode), NULL);
	s->commit = draws_median(rounds, count, offsetof(struct draws_round, commit), NULL);
	s->wait = draws_median(rounds, count, offsetof(struct draws_round, wait), NULL);
	s->gpu = draws_median(rounds, count, offsetof(struct draws_round, gpu), NULL);
	s->span = draws_median(rounds, count, offsetof(struct draws_round, span), NULL);
	free(rounds);
}

/* a case's one line */
static void
draws_say(const char *name, unsigned buffers, unsigned count, const struct draws_summary *s)
{
	char gpu[128], pixels[128], failed[32] = "";

	if (s->gpu < 0) {
		snprintf(gpu, sizeof(gpu), "n/a");
	} else if (buffers > 1) {
		snprintf(gpu, sizeof(gpu), "%.0f us (the buffers' own, summed; first start to last end %.0f us)", s->gpu,
		    s->span);
	} else {
		snprintf(gpu, sizeof(gpu), "%.0f us", s->gpu);
	}
	if (s->good == DRAWS_PIXELS) {
		snprintf(pixels, sizeof(pixels), "%u/%d = %u", s->good, DRAWS_PIXELS, draws_want);
	} else {
		snprintf(pixels, sizeof(pixels), "%u/%d = %u -- WRONG (one read %u %u %u %u)", s->good, DRAWS_PIXELS,
		    draws_want, s->bad[0], s->bad[1], s->bad[2], s->bad[3]);
	}
	if (s->failed != 0) {
		snprintf(failed, sizeof(failed), ", %u FAILED", s->failed);
	}
	printf("metal_test: draws200 %s: %u draws, %u cb%s: total median %.0f us (%.1f us/draw), cpu %.0f us "
	    "(%.1f us/draw: encode %.0f, commit %.0f), wait %.0f us, GPU %s, pixels %s; min total %.0f us, cpu %.0f us "
	    "(%u rounds%s)\n", name, draws_n, buffers, buffers > 1 ? "s" : "", s->total, s->total / draws_n, s->cpu,
	    s->cpu / draws_n, s->encode, s->commit, s->wait, gpu, pixels, s->total_min, s->cpu_min, count, failed);
}

static int
draws200(const char *n_text, const char *rounds_text)
{
	unsigned long n = 200, rounds = 10;
	struct draws_summary a, b;
	MTLTextureDescriptor *t;
	char *end, gpu_a[32] = "n/a", gpu_b[32] = "n/a";
	double per_draw;

	if (n_text != NULL && ((n = strtoul(n_text, &end, 10)) < 1 || n > 100000 || *end != '\0')) {
		printf("metal_test: draws200: N is a number of draws, 1 to 100000 (not %s)\n", n_text);
		return 2;
	}
	if (rounds_text != NULL && ((rounds = strtoul(rounds_text, &end, 10)) < 1 || rounds > 1000 || *end != '\0')) {
		printf("metal_test: draws200: ROUNDS is 1 to 1000 (not %s)\n", rounds_text);
		return 2;
	}
	draws_n = (unsigned)n;
	draws_want = n > 255 ? 255 : (unsigned)n;
	mach_timebase_info(&draws_tb);
	printf("metal_test: draws200: %u additive draws (one + one, 1/255 a draw) of a triangle over a %dx%d RGBA8 target, "
	    "as 1 command buffer (A) and as %u (B); %lu rounds each after one warm-up\n", draws_n, DRAWS_SIZE, DRAWS_SIZE,
	    draws_n, rounds);
	@autoreleasepool {
		if ((draws_dev = draws_device()) == nil) {
			return 2;
		}
		/* room for all of B's buffers at once: the queue's 64 by default would hold the 65th -commandBuffer until
		 * the first was done, and time Metal's own throttle instead of the driver */
		draws_queue = [draws_dev newCommandQueueWithMaxCommandBufferCount:draws_n + 2 > 64 ? draws_n + 2 : 64];
		if (draws_queue == nil) {
			printf("metal_test: draws200: no command queue\n");
			return 2;
		}
		if (!draws_make_pipeline()) {
			return 2;
		}
		t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:DRAWS_SIZE
		    height:DRAWS_SIZE mipmapped:NO];
		t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		t.storageMode = MTLStorageModeShared;
		if ((draws_target = [draws_dev newTextureWithDescriptor:t]) == nil) {
			t.storageMode = MTLStorageModePrivate;
			draws_target = [draws_dev newTextureWithDescriptor:t];
			draws_readback = [draws_dev newBufferWithLength:DRAWS_SIZE * DRAWS_SIZE * 4
			    options:MTLResourceStorageModeShared];
		}
		if (draws_target == nil || (t.storageMode == MTLStorageModePrivate && draws_readback == nil)) {
			printf("metal_test: draws200: no %dx%d RGBA8 target (or no buffer to read it back through)\n", DRAWS_SIZE,
			    DRAWS_SIZE);
			return 2;
		}
		draws_clear = [MTLRenderPassDescriptor renderPassDescriptor];
		draws_clear.colorAttachments[0].texture = draws_target;
		draws_clear.colorAttachments[0].loadAction = MTLLoadActionClear;
		draws_clear.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
		draws_clear.colorAttachments[0].storeAction = MTLStoreActionStore;
		draws_load = [MTLRenderPassDescriptor renderPassDescriptor];
		draws_load.colorAttachments[0].texture = draws_target;
		draws_load.colorAttachments[0].loadAction = MTLLoadActionLoad;
		draws_load.colorAttachments[0].storeAction = MTLStoreActionStore;
		printf("metal_test: draws200: target %s; %s a draw; GPU = the runtime's GPUStartTime..GPUEndTime (this "
		    "port's: host times, the flush to the fence seen done)\n", draws_readback != nil ?
		    "private, read back through a blit" : "shared, read back with -getBytes:", draws_colour != nil ?
		    "a triangle strip of the driver's 4 corners (and 16 -setFragmentBuffer: an encoder)" :
		    "1 triangle of 3 vertices");

		draws_case(draws_one_buffer, (unsigned)rounds, &a);
		draws_say("A", 1, (unsigned)rounds, &a);
		draws_case(draws_many_buffers, (unsigned)rounds, &b);
		draws_say("B", draws_n, (unsigned)rounds, &b);
	}
	/*
	 * Against hakios-metal's figure: its 2.6 ms from the first call to the last pixel read, less its 419 us on the GPU,
	 * over 200 draws -- the same subtraction made here with A's medians (cpu / N where the runtime gave no GPU times).
	 */
	per_draw = (a.gpu >= 0 ? a.total - a.gpu : a.cpu) / draws_n;
	if (a.gpu >= 0) {
		snprintf(gpu_a, sizeof(gpu_a), "%.0f us", a.gpu);
	}
	if (b.gpu >= 0) {
		snprintf(gpu_b, sizeof(gpu_b), "%.0f us", b.gpu);
	}
	printf("metal_test: draws200: A against B: total %.0f vs %.0f us (B %.1fx A), GPU %s vs %s; one cb, %s / draws = "
	    "%.1f us a draw, %s hakios-metal's README for the same case: (2600 - 419) / 200 = 10.9 us, GPU 591 us in 1 cb "
	    "vs 8576 us in 200\n", a.total, b.total, a.total > 0 ? b.total / a.total : 0, gpu_a, gpu_b,
	    a.gpu >= 0 ? "(total - GPU)" : "cpu (no GPU times)", per_draw, per_draw <= 10.9 ? "AT OR UNDER" : "OVER");
	return a.good == DRAWS_PIXELS && b.good == DRAWS_PIXELS && a.failed == 0 && b.failed == 0 ? 0 : 1;
}

int
main(int argc, char **argv)
{
	struct sigaction sa = { 0 };

	/* every line as it happens: a call that kills the process must not take the log with it */
	setvbuf(stdout, NULL, _IONBF, 0);
	/* and where it died, since the kernel's report never arrives here (see fault()) */
	sa.sa_sigaction = fault;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGABRT, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);

	/* one question, asked by a process of its own (see in_a_new_process) */
	if (argc > 1) {
		if (strcmp(argv[1], "ci-default") == 0) {
			coreimage();
		} else if (strcmp(argv[1], "ci-software") == 0) {
			coreimage_options = @{ @"kCIContextUseSoftwareRenderer": @YES };
			coreimage();
		} else if (strcmp(argv[1], "ci-eagl") == 0) {
			coreimage_over_eagl = 1;
			coreimage();
		} else if (strcmp(argv[1], "ci-eagl-software") == 0) {
			coreimage_over_eagl = 2;
			coreimage();
		} else if (strcmp(argv[1], "plugins") == 0) {
			plugins();
		} else if (strcmp(argv[1], "classes") == 0) {
			metal_classes();
		} else if (strcmp(argv[1], "gpu") == 0) {
			printf("metal_test: the services Metal looks for (IOAcceleratorES)\n");
			accelerators();
			printf("metal_test: the GPU's kernel service (HakiosGPU)\n");
			gpu_params();
			printf("metal_test: the device a program gets\n");
			the_device();
		} else if (strcmp(argv[1], "draws200") == 0) {
			return draws200(argc > 2 ? argv[2] : NULL, argc > 3 ? argv[3] : NULL);
		} else {
			printf("metal_test: no such question: %s\n", argv[1]);
			return 2;
		}
		return 0;
	}

	printf("metal_test: the services Metal looks for (IOAcceleratorES)\n");
	accelerators();
	printf("metal_test: what the registry has that is a GPU\n");
	gpu_services();
	printf("metal_test: the device a program gets\n");
	the_device();
	printf("metal_test: what iOS publishes about graphics (artwork, not rendering)\n");
	gestalt();
	printf("metal_test: CoreImage, which has a path without Metal\n");
	/*
	 * The ones that matter go first: a session can run out before the end, and these are the
	 * answer everything else is waiting for. The default context is known to crash in
	 * CI::GLContext::init() with no GL context to work with (see docs/metal.md), so the question
	 * is whether giving it one -- ours, Mesa behind src/eagl.c -- is enough.
	 */
	in_a_new_process("a CIContext over an EAGLContext (the GPU)", "ci-eagl", 120);
	in_a_new_process("a CIContext over an EAGLContext (software Mesa)", "ci-eagl-software", 180);
	in_a_new_process("the default CIContext", "ci-default", 60);
	in_a_new_process("a software-renderer CIContext", "ci-software", 60);
	/*
	 * Last on purpose: taking a bundle's principal class loads that bundle's code and runs its
	 * initialisers -- for AGXMetalA11.bundle, Apple's own driver for the A11's GPU, which this
	 * image does carry.
	 */
	in_a_new_process("loading the plug-in bundles of " EXTENSIONS, "plugins", 90);
	return 0;
}
