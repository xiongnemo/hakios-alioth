/*
 * Copyright (c) 2000-2007 Apple Inc. All rights reserved.
 */
#include <pexpert/pexpert.h>
#include <pexpert/boot.h>
#include <pexpert/device_tree.h>

/*
 * (redmi-k40) boot_args holds 607 characters of the kernel's arguments (BOOT_LINE_LENGTH). With the loader's own in
 * front, the daily ones and a test's went past that and the last were lost: on 2026-11-09 wifi_mac came without its
 * last digit, iOS took another address and nothing on the network found it. A longer line comes whole in
 * /chosen "alioth-boot-args" (devices/redmi-k40/loader/loader.c, kernel_line), and that is the line parsed here and
 * said by kern.bootargs (bsd/kern/kern_sysctl.c, xnu-device.patch) from the first look after the device tree is set
 * up -- the first parses in PE_init_platform come before that and see boot_args' line, which holds the first
 * arguments, the loader's own among them. Without the property (a shorter line, an older loader) nothing changes.
 *
 * (2026-12-02, the owner: "默认值你就按照我们现在最完整的一次开机定") The daily line's settled values are this kernel's
 * defaults: K40_DEFAULTS below, each one added after the line for this kernel's own parses (PE_parse_boot_argn,
 * TUNABLEs) when the line does not have that key at all -- so a key on the line, of any value, is what counts, and
 * "KEY=0" still turns a thing off. kern.bootargs says the line as given (PE_boot_args_given): what userland reads of
 * it keeps the buffers it was written for. What the loader itself reads (bootcpu, cpus, adsp, sound, gpu, cam, usb,
 * ufs, ... -- devices/redmi-k40/loader) stays on the line, in boot.args: the loader does not know these defaults.
 */
static char alioth_boot_line[1024];
static int alioth_boot_line_looked;

/* the daily boot.args of 2026-12-02 less what the loader reads; userland's own (inject*, eagl, alioth_metal) are in
 * their code, the TUNABLEs (fb_vsync, gpu_push_*, gpu_wrap, fb_swap_async) at their declarations.
 * (2026-12-21, the owner's word after the Yamanote Rush runs) exec_env adds CA_DISABLE_DETACHED=1: CoreAnimation never
 * gives an app's full-screen CAMetalLayer a display layer of its own, which this display composes by the processors
 * (the menu and the AssistiveTouch dot blinked over the game; run G: no flicker at all). An exec_env on the line
 * replaces this one whole.
 * (2026-12-25, the owner's word after the IR LED's first light) ir=2: /dev/hakios-ir sends frames (bsd/dev/hakios.ir.c);
 * ir=0 turns it off.
 * (2026-12-25, issue #18: @songchiyu's replacement screen passed tap, drag, pinch, a long press and all four corners)
 * touch_skip_zero=1: FocalTech empty slots at 0, 0 and reports of zeros left out (bsd/dev/hakios.goodix.c); the stock
 * part sends neither; touch_skip_zero=0 turns it off. */
static const char *const k40_defaults[] = {
	"touchscreen=1", "umi_keys=1", "umi_haptic=5", "mic=4", "cpugov=1", "gpugov=1", "panel_sleep=1",
	"exec_env=CA_FRAME_RATE_POLICY=2,CA_ACCEL_BACKING=0,CA_DISABLE_DETACHED=1", "slpi=1", "refresh_idle=1", "gpu_sleep=1",
	"gpu_recover=1",
	"bl_auto_pct=40", "gpu_irq=1", "umi_wifi_irq=2", "wifi_idle=50", "wifi_mon_ms=100", "mdm_irq=1", "glink_irq=1",
	"bt_irq=1", "gpugov_idle=1", "gov_idle=100", "sound_pause=10", "wifi_rssi_event=1", "nfc=2", "ir=2",
	"touch_skip_zero=1",
};
static char alioth_full_line[2048];
static int alioth_full_made;

/* whether LINE has the key KEY (as "KEY", "KEY=..." or "-KEY"), whatever its value */
static int
line_has_key(const char *line, const char *key, size_t klen)
{
	for (const char *p = line; *p;) {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		const char *w = *p == '-' ? p + 1 : p;

		if (strncmp(w, key, klen) == 0 && (w[klen] == '=' || w[klen] == ' ' || w[klen] == '\t' || w[klen] == 0)) {
			return 1;
		}
		while (*p && *p != ' ' && *p != '\t') {
			p++;
		}
	}
	return 0;
}

static char *
given_line(void)
{
	if (!alioth_boot_line_looked) {
		DTEntry chosen;
		void const *line;
		unsigned int size;

		/* (SecureDTLookupEntry fails until SecureDTInit: looked at again next time) */
		if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess) {
			alioth_boot_line_looked = 1;
			if (SecureDTGetProperty(chosen, "alioth-boot-args", &line, &size) == kSuccess && size > 1) {
				if (size > sizeof(alioth_boot_line)) {
					size = sizeof(alioth_boot_line);
				}
				memcpy(alioth_boot_line, line, size);
				alioth_boot_line[size - 1] = '\0';
			}
		}
	}
	if (alioth_boot_line[0] != '\0') {
		return alioth_boot_line;
	}
	return (char *)((boot_args *)PE_state.bootArgs)->CommandLine;
}

/* kern.bootargs (xnu-device.patch, bsd/kern/kern_sysctl.c): the line as given */
char *
PE_boot_args_given(void)
{
	return given_line();
}

char *
PE_boot_args(
	void)
{
	char *line = given_line();
	size_t at;

	/* (made once the device tree's line is there: before, the parses see boot_args' line as they always did) */
	if (!alioth_boot_line_looked) {
		return line;
	}
	if (!alioth_full_made) {
		alioth_full_made = 1;
		strlcpy(alioth_full_line, line, sizeof(alioth_full_line));
		at = strlen(alioth_full_line);
		for (unsigned i = 0; i < sizeof(k40_defaults) / sizeof(k40_defaults[0]); i++) {
			const char *d = k40_defaults[i], *eq = strchr(d, '=');
			size_t klen = eq ? (size_t)(eq - d) : strlen(d), dlen = strlen(d);

			if (line_has_key(line, d, klen) || at + 1 + dlen + 1 > sizeof(alioth_full_line)) {
				continue;
			}
			alioth_full_line[at++] = ' ';
			memcpy(alioth_full_line + at, d, dlen + 1);
			at += dlen;
		}
	}
	return alioth_full_line;
}
