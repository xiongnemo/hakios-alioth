/*
 * metal_allow.h: who is given the port's Metal device -- one copy of the rules, for the two ways the device reaches a
 * process (2026-12-13):
 *   - registered by the application's own library (src/inject_ui.c, metal_for_allowed(): every application and app
 *     extension is started with libhakios.ui), as since 2026-11-09;
 *   - found by Metal's own discovery with the boot-arg metal_plugin=1: the plug-in AliothMetal.bundle
 *     (src/alioth_metal_plugin.m), which Metal loads in every process that asks it for a device.
 * Static functions only: each library has its own copy of the code and gives the same answer for the same process.
 * The rules were inject_ui.c's own until then; the code is theirs, moved, and says what it said.
 */
#ifndef METAL_ALLOW_H
#define METAL_ALLOW_H

#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define METAL_DRIVER "/redwood/lib/libhakios.metal.dylib"
#ifndef METAL_APPS_FILE
#define METAL_APPS_FILE "/redwood/etc/metal-apps"
#endif

/*
 * An application the owner installed: one in a bundle (.app/), and not of the image's own -- /Applications, /System,
 * /usr. (inject_ui.c's third_party(), which also decides whose notification requests are answered there.)
 */
static inline bool
metal_allow_third_party(void)
{
	static int known = -1;

	if (known < 0) {
		char path[1024];
		uint32_t size = sizeof(path);

		known = _NSGetExecutablePath(path, &size) == 0 && strstr(path, ".app/") != NULL &&
		    strncmp(path, "/Applications/", 14) != 0 && strncmp(path, "/System/", 8) != 0 && strncmp(path, "/usr/", 5) != 0;
	}
	return known == 1;
}

/* whether `want` is one of the entries of `list`, separated by `separator` (blanks around an entry ignored) */
static inline bool
metal_listed(const char *want, const char *list, char separator)
{
	size_t n = strlen(want);

	for (const char *p = list; p != NULL && *p != '\0';) {
		const char *end = strchr(p, separator);
		size_t len = end != NULL ? (size_t)(end - p) : strlen(p);

		while (len != 0 && (*p == ' ' || *p == '\t')) {
			p++;
			len--;
		}
		while (len != 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r' || p[len - 1] == '\n')) {
			len--;
		}
		if (len == n && strncmp(p, want, n) == 0) {
			return true;
		}
		if (end == NULL) {
			break;
		}
		p = end + 1;
	}
	return false;
}

/*
 * The value of the boot-arg `name` (NAME=VALUE, a word of its own among `args`) into `value`; false when it is not
 * given. (For the plug-in's metal_plugin= and metal_procs=; the older switches above are looked for as before.)
 */
static inline bool
metal_allow_arg(const char *args, const char *name, char *value, size_t size)
{
	size_t n = strlen(name);

	if (size == 0) {
		return false;
	}
	for (const char *p = args; (p = strstr(p, name)) != NULL; p += n) {
		if ((p == args || p[-1] == ' ') && p[n] == '=') {
			size_t k = 0;

			for (p += n + 1; *p != '\0' && *p != ' ' && k < size - 1; p++) {
				value[k++] = *p;
			}
			value[k] = '\0';
			return true;
		}
	}
	return false;
}

enum metal_allow_answer {
	METAL_ALLOW_QUIET_NO,   /* not allowed, and nothing to say: not an application of the owner's (nor MediaRemoteUI with
				 * mrui_metal=1), an app extension or widget, or no list at all */
	METAL_ALLOW_NO,         /* not allowed; `why` says why */
	METAL_ALLOW_YES,        /* allowed; `why` says why -- empty for an application named in a list, as before */
};

/*
 * Metal for the applications the owner allows (the Metal plan's step 3, hk's allow-list): the boot-arg
 * metal_apps=ID,ID,... or /redwood/etc/metal-apps, one bundle ID a line -- "*" by default, every application of the
 * owner's -- or, with the boot-arg metal_flutter=1, by embedding Flutter.framework (Flutter has no other way to draw).
 * Never a program of the system's (an application of /Applications or /System is not metal_allow_third_party()) and
 * never an app extension or widget (refused by its path). `args`: the boot-args; `bundle_id` gets the application's
 * bundle ID (empty when it was not looked up), `why` the sentence inject_ui.c says after "metal: ".
 * CoreFoundation is taken by dlopen and dlsym, only when a list exists: libhakios.ui links none of it.
 */
static inline enum metal_allow_answer
metal_allow_application(const char *args, char *bundle_id, size_t bundle_id_size, char *why, size_t why_size)
{
	char path[1024], apps[1024] = "", file[4096] = "";
	uint32_t path_size = sizeof(path);
	const char *a;
	int fd;

	/*
	 * (2026-12-01) mrui_metal=1: MediaRemoteUI as well, the one program of the system's ever given the device. Since
	 * iOS 16.1 the lock screen's Now Playing is its scene, and for a song with a cover image it makes the cover's
	 * backdrop, CoverSheetBackgroundView: MediaCoreUI's Backdrop.CompositeRenderer in an MTKView on
	 * MetalContext.shared, which it force-unwraps -- nil without a device, so MediaRemoteUI trapped (brk #1 at
	 * 0x100006c8c of 20F66's binary, -[_TtC13MediaRemoteUI24CoverSheetBackgroundView initWithFrame:]) every time
	 * it was started, and the platter stayed an empty panel (runs 114714, 123043, 125236). Off by default.
	 */
	bool mrui = getprogname() != NULL && strcmp(getprogname(), "MediaRemoteUI") == 0;

	why[0] = '\0';
	bundle_id[0] = '\0';
	mrui = mrui && strstr(args, "mrui_metal=1") != NULL;
	if ((!metal_allow_third_party() && !mrui) || _NSGetExecutablePath(path, &path_size) != 0 ||
	    strstr(path, ".appex/") != NULL) {
		return METAL_ALLOW_QUIET_NO;
	}
	if ((a = strstr(args, "metal_apps=")) != NULL) {
		size_t k = 0;

		for (a += 11; *a != '\0' && *a != ' ' && k < sizeof(apps) - 1; a++) {
			apps[k++] = *a;
		}
		apps[k] = '\0';
	} else {
		strcpy(apps, "*");      /* (12-02: the daily line's metal_apps=*, now the default; metal_apps= (empty): none) */
	}
	if ((fd = open(METAL_APPS_FILE, O_RDONLY)) >= 0) {
		ssize_t got = read(fd, file, sizeof(file) - 1);

		file[got > 0 ? got : 0] = '\0';
		close(fd);
	}
	/*
	 * (the K40's) metal_flutter=1: an application that embeds Flutter.framework is allowed without being named. Flutter
	 * on an iPhone draws through Metal and nothing else -- given no device, its engine stops the application at launch
	 * (Flutter Check: SIGABRT 0.1 s in, 2026-11-10).
	 */
	bool flutter = false;

	if (strstr(args, "metal_flutter=1") != NULL) {
		char framework[sizeof(path) + 48];
		const char *slash = strrchr(path, '/');

		if (slash != NULL) {
			snprintf(framework, sizeof(framework), "%.*s/Frameworks/Flutter.framework/Flutter", (int)(slash - path),
			    path);
			flutter = access(framework, F_OK) == 0;
		}
	}
	if (apps[0] == '\0' && file[0] == '\0' && !flutter && !mrui) {
		return METAL_ALLOW_QUIET_NO;    /* (no list: nothing allowed, nothing loaded, nothing said) */
	}

	/* the bundle ID, through CoreFoundation taken by name (libhakios.ui links none of it) */
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_NOW);
	void *(*main_bundle)(void) = cf ? (void *(*)(void))dlsym(cf, "CFBundleGetMainBundle") : NULL;
	const void *(*identifier)(void *) = cf ? (const void *(*)(void *))dlsym(cf, "CFBundleGetIdentifier") : NULL;
	bool (*c_string)(const void *, char *, long, uint32_t) =
	    cf ? (bool (*)(const void *, char *, long, uint32_t))dlsym(cf, "CFStringGetCString") : NULL;
	void *bundle = main_bundle ? main_bundle() : NULL;
	const void *bid = bundle && identifier ? identifier(bundle) : NULL;

	if (bid == NULL || c_string == NULL ||
	    !c_string(bid, bundle_id, (long)bundle_id_size, 0x08000100 /* kCFStringEncodingUTF8 */)) {
		bundle_id[0] = '\0';
		snprintf(why, why_size, "no bundle ID to look up in the allow-list; not allowed");
		return METAL_ALLOW_NO;
	}
	/*
	 * (the K40's) "*" in the list: every application of the owner's, the owner's choice for the release (2026-11-11).
	 * Still never a program of the system's nor an app extension (metal_allow_third_party() and the .appex test above):
	 * only what IPAs installed. An application that would draw better through OpenGL ES can be left out of it by naming
	 * it in /redwood/etc/metal-apps as "-ID".
	 */
	bool everyone = metal_listed("*", apps, ',') || metal_listed("*", file, '\n');
	char refused[260];

	snprintf(refused, sizeof(refused), "-%s", bundle_id);
	if (mrui) {
		snprintf(why, why_size, "%s (mrui_metal=1): allowed, for the lock screen's cover backdrop", bundle_id);
		return METAL_ALLOW_YES;
	}
	if (everyone && (metal_listed(refused, apps, ',') || metal_listed(refused, file, '\n'))) {
		snprintf(why, why_size, "%s is left out of metal_apps=* (\"-%s\"); not allowed", bundle_id, bundle_id);
		return METAL_ALLOW_NO;
	}
	if (everyone) {
		snprintf(why, why_size, "%s, an application of the owner's (metal_apps=*): allowed", bundle_id);
		return METAL_ALLOW_YES;
	}
	if (!metal_listed(bundle_id, apps, ',') && !metal_listed(bundle_id, file, '\n')) {
		if (!flutter) {
			snprintf(why, why_size, "%s is not on the allow-list (metal_apps=, %s); not allowed", bundle_id,
			    METAL_APPS_FILE);
			return METAL_ALLOW_NO;
		}
		snprintf(why, why_size, "%s embeds Flutter.framework, which draws through Metal only (metal_flutter=1): allowed",
		    bundle_id);
		return METAL_ALLOW_YES;
	}
	return METAL_ALLOW_YES;         /* (named in metal_apps= or /redwood/etc/metal-apps: nothing said, as before) */
}

#endif /* METAL_ALLOW_H */
