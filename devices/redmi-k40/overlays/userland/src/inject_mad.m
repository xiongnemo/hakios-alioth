/*
 * libhakios.mad.dylib: inside apsd (etc/inject.conf), the push daemon -- what kept "On My iPhone" out of the Files app
 * (2026-12-03, run 033902; the owner away, his word for the check run).
 *
 * Found with the debugger after lsd_hrn (libhakios.lsd.dylib) had freed lsd: Files' Locations had no "On My iPhone",
 * no LocalStorage provider ran. fileproviderd: -[FPDExtensionManager loadProvidersAndMonitor] -> afterFirstDiscovery
 * -> -[FPDPushConnection start] -> -[APSConnection setDelegate:] waiting on its queue, which waits in a synchronous
 * XPC to apsd (_connectIfNecessaryOnIvarQueue). apsd's main thread, at its start: MobileActivation's
 * copyLegacyDeviceIdentity -> -[MadGate copyLegacyDeviceIdentity:] -> mobileactivationd, which crashes every ten
 * seconds on this port and never answers. So apsd never came up, nor anything that waits for it -- the file
 * providers' loading among them.
 *
 * Here MadGate's legacy identity is NULL with an error at once, as for a device that has none (nothing is made up:
 * the port fakes no activation -- alioth-no-activation-bypass), and its activation record the same; apsd goes on
 * without an identity (it cannot reach Apple's push service here anyway) and answers its local clients.
 * mad_fast=0: as before.
 *
 * (2026-12-06) Also inside eapolclient (iOS's 802.1X client), with mad_eap=1 (off by default): MobileInBoxUpdate's
 * activation question answered at once with "no answer" -- see get_activation_state() below.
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
#include <sys/sysctl.h>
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
	int f = open("/private/var/tmp/hakios-mad.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

	if (f >= 0) {
		(void)write(f, line, (size_t)k);
		close(f);
	}
}

static bool
boot_arg_on(const char *name, bool otherwise)
{
	char args[1100] = "";
	size_t n = sizeof(args) - 1, len = strlen(name);

	if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) != 0) {
		return otherwise;
	}
	for (char *p = strstr(args, name); p != NULL; p = strstr(p + 1, name)) {
		if ((p == args || p[-1] == ' ') && p[len] == '=') {
			return p[len + 1] != '0';
		}
	}
	return otherwise;
}

static NSError *
no_answer(void)
{
	return [NSError errorWithDomain:@"com.hakios.MobileActivation" code:1
	    userInfo:@{ NSLocalizedDescriptionKey: @"mobileactivationd does not answer on this port" }];
}

static void *
copy_legacy_identity(id gate, SEL selector, NSError **error)
{
	static unsigned said;

	(void)gate, (void)selector;
	if (said++ < 2) {
		say("mad_fast: -[MadGate copyLegacyDeviceIdentity:]: none, at once (mobileactivationd never answers here)\n");
	}
	if (error != NULL) {
		*error = no_answer();
	}
	return NULL;
}

static id
copy_activation_record(id gate, SEL selector, NSError **error)
{
	static unsigned said;

	(void)gate, (void)selector;
	if (said++ < 2) {
		say("mad_fast: -[MadGate copyActivationRecord:]: none, at once\n");
	}
	if (error != NULL) {
		*error = no_answer();
	}
	return nil;
}

/*
 * (2026-12-06) Inside eapolclient: iOS's 802.1X client weak-links MobileInBoxUpdate, whose -[MIBUClient _isActivated:]
 * asks MAEGetActivationStateWithError -> getActivationStateThroughMAD -> -[MadGate getActivationState:]. With
 * /private/var carried over from an earlier boot, mobileactivationd ends at its start every ten seconds ("Failed to
 * create data ark.", work TODO A7) and that call never returns: eapolclient sent not one 802.1X frame and every
 * WPA2-Enterprise join timed out (-3905; an 802.1X test run of 12-06). On a fresh /private/var the daemon answers
 * "Unactivated" at once and the join goes on (11-20). Here: no state, with an error, at once -- the same "not
 * activated" branch (_isActivated: compares the state with a constant); nothing is claimed. mad_eap=1, off by default.
 */
static id
get_activation_state(id gate, SEL selector, NSError **error)
{
	static unsigned said;

	(void)gate, (void)selector;
	if (said++ < 2) {
		say("mad_eap: -[MadGate getActivationState:]: none, at once (mobileactivationd does not answer here)\n");
	}
	if (error != NULL) {
		*error = no_answer();
	}
	return nil;
}

static bool
replace(Class c, const char *name, IMP imp, const char *expect)
{
	Method m = class_getInstanceMethod(c, sel_registerName(name));

	if (m == NULL) {
		say("mad_fast: -[MadGate %s] not there: left alone\n", name);
		return false;
	}
	if (strcmp(method_getTypeEncoding(m), expect) != 0) {
		say("mad_fast: -[MadGate %s] is %s, not %s: left alone\n", name, method_getTypeEncoding(m), expect);
		return false;
	}
	method_setImplementation(m, imp);
	return true;
}

/* true once done (or found not as expected: left alone for good) */
static bool
install(void)
{
	static bool done;

	if (done) {
		return true;
	}
	Class gate = objc_getClass("MadGate");

	if (gate == Nil) {
		return false;                   /* (MobileActivation not loaded yet: image_added tries again) */
	}
	done = true;
	if (strcmp(getprogname(), "eapolclient") == 0) {
		bool s = replace(gate, "getActivationState:", (IMP)get_activation_state, "@24@0:8^@16");

		say("mad_eap: the 802.1X client's activation question%s no longer waits for mobileactivationd (mad_eap=0: as "
		    "before)\n", s ? "" : " (not)");
		return true;
	}
	bool a = replace(gate, "copyLegacyDeviceIdentity:", (IMP)copy_legacy_identity, "^{__SecIdentity=}24@0:8^@16");
	bool b = replace(gate, "copyActivationRecord:", (IMP)copy_activation_record, "@24@0:8^@16");

	say("mad_fast: MobileActivation's identity%s%s no longer waits for mobileactivationd (mad_fast=0: as before)\n",
	    a ? "" : " (not)", b ? " and record" : "");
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
mad_init(void)
{
	const char *name = getprogname();

	if (!(strcmp(name, "apsd") == 0 && boot_arg_on("mad_fast", true)) &&
	    !(strcmp(name, "eapolclient") == 0 && boot_arg_on("mad_eap", false))) {
		return;
	}
	if (!install()) {
		_dyld_register_func_for_add_image(image_added);
	}
}
