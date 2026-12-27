/*
 * The CPU frequency driver's part in the system's sleep (bsd/dev/hakios.cpufreq.c sleep_clock(), 88691a09, 12-06),
 * compiled as committed (the whole file), against a model of the EPSS block: three groups of registers in memory, each
 * with its frequency table, its per-core DCVS bit and its vote words. With syssleep=1 the driver gives psci_smp.c a hook
 * (psci_sleep_clock_hook) that, called with true right before the sleeping boot processor's first WFI, saves the vote
 * words of the boot processor's group and writes row 0 into them, and called with false on waking writes back exactly
 * what was saved.
 *
 *   cpufreq_sleep_test SCENARIO     (no argument: the list)
 */
#include "fakekernel.h"

/* ---- what the driver calls besides the fake kernel -------------------------------------------------------------------- */

void (*psci_sleep_clock_hook)(bool asleep);     /* osfmk/arm64/psci_smp.c's */
vm_offset_t hakios_board_addr(const char *name, vm_offset_t dflt) { (void)name; return dflt; }
uint32_t hakios_board_number(const char *name, uint32_t dflt) { (void)name; return dflt; }
size_t hakios_kthreads_text(char *buf, size_t size) { (void)buf; (void)size; return 0; }
void psci_idle_start(void) {}
size_t psci_idle_text(char *buf, size_t size) { (void)buf; (void)size; return 0; }
size_t hakios_psci_probe_text(char *buf, size_t size) { (void)buf; (void)size; return 0; }
int umi_rpmh_bcm_vote(const char *res, unsigned vote_x, unsigned vote_y) { (void)res; (void)vote_x; (void)vote_y; return 0; }
bool ml_cpu_idle_time(int cpu_id, uint64_t *idle) { (void)cpu_id; *idle = 0; return false; }
volatile bool hakios_gov_napping;                /* (hakios.input.c's: the governor's, not run here) */
volatile uint64_t hakios_input_at;

/* the cores the kernel has, as the device tree lists them (the K40's: the prime core 7 first, then 1..6) */
typedef struct { uint32_t phys_id, l2_access_penalty; } ml_topology_cpu_t;
typedef struct { unsigned int num_cpus; ml_topology_cpu_t cpus[MAX_CPUS]; } ml_topology_info_t;
static ml_topology_info_t topology;
static const ml_topology_info_t *ml_get_topology_info(void) { return &topology; }

#include "bsd/dev/hakios.cpufreq.c"

/* ---- the EPSS block --------------------------------------------------------------------------------------------------- */

#define EPSS            0x18591000ull
static uint8_t epss_mem[3 * 0x1000] __attribute__((aligned(64)));

static uint32_t
word(uint32_t domain, uint32_t offset)
{
	uint32_t value;

	memcpy(&value, epss_mem + domain * 0x1000 + offset, sizeof(value));
	return value;
}

static void
set_word(uint32_t domain, uint32_t offset, uint32_t value)
{
	memcpy(epss_mem + domain * 0x1000 + offset, &value, sizeof(value));
}

/* each group's table (300 MHz, then multiples of 19.2 MHz, the last row repeated), per-core DCVS as asked */
static void
epss(bool per_core0, bool per_core1, bool per_core2)
{
	static const uint32_t rows[3] = { 16, 20, 21 };
	bool per_core[3] = { per_core0, per_core1, per_core2 };

	for (uint32_t d = 0; d < 3; d++) {
		for (uint32_t row = 0; row < 40; row++) {
			uint32_t r = row < rows[d] ? row : rows[d] - 1;

			set_word(d, 0x100 + 4 * row, r == 0 ? 0 : (1u << 30) | (16 + 5 * r));
		}
		set_word(d, 0xb0, per_core[d] ? 1 : 0);
		set_word(d, 0x20, 16 + 5 * (rows[d] - 1));      /* DOMAIN_STATE: at the top */
	}
	fake_io_region(EPSS, epss_mem, sizeof(epss_mem));
}

static void
cores(unsigned n)
{
	topology.num_cpus = n;
	for (unsigned i = 0; i < n; i++) {
		topology.cpus[i].phys_id = i == 0 ? 0x700 : i << 8;
	}
}

/* the boot processor the hook runs on: its MPIDR (as the hardware reads it, bit 31 set) */
static uint32_t boot_mpidr = 0x700;

static uint64_t
rsr(const char *name, bool *handled)
{
	*handled = strcmp(name, "MPIDR_EL1") == 0;
	return 0x80000000ull | boot_mpidr;
}

static void
start(const char *args, bool per_core0, bool per_core1, bool per_core2)
{
	fake_rsr64_hook = rsr;
	epss(per_core0, per_core1, per_core2);
	boot_args = args;
	hakios_cpufreq_init();
}

/* ---- the scenarios ---------------------------------------------------------------------------------------------------- */

/* the hook is given only with syssleep=1 and the driver on, and not with sleep_clock=0 */
static void
hook_only_with_syssleep(void)
{
	cores(7);
	start("ddr=0 cpufreq=1 syssleep=1", false, false, false);
	CHECK(psci_sleep_clock_hook == sleep_clock, "syssleep=1: the hook");
	CHECK(logged("cpufreq: syssleep=1: the boot processor's group sleeps at its lowest row"), "said");
}

static void
no_hook_without_syssleep(void)
{
	cores(7);
	start("ddr=0 cpufreq=1", false, false, false);
	CHECK(psci_sleep_clock_hook == NULL, "no syssleep: no hook");
}

static void
no_hook_with_sleep_clock_0(void)
{
	cores(7);
	start("ddr=0 cpufreq=1 syssleep=1 sleep_clock=0", false, false, false);
	CHECK(psci_sleep_clock_hook == NULL, "sleep_clock=0: no hook");
}

static void
no_hook_without_cpufreq(void)
{
	cores(7);
	start("ddr=0 syssleep=1", false, false, false);
	CHECK(psci_sleep_clock_hook == NULL, "cpufreq off: no hook");
}

/*
 * The boot processor on the prime core (group 2, one vote word): asleep, its word is row 0 and nothing else of the
 * block changed; awake, the word is what it was -- the governor's row, not the top -- and the whole block as before.
 */
static void
prime_core_row0_and_back(void)
{
	uint8_t before[sizeof(epss_mem)];

	cores(7);
	start("ddr=0 cpufreq=1 syssleep=1", false, false, false);
	set_word(2, 0x320, 9);                          /* the governor's row of the moment */
	memcpy(before, epss_mem, sizeof(before));
	boot_mpidr = 0x700;
	psci_sleep_clock_hook(true);
	CHECK(word(2, 0x320) == 0, "asleep: row %u", word(2, 0x320));
	set_word(2, 0x320, 9);
	CHECK(memcmp(before, epss_mem, sizeof(before)) == 0, "something else of the block was written");
	set_word(2, 0x320, 0);
	psci_sleep_clock_hook(false);
	CHECK(word(2, 0x320) == 9, "awake: row %u, not the 9 it had", word(2, 0x320));
	CHECK(memcmp(before, epss_mem, sizeof(before)) == 0, "the block is not as it was");
}

/* a group with per-core DCVS: every core's word saved, each at row 0 while asleep, each back as it was (no two alike) */
static void
per_core_votes_each_back(void)
{
	uint8_t before[sizeof(epss_mem)];

	cores(7);
	start("ddr=0 cpufreq=1 syssleep=1", true, true, false);
	boot_mpidr = 0x400;                             /* a big core, group 1: three words */
	set_word(1, 0x320, 5), set_word(1, 0x324, 11), set_word(1, 0x328, 7), set_word(1, 0x32c, 0x5a);
	memcpy(before, epss_mem, sizeof(before));
	psci_sleep_clock_hook(true);
	CHECK(word(1, 0x320) == 0 && word(1, 0x324) == 0 && word(1, 0x328) == 0, "asleep: %u %u %u", word(1, 0x320),
	    word(1, 0x324), word(1, 0x328));
	CHECK(word(1, 0x32c) == 0x5a, "a word past the group's three cores written");
	psci_sleep_clock_hook(false);
	CHECK(memcmp(before, epss_mem, sizeof(before)) == 0, "awake: %u %u %u, not 5 11 7", word(1, 0x320), word(1, 0x324),
	    word(1, 0x328));
	/* the small cores' group: four words */
	boot_mpidr = 0x100;
	set_word(0, 0x320, 1), set_word(0, 0x324, 2), set_word(0, 0x328, 3), set_word(0, 0x32c, 4);
	memcpy(before, epss_mem, sizeof(before));
	psci_sleep_clock_hook(true);
	CHECK(word(0, 0x320) == 0 && word(0, 0x32c) == 0, "asleep: the first and the fourth word %u %u", word(0, 0x320),
	    word(0, 0x32c));
	psci_sleep_clock_hook(false);
	CHECK(memcmp(before, epss_mem, sizeof(before)) == 0, "awake: %u %u %u %u", word(0, 0x320), word(0, 0x324),
	    word(0, 0x328), word(0, 0x32c));
}

/* waking without having slept (or a second wake) writes nothing */
static void
wake_without_sleep_writes_nothing(void)
{
	uint8_t before[sizeof(epss_mem)];

	cores(7);
	start("ddr=0 cpufreq=1 syssleep=1", false, false, false);
	memcpy(before, epss_mem, sizeof(before));
	psci_sleep_clock_hook(false);
	CHECK(memcmp(before, epss_mem, sizeof(before)) == 0, "a wake without a sleep wrote");
	psci_sleep_clock_hook(true);
	psci_sleep_clock_hook(false);
	set_word(2, 0x320, 3);                          /* (the governor moves on) */
	memcpy(before, epss_mem, sizeof(before));
	psci_sleep_clock_hook(false);
	CHECK(memcmp(before, epss_mem, sizeof(before)) == 0, "a second wake wrote the old row back");
}

/* a group the driver did not raise (none of the kernel's cores in it): left alone */
static void
group_not_raised_left_alone(void)
{
	uint8_t before[sizeof(epss_mem)];

	cores(4);                                       /* cores 0x700, 0x100, 0x200, 0x300 */
	topology.cpus[0].phys_id = 0x000;               /* ... and no prime core: group 2 not raised */
	start("ddr=0 cpufreq=1 syssleep=1", false, false, false);
	CHECK(hakios_cpufreq_top(2) == -1, "group 2 raised");
	memcpy(before, epss_mem, sizeof(before));
	boot_mpidr = 0x700;
	psci_sleep_clock_hook(true);
	psci_sleep_clock_hook(false);
	CHECK(memcmp(before, epss_mem, sizeof(before)) == 0, "a group nobody raised was written");
}

/* the rows the others want (thermal cap, screen, governor) are untouched: after the wake a cap writes as before */
static void
rows_of_the_others_kept(void)
{
	cores(7);
	start("ddr=0 cpufreq=1 syssleep=1", false, false, false);
	hakios_cpufreq_cap(2, 5);
	CHECK(word(2, 0x320) == 5 && applied_row[2] == 5, "capped at 5: %u", word(2, 0x320));
	boot_mpidr = 0x700;
	psci_sleep_clock_hook(true);
	psci_sleep_clock_hook(false);
	CHECK(word(2, 0x320) == 5 && applied_row[2] == 5, "after the sleep: hardware %u, the driver's %d", word(2, 0x320),
	    applied_row[2]);
	hakios_cpufreq_cap(2, 3);
	CHECK(word(2, 0x320) == 3, "a cap after the wake: %u", word(2, 0x320));
}

/* EPSS may grant a rate between two table rows. The same limit must hold after a
 * sleep or a thermal cap, while a missing readback leaves the table intact. */
static void
hardware_limits_survive_sleep(void)
{
	cores(7);
	fake_rsr64_hook = rsr;
	epss(false, true, false);
	set_word(0, 0x20, 0);                   /* no readback */
	set_word(1, 0x20, 16 + 5 * 13);         /* exactly row 13 */
	set_word(2, 0x20, 16 + 5 * 17 + 4);     /* just below row 18 */
	boot_args = "ddr=0 cpufreq=1 syssleep=1";
	hakios_cpufreq_init();
	CHECK(hakios_cpufreq_top(0) == 15 && word(0, 0x320) == 15, "table top if the clock is unknown");
	CHECK(hakios_cpufreq_top(1) == 13 && word(1, 0x320) == 13 && word(1, 0x324) == 13 &&
	    word(1, 0x328) == 13, "each core votes the highest row actually supplied");
	CHECK(hakios_cpufreq_top(2) == 17 && word(2, 0x320) == 17 && !hakios_cpufreq_khz(2, 18),
	    "round down and hide unreachable rows");
	CHECK(psci_sleep_clock_hook == sleep_clock, "clock hook installed");
	if (!psci_sleep_clock_hook) return;
	psci_sleep_clock_hook(true);
	CHECK(word(2, 0x320) == 0, "prime group asleep");
	psci_sleep_clock_hook(false);
	CHECK(word(2, 0x320) == 17, "wake restores the hardware-limited vote");
	hakios_cpufreq_cap(2, 3);
	CHECK(word(2, 0x320) == 3, "lower thermal cap honored");
	hakios_cpufreq_cap(2, 20);
	CHECK(word(2, 0x320) == 17, "lifting the thermal cap cannot exceed the observed ceiling");
}

static const struct fake_scenario scenarios[] = {
	{ "hardware_limits_survive_sleep", hardware_limits_survive_sleep },
	{ "hook_only_with_syssleep", hook_only_with_syssleep },
	{ "no_hook_without_syssleep", no_hook_without_syssleep },
	{ "no_hook_with_sleep_clock_0", no_hook_with_sleep_clock_0 },
	{ "no_hook_without_cpufreq", no_hook_without_cpufreq },
	{ "prime_core_row0_and_back", prime_core_row0_and_back },
	{ "per_core_votes_each_back", per_core_votes_each_back },
	{ "wake_without_sleep_writes_nothing", wake_without_sleep_writes_nothing },
	{ "group_not_raised_left_alone", group_not_raised_left_alone },
	{ "rows_of_the_others_kept", rows_of_the_others_kept },
};
FAKE_MAIN(scenarios)
