/*
 * The infrared LED of the Redmi K40 / POCO F3 (alioth), for remote controls: /dev/hakios-ir (sys/hakios.ir.h).
 *
 * Xiaomi hangs the LED on the data-out line (MOSI) of a SPI bus that has nothing else on it: serial engine 2 of QUP
 * wrapper 0 (Android's spi@988000 with its child ir-spi@0, 19.2 MHz), on GPIO115 MISO, 116 MOSI, 117 CLK and 118 CS.
 * Android's driver shifts a bit stream out at 1.92 MHz, 32-bit words, most significant bit first, and a 1 lights the
 * LED (the REDMI K90 port's finding on the same Xiaomi design; on this phone not seen yet). The numbers below are the
 * phone's own: Android's device tree (spi@988000, its pinctrl states, the wrapper's SMMU stream 0x5a3) and Xiaomi's
 * kernel for alioth (alioth-r-oss: gcc-kona.c, pinctrl-kona.c, qcom-geni-se.h, spi-geni-qcom.c, ir-spi.c), read for
 * the numbers only. The way of doing it is the K90 port's (github.com/iola1999/hackios-redmi-k90-annibale), done
 * again here for this phone's engine, clocks, pins and SMMU; no code of theirs is in this file.
 *
 *   ir=0       (the default) nothing: no node, no memory, no register touched
 *   ir=1       /dev/hakios-ir with PROBE and STATUS only (SEND: EPERM). A probe votes the clocks, reads the engine,
 *              the wrapper's version, the clock's presets and the SMMU, and withdraws the engine's clock vote: it
 *              writes nothing to the engine, the pins or the SMMU
 *   ir=2       SEND as well, by the engine's own DMA (below); the waveform's buffer (144 KB in one piece) taken at boot
 *   ir=3       the FIFO and its watermark interrupt, for an engine whose DMA interface is off: NOT WRITTEN YET (TODO:
 *              refill the 16-word FIFO from INTID 635 through gic_v3_spi_attach(), about 7,500 interrupts a second).
 *              Said on the console, and treated as ir=1
 *
 * A frame (ir=2), under one lock:
 *   1. its times checked against the limits (sys/hakios.ir.h), and rendered with the vendor HAL's arithmetic
 *   2. clocks: GCC 0x52008 bits 6-9 (wrapper 0's m_ahb, s_ahb, core, core_2x) and 12 (engine 2) set where they are
 *      clear, and the branches waited for (s_ahb only while its hardware gating is off: gated, it reads "off" while it
 *      runs; its gating is never changed). Bits 6-9 are never cleared -- the touch screen (engine 4) and Bluetooth
 *      (engine 6) sit on the same wrapper; bit 12 goes back as it was found once the frame is out
 *   3. the engine checked (SPI firmware, idle, DMA interface on), the slowest clock preset that is an exact multiple of
 *      1.92 MHz (times the oversampling) chosen, the engine set up: DMA mode, SPI mode 0, chip select 0, 32-bit words,
 *      most significant bit first
 *   4. the SMMU (the first frame only, under hakios_smmu_lock): unmatched streams fault on this phone, so stream 0x5a3
 *      gets a free match register and a free context with tables of ours that map the waveform's pages and nothing
 *      else, read-only, at 0x40000000: QUP0's DMA reaches nothing else. A match register somebody already set that
 *      passes the stream untranslated is used as it is (physical addresses); one that translates or faults it is left
 *      alone and the frame refused
 *   5. the pins lent to the engine (0x84: function qup2, 6 mA, no pull), the transfer started and slept through; then
 *      the pins back at rest FIRST (the LED cannot stay lit), and only then the engine's status looked at. An engine
 *      that did not finish or reported an error is stopped (cancel, abort, its DMA reset); one that does not stop is
 *      "stuck": no more sending until the next boot, and its registers are not touched again by a probe
 *
 * Only the engine's first page (0x988000-0x988fff) is mapped: the K90 port took an external abort and a panic
 * reading its engine's page at +0x2000 (the FIFO / DMA interface switches), so nothing past +0x1000 can be reached
 * here; of wrapper 0 (0x9c0000) only the first page, for its version. At the run's end and on a panic's way out
 * (hakios_ir_quiesce(), osfmk/arm64/loader_return.c) the pins go to rest, a transfer is stopped, the SMMU's match
 * register and context are put back as they were found, and so is bit 12 of the vote.
 *
 * Every line to the log begins with "ir:". The pins, the vote, the clock branches and the SMMU slot are recorded as
 * found (at the first probe or frame) and put back. Not tried on the phone yet.
 *
 * The middle of this file (between the two "====" lines) is plain C: devices/redmi-k40/tools/test-ir.py compiles it
 * on the PC with its own rd(), wr(), say() and friends, against a fake engine, clock controller, pin controller and
 * SMMU.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <vm/vm_kern.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/hakios.ir.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void loader_log_putc(char c);
extern lck_mtx_t hakios_smmu_lock;      /* (bsd/dev/hakios.wifi.c: the SMMU's match registers and contexts, for all of us) */

static bool leaving;                    /* on the way back to the loader (or a panic's): no locks, no sleeping, no console */

/* ---- what the middle part asks of the kernel (test-ir.py has its own) ------------------------------------------ */

/* every line to the loader's log as well (and to the console when that may be written) */
static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (!leaving && ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
	return length;
}

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}

static void
spin_us(uint64_t us)
{
	uint64_t until;

	nanoseconds_to_absolutetime(us * NSEC_PER_USEC, &until);
	until += mach_absolute_time();
	while (mach_absolute_time() < until) {
	}
}

static void
sleep_us(uint64_t us)
{
	if (leaving || !ml_get_interrupts_enabled() || us > 0xffffffffull) {
		spin_us(us);
	} else {
		delay_for_interval((uint32_t)us, NSEC_PER_USEC);
	}
}

static vm_offset_t
io_map(uint64_t phys, uint32_t size)
{
	return ml_io_map((vm_offset_t)phys, size);
}

static uint64_t
phys_of(vm_offset_t va)
{
	return kvtophys(va);
}

/* out of the processor's caches into memory, where a DMA master that does not snoop them reads */
static void
clean_to_memory(vm_offset_t va, uint64_t bytes)
{
	for (vm_offset_t line = va & ~(vm_offset_t)63; line < va + bytes; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
smmu_lock(void)
{
	if (!leaving) {
		lck_mtx_lock(&hakios_smmu_lock);
	}
}

static void
smmu_unlock(void)
{
	if (!leaving) {
		lck_mtx_unlock(&hakios_smmu_lock);
	}
}

/* three 4 KB page tables, zeroed, each in one piece (one 16 KB page) */
static vm_offset_t
tables_alloc(void)
{
	vm_offset_t tables = 0;

	if (kmem_alloc(kernel_map, &tables, round_page(3 * 4096), KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		return 0;
	}
	return tables;
}

/* ==== the part test-ir.py compiles on the PC begins here ======================================================== */

#define IR_SAMPLE_HZ            1920000u
#define IR_WAVE_WORDS           (HAKIOS_IR_TOTAL_MAX * 48u / 25u / 32u + 1u)    /* 36001: the longest frame */
#define IR_WAVE_BYTES           (IR_WAVE_WORDS * 4u)
#define IR_WAVE_PAGES           ((IR_WAVE_BYTES + 4095u) / 4096u)              /* 36 pages of 4 KB */

/* the clock controller (gcc-kona.c) */
#define GCC_PHYS                0x00100000u
#define GCC_SIZE                0x60000u
#define GCC_VOTE                0x52008u                /* the application processor's branch votes */
#define VOTE_M_AHB              (1u << 6)               /* gcc_qupv3_wrap_0_m_ahb_clk */
#define VOTE_S_AHB              (1u << 7)               /* gcc_qupv3_wrap_0_s_ahb_clk */
#define VOTE_CORE               (1u << 8)               /* gcc_qupv3_wrap0_core_clk */
#define VOTE_CORE_2X            (1u << 9)               /* gcc_qupv3_wrap0_core_2x_clk */
#define VOTE_WRAPPER            (VOTE_M_AHB | VOTE_S_AHB | VOTE_CORE | VOTE_CORE_2X)
#define VOTE_SE2                (1u << 12)              /* gcc_qupv3_wrap0_s2_clk: the IR's own */
enum { CBCR_M_AHB, CBCR_S_AHB, CBCR_CORE, CBCR_CORE_2X, CBCR_SE2 };
static const uint32_t cbcr_at[5] = { 0x17004, 0x17008, 0x23000, 0x23008, 0x1726c };
#define CBCR_OFF                (1u << 31)
#define CBCR_HW_GATING          (1u << 1)               /* (s_ahb's: under it the branch reads "off" while it runs) */
#define RCG_CFG                 0x17274u                /* gcc_qupv3_wrap0_s2_clk_src: cmd 0x17270, cfg, m, n */
#define RCG_M                   0x17278u
#define RCG_N                   0x1727cu
#define RCG_DFSR                0x17284u                /* bit 0: the rate comes from one of 8 presets */
#define RCG_PERF_CFG(l)         (0x1728cu + 4u * (l))
#define RCG_PERF_M(l)           (0x172ccu + 4u * (l))
#define RCG_PERF_N(l)           (0x1730cu + 4u * (l))
#define XO_HZ                   19200000u

/* the pins: the north tile (0x0f900000) of the pin controller, GPIO115-118 a page each (pinctrl-kona.c) */
#define TLMM_PHYS               0x0f973000u
#define TLMM_SIZE               0x4000u
#define PIN_FIRST               115u
#define PIN_CFG(i)              (tlmm + 0x1000u * (i))
#define PIN_IO(i)               (tlmm + 0x1000u * (i) + 4u)
#define PIN_FIELDS              0x3ffu                  /* [1:0] pull, [5:2] function, [8:6] drive, [9] output enable */
#define PIN_FUNCTION            (0xfu << 2)
#define PIN_OUTPUT              (1u << 9)
#define PIN_LENT                0x84u                   /* function 1 (qup2), 6 mA, no pull: Android's se2_spi_active */
#define PIN_REST                0x80u                   /* function 0 (GPIO), an input, 6 mA, no pull: se2_spi_sleep */

/* serial engine 2 of QUP wrapper 0: its FIRST PAGE only (qcom-geni-se.h, spi-geni-qcom.c) */
#define SE_PHYS                 0x00988000u
#define SE_SIZE                 0x1000u
#define GENI_FORCE_DEFAULT      0x020u
#define GENI_OUTPUT_CTRL        0x024u
#define GENI_CGC_CTRL           0x028u
#define GENI_STATUS             0x040u                  /* bit 0: the main sequencer runs a command; bit 12: the second */
#define GENI_M_ACTIVE           (1u << 0)
#define GENI_S_ACTIVE           (1u << 12)
#define GENI_SER_M_CLK_CFG      0x048u                  /* [15:4] divider, bit 0 on */
#define GENI_IF_DISABLE_RO      0x064u                  /* bit 0: the FIFO interface is off */
#define GENI_FW_REVISION_RO     0x068u                  /* [15:8] protocol: 1 = SPI */
#define GENI_CLK_SEL            0x07cu                  /* which of the presets */
#define SPI_CPHA                0x224u
#define SPI_LOOPBACK            0x22cu
#define SPI_CPOL                0x230u
#define SPI_DEMUX_OUTPUT_INV    0x24cu
#define SPI_DEMUX_SEL           0x250u
#define GENI_BYTE_GRAN          0x254u
#define GENI_DMA_MODE_EN        0x258u
#define SPI_TRANS_CFG           0x25cu                  /* chip select toggling: bit 0 in Xiaomi's 4.19, bit 1 in today's Linux */
#define GENI_TX_PACKING_CFG0    0x260u
#define GENI_TX_PACKING_CFG1    0x264u
#define SPI_WORD_LEN            0x268u                  /* bits per word - 4 */
#define SPI_TX_TRANS_LEN        0x26cu                  /* words */
#define SPI_DELAY_COUNTERS      0x278u
#define GENI_RX_PACKING_CFG0    0x284u
#define GENI_RX_PACKING_CFG1    0x288u
#define GENI_M_CMD0             0x600u
#define SPI_TX_ONLY             (1u << 27)
#define GENI_M_CMD_CTRL         0x604u
#define M_CMD_CTRL_ABORT        (1u << 1)
#define M_CMD_CTRL_CANCEL       (1u << 2)
#define GENI_M_IRQ_STATUS       0x610u
#define GENI_M_IRQ_EN           0x614u
#define GENI_M_IRQ_CLEAR        0x618u
#define M_IRQ_DONE              (1u << 0)
#define M_IRQ_CANCEL            (1u << 4)
#define M_IRQ_ABORT             (1u << 5)
#define M_IRQ_ERRORS            (1u << 1 | 1u << 2 | 1u << 3 | 1u << 28 | 1u << 29)
#define M_IRQ_WATCHED           (M_IRQ_DONE | M_IRQ_ERRORS | M_IRQ_CANCEL | M_IRQ_ABORT)
#define M_IRQ_WATERMARKS        (1u << 26 | 1u << 27 | 1u << 30)
#define GENI_S_IRQ_CLEAR        0x648u
#define SE_DMA_TX_PTR_L         0xc30u
#define SE_DMA_TX_PTR_H         0xc34u
#define SE_DMA_TX_ATTR          0xc38u                  /* bit 0: end of transfer */
#define SE_DMA_TX_LEN           0xc3cu                  /* bytes: writing it starts the transfer */
#define SE_DMA_TX_IRQ_STAT      0xc40u
#define SE_DMA_TX_IRQ_CLR       0xc44u
#define SE_DMA_TX_IRQ_EN_SET    0xc4cu
#define SE_DMA_TX_FSM_RST       0xc58u
#define DMA_TX_DONE             (1u << 0)
#define DMA_TX_BUS_ERROR        (1u << 2)
#define DMA_TX_RESET_DONE       (1u << 3)
#define SE_DMA_RX_IRQ_CLR       0xd44u
#define SE_GSI_EVENT_EN         0xe18u
#define SE_IRQ_EN               0xe1cu
#define SE_DMA_IF_EN_RO         0xe20u                  /* bit 0: the engine's own DMA interface is on */
#define SE_HW_PARAM_0           0xe24u                  /* [29:24] TX FIFO width, [21:16] depth */
#define SE_DMA_GENERAL_CFG      0xe30u
#define TX_PACKING_32_MSB_0     0x000bfbfeu             /* one 32-bit word per FIFO word, most significant bit first */
#define TX_PACKING_32_MSB_1     0x0003fdfeu

/* QUP wrapper 0: its first page, for the version */
#define QUP_PHYS                0x009c0000u
#define QUP_HW_VER              0x004u

/* the apps SMMU (an MMU-500; hakios.camera.c's and alioth_mdm.c's way) */
#define SMMU_PHYS               0x15000000u
#define SMMU_SCR0               0x000u
#define SCR0_CLIENTPD           (1u << 0)               /* the SMMU passes everything untranslated */
#define SCR0_EXIDENABLE         (1u << 3)
#define SCR0_USFCFG             (1u << 10)              /* a stream nobody matches faults */
#define SMMU_IDR0               0x020u
#define SMMU_IDR1               0x024u
#define SMMU_SMR(n)             (0x800u + 4u * (n))
#define SMMU_S2CR(n)            (0xc00u + 4u * (n))
#define SMMU_CBAR(n)            (4u * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800u + 4u * (n))
#define SMMU_CB_SCTLR           0x00u
#define SMMU_CB_TCR2            0x10u
#define SMMU_CB_TTBR0           0x20u
#define SMMU_CB_TTBR1           0x28u
#define SMMU_CB_TCR             0x30u
#define SMMU_CB_MAIR0           0x38u
#define SMMU_CB_MAIR1           0x3cu
#define SMMU_CB_FSR             0x58u
#define SMMU_CB_FAR             0x60u
#define SMMU_CB_FSYNR0          0x68u
#define SMMU_CB_TLBIASID        0x610u
#define SMMU_CB_TLBSYNC         0x7f0u
#define SMMU_CB_TLBSTATUS       0x7f4u
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44u
#define SMMU_FSR_ALL            0xc00001feu
#define IR_STREAM               0x5a3u                  /* QUP wrapper 0's (Android's iommus = <apps_smmu 0x5a3 0x0>) */
#define IR_IOVA                 0x40000000ull           /* (inside the wrapper's own pool, 0x40000000 + 0xc0000000) */
/* a 4 KB page: valid, unprivileged, READ-ONLY (AP[2]), outer shareable, accessed, not global; MAIR index 0 */
#define IR_PTE_READ_ONLY        (3ull | 1ull << 6 | 1ull << 7 | 2ull << 8 | 1ull << 10 | 1ull << 11)

static uint32_t level;                  /* 1 or 2 as used (ir=; 0: the driver is not there) */
static uint32_t asked;                  /* ir= as given */
static uint32_t *wave;                  /* IR_WAVE_WORDS, in one piece (ir=2; taken at boot) */
static struct hakios_ir_status st;
static vm_offset_t gcc, tlmm, se, qup, smmu, smmu_second, smmu_contexts[128];
static uint32_t pin_rest[4];
static uint32_t votes_added;            /* wrapper bits this driver set (they stay set) */
static bool found_taken, found_said, engine_found, voted, lent, in_flight, stuck;
static unsigned probes, frames_said;

/* ---- the waveform ---------------------------------------------------------------------------------------------- */

struct ir_plan {
	uint32_t period, high;          /* samples of a carrier cycle, and of its lit part */
	uint32_t samples, words;
};

/*
 * 0, or why a frame is refused: EINVAL for a carrier or count outside the limits, or a time below the minimum;
 * EMSGSIZE for a mark (an even entry) longer than HAKIOS_IR_MARK_MAX or a frame longer than HAKIOS_IR_TOTAL_MAX.
 * The first entry that breaks a rule decides.
 */
static int
ir_plan(const struct hakios_ir_frame *frame, struct ir_plan *plan)
{
	uint32_t total = 0;

	if (frame->carrier_hz < HAKIOS_IR_CARRIER_MIN || frame->carrier_hz > HAKIOS_IR_CARRIER_MAX || frame->count == 0 ||
	    frame->count > HAKIOS_IR_TIMES_MAX) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < frame->count; i++) {
		uint32_t us = frame->times_us[i];

		if (us < HAKIOS_IR_TIME_MIN) {
			return EINVAL;
		}
		if ((i & 1) == 0 && us > HAKIOS_IR_MARK_MAX) {
			return EMSGSIZE;
		}
		if (us > HAKIOS_IR_TOTAL_MAX - total) {
			return EMSGSIZE;
		}
		total += us;
	}
	plan->period = (IR_SAMPLE_HZ + frame->carrier_hz / 2) / frame->carrier_hz;
	plan->high = 10 * plan->period / 25;
	plan->samples = (uint32_t)((uint64_t)(total - 5) * 48 / 25);
	plan->words = plan->samples / 32 + 1;
	return 0;
}

/*
 * The vendor HAL's arithmetic: sample i (1.92 MHz) stands at i*25/48 us; every edge comes 5 us early (a segment ends
 * at the sum of the times up to it, less 5); a lit segment's carrier starts with its first sample, lit for `high'
 * samples of every `period'. Bit 31 of a word goes out first; the rest of the last word stays dark.
 */
static void
ir_render(const struct hakios_ir_frame *frame, const struct ir_plan *plan, uint32_t *words)
{
	uint32_t segment = 0, phase = 0, end = frame->times_us[0] - 5;

	memset(words, 0, (size_t)plan->words * 4);
	for (uint32_t i = 0; i < plan->samples; i++) {
		uint32_t t = (uint32_t)((uint64_t)i * 25 / 48);

		while (t > end && segment + 1 < frame->count) {
			segment++;
			end += frame->times_us[segment];
		}
		if (segment & 1) {
			phase = 0;
			continue;
		}
		if (phase < plan->high) {
			words[i / 32] |= 0x80000000u >> (i % 32);
		}
		if (++phase == plan->period) {
			phase = 0;
		}
	}
}

/* ---- found, clocks, pins --------------------------------------------------------------------------------------- */

static const char *
step_name(uint32_t step)
{
	static const char *const names[] = HAKIOS_IR_STEP_NAMES;

	return step < HAKIOS_IR_STEPS ? names[step] : "?";
}

static bool
map_all(void)
{
	if (gcc == 0) {
		gcc = io_map(GCC_PHYS, GCC_SIZE);
	}
	if (tlmm == 0) {
		tlmm = io_map(TLMM_PHYS, TLMM_SIZE);
	}
	if (se == 0) {
		se = io_map(SE_PHYS, SE_SIZE);
	}
	if (qup == 0) {
		qup = io_map(QUP_PHYS, 0x1000);
	}
	if (gcc == 0 || tlmm == 0 || se == 0 || qup == 0) {
		say("ir: a block cannot be mapped (clock controller %s, pins %s, engine %s, wrapper %s)\n", gcc ? "yes" : "NO",
		    tlmm ? "yes" : "NO", se ? "yes" : "NO", qup ? "yes" : "NO");
		return false;
	}
	return true;
}

static void
say_found(void)
{
	say("ir: found: GCC vote 0x52008=%#x; CBCR m_ahb %#x, s_ahb %#x, core %#x, core_2x %#x, se2 %#x\n", st.clock_vote,
	    st.cbcr[0], st.cbcr[1], st.cbcr[2], st.cbcr[3], st.cbcr[4]);
	say("ir: found: GPIO115-118 cfg %#x %#x %#x %#x, io %#x %#x %#x %#x (at rest: %#x %#x %#x %#x)\n", st.pins[0], st.pins[1],
	    st.pins[2], st.pins[3], st.pins_io[0], st.pins_io[1], st.pins_io[2], st.pins_io[3], pin_rest[0], pin_rest[1], pin_rest[2],
	    pin_rest[3]);
	found_said = true;
}

/* the vote, the branches and the pins as found, once (before this driver changed anything) */
static void
take_found(void)
{
	if (found_taken) {
		return;
	}
	st.clock_vote = rd(gcc + GCC_VOTE);
	for (unsigned i = 0; i < 5; i++) {
		st.cbcr[i] = rd(gcc + cbcr_at[i]);
	}
	for (unsigned i = 0; i < 4; i++) {
		st.pins[i] = rd(PIN_CFG(i));
		st.pins_io[i] = rd(PIN_IO(i));
		/* at rest: as found if that is a GPIO input, else Android's sleep state */
		pin_rest[i] = (st.pins[i] & (PIN_FUNCTION | PIN_OUTPUT)) == 0 ? st.pins[i] : (st.pins[i] & ~PIN_FIELDS) | PIN_REST;
	}
	found_taken = true;
}

static void
pins_lend(bool lend)
{
	for (unsigned i = 0; i < 4; i++) {
		wr(PIN_CFG(i), lend ? (st.pins[i] & ~PIN_FIELDS) | PIN_LENT : pin_rest[i]);
	}
	lent = lend;
}

static void
pins_read_after(void)
{
	for (unsigned i = 0; i < 4; i++) {
		st.pins_after[i] = rd(PIN_CFG(i));
	}
}

/* Wrapper 0's bus clocks and engine 2's own on: HAKIOS_IR_STEP_OK, _BUS_CLOCK or _ENGINE_CLOCK. */
static uint32_t
clocks_on(void)
{
	uint32_t vote = rd(gcc + GCC_VOTE), add = (VOTE_WRAPPER | VOTE_SE2) & ~vote;
	bool gated = (rd(gcc + cbcr_at[CBCR_S_AHB]) & CBCR_HW_GATING) != 0;

	if (add != 0) {
		wr(gcc + GCC_VOTE, vote | add);
	}
	voted = true;
	votes_added |= add & VOTE_WRAPPER;
	for (unsigned i = 0;; i++) {
		uint32_t off = rd(gcc + cbcr_at[CBCR_M_AHB]) | rd(gcc + cbcr_at[CBCR_CORE]) | rd(gcc + cbcr_at[CBCR_CORE_2X]);

		if (!gated) {
			off |= rd(gcc + cbcr_at[CBCR_S_AHB]);
		}
		if (!(off & CBCR_OFF)) {
			break;
		}
		if (i >= 1000) {
			say("ir: the wrapper's bus clocks stay off: m_ahb %#x, s_ahb %#x, core %#x, core_2x %#x\n",
			    rd(gcc + cbcr_at[CBCR_M_AHB]), rd(gcc + cbcr_at[CBCR_S_AHB]), rd(gcc + cbcr_at[CBCR_CORE]),
			    rd(gcc + cbcr_at[CBCR_CORE_2X]));
			return HAKIOS_IR_STEP_BUS_CLOCK;
		}
		spin_us(10);
	}
	for (unsigned i = 0; rd(gcc + cbcr_at[CBCR_SE2]) & CBCR_OFF; i++) {
		if (i >= 1000) {
			say("ir: the engine's clock stays off: se2 %#x\n", rd(gcc + cbcr_at[CBCR_SE2]));
			return HAKIOS_IR_STEP_ENGINE_CLOCK;
		}
		spin_us(10);
	}
	return HAKIOS_IR_STEP_OK;
}

/* the engine's vote (bit 12) as it was found; the wrapper's bits 6-9 are never taken back */
static void
clocks_off(void)
{
	if (!voted) {
		return;
	}
	if (!(st.clock_vote & VOTE_SE2)) {
		uint32_t vote = rd(gcc + GCC_VOTE);

		if (vote & VOTE_SE2) {
			wr(gcc + GCC_VOTE, vote & ~VOTE_SE2);
		}
	}
	voted = false;
	st.clock_vote_after = rd(gcc + GCC_VOTE);
}

/* ---- the engine ------------------------------------------------------------------------------------------------ */

static uint32_t
rcg_hz(uint32_t cfg, uint32_t m, uint32_t not_n_minus_m)
{
	/* gcc_parent_map_0: 0 the crystal, 1 GPLL0 (600 MHz), 6 GPLL0's even output (300 MHz) */
	static const uint32_t parent[8] = { XO_HZ, 600000000u, 0, 0, 0, 0, 300000000u, 0 };
	uint64_t hz = parent[cfg >> 8 & 7];

	if (cfg & 0x1f) {
		hz = hz * 2 / ((cfg & 0x1f) + 1);
	}
	if (cfg >> 12 & 3) {
		uint32_t n = (~not_n_minus_m & 0xffff) + (m & 0xffff);

		hz = n != 0 ? hz * (m & 0xffff) / n : 0;
	}
	return (uint32_t)hz;
}

/* The slowest source that is an exact multiple of the sample rate (times the oversampling): false if none. */
static bool
choose_rate(void)
{
	uint32_t want = IR_SAMPLE_HZ * st.oversampling, best = 0, best_level = ~0u, levels;

	st.dfs = rd(gcc + RCG_DFSR) & 1;
	for (uint32_t l = 0; l < 8; l++) {
		st.source_hz[l] = 0;
	}
	if (st.dfs) {
		levels = 8;
		for (uint32_t l = 0; l < 8; l++) {
			st.source_hz[l] = rcg_hz(rd(gcc + RCG_PERF_CFG(l)), rd(gcc + RCG_PERF_M(l)), rd(gcc + RCG_PERF_N(l)));
		}
	} else {
		levels = 1;     /* (no presets: the one rate the source runs at; it is not changed here) */
		st.source_hz[0] = rcg_hz(rd(gcc + RCG_CFG), rd(gcc + RCG_M), rd(gcc + RCG_N));
	}
	for (uint32_t l = 0; l < levels; l++) {
		uint32_t hz = st.source_hz[l];

		if (hz != 0 && hz % want == 0 && hz / want <= 0xfff && (best == 0 || hz < best)) {
			best = hz;
			best_level = l;
		}
	}
	st.preset = best_level;
	st.engine_hz = best;
	st.divider = best != 0 ? best / want : 0;
	return best != 0;
}

/* Read only: the engine's firmware, interfaces, FIFO and state, the wrapper's version, the clock's presets. */
static uint32_t
engine_check(void)
{
	uint32_t parameters;
	bool rate;

	st.firmware = rd(se + GENI_FW_REVISION_RO);
	st.fifo_off = rd(se + GENI_IF_DISABLE_RO) & 1;
	st.dma_on = rd(se + SE_DMA_IF_EN_RO) & 1;
	parameters = rd(se + SE_HW_PARAM_0);
	st.fifo_depth = parameters >> 16 & 0x3f;
	st.fifo_width = parameters >> 24 & 0x3f;
	st.se_status = rd(se + GENI_STATUS);
	if (!engine_found) {
		st.clk_sel = rd(se + GENI_CLK_SEL);
		st.m_clk_cfg = rd(se + GENI_SER_M_CLK_CFG);
		engine_found = true;
	}
	st.qup_version = rd(qup + QUP_HW_VER);
	/* (Linux: QUP v1.0 needs every bit twice) */
	st.oversampling = (st.qup_version >> 28) == 1 && (st.qup_version >> 16 & 0xfff) == 0 ? 2 : 1;
	rate = choose_rate();
	if ((st.firmware >> 8 & 0xff) != 1) {
		return HAKIOS_IR_STEP_PROTOCOL;
	}
	if (!st.dma_on) {
		return HAKIOS_IR_STEP_DMA;
	}
	if (st.se_status & (GENI_M_ACTIVE | GENI_S_ACTIVE)) {
		return HAKIOS_IR_STEP_BUSY;
	}
	return rate ? HAKIOS_IR_STEP_OK : HAKIOS_IR_STEP_RATE;
}

static void
say_engine(void)
{
	char presets[120];
	int at = 0;

	for (unsigned l = 0; l < (st.dfs ? 8u : 1u) && at < (int)sizeof(presets); l++) {
		at += snprintf(presets + at, sizeof(presets) - (unsigned)at, " %u", st.source_hz[l]);
	}
	say("ir: engine: firmware %#x (protocol %u), FIFO interface %s, DMA interface %s, FIFO %u words of %u bits, status %#x; "
	    "clk_sel %u, m_clk_cfg %#x\n", st.firmware, st.firmware >> 8 & 0xff, st.fifo_off ? "OFF" : "on", st.dma_on ? "on" : "OFF",
	    st.fifo_depth, st.fifo_width, st.se_status, st.clk_sel, st.m_clk_cfg);
	say("ir: QUP0 wrapper version %#x (%u.%u.%u): oversampling %u\n", st.qup_version, st.qup_version >> 28,
	    st.qup_version >> 16 & 0xfff, st.qup_version & 0xffff, st.oversampling);
	if (st.engine_hz != 0) {
		say("ir: rate: %s (Hz):%s; preset %u, %u Hz / %u\n", st.dfs ? "DFS presets" : "no DFS, the source", presets, st.preset,
		    st.engine_hz, st.divider);
	} else {
		say("ir: rate: %s (Hz):%s; NONE is a multiple of %u Hz\n", st.dfs ? "DFS presets" : "no DFS, the source", presets,
		    IR_SAMPLE_HZ * st.oversampling);
	}
}

/* DMA mode, SPI mode 0, chip select 0, 32-bit words, most significant bit first, the chosen rate */
static void
engine_setup(void)
{
	wr(se + SE_GSI_EVENT_EN, 0);
	wr(se + GENI_M_IRQ_CLEAR, ~0u);
	wr(se + GENI_S_IRQ_CLEAR, ~0u);
	wr(se + SE_DMA_TX_IRQ_CLR, ~0u);
	wr(se + SE_DMA_RX_IRQ_CLR, ~0u);
	wr(se + GENI_CGC_CTRL, rd(se + GENI_CGC_CTRL) | 0x7f);
	wr(se + SE_DMA_GENERAL_CFG, rd(se + SE_DMA_GENERAL_CFG) | 0xf);
	wr(se + GENI_OUTPUT_CTRL, 0x7f);
	wr(se + GENI_FORCE_DEFAULT, 1);
	/* (the status bits looked at follow these; the interrupt itself is not attached at the GIC) */
	wr(se + SE_IRQ_EN, rd(se + SE_IRQ_EN) | 0xf);
	wr(se + GENI_M_IRQ_EN, (rd(se + GENI_M_IRQ_EN) | M_IRQ_WATCHED) & ~M_IRQ_WATERMARKS);
	wr(se + GENI_DMA_MODE_EN, rd(se + GENI_DMA_MODE_EN) | 1);
	wr(se + SPI_LOOPBACK, 0);
	wr(se + SPI_DEMUX_SEL, 0);
	wr(se + SPI_CPHA, 0);
	wr(se + SPI_CPOL, 0);
	wr(se + SPI_DEMUX_OUTPUT_INV, 0);
	wr(se + SPI_TRANS_CFG, rd(se + SPI_TRANS_CFG) & ~3u);   /* (no chip select toggling between words, either bit) */
	wr(se + SPI_DELAY_COUNTERS, 0);
	wr(se + GENI_TX_PACKING_CFG0, TX_PACKING_32_MSB_0);
	wr(se + GENI_TX_PACKING_CFG1, TX_PACKING_32_MSB_1);
	wr(se + GENI_RX_PACKING_CFG0, TX_PACKING_32_MSB_0);
	wr(se + GENI_RX_PACKING_CFG1, TX_PACKING_32_MSB_1);
	wr(se + GENI_BYTE_GRAN, 2);
	wr(se + SPI_WORD_LEN, 32 - 4);
	wr(se + GENI_CLK_SEL, st.preset & 7);
	wr(se + GENI_SER_M_CLK_CFG, st.divider << 4 | 1);
}

static bool
wait_bits(vm_offset_t address, uint32_t bits, uint32_t us)
{
	for (uint32_t waited = 0; waited < us; waited += 10) {
		if (rd(address) & bits) {
			return true;
		}
		spin_us(10);
	}
	return (rd(address) & bits) != 0;
}

/* Cancel, abort, the DMA's state machine reset: true if the engine is idle again, false if it is stuck. */
static bool
engine_stop(void)
{
	bool reset;

	if (rd(se + GENI_STATUS) & GENI_M_ACTIVE) {
		wr(se + GENI_M_CMD_CTRL, M_CMD_CTRL_CANCEL);
		if (!wait_bits(se + GENI_M_IRQ_STATUS, M_IRQ_CANCEL, 10000)) {
			wr(se + GENI_M_CMD_CTRL, M_CMD_CTRL_ABORT);
			(void)wait_bits(se + GENI_M_IRQ_STATUS, M_IRQ_ABORT, 10000);
		}
	}
	wr(se + SE_DMA_TX_FSM_RST, 1);
	reset = wait_bits(se + SE_DMA_TX_IRQ_STAT, DMA_TX_RESET_DONE, 10000);
	wr(se + GENI_M_IRQ_CLEAR, ~0u);
	wr(se + SE_DMA_TX_IRQ_CLR, ~0u);
	return reset && !(rd(se + GENI_STATUS) & GENI_M_ACTIVE);
}

/* ---- the SMMU -------------------------------------------------------------------------------------------------- */

static uint32_t route = HAKIOS_IR_ROUTE_NONE, route_smr = ~0u, route_context = ~0u;
static uint32_t smmu_page, smmu_pages;
#define CONTEXT_REGS            9u                      /* (the last is SCTLR, put back last) */
static const uint32_t context_regs[CONTEXT_REGS] = { SMMU_CB_TCR2, SMMU_CB_TTBR0, SMMU_CB_TTBR0 + 4, SMMU_CB_TTBR1,
	                                             SMMU_CB_TTBR1 + 4, SMMU_CB_TCR, SMMU_CB_MAIR0, SMMU_CB_MAIR1, SMMU_CB_SCTLR };
static uint32_t old_smr, old_s2cr, old_cbar, old_cba2r, old_context[CONTEXT_REGS];
static vm_offset_t tables;
static uint64_t dma_address;

/*
 * What the SMMU offers stream 0x5a3, read only (with the SMMU lock held): HAKIOS_IR_STEP_OK if a frame can go --
 * through a free match register and context (st.smmu_slot, st.smmu_context), or a match somebody set that passes the
 * stream untranslated (st.smmu_match), or an SMMU that passes everything -- else _SMMU (or _MAP).
 */
static uint32_t
smmu_find(void)
{
	bool used[256];
	uint32_t scr0, idr0, idr1, contexts;

	st.smmu_match = st.smmu_slot = st.smmu_context = ~0u;
	st.smmu_match_s2cr = 0;
	if (smmu == 0 && (smmu = io_map(SMMU_PHYS, 0x1000)) == 0) {
		say("ir: SMMU: its registers cannot be mapped\n");
		return HAKIOS_IR_STEP_MAP;
	}
	scr0 = st.smmu_scr0 = rd(smmu + SMMU_SCR0);
	idr0 = rd(smmu + SMMU_IDR0);
	idr1 = rd(smmu + SMMU_IDR1);
	contexts = idr1 & 0xff;
	smmu_page = idr1 >> 31 ? 0x10000 : 0x1000;
	smmu_pages = 2u << (idr1 >> 28 & 7);
	if (2 * smmu_pages * smmu_page != 0x100000 || contexts > 128 || (scr0 & SCR0_EXIDENABLE)) {
		say("ir: SMMU: its layout is not the one known here (scr0 %#x, idr1 %#x): left alone\n", scr0, idr1);
		return HAKIOS_IR_STEP_SMMU;
	}
	if (scr0 & SCR0_CLIENTPD) {
		say("ir: SMMU: scr0 %#x: it passes every stream untranslated\n", scr0);
		return HAKIOS_IR_STEP_OK;
	}
	memset(used, 0, sizeof(used));
	for (uint32_t n = 0; n < (idr0 & 0xff) && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n)), s2cr = rd(smmu + SMMU_S2CR(n));

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if (st.smmu_match == ~0u && (((smr & 0x7fff) ^ IR_STREAM) & ~(smr >> 16 & 0x7fff)) == 0) {
				st.smmu_match = n;
				st.smmu_match_s2cr = s2cr;
			}
		} else if (st.smmu_slot == ~0u) {
			st.smmu_slot = n;
		}
	}
	if (st.smmu_match != ~0u) {
		uint32_t type = st.smmu_match_s2cr >> 16 & 3;

		say("ir: SMMU: scr0 %#x; match register %u (%#x) is somebody's for stream %#x: s2cr %#x (%s, context %u)%s\n", scr0,
		    st.smmu_match, rd(smmu + SMMU_SMR(st.smmu_match)), IR_STREAM, st.smmu_match_s2cr,
		    type == 0 ? "translated" : type == 1 ? "passed untranslated" : "faulted", st.smmu_match_s2cr & 0xff,
		    type == 1 ? ": used as it is" : ": left alone, no frames");
		return type == 1 ? HAKIOS_IR_STEP_OK : HAKIOS_IR_STEP_SMMU;
	}
	if (st.smmu_slot != ~0u) {
		if (smmu_second == 0) {
			smmu_second = io_map(SMMU_PHYS + smmu_page, 0x1000);
		}
		for (uint32_t c = 0; smmu_second != 0 && c < contexts; c++) {
			if (used[c]) {
				continue;
			}
			if (smmu_contexts[c] == 0) {
				smmu_contexts[c] = io_map(SMMU_PHYS + (uint64_t)(smmu_pages + c) * smmu_page, 0x1000);
			}
			if (smmu_contexts[c] != 0 && !(rd(smmu_contexts[c] + SMMU_CB_SCTLR) & 1) &&
			    !(rd(smmu_contexts[c] + SMMU_CB_FSR) & SMMU_FSR_ALL)) {
				st.smmu_context = c;
				break;
			}
		}
	}
	say("ir: SMMU: scr0 %#x (a stream nobody matches %s); no match register for stream %#x; free match register %d, free "
	    "context %d\n", scr0, scr0 & SCR0_USFCFG ? "faults" : "passes untranslated", IR_STREAM, (int)st.smmu_slot,
	    (int)st.smmu_context);
	return st.smmu_slot != ~0u && st.smmu_context != ~0u ? HAKIOS_IR_STEP_OK : HAKIOS_IR_STEP_SMMU;
}

static bool
smmu_put(vm_offset_t base, uint32_t offset, uint32_t value, uint32_t check)
{
	wr(base + offset, value);
	if ((rd(base + offset) & check) != (value & check)) {
		say("ir: SMMU %#x <- %#x, but it reads %#x\n", offset, value, rd(base + offset));
		return false;
	}
	return true;
}

static void
smmu_forget(vm_offset_t context, uint32_t n)
{
	wr(context + SMMU_CB_TLBIASID, n);
	wr(context + SMMU_CB_TLBSYNC, 1);
	for (unsigned i = 0; i < 100000 && (rd(context + SMMU_CB_TLBSTATUS) & 1); i++) {
	}
}

/* As found: the match register first (the stream stops coming), then the context. With the lock held, or leaving. */
static void
smmu_put_back(void)
{
	vm_offset_t context;
	uint32_t fsr;

	if (route != HAKIOS_IR_ROUTE_OURS) {
		route = st.smmu_route = HAKIOS_IR_ROUTE_NONE;
		return;
	}
	context = smmu_contexts[route_context];
	wr(smmu + SMMU_SMR(route_smr), old_smr);
	wr(smmu + SMMU_S2CR(route_smr), old_s2cr);
	fsr = rd(context + SMMU_CB_FSR) & SMMU_FSR_ALL;
	wr(context + SMMU_CB_SCTLR, 0);
	smmu_forget(context, route_context);
	for (unsigned i = 0; i + 1 < CONTEXT_REGS; i++) {
		wr(context + context_regs[i], old_context[i]);
	}
	wr(smmu_second + SMMU_CBA2R(route_context), old_cba2r);
	wr(smmu_second + SMMU_CBAR(route_context), old_cbar);
	wr(context + SMMU_CB_SCTLR, old_context[CONTEXT_REGS - 1]);
	if (fsr != 0) {
		wr(context + SMMU_CB_FSR, fsr);         /* (a fault of ours not left for the next one to find the context by) */
	}
	say("ir: SMMU: match register %u and context %u put back as they were found (smr %#x, s2cr %#x)\n", route_smr,
	    route_context, old_smr, old_s2cr);
	route = st.smmu_route = HAKIOS_IR_ROUTE_NONE;
}

/* Our tables for the waveform's pages (and nothing else, read-only) in the free context; the stream sent through it. */
static uint32_t
smmu_install(void)
{
	uint32_t n = st.smmu_slot, c = st.smmu_context;
	vm_offset_t context = smmu_contexts[c];
	uint64_t *l1, *l2, *l3, root;
	bool ok;

	if (tables == 0 && (tables = tables_alloc()) == 0) {
		say("ir: SMMU: no memory for page tables\n");
		return HAKIOS_IR_STEP_MEMORY;
	}
	l1 = (uint64_t *)tables;
	l2 = l1 + 512;
	l3 = l2 + 512;
	memset(l1, 0, 3 * 4096);
	l1[IR_IOVA >> 30 & 0x1ff] = phys_of((vm_offset_t)l2) | 3;
	l2[IR_IOVA >> 21 & 0x1ff] = phys_of((vm_offset_t)l3) | 3;
	for (uint32_t p = 0; p < IR_WAVE_PAGES; p++) {
		l3[(IR_IOVA >> 12 & 0x1ff) + p] = phys_of((vm_offset_t)wave + 4096u * p) | IR_PTE_READ_ONLY;
	}
	clean_to_memory(tables, 3 * 4096);
	root = phys_of(tables) | (uint64_t)c << 48;
	old_smr = rd(smmu + SMMU_SMR(n));
	old_s2cr = rd(smmu + SMMU_S2CR(n));
	old_cbar = rd(smmu_second + SMMU_CBAR(c));
	old_cba2r = rd(smmu_second + SMMU_CBA2R(c));
	for (unsigned i = 0; i < CONTEXT_REGS; i++) {
		old_context[i] = rd(context + context_regs[i]);
	}
	route = HAKIOS_IR_ROUTE_OURS;
	route_smr = n;
	route_context = c;
	ok = smmu_put(context, SMMU_CB_SCTLR, 0, ~0u) && smmu_put(smmu_second, SMMU_CBA2R(c), 1, 1) &&
	    smmu_put(smmu_second, SMMU_CBAR(c), SMMU_CBAR_STAGE_1, 0x30000) && smmu_put(context, SMMU_CB_TCR2, SMMU_TCR2, 0) &&
	    smmu_put(context, SMMU_CB_TCR, SMMU_TCR_39_BITS, ~0u) && smmu_put(context, SMMU_CB_TTBR0, (uint32_t)root, ~0u) &&
	    smmu_put(context, SMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32), ~0u) && smmu_put(context, SMMU_CB_TTBR1, 0, ~0u) &&
	    smmu_put(context, SMMU_CB_TTBR1 + 4, 0, ~0u) && smmu_put(context, SMMU_CB_MAIR0, SMMU_MAIR0, ~0u) &&
	    smmu_put(context, SMMU_CB_MAIR1, 0, ~0u);
	if (ok) {
		wr(context + SMMU_CB_FSR, SMMU_FSR_ALL);
		smmu_forget(context, c);
		ok = smmu_put(context, SMMU_CB_SCTLR, SMMU_SCTLR_ON, 1);
	}
	if (ok) {
		/* (the route as hakios.camera.c gives it: the context, and [9:8] 3, non-shareable output) */
		ok = smmu_put(smmu, SMMU_S2CR(n), c | 3u << 8, 0x300ff) && smmu_put(smmu, SMMU_SMR(n), 1u << 31 | IR_STREAM, ~0u);
	}
	if (!ok) {
		say("ir: SMMU: the context did not take our tables: put back\n");
		smmu_put_back();
		return HAKIOS_IR_STEP_SMMU;
	}
	st.smmu_route = route;
	dma_address = IR_IOVA;
	say("ir: SMMU: context %u gets our tables for the waveform's %u KB at %#llx (read-only); match register %u (was %#x) "
	    "sends stream %#x through it\n", c, IR_WAVE_PAGES * 4, IR_IOVA, n, old_smr, IR_STREAM);
	return HAKIOS_IR_STEP_OK;
}

/* The way through the SMMU, set up once (the first frame) and kept to the run's end. */
static uint32_t
smmu_route(void)
{
	uint32_t step;

	if (route != HAKIOS_IR_ROUTE_NONE) {
		return HAKIOS_IR_STEP_OK;
	}
	smmu_lock();
	step = smmu_find();
	if (step == HAKIOS_IR_STEP_OK && ((st.smmu_scr0 & SCR0_CLIENTPD) || st.smmu_match != ~0u)) {
		route = st.smmu_route = HAKIOS_IR_ROUTE_BYPASS;
		dma_address = phys_of((vm_offset_t)wave);
		say("ir: SMMU: the stream goes untranslated: the engine gets the waveform's physical address %#llx\n", dma_address);
	} else if (step == HAKIOS_IR_STEP_OK) {
		step = smmu_install();
	}
	smmu_unlock();
	return step;
}

/* After a frame: did our context refuse the engine anything? */
static bool
smmu_refused(void)
{
	vm_offset_t context;

	st.smmu_fsr = 0;
	if (route != HAKIOS_IR_ROUTE_OURS) {
		return false;
	}
	context = smmu_contexts[route_context];
	st.smmu_fsr = rd(context + SMMU_CB_FSR);
	if (!(st.smmu_fsr & SMMU_FSR_ALL)) {
		return false;
	}
	say("ir: THE SMMU REFUSED THE ENGINE: context %u status %#x, address %#llx, syndrome %#x\n", route_context, st.smmu_fsr,
	    (uint64_t)rd(context + SMMU_CB_FAR + 4) << 32 | rd(context + SMMU_CB_FAR), rd(context + SMMU_CB_FSYNR0));
	wr(context + SMMU_CB_FSR, st.smmu_fsr & SMMU_FSR_ALL);
	return true;
}

/* ---- a frame ----------------------------------------------------------------------------------------------- */

/* Out by the engine's DMA: HAKIOS_IR_STEP_OK, _TIMEOUT, _TRANSFER or _STUCK. The pins are at rest when it returns. */
static uint32_t
transfer(uint32_t words)
{
	uint64_t frame_us = (uint64_t)words * 50 / 3 + 1, start, waited;
	uint32_t step = HAKIOS_IR_STEP_OK;

	clean_to_memory((vm_offset_t)wave, (uint64_t)words * 4);
	wr(se + SPI_TX_TRANS_LEN, words & 0xffffff);
	pins_lend(true);
	wr(se + GENI_M_CMD0, SPI_TX_ONLY);
	wr(se + SE_DMA_TX_IRQ_EN_SET, 7);
	wr(se + SE_DMA_TX_PTR_L, (uint32_t)dma_address);
	wr(se + SE_DMA_TX_PTR_H, (uint32_t)(dma_address >> 32));
	wr(se + SE_DMA_TX_ATTR, 1);
	in_flight = true;
	start = now_us();
	wr(se + SE_DMA_TX_LEN, words * 4);
	if (frame_us > 3000) {
		sleep_us(frame_us - 2000);
	}
	for (;;) {
		waited = now_us() - start;
		if (!(rd(se + GENI_STATUS) & GENI_M_ACTIVE)) {
			break;
		}
		if (waited > frame_us + 50000) {
			step = HAKIOS_IR_STEP_TIMEOUT;
			break;
		}
		if (waited < frame_us + 5000) {
			spin_us(10);
		} else {
			sleep_us(1000);
		}
	}
	st.elapsed_us = (uint32_t)(now_us() - start);
	pins_lend(false);                       /* the light off before anything else is looked at */
	st.dma_status = rd(se + SE_DMA_TX_IRQ_STAT);
	st.irq_status = rd(se + GENI_M_IRQ_STATUS);
	if (step == HAKIOS_IR_STEP_OK && (!(st.dma_status & DMA_TX_DONE) || (st.dma_status & DMA_TX_BUS_ERROR) ||
	    (st.irq_status & M_IRQ_ERRORS))) {
		step = HAKIOS_IR_STEP_TRANSFER;
	}
	if (step != HAKIOS_IR_STEP_OK) {
		if (!engine_stop()) {
			say("ir: THE ENGINE DOES NOT STOP (status %#x, dma %#x): no more frames until the next boot\n",
			    rd(se + GENI_STATUS), rd(se + SE_DMA_TX_IRQ_STAT));
			return HAKIOS_IR_STEP_STUCK;    /* (in_flight stays: the run's end tries again) */
		}
	} else {
		wr(se + SE_DMA_TX_IRQ_CLR, st.dma_status);
		wr(se + GENI_M_IRQ_CLEAR, st.irq_status);
	}
	in_flight = false;
	return step;
}

/* errno for a step (sys/hakios.ir.h) */
static int
step_errno(uint32_t step)
{
	switch (step) {
	case HAKIOS_IR_STEP_OK:
		return 0;
	case HAKIOS_IR_STEP_TIMEOUT:
		return ETIMEDOUT;
	case HAKIOS_IR_STEP_MEMORY:
		return ENOMEM;
	default:
		return EIO;
	}
}

/* HAKIOS_IR_SEND, with the lock held */
static int
send_locked(const struct hakios_ir_frame *frame)
{
	struct ir_plan plan;
	uint32_t step;
	int error;

	if (level < 2) {
		return EPERM;
	}
	error = ir_plan(frame, &plan);
	if (error != 0) {
		return error;
	}
	if (stuck) {
		return EIO;
	}
	st.period = plan.period;
	st.high = plan.high;
	st.samples = plan.samples;
	st.words = plan.words;
	st.dma_status = st.irq_status = st.elapsed_us = 0;
	if (wave == NULL) {
		step = HAKIOS_IR_STEP_MEMORY;
	} else if (!map_all()) {
		step = HAKIOS_IR_STEP_MAP;
	} else {
		ir_render(frame, &plan, wave);
		take_found();
		if (!found_said) {
			say_found();
		}
		step = clocks_on();
		if (step == HAKIOS_IR_STEP_OK) {
			step = engine_check();
		}
		if (step == HAKIOS_IR_STEP_OK) {
			step = smmu_route();
		}
		if (step == HAKIOS_IR_STEP_OK) {
			engine_setup();
			step = transfer(plan.words);
			if (smmu_refused() && step == HAKIOS_IR_STEP_OK) {
				step = HAKIOS_IR_STEP_TRANSFER;
			}
		}
		if (step == HAKIOS_IR_STEP_STUCK) {
			stuck = true;                   /* (its clock vote kept while it may still be running) */
		} else {
			clocks_off();
		}
		pins_read_after();
	}
	st.step = step;
	if (step == HAKIOS_IR_STEP_OK) {
		st.frames++;
	} else {
		st.errors++;
	}
	if (frames_said < 8 || step != HAKIOS_IR_STEP_OK) {
		frames_said++;
		say("ir: frame: %u Hz (%u/%u samples lit), %u times, %u words (%u us): step %u (%s), dma %#x, engine %#x, %u us\n",
		    frame->carrier_hz, plan.high, plan.period, frame->count, plan.words, (uint32_t)((uint64_t)plan.words * 50 / 3),
		    step, step_name(step), st.dma_status, st.irq_status, st.elapsed_us);
	}
	return step_errno(step);
}

/* HAKIOS_IR_PROBE, with the lock held: the clocks voted, everything read, the engine's vote withdrawn; no light */
static void
probe_locked(void)
{
	uint32_t step, smmu_step;

	probes++;
	say("ir: probe %u (ir=%u)\n", probes, asked);
	if (stuck) {
		say("ir: probe: the engine is stuck since a frame: not looked at again until the next boot\n");
		return;
	}
	if (!map_all()) {
		st.step = HAKIOS_IR_STEP_MAP;
		st.errors++;
		say("ir: probe: step %u (%s)\n", st.step, step_name(st.step));
		return;
	}
	take_found();
	say_found();
	step = clocks_on();
	say("ir: clocks: vote %#x -> %#x (wrapper bits set by the IR, kept: %#x); se2 CBCR %#x\n", st.clock_vote,
	    rd(gcc + GCC_VOTE), votes_added, rd(gcc + cbcr_at[CBCR_SE2]));
	if (step == HAKIOS_IR_STEP_OK) {
		step = engine_check();
		say_engine();
	}
	clocks_off();
	pins_read_after();
	if (route == HAKIOS_IR_ROUTE_NONE) {
		smmu_lock();
		smmu_step = smmu_find();
		smmu_unlock();
	} else {
		smmu_step = HAKIOS_IR_STEP_OK;
		say("ir: SMMU: the frames' way is set up (%s; match register %d, context %d)\n",
		    route == HAKIOS_IR_ROUTE_OURS ? "ours" : "untranslated", (int)route_smr, (int)route_context);
	}
	if (step == HAKIOS_IR_STEP_OK) {
		step = smmu_step;
	}
	say("ir: restored: GCC vote %#x (bit 12 %s as found), GPIO115-118 cfg %#x %#x %#x %#x (%s)\n", st.clock_vote_after,
	    (st.clock_vote_after & VOTE_SE2) == (st.clock_vote & VOTE_SE2) ? "back" : "NOT", st.pins_after[0], st.pins_after[1],
	    st.pins_after[2], st.pins_after[3],
	    st.pins_after[0] == st.pins[0] && st.pins_after[1] == st.pins[1] && st.pins_after[2] == st.pins[2] &&
	    st.pins_after[3] == st.pins[3] ? "as found" : "at rest");
	st.step = step;
	if (step != HAKIOS_IR_STEP_OK) {
		st.errors++;
	}
	say("ir: probe: step %u (%s)\n", step, step_name(step));
}

/* At the run's end (and on a panic's way out): the light off, a transfer stopped, the SMMU and the vote as found. */
static void
quiesce_hardware(void)
{
	bool pins = false, engine = false, vote = false, smmu_back = route == HAKIOS_IR_ROUTE_OURS;

	if (tlmm != 0 && found_taken && (lent || in_flight)) {
		pins_lend(false);
		pins = true;
	}
	if (se != 0 && in_flight) {
		engine = engine_stop();
		in_flight = false;
	}
	smmu_lock();
	smmu_put_back();
	smmu_unlock();
	if (gcc != 0 && found_taken && !(st.clock_vote & VOTE_SE2) && (rd(gcc + GCC_VOTE) & VOTE_SE2)) {
		wr(gcc + GCC_VOTE, rd(gcc + GCC_VOTE) & ~VOTE_SE2);
		vote = true;
	}
	if (pins || engine || vote || smmu_back) {
		say("ir: at the run's end:%s%s%s%s\n", pins ? " the pins at rest;" : "", engine ? " the engine stopped;" : "",
		    smmu_back ? " the SMMU slot put back;" : "", vote ? " the engine's clock vote (bit 12) put back" : "");
	}
}

/* ==== the part test-ir.py compiles on the PC ends here ========================================================== */

static LCK_GRP_DECLARE(ir_lock_group, "hakios-ir");
static LCK_MTX_DECLARE(ir_lock, &ir_lock_group);

static int
ir_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return level != 0 ? 0 : ENODEV;
}

static int
ir_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

static int
ir_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused proc_t p)
{
	static unsigned refusals;
	int error = 0;

	switch (cmd) {
	case HAKIOS_IR_SEND:
		if (level < 2) {
			if (asked == 3 && refusals++ < 4) {
				say("ir: a frame refused: ir=3 (the FIFO and its interrupt) is not written yet\n");
			}
			return EPERM;
		}
		lck_mtx_lock(&ir_lock);
		error = send_locked((const struct hakios_ir_frame *)data);
		lck_mtx_unlock(&ir_lock);
		break;
	case HAKIOS_IR_STATUS:
		lck_mtx_lock(&ir_lock);
		*(struct hakios_ir_status *)data = st;
		lck_mtx_unlock(&ir_lock);
		break;
	case HAKIOS_IR_PROBE:
		lck_mtx_lock(&ir_lock);
		probe_locked();
		*(struct hakios_ir_status *)data = st;
		lck_mtx_unlock(&ir_lock);
		break;
	default:
		error = ENOTTY;
		break;
	}
	return error;
}

static const struct cdevsw ir_cdevsw = {
	.d_open = ir_open, .d_close = ir_close, .d_read = eno_rdwrt, .d_write = eno_rdwrt,
	.d_ioctl = ir_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
hakios_ir_init(void)
{
	vm_offset_t buffer = 0;
	int major;

	if (!PE_parse_boot_argn("ir", &asked, sizeof(asked)) || asked == 0) {
		return;
	}
	if (asked == 3) {
		say("ir: ir=3: the FIFO and its watermark interrupt are NOT WRITTEN YET (TODO): probe and status only, frames "
		    "refused\n");
	} else if (asked > 3) {
		say("ir: ir=%u is not a level of this driver: probe and status only\n", asked);
	}
	level = asked == 2 ? 2 : 1;
	st.level = level;
	st.preset = st.smmu_match = st.smmu_slot = st.smmu_context = ~0u;
	if (level >= 2) {
		if (kmem_alloc_contig(kernel_map, &buffer, round_page(IR_WAVE_BYTES), PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
			wave = (uint32_t *)buffer;
		} else {
			say("ir: no memory in one piece for the waveform (%u KB): frames will fail (step memory)\n", IR_WAVE_BYTES >> 10);
		}
	}
	major = cdevsw_add(-1, &ir_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-ir") == NULL) {
		say("ir: /dev/hakios-ir cannot be made\n");
		return;
	}
	say("ir: ir=%u: /dev/hakios-ir (%s); no register touched until a program asks\n", asked,
	    level == 1 ? "probe and status only" : "probe, status and frames by the engine's DMA");
}

/* At the run's end and on a panic's way out (osfmk/arm64/loader_return.c). */
void
hakios_ir_quiesce(void)
{
	if (level == 0) {
		return;
	}
	leaving = true;
	quiesce_hardware();
}
