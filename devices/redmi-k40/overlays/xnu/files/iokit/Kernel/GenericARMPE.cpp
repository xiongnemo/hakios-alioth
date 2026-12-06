/*
 * GenericARMPE: a minimal platform expert for non-Apple ARMv8 boards.
 *
 * On Apple hardware the platform expert comes from a closed kext
 * (AppleARMPlatform). Without one, IOKit falls through to IOPanicPlatform
 * ("Unable to find driver for this platform"). This class is the least that
 * lets IOKit start on a board described by a loader-built device tree:
 * it publishes the device-tree nodes as nubs and names the machine.
 *
 * (W8, 12-06) With boot-arg syssleep=1 it also takes the system to sleep and back (the processors' part of
 * IOCPUSleepKernel(), the wakes powerd asks for, the time of day on the counter), from oosexgang/hakios-xnu-kernel
 * common 8637bd1a: sleep: the system sleeps (syssleep=1), made for xnu-8796; and with clock_floor=1 the calendar never
 * starts before this kernel's build, from 5cfba6b0 (the clock no longer starts in 1970 when nothing gives the time).
 */
extern "C" {
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>
#include <kern/cpu_number.h>
}
#include <machine/machine_routines.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOPlatformActions.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOCPU.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <kern/clock.h>
#include <kern/thread_call.h>

#include "MiniDrivers.h"
void MiniIOReportStart(void);       /* iokit/Kernel/MiniIOReport.cpp: IOReportHub (ioreport=1; from upstream common aae6e8b9) */
#if defined(GENERIC_PSCI_SMP)
/* osfmk/arm64/psci_smp.c (its header is not one IOKit sees) */
extern "C" bool psci_idle_wanted(void);
extern "C" void psci_processor_idle(void *cpu_id, boolean_t enter, uint64_t *new_timeout_ticks);
#endif

extern "C" {
kern_return_t processor_start(processor_t processor);
kern_return_t processor_exit(processor_t processor);
extern uint32_t processor_avail_count;

/* osfmk/arm64/psci_smp.c and gic_v3_irq.c */
void psci_smp_init(void);
kern_return_t psci_smp_start_cpu(int cpu);
void psci_smp_cpu_running(void);
void psci_smp_cpu_off(void) __dead2;
void gic_v3_irq_signal(uint32_t phys_id);

/* the system's sleep (W8, syssleep=1): osfmk/arm64/psci_smp.c, loader_return.c, bsd/dev/umi_keys.c, hakios.otg.c, alioth_mdm.c */
void psci_smp_cpu_sleep(void) __dead2;
void psci_smp_sleep_boot_cpu(void) __dead2;
extern uint64_t psci_sleep_wake_at;
extern uint32_t psci_sleep_count;
extern uint64_t psci_sleep_last_ticks;
extern const char *psci_sleep_last_reason;
void loader_log_line(const char *line);        /* the log the loader keeps whole */
uint64_t ml_get_hwclock(void);
bool umi_keys_sleep_ready(void);
int umi_keys_sleep_vbus(void);
int hakios_otg_vbus(void);
int umi_modem_state(void);
/* every processor runs: the root domain may let the system sleep (iokit/Kernel/IOPMrootDomain.cpp, xnu-device.patch) */
bool hakios_cpus_ready;
bool hakios_sleep_refused(void);

/* the kernel's version string, with the date it was built (libkern/version.h, which the build makes from a template) */
extern const char version[];
}

static bool sysSleepWanted(void);
static void cpusReady(thread_call_param_t, thread_call_param_t);
static void scheduledWake(void);
static void registerWakeSettings(void);
static void sleepCheck(thread_call_param_t, thread_call_param_t);

/*
 * GenericARMCPU: registers a device-tree CPU node with the kernel. The closed
 * AppleARMCPU driver does this on Apple hardware; without it the kernel waits
 * forever for the CPU count (ml_wait_max_cpus) and never calls
 * cpu_machine_init() on the boot processor.
 *
 * The other processors are started through the firmware (PSCI CPU_ON, see
 * osfmk/arm64/psci_smp.c) and signalled with interrupts of the GIC
 * (osfmk/arm64/gic_v3_irq.c). How many there are is the device tree's and the
 * boot-arg cpus=N's to say (ml_parse_cpu_topology()); with one, nothing of
 * that is used.
 */
class GenericARMCPU : public IOCPU
{
	OSDeclareDefaultStructors(GenericARMCPU);

	uint32_t physID;        /* the device tree's "reg": the low affinity fields of the core's MPIDR */

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual void initCPU(bool boot) APPLE_KEXT_OVERRIDE;
	virtual void quiesceCPU(void) APPLE_KEXT_OVERRIDE;
	virtual kern_return_t startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr) APPLE_KEXT_OVERRIDE;
	virtual void haltCPU(void) APPLE_KEXT_OVERRIDE;
	virtual void signalCPU(IOCPU * target) APPLE_KEXT_OVERRIDE;
	virtual const OSSymbol * getCPUName(void) APPLE_KEXT_OVERRIDE;

	static int cpuNumberOfNub(IOService * nub);
	void run(void);
};

OSDefineMetaClassAndStructors(GenericARMCPU, IOCPU);

/* every CPU object made, by the kernel's number (kept: the kernel has their addresses as the cpus' ids) */
static GenericARMCPU * gCPUs[MAX_CPUS];

/* The kernel's number for the processor of a /cpus node, -1 if it is not to be used (boot-arg cpus=N). */
int
GenericARMCPU::cpuNumberOfNub(IOService * nub)
{
	OSData * reg = OSDynamicCast(OSData, nub->getProperty("reg"));

	if (nub->getProperty("state") == NULL || reg == NULL || reg->getLength() < sizeof(uint32_t)) {
		return -1;
	}
	return ml_get_cpu_number(*(const uint32_t *)reg->getBytesNoCopy());
}

/* Registers the processor; run() starts it. */
bool
GenericARMCPU::start(IOService * provider)
{
	ml_processor_info_t info;
	perfmon_interrupt_handler_func pmi_handler = NULL;
	int cpu = cpuNumberOfNub(provider);

	if (cpu < 0 || !IOCPU::start(provider)) {
		return false;
	}
	const ml_topology_cpu_t * topology = &ml_get_topology_info()->cpus[cpu];

	physID = topology->phys_id;
	setCPUNumber((UInt32)cpu);

	bzero(&info, sizeof(info));
	info.cpu_id = (cpu_id_t)this;
	info.log_id = getCPUNumber();
	info.phys_id = physID;
	info.cluster_id = topology->cluster_id;
	info.cluster_type = topology->cluster_type;
#if defined(GENERIC_PSCI_SMP)
	/* (boot-arg cpu_suspend=MASK: the idle notifier, through which a platform driver may power a core down) */
	if (psci_idle_wanted()) {
		info.processor_idle = psci_processor_idle;
	}
#endif
	if (ml_processor_register(&info, &machProcessor, &ipi_handler, &pmi_handler) != KERN_SUCCESS) {
		IOLog("GenericARMCPU: ml_processor_register failed\n");
		return false;
	}

	setCPUState(kIOCPUStateUninitalized);
	registerService();
	IOLog("GenericARMCPU: cpu %u (phys id 0x%x) registered\n", (unsigned)getCPUNumber(), physID);
	return true;
}

/*
 * The boot processor: runs cpu_machine_init() -> initCPU(true) on it, right here.
 * Any other: cpu_start() -> startCPU(), and the new core comes to initCPU() by itself.
 */
void
GenericARMCPU::run(void)
{
	processor_start(machProcessor);
}

/*
 * On the processor itself, with its interrupts off, when it joins (or rejoins) the scheduler. BOOT is false only when it
 * comes back from the system's sleep (cpu_machine_init(): its StartedState is kept): the boot processor from
 * psci_smp_sleep_boot_cpu(), the others through CPU_ON from IOCPUSleepKernel().
 */
void
GenericARMCPU::initCPU(bool boot)
{
	/* The interrupt controller and timer were set up in arm_init / arm_init_cpu (pe_init_fiq). */
	setCPUState(kIOCPUStateRunning);
	if (!boot && getCPUNumber() == (UInt32)master_cpu && ml_is_quiescing()) {
		/* (W8 sleep) the platform's actions for waking, where AppleARMSMP's PE_cpu_machine_init() runs them */
		IOCPURunPlatformActiveActions();
	}
	if (ml_get_cpu_count() > 1) {
		psci_smp_cpu_running();
		/*
		 * A processor takes no signals until it has handled an interrupt for one
		 * (cpu_signal_handler() lifts SIGPdisabled), and until then it does not go to
		 * sleep when idle either: send it its first.
		 */
		gic_v3_irq_signal(physID);
	}
	if (!boot) {
		char line[64];

		snprintf(line, sizeof(line), "hakios: sleep: cpu %u is back\n", (unsigned)getCPUNumber());
		loader_log_line(line);
	}
}

/*
 * On the processor itself, at the end of processor_exit() (cpu_sleep()), interrupts off: it is to stop, for good or
 * until the system wakes. Any other than the boot processor says it goes (cpu_sleep_token, which cpu_exit_wait() waits
 * for -- in xnu-8796 for ever: the token is set on every way here) and is switched off with the drivers' interrupts left
 * on (psci_smp_cpu_sleep(); until 12-06 psci_smp_cpu_off(), which disabled them all and set no token: syssleep=1 hung).
 * The boot processor comes here only when the system sleeps (haltCPU() with syssleep=1, the last processor to go): it
 * sleeps in osfmk/arm64/psci_smp.c and goes on from there the way Apple's do on waking (arm_init_cpu()). (W8, from
 * oosexgang/hakios-xnu-kernel common 8637bd1a: sleep: the system sleeps (syssleep=1).)
 */
void
GenericARMCPU::quiesceCPU(void)
{
	if (getCPUNumber() != (UInt32)master_cpu) {
		setCPUState(kIOCPUStateStopped);
		psci_smp_cpu_sleep();
	}
	/* (the platform's actions for sleeping, where AppleARMSMP's PE_cpu_machine_quiesce() runs them) */
	IOCPURunPlatformQuiesceActions();
	psci_smp_sleep_boot_cpu();
}

kern_return_t
GenericARMCPU::startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr)
{
	return psci_smp_start_cpu((int)getCPUNumber());
}

/*
 * IOCPUSleepKernel(), for each processor that runs, the boot processor last. Any other is taken down
 * (processor_exit()). The boot processor only with boot-arg syssleep=1 (W8): processor_exit() of it is where the system
 * sleeps (cpu_sleep() -> quiesceCPU()), and it returns once the system is awake again -- as AppleARMSMP's PE_cpu_halt()
 * has it on xnu-8796. Without syssleep=1 nothing happens for the boot processor, as before (the root domain refuses
 * the sleep then anyway: gSleepDisabledFlag).
 */
void
GenericARMCPU::haltCPU(void)
{
	char line[200];
	bool boot = getCPUNumber() == (UInt32)master_cpu;
	static thread_call_t check;

	if (boot && !sysSleepWanted()) {
		return;
	}
	/* (the loader's log has where a sleep got to) */
	snprintf(line, sizeof(line), "hakios: sleep: cpu %u to go%s\n", (unsigned)getCPUNumber(),
	    boot ? ", the boot processor, last" : "");
	loader_log_line(line);
	if (!boot) {
		processor_exit(machProcessor);
		return;
	}
	scheduledWake();
	if (check == NULL) {
		check = thread_call_allocate(sleepCheck, NULL);
	}
	processor_exit(machProcessor);

	/* awake: IOCPUSleepKernel() starts the others when this returns, and the root domain moves the calendar on */
	uint64_t frequency = __builtin_arm_rsr64("CNTFRQ_EL0"), ticks = psci_sleep_last_ticks;

	snprintf(line, sizeof(line), "hakios: sleep: the boot processor is back (sleep %u: %llu.%01llu s by the counter, woken "
	    "by %s): the others are started now\n", psci_sleep_count, frequency ? ticks / frequency : 0,
	    frequency ? ticks * 10 / frequency % 10 : 0, psci_sleep_last_reason ? psci_sleep_last_reason : "?");
	loader_log_line(line);
	if (check != NULL) {
		uint64_t deadline;

		clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(check, deadline);
	}
}

void
GenericARMCPU::signalCPU(IOCPU * target)
{
	gic_v3_irq_signal(((GenericARMCPU *)target)->physID);
}

const OSSymbol *
GenericARMCPU::getCPUName(void)
{
	char name[32];
	snprintf(name, sizeof(name), "Primary%u", (unsigned)getCPUNumber());
	return OSSymbol::withCString(name);
}

class GenericARMPE : public IODTPlatformExpert
{
	OSDeclareDefaultStructors(GenericARMPE);

public:
	virtual IOService * probe(IOService * provider, SInt32 * score) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual const char * deleteList(void) APPLE_KEXT_OVERRIDE;
	virtual const char * excludeList(void) APPLE_KEXT_OVERRIDE;
	virtual bool getMachineName(char * name, int maxLength) APPLE_KEXT_OVERRIDE;
	virtual long getGMTTimeOfDay(void) APPLE_KEXT_OVERRIDE;
	virtual void setGMTTimeOfDay(long secs) APPLE_KEXT_OVERRIDE;
	virtual void getUTCTimeOfDay(clock_sec_t * secs, clock_nsec_t * nsecs) APPLE_KEXT_OVERRIDE;
	virtual void setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs) APPLE_KEXT_OVERRIDE;
};

#define super IODTPlatformExpert

OSDefineMetaClassAndStructors(GenericARMPE, IODTPlatformExpert);

IOService *
GenericARMPE::probe(IOService * provider, SInt32 * score)
{
	/*
	 * IODTPlatformExpert::probe() wants an IONameMatch against the root
	 * node; this expert is the only one built in, so it takes any board.
	 */
	if (!IOPlatformExpert::probe(provider, score)) {
		return NULL;
	}
	return this;
}

/* boot-arg syssleep=1 (W8): the system sleeps -- the same key the root domain reads (hakios.patch's IOPMrootDomain hunk) */
static bool
sysSleepWanted(void)
{
	static int wanted = -1;

	if (wanted < 0) {
		uint32_t value = 0;

		wanted = PE_parse_boot_argn("syssleep", &value, sizeof(value)) && value != 0;
	}
	return wanted != 0;
}

/*
 * (W8 sleep) Every processor the platform made runs: the root domain may let the system sleep (hakios_cpus_ready, the
 * gate in iokit/Kernel/IOPMrootDomain.cpp through xnu-device.patch). On xnu-8796 IOCPUSleepKernel() takes down the
 * processors whose IOCPU says Running and starts again on waking those it stopped: one not started yet -- the slower
 * cores come 28 s after the rest (small_cores_after) -- would be left out of the sleep and started by its thread call
 * in the middle of it. From oosexgang/hakios-xnu-kernel common 8637bd1a (its cpusReady()), less ml_cpu_init_completed():
 * 12377 panics in IOCPUSleepKernel() without it, 8796 does not, and its clutch scheduler has no such hook. Looked at
 * again every second for a minute from when the last processors were started; syssleep=1 only.
 */
static void
cpusReady(thread_call_param_t, thread_call_param_t)
{
	static thread_call_t again;
	static unsigned int looks;
	unsigned int running = 0, count = 0, top = (unsigned int)ml_get_max_cpu_number() + 1;
	char states[MAX_CPUS + 1] = { };
	char line[200];

	for (unsigned int number = 0; number < MAX_CPUS && number < top; number++) {
		UInt32 state = gCPUs[number] != NULL ? gCPUs[number]->getCPUState() : (UInt32)kIOCPUStateUnregistered;

		states[number] = "-usR"[state < kIOCPUStateCount ? state : 0];
		count += gCPUs[number] != NULL;
		running += state == kIOCPUStateRunning;
	}
	looks++;
	if (running == count) {
		hakios_cpus_ready = true;
		snprintf(line, sizeof(line), "GenericARMPE: all %u processors are running (%s): the system may sleep (syssleep=1)\n",
		    count, states);
		loader_log_line(line);
		return;
	}
	if (looks == 1 || looks == 60) {
		snprintf(line, sizeof(line), "GenericARMPE: %u of %u processors are running (%s: R running, s stopped, u not yet, "
		    "- none)%s\n", running, count, states,
		    looks == 60 ? ": given up, the system does not sleep" : ": looked at again each second");
		loader_log_line(line);
	}
	if (looks < 60) {
		uint64_t deadline;

		if (again == NULL) {
			again = thread_call_allocate(cpusReady, NULL);
		}
		clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(again, deadline);
	}
}

/*
 * (W8 sleep) What refuses the system's sleep now, said once each time it changes; the root domain asks before every
 * sleep (iokit/Kernel/IOPMrootDomain.cpp checkSystemSleepAllowed(), xnu-device.patch), only with syssleep=1:
 *   - USB power from outside (a computer or a charger): the host's requests would go unanswered while the system
 *     sleeps, and the port's roles are not followed (hakios.otg.c; when it does not know, one read of the USB input);
 *   - the modem driver at work (mdm_cc, pcie2_mhi=2 or mdm_step; off in the daily line): its interrupts would wait;
 *   - cpu_suspend=MASK: a core in CPU_SUSPEND never says it goes (cpu_exit_wait() would wait for ever);
 *   - no power key the sleeping processor can read (umi_keys): only an alarm would wake the phone.
 * Each is looked at again when the system next tries to sleep. (A cable plugged in while asleep wakes it:
 * psci_smp_sleep_boot_cpu().)
 */
static bool
modemWanted(void)
{
	static int wanted = -1;

	if (wanted < 0) {
		uint32_t cc = 0, mhi = 0, step = 0;

		wanted = (PE_parse_boot_argn("mdm_cc", &cc, sizeof(cc)) && cc != 0) ||
		    (PE_parse_boot_argn("pcie2_mhi", &mhi, sizeof(mhi)) && mhi == 2) ||
		    (PE_parse_boot_argn("mdm_step", &step, sizeof(step)) && step != 0);
	}
	return wanted != 0;
}

bool
hakios_sleep_refused(void)
{
	static const char * said = "";
	const char * why = NULL;
	int vbus = hakios_otg_vbus();

	if (vbus < 0) {
		vbus = umi_keys_sleep_vbus();
	}
	if (vbus == 1) {
		why = "USB power is there (a computer or a charger)";
	} else if (modemWanted() || umi_modem_state() != 0) {
		why = "the modem driver is at work (mdm_cc, pcie2_mhi=2 or mdm_step)";
#if defined(GENERIC_PSCI_SMP)
	} else if (psci_idle_wanted()) {
		why = "cpu_suspend is set (a core in CPU_SUSPEND would never say it goes)";
#endif
	} else if (!umi_keys_sleep_ready()) {
		why = "no power key to wake it (umi_keys)";
	}
	if (why != said) {
		char line[160];

		said = why;
		snprintf(line, sizeof(line), "hakios: sleep: %s%s\n", why != NULL ? "refused: " : "nothing refuses it (USB power, "
		    "the modem, cpu_suspend, the power key looked at)", why != NULL ? why : "");
		loader_log_line(line);
	}
	return why != NULL;
}

bool
GenericARMPE::start(IOService * provider)
{
	if (!super::start(provider)) {
		return false;
	}
	IOLog("GenericARMPE: platform \"%s\"\n", provider->getName());

	/*
	 * super::start() published the /cpus children as nubs. Attach a CPU driver to each
	 * one the kernel has a number for, register them all -- that settles the CPU count --
	 * and then start them, the boot processor (number master_cpu) first.
	 */
	unsigned int count = 0;
	OSIterator * iter = getChildIterator(gIOServicePlane);
	if (iter != NULL) {
		OSObject * obj;
		while ((obj = iter->getNextObject()) != NULL) {
			IOService * nub = OSDynamicCast(IOService, obj);
			int number = nub ? GenericARMCPU::cpuNumberOfNub(nub) : -1;

			if (number < 0 || number >= MAX_CPUS || gCPUs[number] != NULL) {
				continue;
			}
			GenericARMCPU * cpu = new GenericARMCPU;
			if (cpu != NULL && cpu->init() && cpu->attach(nub)) {
				if (cpu->start(nub)) {
					gCPUs[number] = cpu;    /* kept: the kernel has its address as the cpu's id */
					count++;
					continue;
				}
				cpu->detach(nub);
			}
			if (cpu != NULL) {
				cpu->release();
			}
		}
		iter->release();
	}
	if (gCPUs[master_cpu] != NULL) {
		/* Unblocks everything that waits for the CPU count to be known. */
		ml_set_max_cpus(count);
		if (count > 1) {
			psci_smp_init();
		}
		/*
		 * The slower cores (an L2 access penalty, the loader's "small-core") are started 28 seconds
		 * later (boot-arg small_cores_after=S; 0: at once). With all seven from the start the lock
		 * screen came 1.5 s later than with the four big ones alone (26.5-27.0 s after the kernel
		 * began instead of 25.3-25.5: start-up's other work shares memory and cache with
		 * SpringBoard's), while that work as a whole was done earlier (34 s instead of 38). With
		 * the slower cores joining once the lock screen is there: 25.3 s and 36 s.
		 */
		uint32_t later = 28;
		static thread_call_t later_call;

		PE_parse_boot_argn("small_cores_after", &later, sizeof(later));
		gCPUs[master_cpu]->run();
		for (unsigned int number = 0; number < MAX_CPUS; number++) {
			if (gCPUs[number] != NULL && number != (unsigned int)master_cpu) {
				if (later != 0 && ml_get_topology_info()->cpus[number].l2_access_penalty != 0) {
					continue;
				}
				gCPUs[number]->run();
			}
		}
		if (later != 0) {
			uint64_t deadline;

			later_call = thread_call_allocate([](thread_call_param_t, thread_call_param_t) {
				for (unsigned int number = 0; number < MAX_CPUS; number++) {
					if (gCPUs[number] != NULL && ml_get_topology_info()->cpus[number].l2_access_penalty != 0) {
						gCPUs[number]->run();
					}
				}
				IOLog("GenericARMPE: the slower cores started too: %u processors running\n", processor_avail_count);
				if (sysSleepWanted()) {
					cpusReady(NULL, NULL);          /* (W8 sleep: from now on every processor should run) */
				}
			}, NULL);
			clock_interval_to_deadline(later, NSEC_PER_SEC, &deadline);
			thread_call_enter_delayed(later_call, deadline);
		} else if (sysSleepWanted()) {
			cpusReady(NULL, NULL);
		}
		if (count > 1) {
			IOLog("GenericARMPE: %u of %u processors are running\n", processor_avail_count, count);
		}
	}

	/* BSD looks the platform expert up by class (IOSecureBSDRoot). */
	registerService();

	/* Stand-ins for the closed graphics drivers that the iOS window server talks to. */
	MiniIOSurfaceStart(this);
	MiniIOMobileFramebufferStart(this);
	MiniAppleKeyStoreStart();
	MiniIONetworkStackStart();
	MiniIOReportStart();             /* (boot-arg ioreport=1: IOReportHub; nothing without it) */
	if (sysSleepWanted()) {
		registerWakeSettings();
	}
	return true;
}

/*
 * The time of day. There is no driver for a real-time clock here; whoever started the kernel
 * says what time it was then -- the boot-arg epoch= (seconds since 1970, put there by the
 * host scripts) or, failing that, the property boot-epoch of /chosen (the loader, from the
 * firmware's clock) -- and the kernel's own timer counts from there. Without either the
 * calendar starts in 1970, as before (with boot-arg clock_floor=1: at this kernel's build, below).
 *
 * (W8) With boot-arg syssleep=1 the time of day counts on the generic timer's counter (ml_get_hwclock()), which goes on
 * while the system sleeps, not on mach_absolute_time(), which stops: on waking xnu-8796 learns how long it slept from
 * this clock alone (clock_wakeup_calendar(), its legacy path: the time of day less the calendar). And to the
 * nanosecond (getUTCTimeOfDay()): in whole seconds every wake lost up to a second. From oosexgang/hakios-xnu-kernel
 * common 8637bd1a (its hwSeconds(); the nanoseconds are ours). Without syssleep=1 the same seconds as before.
 */
static int64_t gBootEpochNs;    /* the calendar, in ns since 1970, at which clockNanos() read zero; 0: no time given */
static bool gBootEpochKnown;

/* the clock the time of day counts from, in ns: mach_absolute_time() or, with syssleep=1, the counter that goes on */
static uint64_t
clockNanos(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(sysSleepWanted() ? ml_get_hwclock() : mach_absolute_time(), &ns);
	return ns;
}

/*
 * (W8, 12-06) Boot-arg clock_floor=1: with no time given, or one earlier than this kernel was built, the calendar
 * starts at the build -- a time we know to have passed -- instead of 1970, from which the network's first answer moves
 * it fifty-six years at once (upstream saw dasd walk its budgets forward in fifteen-minute steps for the rest of the
 * boot, a big core busy). The date is read from the kernel's version string ("Darwin Kernel Version 22.5.0: <what
 * `date` said at the build>; ..."), in whichever zone the build ran: one other than UTC or GMT is taken a day early,
 * so the floor is never later than the build was; a string that does not read as a date gives BUILD_DATE_EARLIEST.
 * From oosexgang/hakios-xnu-kernel common 5cfba6b0: the clock no longer starts in 1970 when nothing gives the time
 * (the kernel's half: its process 1 raising the clock from the volumes' times is not ported). 0 / absent: as before.
 */
#define BUILD_DATE_EARLIEST     1794960000L     /* 18 November 2026, when upstream wrote this: no right clock reads earlier */

/* the digits at *P, at most MAX of them, as a number (-1 for none); *P is moved past them */
static long
buildDateNumber(const char ** p, int max)
{
	long n = -1;

	for (int i = 0; i < max && **p >= '0' && **p <= '9'; i++, (*p)++) {
		n = (n < 0 ? 0 : n * 10) + (**p - '0');
	}
	return n;
}

static void
buildDateSpaces(const char ** p)
{
	while (**p == ' ') {
		(*p)++;
	}
}

/* the seconds since 1970 of the build date in VERSION, or 0 when it does not read as one */
static long
buildDateSeconds(const char * v)
{
	static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
	const char * p = v;
	long year = -1, month = 0, day, hour, minute, second;
	bool utc = false;

	if (p == NULL) {
		return 0;
	}
	while (*p != 0 && !(p[0] == ':' && p[1] == ' ')) {
		p++;
	}
	if (*p == 0) {
		return 0;
	}
	p += 2;
	buildDateSpaces(&p);
	for (int i = 0; i < 3; i++, p++) {      /* the day of the week */
		if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))) {
			return 0;
		}
	}
	buildDateSpaces(&p);
	for (int m = 0; m < 12 && month == 0; m++) {
		if (p[0] == months[3 * m] && p[1] == months[3 * m + 1] && p[2] == months[3 * m + 2]) {
			month = m + 1;
		}
	}
	if (month == 0) {
		return 0;
	}
	p += 3;
	buildDateSpaces(&p);
	day = buildDateNumber(&p, 2);
	buildDateSpaces(&p);
	hour = buildDateNumber(&p, 2);
	if (*p++ != ':') {
		return 0;
	}
	minute = buildDateNumber(&p, 2);
	if (*p++ != ':') {
		return 0;
	}
	second = buildDateNumber(&p, 2);
	if (day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 60 ||
	    *p != ' ') {
		return 0;
	}
	/* then words up to the year: AM or PM (a 12-hour `date`), the zone */
	for (int words = 0; words < 4; words++) {
		buildDateSpaces(&p);
		if (*p >= '0' && *p <= '9') {
			year = buildDateNumber(&p, 4);
			break;
		}
		if (p[0] == 'P' && p[1] == 'M' && p[2] == ' ') {
			hour += hour < 12 ? 12 : 0;
		} else if (p[0] == 'A' && p[1] == 'M' && p[2] == ' ') {
			hour = hour == 12 ? 0 : hour;
		} else if (((p[0] == 'U' && p[1] == 'T' && p[2] == 'C') || (p[0] == 'G' && p[1] == 'M' && p[2] == 'T')) &&
		    p[3] == ' ') {
			utc = true;
		}
		while (*p != 0 && *p != ' ' && *p != ';') {
			p++;
		}
		if (*p != ' ') {
			return 0;
		}
	}
	if (year < 2000 || year > 2099 || (*p != 0 && *p != ';' && *p != ' ')) {
		return 0;
	}
	/* days since 1 January 1970 of the civil date (the year counted from March, so that February comes last) */
	if (month <= 2) {
		year--;
	}
	long days = year * 365 + year / 4 - year / 100 + year / 400 + (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 +
	    day - 1 - 719468;
	return days * 86400 + hour * 3600 + minute * 60 + second - (utc ? 0 : 86400);
}

static void
findBootEpoch(void)
{
	uint64_t epoch = 0;
	uint32_t at_build = 0;
	const char * from = "epoch=";

	if (gBootEpochKnown) {
		return;
	}
	gBootEpochKnown = true;
	if (!PE_parse_boot_argn("epoch", &epoch, sizeof(epoch)) || epoch == 0) {
		IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		OSData * data = chosen ? OSDynamicCast(OSData, chosen->getProperty("boot-epoch")) : NULL;

		from = "the loader's boot-epoch";
		if (data != NULL && data->getLength() == sizeof(epoch)) {
			memcpy(&epoch, data->getBytesNoCopy(), sizeof(epoch));
		}
		OSSafeReleaseNULL(chosen);
	}
	if (PE_parse_boot_argn("clock_floor", &at_build, sizeof(at_build)) && at_build != 0) {
		long built = buildDateSeconds(version), earliest = built > BUILD_DATE_EARLIEST ? built : BUILD_DATE_EARLIEST;

		if (epoch < (uint64_t) earliest) {
			if (epoch == 0) {
				printf("GenericARMPE: no time given: the calendar starts at %ld, this kernel's build (clock_floor=1)\n",
				    earliest);
			} else {
				printf("GenericARMPE: %s (%llu) is before this kernel's build: the calendar starts at %ld instead "
				    "(clock_floor=1)\n", from, (unsigned long long) epoch, earliest);
			}
			epoch = (uint64_t) earliest;
		}
	}
	if (epoch != 0) {
		/* (whole seconds of uptime, as clock_get_system_microtime() gave them before 12-06) */
		gBootEpochNs = ((int64_t) epoch - (int64_t) (clockNanos() / NSEC_PER_SEC)) * (int64_t) NSEC_PER_SEC;
	}
}

long
GenericARMPE::getGMTTimeOfDay(void)
{
	findBootEpoch();
	if (gBootEpochNs == 0) {
		return 0;
	}
	return (long) ((gBootEpochNs + (int64_t) clockNanos()) / (int64_t) NSEC_PER_SEC);
}

void
GenericARMPE::setGMTTimeOfDay(long secs)
{
	gBootEpochNs = ((int64_t) secs - (int64_t) (clockNanos() / NSEC_PER_SEC)) * (int64_t) NSEC_PER_SEC;
	gBootEpochKnown = true;
}

/* (W8) syssleep=1: to the nanosecond, on the counter (above); else IOPlatformExpert's: the seconds above, 0 ns */
void
GenericARMPE::getUTCTimeOfDay(clock_sec_t * secs, clock_nsec_t * nsecs)
{
	int64_t now;

	if (!sysSleepWanted()) {
		super::getUTCTimeOfDay(secs, nsecs);
		return;
	}
	findBootEpoch();
	if (gBootEpochNs == 0) {
		*secs = 0;
		*nsecs = 0;
		return;
	}
	now = gBootEpochNs + (int64_t) clockNanos();
	*secs = (clock_sec_t) (now / (int64_t) NSEC_PER_SEC);
	*nsecs = (clock_nsec_t) (now % (int64_t) NSEC_PER_SEC);
}

void
GenericARMPE::setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs)
{
	if (!sysSleepWanted()) {
		super::setUTCTimeOfDay(secs, nsecs);
		return;
	}
	gBootEpochNs = (int64_t) secs * (int64_t) NSEC_PER_SEC + (int64_t) nsecs - (int64_t) clockNanos();
	gBootEpochKnown = true;
}

/*
 * (W8 sleep) Wakes asked for while the system sleeps: the alarms and powerd's maintenance, which on an iPhone the
 * real-time clock's driver takes (the same settings of the power management's root domain): a date for each kind, and
 * the debug wake so many seconds after sleeping (WakeRelativeToSleep, which a root process may set: pm_test debugwake).
 * The earliest of them is given to the sleeping processor as a deadline (osfmk/arm64/psci_smp.c psci_sleep_wake_at)
 * when the system goes to sleep: scheduledWake(), from haltCPU(). Registered with syssleep=1 only. From
 * oosexgang/hakios-xnu-kernel common 8637bd1a: sleep: the system sleeps (syssleep=1).
 */
enum { kWakeCalendar, kWakeMaintenance, kWakeSleepService, kWakeKinds };
static long gWakeUTC[kWakeKinds];       /* seconds since 1970; 0: none */
static long gWakeRelative;              /* seconds after sleeping; 0: none */

/* An IOPMCalendarStruct (UTC) in seconds since 1970; 0 for one without a year (a wake taken back). */
static long
calendarSeconds(const IOPMCalendarStruct * c)
{
	long y = (long) c->year, m = c->month, d = c->day;

	if (c->year == 0 || m < 1 || m > 12 || d < 1 || d > 31) {
		return 0;
	}
	/* days from 1970-01-01 to that date (the proleptic Gregorian calendar, Howard Hinnant's days_from_civil) */
	y -= m <= 2;
	long era = (y >= 0 ? y : y - 399) / 400;
	long yoe = y - era * 400;
	long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	long days = era * 146097 + doe - 719468;

	return days * 86400 + c->hour * 3600 + c->minute * 60 + c->second;
}

/* the kernel's calendar now, in seconds since 1970 (what powerd's dates are in) */
static long
calendarNow(void)
{
	clock_sec_t secs;
	clock_usec_t usecs;

	clock_get_calendar_microtime(&secs, &usecs);
	return (long) secs;
}

static IOReturn
wakeSetting(__unused OSObject * target, const OSSymbol * type, OSObject * value, uintptr_t refcon)
{
	OSData * data = OSDynamicCast(OSData, value);
	OSNumber * number = OSDynamicCast(OSNumber, value);
	long secs = 0;

	if (data != NULL && data->getLength() == sizeof(IOPMCalendarStruct)) {
		secs = calendarSeconds((const IOPMCalendarStruct *) data->getBytesNoCopy());
	}
	if (refcon < kWakeKinds) {
		gWakeUTC[refcon] = secs;
	} else if (number != NULL) {
		gWakeRelative = (long) number->unsigned32BitValue();
	}
	IOLog("GenericARMPE: a wake asked for: %s, %ld s from now\n", type->getCStringNoCopy(),
	    refcon < kWakeKinds ? (secs != 0 ? secs - calendarNow() : 0) : gWakeRelative);
	return kIOReturnSuccess;
}

static void
registerWakeSettings(void)
{
	static const char * const names[kWakeKinds + 1] = {
		kIOPMSettingAutoWakeCalendarKey, kIOPMSettingMaintenanceWakeCalendarKey, kIOPMSettingSleepServiceWakeCalendarKey,
		kIOPMSettingDebugWakeRelativeKey,
	};
	IOPMrootDomain * root = IOService::getPMRootDomain();

	if (root == NULL) {
		IOLog("GenericARMPE: no power management root: wakes asked for are not kept\n");
		return;
	}
	for (uintptr_t i = 0; i <= kWakeKinds; i++) {
		const OSSymbol * one[2] = { OSSymbol::withCString(names[i]), NULL };
		OSObject * handle = NULL;

		if (root->registerPMSettingController(one, wakeSetting, NULL, i, &handle) != kIOReturnSuccess) {
			IOLog("GenericARMPE: %s cannot be taken\n", names[i]);
		}
		/* (the handle is kept for the system's life: nothing here gives the settings back) */
		one[0]->release();
	}
	IOLog("GenericARMPE: the wakes powerd asks for are kept for the system's sleep (syssleep=1)\n");
}

/* At the system's sleep (haltCPU() of the boot processor, thread context): the earliest wake asked for, as mach time. */
static void
scheduledWake(void)
{
	long now = calendarNow(), earliest = 0;
	uint64_t interval;

	for (int i = 0; i < kWakeKinds; i++) {
		/*
		 * (12-07, found by devices/redmi-k40/hosttests' review) A calendar wake more than a few seconds in the past has
		 * fired already and was left in place: taken as "now" it made every later sleep end at its first look (0.1 s).
		 * It is skipped; one just past still wakes at once.
		 */
		if (gWakeUTC[i] != 0 && gWakeUTC[i] < now - 5) {
			static unsigned said;

			if (said++ < 8) {
				IOLog("GenericARMPE: a wake asked for %ld s ago is past: not kept for this sleep\n", now - gWakeUTC[i]);
			}
			continue;
		}
		if (gWakeUTC[i] != 0 && (earliest == 0 || gWakeUTC[i] < earliest)) {
			earliest = gWakeUTC[i];
		}
	}
	if (gWakeRelative != 0 && (earliest == 0 || now + gWakeRelative < earliest)) {
		earliest = now + gWakeRelative;
	}
	if (earliest == 0) {
		psci_sleep_wake_at = 0;
		return;
	}
	nanoseconds_to_absolutetime((uint64_t) (earliest > now ? earliest - now : 0) * NSEC_PER_SEC, &interval);
	psci_sleep_wake_at = mach_absolute_time() + interval;
}

/*
 * (W8 sleep) Five seconds after a wake (haltCPU()): whether the calendar took in the time asleep -- the kernel's
 * calendar, which clock_wakeup_calendar() moved on waking by the time of day less the calendar, against the time of day
 * itself (the counter) -- and how many processors run again. The test's line: "hakios: sleep: after waking: ...".
 */
static void
sleepCheck(thread_call_param_t, thread_call_param_t)
{
	clock_sec_t calendar, utc;
	clock_usec_t calendar_us, utc_us;
	unsigned int running = 0, count = 0;
	int64_t difference_ms;
	char line[240];

	clock_get_calendar_microtime(&calendar, &calendar_us);
	PEGetUTCTimeOfDay(&utc, &utc_us);
	difference_ms = ((int64_t) calendar - (int64_t) utc) * 1000 + ((int64_t) calendar_us - (int64_t) utc_us) / 1000;
	for (unsigned int number = 0; number < MAX_CPUS; number++) {
		if (gCPUs[number] != NULL) {
			count++;
			running += gCPUs[number]->getCPUState() == kIOCPUStateRunning;
		}
	}
	snprintf(line, sizeof(line), "hakios: sleep: after waking: the calendar %lu, the time of day (the counter) %lu: %s "
	    "(%lld ms); %u of %u processors running\n", (unsigned long) calendar, (unsigned long) utc,
	    difference_ms >= -1500 && difference_ms <= 1500 ? "in step" : "NOT in step", (long long) difference_ms, running,
	    count);
	loader_log_line(line);
}

/* Device-tree nodes to drop entirely. */
const char *
GenericARMPE::deleteList(void)
{
	return "('packages', 'psuedo-usb', 'psuedo-hid', 'multiboot', 'rtas')";
}

/* Top-level nodes that describe boot state rather than devices: no nubs for these. */
const char *
GenericARMPE::excludeList(void)
{
	return "('chosen', 'memory', 'options', 'aliases', 'defaults', 'pram', 'cpus')";
}

/*
 * hw.machine. On Apple's devices it is the product type ("iPhone10,3"), from the device tree's
 * "model", and iOS decides from it what kind of device it is on: with anything it does not know
 * MobileGestalt settles for an iPod touch.
 */
bool
GenericARMPE::getMachineName(char * name, int maxLength)
{
	uint32_t real = 1;

	/*
	 * hw.machine is the model the loader put into the device tree, "iPhone10,3". It has to
	 * begin with "iPhone": CoreFoundation picks the device-specific variants of resources
	 * (Something~iphone.plist, Key~iphone in an Info.plist) by this string, and for a name it
	 * does not know it picks none at all -- Control Center, for one, then lays its modules out
	 * without their sizes. (boot-arg machine_name=0: the plain "arm64" this used to be.)
	 */
	PE_parse_boot_argn("machine_name", &real, sizeof(real));
	if (!real || !IODTPlatformExpert::getMachineName(name, maxLength) || name[0] == 0) {
		strlcpy(name, "arm64", maxLength);
	}
	return true;
}
