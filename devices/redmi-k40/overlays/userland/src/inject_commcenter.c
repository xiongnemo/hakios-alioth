/*
 * libhakios.commcenter.dylib: Dual-Physical-SIM + 5G NR personality shim for CommCenter.
 *
 * Leave MobileGestalt's ProductType/HWModelStr untouched (iPhone10,3/D22AP) so
 * AppleBasebandManager finds the matching Mav17 firmware directory cleanly.
 * Interpose RegionInfo -> CH/A (for dual physical SIM policy), patch CommCenter's
 * GOT entry for GsmRadioPersonality::create(registry, hwModel, productType) to call
 * GsmRadioPersonality::create(registry, HardwareConfiguration=28, hwModel, productType)
 * (D53gAP / SDX55M: supportsGemini=1, supports5G=1), and patch
 * GsmRadioPersonality::getDeviceHardwareConfiguration() to return "D22" so
 * system carrier bundles from the D22 IPSW (e.g. CMCC_cn.bundle) still load their
 * overrides_D20_D21_D22.plist (IMSConfig, VoLTE, SMS), while keeping "D53g" for
 * bundles that ship D53g overrides (e.g. CBN_cn.bundle for 5G NR).
 *
 * (2026-12-10, issue #6) From edi194's dual-SIM commit (2ca571e5): this file as it is in printlndarling/hakios-thyme
 * (userland/src/inject_commcenter.c, MIT, the same licence as this directory), whose dual-SIM personality approach it
 * is. Here a MODEM=1 package puts it into CommCenter only (build.sh's INJECT), and it does nothing unless the
 * boot-args have dualsim=1 (or 2) with mdm_cc=1: without them MGCopyAnswer passes every key through and no GOT entry
 * is touched. All of it is inside CommCenter's process: MobileGestalt itself, its cache and every other program keep
 * the phone's own answers (RegionInfo, ProductType iPhone10,3).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <unistd.h>

extern CFTypeRef MGCopyAnswer(CFStringRef key);
extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE                     0x180000000UL
#define CC_CREATE_3ARG_VA              0x1ef78276cUL
#define CC_CREATE_4ARG_VA              0x1ef7827b8UL
#define CC_PERSONALITY_GET_HW_GOT_OFF  0x15170e0UL
#define CC_PERSONALITY_CREATE_GOT_OFF  0x15170e8UL
#define CC_OVERRIDE_LOOP_RET_OFF       0x00f03eb4UL
#define CC_CB_VERIFY_RET1_OFF          0x00c803a8UL
#define CC_CB_VERIFY_RET2_OFF          0x00c804e4UL
#define CC_CB_VERIFY_RET3_OFF          0x00c80600UL
#define HW_CONFIG_D53GAP_GEMINI_5G     28

void *real_create_with_hw;
static const char *(*real_get_hw_config)(void *self);
static uintptr_t dsc_slide;
static uintptr_t cc_base;

static void
say_raw(const char *msg)
{
	(void)write(STDERR_FILENO, msg, strlen(msg));
}

static void
report_fault(int sig, siginfo_t *info, void *opaque)
{
	ucontext_t *ctx = opaque;
	uintptr_t vals[5] = {
		(uintptr_t)sig,
		(uintptr_t)(info ? info->si_addr : NULL),
		(uintptr_t)ctx->uc_mcontext->__ss.__pc - dsc_slide,
		(uintptr_t)ctx->uc_mcontext->__ss.__pc - cc_base,
		(uintptr_t)ctx->uc_mcontext->__ss.__lr - dsc_slide,
	};
	char line[200] = "hakios.commcenter: FAULT sig/addr/pc-dsc/pc-cc/lr-dsc";
	size_t len = strlen(line);
	static const char hex[] = "0123456789abcdef";

	for (unsigned i = 0; i < 5; i++) {
		line[len++] = ' ';
		for (int s = (int)sizeof(uintptr_t) * 8 - 4; s >= 0; s -= 4) {
			line[len++] = hex[(vals[i] >> s) & 15];
		}
	}
	line[len++] = '\n';
	(void)write(STDERR_FILENO, line, len);
	kill(getpid(), sig);
}

static void
log_once(int *flag, const char *msg)
{
	if (__atomic_exchange_n(flag, 1, __ATOMIC_RELAXED) == 0) {
		say_raw(msg);
	}
}

/* A number boot-arg NAME=VALUE in the kernel's boot-args (a whole word), or `otherwise' (as audio_plugin.c's). */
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

/* (issue #6) dualsim=N with mdm_cc=1, else 0; read once (dyld may call the interposer before the constructor) */
static int
dualsim_level(void)
{
	static int level = -1;
	int seen = __atomic_load_n(&level, __ATOMIC_RELAXED);

	if (seen < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		seen = 0;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && boot_arg(args, "mdm_cc", 0) >= 1) {
			seen = (int)boot_arg(args, "dualsim", 0);
		}
		if (seen < 0) {
			seen = 0;
		}
		__atomic_store_n(&level, seen, __ATOMIC_RELAXED);
	}
	return seen;
}

static CFTypeRef
my_MGCopyAnswer(CFStringRef key)
{
	static int logged_ri;

	if (key != NULL && dualsim_level() >= 1 && CFEqual(key, CFSTR("RegionInfo"))) {
		log_once(&logged_ri, "hakios.commcenter: RegionInfo -> CH/A\n");
		return CFRetain(CFSTR("CH/A"));
	}
	return MGCopyAnswer(key);
}

static bool
bundle_dir_has_d53g(const char *path)
{
	if (path == NULL || path[0] != '/') {
		return false;
	}
	DIR *dir = opendir(path);
	if (dir == NULL) {
		const char *slash = strrchr(path, '/');
		if (slash == NULL || slash == path) {
			return false;
		}
		size_t dir_len = (size_t)(slash - path);
		if (dir_len >= PATH_MAX) {
			return false;
		}
		char parent[PATH_MAX];
		memcpy(parent, path, dir_len);
		parent[dir_len] = '\0';
		dir = opendir(parent);
		if (dir == NULL) {
			return false;
		}
	}
	bool found = false;
	struct dirent *ent;
	while ((ent = readdir(dir)) != NULL) {
		if (strstr(ent->d_name, "D53g") != NULL) {
			found = true;
			break;
		}
	}
	closedir(dir);
	return found;
}

static bool
read_libcxx_string(uintptr_t addr, char *out, size_t out_sz)
{
	if (addr <= 0x100000000UL || (addr & 0x7UL) != 0 || out_sz < 2) {
		return false;
	}
	int8_t tag = *(const int8_t *)(addr + 23);
	const char *src = NULL;
	size_t len = 0;
	if (tag >= 0) {
		len = (size_t)tag;
		if (len > 22) {
			return false;
		}
		src = (const char *)addr;
	} else {
		src = *(const char *const *)addr;
		len = *(const size_t *)(addr + 8);
		if ((uintptr_t)src <= 0x100000000UL) {
			return false;
		}
	}
	if (len == 0 || len >= out_sz) {
		return false;
	}
	memcpy(out, src, len);
	out[len] = '\0';
	return true;
}

static const char *
my_get_device_hw_config(void *self)
{
	static int logged_d53g, logged_d22;
	uintptr_t ret_addr = (uintptr_t)__builtin_return_address(0);
	const char *ret = "D22";

	if (ret_addr == cc_base + CC_OVERRIDE_LOOP_RET_OFF) {
		uintptr_t caller_fp = (uintptr_t)__builtin_frame_address(1);
		if (caller_fp > 0x100000000UL && (caller_fp & 0x7UL) == 0) {
			CFStringRef *begin = *(CFStringRef **)(caller_fp - 0xd0);
			CFStringRef *end = *(CFStringRef **)(caller_fp - 0xc8);
			if (begin != NULL && end > begin && (uintptr_t)(end - begin) < 64) {
				bool has_d53g = false;
				bool has_d22 = false;
				for (CFStringRef *p = begin; p < end; p++) {
					CFStringRef s = *p;
					if (s == NULL || CFGetTypeID(s) != CFStringGetTypeID()) {
						continue;
					}
					if (CFStringFind(s, CFSTR("D53g"), 0).location != kCFNotFound) {
						has_d53g = true;
						break;
					}
					if (CFStringFind(s, CFSTR("D22"), 0).location != kCFNotFound) {
						has_d22 = true;
					}
				}
				if (has_d53g) {
					ret = "D53g";
				} else if (has_d22) {
					ret = "D22";
				}
			}
		}
	} else if (ret_addr == cc_base + CC_CB_VERIFY_RET1_OFF ||
	    ret_addr == cc_base + CC_CB_VERIFY_RET2_OFF ||
	    ret_addr == cc_base + CC_CB_VERIFY_RET3_OFF) {
		uintptr_t caller_fp = (uintptr_t)__builtin_frame_address(1);
		char path[PATH_MAX];
		if (caller_fp > 0x100000000UL && (caller_fp & 0x7UL) == 0 &&
		    read_libcxx_string(caller_fp - 0x150, path, sizeof(path)) &&
		    bundle_dir_has_d53g(path)) {
			ret = "D53g";
		}
	}

	if (strcmp(ret, "D53g") == 0) {
		if (__atomic_exchange_n(&logged_d53g, 1, __ATOMIC_RELAXED) == 0) {
			const char *orig = real_get_hw_config ? real_get_hw_config(self) : NULL;
			char buf[128];
			snprintf(buf, sizeof(buf),
			    "hakios.commcenter: getDeviceHardwareConfiguration (%s) -> D53g\n",
			    orig ? orig : "(null)");
			say_raw(buf);
		}
	} else {
		if (__atomic_exchange_n(&logged_d22, 1, __ATOMIC_RELAXED) == 0) {
			const char *orig = real_get_hw_config ? real_get_hw_config(self) : NULL;
			char buf[128];
			snprintf(buf, sizeof(buf),
			    "hakios.commcenter: getDeviceHardwareConfiguration (%s) -> D22\n",
			    orig ? orig : "(null)");
			say_raw(buf);
		}
	}
	return ret;
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} commcenter_mg_interpose __attribute__((section("__DATA,__interpose"))) = {
	(const void *)my_MGCopyAnswer, (const void *)MGCopyAnswer
};

__attribute__((naked)) static void
my_create_trampoline(void)
{
	__asm__ volatile(
	    "mov x3, x2\n"
	    "mov x2, x1\n"
	    "mov w1, #28\n"
	    "adrp x16, _real_create_with_hw@PAGE\n"
	    "ldr x16, [x16, _real_create_with_hw@PAGEOFF]\n"
	    "br x16\n"
	);
}

__attribute__((constructor)) static void
hook_personality_create(void)
{
	const struct mach_header_64 *header = NULL;

	if (dualsim_level() < 1) {
		say_raw("hakios.commcenter: off (dualsim=1 with mdm_cc=1 turns it on)\n");
		return;
	}
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const struct mach_header *cand = _dyld_get_image_header(i);
		if (cand != NULL && cand->filetype == MH_EXECUTE) {
			header = (const struct mach_header_64 *)cand;
			break;
		}
	}
	if (header == NULL || header->magic != MH_MAGIC_64) {
		say_raw("hakios.commcenter: no MH_EXECUTE header\n");
		return;
	}
	cc_base = (uintptr_t)header;

	size_t cache_len = 0;
	const void *cache_base = _dyld_get_shared_cache_range(&cache_len);
	if (cache_base == NULL || cache_len == 0) {
		say_raw("hakios.commcenter: no dyld shared cache\n");
		return;
	}
	dsc_slide = (uintptr_t)cache_base - CACHE_BASE;

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = report_fault;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);

	uintptr_t orig_create = CC_CREATE_3ARG_VA + dsc_slide;
	real_create_with_hw = (void *)(CC_CREATE_4ARG_VA + dsc_slide);

	uintptr_t *slot = (uintptr_t *)(cc_base + CC_PERSONALITY_CREATE_GOT_OFF);
	if (*slot != orig_create) {
		char buf[128];
		snprintf(buf, sizeof(buf),
		    "hakios.commcenter: GOT %#lx holds %#lx, expected %#lx; left alone\n",
		    (unsigned long)(uintptr_t)slot, (unsigned long)*slot, (unsigned long)orig_create);
		say_raw(buf);
		return;
	}

	vm_address_t page = (vm_address_t)slot & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		char buf[96];
		snprintf(buf, sizeof(buf), "hakios.commcenter: vm_protect rw failed (%d)\n", kr);
		say_raw(buf);
		return;
	}
	*slot = (uintptr_t)&my_create_trampoline;

	uintptr_t *hw_slot = (uintptr_t *)(cc_base + CC_PERSONALITY_GET_HW_GOT_OFF);
	vm_address_t hw_page = (vm_address_t)hw_slot & ~(vm_address_t)(vm_page_size - 1);
	bool hw_separate_page = (hw_page != page);
	bool hw_hooked = false;

	if (*hw_slot >= (uintptr_t)cache_base && *hw_slot < (uintptr_t)cache_base + cache_len) {
		if (!hw_separate_page || vm_protect(mach_task_self(), hw_page, vm_page_size, FALSE,
		    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS) {
			real_get_hw_config = (const char *(*)(void *))*hw_slot;
			*hw_slot = (uintptr_t)&my_get_device_hw_config;
			hw_hooked = true;
			if (hw_separate_page) {
				(void)vm_protect(mach_task_self(), hw_page, vm_page_size, FALSE, VM_PROT_READ);
			}
		}
	}

	(void)vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	say_raw(hw_hooked
	    ? "hakios.commcenter: hooked GsmRadioPersonality::create -> hwConfig=28, getDeviceHardwareConfiguration -> D22\n"
	    : "hakios.commcenter: hooked GsmRadioPersonality::create -> hwConfig=28 (hwConfig getter left alone)\n");
}
