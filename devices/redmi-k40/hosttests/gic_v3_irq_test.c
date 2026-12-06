/*
 * The interrupt controller (osfmk/arm64/gic_v3_irq.c), compiled as committed, against plain memory for the distributor
 * and the redistributors and a model of the CPU interface's system registers: what an acknowledge reads is a queue the
 * test fills, and every write is noted. The parts the W8 sleep (12-06) changed or added: the per-core shutdown that
 * leaves the drivers' SPIs in the distributor, the set-up again after CPU_ON (gic_cpu_up[]), the sleeping boot
 * processor's priority mask; and the review round's robustness fixes (IDs past 1023, SPIs past the distributor's lines,
 * SGIs to Aff0 >= 16, the device tree's size checked). Adapted from upstream's workbench/gic_v3_irq_test.c.
 *
 *   gic_v3_irq_test SCENARIO     (no argument: the list)
 */
#include "fakekernel.h"

/* ---- the CPU interface ---------------------------------------------------------------------------------------------- */

static uint64_t iar_queue[16];          /* what ICC_IAR1_EL1 reads next; then 1023 (none) */
static unsigned iar_count, iar_next;

static uint64_t
rsr(const char *name, bool *handled)
{
	*handled = true;
	if (strcmp(name, "ICC_IAR1_EL1") == 0) {
		return iar_next < iar_count ? iar_queue[iar_next++] : 1023;
	}
	*handled = false;
	return 0;
}

static unsigned timer_ticks, signals, stops;
static void rtclock_intr(int user) { (void)user; timer_ticks++; }
static void cpu_signal_handler(void) { signals++; }
void psci_smp_stop_here(void) { stops++; }
static uint64_t pe_arm_get_soc_base_phys(void) { return 0; }
static void ml_install_interrupt_handler(void *nub, int source, void *target, void (*handler)(void *, void *, void *, int),
    void *refcon) { (void)nub; (void)source; (void)target; (void)handler; (void)refcon; }

/* ---- the controller: its two regions and the device tree's node ------------------------------------------------------ */

#define GICD_PHYS       0x17a00000ull
#define GICR_PHYS       0x17a60000ull
#define FRAMES          8               /* a redistributor (two 64 KB frames) for each of the SoC's eight cores */

static uint8_t gicd_mem[0x10000] __attribute__((aligned(64)));
static uint8_t gicr_mem[FRAMES * 0x20000] __attribute__((aligned(64)));
static uint64_t dt_reg[4] = { GICD_PHYS, sizeof(gicd_mem), GICR_PHYS, sizeof(gicr_mem) };

#define GENERIC_GIC_V3_IRQ 1
#include "osfmk/arm64/gic_v3_irq.c"

static uint32_t
reg32(uint8_t *region, uint32_t offset)
{
	uint32_t value;

	memcpy(&value, region + offset, sizeof(value));
	return value;
}

static void
set32(uint8_t *region, uint32_t offset, uint32_t value)
{
	memcpy(region + offset, &value, sizeof(value));
}

/* each redistributor says whose it is: frame n is core n's (MPIDR n << 8), the last one marked; the distributor's TYPER */
static void
controller(uint32_t gicd_typer)
{
	fake_cpus_k40();
	fake_rsr64_hook = rsr;
	for (unsigned n = 0; n < FRAMES; n++) {
		uint64_t typer = (uint64_t)(n << 8) << 32 | (n == FRAMES - 1 ? GICR_TYPER_LAST : 0);

		memcpy(gicr_mem + n * 0x20000 + GICR_TYPER, &typer, sizeof(typer));
	}
	set32(gicd_mem, GICD_TYPER, gicd_typer);
	set32(gicd_mem, GICD_CTLR, GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS);
	fake_io_region(GICD_PHYS, gicd_mem, sizeof(gicd_mem));
	fake_io_region(GICR_PHYS, gicr_mem, sizeof(gicr_mem));
	fake_dt_set("/arm-io/gic", "reg", dt_reg, sizeof(dt_reg));
}

/*
 * The distributor's set/clear registers (ISENABLER .. ICACTIVER, the extended SPIs' ICENABLERE) are writes of ones that
 * act, not memory: in plain memory a bit an earlier write left there hides the same write made again (attach masks an
 * SPI through ICENABLER before it enables it, so a quiesce afterwards would write nothing new). Before a check that the
 * distributor was not written, they are emptied: any write to them then shows.
 */
static void
empty_set_clear_registers(void)
{
	memset(gicd_mem + GICD_ISENABLER(0), 0, GICD_IPRIORITYR(0) - GICD_ISENABLER(0));
	memset(gicd_mem + GICD_ICENABLERE(0), 0, 0x80);
}

/* a processor's bring-up on itself; false if it panicked */
static bool
init_on(int cpu)
{
	fake_this_cpu = cpu;
	fake_panic_armed = true;
	if (setjmp(fake_panic_jmp) != 0) {
		return false;
	}
	gic_v3_irq_cpu_init();
	fake_panic_armed = false;
	return true;
}

/* the redistributor frame of the kernel's cpu N (its MPIDR as fake_cpus_k40() has it: cpu 0 the prime core, 0x700) */
static uint8_t *
frame_of(int cpu)
{
	return gicr_mem + (cpu == 0 ? 7 : cpu) * 0x20000;
}

static unsigned handled_100, handled_200;
static void handler_100(void *context, uint32_t intid) { (void)context; (void)intid; handled_100++; }
static void handler_200(void *context, uint32_t intid) { (void)context; (void)intid; handled_200++; }

static void
take_interrupts(void)
{
	gic_irq_handler(NULL, NULL, NULL, 0);
}

/* ---- the sleep's parts ------------------------------------------------------------------------------------------------ */

/*
 * A core switched off for the system's sleep (gic_v3_irq_cpu_shutdown()): its own redistributor's interrupts all off,
 * nothing left pending or active, Group 1 off in its CPU interface -- and not one byte of the distributor changed: the
 * drivers' SPIs stay enabled and are taken on waking. A device interrupt that comes meanwhile reaches its driver.
 */
static void
cpu_shutdown_leaves_distributor(void)
{
	uint8_t before[sizeof(gicd_mem)];
	uint8_t *frame3 = frame_of(3);

	controller(0x1f);
	CHECK(init_on(0), "boot processor: %s", fake_panic_text);
	CHECK(gic_v3_spi_attach(100, true, handler_100, NULL) == KERN_SUCCESS, "SPI 100");
	CHECK(gic_v3_spi_attach(200, false, handler_200, NULL) == KERN_SUCCESS, "SPI 200");
	CHECK(init_on(3), "cpu 3: %s", fake_panic_text);
	empty_set_clear_registers();
	memcpy(before, gicd_mem, sizeof(before));
	fake_writes_clear();
	fake_this_cpu = 3;
	gic_v3_irq_cpu_shutdown();
	CHECK(memcmp(before, gicd_mem, sizeof(before)) == 0, "the distributor was written");
	CHECK(reg32(frame3, GICR_ICENABLER0) == 0xffffffffu && reg32(frame3, GICR_ICPENDR0) == 0xffffffffu &&
	    reg32(frame3, GICR_ICACTIVER0) == 0xffffffffu, "cpu 3's own interrupts disabled, cleared, not active");
	CHECK(fake_written("ICC_IGRPEN1_EL1", 0), "Group 1 off");
	CHECK(!gic_cpu_up[3], "to be set up again when it comes back");
	/* SPI 100 arrives at the boot processor while cpu 3 is off */
	fake_this_cpu = 0;
	iar_queue[iar_count++] = 100;
	take_interrupts();
	CHECK(handled_100 == 1 && gic_v3_spi_count(100) == 1, "the driver's interrupt handled: %u", handled_100);
	/* the end of the system, by contrast, disables both in the distributor */
	gic_v3_irq_quiesce();
	CHECK(reg32(gicd_mem, GICD_ICENABLER(100 / 32)) & (1u << (100 % 32)), "SPI 100 disabled at the end");
	CHECK(reg32(gicd_mem, GICD_ICENABLER(200 / 32)) & (1u << (200 % 32)), "SPI 200 disabled at the end");
}

/* switched off in the middle of an interrupt it took (the stop signal): it is ended first, not left active */
static void
cpu_shutdown_ends_what_it_took(void)
{
	controller(0x1f);
	CHECK(init_on(0) && init_on(2), "bring-up");
	fake_this_cpu = 2;
	gic_active_iar[2] = 1 | GIC_IAR_TAKEN;
	fake_writes_clear();
	gic_v3_irq_cpu_shutdown();
	CHECK(fake_written("ICC_EOIR1_EL1", 1), "SGI 1 ended");
	CHECK(gic_active_iar[2] == 0, "none marked active");
}

/*
 * Started again by CPU_ON after the shutdown: set up again in full -- not skipped for a core whose redistributor is
 * known. Without the shutdown a second bring-up is nothing (it is up).
 */
static void
restart_after_cpu_on(void)
{
	uint8_t *frame3 = frame_of(3);

	controller(0x1f);
	CHECK(init_on(0) && init_on(3), "bring-up");
	CHECK(reg32(frame3, GICR_ISENABLER0) == ((1u << 27) | 3u), "the timer and the two SGIs enabled: 0x%x",
	    reg32(frame3, GICR_ISENABLER0));
	fake_writes_clear();
	CHECK(init_on(3), "again");
	CHECK(!fake_written_at_all("ICC_IGRPEN1_EL1") && !fake_written_at_all("ICC_PMR_EL1"), "an up core is left alone");
	fake_this_cpu = 3;
	gic_v3_irq_cpu_shutdown();
	set32(frame3, GICR_ISENABLER0, 0);              /* (what the shutdown's ICENABLER0 did) */
	set32(frame3, GICR_WAKER, GICR_WAKER_PROCSLEEP);
	fake_writes_clear();
	CHECK(init_on(3), "after CPU_ON: %s", fake_panic_text);
	CHECK(fake_written("ICC_IGRPEN1_EL1", 1) && fake_written("ICC_PMR_EL1", 0xff) && fake_written("ICC_AP1R0_EL1", 0),
	    "the CPU interface set up again");
	CHECK(reg32(frame3, GICR_ISENABLER0) == ((1u << 27) | 3u), "the timer and the SGIs enabled again: 0x%x",
	    reg32(frame3, GICR_ISENABLER0));
	CHECK(!(reg32(frame3, GICR_WAKER) & GICR_WAKER_PROCSLEEP), "the redistributor woken");
	CHECK(gic_cpu_up[3] && gicr_cpu_base[3] == (vm_offset_t)frame3, "up, the same redistributor");
}

/* what passes the CPU interface's priority mask: a priority (lower is more urgent) below ICC_PMR_EL1 */
static bool
passes(uint8_t priority)
{
	return priority < (uint8_t)fake_reg("ICC_PMR_EL1");
}

/*
 * The sleeping boot processor (gic_v3_irq_sleep_enter()): of its enabled interrupts only its virtual timer gets past the
 * mask -- the SGIs and the drivers' SPIs wait in the distributor; on waking (sleep_exit) everything passes again, the
 * timer at its old priority. Nobody else's redistributor is touched.
 */
static void
sleep_mask_lets_only_the_timer_through(void)
{
	static uint8_t others[sizeof(gicr_mem)];
	uint8_t *frame0 = frame_of(0);

	controller(0x1f);
	CHECK(init_on(0) && init_on(1), "bring-up");
	CHECK(gic_v3_spi_attach(100, true, handler_100, NULL) == KERN_SUCCESS, "SPI 100");
	CHECK(gic_v3_spi_attach(200, false, handler_200, NULL) == KERN_SUCCESS, "SPI 200");
	memcpy(others, gicr_mem, sizeof(others));
	fake_this_cpu = 0;
	gic_v3_irq_sleep_enter();
	CHECK(fake_reg("ICC_PMR_EL1") == 0x40, "the mask 0x%llx", (unsigned long long)fake_reg("ICC_PMR_EL1"));
	CHECK(passes(frame0[GICR_IPRIORITYR(27)]), "the timer passes (priority 0x%x)", frame0[GICR_IPRIORITYR(27)]);
	CHECK(!passes(frame0[GICR_IPRIORITYR(0)]) && !passes(frame0[GICR_IPRIORITYR(1)]), "the SGIs wait");
	CHECK(!passes(gicd_mem[GICD_IPRIORITYR(100)]) && !passes(gicd_mem[GICD_IPRIORITYR(200)]), "the SPIs wait");
	for (unsigned n = 0; n < FRAMES; n++) {
		if (gicr_mem + n * 0x20000 != frame0) {
			CHECK(memcmp(others + n * 0x20000, gicr_mem + n * 0x20000, 0x20000) == 0, "frame %u changed", n);
		}
	}
	gic_v3_irq_sleep_exit();
	CHECK(fake_reg("ICC_PMR_EL1") == 0xff, "every priority again");
	CHECK(frame0[GICR_IPRIORITYR(27)] == GIC_PRIORITY_DEFAULT, "the timer's priority back: 0x%x", frame0[GICR_IPRIORITYR(27)]);
	CHECK(passes(frame0[GICR_IPRIORITYR(0)]) && passes(gicd_mem[GICD_IPRIORITYR(100)]), "all pass again");
}

/* ---- the robustness fixes ------------------------------------------------------------------------------------------- */

/* an extended SPI (4096) acknowledged: masked in its own register (the distributor has them), counted, ended; the loop goes on */
static void
extended_spi_ended(void)
{
	controller(0x1f | GICD_TYPER_ESPI);             /* extended SPIs 4096 to 4127 */
	CHECK(init_on(1), "bring-up: %s", fake_panic_text);
	fake_writes_clear();
	iar_queue[iar_count++] = 4096;
	iar_queue[iar_count++] = GIC_INTID_VTIMER;
	take_interrupts();
	CHECK(fake_written("ICC_EOIR1_EL1", 4096), "the extended SPI ended");
	CHECK(fake_written("ICC_EOIR1_EL1", GIC_INTID_VTIMER) && timer_ticks == 1, "the timer behind it taken");
	CHECK(reg32(gicd_mem, GICD_ICENABLERE(0)) == 1, "masked in GICD_ICENABLER0E: 0x%x", reg32(gicd_mem, GICD_ICENABLERE(0)));
	CHECK(gic_unhandled_count == 1 && gic_last_unhandled == 4096, "counted");
	CHECK(gic_active_iar[1] == 0, "none left active");
}

/* an LPI (8192), or an extended SPI on a distributor without them: ended and counted, no register of the distributor written */
static void
lpi_ended_nothing_written(void)
{
	uint8_t before[sizeof(gicd_mem)];

	controller(0x1f);
	CHECK(init_on(1), "bring-up");
	empty_set_clear_registers();
	memcpy(before, gicd_mem, sizeof(before));
	fake_writes_clear();
	iar_queue[iar_count++] = 8192;
	iar_queue[iar_count++] = 4100;
	take_interrupts();
	CHECK(fake_written("ICC_EOIR1_EL1", 8192) && fake_written("ICC_EOIR1_EL1", 4100), "both ended");
	CHECK(memcmp(before, gicd_mem, sizeof(before)) == 0, "the distributor written");
	CHECK(gic_unhandled_count == 2, "counted: %llu", (unsigned long long)gic_unhandled_count);
}

/* 1020 to 1023: nothing was acknowledged -- nothing ended, the loop stops */
static void
special_ids_end_the_loop(void)
{
	controller(0x1f);
	CHECK(init_on(1), "bring-up");
	for (uint64_t intid = 1020; intid <= 1023; intid++) {
		fake_writes_clear();
		iar_count = iar_next = 0;
		iar_queue[iar_count++] = intid;
		iar_queue[iar_count++] = GIC_INTID_VTIMER;
		take_interrupts();
		CHECK(!fake_written_at_all("ICC_EOIR1_EL1") && iar_next == 1, "%llu: ended or went on", (unsigned long long)intid);
	}
}

/* an SPI past the distributor's lines (GICD_TYPER: 96 here) is refused at attach, nothing written; 1020 and up as well */
static void
spi_past_the_lines_refused(void)
{
	uint8_t before[sizeof(gicd_mem)];

	controller(0x02);                               /* ITLinesNumber 2: SPIs up to 95 */
	CHECK(init_on(0), "bring-up");
	empty_set_clear_registers();
	memcpy(before, gicd_mem, sizeof(before));
	CHECK(gic_v3_spi_attach(96, true, handler_100, NULL) == KERN_INVALID_ARGUMENT, "96 refused");
	CHECK(gic_v3_spi_attach(1020, true, handler_100, NULL) == KERN_INVALID_ARGUMENT, "1020 refused");
	CHECK(gic_v3_spi_attach(31, true, handler_100, NULL) == KERN_INVALID_ARGUMENT, "a PPI refused");
	CHECK(memcmp(before, gicd_mem, sizeof(before)) == 0, "nothing written for them");
	CHECK(gic_v3_spi_attach(95, true, handler_100, NULL) == KERN_SUCCESS, "95 taken");
	CHECK(reg32(gicd_mem, GICD_ISENABLER(95 / 32)) & (1u << (95 % 32)), "and enabled");
}

/* ICC_SGI1R_EL1 for every Aff0 (0..255): the range RS [47:44] and the bit in [15:0] name that core, Aff1/Aff2 in place */
static void
sgi_reaches_every_aff0(void)
{
	controller(0x1f);
	for (uint32_t aff0 = 0; aff0 < 256; aff0++) {
		uint32_t phys = 0x030000u | 0x0200u | aff0;     /* Aff2 3, Aff1 2 */
		uint64_t v;
		unsigned bit;

		fake_writes_clear();
		if (aff0 % 2) {
			gic_v3_irq_signal_stop(phys);
		} else {
			gic_v3_irq_signal(phys);
		}
		v = fake_reg("ICC_SGI1R_EL1");
		bit = (unsigned)__builtin_ctzll((v & 0xffff) | (1ull << 16));
		if ((v & 0xffff) != (1ull << bit) || ((v >> 44) & 0xf) * 16 + bit != aff0 || ((v >> 16) & 0xff) != 2 ||
		    ((v >> 32) & 0xff) != 3 || ((v >> 24) & 0xf) != (aff0 % 2 ? 1u : 0u) || (v >> 48) != 0 || (v & (1ull << 40))) {
			CHECK(false, "Aff0 %u: ICC_SGI1R_EL1 0x%016llx", aff0, (unsigned long long)v);
			break;
		}
	}
}

/* a distributor smaller than its registers' 64 KB is refused before anything is mapped */
static void
distributor_too_small(void)
{
	controller(0x1f);
	dt_reg[1] = 0x1000;
	CHECK(!init_on(0), "refused");
	CHECK(strstr(fake_panic_text, "unusable") != NULL && gicd_base == 0, "nothing mapped: %s", fake_panic_text);
}

static const struct fake_scenario scenarios[] = {
	{ "cpu_shutdown_leaves_distributor", cpu_shutdown_leaves_distributor },
	{ "cpu_shutdown_ends_what_it_took", cpu_shutdown_ends_what_it_took },
	{ "restart_after_cpu_on", restart_after_cpu_on },
	{ "sleep_mask_lets_only_the_timer_through", sleep_mask_lets_only_the_timer_through },
	{ "extended_spi_ended", extended_spi_ended },
	{ "lpi_ended_nothing_written", lpi_ended_nothing_written },
	{ "special_ids_end_the_loop", special_ids_end_the_loop },
	{ "spi_past_the_lines_refused", spi_past_the_lines_refused },
	{ "sgi_reaches_every_aff0", sgi_reaches_every_aff0 },
	{ "distributor_too_small", distributor_too_small },
};
FAKE_MAIN(scenarios)
