/*
 * The memory's vote by demand with the display on (bsd/dev/hakios.cpufreq.c, boot-arg ddr_demand=1, 2026-12-16; after
 * lingchenma/hackios-xnu-kernel-umi 32ca205, the Mi 10 port), compiled as committed (the whole file), against a model
 * of what it reads and writes: the command database the boot loader left (MC0, SH0, ACV), RPMh's command slot set 0
 * (status idle, and an answer to every request unless a scenario takes it away), the EPSS block (cpufreq_sleep_test's),
 * and umi_rpmh_bcm_vote() for the display's own votes (hakios_screen_power()), each one noted.
 *
 *   ddr_demand_test SCENARIO     (no argument: the list)
 */
#include "fakekernel.h"

/* ---- what the driver calls besides the fake kernel -------------------------------------------------------------------- */

typedef int lck_mtx_t;
lck_mtx_t hakios_rsc_lock;                      /* hakios.wifi.c's */
void (*psci_sleep_clock_hook)(bool asleep);     /* osfmk/arm64/psci_smp.c's */
vm_offset_t hakios_board_addr(const char *name, vm_offset_t dflt) { (void)name; return dflt; }
uint32_t hakios_board_number(const char *name, uint32_t dflt) { (void)name; return dflt; }
size_t hakios_kthreads_text(char *buf, size_t size) { (void)buf; (void)size; return 0; }
void psci_idle_start(void) {}
size_t psci_idle_text(char *buf, size_t size) { (void)buf; (void)size; return 0; }
size_t hakios_psci_probe_text(char *buf, size_t size) { (void)buf; (void)size; return 0; }
bool ml_cpu_idle_time(int cpu_id, uint64_t *idle) { (void)cpu_id; *idle = 0; return false; }
volatile bool hakios_gov_napping;                /* (hakios.input.c's: the governor's, not run here) */
volatile uint64_t hakios_input_at;

/* the display's votes through umi_rpmh (hakios_screen_power()): noted, and answered with umi_error */
static struct { char res[8]; unsigned x, y; } umi_votes[16];
static unsigned umi_count;
static int umi_error;

int
umi_rpmh_bcm_vote(const char *res, unsigned vote_x, unsigned vote_y)
{
	if (umi_count < sizeof(umi_votes) / sizeof(umi_votes[0])) {
		snprintf(umi_votes[umi_count].res, sizeof(umi_votes[0].res), "%s", res);
		umi_votes[umi_count].x = vote_x;
		umi_votes[umi_count++].y = vote_y;
	}
	return umi_error;
}

typedef struct { uint32_t phys_id, l2_access_penalty; } ml_topology_cpu_t;
typedef struct { unsigned int num_cpus; ml_topology_cpu_t cpus[MAX_CPUS]; } ml_topology_info_t;
static ml_topology_info_t topology;
static const ml_topology_info_t *ml_get_topology_info(void) { return &topology; }

#include "bsd/dev/hakios.cpufreq.c"

/* ---- the hardware ----------------------------------------------------------------------------------------------------- */

#define EPSS            0x18591000ull
#define CMD_DB          0x80860000ull
#define RSC             0x18220000ull
#define MC0             0x50000u
#define SH0             0x50010u
#define ACV             0x50020u
#define TCS0(reg)       (0xd00u + (reg))
#define CMD_ADDR(c)     TCS0(0x34u + 20u * (c))
#define CMD_DATA(c)     TCS0(0x38u + 20u * (c))
#define VOTE(x)         (0x60000000u | ((uint32_t)(x) & 0x3fff) << 14 | ((uint32_t)(x) & 0x3fff))
#define UNTOUCHED       0xdeadbeefu

static uint8_t epss_mem[3 * 0x1000] __attribute__((aligned(64)));
static uint8_t cmd_db_mem[0x20000] __attribute__((aligned(64)));
static uint8_t rsc_mem[0x10000] __attribute__((aligned(64)));

static void
put32(uint8_t *mem, uint32_t offset, uint32_t value)
{
	memcpy(mem + offset, &value, sizeof(value));
}

static uint32_t
rsc(uint32_t offset)
{
	uint32_t value;

	memcpy(&value, rsc_mem + offset, sizeof(value));
	return value;
}

/* each EPSS group's table (300 MHz, then multiples of 19.2 MHz, the last row repeated) */
static void
epss(void)
{
	static const uint32_t rows[3] = { 16, 20, 21 };

	for (uint32_t d = 0; d < 3; d++) {
		for (uint32_t row = 0; row < 40; row++) {
			uint32_t r = row < rows[d] ? row : rows[d] - 1;

			put32(epss_mem, d * 0x1000 + 0x100 + 4 * row, r == 0 ? 0 : (1u << 30) | (16 + 5 * r));
		}
		put32(epss_mem, d * 0x1000 + 0x20, 16 + 5 * (rows[d] - 1));
	}
	fake_io_region(EPSS, epss_mem, sizeof(epss_mem));
}

/* the command database: its header (magic db 30 03 0c), one slave of bus clock managers with MC0, SH0 and ACV */
static void
cmd_db(void)
{
	static const struct { const char *id; uint32_t address; } bcm[3] = { { "MC0", MC0 }, { "SH0", SH0 }, { "ACV", ACV } };
	const uint32_t data = 144;                      /* the header's size: entries from here */

	cmd_db_mem[4] = 0xdb, cmd_db_mem[5] = 0x30, cmd_db_mem[6] = 0x03, cmd_db_mem[7] = 0x0c;
	/* slave 0: id 5 (BCM), header_offset 0, data_offset 0x100, count 3 */
	cmd_db_mem[8] = 5, cmd_db_mem[14] = 3, cmd_db_mem[12] = 0x00, cmd_db_mem[13] = 0x01;
	for (unsigned i = 0; i < 3; i++) {
		memcpy(cmd_db_mem + data + 24 * i, bcm[i].id, strlen(bcm[i].id));
		put32(cmd_db_mem, data + 24 * i + 16, bcm[i].address);
	}
	fake_io_region(CMD_DB, cmd_db_mem, sizeof(cmd_db_mem));
}

/* RPMh's command slot set 0: idle, and done at once (`answers`) or never */
static void
rsc_answers(bool answers)
{
	put32(rsc_mem, TCS0(0x18), 1);
	put32(rsc_mem, TCS0(0x04), answers ? 1 : 0);
}

/* the three commands' addresses and data marked, so that a request shows */
static void
mark(void)
{
	for (unsigned c = 0; c < 3; c++) {
		put32(rsc_mem, CMD_ADDR(c), UNTOUCHED);
		put32(rsc_mem, CMD_DATA(c), UNTOUCHED);
	}
}

/* since mark(): a request of MC0 and SH0 at `vote`, and nothing in the third command */
static bool
voted(uint32_t vote)
{
	return rsc(CMD_ADDR(0)) == MC0 && rsc(CMD_DATA(0)) == VOTE(vote) && rsc(CMD_ADDR(1)) == SH0 &&
	       rsc(CMD_DATA(1)) == VOTE(vote) && rsc(CMD_ADDR(2)) == UNTOUCHED && rsc(CMD_DATA(2)) == UNTOUCHED;
}

static bool
nothing_voted(void)
{
	return rsc(CMD_DATA(0)) == UNTOUCHED && rsc(CMD_DATA(1)) == UNTOUCHED;
}

static void
start(const char *args)
{
	topology.num_cpus = 7;
	for (unsigned i = 0; i < 7; i++) {
		topology.cpus[i].phys_id = i == 0 ? 0x700 : i << 8;
	}
	epss();
	cmd_db();
	fake_io_region(RSC, rsc_mem, sizeof(rsc_mem));
	rsc_answers(true);
	boot_args = args;
	hakios_cpufreq_init();
}

static int
sysctl_write(int (*handler)SYSCTL_HANDLER_ARGS, int value)
{
	struct sysctl_req req = { 0 };
	int old = -1;

	req.oldptr = &old;
	req.oldlen = sizeof(old);
	req.newptr = &value;
	req.newlen = sizeof(value);
	return handler(NULL, NULL, 0, &req);
}

static int
sysctl_read(int (*handler)SYSCTL_HANDLER_ARGS)
{
	struct sysctl_req req = { 0 };
	int value = -1;

	req.oldptr = &value;
	req.oldlen = sizeof(value);
	(void)handler(NULL, NULL, 0, &req);
	return value;
}

static void
ms(uint64_t n)
{
	fake_now_ns += n * NSEC_PER_MSEC;
}

static const uint32_t idle[3] = { 10, 20, 30 };

/* ---- the scenarios ---------------------------------------------------------------------------------------------------- */

/* without the boot-arg: the boot's vote as before, nothing ever written by the demand's paths, the display's votes as before */
static void
off_by_default(void)
{
	start("cpufreq=1 cpugov=1");
	CHECK(rsc(CMD_ADDR(0)) == MC0 && rsc(CMD_DATA(0)) == VOTE(16383) && rsc(CMD_ADDR(2)) == ACV, "the boot's vote");
	CHECK(ddr_on_demand == 0 && !logged("ddr_demand"), "said or on");
	mark();
	ms(10000);
	ddr_cpu_look(idle, false);
	ddr_cpu_look((const uint32_t[3]) { 100, 100, 100 }, true);
	hakios_ddr_busy();
	ddr_update();
	CHECK(nothing_voted(), "a vote without the boot-arg");
	hakios_screen_power(false);
	hakios_screen_power(true);
	CHECK(umi_count == 4 && strcmp(umi_votes[0].res, "MC0") == 0 && umi_votes[0].x == 1024 && umi_votes[1].x == 1024 &&
	    strcmp(umi_votes[3].res, "SH0") == 0 && umi_votes[2].x == 16383 && umi_votes[3].x == 16383, "the display's votes: %u",
	    umi_count);
	ms(10000);
	ddr_update();
	CHECK(nothing_voted(), "a vote without the boot-arg after the display came on");
	CHECK(sysctl_read(ddr_demand_sysctl) == 0 && sysctl_read(ddr_vote_sysctl) == 0, "the sysctls");
	CHECK(!logged("ddr_demand") && fake_locks_held == 0, "said, or a lock held: %d", fake_locks_held);
}

/* on: the full vote for ddr_hold_ms after the start, then ddr_low (MC0 and SH0 in one request) */
static void
lowers_after_the_hold(void)
{
	start("cpufreq=1 cpugov=1 ddr_demand=1");
	CHECK(ddr_on_demand == 1 && logged("ddr_demand: on (boot-arg)") && logged("32ca205"), "not on");
	CHECK(ddr_current == 16383 && sysctl_read(ddr_vote_sysctl) == 16383, "the books: %u", ddr_current);
	mark();
	ms(1990);
	ddr_cpu_look(idle, false);
	CHECK(nothing_voted(), "lowered before the hold was over");
	ms(20);
	ddr_cpu_look(idle, false);
	CHECK(voted(1024), "not lowered: %#x %#x", rsc(CMD_DATA(0)), rsc(CMD_DATA(1)));
	CHECK(ddr_current == 1024 && sysctl_read(ddr_vote_sysctl) == 1024, "the books: %u", ddr_current);
	CHECK(logged("ddr_demand: memory vote 16383 -> 1024 (idle)"), "not said");
	mark();
	ms(60000);
	ddr_cpu_look(idle, false);
	CHECK(nothing_voted(), "voted again with nothing changed");
	CHECK(fake_locks_held == 0, "a lock held: %d", fake_locks_held);
}

/* a busy GPU raises it at once; the hold starts again from the last busy look */
static void
gpu_raises_at_once(void)
{
	start("cpufreq=1 cpugov=1 ddr_demand=1");
	ms(2100);
	ddr_update();
	CHECK(ddr_current == 1024, "not lowered");
	mark();
	hakios_ddr_busy();
	CHECK(voted(16383), "the GPU's look did not raise it at once");
	CHECK(logged("16383 (busy)") && ddr_busy_gpu == 1, "not said or not counted");
	mark();
	ms(1000);
	hakios_ddr_busy();                              /* (busy again: no vote, the hold from here) */
	CHECK(nothing_voted(), "voted again while at the full vote");
	ms(1990);
	ddr_update();
	CHECK(nothing_voted(), "lowered before the hold from the last busy look");
	ms(20);
	ddr_update();
	CHECK(voted(1024), "not lowered after the hold");
	CHECK(fake_locks_held == 0, "a lock held: %d", fake_locks_held);
}

/* the CPU governor's look: a group's busiest core from ddr_cpu_pct (70) on, or a touch; a group not raised does not count */
static void
cpu_look_thresholds(void)
{
	start("cpufreq=1 cpugov=1 ddr_demand=1");
	ms(2100);
	ddr_cpu_look(idle, false);
	CHECK(ddr_current == 1024, "not lowered");
	mark();
	ddr_cpu_look((const uint32_t[3]) { 69, 69, 69 }, false);
	CHECK(nothing_voted(), "raised at 69%%");
	ddr_cpu_look((const uint32_t[3]) { 0, 0, 70 }, false);
	CHECK(voted(16383) && ddr_busy_cpu == 1, "not raised at 70%% of the prime core's group");
	ms(2100);
	ddr_cpu_look(idle, false);
	CHECK(ddr_current == 1024, "not lowered again");
	mark();
	ddr_cpu_look(idle, true);
	CHECK(voted(16383) && ddr_busy_touch == 1, "a touch did not raise it");
	ms(2100);
	ddr_cpu_look(idle, false);
	CHECK(ddr_current == 1024, "not lowered after the touch");
	epss_top[1] = -1;                               /* (the big cores' group not raised: its load is not ours) */
	mark();
	ddr_cpu_look((const uint32_t[3]) { 0, 100, 0 }, false);
	CHECK(nothing_voted(), "a group not raised counted");
	CHECK(fake_locks_held == 0, "a lock held: %d", fake_locks_held);
}

/* ddr_cpu_pct=N, ddr_low=N, ddr_hold_ms=N (at least 250) */
static void
knobs(void)
{
	start("cpufreq=1 cpugov=1 ddr_demand=1 ddr_low=2048 ddr_hold_ms=5000 ddr_cpu_pct=50");
	mark();
	ms(4990);
	ddr_update();
	CHECK(nothing_voted(), "lowered before 5 s");
	ms(20);
	ddr_update();
	CHECK(voted(2048), "not lowered to ddr_low=2048");
	mark();
	ddr_cpu_look((const uint32_t[3]) { 50, 0, 0 }, false);
	CHECK(voted(16383), "not raised at ddr_cpu_pct=50");
	CHECK(ddr_hold_ms == 5000 && ddr_cpu_pct == 50 && ddr_low_vote == 2048, "the numbers");
}

static void
hold_at_least_250_ms(void)
{
	start("cpufreq=1 cpugov=1 ddr_demand=1 ddr_hold_ms=10 ddr_cpu_pct=5");
	CHECK(ddr_hold_ms == 250 && ddr_cpu_pct == 70, "ddr_hold_ms %u, ddr_cpu_pct %u", ddr_hold_ms, ddr_cpu_pct);
	mark();
	ms(240);
	ddr_update();
	CHECK(nothing_voted(), "lowered before 250 ms");
	ms(20);
	ddr_update();
	CHECK(voted(1024), "not lowered after 250 ms");
}

/* the display off: its own vote (ddr_off) holds, nothing here votes; on: the full vote, busy for the hold */
static void
display_off_left_to_its_vote(void)
{
	start("cpufreq=1 cpugov=1 ddr_demand=1 ddr_off=64");
	ms(2100);
	ddr_update();
	CHECK(ddr_current == 1024, "not lowered");
	hakios_screen_power(false);
	CHECK(umi_count == 2 && umi_votes[0].x == 64 && umi_votes[1].x == 64, "the display's vote off: %u", umi_count);
	CHECK(ddr_current == 64, "the books: %u", ddr_current);
	mark();
	hakios_ddr_busy();
	ddr_cpu_look((const uint32_t[3]) { 100, 100, 100 }, true);
	ms(10000);
	ddr_update();
	CHECK(nothing_voted(), "voted with the display off");
	CHECK(ddr_busy_gpu == 0 && ddr_busy_cpu == 0 && ddr_busy_touch == 0, "busy counted with the display off");
	hakios_screen_power(true);
	CHECK(umi_count == 4 && umi_votes[2].x == 16383 && umi_votes[3].x == 16383, "the display's vote on");
	CHECK(ddr_current == 16383, "the books: %u", ddr_current);
	ms(1990);
	ddr_update();
	CHECK(nothing_voted(), "lowered before the hold from the display coming on");
	ms(20);
	ddr_update();
	CHECK(voted(1024), "not lowered after it");
	/* a vote of the display's that failed: not known, so the next look votes */
	hakios_screen_power(false);
	umi_error = 5;
	hakios_screen_power(true);
	CHECK(ddr_current == 0, "a failed vote in the books: %u", ddr_current);
	mark();
	ddr_update();
	CHECK(voted(16383), "not voted after the display's failed vote");
	CHECK(fake_locks_held == 0, "a lock held: %d", fake_locks_held);
}

/* not taken: without the governor, without a vote of ours, with ddr_low 0 or not under the full vote */
static void
not_taken(void)
{
	start("cpufreq=1 ddr_demand=1");
	CHECK(ddr_on_demand == 0 && logged("not taken (boot-arg): the CPU governor"), "taken without cpugov");
	CHECK(sysctl_write(ddr_demand_sysctl, 1) == ENOTSUP && ddr_on_demand == 0, "the sysctl took it without cpugov");
}

static void
not_taken_without_a_vote(void)
{
	start("cpufreq=1 cpugov=1 ddr=0 ddr_demand=1");
	CHECK(ddr_on_demand == 0 && logged("not taken (boot-arg): no memory vote of ours"), "taken without a vote");
}

static void
not_taken_with_ddr_low_0(void)
{
	start("cpufreq=1 cpugov=1 ddr_demand=1 ddr_low=0");
	CHECK(ddr_on_demand == 0 && logged("not taken (boot-arg): ddr_low"), "taken with ddr_low=0");
}

static void
not_taken_with_ddr_low_over(void)
{
	start("cpufreq=1 cpugov=1 ddr_demand=1 ddr_vote=800");
	CHECK(ddr_on_demand == 0 && logged("not taken (boot-arg): ddr_low"), "taken with ddr_low over ddr_vote=800");
}

/* RPMh does not answer: said three times, then no lowering; the full vote still put back; ten: off */
static void
failures(void)
{
	start("cpufreq=1 cpugov=1 ddr_demand=1");
	ms(2100);
	ddr_update();
	CHECK(ddr_current == 1024, "not lowered");
	rsc_answers(false);
	hakios_ddr_busy();                              /* raise: fails (1) */
	ddr_update();                                   /* (2) */
	ddr_update();                                   /* (3) */
	CHECK(ddr_failures == 3 && log_count("FAILED") == 3 && logged("no more lowering"), "%u failures, %u lines",
	    ddr_failures, log_count("FAILED"));
	CHECK(ddr_current == 1024, "the books after failed votes: %u", ddr_current);
	rsc_answers(true);
	mark();
	ddr_update();
	CHECK(voted(16383), "the full vote not put back after three failures");
	ms(5000);
	mark();
	ddr_update();
	CHECK(nothing_voted(), "lowered after three failures");
	/* raises that fail, seven more: ten, off for the boot (the books say low, as after a lowering) */
	ddr_current = 1024;
	rsc_answers(false);
	hakios_ddr_busy();                              /* (4) */
	for (int i = 0; i < 7; i++) {
		ddr_update();                           /* (5..10, then off: no more) */
	}
	CHECK(ddr_failures == 10 && ddr_on_demand == 0 && logged("ten votes FAILED: off for this boot"), "%u failures, %s",
	    ddr_failures, ddr_on_demand ? "on" : "off");
	CHECK(log_count("FAILED") == 4, "%u FAILED lines", log_count("FAILED"));
	CHECK(fake_locks_held == 0, "a lock held: %d", fake_locks_held);
}

/* kern.hakios.ddr_demand: on and off at run time; off puts the full vote back */
static void
sysctl_switch(void)
{
	start("cpufreq=1 cpugov=1");
	CHECK(sysctl_read(ddr_demand_sysctl) == 0, "on");
	CHECK(sysctl_write(ddr_demand_sysctl, 2) == EINVAL && ddr_on_demand == 0, "2 taken");
	CHECK(sysctl_write(ddr_demand_sysctl, 1) == 0 && ddr_on_demand == 1, "not on");
	CHECK(logged("ddr_demand: on (kern.hakios.ddr_demand)") && ddr_current == 0, "the books: %u", ddr_current);
	mark();
	ddr_update();
	CHECK(voted(16383), "what is in force not known: not voted");
	ms(2100);
	ddr_update();
	CHECK(ddr_current == 1024, "not lowered");
	mark();
	CHECK(sysctl_write(ddr_demand_sysctl, 0) == 0 && ddr_on_demand == 0, "not off");
	CHECK(voted(16383) && logged("ddr_demand: off (kern.hakios.ddr_demand)"), "the full vote not put back");
	mark();
	ms(10000);
	ddr_update();
	hakios_ddr_busy();
	CHECK(nothing_voted(), "voted while off");
	CHECK(fake_locks_held == 0, "a lock held: %d", fake_locks_held);
}

/* the minute's line: the share of the time at the full vote, the switches, the busy looks */
static void
minute_line(void)
{
	start("cpufreq=1 cpugov=1 ddr_demand=1");
	ms(3000);
	ddr_update();                                   /* full 3 s, lowered */
	ms(27000);
	ddr_cpu_look((const uint32_t[3]) { 90, 0, 0 }, false);  /* raised at 30 s */
	ms(3000);
	ddr_update();                                   /* lowered at 33 s: full 6 s of 60 */
	ms(27000);
	hakios_ddr_busy();                              /* raised at 60 s */
	ddr_report();
	CHECK(logged("ddr_demand: the last 60 s: the full vote (16383) 10% of the time, 2 raises, 2 lowerings; busy looks: "
	    "GPU 1, CPU 1, touch 0; now 16383"), "%s", log_text());
	fake_log_clear();
	ms(30000);
	ddr_report();
	CHECK(logged("the last 30 s: the full vote (16383) 100% of the time, 0 raises, 0 lowerings; busy looks: GPU 0, CPU 0"),
	    "%s", log_text());
	CHECK(fake_locks_held == 0, "a lock held: %d", fake_locks_held);
}

/* the first DDR_SWITCH_LINES switches are said, then only the minute's lines */
static void
switch_lines_bounded(void)
{
	start("cpufreq=1 cpugov=1 ddr_demand=1");
	for (int i = 0; i < 30; i++) {
		ms(2100);
		ddr_update();
		hakios_ddr_busy();
	}
	CHECK(log_count("ddr_demand: memory vote") == DDR_SWITCH_LINES && logged("from here on a line a minute"), "%u lines",
	    log_count("ddr_demand: memory vote"));
}

static const struct fake_scenario scenarios[] = {
	{ "off_by_default", off_by_default },
	{ "lowers_after_the_hold", lowers_after_the_hold },
	{ "gpu_raises_at_once", gpu_raises_at_once },
	{ "cpu_look_thresholds", cpu_look_thresholds },
	{ "knobs", knobs },
	{ "hold_at_least_250_ms", hold_at_least_250_ms },
	{ "display_off_left_to_its_vote", display_off_left_to_its_vote },
	{ "not_taken", not_taken },
	{ "not_taken_without_a_vote", not_taken_without_a_vote },
	{ "not_taken_with_ddr_low_0", not_taken_with_ddr_low_0 },
	{ "not_taken_with_ddr_low_over", not_taken_with_ddr_low_over },
	{ "failures", failures },
	{ "sysctl_switch", sysctl_switch },
	{ "minute_line", minute_line },
	{ "switch_lines_bounded", switch_lines_bounded },
};
FAKE_MAIN(scenarios)
