/*
 * The side and volume keys (bsd/dev/umi_keys.c), compiled as committed, against a model of the PMIC arbiter's observer
 * channel: a read command written into a peripheral's window is answered at the barrier that follows the write (the
 * driver's "dsb osh" becomes a call of the model), with the register's value, an error status, or no answer at all.
 * The keys' thread runs here on the test's own thread: each wait moves the clock to the wait's deadline (20 ms) and
 * lets the scenario change the keys and the PMIC's answers.
 *
 * keys_let_go=1 (W8, 12-06): a key held while its peripheral (PON for power and volume down, GPIO6 for volume up) fails
 * to answer for a second is let go (UP), and pressed anew if it is still held when the reads come back. And the
 * system's sleep's halves: the reads the sleeping boot processor makes, the press that woke it.
 *
 *   umi_keys_test SCENARIO     (no argument: the list)
 */
#include "fakekernel.h"
#include <sys/hakios.input.h>
#include <sys/hakios.board.h>

/* ---- the arbiter's three blocks, as the driver maps them ---------------------------------------------------------- */

static uint8_t arb_core_mem[0x2000] __attribute__((aligned(16)));
static uint8_t arb_cnfg_mem[0x1000] __attribute__((aligned(16)));
static uint8_t observer_mem[0x10000] __attribute__((aligned(16)));

enum { PON, GPIO6, USBIN, PERIPHERALS };
static const uint16_t apid_of[PERIPHERALS] = { 2, 5, 7 };      /* the channels the arbiter has them on */
static const uint16_t ppid_of[PERIPHERALS] = { 0x008, 0x0c5, 0x213 };

/* the peripherals' registers (by the low byte of their address) and how they answer */
static uint8_t pon_rt;                  /* bit 0 power, bit 1 volume down */
static uint8_t gpio_rt = 1;             /* bit 0: the line is high, volume up NOT pressed */
static uint8_t usbin_rt;                /* bit 4: VBUS from outside */
enum { ANSWERS, ERROR_STATUS, NO_ANSWER };
static int answer[PERIPHERALS];
static unsigned reads[PERIPHERALS], bad_commands;

static void
put32(uint8_t *memory, uint32_t offset, uint32_t value)
{
	memcpy(memory + offset, &value, sizeof(value));
}

static uint32_t
get32(uint8_t *memory, uint32_t offset)
{
	uint32_t value;

	memcpy(&value, memory + offset, sizeof(value));
	return value;
}

static uint8_t
register_value(int peripheral, uint8_t address)
{
	switch (peripheral) {
	case PON: return address == 0x10 ? pon_rt : 0;
	case GPIO6:
		switch (address) {
		case 0x10: return gpio_rt;
		case 0x40: return 0x00;         /* MODE: digital input */
		case 0x46: return 0x80;         /* ENABLE */
		case 0x05: return 0x10;         /* SUBTYPE: a GPIO of the kind the driver knows */
		}
		return 0;
	case USBIN: return address == 0x10 ? usbin_rt : 0;
	}
	return 0;
}

/* after every barrier of the driver's: a read command in a window is answered (and the command word taken away) */
static void
model_barrier(void)
{
	for (int p = 0; p < PERIPHERALS; p++) {
		uint32_t window = 0x80u * apid_of[p], command = get32(observer_mem, window + 0x00);

		if (command == 0) {
			continue;
		}
		put32(observer_mem, window + 0x00, 0);
		if ((command & ~0xff0u) != (1u << 27)) {
			bad_commands++;         /* anything but an extended read of one byte */
			continue;
		}
		reads[p]++;
		switch (answer[p]) {
		case ANSWERS:
			put32(observer_mem, window + 0x18, register_value(p, (uint8_t)(command >> 4)));
			put32(observer_mem, window + 0x08, 0x1);
			break;
		case ERROR_STATUS:
			put32(observer_mem, window + 0x08, 0x1 | 0x2);
			break;
		case NO_ANSWER:
			put32(observer_mem, window + 0x08, 0);
			break;
		}
	}
}

/* the driver's asm barriers ("dmb oshld", "dsb osh", "dmb oshst") become empty asm and a call of the model */
#define volatile(...)   ("" ::: "memory"); model_barrier()
#include "bsd/dev/umi_keys.c"
#undef volatile

/* ---- what the driver calls ------------------------------------------------------------------------------------------- */

static int spmi_depth, spmi_bad;
void hakios_spmi_lock(void) { spmi_bad += spmi_depth != 0; spmi_depth++; }
void hakios_spmi_unlock(void) { spmi_depth--; spmi_bad += spmi_depth != 0; }
bool hakios_board_kona_name(const void *board, unsigned size) { (void)board; (void)size; return true; }
bool alioth_panel_is_asleep(void) { return false; }

#define EVENTS 64
static struct { uint64_t ms; uint32_t type, button; } events[EVENTS];
static unsigned nevents;
static uint64_t start_ns;

void
hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	(void)x; (void)y;
	if (nevents < EVENTS) {
		events[nevents].ms = (fake_now_ns - start_ns) / NSEC_PER_MSEC;
		events[nevents].type = type;
		events[nevents++].button = finger;
	}
}

/* ---- the scenarios' frame -------------------------------------------------------------------------------------------- */

static void (*script)(uint64_t ms);     /* called before every look, with the time since the thread began */
static uint64_t script_end_ms;
static jmp_buf thread_end;

static void
each_wait(void)
{
	uint64_t ms = (fake_now_ns - start_ns) / NSEC_PER_MSEC;

	CHECK(spmi_depth == 0, "the bus's lock held across a wait");
	if (ms >= script_end_ms) {
		longjmp(thread_end, 1);
	}
	script(ms);
}

/* the arbiter as the phone's (v5, 16 channels, the three peripherals on theirs), the driver started with ARGS */
static void
start(const char *args)
{
	boot_args = args;
	put32(arb_core_mem, 0x000, 0x50000000);         /* ARB_VERSION */
	put32(arb_core_mem, 0x004, 16);                 /* ARB_FEATURES: channels */
	for (int p = 0; p < PERIPHERALS; p++) {
		put32(arb_core_mem, 0x900 + 4 * apid_of[p], (uint32_t)ppid_of[p] << 8);
	}
	fake_io_region(0x0c440000, arb_core_mem, sizeof(arb_core_mem));
	fake_io_region(0x0c40a000, arb_cnfg_mem, sizeof(arb_cnfg_mem));
	fake_io_region(0x0e600000, observer_mem, sizeof(observer_mem));
	fake_dt_set("/chosen", "hakios-board", "alioth", 7);
	fake_read_step_ns = 10 * NSEC_PER_USEC;         /* (a spin on the clock always ends) */
	umi_keys_init();
	CHECK(keys_ready && fake_nstarted == 1 && fake_started[0] == keys_thread, "the keys' thread started");
	CHECK(pon_apid == apid_of[PON] && gpio_apid == apid_of[GPIO6] && usbin_apid == apid_of[USBIN], "channels %u %u %u",
	    pon_apid, gpio_apid, usbin_apid);
}

/* the keys' thread, from its first look until the script's end */
static void
run(void (*each)(uint64_t ms), uint64_t end_ms)
{
	script = each;
	script_end_ms = end_ms;
	fake_block_hook = each_wait;
	start_ns = fake_now_ns;
	each(0);
	if (setjmp(thread_end) == 0) {
		keys_thread(NULL, 0);
	}
	fake_block_hook = NULL;
	CHECK(spmi_bad == 0 && bad_commands == 0, "the bus's lock nested or unbalanced %d times; %u commands that are not reads",
	    spmi_bad, bad_commands);
}

static bool
event(unsigned i, uint32_t type, uint32_t button, uint64_t from_ms, uint64_t to_ms)
{
	return i < nevents && events[i].type == type && events[i].button == button && events[i].ms >= from_ms &&
	       events[i].ms <= to_ms;
}

static void
show_events(void)
{
	for (unsigned i = 0; i < nevents; i++) {
		fprintf(stderr, "  event %u: %s %u at %llu ms\n", i, events[i].type == HAKIOS_BUTTON_DOWN ? "DOWN" : "UP",
		    events[i].button, (unsigned long long)events[i].ms);
	}
}

/* ---- keys_let_go ----------------------------------------------------------------------------------------------------- */

/* power pressed at 0.2 s; PON silent (an error status) from 1.0 s to 3.0 s with the key still held; released at 3.5 s */
static void
power_held_while_pon_fails(uint64_t ms)
{
	pon_rt = ms >= 200 && ms < 3500 ? 1 : 0;
	answer[PON] = ms >= 1000 && ms < 3000 ? ERROR_STATUS : ANSWERS;
}

static void
held_power_let_go_after_a_second(void)
{
	start("umi_keys=1 keys_let_go=1");
	run(power_held_while_pon_fails, 4000);
	CHECK(nevents == 4, "%u events, not 4", nevents);
	CHECK(event(0, HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_LOCK, 200, 230), "pressed at 0.2 s");
	CHECK(event(1, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 2000, 2050), "let go a second after the reads began to fail");
	CHECK(event(2, HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_LOCK, 3000, 3030), "pressed anew once PON answers, still held");
	CHECK(event(3, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 3500, 3530), "released");
	CHECK(logged("UMI keys: power let go: PON has not answered for 1000 ms (keys_let_go=1)"), "said why");
	if (fake_failures) {
		show_events();
	}
}

/* the default (no keys_let_go): held for as long as PON is silent, as before */
static void
without_keys_let_go_held_as_before(void)
{
	start("umi_keys=1");
	run(power_held_while_pon_fails, 4000);
	CHECK(nevents == 2 && event(0, HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_LOCK, 200, 230) &&
	    event(1, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 3500, 3530), "pressed and released, nothing between");
	CHECK(!logged("let go"), "nothing let go");
	if (fake_failures) {
		show_events();
	}
}

/* failures shorter than a second, one after the other, are not added up */
static void
short_failures(uint64_t ms)
{
	pon_rt = ms >= 200 && ms < 3500 ? 1 : 0;
	answer[PON] = (ms >= 1000 && ms < 1900) || (ms >= 1940 && ms < 2840) ? ERROR_STATUS : ANSWERS;
}

static void
short_failures_let_nothing_go(void)
{
	start("umi_keys=1 keys_let_go=1");
	run(short_failures, 4000);
	CHECK(nevents == 2 && event(1, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 3500, 3530), "only the press and the release");
	if (fake_failures) {
		show_events();
	}
}

/* volume up (GPIO6) and power held; GPIO6 silent: only volume up is let go, power stays held */
static void
gpio_fails_with_two_keys_held(uint64_t ms)
{
	pon_rt = ms >= 100 && ms < 3500 ? 1 : 0;
	gpio_rt = ms >= 200 && ms < 3500 ? 0 : 1;
	answer[GPIO6] = ms >= 1000 && ms < 3000 ? ERROR_STATUS : ANSWERS;
}

static void
volume_up_alone_let_go(void)
{
	start("umi_keys=1 keys_let_go=1");
	run(gpio_fails_with_two_keys_held, 3200);
	CHECK(nevents == 4, "%u events, not 4", nevents);
	CHECK(event(0, HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_LOCK, 100, 130) && event(1, HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_VOLUME_UP, 200, 230),
	    "both pressed");
	CHECK(event(2, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_VOLUME_UP, 2000, 2050), "volume up let go");
	CHECK(event(3, HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_VOLUME_UP, 3000, 3030), "and pressed anew");
	CHECK(logged("volume-up let go: GPIO6") && !logged("power let go"), "power not let go");
	if (fake_failures) {
		show_events();
	}
}

/* a PMIC that does not answer at all (each read waits out its 2 ms) is a failure too */
static void
power_held_pon_silent(uint64_t ms)
{
	pon_rt = ms >= 200 ? 1 : 0;
	answer[PON] = ms >= 1000 ? NO_ANSWER : ANSWERS;
}

static void
no_answer_counts_as_failure(void)
{
	start("umi_keys=1 keys_let_go=1");
	run(power_held_pon_silent, 2500);
	CHECK(nevents == 2 && event(1, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 2000, 2060), "let go after a second of no answer");
	if (fake_failures) {
		show_events();
	}
}

/* released while PON was silent: let go once, and no second UP when it answers again */
static void
released_while_silent(uint64_t ms)
{
	pon_rt = ms >= 200 && ms < 2500 ? 1 : 0;
	answer[PON] = ms >= 1000 && ms < 3000 ? ERROR_STATUS : ANSWERS;
}

static void
released_while_silent_one_up(void)
{
	start("umi_keys=1 keys_let_go=1");
	run(released_while_silent, 4000);
	CHECK(nevents == 2 && event(1, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 2000, 2050), "one UP, the let-go");
	if (fake_failures) {
		show_events();
	}
}

/* ---- the system's sleep's halves --------------------------------------------------------------------------------------- */

/* the press that woke the system, over by the time the thread runs: reported as a press, once */
static uint64_t woke_at_ms = 1000, held_until_ms;
static bool woke_said;

static void
woken_by_a_press(uint64_t ms)
{
	if (ms >= woke_at_ms && !woke_said) {
		woke_said = true;               /* (psci_smp.c sets it once, on the wake) */
		umi_keys_woke = true;
	}
	pon_rt = ms >= woke_at_ms && ms < held_until_ms ? 1 : 0;
}

static void
wake_press_reported_once(void)
{
	start("umi_keys=1");
	held_until_ms = 0;                              /* released before the thread looked */
	run(woken_by_a_press, 2000);
	CHECK(nevents == 2 && event(0, HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_LOCK, 1000, 1030) &&
	    event(1, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 1000, 1030), "DOWN and UP at once");
	CHECK(!umi_keys_woke, "the flag taken");
	CHECK(logged("power pressed to wake the system (released before it was awake)"), "said");
	if (fake_failures) {
		show_events();
	}
}

static void
wake_press_still_held_once(void)
{
	start("umi_keys=1");
	held_until_ms = 1500;                           /* still held: the looks report it, once */
	run(woken_by_a_press, 2000);
	CHECK(nevents == 2 && event(0, HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_LOCK, 1000, 1030) &&
	    event(1, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 1500, 1530), "one press, one release");
	if (fake_failures) {
		show_events();
	}
}

/* what the sleeping boot processor reads: the power key and VBUS, 1 / 0 / -1 (no answer), and -1 without the driver */
static void
sleep_reads(void)
{
	CHECK(umi_keys_sleep_power() == -1 && umi_keys_sleep_vbus() == -1 && !umi_keys_sleep_ready(), "nothing before the driver");
	start("umi_keys=1");
	CHECK(umi_keys_sleep_ready(), "ready");
	pon_rt = 1;
	CHECK(umi_keys_sleep_power() == 1, "down");
	pon_rt = 2;                                     /* volume down is not the power key */
	CHECK(umi_keys_sleep_power() == 0, "up");
	answer[PON] = ERROR_STATUS;
	CHECK(umi_keys_sleep_power() == -1, "no answer");
	usbin_rt = 0x10;
	CHECK(umi_keys_sleep_vbus() == 1, "VBUS");
	usbin_rt = 0xef;
	CHECK(umi_keys_sleep_vbus() == 0, "no VBUS (bit 4 alone)");
	answer[USBIN] = NO_ANSWER;
	CHECK(umi_keys_sleep_vbus() == -1, "not known");
	CHECK(spmi_depth == 0 && spmi_bad == 0, "the bus's lock given back");
}

static const struct fake_scenario scenarios[] = {
	{ "held_power_let_go_after_a_second", held_power_let_go_after_a_second },
	{ "without_keys_let_go_held_as_before", without_keys_let_go_held_as_before },
	{ "short_failures_let_nothing_go", short_failures_let_nothing_go },
	{ "volume_up_alone_let_go", volume_up_alone_let_go },
	{ "no_answer_counts_as_failure", no_answer_counts_as_failure },
	{ "released_while_silent_one_up", released_while_silent_one_up },
	{ "wake_press_reported_once", wake_press_reported_once },
	{ "wake_press_still_held_once", wake_press_still_held_once },
	{ "sleep_reads", sleep_reads },
};
FAKE_MAIN(scenarios)
