/*
 * libhakios.prefs.dylib: allow Settings to show the stock CELLULAR row
 * (PSCapabilityManager "cellular-data" override) and guard PSUICellularController
 * against an empty specifier list while telephony/SIM finishes initializing.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static IMP original_viewDidLoad;
static IMP original_viewWillAppear;
static IMP original_viewDidAppear;
static IMP original_reloadSpecifiers;
static IMP original_cell_page_specifiers;
static int console_fd = -1;
static int cell_page_hooked;

static void
say(const char *format, ...)
{
	char buffer[512];
	va_list arguments;
	int length;

	va_start(arguments, format);
	length = vsnprintf(buffer, sizeof(buffer), format, arguments);
	va_end(arguments);
	if (length <= 0) {
		return;
	}
	if ((size_t)length > sizeof(buffer) - 1) {
		length = (int)(sizeof(buffer) - 1);
	}
	if (console_fd < 0) {
		console_fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	if (console_fd >= 0) {
		(void)write(console_fd, buffer, (size_t)length);
	}
	(void)write(2, buffer, (size_t)length);
}

static const char *
class_name_of(id object)
{
	const char *name;

	if (object == NULL) {
		return "?";
	}
	name = object_getClassName(object);
	return name != NULL ? name : "?";
}

static void
ensure_capability_override(void)
{
	static int said;
	Class manager = objc_getClass("PSCapabilityManager");
	Class dict_class = objc_getClass("NSMutableDictionary");
	id shared, overrides;

	if (manager == NULL || dict_class == NULL) {
		return;
	}
	shared = ((id (*)(id, SEL))objc_msgSend)(manager, sel_registerName("sharedManager"));
	if (shared == NULL || !((BOOL (*)(id, SEL, SEL))objc_msgSend)(shared,
	    sel_registerName("respondsToSelector:"), sel_registerName("setOverrides:"))) {
		return;
	}
	overrides = ((id (*)(id, SEL))objc_msgSend)(shared, sel_registerName("overrides"));
	if (overrides == NULL) {
		overrides = ((id (*)(id, SEL))objc_msgSend)(dict_class, sel_registerName("dictionary"));
		if (overrides != NULL) {
			((void (*)(id, SEL, id))objc_msgSend)(shared, sel_registerName("setOverrides:"), overrides);
		}
	}
	if (overrides == NULL) {
		return;
	}
	((void (*)(id, SEL, id, id))objc_msgSend)(overrides,
	    sel_registerName("setObject:forKeyedSubscript:"), (id)kCFBooleanTrue, (id)CFSTR("cellular-data"));
	if (!said) {
		said = 1;
		say("hakios-prefs: cellular-data answered true: stock CELLULAR row enabled\n");
	}
}

static id
cell_page_specifiers(id self, SEL _cmd)
{
	static int logged;
	id list = original_cell_page_specifiers != NULL ?
	    ((id (*)(id, SEL))original_cell_page_specifiers)(self, _cmd) : NULL;
	unsigned long count = list != NULL ?
	    ((unsigned long (*)(id, SEL))objc_msgSend)(list, sel_registerName("count")) : 0;

	if (count > 0) {
		if (logged < 4) {
			logged++;
			say("hakios-prefs: PSUICellularController -specifiers returned %lu native items\n", count);
		}
		return list;
	}
	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self,
	    sel_registerName("respondsToSelector:"), sel_registerName("_deadTelephonySpecifiers"))) {
		id dead = ((id (*)(id, SEL))objc_msgSend)(self,
		    sel_registerName("_deadTelephonySpecifiers"));
		unsigned long dead_count = dead != NULL ?
		    ((unsigned long (*)(id, SEL))objc_msgSend)(dead, sel_registerName("count")) : 0;

		if (dead_count > 0) {
			if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self,
			    sel_registerName("respondsToSelector:"), sel_registerName("setSpecifiers:"))) {
				((void (*)(id, SEL, id))objc_msgSend)(self,
				    sel_registerName("setSpecifiers:"), dead);
			} else {
				Ivar ivar = class_getInstanceVariable(object_getClass(self), "_specifiers");
				if (ivar != NULL) {
					object_setIvar(self, ivar, dead);
				}
			}
			return dead;
		}
	}
	return list;
}

static void
hook_cell_page(id self)
{
	Method method;
	Class cls;

	if (cell_page_hooked || strcmp(class_name_of(self), "PSUICellularController") != 0) {
		return;
	}
	cell_page_hooked = 1;
	cls = object_getClass(self);
	method = cls != NULL ? class_getInstanceMethod(cls, sel_registerName("specifiers")) : NULL;
	if (method == NULL) {
		return;
	}
	original_cell_page_specifiers = method_getImplementation(method);
	method_setImplementation(method, (IMP)cell_page_specifiers);
	say("hakios-prefs: hooked PSUICellularController -specifiers\n");
}

/*
 * (2026-12-05) Settings > Accessibility > Touch shows its Tap to Wake row only if AXHasCapability("TapToWake"), i.e.
 * -[AXCapabilityManager isCapabilityAvailable:], says yes; the capability comes from Apple's multitouch controller,
 * which this port has not, so the row was missing. The port follows the switch (libhakios.dylib, inject.c: backboardd's
 * TouchDetectionMode; the kernel's touch_wake=3), and it starts off (inject_sb.c): "TapToWake" is answered yes here.
 * AccessibilityUtilities comes with the Accessibility pane: hooked lazily, as the capability override above.
 */
static IMP original_isCapabilityAvailable;

static BOOL
ax_isCapabilityAvailable(id self, SEL _cmd, id capability)
{
	if (capability != nil && CFGetTypeID((CFTypeRef)capability) == CFStringGetTypeID() &&
	    CFEqual((CFStringRef)capability, CFSTR("TapToWake"))) {
		return YES;
	}
	return original_isCapabilityAvailable != NULL ?
	    ((BOOL (*)(id, SEL, id))original_isCapabilityAvailable)(self, _cmd, capability) : NO;
}

static void
ensure_tap_to_wake_capability(void)
{
	Class cls;
	Method method;

	if (original_isCapabilityAvailable != NULL || (cls = objc_getClass("AXCapabilityManager")) == NULL) {
		return;
	}
	method = class_getInstanceMethod(cls, sel_registerName("isCapabilityAvailable:"));
	if (method != NULL) {
		original_isCapabilityAvailable = method_setImplementation(method, (IMP)ax_isCapabilityAvailable);
		say("hakios-prefs: AXCapabilityManager says TapToWake is available (Settings > Accessibility > Touch > Tap to "
		    "Wake shown)\n");
	}
}

/*
 * (2026-12-10, issue #6) From edi194's dual-SIM commit (2ca571e5). Everything below that it added is off unless the
 * boot-args have mdm_cc=1 and dualsim=N: 1 the Settings > Messages page (controllerForSpecifier, below); 2 that and
 * the contributor's probes (panes, specifiers, the Messages bundle and controller, the IM daemon link, the SIM
 * status, every 250 ms for up to 5 minutes). Without them Settings is as it was before.
 */
static long
boot_arg(const char *args, const char *name, long otherwise)
{
	size_t n = strlen(name);

	for (const char *p = args; (p = strstr(p, name)) != NULL; p += n) {
		if ((p == args || p[-1] == ' ') && p[n] == '=') {
			return strtol(p + n + 1, NULL, 0);
		}
	}
	return otherwise;
}

static int
dualsim_level(void)
{
	static int level = -1;

	if (level < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		long seen = 0;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && boot_arg(args, "mdm_cc", 0) >= 1) {
			seen = boot_arg(args, "dualsim", 0);
		}
		level = seen > 0 ? (int)seen : 0;
	}
	return level;
}

/*
 * (2026-12-09) Settings > Messages opened as an empty page while the bundle itself loads (SMSPreferences
 * answers settingsClassName = CKSettingsMessagesController). Say which half is missing: whether the class
 * can be found at all, and how many specifiers a pane whose class says "Message" builds.
 */
static void
probe_messages_bundle(void)
{
	static int probed;
	Class cls;
	void *handle;

	if (probed) {
		return;
	}
	probed = 1;
	cls = objc_getClass("CKSettingsMessagesController");
	handle = dlopen("/System/Library/PrivateFrameworks/CommunicationsSetupUI.framework/CommunicationsSetupUI",
	    RTLD_LAZY | RTLD_NOLOAD);
	if (cls == NULL && handle != NULL) {
		cls = objc_getClass("CKSettingsMessagesController");
	}
	say("hakios-prefs: Messages probe: class %s, CommunicationsSetupUI %s, chatkit class %s\n",
	    cls != NULL ? "found" : "MISSING", handle != NULL ? "loaded" : "not loaded",
	    objc_getClass("CKSettingsMessagesController") != NULL ? "yes" : "no");
	dlclose(handle);
}

static void
log_pane_appeared(id self)
{
	static const char *seen[48];
	static int seen_count;
	const char *name = class_name_of(self);
	id list = NULL;
	unsigned long count = 0;
	int i;

	for (i = 0; i < seen_count; i++) {
		if (strcmp(seen[i], name) == 0) {
			return;
		}
	}
	if (seen_count < 48) {
		seen[seen_count++] = name;
	}
	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"),
	    sel_registerName("specifiers"))) {
		list = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("specifiers"));
		count = list != NULL ?
		    ((unsigned long (*)(id, SEL))objc_msgSend)(list, sel_registerName("count")) : 0;
	}
	say("hakios-prefs: pane %s: %lu specifiers\n", name, count);
}

static void
prefs_viewDidLoad(id self, SEL _cmd)
{
	ensure_capability_override();
	ensure_tap_to_wake_capability();
	if (dualsim_level() >= 2) {
		probe_messages_bundle();
	}
	hook_cell_page(self);
	if (original_viewDidLoad != NULL) {
		((void (*)(id, SEL))original_viewDidLoad)(self, _cmd);
	}
}

static void
prefs_viewWillAppear(id self, SEL _cmd, BOOL animated)
{
	ensure_capability_override();
	ensure_tap_to_wake_capability();
	hook_cell_page(self);
	if (original_viewWillAppear != NULL) {
		((void (*)(id, SEL, BOOL))original_viewWillAppear)(self, _cmd, animated);
	}
}

static void
prefs_viewDidAppear(id self, SEL _cmd, BOOL animated)
{
	ensure_capability_override();
	ensure_tap_to_wake_capability();
	if (dualsim_level() >= 2) {
		probe_messages_bundle();
		log_pane_appeared(self);
	}
	if (original_viewDidAppear != NULL) {
		((void (*)(id, SEL, BOOL))original_viewDidAppear)(self, _cmd, animated);
	}
}

static void
prefs_reloadSpecifiers(id self, SEL _cmd)
{
	ensure_capability_override();
	ensure_tap_to_wake_capability();
	if (original_reloadSpecifiers != NULL) {
		((void (*)(id, SEL))original_reloadSpecifiers)(self, _cmd);
	}
}



/* (2026-12-09) Settings > Messages is an empty page: the row exists and SMSPreferences.bundle loads, but no
 * page of its appears. Name, for every pane that does appear, its class and its specifier count, and watch the
 * Messages controller itself (init, loadView, viewDidLoad, specifiers) plus the IM daemon link it waits on, so
 * the log says whether the controller is never made, made empty, or made and then not shown. */
#include <dispatch/dispatch.h>
#include <stdlib.h>

static int pm_polls, pm_bundle_done, pm_controller_done, pm_daemon_done;
static IMP pm_settings_class_name, pm_bundle_specifiers;
static IMP pm_init, pm_load_view, pm_view_did_load, pm_view_will_appear, pm_view_did_appear, pm_specifiers;
static IMP pm_daemon_block;

static const char *
pm_text(id object)
{
	const char *text;

	if (object == NULL) {
		return "(nil)";
	}
	if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(object, sel_registerName("respondsToSelector:"),
	    sel_registerName("UTF8String"))) {
		return class_name_of(object);
	}
	text = ((const char *(*)(id, SEL))objc_msgSend)(object, sel_registerName("UTF8String"));
	return text != NULL ? text : "(null)";
}

static unsigned long
pm_count(id list)
{
	if (list == NULL) {
		return 0;
	}
	return ((unsigned long (*)(id, SEL))objc_msgSend)(list, sel_registerName("count"));
}

static BOOL
pm_owns(Class cls, const char *name)
{
	unsigned int count = 0, i;
	Method *list;
	BOOL found = NO;

	if (cls == NULL) {
		return NO;
	}
	list = class_copyMethodList(cls, &count);
	for (i = 0; list != NULL && i < count; i++) {
		if (strcmp(sel_getName(method_getName(list[i])), name) == 0) {
			found = YES;
			break;
		}
	}
	free(list);
	return found;
}

static void
pm_hook(Class cls, const char *name, IMP replacement, IMP *original)
{
	Class owner = cls;
	Method method;

	if (cls == NULL) {
		return;
	}
	if (!pm_owns(cls, name)) {
		owner = object_getClass(cls);
		if (!pm_owns(owner, name)) {
			say("hakios-prefs: %s does not define %s\n", class_getName(cls), name);
			return;
		}
	}
	method = class_getInstanceMethod(owner, sel_registerName(name));
	if (method == NULL) {
		return;
	}
	/* (12-10) one hook per slot: hooked twice, the slot would hold our own function (a call loop) or the wrong
	 * class's original -- pm_preload's pm_hook_any and prefs_init both hook bundleTappedWithSpecifier: */
	if (method_getImplementation(method) == replacement || (original != NULL && *original != NULL)) {
		say("hakios-prefs: %s%s already hooked: left alone\n", class_getName(cls), name);
		return;
	}
	if (original != NULL) {
		*original = method_getImplementation(method);
	}
	method_setImplementation(method, replacement);
	say("hakios-prefs: hooked %s%s%s\n", class_getName(cls), owner == cls ? "-" : "+", name);
}

static id
pm_settings_class_name_fn(id self, SEL _cmd)
{
	id answer = pm_settings_class_name != NULL ?
	    ((id (*)(id, SEL))pm_settings_class_name)(self, _cmd) : nil;

	say("hakios-prefs: bundle settingsClassName -> %s\n", pm_text(answer));
	return answer;
}

static id
pm_bundle_specifiers_fn(id self, SEL _cmd, id parent)
{
	id list = pm_bundle_specifiers != NULL ?
	    ((id (*)(id, SEL, id))pm_bundle_specifiers)(self, _cmd, parent) : nil;

	say("hakios-prefs: bundle specifiersWithSpecifier -> %lu\n", pm_count(list));
	return list;
}

static id
pm_init_fn(id self, SEL _cmd, id nib, id bundle)
{
	id answer = pm_init != NULL ? ((id (*)(id, SEL, id, id))pm_init)(self, _cmd, nib, bundle) : nil;

	say("hakios-prefs: Messages controller init -> %s (class %s)\n",
	    answer != nil ? "ok" : "nil", class_name_of(self));
	return answer;
}

static void
pm_load_view_fn(id self, SEL _cmd)
{
	say("hakios-prefs: Messages controller loadView\n");
	if (pm_load_view != NULL) {
		((void (*)(id, SEL))pm_load_view)(self, _cmd);
	}
}

static void
pm_view_did_load_fn(id self, SEL _cmd)
{
	say("hakios-prefs: Messages controller viewDidLoad\n");
	if (pm_view_did_load != NULL) {
		((void (*)(id, SEL))pm_view_did_load)(self, _cmd);
	}
}

static void
pm_view_will_appear_fn(id self, SEL _cmd, BOOL animated)
{
	say("hakios-prefs: Messages controller viewWillAppear\n");
	if (pm_view_will_appear != NULL && pm_view_will_appear != (IMP)pm_view_will_appear_fn) {
		((void (*)(id, SEL, BOOL))pm_view_will_appear)(self, _cmd, animated);
	}
}

static void
pm_view_did_appear_fn(id self, SEL _cmd, BOOL animated)
{
	id list;

	if (pm_view_did_appear != NULL && pm_view_did_appear != (IMP)pm_view_did_appear_fn) {
		((void (*)(id, SEL, BOOL))pm_view_did_appear)(self, _cmd, animated);
	}
	list = pm_specifiers != NULL ? ((id (*)(id, SEL))pm_specifiers)(self, sel_registerName("specifiers")) : nil;
	if (list == NULL && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"),
	    sel_registerName("specifiers"))) {
		list = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("specifiers"));
	}
	say("hakios-prefs: Messages controller appeared: %lu specifiers\n", pm_count(list));
}

static void
pm_dump_specifiers(id list)
{
	unsigned long i, count = pm_count(list);

	for (i = 0; i < count && i < 32; i++) {
		id specifier = ((id (*)(id, SEL, unsigned long))objc_msgSend)(list,
		    sel_registerName("objectAtIndex:"), i);
		id ident = ((id (*)(id, SEL, id))objc_msgSend)(specifier,
		    sel_registerName("propertyForKey:"), (id)CFSTR("id"));
		id name = ((id (*)(id, SEL))objc_msgSend)(specifier, sel_registerName("name"));

		say("hakios-prefs:   [%lu] %s = %s\n", i, pm_text(ident), pm_text(name));
	}
}

static id
pm_specifiers_fn(id self, SEL _cmd)
{
	id list = (pm_specifiers != NULL && pm_specifiers != (IMP)pm_specifiers_fn) ?
	    ((id (*)(id, SEL))pm_specifiers)(self, _cmd) : nil;
	static int said;

	if (said < 2) {
		said++;
		say("hakios-prefs: Messages controller specifiers -> %lu after %d build(s)\n", pm_count(list), said);
		pm_dump_specifiers(list);
	}
	return list;
}

static BOOL
pm_daemon_block_fn(id self, SEL _cmd)
{
	BOOL answer = pm_daemon_block != NULL ? ((BOOL (*)(id, SEL))pm_daemon_block)(self, _cmd) : NO;
	static int said;

	if (said < 4) {
		said++;
		say("hakios-prefs: IM daemon blockUntilConnected -> %d\n", (int)answer);
	}
	return answer;
}

static IMP pm_messages_tapped, pm_bundle_tapped, pm_controller_for_spec;
static IMP pm_ps_bundle_tapped, pm_push_controller, pm_set_detail_class;

static void pm_log_methods(Class cls);
static id pm_settings_class_name_fn(id self, SEL _cmd);
static void pm_messages_tapped_fn(id self, SEL _cmd, id specifier);
static void pm_ps_bundle_tapped_fn(id self, SEL _cmd, id specifier);
static void pm_view_will_appear_fn(id self, SEL _cmd, BOOL animated);
static void pm_view_did_appear_fn(id self, SEL _cmd, BOOL animated);
static id pm_specifiers_fn(id self, SEL _cmd);

static Class
pm_owner(Class start, const char *name)
{
	Method mine = class_getInstanceMethod(start, sel_registerName(name));
	Class walker = start;

	if (mine == NULL) {
		return NULL;
	}
	while (walker != NULL) {
		Class super = class_getSuperclass(walker);

		if (super == NULL || class_getInstanceMethod(super, sel_registerName(name)) != mine) {
			return walker;
		}
		walker = super;
	}
	return NULL;
}

static void
pm_hook_any(Class start, const char *name, IMP replacement, IMP *original)
{
	Class owner = pm_owner(start, name);
	Method method;

	if (owner == NULL) {
		say("hakios-prefs: no %s anywhere up from %s\n", name,
		    start != NULL ? class_getName(start) : "(null)");
		return;
	}
	method = class_getInstanceMethod(owner, sel_registerName(name));
	if (method == NULL) {
		return;
	}
	if (method_getImplementation(method) == replacement || (original != NULL && *original != NULL)) {
		say("hakios-prefs: %s-%s already hooked: left alone\n", class_getName(start), name);
		return;
	}
	if (original != NULL) {
		*original = method_getImplementation(method);
	}
	method_setImplementation(method, replacement);
	say("hakios-prefs: hooked %s-%s (owner %s)\n", class_getName(start), name, class_getName(owner));
}

static IMP pm_lazy_load;

static void
pm_lazy_load_fn(id self, SEL _cmd, id specifier)
{
	id bundle = ((id (*)(id, SEL, id))objc_msgSend)(specifier,
	    sel_registerName("propertyForKey:"), (id)CFSTR("bundle"));

	if (pm_lazy_load != NULL) {
		((void (*)(id, SEL, id))pm_lazy_load)(self, _cmd, specifier);
	}
	if (bundle != NULL && strcmp(pm_text(bundle), "SMSPreferences") == 0) {
		say("hakios-prefs: lazyLoad MESSAGES -> detail=%s controllerClass=%s\n",
		    pm_text(((id (*)(id, SEL, id))objc_msgSend)(specifier,
		    sel_registerName("propertyForKey:"), (id)CFSTR("detailControllerClass"))),
		    pm_text(((id (*)(id, SEL, id))objc_msgSend)(specifier,
		    sel_registerName("propertyForKey:"), (id)CFSTR("controllerClass"))));
	}
}

static void
pm_preload(void)
{
	void *handle = dlopen("/System/Library/PreferenceBundles/SMSPreferences.bundle/SMSPreferences",
	    RTLD_NOW | RTLD_GLOBAL);
	Class bundle = objc_getClass("CKMessagesSettingsBundleController");
	Class controller = objc_getClass("CKSettingsMessagesController");

	say("hakios-prefs: early SMSPreferences %s (class %s)\n",
	    handle != NULL ? "loaded" : "dlopen FAILED", bundle != NULL ? "present" : "missing");
	if (bundle != NULL) {
		pm_log_methods(bundle);
		pm_hook(bundle, "settingsClassName", (IMP)pm_settings_class_name_fn, &pm_settings_class_name);
		pm_hook(bundle, "messagesTappedWithSpecifier:", (IMP)pm_messages_tapped_fn, &pm_messages_tapped);
		pm_hook_any(bundle, "bundleTappedWithSpecifier:", (IMP)pm_ps_bundle_tapped_fn, &pm_ps_bundle_tapped);
		pm_bundle_done = 1;
	}
	if (controller == NULL) {
		dlopen("/System/Library/PrivateFrameworks/CommunicationsSetupUI.framework/CommunicationsSetupUI",
		    RTLD_NOW);
		controller = objc_getClass("CKSettingsMessagesController");
	}
	if (controller != NULL) {
		pm_hook(controller, "viewWillAppear:", (IMP)pm_view_will_appear_fn, &pm_view_will_appear);
		pm_hook(controller, "viewDidAppear:", (IMP)pm_view_did_appear_fn, &pm_view_did_appear);
		pm_hook(controller, "specifiers", (IMP)pm_specifiers_fn, &pm_specifiers);
		pm_controller_done = 1;
	}
	pm_hook_any(objc_getClass("PSUIPrefsListController"), "lazyLoadSpecialBundleForSpecifier:",
	    (IMP)pm_lazy_load_fn, &pm_lazy_load);
}

static void
pm_log_methods(Class cls)
{
	unsigned int count = 0, i;
	Method *list = class_copyMethodList(cls, &count);
	char buffer[420];
	size_t used = 0;

	buffer[0] = 0;
	for (i = 0; list != NULL && i < count && i < 24; i++) {
		const char *name = sel_getName(method_getName(list[i]));
		size_t length = strlen(name);

		if (used + length + 2 >= sizeof(buffer)) {
			break;
		}
		memcpy(buffer + used, name, length);
		used += length;
		buffer[used++] = ' ';
		buffer[used] = 0;
	}
	free(list);
	say("hakios-prefs: %s methods: %s\n", class_getName(cls), buffer);
}

static void
pm_messages_tapped_fn(id self, SEL _cmd, id specifier)
{
	Class walker = object_getClass(self);
	int depth = 0;

	while (walker != NULL && depth < 8) {
		if (pm_owns(walker, "bundleTappedWithSpecifier:")) {
			say("hakios-prefs: bundleTappedWithSpecifier implemented by %s\n", class_getName(walker));
			break;
		}
		walker = class_getSuperclass(walker);
		depth++;
	}
	say("hakios-prefs: messagesTappedWithSpecifier entered\n");
	if (pm_messages_tapped != NULL) {
		((void (*)(id, SEL, id))pm_messages_tapped)(self, _cmd, specifier);
	}
	say("hakios-prefs: messagesTappedWithSpecifier left\n");
}

static void
pm_bundle_tapped_fn(id self, SEL _cmd, id specifier)
{
	say("hakios-prefs: bundleTappedWithSpecifier entered\n");
	if (pm_bundle_tapped != NULL) {
		((void (*)(id, SEL, id))pm_bundle_tapped)(self, _cmd, specifier);
	}
}

static id
pm_controller_for_spec_fn(id self, SEL _cmd, id specifier)
{
	id bundle = ((id (*)(id, SEL, id))objc_msgSend)(specifier,
	    sel_registerName("propertyForKey:"), (id)CFSTR("bundle"));
	id answer;

	if (dualsim_level() >= 2) {
		say("hakios-prefs: controllerForSpecifier id=%s bundle=%s class=%s\n",
		    pm_text(((id (*)(id, SEL, id))objc_msgSend)(specifier,
		    sel_registerName("propertyForKey:"), (id)CFSTR("id"))),
		    pm_text(bundle), class_name_of(self));
	}
	answer = pm_controller_for_spec != NULL ?
	    ((id (*)(id, SEL, id))pm_controller_for_spec)(self, _cmd, specifier) : nil;
	if (dualsim_level() >= 2) {
		say("hakios-prefs: controllerForSpecifier -> %s\n", class_name_of(answer));
	}
	if (bundle != NULL && strcmp(pm_text(bundle), "SMSPreferences") == 0) {
		Class cls = objc_getClass("CKSettingsMessagesController");
		id made = nil;

		/* (12-10) with dualsim=1 alone nothing preloads the bundle (pm_preload is dualsim=2's): load what
		 * pm_preload loads, here, on the Messages row only */
		if (cls == NULL) {
			(void)dlopen("/System/Library/PreferenceBundles/SMSPreferences.bundle/SMSPreferences",
			    RTLD_NOW | RTLD_GLOBAL);
			cls = objc_getClass("CKSettingsMessagesController");
		}
		if (cls == NULL) {
			(void)dlopen("/System/Library/PrivateFrameworks/CommunicationsSetupUI.framework/"
			    "CommunicationsSetupUI", RTLD_NOW);
			cls = objc_getClass("CKSettingsMessagesController");
		}
		if (cls != NULL) {
			made = ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)(cls,
			    sel_registerName("alloc")), sel_registerName("init"));
		}
		if (made != nil) {
			say("hakios-prefs: substituted CKSettingsMessagesController for the Messages row\n");
			return made;
		}
		say("hakios-prefs: CKSettingsMessagesController substitution failed\n");
	}
	return answer;
}


static void
pm_ps_bundle_tapped_fn(id self, SEL _cmd, id specifier)
{
	say("hakios-prefs: PSBundleController bundleTapped spec=%s bundle=%s\n",
	    pm_text(((id (*)(id, SEL, id))objc_msgSend)(specifier, sel_registerName("propertyForKey:"),
	    (id)CFSTR("id"))),
	    pm_text(((id (*)(id, SEL, id))objc_msgSend)(specifier, sel_registerName("propertyForKey:"),
	    (id)CFSTR("bundle"))));
	if (pm_ps_bundle_tapped != NULL) {
		((void (*)(id, SEL, id))pm_ps_bundle_tapped)(self, _cmd, specifier);
	}
	say("hakios-prefs: PSBundleController bundleTapped left, detail=%s controller=%s\n",
	    pm_text(((id (*)(id, SEL, id))objc_msgSend)(specifier, sel_registerName("propertyForKey:"),
	    (id)CFSTR("detailControllerClass"))),
	    pm_text(((id (*)(id, SEL, id))objc_msgSend)(specifier, sel_registerName("propertyForKey:"),
	    (id)CFSTR("controllerClass"))));
}

static void
pm_push_controller_fn(id self, SEL _cmd, id controller, BOOL animated)
{
	say("hakios-prefs: pushController %s (from %s)\n", class_name_of(controller), class_name_of(self));
	if (pm_push_controller != NULL) {
		((void (*)(id, SEL, id, BOOL))pm_push_controller)(self, _cmd, controller, animated);
	}
}

static void
pm_set_detail_class_fn(id self, SEL _cmd, id cls)
{
	say("hakios-prefs: setDetailControllerClass %s on %s\n", pm_text(cls), class_name_of(self));
	if (pm_set_detail_class != NULL) {
		((void (*)(id, SEL, id))pm_set_detail_class)(self, _cmd, cls);
	}
}

static id
pm_send0(id obj, const char *sel)
{
	return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName(sel));
}

static BOOL
pm_send_bool(id obj, const char *sel)
{
	return ((BOOL (*)(id, SEL))objc_msgSend)(obj, sel_registerName(sel));
}

static BOOL
pm_responds(id obj, const char *sel)
{
	if (obj == nil) {
		return NO;
	}
	return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(obj, sel_registerName("respondsToSelector:"),
	    sel_registerName(sel));
}

static void
pm_cap_probe(void)
{
	static int done;
	Class cache, accounts_cls, provider_cls;

	if (done) {
		return;
	}
	done = 1;
	dlopen("/System/Library/PrivateFrameworks/CoreTelephony.framework/CoreTelephony", RTLD_NOW);
	dlopen("/System/Library/PrivateFrameworks/IMFoundation.framework/IMFoundation", RTLD_NOW);
	dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_NOW);

	cache = objc_getClass("PSSimStatusCache");
	if (cache != NULL) {
		pm_log_methods(cache);
		if (pm_responds((id)cache, "sharedInstance")) {
			id shared = pm_send0((id)cache, "sharedInstance");

			if (pm_responds(shared, "isDualSimCapable")) {
				say("hakios-prefs: PSSimStatusCache isDualSimCapable=%d\n",
				    (int)pm_send_bool(shared, "isDualSimCapable"));
			}
			if (pm_responds(shared, "dualSimCapability")) {
				say("hakios-prefs: PSSimStatusCache dualSimCapability=%d\n",
				    (int)pm_send_bool(shared, "dualSimCapability"));
			}
		}
	}

	accounts_cls = objc_getClass("IMAccountController");
	say("hakios-prefs: IMAccountController %s\n", accounts_cls != NULL ? "present" : "missing");
	if (accounts_cls != NULL && pm_responds((id)accounts_cls, "sharedInstance")) {
		id shared = pm_send0((id)accounts_cls, "sharedInstance");
		id list = pm_responds(shared, "accounts") ? pm_send0(shared, "accounts") : nil;
		unsigned long i, count = pm_count(list);

		say("hakios-prefs: IM accounts count=%lu\n", count);
		for (i = 0; i < count && i < 8; i++) {
			id account = ((id (*)(id, SEL, unsigned long))objc_msgSend)(list,
			    sel_registerName("objectAtIndex:"), i);
			id service = pm_send0(account, "service");
			id name = service != nil ? pm_send0(service, "name") : nil;

			say("hakios-prefs:   acct[%lu] svc=%s id=%s\n", i, pm_text(name),
			    pm_text(pm_send0(account, "uniqueID")));
		}
	}

	provider_cls = objc_getClass("STTelephonyStateProvider");
	say("hakios-prefs: STTelephonyStateProvider %s\n", provider_cls != NULL ? "present" : "missing");
	if (provider_cls != NULL && pm_responds((id)provider_cls, "sharedInstance")) {
		id shared = pm_send0((id)provider_cls, "sharedInstance");

		if (pm_responds(shared, "isDualSIMEnabled")) {
			say("hakios-prefs: STTelephony isDualSIMEnabled=%d\n",
			    (int)pm_send_bool(shared, "isDualSIMEnabled"));
		}
		if (pm_responds(shared, "subscriptionInfo")) {
			id info = pm_send0(shared, "subscriptionInfo");

			say("hakios-prefs: STTelephony subscriptionInfo=%s\n", pm_text(info));
		}
	}
}

static void
pm_poll(void)
{
	pm_cap_probe();
	Class bundle = objc_getClass("CKMessagesSettingsBundleController");
	Class controller = objc_getClass("CKSettingsMessagesController");
	Class daemon = objc_getClass("IMDaemonController");

	if (bundle == NULL) {
		void *handle = dlopen("/System/Library/PreferenceBundles/SMSPreferences.bundle/SMSPreferences",
		    RTLD_NOW | RTLD_GLOBAL);
		bundle = objc_getClass("CKMessagesSettingsBundleController");
		if (bundle != NULL) {
			say("hakios-prefs: preloaded SMSPreferences (%s)\n", handle != NULL ? "ok" : "dlopen failed");
			pm_log_methods(bundle);
		}
	}
	if (bundle != NULL && !pm_bundle_done) {
		pm_bundle_done = 1;
		pm_hook(bundle, "settingsClassName", (IMP)pm_settings_class_name_fn, &pm_settings_class_name);
		pm_hook(bundle, "messagesTappedWithSpecifier:", (IMP)pm_messages_tapped_fn, &pm_messages_tapped);
		pm_hook(bundle, "bundleTappedWithSpecifier:", (IMP)pm_bundle_tapped_fn, &pm_bundle_tapped);
	}
	if (controller != NULL && !pm_controller_done) {
		pm_controller_done = 1;
		pm_hook(controller, "initWithNibName:bundle:", (IMP)pm_init_fn, &pm_init);
		pm_hook(controller, "loadView", (IMP)pm_load_view_fn, &pm_load_view);
		pm_hook(controller, "viewDidLoad", (IMP)pm_view_did_load_fn, &pm_view_did_load);
		pm_hook(controller, "viewWillAppear:", (IMP)pm_view_will_appear_fn, &pm_view_will_appear);
		pm_hook(controller, "viewDidAppear:", (IMP)pm_view_did_appear_fn, &pm_view_did_appear);
		pm_hook(controller, "specifiers", (IMP)pm_specifiers_fn, &pm_specifiers);
	}
	if (daemon != NULL && !pm_daemon_done) {
		pm_daemon_done = 1;
		pm_hook(daemon, "blockUntilConnected", (IMP)pm_daemon_block_fn, &pm_daemon_block);
	}
	if (!(pm_bundle_done && pm_controller_done && pm_daemon_done) && pm_polls++ < 1200) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(250 * NSEC_PER_MSEC)),
		    dispatch_get_main_queue(), ^{ pm_poll(); });
	}
}

__attribute__((constructor)) static void
prefs_init(void)
{
	Class cls = objc_getClass("PSListController");
	Method method;

	if (dualsim_level() >= 2) {
		pm_preload();
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(250 * NSEC_PER_MSEC)),
		    dispatch_get_main_queue(), ^{ pm_poll(); });
	}
	ensure_capability_override();
	ensure_tap_to_wake_capability();
	if (dualsim_level() >= 2) {
		probe_messages_bundle();
	}
	if (cls == NULL) {
		return;
	}
	method = class_getInstanceMethod(cls, sel_registerName("viewDidLoad"));
	if (method != NULL) {
		original_viewDidLoad = method_setImplementation(method, (IMP)prefs_viewDidLoad);
	}
	method = class_getInstanceMethod(cls, sel_registerName("viewWillAppear:"));
	if (method != NULL) {
		original_viewWillAppear = method_setImplementation(method, (IMP)prefs_viewWillAppear);
	}
	method = class_getInstanceMethod(cls, sel_registerName("viewDidAppear:"));
	if (method != NULL) {
		original_viewDidAppear = method_setImplementation(method, (IMP)prefs_viewDidAppear);
	}
	method = class_getInstanceMethod(cls, sel_registerName("reloadSpecifiers"));
	if (method != NULL) {
		original_reloadSpecifiers = method_setImplementation(method, (IMP)prefs_reloadSpecifiers);
	}
	/* (issue #6) the Messages page with dualsim=1; the probes' hooks with dualsim=2 only */
	if (dualsim_level() >= 1) {
		pm_hook(cls, "controllerForSpecifier:", (IMP)pm_controller_for_spec_fn, &pm_controller_for_spec);
	}
	if (dualsim_level() >= 2) {
		pm_hook(cls, "pushController:animated:", (IMP)pm_push_controller_fn, &pm_push_controller);
		pm_hook(objc_getClass("PSBundleController"), "bundleTappedWithSpecifier:",
		    (IMP)pm_ps_bundle_tapped_fn, &pm_ps_bundle_tapped);
		pm_hook(objc_getClass("PSSpecifier"), "setDetailControllerClass:", (IMP)pm_set_detail_class_fn,
		    &pm_set_detail_class);
	}
	say("hakios-prefs: hooked PSListController\n");
}
