/*
 * battery_time=1 (iokit/Kernel/hakios.battery.cpp battery_times(), 97e0f564, 12-06): minutes to empty / to full as
 * Darwin's power source says them (TimeRemaining, AvgTimeToEmpty, AvgTimeToFull), from the gauge's charge and the
 * current averaged over about a minute. The file is compiled as committed, whole, as C++ against a small fake of IOKit
 * (fakekernel/fakeiokit.h): the readings go in through HakiosBatteryReport() as bsd/dev/hakios.battery.c hands them
 * over, the clock is the test's, and the keys are read back from the power source's properties.
 *
 *   battery_time_test SCENARIO     (no argument: the list)
 */
#include "fakeiokit.h"

OSBoolean *const kOSBooleanTrue = new OSBoolean(true);
OSBoolean *const kOSBooleanFalse = new OSBoolean(false);
static IOService *platform_service = new IOService;
IOService *IOService::getPlatform() { return platform_service; }

#include "iokit/Kernel/hakios.battery.cpp"

/* ---- readings ---------------------------------------------------------------------------------------------------------- */

static uint64_t base_ns = 3600 * NSEC_PER_SEC;

/* one reading at T seconds: the current in mA (its sign as the gauge gives it), the charger, the status, the charges */
static void
reading(double t, int ma, bool external = false, int status = 2, int charge_mah = 3000, int full_mah = 4500)
{
	struct hakios_battery_state b;

	memset(&b, 0, sizeof(b));
	b.size = sizeof(b);
	b.percent_hundredths = 6600;
	b.voltage_uv = 3900000;
	b.current_ua = ma * 1000;
	b.temperature_hundredths = 3000;
	b.present = 1;
	b.external = external;
	b.status = status;
	b.charge_uah = charge_mah * 1000;
	b.full_uah = full_mah * 1000;
	b.design_uah = 4520000;
	b.cycles = 100;
	fake_now_ns = base_ns + (uint64_t)(t * 1e9);
	HakiosBatteryReport(&b, sizeof(b));
}

/* a key's number, -1 when the key is not there */
static long long
key(const char *name)
{
	OSNumber *n = battery != NULL ? (OSNumber *)battery->getProperty(name) : NULL;

	return n != NULL ? (long long)n->unsigned64BitValue() : -1;
}

static bool
none(void)
{
	return key("TimeRemaining") == -1 && key("AvgTimeToEmpty") == -1 && key("AvgTimeToFull") == -1;
}

/* to empty: TimeRemaining and AvgTimeToEmpty MIN, AvgTimeToFull "not known" (65535) */
static bool
to_empty(long long min)
{
	return key("TimeRemaining") == min && key("AvgTimeToEmpty") == min && key("AvgTimeToFull") == 65535;
}

static bool
to_full(long long min)
{
	return key("TimeRemaining") == min && key("AvgTimeToFull") == min && key("AvgTimeToEmpty") == 65535;
}

#define SHOW() fprintf(stderr, "  TimeRemaining %lld AvgTimeToEmpty %lld AvgTimeToFull %lld\n", key("TimeRemaining"), \
	key("AvgTimeToEmpty"), key("AvgTimeToFull"))

/* ---- the scenarios ----------------------------------------------------------------------------------------------------- */

/* without the boot-arg: never a key, however long */
static void
off_by_default(void)
{
	boot_args = "";
	for (int t = 0; t <= 300; t += 10) {
		reading(t, -400);
		CHECK(none(), "at %d s", t);
	}
	CHECK(battery != NULL && key("CurrentCapacity") == 66, "the power source itself is there");
}

/* nothing in the first half minute of an average; then 3000 mAh at 400 mA: 450 minutes to empty */
static void
nothing_in_the_first_30_s(void)
{
	boot_args = "battery_time=1";
	static const double early[] = { 0.0, 10.0, 20.0, 29.0 };

	for (double t : early) {
		reading(t, -400);
		CHECK(none(), "something at %.0f s", t);
	}
	reading(30, -400);
	CHECK(to_empty(450), "at 30 s");
	if (fake_failures) SHOW();
}

/* under 20 mA (an average that small is no basis), no charge known: nothing; 20 mA is enough */
static void
under_20_ma_nothing(void)
{
	boot_args = "battery_time=1";
	for (int t = 0; t <= 120; t += 10) {
		reading(t, -19);
	}
	CHECK(none(), "at 19 mA");
}

static void
twenty_ma_is_enough(void)
{
	boot_args = "battery_time=1";
	for (int t = 0; t <= 60; t += 10) {
		reading(t, -20);
	}
	CHECK(to_empty(9000), "3000 mAh at 20 mA");
	if (fake_failures) SHOW();
}

static void
no_charge_nothing(void)
{
	boot_args = "battery_time=1";
	for (int t = 0; t <= 60; t += 10) {
		reading(t, -400, false, 2, 0);
	}
	CHECK(none(), "no charge known");
	reading(70, -400, false, 2, 3000);
	CHECK(to_empty(450), "the charge known again");
}

/* more than 65534 minutes is not said */
static void
too_long_not_said(void)
{
	boot_args = "battery_time=1";
	for (int t = 0; t <= 60; t += 10) {
		reading(t, -20, false, 2, 30000);
	}
	CHECK(none(), "90000 minutes");
}

/*
 * Which way by charging, never by the current's sign: a gauge that says +400 mA while the battery empties still gives
 * time to empty; charging at -1500 mA gives time to full ((4500 - 3000) mAh at 1500 mA: 60); on the charger but not
 * charging (full): nothing.
 */
static void
direction_by_charging_not_sign(void)
{
	boot_args = "battery_time=1";
	for (int t = 0; t <= 30; t += 10) {
		reading(t, +400);
	}
	CHECK(to_empty(450), "discharging with the current's sign the other way");
	if (fake_failures) SHOW();
	for (int t = 40; t <= 70; t += 10) {
		reading(t, -1500, true, 1);
	}
	CHECK(to_full(60), "charging with a negative current");
	if (fake_failures) SHOW();
	reading(80, -1500, true, 4);
	CHECK(none(), "on the charger, full");
}

/* the average is of the current's size: readings whose sign flips do not cancel out */
static void
sign_flips_do_not_cancel(void)
{
	boot_args = "battery_time=1";
	for (int t = 0; t <= 60; t += 10) {
		reading(t, t % 20 ? -400 : 400);
	}
	CHECK(to_empty(450), "flipping signs");
	if (fake_failures) SHOW();
}

/* a charger in: a new average (nothing for 30 s, then the new current alone); out: again */
static void
charger_change_restarts(void)
{
	boot_args = "battery_time=1";
	for (int t = 0; t <= 120; t += 10) {
		reading(t, -400);
	}
	CHECK(to_empty(450), "discharging");
	for (int t = 130; t <= 150; t += 10) {
		reading(t, 2000, true, 1);
		CHECK(none(), "at %d s, %d s after the charger came", t, t - 130);
	}
	reading(160, 2000, true, 1);
	CHECK(to_full(45), "(4500 - 3000) mAh at 2000 mA alone, not mixed with the 400 before");
	if (fake_failures) SHOW();
	for (int t = 200; t <= 220; t += 10) {
		reading(t, -400);
		CHECK(none(), "at %d s, after the charger went", t);
	}
	reading(230, -400);
	CHECK(to_empty(450), "the new average");
}

/*
 * About a minute: each reading weighs by the time it stood for (dt / 60 s, at most all of it). At a step from 1000 to
 * 400 mA, the first reading 10 s on moves the average a sixth of the way (900 mA: 200 minutes); after 5 minutes it is
 * the new current within 2 %; a reading after a gap of 90 s is the average alone; one 2 s on weighs 2/60.
 */
static void
average_over_a_minute(void);

/*
 * (12-07) The average must reach the current it settles at: kept in whole mA it stopped within 60000 / 10000 = 6 mA of
 * it at 10 s readings (25 then 15 mA stuck at 20 and showed 9000 minutes under 20 mA; 1000 then 400 mA ended at 405).
 */
static void
no_dead_band(void)
{
	boot_args = "battery_time=1";
	for (int t = 0; t <= 120; t += 10) {
		reading(t, -25);
	}
	for (int t = 130; t <= 730; t += 10) {
		reading(t, -15);
	}
	CHECK(key("TimeRemaining") < 0, "15 mA for ten minutes: under 20 mA, nothing said (%lld)", key("TimeRemaining"));
	for (int t = 740; t <= 860; t += 10) {
		reading(t, -1000);
	}
	for (int t = 870; t <= 1470; t += 10) {
		reading(t, -400);
	}
	CHECK(key("TimeRemaining") == 450, "400 mA for ten minutes: 3000 mAh / 400 mA = 450 minutes exactly (%lld)",
	    key("TimeRemaining"));
}

static void
average_over_a_minute(void)
{
	boot_args = "battery_time=1";
	for (int t = 0; t <= 120; t += 10) {
		reading(t, -1000);
	}
	CHECK(to_empty(180), "3000 mAh at 1000 mA");
	reading(130, -400);
	CHECK(to_empty(200), "a sixth of the way: 900 mA");
	if (fake_failures) SHOW();
	for (int t = 140; t <= 180; t += 10) {
		reading(t, -400);
	}
	/* six readings, a minute, of 400 mA: 400 + 600 x (5/6)^6 = 601 mA, 299.5 minutes */
	CHECK(key("TimeRemaining") >= 295 && key("TimeRemaining") <= 305, "a minute after the step: two thirds of the way (%lld)",
	    key("TimeRemaining"));
	for (int t = 190; t <= 430; t += 10) {
		reading(t, -400);
	}
	CHECK(key("TimeRemaining") >= 441 && key("TimeRemaining") <= 450, "after 5 minutes: 450 within 2 %% (%lld)",
	    key("TimeRemaining"));
	reading(520, -800);
	CHECK(to_empty(225), "a reading 90 s on: the average alone (800 mA)");
	if (fake_failures) SHOW();
	reading(522, -200);
	CHECK(to_empty(230), "2 s at 200 mA: 800 - 600 x 2/60 = 780 mA");
	if (fake_failures) SHOW();
}

/* a clock that steps back: a new average */
static void
clock_back_restarts(void)
{
	boot_args = "battery_time=1";
	for (int t = 0; t <= 60; t += 10) {
		reading(t, -400);
	}
	CHECK(to_empty(450), "before");
	reading(50, -400);
	CHECK(none(), "the clock stepped back");
	reading(80, -400);
	CHECK(to_empty(450), "30 s later");
}

static const struct fake_scenario scenarios[] = {
	{ "off_by_default", off_by_default },
	{ "nothing_in_the_first_30_s", nothing_in_the_first_30_s },
	{ "under_20_ma_nothing", under_20_ma_nothing },
	{ "twenty_ma_is_enough", twenty_ma_is_enough },
	{ "no_charge_nothing", no_charge_nothing },
	{ "too_long_not_said", too_long_not_said },
	{ "direction_by_charging_not_sign", direction_by_charging_not_sign },
	{ "sign_flips_do_not_cancel", sign_flips_do_not_cancel },
	{ "charger_change_restarts", charger_change_restarts },
	{ "average_over_a_minute", average_over_a_minute },
	{ "no_dead_band", no_dead_band },
	{ "clock_back_restarts", clock_back_restarts },
};
FAKE_MAIN(scenarios)
