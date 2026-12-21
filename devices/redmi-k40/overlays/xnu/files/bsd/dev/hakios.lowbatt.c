/*
 * (2026-12-18, branch w18-lowbatt) Boot-arg lowbatt=1: a clean shutdown when the battery is empty. Off by default.
 *
 * Why: overnight on battery (12-18) the fuel gauge said 0 % at 10:06 with the cell at 3.61 V, and iOS ran on; the voltage
 * fell to 3.20 V at 11:20 and 2.885 V at 11:26:40, and then the PMIC's own cut-off ended it. Nothing in this port shut
 * the phone down: the cell was run far below the point its gauge calls empty, and the kept HFS+ data volume (var_hfs=)
 * lost its power while it was mounted.
 *
 * When. bsd/dev/hakios.battery.c hands every reading of its minute line ("battery: PM8150B fg-gen4: ...") to
 * hakios_lowbatt_reading(), so the readings are a minute apart. With no charger -- SMB5's USBIN_PLUGIN read and clear --
 *   - the gauge at 0 % in LOWBATT_SOC_READS (2) readings in a row, or
 *   - the voltage under lowbatt_mv= (3400 mV) in lowbatt_reads= (3) readings in a row
 * starts the shutdown. A reading that is not low starts its count again, so one bad reading never fires. A charger
 * there, a charger that could not be read, or a battery the gauge says is missing counts nothing and starts both counts
 * again: with a cable in, nothing fires, ever. A voltage under LOWBATT_MV_SANE (2500 mV) is a failed read (the gauge
 * thread leaves 0 when its voltage read fails), never a low one.
 *
 * What, once:
 *   1. a line that says why, with the readings (the console and the loader's log);
 *   2. hakios_lowbatt_off = 1 (with lowbatt_off=1, the default): from here on every way into loader_return() -- the
 *      halt below, the guard's, a panic's -- ends with the power off instead of the jump back to the loader;
 *   3. in a thread of its own: the panel off (alioth_panel_power(false): display off and sleep in, as the side button
 *      does), then the system asked to shut down the way "slide to power off" ends up asking it, reboot_kernel(RB_HALT)
 *      (bsd/kern/kern_shutdown.c): every process sent SIGTERM (3 s for those that catch it), then SIGKILL (10 s),
 *      launchd suspended; the file systems synced and unmounted -- the kept HFS+ volume's journal closed and, as its
 *      device is closed, the flash's cache flushed (hakios.ufs.c ufs_data_close()); the buffers cleaned, the network
 *      down; then halt_all_cpus() -> PEHaltRestart(kPEHaltCPU) (IOKit's shutdown notices) -> loader_return();
 *   4. loader_return() (osfmk/arm64/loader_return.c) does what the end of every run does -- the other processors off, the
 *      storage's requests done, the GPU, the DSPs, the modems, the OTG boost, NFC and USB quiet -- and then, with
 *      hakios_lowbatt_off set, PSCI SYSTEM_OFF (osfmk/arm64/psci_smp.c psci_smp_system_off()); SYSTEM_RESET if the
 *      firmware refuses it; the loader as before if it refuses both.
 * Bounded: a second thread waits lowbatt_force_s= (60 s; reboot_kernel()'s own waits for processes alone can add up to
 * 26 s). If the system is still up then, the data volume is synced and the flash flushed (hakios_var_save_on_return(),
 * bounded by var_save_ms=) and loader_return() is called from that thread -- the way out the loader's "stop" takes --
 * with the same end.
 *
 * lowbatt_off=0: all the same, but the end is the loader as before (no SYSTEM_OFF): the whole log stays fetchable over
 * USB once a cable is plugged in again. For the first boots.
 * lowbatt_test=1 (with lowbatt=1): from 60 s after boot (lowbatt_test=N with N >= 2: from N s) every reading counts as
 * 0 % and 100 mV under the threshold. The charger is still as read: with a cable in nothing fires. For trying the whole
 * way on a charged phone with the cable out.
 * sysctl kern.hakios.lowbatt: -1 not looked at yet, 0 off, 1 armed, 2 shutting down.
 */
#include <stdarg.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/reboot.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern int reboot_kernel(int howto, char *message);    /* bsd/kern/kern_shutdown.c */
extern void loader_return(void);                       /* osfmk/arm64/loader_return.c */
extern void loader_log_line(const char *line);
extern void hakios_var_save_on_return(void);           /* bsd/dev/hakios.ufs.c */
extern int alioth_panel_power(bool on);                /* bsd/dev/alioth_dsi.c */
extern void thread_set_thread_name(thread_t thread, const char *name);

#define LOWBATT_SOC_READS       2               /* readings in a row at 0 % */
#define LOWBATT_MV              3400            /* lowbatt_mv= */
#define LOWBATT_MV_LEAST        3000
#define LOWBATT_MV_MOST         3800
#define LOWBATT_MV_SANE         2500            /* under it: a failed read */
#define LOWBATT_READS           3               /* lowbatt_reads= */
#define LOWBATT_READS_MOST      30
#define LOWBATT_FORCE_S         60              /* lowbatt_force_s= */
#define LOWBATT_FORCE_S_LEAST   10
#define LOWBATT_FORCE_S_MOST    600
#define LOWBATT_TEST_S          60              /* lowbatt_test=1 */
#define LOWBATT_TEST_S_MOST     86400

enum { LOWBATT_OFF, LOWBATT_ARMED, LOWBATT_SHUTTING };

static int lowbatt_state = -1;                  /* -1: the boot-args not read yet */
static int lowbatt_mv = LOWBATT_MV;
static uint32_t lowbatt_reads = LOWBATT_READS, lowbatt_force_s = LOWBATT_FORCE_S;
static uint32_t lowbatt_test_s;                 /* 0: no test */
static bool lowbatt_power_off = true;           /* lowbatt_off=0: false */
static bool lowbatt_test_said;
static uint32_t lowbatt_soc_zero, lowbatt_volt_low;     /* readings in a row */
static char lowbatt_why[128];

/* read by loader_return(): 1 = the end is the power off, not the loader */
extern volatile int hakios_lowbatt_off;
volatile int hakios_lowbatt_off;

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, lowbatt, CTLFLAG_RD | CTLFLAG_LOCKED, &lowbatt_state, 0,
    "the low-battery shutdown (lowbatt=1): -1 not looked at yet, 0 off, 1 armed, 2 shutting down");

/* the console and the loader's log (a kernel printf alone does not reach the latter); thread context only */
static void lowbatt_say(const char *format, ...) __printflike(1, 2);

static void
lowbatt_say(const char *format, ...)
{
	char line[320];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	printf("%s", line);
}

static void
lowbatt_setup(void)
{
	uint32_t on = 0, value;

	lowbatt_state = LOWBATT_OFF;
	if (!PE_parse_boot_argn("lowbatt", &on, sizeof(on)) || on == 0) {
		return;
	}
	if (PE_parse_boot_argn("lowbatt_mv", &value, sizeof(value))) {
		if (value >= LOWBATT_MV_LEAST && value <= LOWBATT_MV_MOST) {
			lowbatt_mv = (int)value;
		} else {
			lowbatt_say("lowbatt: lowbatt_mv=%u is not within %d..%d: %d\n", value, LOWBATT_MV_LEAST, LOWBATT_MV_MOST,
			    lowbatt_mv);
		}
	}
	if (PE_parse_boot_argn("lowbatt_reads", &value, sizeof(value))) {
		if (value >= 1 && value <= LOWBATT_READS_MOST) {
			lowbatt_reads = value;
		} else {
			lowbatt_say("lowbatt: lowbatt_reads=%u is not within 1..%d: %u\n", value, LOWBATT_READS_MOST, lowbatt_reads);
		}
	}
	if (PE_parse_boot_argn("lowbatt_force_s", &value, sizeof(value))) {
		if (value >= LOWBATT_FORCE_S_LEAST && value <= LOWBATT_FORCE_S_MOST) {
			lowbatt_force_s = value;
		} else {
			lowbatt_say("lowbatt: lowbatt_force_s=%u is not within %d..%d: %u\n", value, LOWBATT_FORCE_S_LEAST,
			    LOWBATT_FORCE_S_MOST, lowbatt_force_s);
		}
	}
	if (PE_parse_boot_argn("lowbatt_off", &value, sizeof(value)) && value == 0) {
		lowbatt_power_off = false;
	}
	if (PE_parse_boot_argn("lowbatt_test", &value, sizeof(value)) && value != 0) {
		lowbatt_test_s = value == 1 ? LOWBATT_TEST_S : value > LOWBATT_TEST_S_MOST ? LOWBATT_TEST_S_MOST : value;
	}
	lowbatt_state = LOWBATT_ARMED;
	lowbatt_say("lowbatt: on: with no charger, the gauge at 0 %% in %d readings in a row (a minute apart) or under %d mV "
	    "in %u, shuts the system down cleanly, then %s; forced after %u s\n", LOWBATT_SOC_READS, lowbatt_mv, lowbatt_reads,
	    lowbatt_power_off ? "the power off (PSCI SYSTEM_OFF)" : "back to the loader (lowbatt_off=0)", lowbatt_force_s);
	if (lowbatt_test_s != 0) {
		lowbatt_say("lowbatt: lowbatt_test: from %u s after boot every reading counts as 0 %% and %d mV; the charger as "
		    "read (a cable in: nothing fires)\n", lowbatt_test_s, lowbatt_mv - 100);
	}
}

/* One reading, a minute after the last: the counts, and why the shutdown is due (NULL: it is not). */
static const char *
lowbatt_count(int soc, int mv, int present, int charger)
{
	if (charger != 0 || !present) {
		/* a charger there or not read, a battery the gauge says is missing: nothing counts, both counts start again */
		lowbatt_soc_zero = lowbatt_volt_low = 0;
		return NULL;
	}
	lowbatt_soc_zero = soc == 0 ? lowbatt_soc_zero + 1 : 0;
	lowbatt_volt_low = mv >= LOWBATT_MV_SANE && mv < lowbatt_mv ? lowbatt_volt_low + 1 : 0;
	if (lowbatt_soc_zero >= LOWBATT_SOC_READS) {
		snprintf(lowbatt_why, sizeof(lowbatt_why), "the gauge said 0 %% in %u readings in a row", lowbatt_soc_zero);
		return lowbatt_why;
	}
	if (lowbatt_volt_low >= lowbatt_reads) {
		snprintf(lowbatt_why, sizeof(lowbatt_why), "the voltage was under %d mV in %u readings in a row", lowbatt_mv,
		    lowbatt_volt_low);
		return lowbatt_why;
	}
	return NULL;
}

/* the shutdown itself: the panel off, then the system's halt (which ends in loader_return()) */
static void
lowbatt_shutdown(__unused void *parameter, __unused wait_result_t result)
{
	static char message[] = "low battery";
	int answer;

	answer = alioth_panel_power(false);
	lowbatt_say("lowbatt: the panel off (%d); the system asked to shut down: reboot_kernel(RB_HALT) -- processes ended, "
	    "file systems synced and unmounted\n", answer);
	answer = reboot_kernel(RB_HALT, message);
	/* (only when a shutdown was under way already, EBUSY: that one ends the same way, and the guard bounds it too) */
	lowbatt_say("lowbatt: reboot_kernel() came back (%d): a shutdown is under way already\n", answer);
}

/* the bound: still up lowbatt_force_s after the start, the data volume synced (bounded) and the way out forced */
static void
lowbatt_guard(__unused void *parameter, __unused wait_result_t result)
{
	delay_for_interval(lowbatt_force_s * 1000, NSEC_PER_MSEC);
	lowbatt_say("lowbatt: the system is still up %u s after the shutdown began: the data volume synced (at most "
	    "var_save_ms) and the way out forced\n", lowbatt_force_s);
	hakios_var_save_on_return();
	loader_return();
	lowbatt_say("lowbatt: loader_return() came back: no loader listens\n");
}

static void
lowbatt_begin(const char *why, int soc, int mv)
{
	thread_t thread;

	if (!os_atomic_cmpxchg(&lowbatt_state, LOWBATT_ARMED, LOWBATT_SHUTTING, relaxed)) {
		return;
	}
	lowbatt_say("lowbatt: LOW BATTERY, no charger: %s (now %d %%, %d mV): a clean shutdown -- the panel off, processes "
	    "ended, file systems synced and unmounted, then %s; forced after %u s\n", why, soc, mv,
	    lowbatt_power_off ? "the power off (PSCI SYSTEM_OFF)" : "back to the loader (lowbatt_off=0)", lowbatt_force_s);
	if (lowbatt_power_off) {
		hakios_lowbatt_off = 1;
	}
	if (kernel_thread_start(lowbatt_guard, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "lowbatt:guard");
		thread_deallocate(thread);
	} else {
		lowbatt_say("lowbatt: no thread for the guard: the shutdown is not bounded\n");
	}
	if (kernel_thread_start(lowbatt_shutdown, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "lowbatt:shutdown");
		thread_deallocate(thread);
	} else {
		lowbatt_say("lowbatt: no thread for the shutdown: the battery's thread asks for it\n");
		lowbatt_shutdown(NULL, 0);
	}
}

/*
 * A reading of the battery's thread (bsd/dev/hakios.battery.c), a minute after the last: SOC in per cent, the voltage in
 * mV (0 when it was not read), whether the gauge sees a battery, the charger (1 there, 0 not there, -1 not read).
 */
void hakios_lowbatt_reading(int soc, int mv, int present, int charger);

void
hakios_lowbatt_reading(int soc, int mv, int present, int charger)
{
	bool counting = lowbatt_soc_zero != 0 || lowbatt_volt_low != 0;
	const char *why;
	uint64_t now_ns;

	if (lowbatt_state < 0) {
		lowbatt_setup();
	}
	if (lowbatt_state != LOWBATT_ARMED) {
		return;
	}
	if (lowbatt_test_s != 0) {
		absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
		if (now_ns >= (uint64_t)lowbatt_test_s * NSEC_PER_SEC) {
			if (!lowbatt_test_said) {
				lowbatt_test_said = true;
				lowbatt_say("lowbatt: lowbatt_test: %llu s after boot: from now on 0 %% and %d mV (read: %d %%, %d mV, "
				    "charger %d)\n", (unsigned long long)(now_ns / NSEC_PER_SEC), lowbatt_mv - 100, soc, mv, charger);
			}
			soc = 0;
			mv = lowbatt_mv - 100;
		}
	}
	why = lowbatt_count(soc, mv, present, charger);
	if (why != NULL) {
		lowbatt_begin(why, soc, mv);
	} else if (lowbatt_soc_zero != 0 || lowbatt_volt_low != 0) {
		lowbatt_say("lowbatt: %d %%, %d mV, no charger: %u of %d readings at 0 %%, %u of %u under %d mV\n", soc, mv,
		    lowbatt_soc_zero, LOWBATT_SOC_READS, lowbatt_volt_low, lowbatt_reads, lowbatt_mv);
	} else if (counting) {
		lowbatt_say("lowbatt: %s: the counts start again\n", charger > 0 ? "a charger" : charger < 0 ?
		    "the charger not read" : !present ? "no battery read" : "a reading that is not low");
	}
}
