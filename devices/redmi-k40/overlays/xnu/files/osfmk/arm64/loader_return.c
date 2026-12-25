/*
 * Return-to-loader debug channel.
 *
 * On hardware without a serial port there is no way to get the kernel log
 * out. The XNU loader therefore leaves UEFI intact (no ExitBootServices) and
 * publishes the physical address of a return stub in /chosen/loader-return.
 * When the kernel has nothing more to do (panic, halt, timer) it collects its
 * message buffer, the panic buffer and any kprintf output, maps the stub 1:1
 * through TTBR0 and jumps to it with that log. The loader then restores the UEFI environment and writes
 * the log to storage.
 *
 * Only valid while the kernel does not drive hardware that UEFI also uses.
 */
#include <mach/mach_types.h>
#include <machine/atomic.h>
#include <kern/cpu_number.h>
#include <kern/debug.h>
#include <kern/startup.h>
#include <kern/thread_call.h>
#include <kern/task.h>
#include <kern/recount.h>
#include <kern/clock.h>
#include <arm/cpu_internal.h>
#include <arm/machine_routines.h>
#include <arm64/psci_smp.h>
#include <arm64/proc_reg.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>
#include <vm/vm_page.h>
#include <vm/vm_compressor.h>
#include <vm/vm_object.h>
#include <vm/vm_map.h>
#include <vm/vm_kern.h>

/*
 * The console log handed back to the loader. A long session writes more than fits, and both
 * ends matter: the start of the boot is kept as it is, and of everything after it the most
 * recent part (a ring); room is left for what is appended on the way out (the kernel message
 * buffer, a panic's text). loader_log_linearize() puts the pieces in order before returning.
 */
#define LOADER_LOG_SIZE (1536 * 1024)
#define LOADER_LOG_HEAD (256 * 1024)
#define LOADER_LOG_RING (1024 * 1024)

#if defined(GENERIC_GIC_V3_IRQ)
extern void gic_v3_irq_quiesce(void);
extern void gic_v3_irq_cpu_shutdown(void);
#endif

void loader_log_putc(char c);
void loader_return(void);
extern void hakios_adreno_quiesce(void);
extern void hakios_adreno_stop(void);
extern void hakios_adreno_minute(void);
extern void hakios_wifi_stop(void);
extern void hakios_wifi_quiesce(void);
extern void hakios_adsp_stop(void);
extern void hakios_adsp_quiesce(void);
extern void hakios_slpi_stop(void);
extern void hakios_slpi_quiesce(void);
extern void hakios_cdsp_stop(void);            /* bsd/dev/hakios.cdsp.c: called only when cdsp=1 started it */
extern void hakios_cdsp_quiesce(void);
extern volatile int hakios_cdsp_active;
extern void hakios_mpss_stop(void);
extern void hakios_mpss_quiesce(void);
extern void hakios_ddr_quiesce(void);
extern void hakios_haptic_quiesce(void);
extern void hakios_torch_quiesce(void);
extern void hakios_camera_quiesce(void);
extern void hakios_mic_quiesce(void);
extern void hakios_ufs_quiesce(void);
extern void alioth_display_quiesce(void);      /* bsd/dev/alioth_dsi.c (Redmi K40 overlay) */
extern void alioth_mdm_quiesce(void);          /* bsd/dev/alioth_mdm.c (Redmi K40 overlay) */
extern void hakios_otg_quiesce(void);          /* bsd/dev/hakios.otg.c (Redmi K40 overlay) */
extern void hakios_nfc_quiesce(void);          /* bsd/dev/hakios.nfc.c (Redmi K40 overlay) */
extern void hakios_ir_quiesce(void);           /* bsd/dev/hakios.ir.c (Redmi K40 overlay) */
extern void hakios_usb_quiesce(void);          /* bsd/dev/hakios.usb.c (Redmi K40 overlay) */
extern void hakios_var_save_on_return(void);   /* bsd/dev/hakios.ufs.c: the data volume into the flash */
extern volatile int hakios_lowbatt_off;        /* bsd/dev/hakios.lowbatt.c: 1 = a low-battery shutdown ends powered off */
void loader_checkpoint(uint64_t n);

/*
 * Also referenced from the early exception vector in start.s, which writes it back to RAM 64 bytes (a cache line) at a
 * time from its first byte, not from the start of that byte's line. Hence the alignment: otherwise, whenever the log's
 * last characters lay at the start of a line, that line was not written back, and they were lost with the MMU switched
 * off. (From oosexgang/hakios-xnu-kernel common 299eb9c9: ... the log aligned to a cache line for the early-exception
 * flush.)
 */
char     loader_log[LOADER_LOG_SIZE] __attribute__((aligned(64)));
uint32_t loader_log_len;
static bool     loader_return_entered;

/* One L1 table and one L2 table are enough to map a single 2 MB block. */
static uint64_t loader_l1[512] __attribute__((aligned(4096)));
static uint64_t loader_l2[512] __attribute__((aligned(4096)));

/*
 * A copy of every character for the USB serial console (bsd/dev/hakios.usb.c, usb=2), which takes them
 * from here at its own pace: loader_log_tee_total characters so far, the last LOADER_LOG_TEE of them kept.
 * (12-03) Also what kern.hakios.conslog gives userland logsave, which keeps the whole console in files on the
 * data volume: 4 MB, so that it -- started by launchd, the boot's first ~1.3 MB written by then (run 115804: 1 MB
 * lost 308 KB) -- still finds the boot from its first character. (Was 64 KB; the same size in hakios.usb.c.)
 */
#define LOADER_LOG_TEE (4 * 1024 * 1024)
char loader_log_tee[LOADER_LOG_TEE];
volatile uint64_t loader_log_tee_total;

static uint32_t loader_log_ring_at;      /* where the next character goes in the ring */
static bool     loader_log_wrapped;
static bool     loader_log_linear;       /* the pieces have been put in order: only appending from now on */
static char     loader_log_scratch[LOADER_LOG_RING];

/*
 * Characters come from every processor, and from interrupt handlers on top of whatever was
 * writing one. The lock is of the simplest kind, good from the first line of C code to the
 * last of a panic; whoever cannot have it for a long while (its holder is gone: a panic
 * inside this very function) goes ahead without it.
 *
 * It holds its holder's MPIDR affinity, plus one (0: free), read from the processor itself and so there from the first
 * instruction: a processor that finds it holds the lock already (a panic while it was writing) goes ahead at once. And
 * once somebody has waited the long while in vain, nobody waits for it again: the processor that holds it is not coming
 * back, and without that every later character, of every processor, would wait as long -- upstream saw hours for the
 * rest of a log. (From oosexgang/hakios-xnu-kernel common 299eb9c9: loader_return: the log's lock knows its holder and,
 * once timed out, is not waited for again.)
 */
static uint32_t loader_log_lock;
static bool     loader_log_lock_broken;

static void loader_log_put_locked(char c);

/* With interrupts off. true: taken, to be let go of; false: the log is written without it. */
static bool
loader_log_lock_take(void)
{
	uint32_t me = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") & 0xffffff) + 1, holder;
	uint32_t tries = os_atomic_load(&loader_log_lock_broken, relaxed) ? 1 : 10000000;

	if (os_atomic_load(&loader_log_lock, relaxed) == me) {
		return false;
	}
	for (uint32_t i = 0; i < tries; i++) {
		if (os_atomic_cmpxchg(&loader_log_lock, 0, me, acquire)) {
			return true;
		}
	}
	holder = os_atomic_load(&loader_log_lock, relaxed);
	if (!os_atomic_xchg(&loader_log_lock_broken, true, relaxed)) {
		char note[128];

		snprintf(note, sizeof(note), "\n[the log's lock was not let go of by MPIDR 0x%x: written without it from now on]\n",
		    holder != 0 ? holder - 1 : 0);
		for (const char *c = note; *c != 0; c++) {
			loader_log_put_locked(*c);
		}
	}
	return false;
}

void
loader_log_putc(char c)
{
	uint64_t daif;
	bool locked;

	if (c == '\r') {
		return;
	}
	daif = __builtin_arm_rsr64("DAIF");
	__builtin_arm_wsr("DAIFSet", DAIFSC_IRQF | DAIFSC_FIQF);
	locked = loader_log_lock_take();
	loader_log_put_locked(c);
	if (locked) {
		os_atomic_store(&loader_log_lock, 0, release);
	}
	__builtin_arm_wsr64("DAIF", daif);
}

/*
 * A whole line at once, under the lock: lines written from several processors at the same time
 * (tools/latency.py's "tl:" lines, a frame's on one and a touch's on another) are not mixed up.
 */
void loader_log_line(const char *line);

void
loader_log_line(const char *line)
{
	uint64_t daif;
	bool locked;

	daif = __builtin_arm_rsr64("DAIF");
	__builtin_arm_wsr("DAIFSet", DAIFSC_IRQF | DAIFSC_FIQF);
	locked = loader_log_lock_take();
	for (; *line != 0; line++) {
		if (*line != '\r') {
			loader_log_put_locked(*line);
		}
	}
	if (locked) {
		os_atomic_store(&loader_log_lock, 0, release);
	}
	__builtin_arm_wsr64("DAIF", daif);
}

static void
loader_log_put_locked(char c)
{
	loader_log_tee[loader_log_tee_total % LOADER_LOG_TEE] = c;
	os_atomic_store(&loader_log_tee_total, loader_log_tee_total + 1, release);
	if (loader_log_linear || loader_log_len < LOADER_LOG_HEAD) {
		if (loader_log_len < LOADER_LOG_SIZE) {
			loader_log[loader_log_len++] = c;
		}
	} else {
		loader_log[LOADER_LOG_HEAD + loader_log_ring_at] = c;
		if (++loader_log_ring_at == LOADER_LOG_RING) {
			loader_log_ring_at = 0;
			loader_log_wrapped = true;
		}
		if (!loader_log_wrapped) {
			loader_log_len = LOADER_LOG_HEAD + loader_log_ring_at;
		}
	}
}

/* Oldest first: the head, a note about what was dropped, then the ring from its oldest character. */
static void
loader_log_linearize(void)
{
	static const char note[] = "\n\n[... the log between the first 256 KB and the last 1 MB was dropped ...]\n\n";
	uint32_t older = LOADER_LOG_RING - loader_log_ring_at, n = LOADER_LOG_HEAD;

	if (loader_log_linear) {
		return;
	}
	loader_log_linear = true;
	if (!loader_log_wrapped) {
		return;
	}
	__builtin_memcpy(loader_log_scratch, loader_log + LOADER_LOG_HEAD + loader_log_ring_at, older);
	__builtin_memcpy(loader_log_scratch + older, loader_log + LOADER_LOG_HEAD, loader_log_ring_at);
	/* the note takes the place of the oldest characters of the ring */
	__builtin_memcpy(loader_log + n, note, sizeof(note) - 1);
	n += sizeof(note) - 1;
	__builtin_memcpy(loader_log + n, loader_log_scratch + sizeof(note) - 1, LOADER_LOG_RING - (sizeof(note) - 1));
	loader_log_len = LOADER_LOG_HEAD + LOADER_LOG_RING;
}

/* Patched by the loader: { magic, PA of its return stub, checkpoint to stop at, PA - VA }. See start.s. */
extern uint64_t loader_stub_slot[4];

/*
 * For a loader that watches from another processor core while the kernel runs (it starts the
 * kernel on a core of its choice and stays on the first one): a sign of life, and where the log
 * is, so that the log of a kernel that hangs -- or dies before it has said a word through any
 * other channel -- is not lost with it. The loader finds this by its first word in the kernel
 * it has loaded. The addresses are the kernel's virtual ones, filled in by the linker and so
 * valid from the first instruction; the loader knows the distance to the physical ones.
 */
struct loader_live {
	uint64_t magic;                 /* "XNULIVE!" */
	uint64_t heartbeat;             /* goes up every HV_WDT_PET_SECONDS while the kernel is alive */
	const char *log;                /* loader_log */
	const uint32_t *log_len;        /* how much of it is in use */
	const uint32_t *log_ring_at;    /* where the ring part is being written */
	const bool *log_wrapped;        /* the ring has gone round */
	uint64_t log_head, log_ring;    /* sizes of the two parts */
	const uint64_t *recording;      /* loader_recording: { physical address, length } of a screen recording */
	volatile uint64_t stop;         /* the loader's to write: the host has asked for the run to end */
	uint64_t magic2;                /* "XNULIVE2": what follows is there (a loader may meet an older kernel) */
	const uint64_t *sound;          /* loader_sound: the same for a recording of the sound */
};

/*
 * A screen recording (the display driver makes one with boot-arg rec_secs): where it is, for the
 * loader to hand to the host once the kernel is back. { physical address, bytes, kernel address }.
 */
uint64_t loader_recording[3];
/* ... and of the sound (/dev/hakios-audio makes one with boot-arg rec_sound). */
uint64_t loader_sound[3];

struct loader_live loader_live = {
	.magic = 0x214556494c554e58ULL, .log = loader_log, .log_len = &loader_log_len, .log_ring_at = &loader_log_ring_at,
	.log_wrapped = &loader_log_wrapped, .log_head = LOADER_LOG_HEAD, .log_ring = LOADER_LOG_RING,
	.recording = loader_recording,
	.magic2 = 0x324556494c554e58ULL, .sound = loader_sound,
};

/* Valid from the first instruction of C code: does not depend on gVirtBase/gPhysBase being set up. */
static inline uint64_t
static_kvtophys(const void *va)
{
	return (uint64_t)va + loader_stub_slot[3];
}

/*
 * Jump to the loader's return stub. reason: 0 = orderly end, 2 = checkpoint.
 * Returns only if no loader is listening.
 */
static void
loader_jump(uint64_t reason, uint64_t code)
{
#if ARM_PGSHIFT == 12
	uint64_t stub = loader_stub_slot[1];
	uint64_t tcr, t0sz;
	uint32_t own_core = 0;

	if (stub == 0 || loader_return_entered) {
		return;
	}

	tcr = __builtin_arm_rsr64("TCR_EL1");
	t0sz = tcr & 0x3f;
	/* The TTBR0 walk must start at L1 (1 GB per entry) and reach the stub. */
	if (t0sz < 25 || t0sz > 33 || (stub >> (64 - t0sz)) != 0) {
		return;
	}
	loader_return_entered = true;
#if defined(GENERIC_GIC_V3_IRQ)
	gic_v3_irq_quiesce();
	/*
	 * With a core of its own (bootcpu=) the kernel does not go back into the loader's code on
	 * this processor: the stub leaves the log where the loader's core finds it and has the
	 * firmware switch this one off. It must go as the other cores do (psci_smp_cpu_off()), with
	 * nothing pending: after a panic the "stop" signal and the timer are.
	 */
	if (PE_parse_boot_argn("bootcpu", &own_core, sizeof(own_core))) {
		__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_IMASKED);
		gic_v3_irq_cpu_shutdown();
	}
#endif

	loader_l1[stub >> 30] = static_kvtophys(loader_l2) | ARM_TTE_TYPE_TABLE | ARM_TTE_VALID;
	loader_l2[(stub >> 21) & 0x1ff] = (stub & ~0x1fffffULL) | ARM_TTE_VALID | ARM_TTE_TYPE_BLOCK |
	    ARM_TTE_BLOCK_AF | ARM_TTE_BLOCK_SH(SH_OUTER_MEMORY) | ARM_TTE_BLOCK_AP(AP_RWNA) |
	    ARM_TTE_BLOCK_ATTRINDX(CACHE_ATTRINDX_WRITEBACK);

	/*
	 * The stub turns the MMU off, and on real hardware dirty cache lines do
	 * not survive that: write the log back to RAM first.
	 */
	for (uintptr_t p = (uintptr_t)loader_log & ~63UL; p < (uintptr_t)loader_log + loader_log_len; p += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (p));
	}
	/* ... and a screen recording, and the note of where it is */
	for (uintptr_t p = loader_recording[2] & ~63UL; p < loader_recording[2] + loader_recording[1]; p += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (p));
	}
	__asm__ volatile ("dc cvac, %0" : : "r" ((uintptr_t)loader_recording));
	__asm__ volatile ("dc cvac, %0" : : "r" ((uintptr_t)loader_recording + 16));
	for (uintptr_t p = loader_sound[2] & ~63UL; p < loader_sound[2] + loader_sound[1]; p += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (p));
	}
	__asm__ volatile ("dc cvac, %0" : : "r" ((uintptr_t)loader_sound));
	__asm__ volatile ("dc cvac, %0" : : "r" ((uintptr_t)loader_sound + 16));
	__asm__ volatile ("dsb sy");

	register uint64_t r_ttbr0 __asm__("x0") = static_kvtophys(loader_l1);
	register uint64_t r_log __asm__("x2") = static_kvtophys(loader_log);
	register uint64_t r_len __asm__("x3") = loader_log_len;
	register uint64_t r_tcr __asm__("x4") = tcr;
	register uint64_t r_stub __asm__("x5") = stub;
	register uint64_t r_reason __asm__("x6") = reason;
	register uint64_t r_code __asm__("x7") = code;

	__asm__ volatile (
                "msr DAIFSet, #0xf\n"
                "bic x4, x4, #0x80\n"           /* TCR_EL1.EPD0: allow TTBR0 walks */
                "msr TCR_EL1, x4\n"
                "msr TTBR0_EL1, x0\n"
                "isb\n"
                "tlbi vmalle1\n"
                "dsb sy\n"
                "isb\n"
                "mov x0, x2\n"
                "mov x1, x3\n"
                "mov x2, x6\n"
                "mov x3, x7\n"
                "br x5\n"
                : : "r" (r_ttbr0), "r" (r_log), "r" (r_len), "r" (r_tcr), "r" (r_stub), "r" (r_reason), "r" (r_code));
	__builtin_unreachable();
#else
	(void)reason; (void)code;
#endif /* ARM_PGSHIFT == 12 */
}

extern char *debug_buf_base, *debug_buf_ptr;

/* bsd/sys/msgbuf.h (not includable from osfmk) */
struct msgbuf {
	int   msg_magic;
	int   msg_size;
	int   msg_bufx;         /* write pointer */
	int   msg_bufr;         /* read pointer */
	char *msg_bufc;         /* buffer */
};
extern struct msgbuf *msgbufp;

static void
loader_log_puts(const char *s)
{
	for (; *s; s++) {
		loader_log_putc(*s);
	}
}

/*
 * Everything printf()/IOLog()/os_log wrote ends up in the kernel message
 * buffer (what dmesg shows), whether or not a console displayed it.
 */
static void
loader_log_append_msgbuf(void)
{
	struct msgbuf *mb = msgbufp;

	if (mb == NULL || mb->msg_bufc == NULL || mb->msg_size <= 0 || mb->msg_bufx < 0 || mb->msg_bufx > mb->msg_size) {
		return;
	}
	loader_log_puts("\n--- kernel message buffer ---\n");
	/*
	 * Oldest data first: [bufx, size) is only meaningful once the buffer has wrapped. At most its newest 256 KB: a 1 MB
	 * buffer (boot-arg msgbuf=, for usbsh "dmesg") went round the loader's 1 MB ring by itself, and the run's own log
	 * and the buffer's newest lines were lost (2026-11-06, logs/231152-fpsq2e2.log).
	 */
	int skip = mb->msg_size > 256 * 1024 ? mb->msg_size - 256 * 1024 : 0;
	for (int pass = 0; pass < 2; pass++) {
		int from = pass == 0 ? mb->msg_bufx : 0;
		int to = pass == 0 ? mb->msg_size : mb->msg_bufx;
		for (int i = from; i < to; i++) {
			if (skip > 0) {
				skip--;
				continue;
			}
			if (mb->msg_bufc[i] != 0) {
				loader_log_putc(mb->msg_bufc[i]);
			}
		}
	}
}

#if defined(GENERIC_PSCI_SMP)
/*
 * (12-18, branch w18-lowbatt) The end of a low-battery shutdown (lowbatt=1, bsd/dev/hakios.lowbatt.c): everything quiet
 * as at every run's end, then the system off -- PSCI SYSTEM_OFF -- instead of the jump back to the loader; SYSTEM_RESET
 * if the firmware refuses that. Comes back only if it refuses both: the loader then, as before. One processor, interrupts
 * off: the lines go to the loader's log only.
 */
static void
loader_return_power_off(void)
{
	char line[160];
	int64_t status;

	loader_log_puts("\nlowbatt: everything quiet: the system off (PSCI SYSTEM_OFF)\n");
	status = psci_smp_system_off();
	snprintf(line, sizeof(line), "lowbatt: SYSTEM_OFF refused (%lld): a reset instead (PSCI SYSTEM_RESET)\n", (long long)status);
	loader_log_puts(line);
	status = psci_smp_system_reset();
	snprintf(line, sizeof(line), "lowbatt: SYSTEM_RESET refused too (%lld): back to the loader\n", (long long)status);
	loader_log_puts(line);
}
#endif

void
loader_return(void)
{
#if defined(GENERIC_PSCI_SMP)
	/*
	 * With more than one processor: the others switch themselves off first, and the rest of
	 * this is done by the boot processor, the one the loader gave us. This call comes back
	 * on that processor only (on another one it has it call loader_return() in its turn).
	 */
	psci_smp_stop_others();
#endif
	hakios_ufs_quiesce();          /* this kernel's requests to the storage done, UEFI's list as it was, for the log */
	hakios_adreno_quiesce();       /* the GPU block, if it was started, has tables in memory that is about to be reused */
	hakios_wifi_quiesce();         /* the Wi-Fi DSP, if it still runs (a panic), is not left to itself */
	hakios_adsp_quiesce();         /* nor the audio DSP */
	hakios_slpi_quiesce();         /* nor the sensor DSP */
	if (hakios_cdsp_active) {
		hakios_cdsp_quiesce();         /* nor the compute DSP (cdsp=1 only) */
	}
	hakios_mpss_quiesce();         /* nor the modem */
	alioth_mdm_quiesce();          /* nor the K40's own (an SDX55 on PCIe2): held in reset, the SMMU as found */
	hakios_ddr_quiesce();          /* and the vote for the memory's bandwidth taken away */
	hakios_haptic_quiesce();       /* the vibration motor's chip back into reset, if it was let out */
	hakios_torch_quiesce();        /* the flashlight off, if it was lit */
	hakios_ir_quiesce();           /* the IR LED's pins at rest, its engine stopped, its SMMU slot and clock vote as found (ir=N) */
	hakios_camera_quiesce();       /* the camera powered down, if it was powered up */
	hakios_mic_quiesce();          /* (what the microphones' path did, said again: it happens in the log's middle) */
	hakios_otg_quiesce();          /* USB host mode (otg=N): what the port did, said again */
	hakios_nfc_quiesce();          /* the NFC chip off (VEN low), if nfc=N switched it on */
	hakios_usb_quiesce();          /* the USB controller stopped, if this kernel drove it (usb=2): the loader restarts its link */
#if defined(GENERIC_PSCI_SMP)
	if (hakios_lowbatt_off) {
		loader_return_power_off();      /* (the panel is left as it is: dark since the shutdown began) */
	}
#endif
	alioth_display_quiesce();     /* the display engine on the UEFI's framebuffer again, unscaled, for the loader's picture */
	/*
	 * A panic's text is first collected in the panic buffer and only later
	 * flushed to the console; if the console itself is what failed, that
	 * never happens. Append the buffer so the loader gets it either way.
	 */
	loader_log_linearize();
	if (!loader_return_entered) {
		loader_log_append_msgbuf();
	}
	if (!loader_return_entered && debug_buf_base != NULL && debug_buf_ptr > debug_buf_base &&
	    (size_t)(debug_buf_ptr - debug_buf_base) < 256 * 1024) {
		loader_log_puts("\n--- panic buffer ---\n");
		for (const char *c = debug_buf_base; c < debug_buf_ptr; c++) {
			loader_log_putc(*c);
		}
	}
	loader_jump(0, 0);
}

/*
 * Bring-up aid: stop here if the loader asked for checkpoint n. And boot-arg test_hang=n (17 and on: the arguments
 * are read by then): stay at checkpoint n for good, interrupts off, no heartbeat ever -- a kernel that hangs early, as
 * an 11 GB window seemed to make it (2026-11-01 20:08), for trying the loader's way with one on the usual layout.
 */
void
loader_checkpoint(uint64_t n)
{
	uint32_t hang = 0;

	if (loader_stub_slot[2] == n) {
		loader_jump(2, n);
	}
	if (n >= 17 && PE_parse_boot_argn("test_hang", &hang, sizeof(hang)) && hang == n) {
		loader_log_puts("\n--- test_hang: the kernel stays here for good, as asked ---\n");
		__asm__ volatile ("msr daifset, #0xf");
		for (;;) {
			__asm__ volatile ("wfe");
		}
	}
}

/*
 * boot-arg loader_return_after=<seconds>: hand control back to the loader
 * after that long, whatever the kernel is doing. This is how the log gets out
 * when the kernel does not panic but simply waits (e.g. for a root device).
 */
/*
 * For trying the ways out when there is more than one processor: boot-arg return_cpu=<n> has
 * that processor make the timed return, from an interrupt handler -- any but the boot processor
 * has to hand it over (psci_smp_stop_others()) --, and return_panic=1 makes a panic of it.
 */
static void
loader_return_test(void *as_panic)
{
	if (as_panic != (void *)1) {
		panic("return_panic: the panic that was asked for, on cpu %d", cpu_number());
	}
	loader_return();
}

static void
loader_return_timer(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	static const char banner[] = "\n--- loader_return_after expired ---\n";
	uint32_t cpu = 0, as_panic = 0;

	for (const char *c = banner; *c; c++) {
		loader_log_putc(*c);
	}
	PE_parse_boot_argn("return_panic", &as_panic, sizeof(as_panic));
	if (!as_panic) {
		hakios_var_save_on_return();   /* the data volume kept, while the system is still whole */
		hakios_adreno_stop();          /* a GPU kept for the system is given back while there is a thread to wait in */
		hakios_wifi_stop();            /* and the Wi-Fi DSP, if it runs, shut down */
		hakios_adsp_stop();            /* and the audio DSP */
		hakios_slpi_stop();            /* and the sensor DSP */
		if (hakios_cdsp_active) {
			hakios_cdsp_stop();    /* and the compute DSP (cdsp=1 only) */
		}
		hakios_mpss_stop();            /* and the modem */
	}
	if (PE_parse_boot_argn("return_cpu", &cpu, sizeof(cpu)) && cpu <= (uint32_t)ml_get_max_cpu_number() &&
	    cpu_xcall((int)cpu, loader_return_test, (void *)(uintptr_t)(as_panic ? 2 : 1)) == KERN_SUCCESS) {
		for (;;) {
			delay_for_interval(1000, NSEC_PER_MSEC);        /* that processor ends it */
		}
	}
	loader_return_test((void *)(uintptr_t)(as_panic ? 2 : 1));
}

/*
 * boot-arg loader_return_wall=1 (2026-12-08): loader_return_after counted on CNTVCT_EL0, the counter that runs on while
 * the system sleeps (psci_smp.c's sleep loop counts by it). The timer above runs on mach_absolute_time(), which stops
 * for a sleep (ml_arm_sleep()): the owner's run of 12-08 21:26 slept 10 x 20 s and did not end at its 480 s. With it,
 * a sleeping system wakes for the run's end (hakios_sleep_run_over()) and loader_stop_poll() ends the run within a
 * second; the timer stays as the end for a run that never slept. Off by default; tools/k40.py puts it on its runs.
 */
static uint64_t loader_return_wall_at;          /* CNTVCT_EL0 of the run's end; 0: not asked for */

static uint64_t
loader_return_counter(void)
{
	__builtin_arm_isb(ISB_SY);
	return __builtin_arm_rsr64("CNTVCT_EL0");
}

__startup_func
static void
loader_return_timer_init(void)
{
	uint32_t seconds = 0, wall = 0;
	uint64_t deadline;

	if (!PE_parse_boot_argn("loader_return_after", &seconds, sizeof(seconds)) || seconds == 0) {
		return;
	}
	thread_call_t call = thread_call_allocate(loader_return_timer, NULL);
	clock_interval_to_deadline(seconds, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(call, deadline);
	if (PE_parse_boot_argn("loader_return_wall", &wall, sizeof(wall)) && wall != 0) {
		loader_return_wall_at = loader_return_counter() + (uint64_t)seconds * __builtin_arm_rsr64("CNTFRQ_EL0");
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, loader_return_timer_init);

/*
 * A loader that watches from another core also listens to the host, and passes on a request to
 * end the run ("xl stop") by setting loader_live.stop. Look once a second.
 */
static thread_call_t loader_stop_call;

static void
loader_stop_poll(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	if (loader_return_wall_at != 0 && loader_return_counter() >= loader_return_wall_at) {
		loader_return_wall_at = 0;
		loader_return_timer(NULL, NULL);      /* (loader_return_wall=1: the run's end by the counter, after a sleep) */
	}
	if (loader_live.stop) {
		static const char banner[] = "\n--- the host asked for the end of the run: back to the loader ---\n";
		for (const char *c = banner; *c; c++) {
			loader_log_putc(*c);
		}
		hakios_var_save_on_return();
		hakios_adreno_stop();
		hakios_wifi_stop();
		hakios_adsp_stop();
		hakios_slpi_stop();
		if (hakios_cdsp_active) {
			hakios_cdsp_stop();
		}
		loader_return();
	}
	clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(loader_stop_call, deadline);
}

__startup_func
static void
loader_stop_poll_init(void)
{
	loader_stop_call = thread_call_allocate(loader_stop_poll, NULL);
	loader_stop_poll(NULL, NULL);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, loader_stop_poll_init);

/*
 * boot-arg hv_wdt_pet=1: the loader has armed the Qualcomm hypervisor's
 * virtual watchdog (it resets the phone when a kernel hangs, so that test
 * runs need nobody at the device). Its timeout is at most 65 seconds; feed
 * it from a timer so that a healthy kernel can run for as long as it likes.
 */
#define VIRT_WDT_PET            0x86000007u
#define HV_WDT_PET_SECONDS      10

static thread_call_t hv_wdt_call;
static uint32_t hv_wdt_enabled;

#define MEMORY_REPORT_BEATS     6               /* a line about memory every so many heartbeats */

extern unsigned int memorystatus_available_pages, memorystatus_available_pages_critical,
    memorystatus_available_pages_critical_base;
extern uint32_t c_segment_pages_compressed;
extern _Atomic uint64_t ramfs_pages_in_use;
extern void MiniIOSurfaceUsage(uint32_t *count, uint64_t *bytes);

/*
 * Where the memory is, in megabytes: for reading a session's log afterwards. "available" is what
 * the kernel's own count says (free and file-backed): below the first threshold it kills idle
 * daemons, and once none is left and it is below the second, whatever is next in line -- the
 * window server included.
 */
void hakios_memory_line(char *buf, size_t len);

/* The line itself (also kern.hakios_memory, for a job list to keep: bsd/miscfs/apfs/apfs_vfsops.c) */
void
hakios_memory_line(char *buf, size_t len)
{
#define MB(pages)       ((unsigned int)(((uint64_t)(pages) * PAGE_SIZE) >> 20))
	uint32_t surfaces = 0;
	uint64_t surface_bytes = 0;

	MiniIOSurfaceUsage(&surfaces, &surface_bytes);
	snprintf(buf, len, "memory: free %u, files %u, programs %u, wired %u (%u surfaces %u, ramfs %u), compressor %u "
	    "(holding %u) MB; available %u, kills below %u (the idle) and %u (anybody)\n",
	    MB(vm_page_free_count), MB(vm_page_pageable_external_count), MB(vm_page_pageable_internal_count),
	    MB(vm_page_wire_count), surfaces, (unsigned int)(surface_bytes >> 20),
	    MB(os_atomic_load(&ramfs_pages_in_use, relaxed)),
	    MB(VM_PAGE_COMPRESSOR_COUNT), MB(c_segment_pages_compressed),
	    MB(memorystatus_available_pages),
	    MB(memorystatus_available_pages_critical), MB(memorystatus_available_pages_critical_base));
#undef MB
}

/*
 * The part of the kernel's DATA range that allocations of 256 KB and more come from (kmem_large_ranges: the GPU's
 * buffers, the surfaces, big kalloc data), in MB: how big, how much is taken, and the biggest hole in it. A buffer
 * of 4-11 MB is refused once no hole is that big, however much memory is free (2026-11-03 00:01, 233734-play.log:
 * with 3 GB free, the screen garbled and backboardd faulted). Also for the GPU's and the surfaces' refusals.
 */
void hakios_data_range(uint32_t *size_mb, uint32_t *used_mb, uint32_t *hole_mb);

void
hakios_data_range(uint32_t *size_mb, uint32_t *used_mb, uint32_t *hole_mb)
{
	const struct mach_vm_range r = kmem_large_ranges[KMEM_RANGE_ID_DATA];
	mach_vm_offset_t at = r.min_address;
	uint64_t used = 0, hole = 0;
	vm_map_entry_t e;

	vm_map_lock_read(kernel_map);
	for (e = vm_map_first_entry(kernel_map); e != vm_map_to_entry(kernel_map); e = e->vme_next) {
		mach_vm_offset_t s = e->vme_start, t = e->vme_end;

		if (t <= r.min_address) {
			continue;
		}
		if (s >= r.max_address) {
			break;
		}
		s = MAX(s, r.min_address);
		t = MIN(t, r.max_address);
		if (s > at && s - at > hole) {
			hole = s - at;
		}
		used += t - s;
		at = t;
	}
	vm_map_unlock_read(kernel_map);
	if (r.max_address > at && r.max_address - at > hole) {
		hole = r.max_address - at;
	}
	*size_mb = (uint32_t)((r.max_address - r.min_address) >> 20);
	*used_mb = (uint32_t)(used >> 20);
	*hole_mb = (uint32_t)(hole >> 20);
}

static void
memory_report(void)
{
	char line[256];
	uint32_t size, used, hole;

	hakios_memory_line(line, sizeof(line));
	printf("%s", line);
	hakios_data_range(&size, &used, &hole);
	printf("memory: the kernel's range for big data buffers (%#llx-%#llx): %u MB, %u taken, the biggest hole %u MB\n",
	    (unsigned long long)kmem_large_ranges[KMEM_RANGE_ID_DATA].min_address,
	    (unsigned long long)kmem_large_ranges[KMEM_RANGE_ID_DATA].max_address, size, used, hole);
	hakios_adreno_minute();                /* (and how warm the GPU is, if it is in use) */
}

/* ---- the pages of ramfs's files, out of the kernel's address space ------------------------------------------- */

/*
 * (ramfs_physmap=1, bsd/miscfs/ramfs/ramfs.c.) A page of a file is a page of the VM's own: wired, in an object of
 * its own at its physical address, and reached through the physical map -- as the pmap keeps its tables
 * (arm/pmap/pmap_data.c). Before 2026-11-03 each was an allocation in kernel_map's DATA range: 1.3 GB of files were
 * 333,000 of them, scattered through the part of the range big buffers come from, and the GPU's and the surfaces'
 * buffers of 4-11 MB found no room any more (233734-play.log). A data volume of 8 GB could never have been filled.
 */
static vm_object_t hakios_file_object;

void hakios_file_pages_init(void);
void *hakios_file_page_alloc(bool wait);
void hakios_file_page_free(void *page);

void
hakios_file_pages_init(void)
{
	if (hakios_file_object == VM_OBJECT_NULL) {
		hakios_file_object = vm_object_allocate((vm_object_size_t)64 << 30);
		hakios_file_object->copy_strategy = MEMORY_OBJECT_COPY_NONE;
	}
}

/* wait=false: never wait for memory (the page-out path may be the one asking) */
void *
hakios_file_page_alloc(bool wait)
{
	vm_page_t mem;
	pmap_paddr_t pa;

	if (hakios_file_object == VM_OBJECT_NULL) {
		hakios_file_pages_init();       /* (ramfs_init() makes it; should a page be asked for before that) */
	}
	while ((mem = vm_page_grab()) == VM_PAGE_NULL) {
		if (!wait) {
			return NULL;
		}
		VM_PAGE_WAIT();
	}
	vm_page_lock_queues();
	vm_page_wire(mem, VM_KERN_MEMORY_FILE, TRUE);
	vm_page_unlock_queues();
	pa = (pmap_paddr_t)ptoa(VM_PAGE_GET_PHYS_PAGE(mem));
	vm_object_lock(hakios_file_object);
	vm_page_insert_wired(mem, hakios_file_object, (vm_object_offset_t)(pa - gPhysBase), VM_KERN_MEMORY_FILE);
	vm_object_unlock(hakios_file_object);
	bzero((void *)phystokv(pa), PAGE_SIZE);
	return (void *)phystokv(pa);
}

void
hakios_file_page_free(void *page)
{
	pmap_paddr_t pa = kvtophys((vm_offset_t)page);
	vm_page_t mem;

	vm_object_lock(hakios_file_object);
	mem = vm_page_lookup(hakios_file_object, (vm_object_offset_t)(pa - gPhysBase));
	if (mem == VM_PAGE_NULL) {
		panic("hakios_file_page_free: %p (%#llx) is not a page of a file", page, (unsigned long long)pa);
	}
	vm_page_lock_queues();
	vm_page_free(mem);
	vm_page_unlock_queues();
	vm_object_unlock(hakios_file_object);
}

static void
hv_wdt_feed(void)
{
	if (hv_wdt_enabled) {
		register uint64_t x0 __asm__("x0") = VIRT_WDT_PET;
		register uint64_t x1 __asm__("x1") = 0;
		register uint64_t x2 __asm__("x2") = 0;
		register uint64_t x3 __asm__("x3") = 0;

		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
		    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	}
}

/*
 * For the boot processor while the system sleeps (psci_smp.c psci_smp_sleep_boot_cpu(), syssleep=1), when no thread call
 * runs: the watchdog fed and the heartbeat raised (FEED), as hv_wdt_pet() does, so that neither the hypervisor nor a
 * watching loader takes a sleeping kernel for a hung one. Says whether the host has asked for the run to end: the system
 * wakes for that, and loader_stop_poll() ends the run as usual a second later. Interrupts off, nothing else running.
 * (W8, from oosexgang/hakios-xnu-kernel common 8637bd1a: sleep: the system sleeps (syssleep=1).)
 */
bool hakios_sleep_alive(bool feed);

bool
hakios_sleep_alive(bool feed)
{
	if (feed) {
		hv_wdt_feed();
		loader_live.heartbeat++;
	}
	return loader_live.stop != 0;
}

/* For the same loop: the run's end has come by the counter (loader_return_wall=1) -- the system wakes for it */
bool hakios_sleep_run_over(void);

bool
hakios_sleep_run_over(void)
{
	return loader_return_wall_at != 0 && loader_return_counter() >= loader_return_wall_at;
}

/* Every HV_WDT_PET_SECONDS: feed the watchdog if there is one, and show any watching loader a sign of life. */
static void
hv_wdt_pet(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	hv_wdt_feed();
	if (++loader_live.heartbeat % MEMORY_REPORT_BEATS == 0) {
		memory_report();
	}

	clock_interval_to_deadline(HV_WDT_PET_SECONDS, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(hv_wdt_call, deadline);
}

__startup_func
static void
hv_wdt_pet_init(void)
{
	PE_parse_boot_argn("hv_wdt_pet", &hv_wdt_enabled, sizeof(hv_wdt_enabled));
	hv_wdt_call = thread_call_allocate(hv_wdt_pet, NULL);
	hv_wdt_pet(NULL, NULL);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hv_wdt_pet_init);

/*
 * The kernel's log, what the loader (and usbsh "dmesg") hands back, kept for what it is for: a DEVELOPMENT kernel logs
 * every TCP connection (bsd/netinet/tcp_log.c, TCP_LOG_ENABLE_DEFAULT: "so_gencnt ... tcp connected"), and with Wi-Fi
 * up that filled the 128 KB buffer in 17 s -- a run's boot was gone before anybody could read it (2026-11-06,
 * logs/223152-play.kernel.log: 120-137 s of a 240 s run). Off unless boot-arg tcp_log=FLAGS asks (those of the sysctl
 * net.inet.tcp.log.enable, which still works).
 */
extern uint32_t tcp_log_enable_flags;

__startup_func
static void
tcp_log_quiet_init(void)
{
	uint32_t flags = 0;

	PE_parse_boot_argn("tcp_log", &flags, sizeof(flags));
	tcp_log_enable_flags = flags;
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, tcp_log_quiet_init);

/*
 * Boot-arg psci_probe=1 (11-22, WEEK-1121 P5): what the firmware's PSCI says it offers for idle, asked and said once
 * at boot -- PSCI_VERSION, PSCI_FEATURES of CPU_SUSPEND (bit 1: the extended StateID format; bit 0: OS-initiated
 * mode), of PSCI_SET_SUSPEND_MODE, SYSTEM_SUSPEND, CPU_DEFAULT_SUSPEND and PSCI_STAT_*. Queries only: no state of the
 * firmware or of a core changes. The groundwork for CPU idle states (the phone's device tree, qcom,lpm-levels: per
 * core "rail-pc" = PSCI mode 4, power down; per cluster "llcc-off" = (0xc24 << 4); see work/research/psci-idle.md).
 */
extern uint32_t psci_smp_hvc;

static int64_t
psci_probe_call(uint64_t function, uint64_t arg1)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = arg1;
	register uint64_t x2 __asm__("x2") = 0;
	register uint64_t x3 __asm__("x3") = 0;

	if (psci_smp_hvc) {
		__asm__ volatile ("hvc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
		    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	} else {
		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
		    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	}
	return (int64_t)x0;
}

/*
 * (11-22: said at boot, the lines were lost with the early log -- so it is kern.hakios.psci now, the sysctl in
 * bsd/dev/hakios.cpufreq.c: read it, and these are asked then. Without psci_probe=1 it answers "off".)
 */
size_t hakios_psci_probe_text(char *buf, size_t size);

size_t
hakios_psci_probe_text(char *buf, size_t size)
{
	uint32_t want = 0;
	static const struct {
		const char *name;
		uint32_t id;
	} asked[] = {
		{ "CPU_SUSPEND (64)", 0xC4000001u }, { "PSCI_SET_SUSPEND_MODE", 0x8400000Fu },
		{ "SYSTEM_SUSPEND (64)", 0xC400000Eu }, { "CPU_DEFAULT_SUSPEND (64)", 0xC400000Cu },
		{ "PSCI_STAT_RESIDENCY (64)", 0xC4000010u }, { "PSCI_STAT_COUNT (64)", 0xC4000011u },
		{ "CPU_OFF", 0x84000002u }, { "AFFINITY_INFO (64)", 0xC4000004u },
	};
	size_t n = 0;
	int64_t version;

	if (size < 1024) {
		return 0;
	}
	if (!PE_parse_boot_argn("psci_probe", &want, sizeof(want)) || want == 0) {
		return (size_t)scnprintf(buf, size, "off (boot-arg psci_probe=1 asks the firmware when this is read)\n");
	}
	version = psci_probe_call(0x84000000u, 0);      /* PSCI_VERSION */
	n += (size_t)scnprintf(buf + n, size - n, "PSCI %lld.%lld (%#llx), by %s\n", (version >> 16) & 0xffff,
	    version & 0xffff, (unsigned long long)version, psci_smp_hvc ? "HVC" : "SMC");
	for (unsigned i = 0; i < sizeof(asked) / sizeof(asked[0]); i++) {
		int64_t r = psci_probe_call(0x8400000Au, asked[i].id);     /* PSCI_FEATURES */

		n += (size_t)scnprintf(buf + n, size - n, "FEATURES %s (%#x): %lld (%#llx)%s\n", asked[i].name, asked[i].id,
		    r, (unsigned long long)r, r < 0 ? " = not supported" : "");
	}
	return n;
}

/*
 * kern.hakios.kthreads (the sysctl itself is in bsd/dev/hakios.cpufreq.c): one line per kernel thread -- its id, its
 * context switches (c_switch: every wake of a polling thread is one), its CPU time in microseconds, its priority and
 * its name ("-" if it has none) -- for the census of what wakes the cores (11-21, WEEK-1121 P1). Two reads a minute
 * apart give wakes/s and CPU per thread (work/tools/kthreads-diff.py). Read only; changes nothing.
 */
size_t hakios_kthreads_text(char *buf, size_t size);

size_t
hakios_kthreads_text(char *buf, size_t size)
{
	size_t n = 0;
	unsigned count = 0;
	thread_t th;

	if (size < 256) {
		return 0;
	}
	task_lock(kernel_task);
	queue_iterate(&kernel_task->threads, th, thread_t, task_threads) {
		char name[MAXTHREADNAMESIZE] = "";
		uint64_t ns = 0;

		if (n + 160 >= size) {
			break;
		}
		absolutetime_to_nanoseconds(recount_thread_time_mach(th), &ns);
		thread_get_thread_name(th, name);
		name[sizeof(name) - 1] = '\0';
		n += (size_t)scnprintf(buf + n, size - n, "%llu %u %llu %d %s\n", thread_tid(th), th->c_switch, ns / 1000,
		    th->sched_pri, name[0] ? name : "-");
		count++;
	}
	task_unlock(kernel_task);
	n += (size_t)scnprintf(buf + n, size - n, "# %u kernel threads\n", count);
	return n;
}
