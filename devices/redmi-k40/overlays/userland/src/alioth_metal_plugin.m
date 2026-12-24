/*
 * AliothMetal.bundle: the Metal plug-in that Apple's own Metal finds (2026-12-13; with the boot-arg metal_plugin=1 until
 * 2026-12-24, by default since, for Apple Maps -- metal_plugin=0: not at all).
 *
 * (2026-12-24) By default only the programs of METAL_PROCS_DEFAULT (Apple Maps) and those named in metal_procs= or
 * /redwood/etc/metal-procs are given the device here; the applications keep the one their own library registers
 * (inject_ui.c), as before. With metal_plugin=1, as from 2026-12-13 to 12-24, the applications' rules below apply here
 * as well.
 *
 * The kernel's accelerator service ("sgx", class IOAcceleratorES, iokit/Kernel/MiniIOMobileFramebuffer.cpp) then names
 * it: MetalPluginName "AliothMetal" -- /System/Library/Extensions/AliothMetal.bundle, a link in the system image to
 * /redwood/lib/AliothMetal.bundle (build.sh) -- and MetalPluginClassName "AliothMetalPlugin", the class below. Metal's
 * discovery in 20F66 (MTLCreateSystemDefaultDevice -> MTLRegisterDevices -> getMetalPluginClassForService) opens that
 * bundle in every process that asks it for a device, takes the class by name (the bundle's principal class if not),
 * checks that it is a subclass of _MTLDevice, then sends it objc_alloc and -initWithAcceleratorPort: with the service,
 * and registers what comes back (MTLAddDevice); a nil is passed over without a word. Nothing on that road checks a
 * signature, an entitlement or the sandbox. So +allocWithZone: decides, once per process:
 *   - no: nil. Metal has no device -- as without the boot-arg, as before;
 *   - yes: the port's driver (libhakios.metal.dylib, the path inject_ui.c opens, so one image of it per process) and an
 *     AliothMetalDevice of its, which Metal itself starts and registers -- the device the applications already had, now
 *     found by Metal. No device class of its own here.
 *
 * Who is given it: the applications the owner allows, by the rules inject_ui.c had (src/metal_allow.h: metal_apps=,
 * /redwood/etc/metal-apps, metal_flutter=1, MediaRemoteUI with mrui_metal=1), and the programs of the system named in
 * the boot-arg metal_procs=NAME,NAME or in /redwood/etc/metal-procs, one a line -- Apple Maps alone by default (since
 * 2026-12-24): each one named would load Mesa and the driver and move its Core Image, Vision and the like onto the GPU,
 * which none of the others has been tried with. (The applications' rules: with metal_plugin=1 only, above.) App
 * extensions and widgets: only when named. SpringBoard: only when the boot-arg names it (the kernel reads the boot-arg
 * alone, and does not show SpringBoard the two names otherwise, so this is not even loaded there).
 * backboardd: never, whatever is named. The kernel does not show it the two names at all, and this declines there too:
 * its compositor stays on OpenGL ES, and ca_metal=1 has its own registration there (alioth_metal.m,
 * alioth_ca_metal_register: the strike counter and the hang watchdog), which a device found by Metal would leave
 * unarmed -- a crash loop would then be a black screen for good.
 *
 * This code runs in every process that asks Metal for a device, so it is small: no +load, no constructor, nothing of
 * Mesa or the driver before a yes. One line per process on the console:
 *   aliothmetal-plugin[NAME PID]: allowed|declined, WHY
 * Built without ARC, as the driver (build.sh, METAL=1).
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <sys/sysctl.h>

#include "metal_allow.h"

#define METAL_COMPILER   "/redwood/lib/libhakios.air.dylib"
#define METAL_PROCS_FILE "/redwood/etc/metal-procs"
/*
 * (2026-12-24) the programs of the system given the device without being named: Apple Maps (back in the system image
 * that day; it draws with Metal only -- VectorKit -- and was blank without it). Phone 2026-12-24 with metal_plugin=1
 * metal_procs=Maps: its map tiles over Wi-Fi, the standard map and the satellite view drawn right (issue #11's fix).
 */
#define METAL_PROCS_DEFAULT "Maps"

/* Metal's private base class: only its name is used here (the subclass test Metal makes); the driver declares more */
@interface _MTLDevice : NSObject
@end

@interface AliothMetalPlugin : _MTLDevice
@end

static struct {
	dispatch_once_t once;
	Class device;           /* AliothMetalDevice once allowed and the driver opened; Nil: no device here */
} plugin;

/* the one line of this process: to the console, where the kernel's log keeps it, in one write */
static void
plugin_say(const char *verdict, const char *why)
{
	char line[768];
	const char *name = getprogname();
	int console = open("/dev/console", O_WRONLY | O_NOCTTY);
	int n = snprintf(line, sizeof(line), "aliothmetal-plugin[%s %d]: %s, %s\n", name != NULL ? name : "?", getpid(),
	    verdict, why);

	if (n < 0) {
		n = 0;
	} else if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
		line[n - 1] = '\n';
	}
	(void)write(console >= 0 ? console : 2, line, (size_t)n);
	if (console >= 0) {
		close(console);
	}
}

/* the driver, for a process that is allowed it: Nil and `why` when it cannot be had here */
static Class
plugin_driver(char *why, size_t why_size)
{
	io_service_t gpu = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("HakiosGPU"));
	Class device;

	/* without the GPU or the compiler library every pipeline would be refused: no device rather than that one */
	if (gpu == IO_OBJECT_NULL) {
		snprintf(why, why_size, "but there is no HakiosGPU service (no gpu=1, or the GPU did not start): no device");
		return Nil;
	}
	IOObjectRelease(gpu);
	if (access(METAL_COMPILER, R_OK) != 0) {
		snprintf(why, why_size, "but there is no %s (a root built without the Metal driver): no device", METAL_COMPILER);
		return Nil;
	}
	if (dlopen(METAL_DRIVER, RTLD_NOW) == NULL) {
		const char *error = dlerror();

		snprintf(why, why_size, "but %s will not load (%s): no device", METAL_DRIVER, error != NULL ? error : "?");
		return Nil;
	}
	if ((device = objc_getClass("AliothMetalDevice")) == Nil) {
		snprintf(why, why_size, "but %s has no AliothMetalDevice: no device", METAL_DRIVER);
		return Nil;
	}
	return device;
}

static void
plugin_decide(void)
{
	char args[1024] = "", value[1024] = "", file[4096] = "", bundle_id[256] = "", why[600] = "", more[600] = "";
	char said[1300];
	size_t args_size = sizeof(args) - 1;
	const char *name = getprogname();
	enum metal_allow_answer answer;
	int fd;

	if (name == NULL) {
		plugin_say("declined", "a process without a name");
		return;
	}
	/* never the window server (the kernel hides the names from it as well) */
	if (strcmp(name, "backboardd") == 0) {
		plugin_say("declined", "backboardd is never given the device through Metal's discovery: its compositor stays on "
		    "OpenGL ES, and ca_metal=1 registers the device there by its own road");
		return;
	}
	(void)sysctlbyname("kern.bootargs", args, &args_size, NULL, 0);
	/*
	 * (2026-12-24) on by default -- the kernel names this plug-in unless metal_plugin=0 -- for the programs of
	 * METAL_PROCS_DEFAULT and those named below only: the applications keep the device their own library registers
	 * (inject_ui.c), as before. metal_plugin=1: the applications' rules here as well, as since 2026-12-13.
	 */
	bool full = false;

	if (metal_allow_arg(args, "metal_plugin", value, sizeof(value))) {
		if (strcmp(value, "1") != 0) {
			plugin_say("declined", "metal_plugin is not 1 among the boot-args (metal_plugin=0: off)");
			return;
		}
		full = true;
	}
	/* a program named by the owner: metal_procs=NAME,NAME or /redwood/etc/metal-procs; Apple Maps by default */
	if (!metal_allow_arg(args, "metal_procs", value, sizeof(value))) {
		value[0] = '\0';
	}
	if ((fd = open(METAL_PROCS_FILE, O_RDONLY)) >= 0) {
		ssize_t got = read(fd, file, sizeof(file) - 1);

		file[got > 0 ? got : 0] = '\0';
		close(fd);
	}
	if (metal_listed(name, METAL_PROCS_DEFAULT, ',')) {
		snprintf(why, sizeof(why), "%s is one of the programs given the device by default (%s; metal_plugin=0: none)",
		    name, METAL_PROCS_DEFAULT);
	} else if (metal_listed(name, value, ',') || metal_listed(name, file, '\n')) {
		snprintf(why, sizeof(why), "%s is named in metal_procs= or %s", name, METAL_PROCS_FILE);
	} else if (!full) {
		plugin_say("declined", "neither a program given the device by default (" METAL_PROCS_DEFAULT ") nor one named "
		    "in metal_procs= or " METAL_PROCS_FILE "; an application has the device its own library registers "
		    "(metal_plugin=1: Metal's discovery hands it to the applications the rules allow as well)");
		return;
	} else {
		/* the applications' rules, inject_ui.c's */
		answer = metal_allow_application(args, bundle_id, sizeof(bundle_id), why, sizeof(why));
		if (answer == METAL_ALLOW_QUIET_NO) {
			snprintf(why, sizeof(why), "neither an application allowed Metal (metal_apps=, metal_flutter=1, "
			    "mrui_metal=1) nor a program named in metal_procs= or %s", METAL_PROCS_FILE);
		}
		if (answer != METAL_ALLOW_YES) {
			plugin_say("declined", why);
			return;
		}
		if (why[0] == '\0') {
			snprintf(why, sizeof(why), "%s is named in metal_apps= or %s", bundle_id, METAL_APPS_FILE);
		}
	}
	plugin.device = plugin_driver(more, sizeof(more));
	snprintf(said, sizeof(said), "%s; %s", why, plugin.device != Nil ? "Metal is handed the port's device "
	    "(libhakios.metal.dylib)" : more);
	plugin_say("allowed", said);
}

/*
 * (the driver's, alioth_metal.m) the next -initWithAcceleratorPort: on this thread answers nil where the compiler library
 * did not open; an older driver has no such call
 */
static void
plugin_strict_once(void)
{
	void (*strict)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "alioth_metal_plugin_strict_once");

	if (strict != NULL) {
		strict();
	}
}

@implementation AliothMetalPlugin

/* objc_alloc, which Metal calls, comes here through +alloc for a class that has its own */
+ (id)allocWithZone:(struct _NSZone *)zone
{
	dispatch_once(&plugin.once, ^{
		plugin_decide();
	});
	if (plugin.device == Nil) {
		return nil;     /* (no object made, so no half-built _MTLDevice to release) */
	}
	plugin_strict_once();
	return [plugin.device allocWithZone:zone];
}

+ (id)alloc
{
	return [self allocWithZone:NULL];
}

/* never reached (+allocWithZone: makes no object of this class); _MTLDevice's own would raise */
- (id)initWithAcceleratorPort:(io_service_t)port
{
	(void)port;
	return nil;
}

@end
