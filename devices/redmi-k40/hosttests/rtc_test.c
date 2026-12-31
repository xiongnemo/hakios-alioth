/* Boot with the actual gauge and RTC sources. Model only the observer's
 * command, status and data registers. Check every locked transfer, including
 * the APID selected in the presence of unrelated PMIC peripherals. */
#include "fakekernel.h"
static uint64_t asleep_ns;
uint64_t ml_get_hwclock(void) { return mach_absolute_time() + asleep_ns; }
/* The fake kernel normally combines printf and the retained loader log.
 * Simulate a long run whose kernel message buffer has rolled over. */
#undef printf
#define printf(...) ((void)0)
/* Retain the registration's actual storage pointer in this test. */
#undef SYSCTL_INT
#define SYSCTL_INT(parent, nbr, name, access, ptr, val, descr) \
	static int *const node_##name __attribute__((unused)) = (ptr)
#include "bsd/dev/hakios.battery.c"

static bool on_alioth = true;
bool hakios_board_is_alioth(void) { return on_alioth; }
bool alioth_panel_is_asleep(void) { return false; }
void HakiosBatteryReport(const void *state, unsigned size) { (void)state; (void)size; }
void hakios_lowbatt_reading(int soc, int mv, int present, int charger)
{
	(void)soc; (void)mv; (void)present; (void)charger;
}

static uint32_t core[0x1100 / 4], observer[0x10000 / 4];
static unsigned channel = 2, step, fail_at = 99;
static uint32_t fail_status;
static bool held;
static const uint32_t commands[] = {
	0x08000041, 0x08000460, 0x08000483, 0x08000480, 0x08000483, 0x08000480
};
static uint32_t data[] = { 0x0107, 0x80, 0x12345678, 0x78, 0x12345700, 0 };

void
hakios_spmi_lock(void)
{
	CHECK(!held && step < 6, "one request at a time; request %u", step);
	held = true;
	uint32_t *r = observer + channel * (0x80 / 4);
	r[0] = 0;
	r[0x08 / 4] = step == fail_at ? fail_status : 1;
	r[0x18 / 4] = step < 6 ? data[step] : 0;
}

void
hakios_spmi_unlock(void)
{
	uint32_t *r = observer + channel * (0x80 / 4);
	CHECK(held && step < 6 && r[0] == commands[step], "request %u got %#x", step, r[0]);
	for (unsigned i = 0; i < sizeof(observer) / 4; ++i) {
		if (&observer[i] != r && &observer[i] != r + 2 && &observer[i] != r + 6)
			CHECK(observer[i] == 0, "unexpected write to observer + %#x", 4 * i);
	}
	held = false;
	++step;
}

static void
setup(void)
{
	boot_args = "rtc_offset=1 battery=0";
	fake_now_ns = 5000000000ULL;
	fake_read_step_ns = 1000;
	fake_io_region(0x0c440000, core, sizeof(core));
	fake_io_region(0x0e600000, observer, sizeof(observer));
	core[0] = 0x50000000;
	core[1] = 512;
	core[0x900 / 4] = 0x160 << 8; /* wrong slave */
	core[0x900 / 4 + 1] = 0x061 << 8; /* alarm */
	core[0x900 / 4 + channel] = 0x060 << 8;
}

static void
expect(uint32_t want, unsigned n)
{
	uint32_t output = 0;
	struct sysctl_req req = { .oldptr = &output, .oldlen = sizeof(output) };
	int rc = sysctl_alioth_rtc_seconds(NULL, NULL, 0, &req);
	CHECK(rc == (want ? 0 : step == 4 && data[2] == 0 ? ERANGE : ENXIO), "sysctl returned %d", rc);
	CHECK(output == want && req.oldidx == (want ? 4 : 0), "expected %u, got %u", want, output);
	CHECK(!held && step == n, "lock %d requests %u, expected %u", held, step, n);
}

static void
check_state(int want)
{
	int value = -1;
	struct sysctl_req req = { .oldptr = &value, .oldlen = sizeof(value) };
	CHECK(sysctl_handle_int(NULL, node_rtc_state, 0, &req) == 0 && req.oldidx == sizeof(value) &&
	    value == want, "RTC state expected %d, got %d", want, value);
}

static void
boot(unsigned n, uint32_t want)
{
	uint32_t old[sizeof(core) / 4];
	memcpy(old, core, sizeof(core));
	check_state(0);
	hakios_battery_init();
	CHECK(memcmp(core, old, sizeof(core)) == 0, "no arbiter configuration writes");
	fake_read_step_ns = 0;
	bool requested = strstr(boot_args, "rtc_offset=1") != NULL;
	int state = !requested || !on_alioth ? 0 : want ? 3 : n ? 2 : 1;
	check_state(state);
	CHECK(log_count("rtc: ") == (unsigned)requested, "one retained RTC result per opt-in");
	if (requested) {
		const char *why = !on_alioth ? "board" : want ? "seconds" :
		    n ? "no running count" : "no unambiguous";
		const char *labels[] = { "state=0", "state=1", "state=2", "state=3" };
		CHECK(logged(labels[state]), "log disagrees with sysctl");
		CHECK(logged(why), "missing retained RTC reason: %s", why);
	}
	expect(want, n);
}

static void
normal(void)
{
	setup();
	boot(4, 0x12345678);
	CHECK(!fake_nstarted, "battery=0, no gauge thread");
	fake_now_ns += 2999999999ULL;
	expect(0x1234567a, 4);
	++fake_now_ns;
	expect(0x1234567b, 4);
	fake_now_ns = 0;
	expect(0, 4);
	check_state(3); /* boot result retained even after loss of live ticks */
}

static void
wake(void)
{
	setup();
	boot(4, 0x12345678);
	fake_now_ns += 2 * NSEC_PER_SEC;
	asleep_ns = 300 * NSEC_PER_SEC; /* no progress on mach_absolute_time while asleep */
	expect(0x12345678 + 302, 4);
}

static void last_channel(void) { channel = 511; setup(); boot_args = "rtc_offset=1"; boot(4, 0x12345678); CHECK(fake_nstarted == 1, "gauge"); }
static void default_off(void) { setup(); boot_args = ""; boot(0, 0); CHECK(!batt_core && !batt_observer && fake_nstarted == 1, "no RTC maps, gauge unchanged"); }
static void bad_option(void) { setup(); boot_args = "rtc_offset=2 battery=0"; boot(0, 0); CHECK(!batt_core && !batt_observer, "no RTC maps"); }
static void disabled(void) { setup(); boot_args = "rtc_offset=0"; boot(0, 0); CHECK(!batt_core && !batt_observer && fake_nstarted == 1, "no RTC maps, gauge unchanged"); }
static void other_board(void) { setup(); on_alioth = false; boot(0, 0); CHECK(!batt_core && !batt_observer, "no maps"); }
static void unmapped(void) { boot_args = "rtc_offset=1 battery=0"; boot(0, 0); }
static void bad_version(void) { setup(); core[0] = 0x70000000; boot(0, 0); }
static void bad_channels(void) { setup(); core[1] = 513; boot(0, 0); }
static void absent(void) { setup(); core[1] = 2; boot(0, 0); }
static void ambiguous(void) { setup(); core[0x900 / 4 + 3] = 0x060 << 8; boot(0, 0); }
static void wrong_type(void) { setup(); data[0] = 0x0106; boot(1, 0); }
static void alarm(void) { setup(); data[0] = 0x0307; boot(1, 0); }
static void stopped(void) { setup(); data[1] = 0x7f; boot(2, 0); }
static void carry(void) { setup(); data[2] = 0x123457ff; data[3] = 0; boot(6, 0x12345700); }
static void second_carry(void) { setup(); data[2] = data[4] = 0xff; data[3] = 0; boot(6, 0); }
static void denied(void) { setup(); fail_at = 0; fail_status = 5; boot(1, 0); }
static void failed(void) { setup(); fail_at = 1; fail_status = 3; boot(2, 0); }
static void dropped(void) { setup(); fail_at = 2; fail_status = 9; boot(3, 0); }
static void timeout(void) { setup(); fail_at = 3; boot(4, 0); CHECK(fake_now_ns < 5002100000ULL, "bounded wait"); }
static void reread_fails(void) { setup(); data[3] = 0; fail_at = 4; boot(5, 0); }
static void zero(void) { setup(); data[2] = 0; boot(4, 0); }
static void wraps(void) { setup(); data[2] = 0xffffff01; boot(4, 0xffffff01); fake_now_ns += 255 * NSEC_PER_SEC; expect(0, 4); }

#define CASE(f) { #f, f }
static const struct fake_scenario scenarios[] = {
	CASE(normal), CASE(wake), CASE(last_channel), CASE(default_off), CASE(bad_option), CASE(disabled), CASE(other_board), CASE(unmapped),
	CASE(bad_version), CASE(bad_channels), CASE(absent), CASE(ambiguous), CASE(wrong_type),
	CASE(alarm), CASE(stopped), CASE(carry), CASE(second_carry), CASE(denied), CASE(failed),
	CASE(dropped), CASE(timeout), CASE(reread_fails), CASE(zero), CASE(wraps)
};
FAKE_MAIN(scenarios)
