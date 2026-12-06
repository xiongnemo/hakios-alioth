/*
 * Xiaomi Mi 10 (UMI) side and volume keys. The PM8150 PON block reports
 * power and volume-down; PM8150 GPIO6 reports volume-up. This is based on
 * the working UMI implementation in ios-sm8250.
 *
 * PMIC access is read-only: the only MMIO write issues an extended read on
 * the PMIC arbiter's observer channel. The driver's only effects are button
 * records posted to /dev/hakios-touch.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/hakios.board.h>
extern void thread_set_thread_name(thread_t thread, const char *name);

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern kern_return_t thread_terminate(thread_t);
extern void hakios_tl(const char *, ...) __printflike(1, 2);

#define UMI_ARB_CORE_PA       0x0c440000UL
#define UMI_ARB_CNFG_PA       0x0c40a000UL
#define UMI_ARB_OBSERVER_PA   0x0e600000UL
#define UMI_PON_PPID          0x0008u
#define UMI_GPIO6_PPID        0x00c5u
#define UMI_PON_RT_STATUS     0x0810u
#define UMI_GPIO_RT_STATUS    0xc110u
#define UMI_GPIO_MODE         0xc140u
#define UMI_GPIO_ENABLE       0xc146u
#define UMI_GPIO_SUBTYPE      0xc105u
#define UMI_KEY_POLL_MS       20
#define UMI_NO_APID           0xffffu
#define UMI_USBIN_PPID        0x0213u   /* the PM8150B charger's USB input (slave 2): W8's sleep only */
#define UMI_USBIN_RT_STATUS   0x1310u   /* its INT_RT_STS: [4] VBUS from outside (hakios.otg.c reads the same bit) */
#define UMI_KEY_LET_GO_MS     1000      /* keys_let_go=1: a second of failed reads lets a held key go */

#define ARB_VERSION           0x000
#define ARB_FEATURES          0x004
#define ARB_CHANNEL(n)        (0x900u + 4u * (n))
#define ARB_OWNER(n)          (0x700u + 4u * (n))
#define OBS_COMMAND           0x00
#define OBS_STATUS            0x08
#define OBS_DATA0             0x18
#define OBS_DONE              0x1u
#define OBS_ERRORS            0x0eu
#define OBS_READ_LONG         (1u << 27)

static vm_offset_t arb_core, arb_cnfg, arb_observer;
static uint16_t pon_apid = UMI_NO_APID, gpio_apid = UMI_NO_APID, usbin_apid = UMI_NO_APID;
static bool keys_started;
static volatile bool keys_ready;        /* the arbiter mapped, the channels found, the thread running */
static int keys_sleep_chan;
/*
 * (W8, 12-06) Boot-arg keys_let_go=1: a key reported held whose peripheral -- the PON block for power and volume down,
 * GPIO6 for volume up -- has not answered for UMI_KEY_LET_GO_MS in a row is let go (an UP posted), and pressed anew if it
 * is still held when the reads come back (two looks that say so, as any press after the first look). Without it Darwin
 * kept the side or a volume button held for as long as the PMIC was silent: a volume run to its end, a side button held
 * into Siri. From oosexgang/hakios-xnu-kernel common acaa7f1b "buttons: a key held when its peripheral stops answering
 * is let go after a second of failed reads, and pressed anew if it is still held when they come back" and 7d80dc23
 * "buttons: a key held when the PMIC stops answering is let go when the driver gives up" (this driver never gives up:
 * the second of failed reads is the one rule here). 0 / absent, the default: as before.
 */
static uint32_t keys_let_go;

static uint32_t
keys_reg(vm_offset_t base, uint32_t offset)
{
	uint32_t value = *(volatile uint32_t *)(base + offset);
	__asm__ volatile("dmb oshld" ::: "memory");
	return value;
}

static void
keys_write(vm_offset_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

static uint16_t
keys_find_apid(uint16_t ppid, uint32_t channels)
{
	uint16_t found = UMI_NO_APID;

	for (uint32_t channel = 0; channel < channels; channel++) {
		uint32_t map = keys_reg(arb_core, ARB_CHANNEL(channel));
		if (map == 0 || ((map >> 8) & 0xfffu) != ppid) {
			continue;
		}
		uint32_t owner = keys_reg(arb_cnfg, ARB_OWNER(channel)) & 7u;
		if (found == UMI_NO_APID || owner == 0) {
			found = (uint16_t)channel;
		}
	}
	return found;
}

/* Read one byte through this execution environment's observer channel. */
static bool
keys_read(uint16_t apid, uint16_t address, uint8_t *value)
{
	if (apid == UMI_NO_APID) {
		return false;
	}
	uint32_t offset = 0x80u * apid; /* EE 0 observer, one 0x80-byte window per APID */
	uint64_t deadline, now;
	clock_interval_to_deadline(2, NSEC_PER_MSEC, &deadline);
	hakios_spmi_lock();
	__asm__ volatile("dmb oshst" ::: "memory");
	keys_write(arb_observer, offset + OBS_COMMAND,
	    OBS_READ_LONG | ((uint32_t)(address & 0xffu) << 4));
	do {
		uint32_t status = keys_reg(arb_observer, offset + OBS_STATUS);
		if (status & OBS_DONE) {
			bool okay = !(status & OBS_ERRORS);
			if (okay) {
				*value = (uint8_t)keys_reg(arb_observer, offset + OBS_DATA0);
			}
			hakios_spmi_unlock();
			return okay;
		}
		now = mach_absolute_time();
	} while (now < deadline);
	hakios_spmi_unlock();
	return false;
}

/*
 * (W8, 12-06) The system's sleep (osfmk/arm64/psci_smp.c psci_smp_sleep_boot_cpu(), boot-arg syssleep=1): the boot
 * processor, the only one left, looks at the power key and at the USB input ten times a second, with no thread and its
 * interrupts off -- one keys_read() each, under the bus's spin lock, which no processor that has gone can be holding (a
 * processor goes from its idle thread, between two transfers of anybody's). A press wakes the system; the keys' thread
 * then reports it (umi_keys_woke), so that SpringBoard lights the screen even if the press was over by the time the
 * thread ran again. iokit/Kernel/GenericARMPE.cpp refuses the sleep while umi_keys_sleep_ready() is false (no power key:
 * nothing but an alarm would wake the phone) and reads umi_keys_sleep_vbus() when hakios.otg.c does not know. From
 * oosexgang/hakios-xnu-kernel common 8637bd1a: sleep: the system sleeps (syssleep=1) -- its buttons.c's
 * hakios_buttons_power_down() and hakios_buttons_woke.
 */
volatile bool umi_keys_woke;
bool umi_keys_sleep_ready(void);
int umi_keys_sleep_power(void);
int umi_keys_sleep_vbus(void);

bool
umi_keys_sleep_ready(void)
{
	return keys_ready && pon_apid != UMI_NO_APID;
}

/* 1: the power key is down; 0: it is not; -1: no answer (or no driver) */
int
umi_keys_sleep_power(void)
{
	uint8_t pon = 0;

	if (!keys_ready || !keys_read(pon_apid, UMI_PON_RT_STATUS, &pon)) {
		return -1;
	}
	return (pon & 1u) != 0;
}

/* 1: VBUS from outside (a computer or a charger); 0: none; -1: not known */
int
umi_keys_sleep_vbus(void)
{
	uint8_t in = 0;

	if (!keys_ready || !keys_read(usbin_apid, UMI_USBIN_RT_STATUS, &in)) {
		return -1;
	}
	return (in & 0x10u) != 0;
}

/*
 * (2026-12-06, PLAN W1; notes/wake-sources-1206.md: 50 wakes a second at rest, each with two PMIC reads spinning under
 * the SPMI lock) Boot-arg keys_dark_ms=N (20..100): while the panel sleeps, a look every N ms instead of
 * UMI_KEY_POLL_MS -- a press of the side button or a volume key lasts longer than that; the wake comes at most N ms
 * later. 0 / absent, the default: every UMI_KEY_POLL_MS, as before.
 */
extern bool alioth_panel_is_asleep(void);       /* (alioth_dsi.c) */
static uint32_t keys_dark_ms;

static void
keys_wait(void)
{
	uint64_t deadline;
	clock_interval_to_deadline(keys_dark_ms != 0 && alioth_panel_is_asleep() ? keys_dark_ms : UMI_KEY_POLL_MS,
	    NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&keys_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
keys_post(unsigned key, bool down)
{
	static const uint32_t button[] = {
	    HAKIOS_BUTTON_LOCK, HAKIOS_BUTTON_VOLUME_UP, HAKIOS_BUTTON_VOLUME_DOWN
	};
	hakios_tl("UMI keys: %s %s\n", key == 0 ? "power" : key == 1 ? "volume-up" : "volume-down",
	    down ? "pressed" : "released");
	hakios_touch_post(down ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, button[key], 0, 0);
}

static void
keys_thread(__unused void *arg, __unused wait_result_t result)
{
	/* Unknown initial state is observed silently; only subsequent transitions are events. */
	int state[3] = { -1, -1, -1 };
	bool live[3] = { false, false, false };
	unsigned errors = 0;
	uint64_t unread_since[2] = { 0, 0 };    /* keys_let_go=1: the first failed read in a row of PON, of GPIO6; 0: read */
	uint64_t let_go_after;

	nanoseconds_to_absolutetime((uint64_t)UMI_KEY_LET_GO_MS * NSEC_PER_MSEC, &let_go_after);
	for (;;) {
		uint8_t pon = 0, gpio = 0;
		bool pon_ok = keys_read(pon_apid, UMI_PON_RT_STATUS, &pon);
		bool gpio_ok = keys_read(gpio_apid, UMI_GPIO_RT_STATUS, &gpio);
		int current[3] = { !!(pon & 1u), !(gpio & 1u), !!(pon & 2u) };
		if (!pon_ok || !gpio_ok) {
			if ((errors++ % 250u) == 0) {
				hakios_tl("UMI keys: PMIC read error (PON=%d GPIO6=%d)\n", pon_ok, gpio_ok);
			}
		} else {
			errors = 0;
		}
		/*
		 * (W8 sleep) The power key woke the system: a press that is over already is reported now, DOWN and UP, so that
		 * SpringBoard lights the screen. One still held is left to the looks below, which report it as any other
		 * (reporting it here as well would be a second press: the screen would come on and go off again).
		 */
		if (umi_keys_woke) {
			umi_keys_woke = false;
			if (pon_ok && live[0] && state[0] == 0 && current[0] == 0) {
				hakios_tl("UMI keys: power pressed to wake the system (released before it was awake)\n");
				keys_post(0, true);
				keys_post(0, false);
			}
		}
		if (keys_let_go) {
			uint64_t now = mach_absolute_time();
			bool ok[2] = { pon_ok, gpio_ok };

			for (unsigned p = 0; p < 2; p++) {
				if (ok[p]) {
					unread_since[p] = 0;
				} else if (unread_since[p] == 0) {
					unread_since[p] = now;
				} else if (now - unread_since[p] >= let_go_after) {
					for (unsigned key = 0; key < 3; key++) {
						if ((key == 1) == (p == 1) && live[key] && state[key] == 1) {
							state[key] = 0;
							hakios_tl("UMI keys: %s let go: %s has not answered for %u ms (keys_let_go=1)\n",
							    key == 0 ? "power" : key == 1 ? "volume-up" : "volume-down", p == 0 ? "PON" : "GPIO6",
							    UMI_KEY_LET_GO_MS);
							keys_post(key, false);
						}
					}
				}
			}
		}
		for (unsigned key = 0; key < 3; key++) {
			bool okay = key == 1 ? gpio_ok : pon_ok;
			if (!okay) {
				continue;
			}
			if (state[key] < 0) {
				state[key] = current[key];
				live[key] = current[key] == 0;
			} else if (!live[key]) {
				state[key] = current[key];
				if (!current[key]) {
					live[key] = true;
				}
			} else if (state[key] != current[key]) {
				state[key] = current[key];
				keys_post(key, current[key]);
			}
		}
		keys_wait();
	}
}

void
umi_keys_init(void)
{
	uint32_t enabled = 0;
	DTEntry chosen;
	const void *board;
	unsigned size;
	thread_t thread;

	if (keys_started || !PE_parse_boot_argn("umi_keys", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "hakios-board", &board, &size) != kSuccess ||
	    !hakios_board_kona_name(board, size)) {
		hakios_tl("UMI keys: board mismatch; driver not started\n");
		return;
	}
	keys_started = true;
	if (PE_parse_boot_argn("keys_dark_ms", &keys_dark_ms, sizeof(keys_dark_ms)) && keys_dark_ms != 0) {
		if (keys_dark_ms < 20 || keys_dark_ms > 100) {
			hakios_tl("UMI keys: keys_dark_ms=%u is outside 20..100: not taken\n", keys_dark_ms);
			keys_dark_ms = 0;
		} else {
			hakios_tl("UMI keys: keys_dark_ms=%u: a look every %u ms while the panel sleeps (else %u)\n", keys_dark_ms,
			    keys_dark_ms, UMI_KEY_POLL_MS);
		}
	}
	arb_core = ml_io_map(UMI_ARB_CORE_PA, 0x2000);
	arb_cnfg = ml_io_map(UMI_ARB_CNFG_PA, 0x1000);
	arb_observer = ml_io_map(UMI_ARB_OBSERVER_PA, 0x10000);
	if (!arb_core || !arb_cnfg || !arb_observer) {
		hakios_tl("UMI keys: PMIC arbiter mapping failed\n");
		return;
	}
	uint32_t version = keys_reg(arb_core, ARB_VERSION);
	uint32_t channels = keys_reg(arb_core, ARB_FEATURES) & 0x7ffu;
	if (version < 0x50000000u || version >= 0x70000000u || channels == 0 || channels > 512) {
		hakios_tl("UMI keys: unsupported PMIC arbiter version=%#x channels=%u\n", version, channels);
		return;
	}
	pon_apid = keys_find_apid(UMI_PON_PPID, channels);
	gpio_apid = keys_find_apid(UMI_GPIO6_PPID, channels);
	usbin_apid = keys_find_apid(UMI_USBIN_PPID, channels);  /* (W8: only read while the system sleeps, and by its gate) */
	if (PE_parse_boot_argn("keys_let_go", &keys_let_go, sizeof(keys_let_go)) && keys_let_go != 0) {
		hakios_tl("UMI keys: keys_let_go=1: a key held when its PMIC peripheral stops answering is let go after %u ms\n",
		    UMI_KEY_LET_GO_MS);
	}
	uint8_t mode = 0, enable = 0, subtype = 0;
	bool mode_ok = keys_read(gpio_apid, UMI_GPIO_MODE, &mode);
	bool enable_ok = keys_read(gpio_apid, UMI_GPIO_ENABLE, &enable);
	bool subtype_ok = keys_read(gpio_apid, UMI_GPIO_SUBTYPE, &subtype);
	unsigned direction = subtype >= 0x10u && subtype <= 0x13u ? mode & 3u : (mode >> 4) & 7u;
	if (!mode_ok || !enable_ok || !subtype_ok || subtype < 0x10u || subtype > 0x13u ||
	    !(enable & 0x80u) || (direction != 0 && direction != 2)) {
		hakios_tl("UMI keys: GPIO6 is not confirmed enabled as input; volume-up withheld\n");
		gpio_apid = UMI_NO_APID;
	}
	hakios_tl("UMI keys: arbiter=%#x channels=%u PON-APID=%u GPIO6-APID=%u USBIN-APID=%u\n",
	    version, channels, pon_apid, gpio_apid, usbin_apid);
	kern_return_t kr = kernel_thread_start(keys_thread, NULL, &thread);
	if (kr == KERN_SUCCESS) {
		thread_set_thread_name(thread, "umi_keys:keys_thread");
		thread_deallocate(thread);
		keys_ready = true;
	} else {
		hakios_tl("UMI keys: kernel_thread_start failed %d\n", kr);
	}
}
