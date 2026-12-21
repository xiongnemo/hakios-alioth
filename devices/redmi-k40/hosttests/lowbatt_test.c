/*
 * The low-battery shutdown (bsd/dev/hakios.lowbatt.c, boot-arg lowbatt=1, branch w18-lowbatt 2026-12-18), compiled as
 * committed. The gauge's readings are handed in as bsd/dev/hakios.battery.c hands them -- SOC, mV, battery seen,
 * charger (1 / 0 / -1 not read) -- a minute apart: the test moves the clock a minute before each one. What the shutdown
 * calls (the panel, reboot_kernel(), the data volume's sync, loader_return()) is noted here in order, with the power-off
 * flag loader_return() goes by as it was at that moment; its two threads are run by hand.
 *
 *   lowbatt_test SCENARIO     (no argument: the list)
 */
#include "fakekernel.h"
#include "bsd/dev/hakios.lowbatt.c"

/* ---- what hakios.lowbatt.c calls, noted in order ---------------------------------------------------------------- */

#define CALLS 32
static const char *calls[CALLS];
static int flag_at[CALLS];                      /* hakios_lowbatt_off at that call */
static uint64_t time_at[CALLS];
static unsigned ncalls;
static int reboot_howto = -1, reboot_answer;

static void
note(const char *what)
{
	if (ncalls < CALLS) {
		flag_at[ncalls] = hakios_lowbatt_off;
		time_at[ncalls] = fake_now_ns;
		calls[ncalls++] = what;
	}
}

int
reboot_kernel(int howto, char *message)
{
	(void)message;
	note("reboot_kernel");
	reboot_howto = howto;
	return reboot_answer;
}

int alioth_panel_power(bool on) { note(on ? "panel_on" : "panel_off"); return 0; }
void hakios_var_save_on_return(void) { note("var_save"); }
void loader_return(void) { note("loader_return"); }

/* the position of a call among the noted ones, or -1 */
static int
call(const char *what)
{
	for (unsigned i = 0; i < ncalls; i++) {
		if (strcmp(calls[i], what) == 0) {
			return (int)i;
		}
	}
	return -1;
}

/* ---- the readings ------------------------------------------------------------------------------------------------- */

#define MINUTE  (60 * NSEC_PER_SEC)

static void
reading(int soc, int mv, int present, int charger)
{
	fake_now_ns += MINUTE;
	hakios_lowbatt_reading(soc, mv, present, charger);
}

static void
readings(unsigned n, int soc, int mv, int present, int charger)
{
	for (unsigned i = 0; i < n; i++) {
		reading(soc, mv, present, charger);
	}
}

/* the shutdown began: its two threads were started (and nothing else) */
static bool
fired(void)
{
	return fake_nstarted != 0;
}

static void
run_thread(thread_continue_t fn)
{
	for (unsigned i = 0; i < fake_nstarted; i++) {
		if (fake_started[i] == fn) {
			fn(NULL, 0);
			return;
		}
	}
	CHECK(false, "no such thread was started");
}

/* fired, once: the guard and the shutdown started, the line said */
static void
check_fired(const char *why)
{
	CHECK(fired(), "the shutdown did not begin");
	CHECK(fake_nstarted == 2 && fake_started[0] == lowbatt_guard && fake_started[1] == lowbatt_shutdown,
	    "%u threads started, not the guard and the shutdown", fake_nstarted);
	CHECK(logged("lowbatt: LOW BATTERY, no charger: "), "the line that says why");
	CHECK(logged(why), "the reason said: %s", why);
	CHECK(lowbatt_state == LOWBATT_SHUTTING, "state %d", lowbatt_state);
}

static void
check_not_fired(const char *after)
{
	CHECK(!fired() && ncalls == 0 && hakios_lowbatt_off == 0 && !logged("LOW BATTERY"), "fired after %s", after);
}

/* ---- off unless asked for ----------------------------------------------------------------------------------------- */

/* no boot-arg, lowbatt=0, or the test switch alone: an hour at 0 % and 3.0 V with no charger does nothing */
static void
off_by_default(void)
{
	readings(60, 0, 3000, 1, 0);
	check_not_fired("an hour flat with no boot-arg");
	CHECK(lowbatt_state == LOWBATT_OFF && !logged("lowbatt: on"), "state %d", lowbatt_state);
}

static void
off_with_lowbatt_0(void)
{
	boot_args = "lowbatt=0 lowbatt_mv=3800 lowbatt_reads=1";
	readings(60, 0, 3000, 1, 0);
	check_not_fired("an hour flat with lowbatt=0");
}

static void
test_switch_alone_does_nothing(void)
{
	boot_args = "lowbatt_test=1";
	readings(60, 0, 3000, 1, 0);
	check_not_fired("lowbatt_test=1 without lowbatt=1");
}

/* ---- the trigger ------------------------------------------------------------------------------------------------- */

/* no charger, the gauge at 0 % twice in a row (a minute apart): the shutdown, after the second reading and not before */
static void
soc_zero_twice_fires(void)
{
	boot_args = "lowbatt=1";
	readings(3, 1, 3620, 1, 0);
	reading(0, 3614, 1, 0);
	check_not_fired("one reading at 0 %");
	CHECK(logged("1 of 2 readings at 0 %"), "the count said");
	reading(0, 3611, 1, 0);
	check_fired("the gauge said 0 % in 2 readings in a row (now 0 %, 3611 mV)");
	CHECK(hakios_lowbatt_off == 1, "the power off asked of loader_return() (%d)", hakios_lowbatt_off);
	CHECK(ncalls == 0, "the battery's thread itself called %s", ncalls ? calls[0] : "-");
}

/* the shutdown's thread: the panel off, then the halt (RB_HALT, not a restart), the power-off flag set by then */
static void
shutdown_panel_then_halt(void)
{
	boot_args = "lowbatt=1";
	readings(2, 0, 3600, 1, 0);
	check_fired("the gauge said 0 %");
	run_thread(lowbatt_shutdown);
	CHECK(call("panel_off") == 0 && call("reboot_kernel") == 1 && ncalls == 2, "calls: %s, %s",
	    ncalls > 0 ? calls[0] : "-", ncalls > 1 ? calls[1] : "-");
	CHECK(reboot_howto == RB_HALT, "reboot_kernel(%#x), not RB_HALT", reboot_howto);
	CHECK(call("reboot_kernel") >= 0 && flag_at[call("reboot_kernel")] == 1, "the flag not set by the halt");
	CHECK(call("loader_return") < 0 && call("var_save") < 0, "the shutdown thread went the guard's way");
}

/* a charger there, or not read: never, however long at 0 % and 3.0 V */
static void
charger_present_never(void)
{
	boot_args = "lowbatt=1";
	readings(120, 0, 3000, 1, 1);
	check_not_fired("two hours flat on a charger");
	readings(120, 0, 3000, 1, -1);
	check_not_fired("two hours flat with the charger not read");
	CHECK(lowbatt_soc_zero == 0 && lowbatt_volt_low == 0, "counted %u / %u", lowbatt_soc_zero, lowbatt_volt_low);
}

/* a charger between two low readings starts the counts again: the next run of readings counts from 1 */
static void
charger_starts_the_counts_again(void)
{
	boot_args = "lowbatt=1";
	reading(0, 3600, 1, 0);
	reading(0, 3600, 1, 1);
	CHECK(logged("lowbatt: a charger: the counts start again"), "said");
	reading(0, 3600, 1, 0);
	check_not_fired("0 %, charger, 0 %");
	reading(50, 3300, 1, 0);
	reading(50, 3300, 1, -1);
	CHECK(logged("lowbatt: the charger not read: the counts start again"), "said");
	reading(50, 3300, 1, 0);
	reading(50, 3300, 1, 0);
	check_not_fired("3.3 V, the charger not read, 3.3 V twice");
	reading(50, 3300, 1, 0);
	check_fired("the voltage was under 3400 mV in 3 readings in a row");
}

/* one bad reading at a time never fires: 0 % or 3.3 V between good readings, for three hours */
static void
single_bad_read_does_not_fire(void)
{
	boot_args = "lowbatt=1";
	for (unsigned i = 0; i < 90; i++) {
		reading(40, 3700, 1, 0);
		reading(i % 2 ? 0 : 40, i % 2 ? 3700 : 3300, 1, 0);
	}
	check_not_fired("single low readings");
	for (unsigned i = 0; i < 60; i++) {
		reading(40, 3700, 1, 0);
		reading(40, 3300, 1, 0);
		reading(40, 3300, 1, 0);       /* two in a row: still under the three */
	}
	check_not_fired("two low voltages in a row");
}

/* under lowbatt_mv (3400) three times in a row: fires at the third; 3400 itself is not under */
static void
voltage_reads(void)
{
	boot_args = "lowbatt=1";
	readings(60, 20, 3400, 1, 0);
	check_not_fired("an hour at 3400 mV");
	reading(20, 3399, 1, 0);
	reading(20, 3399, 1, 0);
	check_not_fired("two readings under 3400 mV");
	CHECK(logged("2 of 3 under 3400 mV"), "the count said");
	reading(20, 3399, 1, 0);
	check_fired("the voltage was under 3400 mV in 3 readings in a row (now 20 %, 3399 mV)");
}

/* lowbatt_mv= and lowbatt_reads= */
static void
voltage_tunables(void)
{
	boot_args = "lowbatt=1 lowbatt_mv=3500 lowbatt_reads=5";
	readings(4, 30, 3450, 1, 0);
	check_not_fired("four readings under 3500 mV");
	reading(30, 3450, 1, 0);
	check_fired("the voltage was under 3500 mV in 5 readings in a row");
}

/* values out of their ranges are said and the defaults kept */
static void
tunables_out_of_range(void)
{
	boot_args = "lowbatt=1 lowbatt_mv=5000 lowbatt_reads=0 lowbatt_force_s=5";
	readings(10, 30, 3450, 1, 0);
	check_not_fired("3450 mV with lowbatt_mv=5000 (taken as 3400)");
	CHECK(logged("lowbatt_mv=5000 is not within 3000..3800: 3400"), "lowbatt_mv said");
	CHECK(logged("lowbatt_reads=0 is not within 1..30: 3"), "lowbatt_reads said");
	CHECK(logged("lowbatt_force_s=5 is not within 10..600: 60"), "lowbatt_force_s said");
	readings(2, 30, 3399, 1, 0);
	check_not_fired("two under 3400 mV (lowbatt_reads=0 taken as 3)");
	reading(30, 3399, 1, 0);
	check_fired("under 3400 mV in 3 readings");
}

/* a voltage the gauge thread did not read (0) or cannot be (under 2500 mV) is never low; 2500 is */
static void
failed_voltage_never_low(void)
{
	boot_args = "lowbatt=1 lowbatt_reads=1";
	readings(30, 50, 0, 1, 0);
	readings(30, 50, -1, 1, 0);
	readings(30, 50, 2499, 1, 0);
	check_not_fired("voltages of 0, -1 and 2499 mV");
	reading(50, 2500, 1, 0);
	check_fired("under 3400 mV in 1 readings");
}

/* a battery the gauge says is missing counts nothing (its SOC register reads 0 then) */
static void
no_battery_counts_nothing(void)
{
	boot_args = "lowbatt=1";
	readings(60, 0, 0, 0, 0);
	readings(60, 0, 3000, 0, 0);
	check_not_fired("an hour with no battery seen");
}

/* once: more low readings after the start start nothing more */
static void
fires_once(void)
{
	boot_args = "lowbatt=1";
	readings(2, 0, 3500, 1, 0);
	check_fired("0 % in 2 readings");
	readings(30, 0, 3000, 1, 0);
	CHECK(fake_nstarted == 2, "%u threads started", fake_nstarted);
	CHECK(log_count("lowbatt: LOW BATTERY") == 2, "said %u times (the console and the loader's log: 2)",
	    log_count("lowbatt: LOW BATTERY"));
}

/* ---- the test switch --------------------------------------------------------------------------------------------- */

/* lowbatt_test=1: real readings before 60 s after boot, low ones from then on; fires at the second of those */
static void
test_switch_after_a_minute(void)
{
	boot_args = "lowbatt=1 lowbatt_test=1";
	fake_now_ns = 5 * NSEC_PER_SEC;
	hakios_lowbatt_reading(80, 4100, 1, 0);
	fake_now_ns = 59 * NSEC_PER_SEC;
	hakios_lowbatt_reading(80, 4100, 1, 0);
	check_not_fired("readings before 60 s");
	CHECK(lowbatt_soc_zero == 0 && lowbatt_volt_low == 0, "real readings counted");
	fake_now_ns = 60 * NSEC_PER_SEC;
	hakios_lowbatt_reading(80, 4100, 1, 0);
	CHECK(logged("lowbatt: lowbatt_test: 60 s after boot: from now on 0 % and 3300 mV"), "said");
	check_not_fired("one pretended reading");
	fake_now_ns = 120 * NSEC_PER_SEC;
	hakios_lowbatt_reading(80, 4100, 1, 0);
	check_fired("the gauge said 0 % in 2 readings in a row (now 0 %, 3300 mV)");
}

/* lowbatt_test=1 with the cable in: never (the charger is not pretended); out: fires two readings later */
static void
test_switch_cable_in(void)
{
	boot_args = "lowbatt=1 lowbatt_test=1";
	fake_now_ns = 0;
	readings(30, 100, 4350, 1, 1);
	check_not_fired("30 minutes of the test with the cable in");
	reading(100, 4300, 1, 0);
	check_not_fired("the first reading with the cable out");
	reading(100, 4300, 1, 0);
	check_fired("the gauge said 0 % in 2 readings in a row");
}

/* lowbatt_test=N (N >= 2): from N s */
static void
test_switch_seconds(void)
{
	boot_args = "lowbatt=1 lowbatt_test=300";
	fake_now_ns = 0;
	readings(4, 90, 4000, 1, 0);           /* at 60 .. 240 s */
	check_not_fired("readings before 300 s");
	CHECK(lowbatt_soc_zero == 0, "counted before 300 s");
	readings(2, 90, 4000, 1, 0);           /* at 300, 360 s */
	check_fired("0 % in 2 readings");
}

/* ---- the bound and the end ---------------------------------------------------------------------------------------- */

/* the guard: 60 s after the start, the data volume synced, then loader_return() -- with the power-off flag set */
static void
guard_forces_after_60_s(void)
{
	uint64_t start;

	boot_args = "lowbatt=1";
	readings(2, 0, 3600, 1, 0);
	check_fired("0 % in 2 readings");
	start = fake_now_ns;
	run_thread(lowbatt_guard);
	CHECK(call("var_save") == 0 && call("loader_return") == 1, "calls: %s, %s", ncalls > 0 ? calls[0] : "-",
	    ncalls > 1 ? calls[1] : "-");
	CHECK(ncalls > 0 && time_at[0] - start == 60 * NSEC_PER_SEC, "forced after %llu ms, not 60 s",
	    ncalls ? (unsigned long long)((time_at[0] - start) / NSEC_PER_MSEC) : 0ull);
	CHECK(ncalls > 1 && flag_at[1] == 1, "loader_return() without the power-off flag");
	CHECK(logged("still up 60 s after the shutdown began"), "said");
}

static void
guard_tunable(void)
{
	uint64_t start;

	boot_args = "lowbatt=1 lowbatt_force_s=20";
	readings(2, 0, 3600, 1, 0);
	start = fake_now_ns;
	run_thread(lowbatt_guard);
	CHECK(ncalls > 0 && time_at[0] - start == 20 * NSEC_PER_SEC, "forced after %llu ms, not 20 s",
	    ncalls ? (unsigned long long)((time_at[0] - start) / NSEC_PER_MSEC) : 0ull);
}

/* lowbatt_off=0: the same steps, the end in the loader (no power-off flag, for the halt nor for the guard) */
static void
lowbatt_off_0_ends_in_the_loader(void)
{
	boot_args = "lowbatt=1 lowbatt_off=0";
	readings(2, 0, 3600, 1, 0);
	check_fired("0 % in 2 readings");
	CHECK(logged("then back to the loader (lowbatt_off=0)"), "said");
	CHECK(hakios_lowbatt_off == 0, "the power-off flag set");
	run_thread(lowbatt_shutdown);
	run_thread(lowbatt_guard);
	CHECK(call("panel_off") == 0 && call("reboot_kernel") == 1 && call("var_save") == 2 && call("loader_return") == 3,
	    "the steps");
	CHECK(reboot_howto == RB_HALT && flag_at[1] == 0 && flag_at[3] == 0, "halt %#x, flags %d %d", reboot_howto, flag_at[1],
	    flag_at[3]);
}

/* a shutdown under way already (reboot_kernel() says EBUSY): said, and the flag stays for that one's end */
static void
a_shutdown_under_way(void)
{
	boot_args = "lowbatt=1";
	reboot_answer = 16;
	readings(2, 0, 3600, 1, 0);
	run_thread(lowbatt_shutdown);
	CHECK(logged("reboot_kernel() came back (16)"), "said");
	CHECK(hakios_lowbatt_off == 1, "the flag taken back");
}

static const struct fake_scenario scenarios[] = {
	{ "off_by_default", off_by_default },
	{ "off_with_lowbatt_0", off_with_lowbatt_0 },
	{ "test_switch_alone_does_nothing", test_switch_alone_does_nothing },
	{ "soc_zero_twice_fires", soc_zero_twice_fires },
	{ "shutdown_panel_then_halt", shutdown_panel_then_halt },
	{ "charger_present_never", charger_present_never },
	{ "charger_starts_the_counts_again", charger_starts_the_counts_again },
	{ "single_bad_read_does_not_fire", single_bad_read_does_not_fire },
	{ "voltage_reads", voltage_reads },
	{ "voltage_tunables", voltage_tunables },
	{ "tunables_out_of_range", tunables_out_of_range },
	{ "failed_voltage_never_low", failed_voltage_never_low },
	{ "no_battery_counts_nothing", no_battery_counts_nothing },
	{ "fires_once", fires_once },
	{ "test_switch_after_a_minute", test_switch_after_a_minute },
	{ "test_switch_cable_in", test_switch_cable_in },
	{ "test_switch_seconds", test_switch_seconds },
	{ "guard_forces_after_60_s", guard_forces_after_60_s },
	{ "guard_tunable", guard_tunable },
	{ "lowbatt_off_0_ends_in_the_loader", lowbatt_off_0_ends_in_the_loader },
	{ "a_shutdown_under_way", a_shutdown_under_way },
};
FAKE_MAIN(scenarios)
