/*
 * The system's sleep in osfmk/arm64/psci_smp.c (boot-arg syssleep=1, W8 12-06), compiled as committed, against a
 * firmware and a generic timer the test plays:
 *   - a PSCI call (CPU_OFF, AFFINITY_INFO, CPU_ON) goes to firmware() below instead of SMC/HVC; CPU_OFF ends the
 *     calling "core" (a longjmp back to the scenario), AFFINITY_INFO answers from a model of when each core is off;
 *   - the virtual timer and the CPU interface are a model: CNTVCT_EL0 moves 10 us at every read, a WFI with the timer
 *     armed moves it to CNTV_CVAL_EL0 and leaves PPI 27 to be acknowledged (ICC_IAR1_EL1), a WFI with the timer off or
 *     masked fails the scenario (nothing would ever end it on the phone);
 *   - the power key, USB power, the loader's stop and the watchdog are functions of the counter's time;
 *   - arm_init_cpu() (the way back on waking) returns to the scenario.
 * No phone, no hypervisor: what is checked is what the code asks and when.
 *
 *   psci_sleep_test SCENARIO     (no argument: the list)
 */
#include "fakekernel.h"

/* ---- what psci_smp.c takes from the kernel besides the fake kernel -------------------------------------------- */

#define DAIFSC_ALL              0xf
#define CNTV_CTL_EL0_ENABLE     1
#define CNTV_CTL_EL0_IMASKED    2
#define SIGPnop                 0

static int _mh_execute_header;
static void *getsegdatafromheader(void *header, const char *name, unsigned long *size) { (void)header; (void)name; *size = 0; return NULL; }
static char LowResetVectorBase[16];
static uint64_t ml_static_vtop(vm_offset_t address) { return (uint64_t)address; }
unsigned long gVirtBase, gPhysBase;
static void CleanPoC_DcacheRegion(vm_offset_t address, size_t size) { (void)address; (void)size; }
static void FlushPoC_DcacheRegion(vm_offset_t address, size_t size) { (void)address; (void)size; }
#define master_processor        ((processor_t)(uintptr_t)1)
static void thread_bind(processor_t processor) { (void)processor; }
static kern_return_t cpu_signal(cpu_data_t *target, unsigned int signal, void *p0, void *p1) { (void)target; (void)signal; (void)p0; (void)p1; return KERN_SUCCESS; }
static void timer_resync_deadlines(void) {}
static uint64_t ml_get_timebase(void) { return fake_now_ns; }       /* mach time (ns here) */
void arm_init_cpu(cpu_data_t *cpu_data_ptr);                         /* the scenario's: see below */

/* the firmware's door: psci_call()'s register variables become plain ones and its asm a call of firmware() */
static uint64_t firmware(uint64_t function, uint64_t arg1, uint64_t arg2, uint64_t arg3);
#define GENERIC_PSCI_SMP 1
#define __asm__(...)
#define volatile(...)   ("" ::: "memory"); x0 = firmware(x0, x1, x2, x3)
#include "osfmk/arm64/psci_smp.c"
#undef volatile
#undef __asm__

/* ---- the model -------------------------------------------------------------------------------------------------- */

#define FREQ            19200000ull                     /* the K40's CNTFRQ_EL0 */
#define MS(n)           ((uint64_t)(n) * FREQ / 1000)   /* ticks */
#define NEVER           UINT64_MAX
#define TICK            MS(100)                         /* PSCI_SLEEP_TICK_MS */

static uint64_t cnt = 5000 * FREQ;                      /* CNTVCT_EL0 */
static const uint64_t read_step = FREQ / 100000;        /* 10 us a read */
static uint64_t cval, ctl, first_cval;
static uint64_t pending = 1023, acked = 1023;
static uint64_t t0, limit;                              /* the sleep's entry; past LIMIT the code is stuck */
static jmp_buf scenario_end;
static int ended_by;                                    /* 1 arm_init_cpu(), 3 a WFI nothing ends, 4 stuck */

/* the other cores: when each one's token appears and when the firmware says it is off (ticks after t0) */
static uint64_t token_at[MAX_CPUS], off_at[MAX_CPUS];
static int64_t affinity_answer;                         /* < 0: AFFINITY_INFO answers that error for every core */
static unsigned affinity_calls[MAX_CPUS];

/* the world while asleep, in ticks after t0 */
static uint64_t power_from = NEVER, power_until = NEVER, keyfail_from = NEVER, keyfail_until = NEVER;
static unsigned keyok_every;                            /* within the failure, every so many reads answers */
static uint64_t vbus_from = NEVER, stop_from = NEVER;
static uint64_t runover_from = NEVER;                   /* loader_return_wall=1: the run's end by the counter */
static int otg_vbus;
static unsigned power_reads;

/* what happened, in order */
static unsigned seq, n_wfi, seq_first_wfi, seq_last_wfi, wfi_clock_awake, wfi_unmasked;
static unsigned n_clock_true, n_clock_false, seq_clock_true, seq_clock_false;
static unsigned n_gic_enter, n_gic_exit, seq_gic_enter, seq_gic_exit;
static unsigned n_arm_init, seq_arm_init;
static cpu_data_t *arm_init_cdp;
static unsigned n_eoi, eoi_timer, eoi_wrong, cval_bad;
#define LOOKS 8192
static uint64_t look_t[LOOKS], feed_t[LOOKS];
static unsigned nlooks, nfeeds;
static unsigned spurious_every, other_at_wfi;
static uint64_t other_iar = 1023;

static void
time_passes(void)
{
	for (int cpu = 1; cpu < fake_ncpus; cpu++) {
		if (token_at[cpu] != NEVER && cnt - t0 >= token_at[cpu]) {
			fake_cpu_data[cpu].cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;
		}
	}
	if (cnt > limit) {
		CHECK(false, "the code has run for %llu s of the counter without the scenario ending: stuck",
		    (unsigned long long)((cnt - t0) / FREQ));
		longjmp(scenario_end, 4);
	}
}

static uint64_t
rsr(const char *name, bool *handled)
{
	*handled = true;
	if (strcmp(name, "CNTFRQ_EL0") == 0) {
		return FREQ;
	}
	if (strcmp(name, "CNTVCT_EL0") == 0) {
		cnt += read_step;
		time_passes();
		return cnt;
	}
	if (strcmp(name, "ICC_IAR1_EL1") == 0) {
		acked = pending;
		pending = 1023;
		return acked;
	}
	if (strcmp(name, "ICC_HPPIR1_EL1") == 0) {
		return 1023;
	}
	if (strcmp(name, "ISR_EL1") == 0) {
		return 0;
	}
	*handled = false;
	return 0;
}

static void
wsr(const char *name, uint64_t value)
{
	if (strcmp(name, "CNTV_CVAL_EL0") == 0) {
		cval = value;
		if (first_cval == 0) {
			first_cval = value;
		}
		/* the next look is a tick from the last one, never later, never in the past */
		if (value <= cnt || value - cnt > TICK) {
			cval_bad++;
		}
	} else if (strcmp(name, "CNTV_CTL_EL0") == 0) {
		ctl = value;
	} else if (strcmp(name, "ICC_EOIR1_EL1") == 0) {
		n_eoi++;
		eoi_timer += value == 27;
		eoi_wrong += value != acked;    /* ended what was not acknowledged, or twice */
		acked = 1023;
	}
}

static void
wfi(void)
{
	n_wfi++;
	seq_last_wfi = ++seq;
	if (seq_first_wfi == 0) {
		seq_first_wfi = seq_last_wfi;
	}
	wfi_clock_awake += n_clock_true == n_clock_false && psci_sleep_clock_hook != NULL;
	wfi_unmasked += n_gic_enter == n_gic_exit;
	if (other_at_wfi != 0 && n_wfi == other_at_wfi) {
		pending = other_iar;            /* an interrupt past the mask after all */
		cnt += read_step;
		return;
	}
	if (spurious_every != 0 && n_wfi % spurious_every == 0) {
		pending = 1023;                 /* ended by nothing the CPU interface has */
		cnt += read_step;
		return;
	}
	if ((ctl & 3) != CNTV_CTL_EL0_ENABLE) {
		CHECK(false, "WFI %u with the timer off or masked (CNTV_CTL_EL0 0x%llx): nothing would ever end it", n_wfi,
		    (unsigned long long)ctl);
		longjmp(scenario_end, 3);
	}
	if (cnt < cval) {
		cnt = cval;
	}
	pending = 27;
	time_passes();
}

static uint64_t
firmware(uint64_t function, uint64_t arg1, uint64_t arg2, uint64_t arg3);

/* ---- what psci_smp.c calls --------------------------------------------------------------------------------------- */

uint64_t wake_abstime;
volatile bool umi_keys_woke;
static unsigned cpu_shutdowns[MAX_CPUS], quiesces;

int
umi_keys_sleep_power(void)
{
	uint64_t t = cnt - t0;

	power_reads++;
	if (t >= keyfail_from && t < keyfail_until && (keyok_every == 0 || power_reads % keyok_every != 0)) {
		return -1;
	}
	return t >= power_from && t < power_until;
}

int umi_keys_sleep_vbus(void) { return cnt - t0 >= vbus_from; }
int hakios_otg_vbus(void) { return otg_vbus; }

bool
hakios_sleep_alive(bool feed)
{
	if (nlooks < LOOKS) {
		look_t[nlooks++] = cnt - t0;
	}
	if (feed && nfeeds < LOOKS) {
		feed_t[nfeeds++] = cnt - t0;
	}
	return cnt - t0 >= stop_from;
}

bool hakios_sleep_run_over(void) { return cnt - t0 >= runover_from; }

void gic_v3_irq_sleep_enter(void) { n_gic_enter++; seq_gic_enter = ++seq; }
void gic_v3_irq_sleep_exit(void) { n_gic_exit++; seq_gic_exit = ++seq; }
void gic_v3_irq_signal(uint32_t phys_id) { (void)phys_id; }
void gic_v3_irq_signal_stop(uint32_t phys_id) { (void)phys_id; }
void gic_v3_irq_quiesce(void) { quiesces++; }
void gic_v3_irq_cpu_shutdown(void) { cpu_shutdowns[fake_this_cpu]++; }
void gic_v3_irq_cpu_resume(void) {}
static bool own_timer_irq;
static unsigned timer_irqs;
kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *, uint32_t), void *context)
{
	timer_irqs++;
	CHECK(intid == QTIMER_INTID_VIRT && !edge && handler == qt_fired && !context, "virtual timer level interrupt");
	return own_timer_irq ? KERN_SUCCESS : KERN_FAILURE;
}
void loader_return(void) {}

static void
clock_hook(bool asleep)
{
	if (asleep) {
		n_clock_true++;
		seq_clock_true = ++seq;
	} else {
		n_clock_false++;
		seq_clock_false = ++seq;
	}
}

void
arm_init_cpu(cpu_data_t *cpu_data_ptr)
{
	n_arm_init++;
	seq_arm_init = ++seq;
	arm_init_cdp = cpu_data_ptr;
	longjmp(scenario_end, 1);
}

/* ---- the firmware ------------------------------------------------------------------------------------------------- */

static jmp_buf core_gone;
static uint64_t system_call[4][4];              /* SYSTEM_OFF / SYSTEM_RESET: function, x1, x2, x3 */
static unsigned nsystem;
static unsigned suspend_calls;
static unsigned off_calls, off_token[MAX_CPUS], off_stage[MAX_CPUS], off_shutdowns[MAX_CPUS], off_quiesces[MAX_CPUS];
static bool off_daif[MAX_CPUS], off_timer_masked[MAX_CPUS];

static uint64_t
firmware(uint64_t function, uint64_t arg1, uint64_t arg2, uint64_t arg3)
{
	(void)arg2; (void)arg3;
	if (function == PSCI_CPU_SUSPEND_64) {
		suspend_calls++;
		CHECK(arg1 == IDLE_STATE_RAIL_PC && fake_this_cpu == 1, "only the selected secondary may suspend");
		return (uint64_t)-3;    /* DENIED: caller must cancel the deadline */
	}
	if (function == PSCI_CPU_OFF) {
		int cpu = fake_this_cpu;

		/* what the core had done by the moment it asked to go */
		off_calls++;
		off_token[cpu] = fake_cpu_data[cpu].cpu_sleep_token;
		off_stage[cpu] = psci_smp_cpu_stage[cpu];
		off_shutdowns[cpu] = cpu_shutdowns[cpu];
		off_quiesces[cpu] = quiesces;
		off_daif[cpu] = fake_written("DAIFSet", DAIFSC_ALL);
		off_timer_masked[cpu] = fake_reg("CNTV_CTL_EL0") == CNTV_CTL_EL0_IMASKED;
		longjmp(core_gone, 1);
	}
	/* (w18-lowbatt) SYSTEM_OFF and SYSTEM_RESET, by their numbers: noted, and refused (DENIED, NOT_SUPPORTED) */
	if (function == 0x84000008u || function == 0x84000009u) {
		if (nsystem < 4) {
			system_call[nsystem][0] = function;
			system_call[nsystem][1] = arg1;
			system_call[nsystem][2] = arg2;
			system_call[nsystem++][3] = arg3;
		}
		return function == 0x84000008u ? (uint64_t)-3 : (uint64_t)-1;
	}
	if (function == PSCI_AFFINITY_INFO) {
		for (int cpu = 0; cpu < fake_ncpus; cpu++) {
			if (fake_cpu_data[cpu].cpu_phys_id == (uint32_t)arg1) {
				affinity_calls[cpu]++;
				if (affinity_answer < 0) {
					return (uint64_t)affinity_answer;
				}
				return off_at[cpu] != NEVER && cnt - t0 >= off_at[cpu] ? PSCI_AFFINITY_OFF : 0;
			}
		}
		return (uint64_t)-2;    /* INVALID_PARAMETERS */
	}
	return (uint64_t)-1;            /* NOT_SUPPORTED */
}

/* ---- running a sleep ---------------------------------------------------------------------------------------------- */

/* the K40's seven processors; the six others have gone already (their token said, the firmware says off) */
static void
setup(const char *args)
{
	fake_cpus_k40();
	boot_args = args;
	fake_rsr64_hook = rsr;
	fake_wsr64_hook = wsr;
	fake_wfi_hook = wfi;
	psci_smp_started = 0x7e;        /* cpus 1..6 were started at boot */
	for (int cpu = 1; cpu < fake_ncpus; cpu++) {
		token_at[cpu] = 0;
		off_at[cpu] = 0;
	}
	psci_sleep_clock_hook = clock_hook;
	t0 = cnt;
	limit = cnt + 7200 * FREQ;
}

static void
sleep_once(void)
{
	seq = n_wfi = seq_first_wfi = seq_last_wfi = wfi_clock_awake = wfi_unmasked = 0;
	n_clock_true = n_clock_false = n_gic_enter = n_gic_exit = n_arm_init = 0;
	nlooks = nfeeds = 0;
	first_cval = 0;
	fake_this_cpu = 0;
	t0 = cnt;
	ended_by = setjmp(scenario_end);
	if (ended_by == 0) {
		psci_smp_sleep_boot_cpu();
	}
}

/* when the loop began (its first timer was set a tick after it), in ms after the entry */
static uint64_t
began_ms(void)
{
	return first_cval == 0 ? 0 : (first_cval - TICK - t0) * 1000 / FREQ;
}

/* the clock hook and the priority mask, each once and in pairs, around every WFI; and back through arm_init_cpu() */
static void
check_pairs(void)
{
	CHECK(ended_by == 1, "the sleep did not end through arm_init_cpu() (%d)", ended_by);
	CHECK(n_arm_init == 1 && arm_init_cdp == &fake_cpu_data[0], "arm_init_cpu() %u times, with cpu %ld's data", n_arm_init,
	    arm_init_cdp ? (long)(arm_init_cdp - fake_cpu_data) : -1L);
	CHECK(n_clock_true == 1 && n_clock_false == 1, "the clock hook: %u x true, %u x false", n_clock_true, n_clock_false);
	CHECK(n_gic_enter == 1 && n_gic_exit == 1, "gic sleep_enter %u, sleep_exit %u", n_gic_enter, n_gic_exit);
	CHECK(seq_clock_true < seq_clock_false && seq_gic_enter < seq_gic_exit, "true before false, enter before exit");
	CHECK(seq_clock_false < seq_arm_init && seq_gic_exit < seq_arm_init, "both put back before arm_init_cpu()");
	if (n_wfi != 0) {
		CHECK(seq_clock_true < seq_first_wfi && seq_gic_enter < seq_first_wfi, "both set before the first WFI");
		CHECK(seq_last_wfi < seq_clock_false && seq_last_wfi < seq_gic_exit, "both put back after the last WFI");
	}
	CHECK(wfi_clock_awake == 0 && wfi_unmasked == 0, "%u WFIs outside the clock hook's sleep, %u outside the mask",
	    wfi_clock_awake, wfi_unmasked);
	CHECK(eoi_wrong == 0, "%u ends of an interrupt that was not acknowledged (or twice)", eoi_wrong);
	CHECK(cval_bad == 0, "%u timer settings not within a tick ahead", cval_bad);
}

static void
check_woken(const char *reason, uint64_t from_ms, uint64_t to_ms)
{
	uint64_t ms = psci_sleep_last_ticks * 1000 / FREQ;
	char line[160];

	check_pairs();
	CHECK(psci_sleep_last_reason != NULL && strcmp(psci_sleep_last_reason, reason) == 0, "woken by \"%s\", not \"%s\"",
	    psci_sleep_last_reason ? psci_sleep_last_reason : "(none)", reason);
	snprintf(line, sizeof(line), "woken by %s;", reason);
	CHECK(logged(line), "said: %s", line);
	CHECK(ms >= from_ms && ms <= to_ms, "awake after %llu ms, not within %llu..%llu", (unsigned long long)ms,
	    (unsigned long long)from_ms, (unsigned long long)to_ms);
}

/* ---- the other cores' way off --------------------------------------------------------------------------------------- */

/*
 * Every core but the boot processor, at the system's sleep (GenericARMCPU::quiesceCPU() -> psci_smp_cpu_sleep()): by
 * the time it asks the firmware for CPU_OFF it has said it goes (cpu_sleep_token, which xnu-8796's cpu_exit_wait()
 * waits for with no limit: without it the boot processor hung there, interrupts off), masked its interrupts and timer,
 * put away its own part of the GIC -- and left the drivers' shared interrupts alone (no quiesce: upstream's woke without
 * storage, screen and touch).
 */
static void
every_core_says_it_goes_before_off(void)
{
	setup("syssleep=1");
	for (int cpu = 1; cpu < fake_ncpus; cpu++) {
		fake_cpu_data[cpu].cpu_sleep_token = 0;
		fake_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_ENABLE);      /* (its timer running, as a core's is) */
		fake_writes_clear();
		fake_this_cpu = cpu;
		if (setjmp(core_gone) == 0) {
			psci_smp_cpu_sleep();
			CHECK(false, "cpu %d came back from psci_smp_cpu_sleep()", cpu);
		}
		CHECK(off_token[cpu] == ARM_CPU_ON_SLEEP_PATH, "cpu %d asked for CPU_OFF with token 0x%x", cpu, off_token[cpu]);
		CHECK(off_stage[cpu] == PSCI_SMP_CPU_OFF, "cpu %d's stage at CPU_OFF: %u", cpu, off_stage[cpu]);
		CHECK(off_shutdowns[cpu] == 1, "cpu %d put its GIC part away %u times before CPU_OFF", cpu, off_shutdowns[cpu]);
		CHECK(off_daif[cpu] && off_timer_masked[cpu], "cpu %d: interrupts masked %d, timer masked %d", cpu, off_daif[cpu],
		    off_timer_masked[cpu]);
		CHECK(off_quiesces[cpu] == 0, "cpu %d: the drivers' SPIs were disabled (%u)", cpu, off_quiesces[cpu]);
	}
	fake_this_cpu = 0;
	CHECK(off_calls == 6, "CPU_OFF %u times", off_calls);
	CHECK(quiesces == 0, "the drivers' interrupts disabled %u times", quiesces);
	CHECK(log_count("hakios: sleep: cpu ") == 6 && logged("hakios: sleep: cpu 6 switches off"), "each said so");
}

/* ... while a core that ends the system (psci_smp_cpu_off(): the return to the loader) takes them with it, no token */
static void
system_end_still_quiesces(void)
{
	setup("syssleep=1");
	fake_cpu_data[3].cpu_sleep_token = 0;
	fake_this_cpu = 3;
	if (setjmp(core_gone) == 0) {
		psci_smp_cpu_off();
	}
	fake_this_cpu = 0;
	CHECK(off_calls == 1, "CPU_OFF %u", off_calls);
	CHECK(off_quiesces[3] == 1 && off_shutdowns[3] == 1, "quiesced %u, shut down %u before CPU_OFF", off_quiesces[3],
	    off_shutdowns[3]);
	CHECK(off_token[3] == 0, "no sleep token for an end: 0x%x", off_token[3]);
}

/* ---- the boot processor waits for the others: for each one, its token and then the firmware's OFF, 2 s at most ----- */

static void
waits_for_slow_cores(void)
{
	setup("syssleep=1 sleep_wake_after=1");
	token_at[1] = MS(300), off_at[1] = MS(350);
	token_at[2] = MS(100), off_at[2] = MS(150);
	sleep_once();
	check_woken("sleep_wake_after", 1000, 1100);
	CHECK(began_ms() >= 350 && began_ms() <= 351, "the sleep began %llu ms after the entry, not once cpu 1 was off (350)",
	    (unsigned long long)began_ms());
	CHECK(affinity_calls[1] > 1, "the firmware asked about cpu 1 %u times: not waited for", affinity_calls[1]);
	CHECK(logged("the system sleeps (0 processors still on)"), "none still on");
}

/* a core that never says it goes and that the firmware says is on: waited for 2 s, then counted as on; the sleep goes on */
static void
silent_core_counted_and_bounded(void)
{
	setup("syssleep=1 sleep_wake_after=1");
	token_at[4] = NEVER, off_at[4] = NEVER;
	sleep_once();
	check_woken("sleep_wake_after", 1000, 1100);
	CHECK(began_ms() >= 2000 && began_ms() <= 2001, "waited %llu ms for the silent core, not 2000", (unsigned long long)began_ms());
	CHECK(logged("the system sleeps (1 processor still on)"), "counted as on");
}

static void
two_silent_cores(void)
{
	setup("syssleep=1 sleep_wake_after=1");
	token_at[2] = off_at[2] = NEVER;
	token_at[5] = off_at[5] = NEVER;
	sleep_once();
	check_woken("sleep_wake_after", 1000, 1100);
	CHECK(began_ms() >= 4000 && began_ms() <= 4002, "waited %llu ms for two silent cores, not 2 x 2000",
	    (unsigned long long)began_ms());
	CHECK(logged("the system sleeps (2 processors still on)"), "both counted");
}

/* a core that said it goes but that the firmware never sees off: 2 s too, counted as on */
static void
token_but_firmware_says_on(void)
{
	setup("syssleep=1 sleep_wake_after=1");
	off_at[3] = NEVER;
	sleep_once();
	check_woken("sleep_wake_after", 1000, 1100);
	CHECK(began_ms() >= 2000 && began_ms() <= 2001, "waited %llu ms, not 2000", (unsigned long long)began_ms());
	CHECK(logged("the system sleeps (1 processor still on)"), "counted as on");
}

/*
 * A firmware that cannot tell (AFFINITY_INFO not supported): the tokens are all there is -- a core whose token comes
 * at 300 ms is waited for until then, and nothing after it.
 */
static void
firmware_cannot_tell(void)
{
	setup("syssleep=1 sleep_wake_after=1");
	affinity_answer = -1;
	token_at[2] = MS(300);
	sleep_once();
	check_woken("sleep_wake_after", 1000, 1100);
	CHECK(began_ms() >= 300 && began_ms() <= 301, "waited %llu ms, not until cpu 2's token (300)", (unsigned long long)began_ms());
	CHECK(logged("the system sleeps (0 processors still on)"), "none counted");
}

/* ---- what wakes it ---------------------------------------------------------------------------------------------------- */

static void
wake_by_power_key(void)
{
	setup("syssleep=1 sleep_wake_after=60");
	power_from = MS(7250), power_until = MS(7550);
	sleep_once();
	check_woken("the power key", 7250, 7351);
	CHECK(umi_keys_woke, "the press is handed to the keys' thread (umi_keys_woke)");
}

static void
wake_by_usb_power(void)
{
	setup("syssleep=1 sleep_wake_after=60");
	vbus_from = MS(12500);
	sleep_once();
	check_woken("USB power (a cable)", 12500, 12601);
	CHECK(!umi_keys_woke, "no power key press made up");
}

/* a wake powerd asked for (psci_sleep_wake_at, mach time), 30 s after the entry; and one already past: at the first look */
static void
wake_asked_for(void)
{
	setup("syssleep=1 sleep_wake_after=300");
	psci_sleep_wake_at = fake_now_ns + 30 * NSEC_PER_SEC;
	sleep_once();
	check_woken("the wake asked for", 30000, 30101);
	CHECK(logged(", the wake asked for in 30 s"), "said when");
	CHECK(wake_abstime == fake_now_ns, "mach time on waking is the entry's: %llu", (unsigned long long)wake_abstime);
}

static void
wake_asked_for_already_past(void)
{
	setup("syssleep=1 sleep_wake_after=300");
	psci_sleep_wake_at = fake_now_ns - 5 * NSEC_PER_SEC;
	sleep_once();
	check_woken("the wake asked for", 100, 201);
}

static void
wake_after_sleep_wake_after(void)
{
	setup("syssleep=1 sleep_wake_after=20");
	sleep_once();
	check_woken("sleep_wake_after", 20000, 20101);
	CHECK(logged("; no wake asked for"), "said there was none");
}

/* the power key not answering: 50 looks in a row (5 s) wake it -- nothing else would */
static void
wake_after_key_misses(void)
{
	setup("syssleep=1 sleep_wake_after=60");
	keyfail_from = MS(3000);
	sleep_once();
	check_woken("the power key has not answered for 5 s", 7800, 8101);
	CHECK(logged("; 50 power-key reads failed"), "50 failed reads said");
}

/* ... in a row: one answer among them starts the count again */
static void
key_misses_reset_by_an_answer(void)
{
	setup("syssleep=1 sleep_wake_after=20");
	keyfail_from = MS(1000);
	keyok_every = 40;
	sleep_once();
	check_woken("sleep_wake_after", 20000, 20101);
}

static void
wake_for_the_loaders_stop(void)
{
	setup("syssleep=1 sleep_wake_after=60");
	stop_from = MS(4200);
	sleep_once();
	check_woken("the host asks for the run to end", 4200, 4301);
}

/* loader_return_wall=1: the run's end, counted on the counter that runs on asleep, wakes the system for it */
static void
wake_for_the_runs_end(void)
{
	setup("syssleep=1 sleep_wake_after=60");
	runover_from = MS(5200);
	sleep_once();
	check_woken("the run's end (loader_return_after by the counter, loader_return_wall=1)", 5200, 5301);
}

/* USB power already there when the sleep began (it came after the gate): no WFI at all, and the hooks still in pairs */
static void
refused_late_usb_power(void)
{
	setup("syssleep=1 sleep_wake_after=60");
	vbus_from = 0;
	sleep_once();
	check_woken("USB power was there already (it came after the sleep was decided): no sleep", 0, 1);
	CHECK(n_wfi == 0, "%u WFIs", n_wfi);
}

static void
refused_late_otg_vbus(void)
{
	setup("syssleep=1 sleep_wake_after=60");
	otg_vbus = 1;
	sleep_once();
	check_woken("USB power was there already (it came after the sleep was decided): no sleep", 0, 1);
	CHECK(n_wfi == 0, "%u WFIs", n_wfi);
}

/* ---- the loop's cadence ------------------------------------------------------------------------------------------- */

/*
 * A look every 100 ms (the timer armed a tick ahead, acknowledged and ended each time, masked between looks), and the
 * watchdog fed and the heartbeat raised every 10 s -- the first time 10 s after the loop began -- for a minute.
 */
static void
tick_and_watchdog_cadence(void)
{
	setup("syssleep=1 sleep_wake_after=60");
	sleep_once();
	check_woken("sleep_wake_after", 60000, 60101);
	CHECK(nlooks >= 599 && nlooks <= 601, "%u looks in a minute", nlooks);
	for (unsigned i = 1; i < nlooks; i++) {
		uint64_t gap = look_t[i] - look_t[i - 1];

		if (gap < TICK || gap > TICK + MS(1)) {
			CHECK(false, "looks %u and %u are %llu us apart", i - 1, i, (unsigned long long)(gap * 1000000 / FREQ));
			break;
		}
	}
	CHECK(eoi_timer == nlooks, "the timer ended %u times for %u looks", eoi_timer, nlooks);
	CHECK(fake_write_count("CNTV_CTL_EL0") >= 2 * nlooks, "the timer enabled and masked each look");
	/* (12-07) fed at the first look (100 ms in), then every 10 s: 6 or 7 feeds in a minute */
	CHECK(nfeeds >= 6 && nfeeds <= 7, "fed %u times in a minute", nfeeds);
	CHECK(nfeeds > 0 && feed_t[0] - (first_cval - TICK - t0) >= MS(100) && feed_t[0] - (first_cval - TICK - t0) <= MS(201),
	    "the first feed %llu ms after the loop began (at the first look)",
	    nfeeds ? (unsigned long long)((feed_t[0] - (first_cval - TICK - t0)) * 1000 / FREQ) : 0ull);
	for (unsigned i = 1; i < nfeeds; i++) {
		uint64_t gap = feed_t[i] - feed_t[i - 1];

		CHECK(gap >= MS(10000) && gap <= MS(10101), "feeds %u and %u are %llu ms apart", i - 1, i,
		    (unsigned long long)(gap * 1000 / FREQ));
	}
	CHECK(logged(" s and 600 looks: woken by sleep_wake_after; 0 WFIs ended early"), "said: 600 looks, none early");
}

/* WFIs ended by something else: back to WFI with the same deadline (no extra look), counted; an interrupt past the mask ended */
static void
early_wakes_go_back_to_sleep(void)
{
	setup("syssleep=1 sleep_wake_after=10");
	spurious_every = 3;
	other_at_wfi = 7;
	other_iar = 100;
	sleep_once();
	check_woken("sleep_wake_after", 10000, 10101);
	CHECK(nlooks >= 99 && nlooks <= 101, "%u looks in 10 s", nlooks);
	CHECK(logged("1 other interrupts taken (the last 100)"), "the other interrupt counted");
	CHECK(fake_written("ICC_EOIR1_EL1", 100), "... and ended");
	CHECK(!logged(" 0 WFIs ended early"), "the early ends counted");
}

/* ---- the books ----------------------------------------------------------------------------------------------------- */

/* two sleeps: counted, how long by the counter, why; the boot processor's token; a second sleep without a clock hook */
static void
wake_bookkeeping(void)
{
	setup("syssleep=1 sleep_wake_after=20");
	sleep_once();
	check_woken("sleep_wake_after", 20000, 20101);
	CHECK(psci_sleep_count == 1, "count %u", psci_sleep_count);
	CHECK(fake_cpu_data[0].cpu_sleep_token == ARM_CPU_ON_SLEEP_PATH, "the boot processor's token");
	CHECK(psci_sleep_last_ticks >= MS(20000) && psci_sleep_last_ticks <= MS(20101), "ticks %llu",
	    (unsigned long long)psci_sleep_last_ticks);
	psci_sleep_clock_hook = NULL;
	sleep_once();
	CHECK(ended_by == 1 && psci_sleep_count == 2, "the second sleep: ended %d, count %u", ended_by, psci_sleep_count);
	CHECK(n_clock_true == 0 && n_clock_false == 0, "no hook, no call");
}

/* ---- the whole system's off and reset (w18-lowbatt: the end of a low-battery shutdown, loader_return.c) ----------- */

/* SYSTEM_OFF asks the firmware for 0x84000008 and SYSTEM_RESET for 0x84000009, nothing in x1..x3; a refusal comes back */
static void
system_off_and_reset_calls(void)
{
	int64_t off, reset;

	setup("");
	off = psci_smp_system_off();
	reset = psci_smp_system_reset();
	CHECK(nsystem == 2, "%u system calls, not 2", nsystem);
	CHECK(system_call[0][0] == 0x84000008u && system_call[0][1] == 0 && system_call[0][2] == 0 && system_call[0][3] == 0,
	    "SYSTEM_OFF asked as %#llx (%#llx %#llx %#llx)", (unsigned long long)system_call[0][0],
	    (unsigned long long)system_call[0][1], (unsigned long long)system_call[0][2], (unsigned long long)system_call[0][3]);
	CHECK(system_call[1][0] == 0x84000009u && system_call[1][1] == 0 && system_call[1][2] == 0 && system_call[1][3] == 0,
	    "SYSTEM_RESET asked as %#llx", (unsigned long long)system_call[1][0]);
	CHECK(off == -3 && reset == -1, "the refusals came back as %lld and %lld, not -3 and -1", (long long)off,
	    (long long)reset);
}

/* Model a QTimer whose virtual frame is writable but whose SPI may be owned elsewhere. */
static void
rail_pc_setup(bool allow_irq)
{
	static uint32_t timer[(0x1000 + PAGE_SIZE) / sizeof(uint32_t)];

	setup("");
	psci_idle_start();
	CHECK(!psci_idle_wanted() && !fake_nstarted && !psci_idle_hook, "rail power collapse is opt-in");
	timer[QT_CNTACR0 / 4] = QT_ACR_RVCT | QT_ACR_RWVT;
	fake_io_region(QTIMER_CTL_PHYS, timer, sizeof(timer));
	own_timer_irq = allow_irq;
	boot_args = "cpu_suspend=0x82";          /* the boot processor and one secondary */
	psci_idle_start();
	CHECK(psci_idle_wanted() && fake_nstarted == 1 && fake_started[0] == idle_setup, "single setup task");
	if (fake_nstarted == 1) fake_started[0](NULL, 0);
	CHECK(timer_irqs == 1, "attach exactly once");
}

static void
rail_pc_no_interrupt(void)
{
	rail_pc_setup(false);
	CHECK(!psci_idle_hook && !suspend_calls, "no idle hook without a wake interrupt");
}

static void
rail_pc_deadline(void)
{
	rail_pc_setup(true);
	CHECK(psci_idle_hook == idle_hook && idle.min_ticks == 10000000, "10 ms in the fake clock's nanoseconds");
	if (!psci_idle_hook) return;
	fake_cpu_data[0].rtcPop = EndOfAllTime;
	psci_processor_idle(NULL, true, NULL);
	CHECK(!suspend_calls, "never suspend the boot processor");
	fake_this_cpu = 1;
	fake_cpu_data[1].rtcPop = mach_absolute_time() + 9999999;
	psci_processor_idle(NULL, true, NULL);
	CHECK(!suspend_calls && idle.too_soon[1] == 1, "one tick below the threshold");
	fake_cpu_data[1].rtcPop = mach_absolute_time() + 10000000;
	psci_processor_idle(NULL, true, NULL);
	CHECK(suspend_calls == 1 && idle.not_entered[1] == 1 && idle.last_status[1] == -3,
	    "at the threshold the firmware can still decline");
	CHECK(!idle.down[1] && !idle.want[1] && !idle.pop[1] && qt_read(QT_CNTV_CTL) == QT_CTL_IMASK,
	    "cancel deadline and mask the timer after refusal");
}

static const struct fake_scenario scenarios[] = {
	{ "rail_pc_no_interrupt", rail_pc_no_interrupt },
	{ "rail_pc_deadline", rail_pc_deadline },
	{ "system_off_and_reset_calls", system_off_and_reset_calls },
	{ "every_core_says_it_goes_before_off", every_core_says_it_goes_before_off },
	{ "system_end_still_quiesces", system_end_still_quiesces },
	{ "waits_for_slow_cores", waits_for_slow_cores },
	{ "silent_core_counted_and_bounded", silent_core_counted_and_bounded },
	{ "two_silent_cores", two_silent_cores },
	{ "token_but_firmware_says_on", token_but_firmware_says_on },
	{ "firmware_cannot_tell", firmware_cannot_tell },
	{ "wake_by_power_key", wake_by_power_key },
	{ "wake_by_usb_power", wake_by_usb_power },
	{ "wake_asked_for", wake_asked_for },
	{ "wake_asked_for_already_past", wake_asked_for_already_past },
	{ "wake_after_sleep_wake_after", wake_after_sleep_wake_after },
	{ "wake_after_key_misses", wake_after_key_misses },
	{ "key_misses_reset_by_an_answer", key_misses_reset_by_an_answer },
	{ "wake_for_the_loaders_stop", wake_for_the_loaders_stop },
	{ "wake_for_the_runs_end", wake_for_the_runs_end },
	{ "refused_late_usb_power", refused_late_usb_power },
	{ "refused_late_otg_vbus", refused_late_otg_vbus },
	{ "tick_and_watchdog_cadence", tick_and_watchdog_cadence },
	{ "early_wakes_go_back_to_sleep", early_wakes_go_back_to_sleep },
	{ "wake_bookkeeping", wake_bookkeeping },
};
FAKE_MAIN(scenarios)
