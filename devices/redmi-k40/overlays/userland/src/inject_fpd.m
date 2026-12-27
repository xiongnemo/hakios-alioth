/*
 * libhakios.fpd.dylib: inside fileproviderd (etc/inject.conf) -- "On My iPhone" in the Files app (2026-12-03, runs
 * 114131 / 121700, the owner away: "fix it alone, fast").
 *
 * After lsd_hrn and mad_fast had freed what fileproviderd waited for, Files still showed no "On My iPhone". Files' own
 * log (boot-arg applog=1 applog_name=Files, kept by logsave): the source "On My iPhone" is there, but "Could not set
 * domain cache for domain Local Storage because storageURLs is empty", "Failed to fetch FPItem for file://". In
 * fileproviderd (lldb): the LocalStorage provider (FPDLocalStorageExtension) is loaded with NO domains; making its
 * default domain by hand (-[FPDProvider _recreateDefaultDomainIfNeeded]) gave one -- and then fileproviderd's assertion
 * "-[FPDDomain defaultBackend]: not configured" when Files asked for its root. Where domains come from: -[FPDExtension
 * initWithExtension:...] -> -[FPDVolumeManager enumerateLibrariesForPersona:withBlock:] -> importDomainsFromLibrary:
 * (which makes the default domain). And the volume manager has NO library: -[FPDVolumeManager loadHomeVolume] ->
 * statfs of the home directory -> -[FPDVolume initWithVolumeInfo:knownRole:volumeManager:] -> -[FPDVolume
 * isEligibleForFPFS:], which takes APFS volumes only ("Non-eligible device ...: non-apfs"; then "Volume ... not
 * eligible to store FP library, skipping"). This port's kept data volume is HFS+ (it cannot write APFS).
 *
 * Here that one question is answered yes also for the volume mounted at /private/var when it is HFS+, local and
 * writable -- the kept data volume; any other volume (a USB disk, a disk image) gets Apple's answer.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <os/log.h>

#include <fcntl.h>
#include <mach-o/dyld.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	char line[512];
	int k = snprintf(line, sizeof(line), "hakios: %s[%d]: ", getprogname(), getpid());
	va_list arguments;

	va_start(arguments, format);
	k += vsnprintf(line + k, sizeof(line) - (size_t)k, format, arguments);
	va_end(arguments);
	if (k > (int)sizeof(line) - 1) {
		k = (int)sizeof(line) - 1;
	}
	int console = open("/dev/console", O_WRONLY);

	if (console >= 0) {
		(void)write(console, line, (size_t)k);
		close(console);
	}
	os_log(OS_LOG_DEFAULT, "%{public}s", line);
	int f = open("/private/var/tmp/hakios-fpd.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

	if (f >= 0) {
		(void)write(f, line, (size_t)k);
		close(f);
	}
}

static BOOL (*apple_eligible)(id, SEL, const struct statfs *);

static BOOL
eligible(id volume, SEL selector, const struct statfs *fs)
{
	static unsigned said;
	BOOL apple = apple_eligible(volume, selector, fs);

	if (apple || fs == NULL) {
		return apple;
	}
	if (strcmp(fs->f_fstypename, "hfs") == 0 && strcmp(fs->f_mntonname, "/private/var") == 0 &&
	    (fs->f_flags & MNT_LOCAL) != 0 && (fs->f_flags & MNT_RDONLY) == 0) {
		if (said++ < 3) {
			say("fpd_hfs: %s (hfs, the kept data volume) taken for the file provider library (Apple's: APFS only)\n",
			    fs->f_mntonname);
		}
		return YES;
	}
	return NO;
}

/* true once done (or found not as expected: left alone for good) */
static bool
install(void)
{
	static bool done;

	if (done) {
		return true;
	}
	Class volume = objc_getClass("FPDVolume");

	if (volume == Nil) {
		return false;                   /* (FileProviderDaemon not loaded yet: image_added tries again) */
	}
	done = true;
	/* (an instance method: -[FPDVolume initWithVolumeInfo:knownRole:volumeManager:] asks itself) */
	Method m = class_getInstanceMethod(volume, sel_registerName("isEligibleForFPFS:"));
	static const char expect[] = "B24@0:8r^{statfs=IiQQQQQ{fsid=[2i]}IIII[16c][1024c][1024c]I[7I]}16";

	if (m == NULL) {
		say("fpd_hfs: -[FPDVolume isEligibleForFPFS:] not there: left alone\n");
		return true;
	}
	if (strcmp(method_getTypeEncoding(m), expect) != 0) {
		say("fpd_hfs: -[FPDVolume isEligibleForFPFS:] is %s, not %s: left alone\n", method_getTypeEncoding(m), expect);
		return true;
	}
	apple_eligible = (BOOL (*)(id, SEL, const struct statfs *))method_setImplementation(m, (IMP)eligible);
	say("fpd_hfs: the kept HFS+ data volume can hold the file provider library\n");
	return true;
}

static void
image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh, (void)slide;
	(void)install();
}

__attribute__((constructor))
static void
fpd_init(void)
{
	if (strcmp(getprogname(), "fileproviderd") != 0) {
		return;
	}
	if (!install()) {
		_dyld_register_func_for_add_image(image_added);
	}
}
