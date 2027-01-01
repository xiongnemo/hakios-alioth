/*
 * Alioth. With fpc_diag=read, one sample of the side sensor's two GPIOs at input
 * startup. No mux, pull, interrupt, reset or power changes. The input level
 * and the output latch are separate, even when a pin is muxed away from GPIO.
 *
 * The phone's fingerprint_fpc node names GPIO23 (IRQ) and GPIO24 (reset).
 * Linux pinctrl-sm8250.c and sm8250.dtsi put 23 in the north tile, 24 in
 * the south, with a 4 KiB stride. Only CFG and IN_OUT are sampled in read
 * mode.
 *
 * fpc_diag=vote maps neither pin and votes for nothing. It reads what RPMh
 * holds of the application processors' request for L13A, and reads back a
 * few votes that the radios and the cameras cast anyway (umi_rpmh.c).
 *
 * fpc_diag=pulse separately checks the interrupt configuration and
 * tests the IRQ level with and without reset, borrowing only the AP vote.
 *
 * Each ends with a line that names the step that ended it. The round of
 * 2027-01-01 said "unconfirmed" and not where, and had to be thrown away.
 */
#include <kern/clock.h>
#include <mach/vm_param.h>
#include <mach/vm_prot.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.board.h>
#include <sys/systm.h>
#include <vm/memory_types.h>

extern int umi_rpmh_fpc_vote(bool *restored);
extern int umi_rpmh_fpc_cycle(bool (*prepare)(void *), void (*pulse)(void *), void *arg, bool *restored);
extern void hakios_tl(const char *, ...) __printflike(1, 2);
extern vm_offset_t io_map(vm_map_offset_t, vm_size_t, unsigned int, vm_prot_t, bool);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
void hakios_fpc_init(void);

#define FPC_IRQ_PA      0x0f917000UL
#define FPC_RESET_PA    0x0f518000UL

struct fpc_pin {
	uint32_t cfg, io, intr;         /* (intr: pulse only) */
};

static bool
fpc_read_pin(vm_offset_t pa, struct fpc_pin *pin)
{
	/* io_map rounds down. Keep the aligned address for ml_io_unmap(), and
	 * request only a read-only, temporary device page in kernel_map. */
	vm_offset_t offset = pa & PAGE_MASK;
	vm_offset_t page = io_map(pa - offset, PAGE_SIZE, VM_WIMG_IO, VM_PROT_READ, true);
	if (!page) {
		return false;
	}
	const volatile uint32_t *regs = (const volatile uint32_t *)(page + offset);
	pin->cfg = regs[0];
	pin->io = regs[1];
	ml_io_unmap(page, PAGE_SIZE);
	return pin->cfg != ~0u && pin->io != ~0u;
}

#define FPC_OE (1u << 9)
#define FPC_PD 1u
#define FPC_OUT 2u

struct fpc_test {
	volatile uint32_t *irq, *rst;
	int held, released;     /* -1 if there was no sample */
	bool touched, reset_ok;
	struct fpc_pin saved_irq, saved_rst;
	const char *stop;       /* the first step a pin refused, with the register wanted and the one found */
	uint32_t want, got;
};

static bool
fpc_stop(struct fpc_test *test, const char *step, uint32_t want, uint32_t got)
{
	if (!test->stop) {
		test->stop = step;
		test->want = want;
		test->got = got;
	}
	return false;
}

static void
fpc_say_pins(const char *when, const struct fpc_pin *irq, const struct fpc_pin *rst)
{
	hakios_tl("fpc: pins %s: gpio23 cfg=%#x io=%#x intr=%#x gpio24 cfg=%#x io=%#x intr=%#x\n", when,
	    irq->cfg, irq->io, irq->intr, rst->cfg, rst->io, rst->intr);
}

static void
fpc_write(volatile uint32_t *reg, uint32_t value)
{
	*reg = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

/* Refuse a peripheral mux, a pin handed off to eGPIO, an active/raw IRQ,
 * or a driven or externally high line. No interrupt register is written. */
static bool
fpc_idle(volatile uint32_t *regs, struct fpc_pin *saved, bool reset)
{
	saved->cfg = regs[0];
	saved->io = regs[1];
	saved->intr = regs[2];
	return !(saved->cfg & ~(0x1800u | 0x1c3u | (reset ? FPC_OE : 0u))) &&
	    (!(saved->cfg & 0x800) || (saved->cfg & 0x1000)) &&
	    !(saved->intr & 0x11) && !(saved->io & ~FPC_OUT) &&
	    (!(saved->cfg & FPC_OE) || !(saved->io & FPC_OUT));
}

/* Called with both RPMh locks, after verifying the old vote. Check the
 * pins again before the first write. Use alioth's 2 mA, input pull-down
 * and unbiased reset output. Preload the low latch before enabling. */
static bool
fpc_prepare(void *arg)
{
	struct fpc_test *test = arg;
	struct fpc_pin irq, rst;

	if (!fpc_idle(test->irq, &irq, false)) return fpc_stop(test, "gpio23 no longer idle, cfg", test->saved_irq.cfg, irq.cfg);
	if (!fpc_idle(test->rst, &rst, true)) return fpc_stop(test, "gpio24 no longer idle, cfg", test->saved_rst.cfg, rst.cfg);
	if (irq.cfg != test->saved_irq.cfg) return fpc_stop(test, "gpio23 cfg changed", test->saved_irq.cfg, irq.cfg);
	if (irq.io != test->saved_irq.io) return fpc_stop(test, "gpio23 io changed", test->saved_irq.io, irq.io);
	if (rst.cfg != test->saved_rst.cfg) return fpc_stop(test, "gpio24 cfg changed", test->saved_rst.cfg, rst.cfg);
	if (rst.io != test->saved_rst.io) return fpc_stop(test, "gpio24 io changed", test->saved_rst.io, rst.io);

	uint32_t irq_cfg = (irq.cfg & ~0x3ffu) | FPC_PD;
	uint32_t rst_cfg = (rst.cfg & ~0x3ffu) | FPC_OE;
	test->touched = true;
	fpc_write(&test->rst[1], 0);
	uint32_t got = test->rst[1];
	if (got != 0) return fpc_stop(test, "gpio24 low before driving", 0, got);
	fpc_write(test->rst, rst_cfg);
	fpc_write(test->irq, irq_cfg);
	got = test->rst[0];
	if (got != rst_cfg) return fpc_stop(test, "gpio24 as output, cfg", rst_cfg, got);
	got = test->irq[0];
	if (got != irq_cfg) return fpc_stop(test, "gpio23 pull-down, cfg", irq_cfg, got);
	got = test->rst[1];
	return got == 0 || fpc_stop(test, "gpio24 driven low", 0, got);
}

static bool
fpc_restore(struct fpc_test *test)
{
	/* The old output, if enabled, was low. For a saved input turn off
	 * the driver first, then restore its possibly high output latch. */
	fpc_write(&test->rst[1], 0);
	fpc_write(test->rst, test->saved_rst.cfg);
	if (test->rst[0] == test->saved_rst.cfg) {
		fpc_write(&test->rst[1], test->saved_rst.io & FPC_OUT);
	}
	fpc_write(test->irq, test->saved_irq.cfg);
	return test->rst[0] == test->saved_rst.cfg && test->irq[0] == test->saved_irq.cfg &&
	    (test->rst[1] & ~1u) == (test->saved_rst.io & FPC_OUT);
}

static bool
fpc_reset(struct fpc_test *test, bool high, const char *step)
{
	const uint32_t want = high ? 3 : 0;
	uint32_t got = ~want;
	fpc_write(&test->rst[1], high ? FPC_OUT : 0);
	for (unsigned us = 0; us < 20; us++) {
		got = test->rst[1];
		if (got == want) return true;
		delay(1);
	}
	return fpc_stop(test, step, want, got);
}

static int
fpc_level(struct fpc_test *test, const char *step)
{
	uint32_t io = test->irq[1];
	if (io & ~3u) {
		(void)fpc_stop(test, step, io & 3, io);
		return -1;
	}
	return (int)(io & 1);
}

/* The vendor's hardware reset: settle with reset held, then 100 us high,
 * 5 ms low and 5 ms high. Only 0 while held followed by 1 is a rise. */
static void
fpc_pulse(void *arg)
{
	struct fpc_test *test = arg;
	delay(500);
	if (!fpc_reset(test, true, "gpio24 first high, io")) goto out;
	delay(100);
	if (!fpc_reset(test, false, "gpio24 low again, io")) goto out;
	delay(5000);
	test->held = fpc_level(test, "gpio23 sampled with reset held, io");
	if (test->held < 0 || !fpc_reset(test, true, "gpio24 second high, io")) goto out;
	delay(5000);
	test->released = fpc_level(test, "gpio23 sampled after release, io");
out:
	test->reset_ok = fpc_reset(test, false, "gpio24 low at the end, io");
	delay(100);
}

static void
fpc_cycle(void)
{
	struct fpc_test test = { .held = -1, .released = -1 };
	bool power_restored = true;
	const char *why = "map";
	int error = 0;
	vm_offset_t north = io_map(FPC_IRQ_PA & ~PAGE_MASK, PAGE_SIZE, VM_WIMG_IO,
	    VM_PROT_READ | VM_PROT_WRITE, true);
	vm_offset_t south = north ? io_map(FPC_RESET_PA & ~PAGE_MASK, PAGE_SIZE, VM_WIMG_IO,
	    VM_PROT_READ | VM_PROT_WRITE, true) : 0;
	if (!south) {
		hakios_tl("fpc: pulse stopped at the map of gpio%d\n", north ? 24 : 23);
		goto out;
	}
	test.irq = (volatile uint32_t *)(north + (FPC_IRQ_PA & PAGE_MASK));
	test.rst = (volatile uint32_t *)(south + (FPC_RESET_PA & PAGE_MASK));
	why = "busy pins";
	bool idle = fpc_idle(test.irq, &test.saved_irq, false);
	idle &= fpc_idle(test.rst, &test.saved_rst, true);
	fpc_say_pins(idle ? "as found" : "as found, NOT IDLE", &test.saved_irq, &test.saved_rst);
	if (!idle) goto out;
	error = umi_rpmh_fpc_cycle(fpc_prepare, fpc_pulse, &test, &power_restored);
	why = error ? "L13A or pin checks" : (!test.reset_ok || test.released < 0) ? "reset or sample" : NULL;
	bool pins_restored = !test.touched || fpc_restore(&test);
	if (test.stop) hakios_tl("fpc: pins stopped at %s: want=%#x got=%#x\n", test.stop, test.want, test.got);
	if (!pins_restored) {
		struct fpc_pin irq = { test.irq[0], test.irq[1], test.irq[2] }, rst = { test.rst[0], test.rst[1], test.rst[2] };
		fpc_say_pins("NOT RESTORED", &irq, &rst);
	}
	if (!pins_restored || !power_restored) {
		hakios_tl("fpc: RESTORE UNCONFIRMED pins=%d vote_and_slot=%d error=%d\n",
		    pins_restored, power_restored, error);
		/* What was sampled is said, so that the round is not lost, but never called a rise. */
		hakios_tl("fpc: samples of that unconfirmed pulse: %d with reset held, %d after release (-1: none)\n",
		    test.held, test.released);
		why = NULL;
	} else if (!why) {
		hakios_tl("fpc: held=%d released=%d rise=%d restored=yes\n", test.held, test.released,
		    test.held == 0 && test.released == 1);
	}
out:
	if (south) ml_io_unmap(south, PAGE_SIZE);
	if (north) ml_io_unmap(north, PAGE_SIZE);
	if (why) hakios_tl("fpc: pulse skipped or incomplete (%s, error=%d)\n", why, error);
}

void
hakios_fpc_init(void)
{
	char mode[8];
	struct fpc_pin irq, reset;

	if (!PE_parse_boot_arg_str("fpc_diag", mode, sizeof(mode)) ||
	    (strcmp(mode, "read") != 0 && strcmp(mode, "vote") != 0 && strcmp(mode, "pulse") != 0)) {
		return;
	}
	if (!hakios_board_is_alioth() || PAGE_SIZE != 0x4000) {
		hakios_tl("fpc: skipped on this board\n");
		return;
	}
	if (strcmp(mode, "vote") == 0) {
		bool returned = false;
		int error = umi_rpmh_fpc_vote(&returned);
		hakios_tl("fpc: vote ended: error=%d slot=%s\n", error, returned ? "returned" : "QUARANTINED");
		return;
	}
	if (strcmp(mode, "pulse") == 0) {
		fpc_cycle();
		return;
	}
	if (!fpc_read_pin(FPC_IRQ_PA, &irq)) {
		hakios_tl("fpc: gpio23 unavailable\n");
		return;
	}
	if (!fpc_read_pin(FPC_RESET_PA, &reset)) {
		hakios_tl("fpc: gpio24 unavailable\n");
		return;
	}
	hakios_tl("fpc: gpio23 cfg=%#x in=%u out=%u gpio24 cfg=%#x in=%u out=%u\n",
	    irq.cfg, irq.io & 1, (irq.io >> 1) & 1, reset.cfg, reset.io & 1, (reset.io >> 1) & 1);
}
