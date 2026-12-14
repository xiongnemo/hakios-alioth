/*
 * The compute DSP of the Redmi K40 (alioth): the cDSP ("turing", Hexagon v66 with HVX; the dt's qcom,turing@8300000
 * -- not the modem), started by TrustZone, linked, and asked to run OUR code in an unsigned FastRPC process, so that
 * the camera's ISP can later run there (W10 P6.3; work/notes/cdsp-bringup-design.md). Boot-arg cdsp=1; nothing of
 * this file runs without it (the callers test hakios_cdsp_active / the boot-arg first).
 *
 * Made from hakios.slpi.c by work/wsl/mk-cdsp.py, as the SLPI was made from the audio DSP, with the cDSP's numbers
 * from this phone's own device tree (devices/redmi-k40/prebuilt/device-tree.dtb): processor 5 in the shared memory,
 * its SMP2P items 94 (its) and 432 (ours), its last words in item 601; IPCC client 6 (signal 0 GLINK, 2 SMP2P);
 * TrustZone's image 18; its memory pil_cdsp_region 0x87800000, 0x1400000 bytes (filled exactly by the image);
 * "cdsp" to the always-on processor; the proxy vote is cx.lvl at turbo (qcom,vdd_cx-uV-uA <384 ...>). Then by hand:
 *   - the FastRPC caller grew from the SLPI's (which already attaches and answers the sensors' process on this phone)
 *     to several calls at once (the listener's next2 waits in the DSP while our own calls go on), buffers mapped
 *     into the DSP's SMMU context without a copy, and INIT_CREATE: a new, unsigned process on the DSP running
 *     fastrpc_shell_unsigned_3, whose loader fetches our skel (devices/redmi-k40/dsp, libhakios_hvx_skel.so) through
 *     our listener and runs it;
 *   - the SMMU context for SID 0x1001 with mask 0x460 (dt qcom,msm_fastrpc_compute_cb1), checked by reading back;
 *   - the scm busy retry, the apps_std file service's shape and apps_mem -> INIT_MMAP follow the upstream HakiOS
 *     kernel's drivers/board/fastrpc.c and scm.h (hxk/common c094016b, vcvkk, APSL-2.0): thanks, vcvkk and HakiOS
 *     upstream. Linux's drivers/misc/fastrpc.c and qcom_q6v5_pas.c (GPL) were read for the protocol and the order of
 *     things only: written for xnu, not copied;
 *   - cdsp_msgd=1: the DSP's own log, from the shell's adspmsgd into a ring of ours (Qualcomm's quic/fastrpc user
 *     library, BSD-3, read for the protocol; the shell's code disassembled for what this one does: msgd_start()).
 * The firmware is the phone's own and stays local (never in the repository, CI or a kit): fw/cdsp/ of the system
 * image or the small image -- cdsp.mdt, cdsp.bNN, fastrpc_shell_unsigned_3 (kit/pull-firmware.sh, work/wsl/mk-fw-cdsp.sh)
 * -- and our skel beside them.
 *
 * The owner's six checks, in order; cdsp_stage=N stops after check N, always with the orderly stop:
 *   1 TrustZone takes and starts the image (steps 1-7)       4 our skel answers: INFO, round trips (step 12)
 *   2 SMP2P, GLINK, the FastRPC channel up (steps 8-10)      5 HVX in 128-byte mode, the clock, VTCM (step 13)
 *   3 an unsigned process created, the listener (step 11)    6 buffers mapped into the context: ADD_U8, PREVIEW (14)
 * Every line goes to the loader's log ("cdsp: ..."), and once more at the run's end.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.idle.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/uio_internal.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/vnode_internal.h>
#include <vm/vm_kern.h>
#include <sys/hakios.board.h>
#include <sys/hakios.input.h>
#include <sys/hakios.cdsp_abi.h>        /* (= devices/redmi-k40/dsp/hkdsp_abi.h, byte for byte: dsp/build.sh checks it) */
#include <sys/hakios.cdsp.h>            /* (P6.4: what the camera asks of this file) */

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern uint64_t kvtophys(vm_offset_t va);
extern void loader_return(void);
extern kern_return_t thread_terminate(thread_t thread);
extern vm_offset_t pe_arm_get_soc_base_phys(void);
extern dev_t mdevlookup(int devid);
extern int mdevgetkernelrange(dev_t dev, vm_offset_t *base, uint64_t *size);

/* What the Wi-Fi's DSP and this one both use (hakios.wifi.c). */
extern lck_mtx_t hakios_aop_mailbox_lock;
extern lck_mtx_t hakios_smem_alloc_lock;

static LCK_GRP_DECLARE(cdsp_lock_group, "hakios-cdsp");

#define STEPS                   14
#define CHECKS                  6
#define HAKIOS_SOC_BASE        0x00400000ul    /* where the loader says the phone's peripherals begin */

/* the last step of each of the owner's checks (cdsp_stage=N: the steps up to check_end[N - 1]) */
static const uint32_t check_end[CHECKS] = { 7, 10, 11, 12, 13, 14 };

static uint32_t last_step = STEPS, pause_ms = 500, listen_seconds = 1;
static uint32_t step;                   /* the one being performed */
static uint32_t new_from = 1;           /* every step is new here: each waits pause_ms after its announcement */
static char last_write[96] = "nothing written";
static bool leaving;                    /* on the way back to the loader after a panic: no lock is taken, nothing sleeps */
static volatile bool stopping;          /* hakios_cdsp_stop(): the run is ending; no step starts the DSP again */
static bool shutdown_frees = true;      /* dsp_shutdown() may give the DSP's memory back (not from another thread's stop) */

/*
 * Set by hakios_cdsp_init() when cdsp=1 starts the run; the stop and quiesce hooks (loader_return.c, hakios.input.c)
 * call into this file only when it is set, so that a boot without cdsp=1 runs nothing of it.
 */
volatile int hakios_cdsp_active;

/*
 * Every line goes to the log the loader reads from another core as well (as in hakios.wifi.c); cdsp_quiet=1: only
 * the few that say how it went (tell()), the rest to the kernel's own log. A first boot wants them all.
 */
extern void loader_log_putc(char c);
extern void thread_set_thread_name(thread_t thread, const char *name);

static LCK_MTX_DECLARE(say_lock, &cdsp_lock_group);
static bool quiet;

/*
 * Every line kept again in a ring of its own, said once more when the run ends (hakios_cdsp_stop()): the loader's
 * log keeps only its first 256 KB and its last 1 MB. Allocated by cdsp=1's start only (nothing without it).
 */
#define CDSP_HISTORY            (96u * 1024)
static char *cdsp_history;
static uint32_t cdsp_history_at;

static void
history_put(const char *line)
{
	if (cdsp_history == NULL) {
		return;
	}
	for (const char *c = line; *c != 0; c++) {
		cdsp_history[cdsp_history_at++ % CDSP_HISTORY] = *c;
	}
}

static void
history_tell(void)
{
	static const char banner[] = "\n--- cdsp: what the compute DSP's driver said during the run, again ---\n";
	uint32_t from = cdsp_history_at > CDSP_HISTORY ? cdsp_history_at - CDSP_HISTORY : 0;

	if (cdsp_history == NULL) {
		return;
	}
	for (const char *c = banner; *c != 0; c++) {
		loader_log_putc(*c);
	}
	for (uint32_t i = from; i < cdsp_history_at; i++) {
		loader_log_putc(cdsp_history[i % CDSP_HISTORY]);
	}
	cdsp_history_at = 0;
}

static void
say_line(const char *line, bool aloud)
{
	if (leaving) {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
		return;
	}
	lck_mtx_lock(&say_lock);
	history_put(line);
	if (!quiet || aloud) {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
	}
	printf("%s", line);
	lck_mtx_unlock(&say_lock);
}

static int say(const char *format, ...) __printflike(1, 2);
static int tell(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, false);
	return length;
}

static int
tell(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, true);
	return length;
}
#define printf say

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static uint64_t
now_us(void)
{
	uint64_t nanoseconds;

	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	return nanoseconds / 1000;
}

/* Until every write to memory so far has been carried out. */
static void
settle(void)
{
	__asm__ volatile ("dsb sy");
}

static bool
option(const char *name)
{
	uint32_t value = 0;

	return PE_parse_boot_argn(name, &value, sizeof(value)) && value != 0;
}

/* ---- register access (as in hakios.wifi.c) ------------------------------------------------------- */

static uint32_t __attribute__((noinline))
rd(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}

static void __attribute__((noinline))
wr(vm_offset_t address, uint32_t value)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (value), "r" (address) : "memory");
}

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static void
need(struct block *b)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
}

/* Time for the loader to note what has just been said, where it is not yet known to be harmless. */
static void
hold(void)
{
	if (step >= new_from && pause_ms && !leaving) {
		sleep_ms(pause_ms);
	}
}

static void
announce(const char *what)
{
	printf("cdsp: step %u: %s\n", step, what);
	hold();
}

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	value = rd(b->base + offset);
	printf("cdsp: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	need(b);
	printf("cdsp: %u: about to write %s %s at %#x: %#x\n", step, b->name, name, b->phys + offset, value);
	snprintf(last_write, sizeof(last_write), "step %u wrote %#x to %s %s at %#x", step, value, b->name, name, b->phys + offset);
	wr(b->base + offset, value);
}

/* ---- the shared memory (hakios.wifi.c, step 1) --------------------------------------------------- */

#define SMEM_PHYS               0x80900000UL
#define SMEM_SIZE               0x00200000u
#define SMEM_US                 0
#define SMEM_CDSP               5               /* dt: qcom,remote-pid of qcom,smp2p-cdsp and qcom,glink/cdsp */
#define SMEM_GLOBAL             0xfffe
#define SMEM_CANARY             0xa5a5

struct smem_table_entry {
	uint32_t offset, size, flags;
	uint16_t host0, host1;
	uint32_t cacheline, reserved[7];
};
struct smem_table {
	uint8_t magic[4];
	uint32_t version, count, reserved[5];
};
struct smem_partition {
	uint8_t magic[4];
	uint16_t host0, host1;
	uint32_t size, free_uncached, free_cached, reserved[3];
};
struct smem_entry {
	uint16_t canary, item;
	uint32_t size;
	uint16_t padding_data, padding_header;
	uint32_t reserved;
};
struct smem_item {
	uint32_t item, offset, size;
};

/*
 * The DSP's items (dt: qcom,smem of qcom,smp2p-cdsp, <94 432>: the item the DSP writes first, then
 * ours -- the Wi-Fi's <617 616> are in the same order; taken the other way round, the DSP made
 * our item its own and never said "up" --, and qcom,smem-id 601 of qcom,turing@8300000, which is in the
 * global partition). GLINK's three are in our partition with the DSP (0 and 5).
 */
#define ITEM_SMP2P_OURS         432u
#define ITEM_SMP2P_THEIRS       94u
#define ITEM_CRASH_REASON       601u
#define ITEM_GLINK_DESCRIPTOR   478u
#define ITEM_GLINK_OUR_QUEUE    479u

static const volatile uint8_t *smem;

static bool
smem_peek(uint64_t offset, void *to, uint32_t size)
{
	if (smem == NULL) {
		smem = (const volatile uint8_t *)ml_io_map_unmappable(SMEM_PHYS, SMEM_SIZE, VM_WIMG_WCOMB);
	}
	if (offset + size > SMEM_SIZE) {
		return false;
	}
	for (uint32_t i = 0; i < size; i++) {
		((uint8_t *)to)[i] = smem[offset + i];
	}
	return true;
}

static void
smem_poke(uint32_t offset, uint32_t value)
{
	wr((vm_offset_t)smem + offset, value);
}

static uint32_t
smem_word(uint32_t offset)
{
	return rd((vm_offset_t)smem + offset);
}

static uint32_t
smem_partition(uint16_t one, uint16_t other, uint32_t *cacheline, uint32_t *size)
{
	struct smem_table table;
	struct smem_table_entry entry;
	struct smem_partition header;

	if (!smem_peek(SMEM_SIZE - 0x1000, &table, sizeof(table)) || memcmp(table.magic, "$TOC", 4) != 0 || table.version != 1 ||
	    table.count > 64) {
		return 0;
	}
	for (uint32_t i = 0; i < table.count; i++) {
		if (!smem_peek(SMEM_SIZE - 0x1000 + sizeof(table) + i * sizeof(entry), &entry, sizeof(entry)) || entry.offset == 0 ||
		    entry.size == 0) {
			continue;
		}
		if (!((entry.host0 == one && entry.host1 == other) || (entry.host0 == other && entry.host1 == one))) {
			continue;
		}
		if ((uint64_t)entry.offset + entry.size > SMEM_SIZE - 0x1000 || !smem_peek(entry.offset, &header, sizeof(header)) ||
		    memcmp(header.magic, "$PRT", 4) != 0 || header.size != entry.size) {
			return 0;
		}
		*cacheline = entry.cacheline;
		*size = entry.size;
		return entry.offset;
	}
	return 0;
}

static unsigned
smem_items(uint32_t partition, uint32_t cacheline, struct smem_item *found, unsigned max)
{
	struct smem_partition header;
	struct smem_entry entry;
	uint32_t at, step_back;
	unsigned count = 0;

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.size ||
	    header.free_cached > header.size) {
		return 0;
	}
	for (at = sizeof(header); at + sizeof(entry) <= header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > header.size) {
			break;
		}
		if (count < max) {
			found[count].item = entry.item;
			found[count].offset = partition + at + sizeof(entry) + entry.padding_header;
			found[count].size = entry.size - entry.padding_data;
		}
		count++;
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (cacheline == 0 || (cacheline & (cacheline - 1))) {
		return count;
	}
	step_back = ((uint32_t)sizeof(entry) + cacheline - 1) & ~(cacheline - 1);
	for (at = header.size - step_back; at > header.free_cached && at < header.size;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > at) {
			break;
		}
		if (count < max) {
			found[count].item = entry.item;
			found[count].offset = partition + at - entry.size;
			found[count].size = entry.size - entry.padding_data;
		}
		count++;
		if (entry.size + step_back > at) {
			break;
		}
		at -= entry.size + step_back;
	}
	return count;
}

/* An item the DSP and we share: in the partition of the two, or else in the global one. Where it is; 0: nowhere. */
static uint32_t
smem_item(uint32_t item, uint32_t *size)
{
	static struct smem_item found[256];
	static const uint16_t hosts[2][2] = { { SMEM_US, SMEM_CDSP }, { SMEM_GLOBAL, SMEM_GLOBAL } };

	for (unsigned h = 0; h < 2; h++) {
		uint32_t cacheline = 0, partition_size = 0;
		uint32_t partition = smem_partition(hosts[h][0], hosts[h][1], &cacheline, &partition_size);
		unsigned count = smem_items(partition, cacheline, found, 256);

		for (unsigned i = 0; i < count && i < 256; i++) {
			if (found[i].item == item) {
				*size = found[i].size;
				return found[i].offset;
			}
		}
	}
	return 0;
}

static void
show_partition(void)
{
	static struct smem_item found[256];
	struct smem_partition header;
	uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_CDSP, &cacheline, &size);
	unsigned count;
	char line[320];

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		printf("cdsp: %u: there is no partition for us and the compute DSP (0 and 5)\n", step);
		return;
	}
	count = smem_items(partition, cacheline, found, 256);
	printf("cdsp: %u: the partition for us and the compute DSP (0 and 5): at %#lx, %#x bytes, of which %#x free; %u items\n", step,
	    SMEM_PHYS + partition, size, header.free_cached - header.free_uncached, count);
	for (unsigned i = 0; i < count && i < 256;) {
		int at = 0;

		for (unsigned n = 0; n < 12 && i < count && i < 256; n++, i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %u (%u)", found[i].item, found[i].size);
		}
		printf("cdsp: %u:   items (bytes):%s\n", step, line);
	}
}

/* ---- SMP2P ---------------------------------------------------------------------------------------- */

struct smp2p {
	uint32_t magic;
	uint32_t version;
	uint16_t local, remote, total, valid;
	uint32_t flags;
	struct {
		char name[16];
		uint32_t value;
	} entry[16];
};
#define SMP2P_MAGIC             0x504d5324
#define SMP2P_VERSION           1
#define SMP2P_RESTART_ACKS      1u
#define SMP2P_RESTART_DONE      (1u << 0)
#define SMP2P_RESTART_ACK       (1u << 1)
#define SMP2P_AT_VERSION        4
#define SMP2P_AT_PROCESSORS     8
#define SMP2P_AT_COUNTS         12
#define SMP2P_AT_FLAGS          16
#define SMP2P_AT_NAME(i)        (20 + 20 * (i))
#define SMP2P_AT_VALUE(i)       (36 + 20 * (i))

/* The bits of the DSP's entry "slave-kernel" (dt: the interrupts of qcom,lpass@3700000). */
#define DSP_FATAL               (1u << 0)
#define DSP_READY               (1u << 1)
#define DSP_HANDOVER            (1u << 2)
#define DSP_STOP_ACK            (1u << 3)
#define DSP_SHUTDOWN_ACK        (1u << 7)

/* Our entry (dt: the child "master-kernel" of qcom,smp2p-adsp; "qcom,force-stop" of qcom,lpass@3700000). */
#define OUR_ENTRY_STOP          "master-kernel"
#define DSP_STOP                (1u << 0)

static bool
dsp_words(struct smp2p *words)
{
	static uint32_t at;
	uint32_t size = 0;

	if (at == 0) {
		at = smem_item(ITEM_SMP2P_THEIRS, &size);
		if (at == 0 || size < sizeof(*words)) {
			at = 0;
			return false;
		}
	}
	return smem_peek(at, words, sizeof(*words)) && words->magic == SMP2P_MAGIC;
}

static int
smp2p_entry(const struct smp2p *words, const char *name)
{
	for (unsigned i = 0; i < words->valid && i < 16; i++) {
		if (strncmp(words->entry[i].name, name, sizeof(words->entry[i].name)) == 0) {
			return (int)i;
		}
	}
	return -1;
}

static uint32_t
dsp_state(const struct smp2p *words)
{
	int entry = smp2p_entry(words, "slave-kernel");

	return entry < 0 ? 0 : words->entry[entry].value;
}

static void
show_words(const char *prefix, const struct smp2p *words)
{
	char line[320];
	int at = 0;

	line[0] = 0;
	for (unsigned i = 0; i < words->valid && i < 16 && at < (int)sizeof(line) - 40; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %.16s = %#x;", words->entry[i].name, words->entry[i].value);
	}
	printf("cdsp: %u: %s: SMP2P version %u, features %#x, from processor %u to %u, flags %#x, %u of %u entries:%s\n", step, prefix,
	    words->version & 0xff, words->version >> 8, words->local, words->remote, words->flags, words->valid, words->total, line);
}

static void
show_crash_reason(void)
{
	char text[81];
	uint32_t size = 0, at = smem_item(ITEM_CRASH_REASON, &size);

	if (at == 0 || size == 0) {
		printf("cdsp: %u: item %u, the DSP's last words: not there\n", step, ITEM_CRASH_REASON);
		return;
	}
	bzero(text, sizeof(text));
	smem_peek(at, text, size < sizeof(text) - 1 ? size : sizeof(text) - 1);
	if (text[0] == 0) {
		printf("cdsp: %u: item %u, the DSP's last words (%u bytes): none\n", step, ITEM_CRASH_REASON, size);
	} else {
		printf("cdsp: %u: THE COMPUTE DSP'S LAST WORDS (item %u, %u bytes): \"%s\"\n", step, ITEM_CRASH_REASON, size, text);
	}
}

/* ---- the doorbells, and the mailbox to the always-on processor (hakios.wifi.c, steps 2 and 7) ------ */

#define QMP_MAGIC               0x00
#define QMP_MAGIC_VALUE         0x4d41494c
#define QMP_VERSION             0x04
#define QMP_THEIR_LINK          0x0c
#define QMP_THEIR_LINK_ACK      0x10
#define QMP_THEIR_CHANNEL       0x14
#define QMP_THEIR_CHANNEL_ACK   0x18
#define QMP_OUR_LINK            0x24
#define QMP_OUR_LINK_ACK        0x28
#define QMP_OUR_CHANNEL         0x2c
#define QMP_OUR_CHANNEL_ACK     0x30
#define QMP_OUR_BOX_SIZE        0x34
#define QMP_OUR_BOX             0x38
#define QMP_UP                  0x0000ffffu
#define QMP_DOWN                0xffff0000u
#define QMP_MESSAGE             64

static struct block aoss = { "mailbox", 0x0c300000, 0x400, 0 };

#define IPCC_SEND               0x0c
#define IPCC_RECEIVED           0x10
#define IPCC_ENABLE             0x14
#define IPCC_DISABLE            0x18
#define IPCC_CLEAR              0x1c
#define IPCC_NOBODY             0xffffffffu
#define IPCC_AOP                0u
#define IPCC_CDSP               6u              /* dt: interrupts <6 2 1> of qcom,smp2p-cdsp, <6 0 1> of glink/cdsp */
#define IPCC_GLINK              0u
#define IPCC_SMP2P              2u

static struct block ipcc = { "ipcc", 0x00408000, 0x1000, 0 };

static struct {
	uint32_t glink, smp2p, said;
	uint64_t since;
} doorbell;

/*
 * The compute DSP's rings, counted and cleared. Another's ring (the Wi-Fi DSP's, the always-on
 * processor's) is left for whoever listens for it: IPCC names the same one until it is cleared,
 * so the look ends there.
 */
static void
doorbells(void)
{
	for (unsigned i = 0; i < 8; i++) {
		uint32_t who = rd(ipcc.base + IPCC_RECEIVED);

		if (who == IPCC_NOBODY || who >> 16 != IPCC_CDSP) {
			return;
		}
		wr(ipcc.base + IPCC_CLEAR, who);
		doorbell.glink += (who & 0xffff) == IPCC_GLINK;
		doorbell.smp2p += (who & 0xffff) == IPCC_SMP2P;
		if (doorbell.said < 24) {
			uint64_t now = now_us() - doorbell.since;

			doorbell.said++;
			printf("cdsp: doorbell: +%llu.%03llu ms: signal %u of the compute DSP; heard and cleared\n", now / 1000, now % 1000,
			    who & 0xffff);
		}
	}
}

static uint32_t our_box;                /* where in the message memory our mailbox is; 0: not open */

static bool
mailbox_wait(uint32_t offset, uint32_t value, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if (rd(aoss.base + offset) == value) {
			return true;
		}
		sleep_us(100);
	}
	return rd(aoss.base + offset) == value;
}

static void
ring_aop(void)
{
	wr(ipcc.base + IPCC_SEND, IPCC_AOP << 16 | 0);
}

/* Linux's qmp_open(), as hakios.wifi.c does it; what is done already is found done. Under the mailbox's lock. */
static bool
mailbox_open(void)
{
	uint32_t box, size;

	need(&aoss);
	need(&ipcc);
	if (get(&aoss, "magic", QMP_MAGIC) != QMP_MAGIC_VALUE || get(&aoss, "version", QMP_VERSION) != 1) {
		printf("cdsp: %u: not a mailbox this knows\n", step);
		return false;
	}
	box = get(&aoss, "our mailbox", QMP_OUR_BOX);
	size = get(&aoss, "our mailbox's size", QMP_OUR_BOX_SIZE);
	if (size < QMP_MESSAGE + 4 || box < 0x3c || box + size > aoss.size || (box & 3)) {
		printf("cdsp: %u: our mailbox is not where a message fits\n", step);
		return false;
	}
	if (rd(aoss.base + QMP_OUR_LINK) == QMP_UP && rd(aoss.base + QMP_OUR_LINK_ACK) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL) == QMP_UP && rd(aoss.base + QMP_THEIR_CHANNEL) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL_ACK) == QMP_UP) {
		printf("cdsp: %u: the mailbox is open already (the Wi-Fi's start, or a kernel before this one, opened it)\n", step);
		our_box = box;
		return true;
	}
	put(&aoss, "their link, seen by us", QMP_THEIR_LINK_ACK, rd(aoss.base + QMP_THEIR_LINK));
	put(&aoss, "our link", QMP_OUR_LINK, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_LINK_ACK, QMP_UP, 1000)) {
		printf("cdsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR LINK within a second; taken down again\n", step);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_THEIR_CHANNEL, QMP_UP, 1000)) {
		printf("cdsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT OPEN ITS CHANNEL within a second; ours is taken down again\n", step);
		put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_DOWN);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	put(&aoss, "their channel, seen by us", QMP_THEIR_CHANNEL_ACK, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_CHANNEL_ACK, QMP_UP, 1000)) {
		printf("cdsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR CHANNEL within a second; taken down again\n", step);
		put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_DOWN);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	printf("cdsp: %u: THE MAILBOX TO THE ALWAYS-ON PROCESSOR IS OPEN\n", step);
	our_box = box;
	return true;
}

/* A message to the always-on processor (Linux's qmp_send()), under the lock the Wi-Fi's start takes too. */
static bool
mailbox_send(const char *text)
{
	uint32_t words[QMP_MESSAGE / 4] = { 0 };
	bool sent = false;

	if (!leaving) {
		lck_mtx_lock(&hakios_aop_mailbox_lock);
	}
	if (our_box == 0 && (leaving || !mailbox_open())) {
		goto out;
	}
	strlcpy((char *)words, text, sizeof(words));
	printf("cdsp: %u: about to tell the always-on processor \"%s\"\n", step, text);
	snprintf(last_write, sizeof(last_write), "step %u sent the always-on processor a message", step);
	if (rd(aoss.base + our_box) != 0) {
		printf("cdsp: %u: our mailbox still holds a message of %u bytes: not sent\n", step, rd(aoss.base + our_box));
		goto out;
	}
	for (unsigned i = 0; i < QMP_MESSAGE / 4; i++) {
		wr(aoss.base + our_box + 4 + 4 * i, words[i]);
	}
	wr(aoss.base + our_box, QMP_MESSAGE);
	(void)rd(aoss.base + our_box);
	ring_aop();
	if (!mailbox_wait(our_box, 0, 1000)) {
		printf("cdsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT TAKE THE MESSAGE within a second; it is taken back\n", step);
		wr(aoss.base + our_box, 0);
		goto out;
	}
	printf("cdsp: %u: the always-on processor has taken it\n", step);
	sent = true;
out:
	if (!leaving) {
		lck_mtx_unlock(&hakios_aop_mailbox_lock);
	}
	return sent;
}

/* ---- RPMh: the SoC's CX rail, raised while the DSP boots ----------------------------------------------- */

/*
 * The cDSP's proxy vote is cx.lvl, the rail of most of the SoC's logic, at turbo (dt qcom,turing@8300000:
 * qcom,vdd_cx-uV-uA <384 100000>; Linux's qcom_q6v5_pas proxy-votes the "cx" domain at its top level until the DSP's
 * handover). Unlike the SLPI's LCX/LMX, CX carries everything else, and the vote of the application processor's
 * sequencer that the boot chain left on it is not readable: a request lower than that would lower it for the whole
 * SoC. So the vote only raises (RPMh takes the highest of all voters) and is held until the phone resets -- never
 * given back below what was there (umi_rpmh.c's arc vote, as the camera's mmcx.lvl). cdsp_cx=N: another corner
 * (256 nominal); cdsp_cx=0: no vote at all (the rail as the system has it).
 */
extern int umi_rpmh_arc_level(const char *res, unsigned corner);
static uint32_t cx_corner = 384;
static bool cx_voted;

static bool
cx_vote(void)
{
	int error;

	if (cx_voted || cx_corner == 0) {
		if (cx_corner == 0) {
			printf("cdsp: %u: no vote for cx.lvl (cdsp_cx=0): the rail stays as the system has it\n", step);
		}
		return true;
	}
	printf("cdsp: %u: about to raise cx.lvl to corner %u through RPMh (held until the phone resets)\n", step, cx_corner);
	snprintf(last_write, sizeof(last_write), "step %u voted cx.lvl %u", step, cx_corner);
	hold();
	error = umi_rpmh_arc_level("cx.lvl", cx_corner);
	printf("cdsp: %u: cx.lvl corner %u: %s (%d)\n", step, cx_corner, error == 0 ? "VOTED" : "NOT VOTED", error);
	cx_voted = error == 0;
	return cx_voted;
}

/* ---- step 1: the shared memory --------------------------------------------------------------------- */

static bool
step_survey(void)
{
	struct smp2p words;
	uint32_t size = 0;

	announce("read our partition with the compute DSP in the shared memory (0x80900000), and its items");
	show_partition();
	if (dsp_words(&words)) {
		show_words("the DSP's item (94) is there: it has run since the phone was started", &words);
		tell("cdsp: before: smp2p 94 PRESENT (slave-kernel %#x): a DSP left running, stopped in order first (step 4)\n",
		    dsp_state(&words));
	} else {
		printf("cdsp: %u: the DSP's SMP2P item (94) is not there: it has not run since the phone was started\n", step);
		tell("cdsp: before: smp2p 94 absent\n");
	}
	printf("cdsp: %u: our SMP2P item (432): %s; GLINK's descriptor (478): %s, our queue (479): %s, the DSP's (480): %s\n", step,
	    smem_item(ITEM_SMP2P_OURS, &size) ? "there" : "not there", smem_item(478, &size) ? "there" : "NOT THERE",
	    smem_item(479, &size) ? "there" : "NOT THERE", smem_item(480, &size) ? "there" : "not there (the DSP makes it)");
	show_crash_reason();
	need(&ipcc);
	printf("cdsp: %u: the doorbells say %#x\n", step, rd(ipcc.base + IPCC_RECEIVED));
	return smem_partition(SMEM_US, SMEM_CDSP, &size, &size) != 0;
}

/* ---- step 2: the firmware -------------------------------------------------------------------------- */

#define HAKIOS_CDSP_MEMORY     0x87800000u     /* alioth: reserved-memory pil_cdsp_region (dt) */
#define HAKIOS_CDSP_SIZE       0x01400000u
#define PAS_CDSP                18              /* dt: qcom,pas-id of qcom,turing@8300000 */

static uint32_t cdsp_memory = HAKIOS_CDSP_MEMORY;
static uint32_t cdsp_memory_size = HAKIOS_CDSP_SIZE;

/*
 * A file of /fw/cdsp on the root file system, read whole into memory of ours -- only where neither RAM disk has it
 * (a root that is not the system image: the iOS volume on the flash, whose /fw init binds). Once the root is mounted.
 */
static const uint8_t *
root_file(const char *name, uint64_t *size)
{
	char path[96];
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint8_t *data;
	int left = 0, error;

	if (rootvnode == NULLVP) {
		return NULL;
	}
	snprintf(path, sizeof(path), "/fw/cdsp/%s", name);
	if (vnode_lookup(path, 0, &vnode, context) != 0) {
		return NULL;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	if (vnode_getattr(vnode, &attributes, context) != 0 || attributes.va_data_size == 0 ||
	    attributes.va_data_size > cdsp_memory_size) {
		vnode_put(vnode);
		return NULL;
	}
	data = kalloc_data(attributes.va_data_size, Z_WAITOK);
	if (data == NULL) {
		vnode_put(vnode);
		return NULL;
	}
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)data, (int)attributes.va_data_size, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(context), &left, vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		printf("cdsp: %u: %s: read error %d, %d bytes left\n", step, path, error, left);
		kfree_data(data, attributes.va_data_size);
		return NULL;
	}
	*size = attributes.va_data_size;
	return data;
}

static bool from_root;                  /* the image is in memory of ours (root_file()), to be given back once written */

/*
 * A file of fw/cdsp/ in one of the RAM disks: the small image (CDSP=1 userland/build.sh) or the system image (which
 * has it whenever ../fw-cdsp is there; stored as it is, --plain fw/cdsp, so it is used where it lies, never copied
 * and never given back), else of /fw/cdsp on the root (root_file(): memory of ours; *ours says so).
 */
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
static const uint8_t *
cdsp_file(const char *name, uint64_t *size, bool *ours)
{
	const uint8_t *data = hakios_image_file("fw/cdsp", name, size, NULL);  /* (hakios.image.c) */

	*ours = false;
	if (data == NULL && (data = root_file(name, size)) != NULL) {
		*ours = true;
	}
	return data;
}

static const uint8_t *
image_file(const char *name, uint64_t *size)
{
	bool ours = false;
	const uint8_t *data = cdsp_file(name, size, &ours);

	if (data != NULL) {
		from_root |= ours;
		return data;
	}
	printf("cdsp: %u: no fw/cdsp/%s in the RAM disks nor on the root: work/wsl/mk-fw-cdsp.sh lays out ../fw-cdsp from the "
	    "phone's /vendor/firmware_mnt/image/cdsp.* and /vendor/dsp/cdsp (kit/pull-firmware.sh does it too); then "
	    "SYSTEM=1 userland/build.sh, or CDSP=1 for the small image\n", step, name);
	return NULL;
}


#define MDT_HASH(flags)         (((flags) >> 24 & 7) == 2)
#define MDT_RELOCATABLE         (1u << 27)
#define MAX_SEGMENTS            48

struct elf_segment {
	uint32_t type, offset, vaddr, paddr, file_size, memory_size, flags, align;
};

static struct {
	const uint8_t *header;
	uint64_t header_size;
	bool header_ours;
	struct {
		uint32_t at;
		uint32_t file_size, memory_size;
		const uint8_t *file;
		bool ours;                      /* read from the root into memory of ours (else where it lies in a RAM disk) */
	} segment[MAX_SEGMENTS];
	unsigned segments;
	uint32_t size, segment_base;
	char version[72];                       /* the image's QC_IMAGE_VERSION_STRING, for the log */
} image;

/* The image's files given back, those read into memory of ours (a RAM disk's are never given back). */
static void
image_forget(void)
{
	if (image.header != NULL && image.header_ours) {
		void *data = (void *)(uintptr_t)image.header;

		kfree_data(data, image.header_size);
	}
	for (unsigned s = 0; s < image.segments; s++) {
		if (image.segment[s].file != NULL && image.segment[s].ours) {
			void *data = (void *)(uintptr_t)image.segment[s].file;

			kfree_data(data, image.segment[s].file_size);
		}
	}
	bzero(&image, sizeof(image));
	from_root = false;
}

/* "QC_IMAGE_VERSION_STRING=..." in a segment's file: the Qualcomm build, said in the log (the shell must match it). */
static void
image_version(const uint8_t *file, uint32_t size)
{
	static const char key[] = "QC_IMAGE_VERSION_STRING=";
	const uint32_t n = sizeof(key) - 1;

	if (image.version[0] != 0 || file == NULL) {
		return;
	}
	for (uint32_t i = 0; i + n < size; i++) {
		if (file[i] == 'Q' && memcmp(file + i, key, n) == 0) {
			uint32_t j = 0;

			for (; j < sizeof(image.version) - 1 && i + n + j < size && file[i + n + j] >= 0x20 && file[i + n + j] < 0x7f; j++) {
				image.version[j] = (char)file[i + n + j];
			}
			image.version[j] = 0;
			return;
		}
	}
}

static bool
step_firmware(void)
{
	struct elf_segment segment;
	const uint8_t *header;
	uint64_t size = 0, files = 0, highest = 0;
	uint32_t count, hashes = 0, lowest = ~0u;
	unsigned loadable = 0, with_files = 0;
	bool relocatable = false;

	announce("find the compute DSP's image in fw/cdsp/ (a RAM disk, or the root), and check it against its own header");
	image_forget();
	image.segments = 0;
	from_root = false;
	header = image_file("cdsp.mdt", &size);
	if (header == NULL) {
		return false;
	}
	image.header = header;
	image.header_size = size;
	image.header_ours = from_root;
	count = size >= 52 + 2 * 32 ? header[44] | header[45] << 8 : 0;
	if (memcmp(header, "\177ELF\1", 5) != 0 || count < 3 || count > MAX_SEGMENTS || 52 + 32 * count > size || size > PAGE_SIZE) {
		printf("cdsp: %u: fw/cdsp/cdsp.mdt is not such a header (%02x %02x %02x %02x, %u segments, %llu bytes)\n", step, header[0],
		    header[1], header[2], header[3], count, size);
		goto fail;
	}
	/* Qualcomm's relocatable MDTs use segment addresses relative to their lowest segment. PAS
	 * memory setup relocates that span into the reserved carveout from the device tree. */
	for (uint32_t i = 0; i < count; i++) {
		uint64_t end;

		memcpy(&segment, header + 52 + 32 * i, sizeof(segment));
		if (MDT_HASH(segment.flags)) {
			hashes = segment.file_size;
		}
		if (segment.type != 1 || MDT_HASH(segment.flags) || segment.memory_size == 0) {
			continue;
		}
		if (segment.file_size > segment.memory_size) {
			printf("cdsp: %u: segment %u has %u file bytes but only %u memory bytes\n", step, i, segment.file_size,
			    segment.memory_size);
			goto fail;
		}
		relocatable |= (segment.flags & MDT_RELOCATABLE) != 0;
		end = (uint64_t)segment.paddr + segment.memory_size;
		if (end > UINT32_MAX) {
			printf("cdsp: %u: segment %u wraps the firmware address space\n", step, i);
			goto fail;
		}
		if (segment.paddr < lowest) {
			lowest = segment.paddr;
		}
		if (end > highest) {
			highest = end;
		}
		loadable++;
	}
	image.segment_base = relocatable ? lowest : cdsp_memory;
	if (loadable == 0 || lowest < image.segment_base || highest < image.segment_base ||
	    highest - image.segment_base > cdsp_memory_size ||
	    ((highest - image.segment_base + 0xfff) & ~0xfffull) > cdsp_memory_size) {
		printf("cdsp: %u: the image span %#x..%#llx (%s) does not fit the DSP's %#x-byte carveout at %#x\n", step, lowest,
		    highest, relocatable ? "relocatable" : "fixed", cdsp_memory_size, cdsp_memory);
		goto fail;
	}
	image.size = (uint32_t)((highest - image.segment_base + 0xfff) & ~0xfffull);
	for (uint32_t i = 0; i < count; i++) {
		char name[16];

		memcpy(&segment, header + 52 + 32 * i, sizeof(segment));
		if (segment.type != 1 || MDT_HASH(segment.flags) || segment.memory_size == 0) {
			continue;
		}
		unsigned s = image.segments++;
		image.segment[s].at = segment.paddr - image.segment_base;
		image.segment[s].file_size = segment.file_size;
		image.segment[s].memory_size = segment.memory_size;
		image.segment[s].file = NULL;
		image.segment[s].ours = false;
		if (segment.file_size != 0) {
			uint64_t file_size = 0;
			bool ours = false;

			snprintf(name, sizeof(name), "cdsp.b%02u", i);
			image.segment[s].file = cdsp_file(name, &file_size, &ours);
			image.segment[s].ours = ours;
			from_root |= ours;
			if (image.segment[s].file == NULL) {
				printf("cdsp: %u: no fw/cdsp/%s (the header lists it with %u bytes)\n", step, name, segment.file_size);
				goto fail;
			}
			if (file_size != segment.file_size) {
				printf("cdsp: %u: fw/cdsp/%s has %llu bytes, the header says %u\n", step, name, file_size, segment.file_size);
				goto fail;
			}
			files += file_size;
			with_files++;
			image_version(image.segment[s].file, (uint32_t)file_size);
		}
	}
	if (image.segments != loadable || 52 + 32 * count + (uint64_t)hashes != size) {
		printf("cdsp: %u: not what TrustZone takes: %u segments to load, the lowest at %#x; the header file has %llu bytes, "
		    "the header %u and the hashes %u\n", step, image.segments, lowest, size, 52 + 32 * count, hashes);
		goto fail;
	}
	printf("cdsp: %u: the image is whole (%s, %s MDT): a header of %llu bytes (%u of hashes), %u segments, %llu bytes of files, "
	    "span %#x from %#x relocated into the DSP's %#x-byte carveout at %#x\n", step,
	    from_root ? "some from /fw/cdsp on the root" : "from a RAM disk", relocatable ? "relocatable" : "fixed", size, hashes,
	    image.segments, files, image.size, image.segment_base, cdsp_memory_size, cdsp_memory);
	tell("cdsp: cdsp.mdt %u segments (%u loaded, %u from files), %#x+%#x, %s\n", count, image.segments, with_files, cdsp_memory,
	    cdsp_memory_size, image.version[0] ? image.version : "NO VERSION STRING FOUND");
	return true;
fail:
	image_forget();
	image.segments = 0;
	return false;
}

/* ---- step 3: the mailbox --------------------------------------------------------------------------- */

static bool
step_mailbox(void)
{
	bool open;

	announce("open the mailbox to the always-on processor, unless it is open: words of its message memory, and its doorbell");
	lck_mtx_lock(&hakios_aop_mailbox_lock);
	open = mailbox_open();
	lck_mtx_unlock(&hakios_aop_mailbox_lock);
	return open;
}

/* ---- TrustZone, and stopping the DSP --------------------------------------------------------------- */

#define SCM_64                  (1ull << 30)
#define SCM_SIP                 (2ull << 24)
#define SCM_CALL(service, command) ((uint64_t)(service) << 8 | (command))
#define SCM_PAS_INIT_IMAGE      SCM_CALL(2, 1)
#define SCM_PAS_MEM_SETUP       SCM_CALL(2, 2)
#define SCM_PAS_AUTH_AND_RESET  SCM_CALL(2, 5)
#define SCM_PAS_SHUTDOWN        SCM_CALL(2, 6)
#define SCM_ONE_VALUE           1
#define SCM_THREE_VALUES        3
#define SCM_VALUE_AND_BUFFER    (2 | 2 << 6)
#define SCM_INTERRUPTED         1

static LCK_MTX_DECLARE(dsp_lock, &cdsp_lock_group);     /* the DSP being started or stopped */
static bool dsp_started;
static bool stopped_by_its_word;
static uint32_t our_item;
static bool smp2p_agreed, smp2p_restart_acks, smp2p_restart_acked;
static struct {
	int32_t init_image, mem_setup, auth;    /* TrustZone's answers, for check 1's summary */
	uint64_t loaded;
} tz = { -1, -1, -1, 0 };

/*
 * One call to TrustZone. Resumed with the session it gives back for as long as it says it was preempted (given up
 * halfway, a call left TrustZone with it open and the next one never came back -- see work/wsl/fix-scm-retry.py);
 * and, as the upstream HakiOS kernel's scm.h does it (hxk/common c094016b, vcvkk; Linux's qcom_scm the same), made
 * again when TrustZone says it is busy with another caller's call: SCM_BUSY_TRIES times, SCM_BUSY_WAIT_MS apart.
 */
#define SCM_BUSY                (-12)
#define SCM_BUSY_TRIES          20
#define SCM_BUSY_WAIT_MS        30
#define SCM_PAS_IS_SUPPORTED    SCM_CALL(2, 7)

static int32_t scm_once(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t *answer);

static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	int32_t status = SCM_BUSY;

	function |= SCM_64 | SCM_SIP;
	printf("cdsp: %u: about to ask TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx\n", step, what, function, first,
	    second, third);
	snprintf(last_write, sizeof(last_write), "step %u asked TrustZone %#llx(%#llx, %#llx)", step, function, first, second);
	for (int tries = 0; tries < SCM_BUSY_TRIES && status == SCM_BUSY; tries++) {
		if (tries != 0) {
			printf("cdsp: %u: TrustZone is busy (%d): asked again in %u ms\n", step, status, SCM_BUSY_WAIT_MS);
			sleep_ms(SCM_BUSY_WAIT_MS);
		}
		status = scm_once(function, arguments, first, second, third, answer);
	}
	return status;
}

static int32_t
scm_once(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	uint64_t session = 0;

	for (int i = 0; i < 1000000; i++) {
		register uint64_t x0 __asm__("x0") = i == 0 ? function : SCM_INTERRUPTED;
		register uint64_t x1 __asm__("x1") = arguments;
		register uint64_t x2 __asm__("x2") = first;
		register uint64_t x3 __asm__("x3") = second;
		register uint64_t x4 __asm__("x4") = third;
		register uint64_t x5 __asm__("x5") = 0;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6),
		    "+r" (x7) : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		session = x6;
		if (x0 != SCM_INTERRUPTED) {
			printf("cdsp: %u: TrustZone returns %d, answer %#llx\n", step, (int32_t)x0, x1);
			*answer = x1;
			return (int32_t)x0;
		}
	}
	printf("cdsp: %u: TrustZone keeps saying the call was interrupted\n", step);
	return -1;
}

static uint32_t
our_item_find(void)
{
	uint32_t size = 0, at = smem_item(ITEM_SMP2P_OURS, &size);

	return at != 0 && size >= sizeof(struct smp2p) ? at : 0;
}

/* What Linux does when the DSP rings for SMP2P: agree on the features once, and answer a restart. */
static void
dsp_listen(const struct smp2p *theirs)
{
	struct smp2p ours;

	if (our_item == 0 || !smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC) {
		return;
	}
	if (!smp2p_agreed) {
		uint32_t features = (ours.version >> 8) & (theirs->version >> 8);

		if ((theirs->version & 0xff) != (ours.version & 0xff)) {
			return;
		}
		if (features != ours.version >> 8) {
			smem_poke(our_item + SMP2P_AT_VERSION, features << 8 | (ours.version & 0xff));
		}
		smp2p_restart_acks = features & SMP2P_RESTART_ACKS;
		smp2p_agreed = true;
		tell("cdsp: smp2p features ok (version %u, features %#x)\n", ours.version & 0xff, features);
	}
	if (smp2p_restart_acks && ((theirs->flags & SMP2P_RESTART_DONE) != 0) != smp2p_restart_acked) {
		smp2p_restart_acked = !smp2p_restart_acked;
		printf("cdsp: %u: the DSP's flags say it has restarted (%#x): answered in our flags (bit 1 = %u), and its SMP2P doorbell\n",
		    step, theirs->flags, smp2p_restart_acked);
		smem_poke(our_item + SMP2P_AT_FLAGS, (ours.flags & ~SMP2P_RESTART_ACK) | (smp2p_restart_acked ? SMP2P_RESTART_ACK : 0));
		settle();
		wr(ipcc.base + IPCC_SEND, IPCC_CDSP << 16 | IPCC_SMP2P);
	}
}

/* Linux's qcom_q6v5_request_stop(): our bit "stop", the DSP's "stop ack" waited for, our bit taken back. */
static bool
dsp_ask_to_stop(uint32_t bound_ms)
{
	struct smp2p ours, theirs;
	uint32_t at = our_item_find(), state, value_at;
	uint64_t asked, now;
	int entry = -1;

	if (at == 0 || !smem_peek(at, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || (ours.version & 0xff) != SMP2P_VERSION ||
	    (entry = smp2p_entry(&ours, OUR_ENTRY_STOP)) < 0) {
		printf("cdsp: %u: the DSP is not asked to stop first: there is no SMP2P item of ours to ask it with\n", step);
		return false;
	}
	if (!dsp_words(&theirs) || smp2p_entry(&theirs, "slave-kernel") < 0) {
		printf("cdsp: %u: the DSP is not asked to stop first: its item has no entry to answer in\n", step);
		return false;
	}
	state = dsp_state(&theirs);
	if (state & DSP_STOP_ACK) {
		printf("cdsp: %u: the DSP is not asked to stop: its entry says %#x, that it has stopped when asked before\n", step, state);
		return true;
	}
	if (!(state & DSP_READY) || (state & DSP_FATAL)) {
		printf("cdsp: %u: the DSP is not asked to stop first: its entry says %#x, not \"up\"\n", step, state);
		return false;
	}
	need(&ipcc);
	value_at = at + SMP2P_AT_VALUE((uint32_t)entry);
	printf("cdsp: %u: about to ask the DSP to stop: bit 0 of our entry \"%s\" at %#lx, and its SMP2P doorbell\n", step,
	    OUR_ENTRY_STOP, SMEM_PHYS + value_at);
	snprintf(last_write, sizeof(last_write), "step %u asked the compute DSP to stop", step);
	smem_poke(value_at, ours.entry[entry].value | DSP_STOP);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_CDSP << 16 | IPCC_SMP2P);
	asked = now = now_us();
	while (now - asked < bound_ms * 1000ull) {
		if (dsp_words(&theirs) && (dsp_state(&theirs) & (DSP_STOP_ACK | DSP_FATAL))) {
			break;
		}
		sleep_us(200);
		now = now_us();
	}
	state = dsp_words(&theirs) ? dsp_state(&theirs) : 0;
	printf("cdsp: %u: %s after %llu.%03llu ms; its entry says %#x\n", step, state & DSP_STOP_ACK ?
	    "THE COMPUTE DSP ACKNOWLEDGES THE STOP" : "THE COMPUTE DSP DOES NOT ACKNOWLEDGE THE STOP", (now - asked) / 1000,
	    (now - asked) % 1000, state);
	smem_poke(value_at, ours.entry[entry].value & ~DSP_STOP);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_CDSP << 16 | IPCC_SMP2P);
	return (state & DSP_STOP_ACK) != 0;
}

static void link_stop(void);
static void rpc_space_release(void);
static void rpc_space_block(void);
static void rpc_heap_free(void);
static bool ipcc_listening;             /* cdsp_ipcc=1: the DSP's two signals enabled in IPCC (else never: polled) */

/*
 * Asked to stop, then shut down by TrustZone, then the always-on processor told that the image is gone. Only after
 * TrustZone has shut it down are the SMMU's context put back and the memory the DSP could reach given back; when it
 * does not, the DSP's stream is blocked in the SMMU (its requests fault instead of reaching memory that is about to
 * be somebody else's) and the memory is kept for good.
 */
static bool
dsp_shutdown(const char *why)
{
	uint64_t answer = ~0ull;
	int32_t result;

	printf("cdsp: %u: %s: the compute DSP is asked to stop, then TrustZone to shut it down\n", step, why);
	if (!leaving) {
		link_stop();
	}
	stopped_by_its_word = dsp_ask_to_stop(leaving ? 2000 : 5000);
	result = scm("to shut the compute DSP down", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_CDSP, 0, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("cdsp: %u: TRUSTZONE DOES NOT SHUT THE COMPUTE DSP DOWN: the call returns %d, its answer is %#llx; its stream is "
		    "blocked in the SMMU and the memory it could reach is kept\n", step, result, answer);
		rpc_space_block();
		return false;
	}
	printf("cdsp: %u: THE COMPUTE DSP IS SHUT DOWN\n", step);
	if (!leaving) {
		rpc_space_release();    /* (no more of its requests: the SMMU as it was, the memory it had ours again) */
		if (shutdown_frees) {
			rpc_heap_free();
		}
	}
	need(&ipcc);
	if (ipcc_listening) {
		wr(ipcc.base + IPCC_DISABLE, IPCC_CDSP << 16 | IPCC_SMP2P);
		wr(ipcc.base + IPCC_DISABLE, IPCC_CDSP << 16 | IPCC_GLINK);
		ipcc_listening = false;
	}
	doorbells();
	dsp_started = false;
	mailbox_send("{class: image, res: load_state, name: cdsp, val: off}");
	/* (cx.lvl is not given back: raise-only, held until the phone resets -- cx_vote()) */
	return true;
}

/* ---- step 4: TrustZone takes the header ------------------------------------------------------------ */

static bool
step_header(void)
{
	struct smp2p words;
	vm_offset_t page = 0;
	uint64_t answer = ~0ull;
	int32_t result;

	if (image.segments == 0) {
		return false;
	}
	/*
	 * (asked first, and only read: whether TrustZone knows image 18 -- the upstream scm.h's PAS_IS_SUPPORTED. Told, never
	 * a reason to stop: this phone's TrustZone answers 0 for EVERY image, the ones it starts too -- hakios.adreno.c's
	 * step 11 on every boot: audio, modem, video, GPU all 0 -- and 0 for 18 on the first boot, 2026-12-10. INIT_IMAGE
	 * below is the real question: it refuses an image TrustZone does not take, as for the audio and sensor DSPs.)
	 */
	announce("ask TrustZone whether it supports image 18 (read only; told, not a gate: this TrustZone says 0 for every image)");
	result = scm("whether it supports image 18", SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE, PAS_CDSP, 0, 0, &answer);
	tell("cdsp: PAS_IS_SUPPORTED(18): %d, answer %#llx%s\n", result, answer, result == 0 && answer == 1 ? "" :
	    " (this TrustZone says 0 for every image, those it starts too: INIT_IMAGE decides)");
	if (dsp_words(&words)) {
		show_words("the DSP has left words in the shared memory", &words);
		announce("ask TrustZone to shut down a compute DSP that a kernel before this one may have left running");
		if (!dsp_shutdown("it may be running")) {
			return false;
		}
		if (!stopped_by_its_word && !option("cdsp_again")) {
			printf("cdsp: %u: THE COMPUTE DSP IS NOT STARTED AGAIN: it was shut down without having acknowledged a stop, and "
			    "with the Wi-Fi's DSP a start after that reset the phone (cdsp_again=1 to try all the same)\n", step);
			return false;
		}
	} else {
		printf("cdsp: %u: the DSP has left nothing in the shared memory: it has not run since the phone was started\n", step);
	}

	announce("hand the image's header to TrustZone to check its signature (image 18), in a page of ours");
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("cdsp: %u: no memory\n", step);
		return false;
	}
	memcpy((void *)page, image.header, image.header_size);
	for (vm_offset_t line = page; line < page + PAGE_SIZE; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	settle();
	result = scm("to take the compute DSP's header", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_CDSP, kvtophys(page), 0, &answer);
	tz.init_image = result != 0 ? result : (int32_t)answer;
	if (result != 0 || answer != 0) {
		printf("cdsp: %u: TRUSTZONE DOES NOT TAKE THE HEADER: the call returns %d, its answer is %#llx\n", step, result, answer);
		tell("cdsp: INIT_IMAGE %d (answer %#llx): refused -- a signature or rollback refusal; fwpack's image is the fallback\n",
		    result, answer);
		return false;
	}
	printf("cdsp: %u: TRUSTZONE ACCEPTS THE COMPUTE DSP'S SIGNATURE FROM THIS KERNEL\n", step);

	announce("tell TrustZone where the image will be");
	result = scm("where the image will be", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_CDSP, cdsp_memory, image.size, &answer);
	tz.mem_setup = result != 0 ? result : (int32_t)answer;
	if (result != 0 || answer != 0) {
		printf("cdsp: %u: TRUSTZONE DOES NOT TAKE THE PLACE: the call returns %d, its answer is %#llx\n", step, result, answer);
		tell("cdsp: INIT_IMAGE 0, MEM_SETUP %d (answer %#llx): refused\n", result, answer);
		return false;
	}
	printf("cdsp: %u: TrustZone takes the place: %#x bytes at %#x\n", step, image.size, cdsp_memory);
	return true;
}

/* ---- step 5: the image, in the DSP's memory --------------------------------------------------------- */

static bool image_written;

static uint64_t
segment_word(unsigned s, uint32_t at)
{
	uint64_t word = 0;

	for (unsigned b = 0; b < 8 && at + b < image.segment[s].file_size; b++) {
		word |= (uint64_t)image.segment[s].file[at + b] << (8 * b);
	}
	return word;
}

static uint8_t
segment_byte(unsigned s, uint32_t at)
{
	return at < image.segment[s].file_size ? image.segment[s].file[at] : 0;
}

static bool
step_image(void)
{
	volatile uint8_t *dsp_memory;
	uint64_t written = 0, cleared = 0, wrong = 0;

	if (image.segments == 0) {
		return false;
	}
	announce("put the image's segments into the compute DSP's reserved memory, with zeroes where a segment is longer than its "
	    "file, and read them back");
	dsp_memory = (volatile uint8_t *)ml_io_map_unmappable(cdsp_memory, cdsp_memory_size, VM_WIMG_WCOMB);
	snprintf(last_write, sizeof(last_write), "step %u wrote the image at %#x", step, cdsp_memory);
	for (unsigned s = 0; s < image.segments; s++) {
		uint32_t at = image.segment[s].at, i = 0, size = image.segment[s].memory_size;

		/* Keep exact segment boundaries. Most MDTs are word-aligned, but the UMI image ends
		 * one read-only segment on a four-byte boundary, before its separate BSS segment. */
		while (i < size && ((at + i) & 7)) {
			dsp_memory[at + i] = segment_byte(s, i);
			i++;
		}
		for (; i + 8 <= size; i += 8) {
			volatile uint64_t *to = (volatile uint64_t *)(dsp_memory + at + i);

			*to = segment_word(s, i);
		}
		for (; i < size; i++) {
			dsp_memory[at + i] = segment_byte(s, i);
		}
		written += image.segment[s].file_size;
		cleared += image.segment[s].memory_size - image.segment[s].file_size;
	}
	settle();
	for (unsigned s = 0; s < image.segments; s++) {
		uint32_t at = image.segment[s].at, i = 0, size = image.segment[s].memory_size;

		while (i < size && ((at + i) & 7)) {
			wrong += dsp_memory[at + i] != segment_byte(s, i);
			i++;
		}
		for (; i + 8 <= size; i += 8) {
			volatile uint64_t *from = (volatile uint64_t *)(dsp_memory + at + i);

			wrong += *from != segment_word(s, i);
		}
		for (; i < size; i++) {
			wrong += dsp_memory[at + i] != segment_byte(s, i);
		}
	}
	printf("cdsp: %u: %u segments, %llu bytes written and %llu cleared; read back, %llu bytes differ\n", step,
	    image.segments, written, cleared, wrong);
	settle();
	/* (unmapped before TrustZone takes the region over: no access of ours to it after AUTH_AND_RESET -- XPU) */
	ml_io_unmap((vm_offset_t)dsp_memory, cdsp_memory_size);
	tz.loaded = written + cleared;
	image_written = wrong == 0;
	image_forget();                         /* (it is in the DSP's memory now: what was read of the root, given back) */
	return image_written;
}

/* ---- step 6: our SMP2P item ------------------------------------------------------------------------ */

static struct block smem_lock = { "shared memory's lock", 0x01f43000, 0x1000, 0 };
#define LOCK_OWNER              0x000
#define LOCK_US                 1u

/* An item made in the partition, as Linux's qcom_smem_alloc_private() makes one. */
static bool
smem_private_item_make(uint32_t partition, uint32_t item, uint32_t bytes)
{
	struct smem_partition header;
	struct smem_entry entry;
	const uint32_t item_size = (bytes + 7) & ~7u, need_bytes = sizeof(entry) + item_size;
	uint32_t owner = ~0u, at;
	bool made = false;

	lck_mtx_lock(&hakios_smem_alloc_lock);         /* (the Wi-Fi's start allocates under the same hardware lock) */
	need(&smem_lock);
	printf("cdsp: %u: about to take the lock (%#x), write an entry for item %u with %u bytes behind it at the partition's mark, "
	    "move the mark by %u, and release the lock\n", step, smem_lock.phys + LOCK_OWNER, item, item_size, need_bytes);
	snprintf(last_write, sizeof(last_write), "step %u took the shared memory's lock for item %u", step, item);
	for (uint32_t ms = 0; ms <= 1000; ms++) {
		wr(smem_lock.base + LOCK_OWNER, LOCK_US);
		owner = rd(smem_lock.base + LOCK_OWNER);
		if (owner == LOCK_US) {
			break;
		}
		sleep_ms(1);
	}
	if (owner != LOCK_US) {
		printf("cdsp: %u: THE LOCK IS HELD BY PROCESSOR %u AND STAYS SO FOR A SECOND: nothing is written\n", step, owner);
		lck_mtx_unlock(&hakios_smem_alloc_lock);
		return false;
	}
	if (!smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.free_cached ||
	    header.free_cached > header.size) {
		printf("cdsp: %u: the partition's marks make no sense: nothing is written\n", step);
		goto out;
	}
	for (at = sizeof(header); at < header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > header.size) {
			break;
		}
		if (entry.item == item) {
			printf("cdsp: %u: item %u appeared while the allocation lock was held: nothing is written\n", step, item);
			goto out;
		}
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (at != header.free_uncached) {
		printf("cdsp: %u: the partition's entries do not end at its mark (+%#x, the mark is +%#x), or the item has appeared: "
		    "nothing is written\n", step, at, header.free_uncached);
		goto out;
	}
	if (at + need_bytes > header.free_cached) {
		printf("cdsp: %u: no room: %u bytes wanted, %u free: nothing is written\n", step, need_bytes, header.free_cached - at);
		goto out;
	}
	smem_poke(partition + at, SMEM_CANARY | item << 16);
	smem_poke(partition + at + 4, item_size);
	smem_poke(partition + at + 8, item_size - bytes);
	smem_poke(partition + at + 12, 0);
	settle();
	smem_poke(partition + __offsetof(struct smem_partition, free_uncached), at + need_bytes);
	settle();
	made = true;
out:
	wr(smem_lock.base + LOCK_OWNER, 0);
	printf("cdsp: %u: the lock is released (it reads %u)\n", step, rd(smem_lock.base + LOCK_OWNER));
	lck_mtx_unlock(&hakios_smem_alloc_lock);
	return made;
}

/* Our SMP2P item and GLINK's 16 KiB host-to-DSP queue are private items in this partition. */
static bool
our_item_make(uint32_t partition)
{
	return smem_private_item_make(partition, ITEM_SMP2P_OURS, sizeof(struct smp2p));
}

/* Repair a malformed old entry only when its allocation is exactly the requested size. */
static bool
smem_private_item_repair_padding(uint32_t partition, uint32_t item, uint32_t bytes)
{
	struct smem_partition header;
	struct smem_entry entry;
	const uint32_t item_size = (bytes + 7) & ~7u, expected_padding = item_size - bytes;
	uint32_t owner = ~0u, at;
	bool repaired = false;

	lck_mtx_lock(&hakios_smem_alloc_lock);
	need(&smem_lock);
	for (uint32_t ms = 0; ms <= 1000; ms++) {
		wr(smem_lock.base + LOCK_OWNER, LOCK_US);
		owner = rd(smem_lock.base + LOCK_OWNER);
		if (owner == LOCK_US) {
			break;
		}
		sleep_ms(1);
	}
	if (owner != LOCK_US) {
		printf("cdsp: %u: cannot inspect item %u: shared-memory lock stays with processor %u\n", step, item, owner);
		goto out;
	}
	if (!smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.free_cached ||
	    header.free_cached > header.size) {
		printf("cdsp: %u: cannot inspect item %u: the partition's marks make no sense\n", step, item);
		goto out;
	}
	for (at = sizeof(header); at < header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > header.size) {
			break;
		}
		if (entry.item == item) {
			if (entry.size != item_size || entry.padding_header != 0 || entry.padding_data > entry.size) {
				printf("cdsp: %u: item %u cannot be repaired safely: allocation %u bytes, padding %u/%u\n", step, item,
				    entry.size, entry.padding_header, entry.padding_data);
				goto out;
			}
			if (entry.padding_data != expected_padding) {
				printf("cdsp: %u: correcting item %u padding from %u to %u bytes; its allocation remains %u bytes\n", step,
				    item, entry.padding_data, expected_padding, entry.size);
				smem_poke(partition + at + 8, expected_padding | (uint32_t)entry.padding_header << 16);
				settle();
			}
			repaired = true;
			break;
		}
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (!repaired) {
		printf("cdsp: %u: item %u was not found in this private partition to repair\n", step, item);
	}
out:
	if (owner == LOCK_US) {
		wr(smem_lock.base + LOCK_OWNER, 0);
	}
	lck_mtx_unlock(&hakios_smem_alloc_lock);
	return repaired;
}

static void glink_reset(void);

static bool
step_our_item(void)
{
	struct smem_partition header;
	struct smp2p ours;
	uint32_t cacheline = 0, size = 0, partition, name[4] = { 0 };

	announce("look for an SMP2P item of ours (432) in our partition with the compute DSP, make it if there is none, and fill it in");
	partition = smem_partition(SMEM_US, SMEM_CDSP, &cacheline, &size);
	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		printf("cdsp: %u: there is no such partition\n", step);
		return false;
	}
	our_item = our_item_find();
	if (our_item != 0) {
		printf("cdsp: %u: item %u is there, at %#lx: a kernel before this one made it, and it is used again\n", step,
		    ITEM_SMP2P_OURS, SMEM_PHYS + our_item);
	} else {
		if (!our_item_make(partition)) {
			return false;
		}
		our_item = our_item_find();
		if (our_item == 0) {
			printf("cdsp: %u: THE ITEM IS NOT FOUND where it was just made\n", step);
			return false;
		}
		printf("cdsp: %u: item %u made, at %#lx\n", step, ITEM_SMP2P_OURS, SMEM_PHYS + our_item);
	}
	/*
	 * zeroes; from processor 0 to 5, room for 16 entries, "master-kernel" at zero (the only entry of ours the dt's
	 * qcom,smp2p-cdsp has that a DSP's start needs: its force-stop), feature bit 0; last the version
	 */
	snprintf(last_write, sizeof(last_write), "step %u filled in our SMP2P item", step);
	for (uint32_t at = 0; at < sizeof(ours); at += 4) {
		smem_poke(our_item + at, 0);
	}
	settle();
	smem_poke(our_item, SMP2P_MAGIC);
	smem_poke(our_item + SMP2P_AT_PROCESSORS, SMEM_US | SMEM_CDSP << 16);
	strlcpy((char *)name, OUR_ENTRY_STOP, sizeof(name));
	for (uint32_t word = 0; word < 4; word++) {
		smem_poke(our_item + SMP2P_AT_NAME(0) + 4 * word, name[word]);
	}
	smem_poke(our_item + SMP2P_AT_COUNTS, 16 | 1u << 16);
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8);
	settle();
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION);
	settle();
	smp2p_agreed = smp2p_restart_acks = smp2p_restart_acked = false;
	need(&ipcc);
	wr(ipcc.base + IPCC_SEND, IPCC_CDSP << 16 | IPCC_SMP2P);
	if (!smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || smp2p_entry(&ours, OUR_ENTRY_STOP) < 0) {
		printf("cdsp: %u: OUR ITEM DOES NOT READ BACK AS WRITTEN\n", step);
		return false;
	}
	show_words("our item reads back", &ours);
	{
		/*
		 * GLINK's descriptor (478): the boot chain makes it for the edges it knows; where it has not, it is made as
		 * Linux's qcom_glink_smem_register() makes it (32 bytes, the four marks at zero), as the host queue below is.
		 */
		uint32_t descriptor_size = 0, descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &descriptor_size);

		if (descriptor == 0) {
			if (!smem_private_item_make(partition, ITEM_GLINK_DESCRIPTOR, 32) ||
			    (descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &descriptor_size)) == 0 || descriptor_size != 32) {
				printf("cdsp: %u: GLINK's descriptor (item %u) is not there and could not be made\n", step, ITEM_GLINK_DESCRIPTOR);
				tell("cdsp: no glink descriptor (item 478): stopped before the start\n");
				return false;
			}
			for (uint32_t at = 0; at < 32; at += 4) {
				smem_poke(descriptor + at, 0);
			}
			settle();
			printf("cdsp: %u: made GLINK's descriptor (item %u), at %#lx, 32 bytes\n", step, ITEM_GLINK_DESCRIPTOR,
			    SMEM_PHYS + descriptor);
		} else if (descriptor_size != 32) {
			printf("cdsp: %u: GLINK's descriptor (item %u) has %u bytes, not 32\n", step, ITEM_GLINK_DESCRIPTOR, descriptor_size);
			tell("cdsp: no glink descriptor of the right size (item 478, %u bytes): stopped before the start\n", descriptor_size);
			return false;
		}
	}
	{
		uint32_t queue_size = 0, queue = smem_item(ITEM_GLINK_OUR_QUEUE, &queue_size);

		if (queue != 0) {
			if (queue_size != 0x4000) {
				printf("cdsp: %u: GLINK's host queue (item %u) reads as %u bytes; checking its private allocation\n", step,
				    ITEM_GLINK_OUR_QUEUE, queue_size);
				if (!smem_private_item_repair_padding(partition, ITEM_GLINK_OUR_QUEUE, 0x4000)) {
					return false;
				}
				queue = smem_item(ITEM_GLINK_OUR_QUEUE, &queue_size);
				if (queue == 0 || queue_size != 0x4000) {
					printf("cdsp: %u: GLINK's host queue (item %u) remains the wrong size (%u; expected 16384)\n", step,
					    ITEM_GLINK_OUR_QUEUE, queue_size);
					return false;
				}
			}
			printf("cdsp: %u: GLINK's host queue (item %u) is already there, at %#lx, %u bytes\n", step,
			    ITEM_GLINK_OUR_QUEUE, SMEM_PHYS + queue, queue_size);
		} else {
			if (!smem_private_item_make(partition, ITEM_GLINK_OUR_QUEUE, 0x4000)) {
				return false;
			}
			queue = smem_item(ITEM_GLINK_OUR_QUEUE, &queue_size);
			if (queue == 0 || queue_size != 0x4000) {
				printf("cdsp: %u: GLINK's host queue (item %u) did not read back at 16384 bytes\n", step,
				    ITEM_GLINK_OUR_QUEUE);
				return false;
			}
			printf("cdsp: %u: made GLINK's host queue (item %u), at %#lx, %u bytes\n", step,
			    ITEM_GLINK_OUR_QUEUE, SMEM_PHYS + queue, queue_size);
		}
	}
	glink_reset();
	return true;
}

/* ---- step 7: the DSP, started ---------------------------------------------------------------------- */

/*
 * Android's kernel brings the cDSP up the same way (qcom,pil-tz-generic: INIT_IMAGE, MEM_SETUP, the segments,
 * AUTH_AND_RESET; "error ready", then "proxy-unvote" = handover). The doorbells: with cdsp_ipcc=1 the DSP's two
 * signals are enabled in IPCC and its rings counted and cleared; by default they are not -- IPCC's interrupt is shared
 * with the audio and sensor DSPs' links (glink_irq=1), which give it up for good on a ring of a client neither listens
 * to -- and everything is read from the shared memory instead, which says the same (its SMP2P item, GLINK's marks).
 */
static bool
step_start(void)
{
	struct smp2p words, last;
	uint64_t answer = ~0ull, started, now, ready_at = 0, handed_at = 0, limit;
	uint32_t state = 0, rang, changes = 0, wait_seconds = 5;
	int32_t result;
	bool have, spoke = false, handed_over = false;

	if (!image_written) {
		printf("cdsp: %u: the image is not in place\n", step);
		return false;
	}
	PE_parse_boot_argn("cdsp_wait", &wait_seconds, sizeof(wait_seconds));
	bzero(&last, sizeof(last));
	have = dsp_words(&last);
	announce("raise cx.lvl, tell the always-on processor that the image is loaded, and ask TrustZone to authenticate the "
	    "image and let the compute DSP out of reset");
	need(&ipcc);
	for (unsigned i = 0; i < 8 && (rang = rd(ipcc.base + IPCC_RECEIVED)) != IPCC_NOBODY && rang >> 16 == IPCC_CDSP; i++) {
		put(&ipcc, "heard", IPCC_CLEAR, rang);
	}
	if (option("cdsp_ipcc")) {
		put(&ipcc, "listened for", IPCC_ENABLE, IPCC_CDSP << 16 | IPCC_SMP2P);
		put(&ipcc, "listened for", IPCC_ENABLE, IPCC_CDSP << 16 | IPCC_GLINK);
		ipcc_listening = true;
	} else {
		printf("cdsp: %u: the DSP's IPCC signals are not enabled (cdsp_ipcc=0): its state is read from the shared memory\n", step);
	}
	bzero(&doorbell, sizeof(doorbell));
	lck_mtx_lock(&dsp_lock);
	if (stopping) {
		printf("cdsp: %u: the run is ending: the DSP is not started\n", step);
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	if (!cx_vote()) {
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	if (!mailbox_send("{class: image, res: load_state, name: cdsp, val: on}")) {
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	hold();
	result = scm("to authenticate the compute DSP's image and start it", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_CDSP, 0, 0,
	    &answer);
	doorbell.since = started = now_us();
	image_written = false;
	tz.auth = result != 0 ? result : (int32_t)answer;
	tell("cdsp: INIT_IMAGE %d, MEM_SETUP %d, loaded %#llx bytes, AUTH_AND_RESET %d\n", tz.init_image, tz.mem_setup, tz.loaded,
	    tz.auth);
	if (result != 0 || answer != 0) {
		printf("cdsp: %u: TRUSTZONE DOES NOT START THE COMPUTE DSP: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		mailbox_send("{class: image, res: load_state, name: cdsp, val: off}");
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	dsp_started = true;
	lck_mtx_unlock(&dsp_lock);
	printf("cdsp: %u: TRUSTZONE HAS AUTHENTICATED THE IMAGE AND LET THE COMPUTE DSP OUT OF RESET; watching for %u s\n", step,
	    wait_seconds);
	limit = started + wait_seconds * 1000000ull;
	for (;;) {
		now = now_us();
		if (now >= limit || !dsp_started) {
			break;
		}
		doorbells();
		spoke = spoke || doorbell.glink + doorbell.smp2p != 0;
		if (dsp_words(&words) && (!have || memcmp(&words, &last, sizeof(words)) != 0)) {
			char when[64];

			snprintf(when, sizeof(when), "+%llu.%03llu ms: the DSP's item %s", (now - started) / 1000, (now - started) % 1000,
			    have ? "changes" : "APPEARS");
			if (changes++ < 40) {
				show_words(when, &words);
			}
			last = words;
			have = spoke = true;
			dsp_listen(&words);
			state = dsp_state(&words);
			if ((state & DSP_READY) && ready_at == 0) {
				ready_at = now;
				limit = now + 3000000ull;
				printf("cdsp: %u: THE COMPUTE DSP SAYS IT IS UP: \"slave-kernel\" says %#x, %llu.%03llu ms after TrustZone started "
				    "it\n", step, state, (now - started) / 1000, (now - started) % 1000);
			}
			if ((state & DSP_HANDOVER) && !handed_over) {
				handed_over = true;
				handed_at = now;
				printf("cdsp: %u: the DSP says it has asked for its own power (bit 2), %llu.%03llu ms after the start (our "
				    "cx.lvl vote stays: raise-only)\n", step, (now - started) / 1000, (now - started) % 1000);
			}
			if (state & DSP_FATAL) {
				printf("cdsp: %u: THE COMPUTE DSP SAYS IT HAS GIVEN UP\n", step);
				show_crash_reason();
				break;
			}
		}
		sleep_us(200);
	}
	printf("cdsp: %u: the watch is over after %llu ms; its doorbells heard: GLINK %u, SMP2P %u\n", step,
	    (now_us() - started) / 1000, doorbell.glink, doorbell.smp2p);
	show_partition();
	if (our_item != 0 && smem_peek(our_item, &words, sizeof(words))) {
		show_words("our item (432) now", &words);
	}
	{
		/* (what is at the bottom of our partition, entry by entry, as it is now) */
		uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_CDSP, &cacheline, &size);
		struct smem_partition header;
		struct smem_entry entry;

		if (partition != 0 && smem_peek(partition, &header, sizeof(header))) {
			printf("cdsp: %u: the partition's header: hosts %u and %u, size %#x, free from the bottom at +%#x, from the top at "
			    "+%#x; the table's line size %u\n", step, header.host0, header.host1, header.size, header.free_uncached,
			    header.free_cached, cacheline);
			for (uint32_t at = sizeof(header), n = 0; at + sizeof(entry) <= header.size && n < 8; n++) {
				smem_peek(partition + at, &entry, sizeof(entry));
				printf("cdsp: %u:   +%#x: canary %#x item %u size %u padding %u/%u\n", step, at, entry.canary, entry.item,
				    entry.size, entry.padding_data, entry.padding_header);
				if (entry.canary != SMEM_CANARY) {
					break;
				}
				at += sizeof(entry) + entry.padding_header + entry.size;
			}
		}
	}
	if (state & DSP_FATAL) {
		tell("cdsp: fatal: the DSP's slave-kernel says %#x; its last words (item 601) are in the lines above\n", state);
		return false;
	}
	if (ready_at == 0) {
		printf("cdsp: %u: %s\n", step, spoke ? "THE COMPUTE DSP RUNS BUT HAS NOT SAID \"UP\"" : "NOT A WORD FROM THE COMPUTE DSP");
		show_crash_reason();
		tell("cdsp: no ready within %u s (slave-kernel %#x)\n", wait_seconds, state);
		return false;
	}
	if (handed_over) {
		tell("cdsp: ready after %llu ms; handover after %llu ms (the DSP votes for itself; our cx.lvl vote is kept: raise-only)\n",
		    (ready_at - started) / 1000, (handed_at - started) / 1000);
	} else {
		tell("cdsp: ready after %llu ms; NO HANDOVER yet (slave-kernel %#x)\n", (ready_at - started) / 1000, state);
	}
	return true;
}

/* ---- GLINK (hakios.wifi.c; items 478 to 480 of our partition with the compute DSP) ------------------- */

#define ITEM_GLINK_THEIR_QUEUE  480
#define GLINK_OUR_TAIL          0
#define GLINK_OUR_HEAD          4
#define GLINK_THEIR_TAIL        8
#define GLINK_THEIR_HEAD        12
#define GLINK_RESERVE           16

enum {
	GLINK_VERSION = 0, GLINK_VERSION_ACK = 1, GLINK_OPEN = 2, GLINK_CLOSE = 3, GLINK_OPEN_ACK = 4, GLINK_INTENT = 5,
	GLINK_DONE = 6, GLINK_INTENT_REQUEST = 7, GLINK_INTENT_REQUEST_ACK = 8, GLINK_DATA = 9, GLINK_CLOSE_ACK = 11,
	GLINK_DATA_MORE = 12, GLINK_READ_NOTIFY = 13, GLINK_DONE_REUSE = 14, GLINK_SIGNALS = 15,
};
#define GLINK_VERSION_1         1
#define GLINK_INTENT_REUSE      1u

struct glink_message {
	uint16_t command, param1;
	uint32_t param2;
};
struct glink_packet {
	struct glink_packet *next;
	uint32_t length;
	uint8_t data[];
};

/*
 * The channels we answer when the DSP opens them, each with our number for it and the intents
 * we give it when it is open both ways (how many buffers of which size the DSP may send into),
 * as the dt's glink/cdsp lists them: IPCRTR, which carries QRTR (qcom,cdsp_qrtr: 0x800 x 5,
 * 0x2000 x 3, 0x4400 x 2), and fastrpcglink-apps-dsp (qcom,msm_fastrpc_rpmsg: 0x64 x 64). The DSP
 * also opens cdsprmglink-apps-dsp (its request manager) and glink_ssr: left unanswered.
 */
#define GLINK_OUR_INTENTS       72
enum { CHANNEL_QRTR, CHANNEL_FASTRPC, CHANNELS };

struct glink_channel {
	const char *name;
	uint32_t ours;                          /* our number for it */
	struct {
		uint32_t size, count;
	} intents[3];
	uint32_t theirs;                        /* the DSP's number for it; 0: it has not opened it */
	bool asked, acknowledged, open;         /* our open sent; acknowledged; both ways done and our intents told */
	bool request_answered, request_granted; /* our last request for an intent */
	struct {
		uint32_t id, size;
		bool there, in_use;
	} their_intents[64];                    /* what we may send into */
	struct {
		uint32_t size, fill;
		uint8_t *data;
	} our_intents[GLINK_OUR_INTENTS];       /* what the DSP may send into; an intent's number is its place here + 1 */
	uint32_t our_intent_count;
	struct glink_packet *first, *last;      /* received, in order */
};

static LCK_MTX_DECLARE(glink_lock, &cdsp_lock_group);
static struct {
	uint32_t descriptor, ours, ours_size, theirs, theirs_size;
	bool up, broken;
	uint32_t features;
	bool agreed;
	struct glink_channel channel[CHANNELS];
	uint32_t said, heard, trace;
	char others[4][33];                     /* the channels the DSP opens that nobody here speaks (for the log) */
} glink = {
	.channel = {
		[CHANNEL_QRTR] = { .name = "IPCRTR", .ours = 1, .intents = { { 0x800, 5 }, { 0x2000, 3 }, { 0x4400, 2 } } },
		/* (dt: qcom,msm_fastrpc_rpmsg of glink/cdsp, qcom,intents <0x64 0x40>: answers of a few words each) */
		[CHANNEL_FASTRPC] = { .name = "fastrpcglink-apps-dsp", .ours = 2, .intents = { { 0x64, 64 } } },
	},
};

static struct glink_channel *
glink_theirs(uint32_t theirs)
{
	for (unsigned c = 0; c < CHANNELS; c++) {
		if (glink.channel[c].theirs != 0 && glink.channel[c].theirs == theirs) {
			return &glink.channel[c];
		}
	}
	return NULL;
}

static bool
glink_find(void)
{
	uint32_t size = 0;

	glink.descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);
	if (glink.descriptor == 0 || size != 32) {
		return false;
	}
	glink.ours = smem_item(ITEM_GLINK_OUR_QUEUE, &glink.ours_size);
	glink.theirs = smem_item(ITEM_GLINK_THEIR_QUEUE, &glink.theirs_size);
	return glink.ours != 0 && glink.theirs != 0 && glink.ours_size >= 1024 && glink.theirs_size >= 1024 &&
	       !(glink.ours_size & 7) && !(glink.theirs_size & 7);
}

static void
glink_reset(void)
{
	uint32_t size = 0, descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);

	if (descriptor == 0 || size != 32) {
		printf("cdsp: %u: GLINK's descriptor (item %u) is not there: nothing to reset\n", step, ITEM_GLINK_DESCRIPTOR);
		return;
	}
	printf("cdsp: %u: GLINK's descriptor at %#lx: our queue read to %#x and written to %#x, the DSP's read to %#x and written "
	    "to %#x\n", step, SMEM_PHYS + descriptor, smem_word(descriptor + GLINK_OUR_TAIL), smem_word(descriptor + GLINK_OUR_HEAD),
	    smem_word(descriptor + GLINK_THEIR_TAIL), smem_word(descriptor + GLINK_THEIR_HEAD));
	if (smem_word(descriptor + GLINK_OUR_HEAD) != 0 || smem_word(descriptor + GLINK_THEIR_TAIL) != 0) {
		printf("cdsp: %u: about to write our two marks there (+4, +8): 0\n", step);
		smem_poke(descriptor + GLINK_OUR_HEAD, 0);
		smem_poke(descriptor + GLINK_THEIR_TAIL, 0);
		settle();
	}
}

static uint32_t
glink_waiting(void)
{
	uint32_t head = smem_word(glink.descriptor + GLINK_THEIR_HEAD), tail = smem_word(glink.descriptor + GLINK_THEIR_TAIL);

	if (head >= glink.theirs_size || tail >= glink.theirs_size) {
		return 0;
	}
	return head >= tail ? head - tail : glink.theirs_size - tail + head;
}

static void
glink_peek(void *to, uint32_t offset, uint32_t count)
{
	uint32_t at = (smem_word(glink.descriptor + GLINK_THEIR_TAIL) + offset) % glink.theirs_size;

	for (uint32_t i = 0; i < count; i++) {
		((uint8_t *)to)[i] = smem[glink.theirs + (at + i) % glink.theirs_size];
	}
}

static void
glink_advance(uint32_t count)
{
	smem_poke(glink.descriptor + GLINK_THEIR_TAIL, (smem_word(glink.descriptor + GLINK_THEIR_TAIL) + count) % glink.theirs_size);
}

static uint32_t
glink_room(void)
{
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD), tail = smem_word(glink.descriptor + GLINK_OUR_TAIL), room;

	if (head >= glink.ours_size || tail >= glink.ours_size) {
		return 0;
	}
	room = tail <= head ? glink.ours_size - head + tail : tail - head;
	return room < GLINK_RESERVE ? 0 : room - GLINK_RESERVE;
}

static bool
glink_put(const void *first, uint32_t first_length, const void *second, uint32_t second_length)
{
	volatile uint8_t *queue = (volatile uint8_t *)(uintptr_t)smem + glink.ours;
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD), length = first_length + second_length;
	uint32_t padded = (length + 7) & ~7u;

	if (!glink.up || glink_room() < padded) {
		return false;
	}
	for (uint32_t i = 0; i < padded; i++) {
		queue[(head + i) % glink.ours_size] = i < first_length ? ((const uint8_t *)first)[i] :
		    i < length ? ((const uint8_t *)second)[i - first_length] : 0;
	}
	settle();
	smem_poke(glink.descriptor + GLINK_OUR_HEAD, (head + padded) % glink.ours_size);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_CDSP << 16 | IPCC_GLINK);
	glink.said++;
	return true;
}

static const char *
glink_name(unsigned command)
{
	static const char *const names[] = {
		"version", "version-ack", "open", "close", "open-ack", "intent", "done", "intent-request", "intent-request-ack",
		"data", "10", "close-ack", "data-more", "read-notify", "done-reuse", "signals"
	};

	return command < sizeof(names) / sizeof(names[0]) ? names[command] : "?";
}

static void
glink_say(unsigned command, uint32_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { .command = (uint16_t)command, .param1 = (uint16_t)param1, .param2 = param2 };
	bool sent = glink_put(&message, sizeof(message), more, more_length);

	if (glink.trace > 0 || !sent) {
		glink.trace -= glink.trace > 0;
		printf("cdsp: glink: > %s %u %#x%s\n", glink_name(command), param1, param2, sent ? "" : ": NO ROOM IN OUR QUEUE, not sent");
	}
}

static bool
glink_offer(struct glink_channel *channel, uint32_t size)
{
	uint32_t words[2] = { size, channel->our_intent_count + 1 }, i = channel->our_intent_count;

	if (i >= sizeof(channel->our_intents) / sizeof(channel->our_intents[0]) || size == 0 || size > 0x10000) {
		return false;
	}
	if (channel->our_intents[i].data == NULL || channel->our_intents[i].size != size) {
		channel->our_intents[i].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
	}
	if (channel->our_intents[i].data == NULL) {
		return false;
	}
	channel->our_intents[i].size = size;
	channel->our_intents[i].fill = 0;
	channel->our_intent_count++;
	glink_say(GLINK_INTENT, channel->ours, 1, words, sizeof(words));
	return true;
}

/* Everything the DSP has put into its queue, taken out and acted on (Linux's qcom_glink_native_rx()). With glink_lock held. */
static void
glink_pump(void)
{
	struct glink_message message;
	struct glink_channel *channel;
	uint32_t words[4];
	char name[33];

	while (glink.up && !glink.broken) {
		uint32_t waiting = glink_waiting(), length = sizeof(message);

		if (waiting < sizeof(message)) {
			return;
		}
		glink_peek(&message, 0, sizeof(message));
		if (message.command == GLINK_OPEN) {
			length += message.param2;
		} else if (message.command == GLINK_INTENT) {
			length += 8 * message.param2;
		} else if (message.command == GLINK_DATA || message.command == GLINK_DATA_MORE) {
			if (waiting < 16) {
				return;
			}
			glink_peek(words, 8, 8);
			length = 16 + words[0];
		}
		length = (length + 7) & ~7u;
		if (length > glink.theirs_size - 8) {
			printf("cdsp: glink: A MESSAGE OF %u BYTES (%s %u %#x): not believed, and nothing more is read\n", length,
			    glink_name(message.command), message.param1, message.param2);
			glink.broken = true;
			return;
		}
		if (waiting < length) {
			return;
		}
		glink.heard++;
		if (glink.trace > 0 && message.command != GLINK_DATA && message.command != GLINK_DATA_MORE &&
		    message.command != GLINK_INTENT && message.command != GLINK_DONE_REUSE) {
			glink.trace--;
			printf("cdsp: glink: < %s %u %#x\n", glink_name(message.command), message.param1, message.param2);
		}
		switch (message.command) {
		case GLINK_VERSION:
			if (message.param1 == GLINK_VERSION_1) {
				glink.features &= message.param2;
			}
			glink_advance(length);
			glink_say(GLINK_VERSION_ACK, GLINK_VERSION_1, glink.features, NULL, 0);
			break;
		case GLINK_VERSION_ACK:
			glink_advance(length);
			if (message.param1 == GLINK_VERSION_1 && message.param2 == glink.features) {
				if (!glink.agreed) {
					tell("cdsp: glink version 1 ok (features %#x)\n", glink.features);
				}
				glink.agreed = true;
			} else if (message.param1 != 0) {
				glink.features &= message.param2;
				glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
			}
			break;
		case GLINK_OPEN:
			bzero(name, sizeof(name));
			glink_peek(name, sizeof(message), message.param2 < sizeof(name) - 1 ? message.param2 : sizeof(name) - 1);
			glink_advance(length);
			channel = NULL;
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (strcmp(name, glink.channel[c].name) == 0) {
					channel = &glink.channel[c];
				}
			}
			if (channel == NULL) {
				printf("cdsp: glink: the DSP opens \"%s\" as its channel %u: left unanswered, nobody here speaks it\n", name,
				    message.param1);
				for (unsigned i = 0; i < 4; i++) {
					if (glink.others[i][0] == 0) {
						strlcpy(glink.others[i], name, sizeof(glink.others[i]));
						break;
					}
				}
				break;
			}
			printf("cdsp: glink: the DSP opens \"%s\" as its channel %u: acknowledged, and opened from our side as channel %u\n",
			    name, message.param1, channel->ours);
			channel->theirs = message.param1;
			glink_say(GLINK_OPEN_ACK, channel->theirs, 0, NULL, 0);
			if (!channel->asked) {
				uint32_t size = (uint32_t)strlen(channel->name) + 1;

				bzero(name, sizeof(name));
				strlcpy(name, channel->name, sizeof(name));
				glink_say(GLINK_OPEN, channel->ours, size, name, (size + 7) & ~7u);
				channel->asked = true;
			}
			break;
		case GLINK_OPEN_ACK:
			glink_advance(length);
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (message.param1 == glink.channel[c].ours) {
					glink.channel[c].acknowledged = true;
				}
			}
			break;
		case GLINK_INTENT:
			channel = glink_theirs(message.param1);
			for (uint32_t i = 0; channel != NULL && i < message.param2; i++) {
				glink_peek(words, 8 + 8 * i, 8);
				for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
					if (!channel->their_intents[n].there || channel->their_intents[n].id == words[1]) {
						channel->their_intents[n].there = true;
						channel->their_intents[n].in_use = false;
						channel->their_intents[n].size = words[0];
						channel->their_intents[n].id = words[1];
						break;
					}
				}
			}
			glink_advance(length);
			break;
		case GLINK_DONE:
		case GLINK_DONE_REUSE:
			channel = glink_theirs(message.param1);
			for (unsigned n = 0; channel != NULL && n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
				if (channel->their_intents[n].there && channel->their_intents[n].id == message.param2) {
					channel->their_intents[n].in_use = false;
					channel->their_intents[n].there = message.command == GLINK_DONE_REUSE;
				}
			}
			glink_advance(length);
			break;
		case GLINK_INTENT_REQUEST:
			glink_advance(length);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				bool granted = glink_offer(channel, message.param2);

				glink_say(GLINK_INTENT_REQUEST_ACK, channel->ours, granted, NULL, 0);
			}
			break;
		case GLINK_INTENT_REQUEST_ACK:
			glink_advance(length);
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (message.param1 == glink.channel[c].theirs || message.param1 == glink.channel[c].ours) {
					glink.channel[c].request_answered = true;
					glink.channel[c].request_granted = message.param2 != 0;
				}
			}
			break;
		case GLINK_DATA:
		case GLINK_DATA_MORE: {
			uint32_t intent = message.param2 - 1;

			channel = glink_theirs(message.param1);
			if (channel == NULL || intent >= channel->our_intent_count ||
			    words[0] > channel->our_intents[intent].size - channel->our_intents[intent].fill) {
				printf("cdsp: glink: < data of %u bytes on channel %u for intent %u: NOT OURS OR TOO MUCH, dropped\n", words[0],
				    message.param1, message.param2);
				glink_advance(length);
				break;
			}
			glink_peek(channel->our_intents[intent].data + channel->our_intents[intent].fill, 16, words[0]);
			channel->our_intents[intent].fill += words[0];
			glink_advance(length);
			if (words[1] == 0) {
				struct glink_packet *packet = kalloc_data(sizeof(*packet) + channel->our_intents[intent].fill, Z_WAITOK);

				if (packet != NULL) {
					packet->next = NULL;
					packet->length = channel->our_intents[intent].fill;
					memcpy(packet->data, channel->our_intents[intent].data, packet->length);
					if (channel->last != NULL) {
						channel->last->next = packet;
					} else {
						channel->first = packet;
					}
					channel->last = packet;
				}
				channel->our_intents[intent].fill = 0;
				glink_say(GLINK_DONE_REUSE, channel->ours, message.param2, NULL, 0);
			}
			break;
		}
		case GLINK_READ_NOTIFY:
			glink_advance(length);
			wr(ipcc.base + IPCC_SEND, IPCC_CDSP << 16 | IPCC_GLINK);
			break;
		case GLINK_CLOSE:
			glink_advance(length);
			glink_say(GLINK_CLOSE_ACK, message.param1, 0, NULL, 0);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				printf("cdsp: glink: THE DSP CLOSES \"%s\"\n", channel->name);
				channel->open = false;
				channel->theirs = 0;
			}
			break;
		case GLINK_CLOSE_ACK:
		case GLINK_SIGNALS:
			glink_advance(length);
			break;
		default:
			printf("cdsp: glink: A MESSAGE THIS DOES NOT KNOW (%u, %u, %#x): nothing more is read\n", message.command,
			    message.param1, message.param2);
			glink.broken = true;
			return;
		}
		for (unsigned c = 0; c < CHANNELS; c++) {
			channel = &glink.channel[c];
			if (channel->theirs != 0 && channel->acknowledged && !channel->open) {
				channel->open = true;
				printf("cdsp: glink: THE CHANNEL \"%s\" IS OPEN both ways (ours %u, the DSP's %u); telling the DSP our intents\n",
				    channel->name, channel->ours, channel->theirs);
				for (unsigned i = 0; i < 3; i++) {
					for (unsigned n = 0; n < channel->intents[i].count; n++) {
						glink_offer(channel, channel->intents[i].size);
					}
				}
				tell("cdsp: channel %s open (intents %u x %u%s)\n", channel->name, channel->intents[0].count,
				    channel->intents[0].size, channel->intents[1].count ? " and more" : "");
			}
		}
	}
}

/*
 * (11-22, WEEK-1121 P2) The link's thread looks every millisecond -- ~880 wakes a second on an idle phone (the census of
 * 11-21) -- and with boot-arg glink_idle=N it looks every N ms once nothing has come for a while (link_thread). A message
 * of ours wakes it at once, so that what the DSP answers is heard at the old pace.
 */
static volatile uint32_t link_kick;

static void
link_wake(void)
{
	link_kick++;
	thread_wakeup((event_t)(uintptr_t)&link_kick);
}

/* One whole message to the DSP on a channel; waits up to five seconds for an intent of the DSP's that it fits. */
static int
glink_send(struct glink_channel *channel, const void *data, uint32_t length)
{
	struct {
		struct glink_message message;
		uint32_t size, left;
	} header = { { GLINK_DATA, (uint16_t)channel->ours, 0 }, length, 0 };
	bool asked = false, fits;
	int found = -1;

	lck_mtx_lock(&glink_lock);
	if (glink.up && length + sizeof(header) + 8 > glink.ours_size - GLINK_RESERVE) {
		lck_mtx_unlock(&glink_lock);
		return EMSGSIZE;
	}
	for (unsigned waited = 0;; waited++) {
		glink_pump();
		if (!glink.up || !channel->open || glink.broken) {
			lck_mtx_unlock(&glink_lock);
			return ENOTCONN;
		}
		found = -1;
		fits = false;
		for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
			if (!channel->their_intents[n].there || channel->their_intents[n].size < length) {
				continue;
			}
			fits = true;
			if (!channel->their_intents[n].in_use &&
			    (found < 0 || channel->their_intents[n].size < channel->their_intents[found].size)) {
				found = (int)n;
			}
		}
		if (found >= 0 && glink_room() >= ((length + sizeof(header) + 7) & ~7u)) {
			break;
		}
		if (!fits && !asked) {
			channel->request_answered = false;
			glink_say(GLINK_INTENT_REQUEST, channel->ours, length, NULL, 0);
			asked = true;
		}
		if (waited >= 5000 || (!fits && asked && channel->request_answered && !channel->request_granted)) {
			lck_mtx_unlock(&glink_lock);
			return found < 0 ? ENOBUFS : EAGAIN;
		}
		lck_mtx_unlock(&glink_lock);
		sleep_ms(1);
		lck_mtx_lock(&glink_lock);
	}
	channel->their_intents[found].in_use = true;
	header.message.param2 = channel->their_intents[found].id;
	glink_put(&header, sizeof(header), data, length);
	lck_mtx_unlock(&glink_lock);
	link_wake();
	return 0;
}

/* ---- QRTR: hello, and the services the DSP tells of (hakios.wifi.c, without ports of our own yet) ---- */

#define QRTR_US                 1u
#define QRTR_CONTROL            0xfffffffeu
enum { QRTR_DATA = 1, QRTR_HELLO = 2, QRTR_BYE = 3, QRTR_NEW_SERVER = 4, QRTR_DEL_SERVER = 5, QRTR_DEL_CLIENT = 6, QRTR_RESUME_TX = 7,
       QRTR_NEW_LOOKUP = 10, QRTR_DEL_LOOKUP = 11 };

struct qrtr_header {
	uint32_t version, type, from_node, from_port, confirm, size, to_node, to_port;
};
struct qrtr_control {
	uint32_t command;
	uint32_t words[4];
};

static struct {
	uint32_t service, instance, node, port;
	bool there;
} qrtr_servers[64];
static uint32_t qrtr_peer, qrtr_in, qrtr_out, qrtr_hellos, qrtr_lookups;

static int
qrtr_out_packet(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port, const void *data, uint32_t length)
{
	uint32_t padded = (length + 3) & ~3u;
	struct qrtr_header *packet;
	int error;

	packet = kalloc_data(sizeof(*packet) + padded, Z_WAITOK | Z_ZERO);
	if (packet == NULL) {
		return ENOMEM;
	}
	packet->version = 1;
	packet->type = type;
	packet->from_node = QRTR_US;
	packet->from_port = from_port;
	packet->size = length;
	packet->to_node = to_node;
	packet->to_port = to_port;
	memcpy(packet + 1, data, length);
	error = glink_send(&glink.channel[CHANNEL_QRTR], packet, (uint32_t)sizeof(*packet) + padded);
	kfree_data(packet, sizeof(*packet) + padded);
	qrtr_out += error == 0;
	return error;
}

static void
qrtr_control(const struct qrtr_header *header, const struct qrtr_control *control)
{
	struct qrtr_control hello = { .command = QRTR_HELLO };
	int found = -1, error;

	switch (control->command) {
	case QRTR_HELLO:
		if (qrtr_hellos++ != 0) {
			break;
		}
		error = qrtr_out_packet(QRTR_HELLO, QRTR_CONTROL, header->from_node, QRTR_CONTROL, &hello, sizeof(hello));
		printf("cdsp: qrtr: HELLO FROM NODE %u; ours to it: %s\n", header->from_node, error == 0 ? "SENT" : "NOT SENT");
		break;
	case QRTR_NEW_SERVER:
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			if (qrtr_servers[i].there && qrtr_servers[i].node == control->words[2] && qrtr_servers[i].port == control->words[3]) {
				found = (int)i;
				break;
			}
			if (!qrtr_servers[i].there && found < 0) {
				found = (int)i;
			}
		}
		if (found >= 0) {
			qrtr_servers[found].there = true;
			qrtr_servers[found].service = control->words[0];
			qrtr_servers[found].instance = control->words[1];
			qrtr_servers[found].node = control->words[2];
			qrtr_servers[found].port = control->words[3];
		}
		printf("cdsp: qrtr: a service: %u (%#x), version %u, instance %u, at node %u port %u\n", control->words[0],
		    control->words[0], control->words[1] & 0xff, control->words[1] >> 8, control->words[2], control->words[3]);
		break;
	case QRTR_DEL_SERVER:
		printf("cdsp: qrtr: service %u at node %u port %u has gone\n", control->words[0], control->words[2], control->words[3]);
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			if (qrtr_servers[i].there && qrtr_servers[i].node == control->words[2] && qrtr_servers[i].port == control->words[3]) {
				qrtr_servers[i].there = false;
			}
		}
		break;
	case QRTR_NEW_LOOKUP:
		/* the DSP looks for a service of ours (a protection domain's locator, say): there are none yet */
		if (qrtr_lookups++ < 16) {
			printf("cdsp: qrtr: the DSP looks for service %u (%#x), instance %u: nobody here offers it\n", control->words[0],
			    control->words[0], control->words[1]);
		}
		break;
	case QRTR_BYE:
		printf("cdsp: qrtr: BYE from node %u\n", header->from_node);
		bzero(qrtr_servers, sizeof(qrtr_servers));
		break;
	default:
		break;
	}
}

static void
qrtr_input(const uint8_t *data, uint32_t length)
{
	struct qrtr_header header;
	uint32_t at;

	if (length >= sizeof(header) && data[0] == 1) {
		memcpy(&header, data, sizeof(header));
		at = sizeof(header);
	} else if (length >= 16 && data[0] == 3) {
		bzero(&header, sizeof(header));
		header.type = data[1];
		header.confirm = data[2] & 1;
		memcpy(&header.size, data + 4, 4);
		header.from_node = (uint32_t)(data[8] | data[9] << 8);
		header.from_port = (uint32_t)(data[10] | data[11] << 8);
		header.to_node = (uint32_t)(data[12] | data[13] << 8);
		header.to_port = (uint32_t)(data[14] | data[15] << 8);
		header.from_port = header.from_port == 0xfffe ? QRTR_CONTROL : header.from_port;
		header.to_port = header.to_port == 0xfffe ? QRTR_CONTROL : header.to_port;
		at = 16 + data[3];
	} else {
		printf("cdsp: qrtr: %u bytes that are no datagram (they begin %#x)\n", length, length ? data[0] : 0);
		return;
	}
	if (header.size == 0 || at + header.size > length) {
		printf("cdsp: qrtr: a datagram of %u bytes in a message of %u: dropped\n", header.size, length);
		return;
	}
	qrtr_in++;
	if (qrtr_peer == 0) {
		qrtr_peer = header.from_node;
	}
	if (header.type == QRTR_RESUME_TX) {
		return;
	}
	if (header.confirm) {
		struct qrtr_control resume = { .command = QRTR_RESUME_TX, .words = { header.to_node, header.to_port } };

		qrtr_out_packet(QRTR_RESUME_TX, header.to_port, header.from_node, header.from_port, &resume, sizeof(resume));
	}
	if (header.to_port == QRTR_CONTROL || header.type == QRTR_HELLO || header.type == QRTR_BYE ||
	    header.type == QRTR_NEW_SERVER || header.type == QRTR_DEL_SERVER || header.type == QRTR_NEW_LOOKUP) {
		struct qrtr_control control = { 0 };

		memcpy(&control, data + at, header.size < sizeof(control) ? header.size : sizeof(control));
		qrtr_control(&header, &control);
		return;
	}
	printf("cdsp: qrtr: a datagram of %u bytes from node %u port %u to our port %u: nobody here listens there\n", header.size,
	    header.from_node, header.from_port, header.to_port);
}

/* ---- FastRPC: an unsigned process of ours on the compute DSP ---------------------------------------- */

/*
 * FastRPC (the protocol of Linux's drivers/misc/fastrpc.c, read, not copied; the SLPI's caller in hakios.slpi.c
 * speaks it on this phone): a 40-byte message on the GLINK channel "fastrpcglink-apps-dsp" names a buffer of ours,
 * in memory the DSP reaches through its stream of the SMMU, that holds a call's arguments -- a table of each one's
 * place and length, then the arguments, 128-aligned; the DSP answers on the channel with the call's context and its
 * result, the outputs written into the buffer. A buffer can also be one already mapped into the DSP's addresses:
 * then only its place goes into the table (no copy -- check 6, and later the camera's frames).
 *
 * Here (as Android's libcdsprpc does it for an app; Linux's FASTRPC_IOCTL_INIT_CREATE): handle 1 method 7
 * (INIT_CREATE_ATTR) makes a new process on the DSP, unsigned (attribute bit 3), running the shell we hand it
 * (fastrpc_shell_unsigned_3, the phone's own: the same Qualcomm build as the image), with 4 MB of memory of ours for
 * its heap; its calls to us -- the shell's loader opening our skel's file -- ride on a call of ours that the DSP
 * holds until it has one (adsp_listener's next2, from a thread of ours). Then remotectl (handle 0) opens the skel by
 * its URI, and our methods are called on the handle it gives (devices/redmi-k40/dsp/hkdsp_abi.h). Several calls are
 * out at once (the listener's next2 waits in the DSP while ours go on): each thread has a slot of its own -- a
 * buffer, a context the answer is matched by, a thread number the DSP keeps apart.
 */
#define RPC_STREAM_DEFAULT      0x1001u         /* dt: qcom,msm_fastrpc_compute_cb1 "cdsprpc-smd", iommus <&apps_smmu 0x1001 0x460> */
#define RPC_MASK_DEFAULT        0x0460u
#define RPC_ADDRESSES           0x80000000ull   /* its qcom,iommu-dma-addr-pool <0x80000000 0x78000000> */
static uint32_t rpc_stream = RPC_STREAM_DEFAULT, rpc_mask = RPC_MASK_DEFAULT;    /* cdsp_cb_sid=, cdsp_cb_mask= */
/*
 * (P6.4, notes/cdsp-camera-p64-design.md) camera_dsp=1: the camera's pictures on the DSP -- the 128 MB window and its
 * fixed slots, the camera's slot of calls, and after check 6 the DSP, our process and our skel stay up for the rest of
 * the run ("service mode"; the stop and panic paths are as before). cdsp_selftest=1: after check 6, PREVIEW2 at the
 * camera's real size through the camera's slot, timed (S1); then service mode with camera_dsp=1, else the orderly end.
 * Neither: nothing of this (the window 32 MB, two slots, the end after the checks).
 */
static bool camera_dsp, camera_parts;
static uint32_t selftest_mode;
static volatile bool camera_ready;      /* service mode is up: the camera's calls are taken */
static volatile bool camera_off;        /* given up for the boot: a call not answered, the DSP's fatal word, the checks failed */
#define RPC_STREAM_BITS         ((uint64_t)(rpc_stream & 0xf) << 32)    /* (fastrpc.c: buf->phys += sid << 32: the context bank) */
#define RPC_THIRDS              16              /* tables of the third level, 2 MB of addresses each */
#define RPC_WINDOW              (RPC_THIRDS * 0x200000u)        /* (what the bump allocator gives out of: rpc_space_map()) */
/*
 * (P6.4) camera_dsp=1 or cdsp_selftest=N: the window grows to 128 MB -- the first 32 MB as before, then fixed slots,
 * written and rewritten in place, never given out by the bump allocator: three of 16 MB for the camera's ring (a frame
 * each), twelve of 4 MB for the pictures' surfaces (hakios_cdsp_map_fixed()). Every slot starts on a 2 MB boundary.
 */
#define RPC_THIRDS_CAMERA       64
static uint32_t rpc_thirds = RPC_THIRDS;        /* (RPC_THIRDS_CAMERA with camera_dsp=1 / cdsp_selftest) */
#define RPC_FIXED_BASE          RPC_WINDOW
#define RPC_RING_SLOTS          HAKIOS_CDSP_RING_SLOTS
#define RPC_RING_SLOT_BYTES     HAKIOS_CDSP_RING_SLOT_BYTES
#define RPC_SURFACE_SLOTS       HAKIOS_CDSP_SURFACE_SLOTS
#define RPC_SURFACE_SLOT_BYTES  HAKIOS_CDSP_SURFACE_SLOT_BYTES
#define RPC_SLOTS               3               /* 0: the run's own calls; 1: the listener's thread (next2, INIT_MMAP); */
#define RPC_SLOT_MAIN           0               /* 2: the camera's (P6.4: only with camera_dsp=1 or cdsp_selftest) */
#define RPC_SLOT_LISTENER       1
#define RPC_SLOT_CAMERA         2
#define RPC_MAIN_BYTES          (2u << 20)      /* slot 0's buffer: INIT_CREATE carries the shell (891,616 bytes) in it */
#define RPC_LISTENER_BYTES      (512u << 10)    /* slot 1's: next2's answer (up to RPC_REPLY_BYTES) and the next call */
#define RPC_CAMERA_BYTES        (64u << 10)     /* slot 2's: PREVIEW2's parameters and maps (at most 27,328 B) and gamma table */
#define RPC_REQUEST_BYTES       4096u           /* a reverse call's inputs, as next2 hands them over */
#define RPC_REPLY_BYTES         (256u << 10)    /* its outputs, as the next next2 takes them */
#define RPC_INIT_MEMORY         (4u << 20)      /* the new process's memory: ALIGN(max(2 MB, 4 x the shell), 1 MB), as Linux */
#define RPC_PID                 0x4b43          /* the "process" we are to the DSP (Linux: the caller's client id / tgid) */
#define RPC_USER_PD             1               /* fastrpc.c USER_PD: a process made by INIT_CREATE */
#define RPC_INIT_HANDLE         1
#define RPC_LISTENER_HANDLE     3               /* adsp_listener (hexagonrpcd/interface/adsp_listener.h) */
#define RPC_PROCESS_HANDLE      4               /* adsp_current_process1: the shell's constant handle (cdsp_msgd=1) */
#define RPC_MSGD_HANDLE         5               /* adspmsgd_adsp1: the same (quic/fastrpc _const_adspmsgd_adsp1_handle) */
#define RPC_INIT_CREATE_ATTR    7
#define RPC_INIT_RELEASE        1
#define RPC_INIT_MMAP           4
#define RPC_ATTR_UNSIGNED       (1u << 3)       /* FASTRPC_MODE_UNSIGNED_MODULE */
#define RPC_ALIGN               128
#define RPC_ARGS_MAX            16
#define RPC_SCALARS(method, in, out)    ((uint32_t)((method) & 0x1f) << 24 | (uint32_t)((in) & 0xff) << 16 | \
	                                 (uint32_t)((out) & 0xff) << 8)
#define RPC_METHOD(sc)          ((sc) >> 24 & 0x1f)
#define RPC_INBUFS(sc)          ((sc) >> 16 & 0xff)
#define RPC_OUTBUFS(sc)         ((sc) >> 8 & 0xff)
#define AEE_EFAILED             1
#define AEE_ENOMEMORY           2
#define AEE_EBADPARM            14
#define AEE_EUNSUPPORTED        20
#define AEE_ENOSUCH             39
#define RPCMEM_HEAP_DEFAULT     0x80000000u     /* quic/fastrpc inc/rpcmem.h: what Android's adspmsgd.c passes as ion_flags */

/* -- the DSP's view of our memory: stream 0x1001 (mask 0x460) of the SMMU, as hakios.sound.c does it for 0x1801 -- */

static struct block apps_smmu = { "apps smmu", 0x15000000, 0x2000, 0 };
static struct block apps_smmu_second = { "apps smmu", 0, 0x1000, 0 };      /* the second page: a word per context */
static struct block apps_smmu_context = { "apps smmu, the cDSP's compute context", 0, 0x1000, 0 };
#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR1           0x054
#define SMMU_SMR(n)             (0x800 + 4 * (n))       /* bit 31 valid, [30:16] mask, [14:0] stream */
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))       /* [17:16] 0 translate 1 bypass 2 fault, [7:0] context */
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CBA2R_64_BIT       1
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
#define RPC_PTE                 (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)       /* as hakios.sound.c's */
/*
 * cdsp_cached=1 (12-12): the process's memory and apps_mem's heap pages cacheable instead -- AttrIndx 1 (MAIR0's byte 1,
 * 0xff: Normal, write-back) and inner shareable -- as Android's device tree has the compute context (dma-coherent)
 */
#define RPC_PTE_CACHED          (3ull | 1ull << 2 | 1ull << 6 | 3ull << 8 | 1ull << 10 | 1ull << 11)

extern lck_mtx_t hakios_smmu_lock;             /* (hakios.wifi.c) the SMMU's match registers and contexts, for all of us */

static struct {
	bool found, on, reclaimed;
	uint32_t page, pages, match, context, old_smr, old_s2cr;
	uint32_t old_cbar, old_cba2r, old_sctlr, old_tcr2, old_tcr;
	uint32_t old_ttbr0_low, old_ttbr0_high, old_ttbr1_low, old_ttbr1_high, old_mair0, old_mair1;
	vm_offset_t tables;                     /* 4 KB each: the root, one of the second level, RPC_THIRDS of the third */
	uint32_t given;                         /* bytes of addresses given out, from RPC_ADDRESSES on */
} rpc_space;

static void
rpc_context_save(void)
{
	rpc_space.old_cbar = get(&apps_smmu_second, "cbar", SMMU_CBAR(rpc_space.context));
	rpc_space.old_cba2r = get(&apps_smmu_second, "cba2r", SMMU_CBA2R(rpc_space.context));
	rpc_space.old_sctlr = get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR);
	rpc_space.old_tcr2 = get(&apps_smmu_context, "tcr2", SMMU_CB_TCR2);
	rpc_space.old_tcr = get(&apps_smmu_context, "tcr", SMMU_CB_TCR);
	rpc_space.old_ttbr0_low = get(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0);
	rpc_space.old_ttbr0_high = get(&apps_smmu_context, "ttbr0, high", SMMU_CB_TTBR0 + 4);
	rpc_space.old_ttbr1_low = get(&apps_smmu_context, "ttbr1, low", SMMU_CB_TTBR1);
	rpc_space.old_ttbr1_high = get(&apps_smmu_context, "ttbr1, high", SMMU_CB_TTBR1 + 4);
	rpc_space.old_mair0 = get(&apps_smmu_context, "mair0", SMMU_CB_MAIR0);
	rpc_space.old_mair1 = get(&apps_smmu_context, "mair1", SMMU_CB_MAIR1);
}

static bool
rpc_tlb_sync(void)
{
	put(&apps_smmu_context, "tlbiasid", SMMU_CB_TLBIASID, rpc_space.context);
	put(&apps_smmu_context, "tlbsync", SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; rd(apps_smmu_context.base + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			printf("cdsp: rpc: the SMMU does not finish forgetting translations\n");
			return false;
		}
		sleep_ms(1);
	}
	return true;
}

static void
rpc_context_restore(void)
{
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, 0);
	(void)rpc_tlb_sync();
	put(&apps_smmu_context, "tcr2", SMMU_CB_TCR2, rpc_space.old_tcr2);
	put(&apps_smmu_context, "tcr", SMMU_CB_TCR, rpc_space.old_tcr);
	put(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0, rpc_space.old_ttbr0_low);
	put(&apps_smmu_context, "ttbr0, high", SMMU_CB_TTBR0 + 4, rpc_space.old_ttbr0_high);
	put(&apps_smmu_context, "ttbr1, low", SMMU_CB_TTBR1, rpc_space.old_ttbr1_low);
	put(&apps_smmu_context, "ttbr1, high", SMMU_CB_TTBR1 + 4, rpc_space.old_ttbr1_high);
	put(&apps_smmu_context, "mair0", SMMU_CB_MAIR0, rpc_space.old_mair0);
	put(&apps_smmu_context, "mair1", SMMU_CB_MAIR1, rpc_space.old_mair1);
	put(&apps_smmu_second, "cba2r", SMMU_CBA2R(rpc_space.context), rpc_space.old_cba2r);
	put(&apps_smmu_second, "cbar", SMMU_CBAR(rpc_space.context), rpc_space.old_cbar);
	put(&apps_smmu, "s2cr", SMMU_S2CR(rpc_space.match), rpc_space.old_s2cr);
	put(&apps_smmu, "smr", SMMU_SMR(rpc_space.match), rpc_space.old_smr);
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, rpc_space.old_sctlr);
}

/*
 * A free match register and context for the stream with its mask. Two match registers overlap when some stream
 * matches both -- (stream ^ theirs) & ~(mask | their mask) == 0 -- and a stream that two match is a fault of the
 * whole SMMU; so any valid one that overlaps ours is either ours, left by a kernel before this one (exactly our
 * stream and mask, through a context of its own: taken over and put back as found), or a reason to stop. With
 * hakios_smmu_lock held.
 */
static bool
rpc_space_find(void)
{
	bool used[256] = { false };
	uint32_t context_users[256] = { 0 }, covered = 0, covered_match = ~0u, covered_smr = 0, covered_s2cr = 0;
	uint32_t scr0 = get(&apps_smmu, "scr0", SMMU_SCR0), idr0 = get(&apps_smmu, "idr0", SMMU_IDR0);
	uint32_t idr1 = get(&apps_smmu, "idr1", SMMU_IDR1), matches = idr0 & 0xff, contexts = idr1 & 0xff;

	if (scr0 & 1u << 3) {
		printf("cdsp: rpc: this SMMU numbers its streams with 16 bits, which nothing here is written for\n");
		return false;
	}
	rpc_space.page = idr1 >> 31 ? 0x10000 : 0x1000;
	rpc_space.pages = 2u << (idr1 >> 28 & 7);
	if (2 * rpc_space.pages * rpc_space.page != 0x100000) {
		printf("cdsp: rpc: the SMMU says it has 2 x %u pages of %#x bytes, not a megabyte\n", rpc_space.pages, rpc_space.page);
		return false;
	}
	apps_smmu_second.phys = apps_smmu.phys + rpc_space.page;
	rpc_space.match = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(apps_smmu.base + SMMU_SMR(n)), s2cr = rd(apps_smmu.base + SMMU_S2CR(n));
		uint32_t stream = smr & 0x7fff, mask = smr >> 16 & 0x7fff;

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if ((s2cr >> 16 & 3) == 0) {
				context_users[s2cr & 0xff]++;
			}
			if (((stream ^ rpc_stream) & ~(mask | rpc_mask) & 0x7fff) == 0) {
				printf("cdsp: rpc: match register %u overlaps ours already: stream %#x mask %#x, s2cr %#x\n", n, stream, mask,
				    s2cr);
				covered++;
				covered_match = n;
				covered_smr = smr;
				covered_s2cr = s2cr;
			}
		} else if (rpc_space.match == ~0u) {
			rpc_space.match = n;
			rpc_space.old_smr = smr;
			rpc_space.old_s2cr = s2cr;
		}
	}
	if (covered) {
		uint32_t kind = covered_s2cr >> 16 & 3, context = covered_s2cr & 0xff;

		if (covered != 1) {
			printf("cdsp: rpc: %u match registers overlap the stream: ambiguous, left alone\n", covered);
			return false;
		}
		/*
		 * (a kernel before this one, on its way back after a panic, may have left ours set: translated, or blocked --
		 * fault -- where TrustZone did not shut the DSP down)
		 */
		if ((kind != 0 && kind != 2) || (covered_smr & 0x7fff) != rpc_stream || (covered_smr >> 16 & 0x7fff) != rpc_mask ||
		    context >= contexts || context_users[context] > 1) {
			printf("cdsp: rpc: the existing match is not ours (stream %#x mask %#x, one context of its own): left alone\n",
			    rpc_stream, rpc_mask);
			return false;
		}
		rpc_space.match = covered_match;
		rpc_space.context = context;
		rpc_space.old_smr = covered_smr;
		rpc_space.old_s2cr = covered_s2cr;
		apps_smmu_context.phys = apps_smmu.phys + (rpc_space.pages + rpc_space.context) * rpc_space.page;
		apps_smmu_context.base = 0;
		printf("cdsp: rpc: the stream's match register %u and context %u are taken over, to be put back as found\n",
		    rpc_space.match, rpc_space.context);
		rpc_context_save();
		rpc_space.reclaimed = rpc_space.found = true;
		return true;
	}
	for (rpc_space.context = 0; rpc_space.context < contexts && used[rpc_space.context]; rpc_space.context++) {
	}
	if (rpc_space.match == ~0u || rpc_space.context >= contexts) {
		printf("cdsp: rpc: the SMMU has no match register or no context left\n");
		return false;
	}
	apps_smmu_context.phys = apps_smmu.phys + (rpc_space.pages + rpc_space.context) * rpc_space.page;
	apps_smmu_context.base = 0;
	printf("cdsp: rpc: the boot chain has set nothing up for stream %#x mask %#x; free: match register %u (smr %#x, s2cr %#x) and "
	    "context %u, at %#x\n", rpc_stream, rpc_mask, rpc_space.match, rpc_space.old_smr, rpc_space.old_s2cr, rpc_space.context,
	    apps_smmu_context.phys);
	rpc_context_save();
	if (rpc_space.old_sctlr & 1) {
		printf("cdsp: rpc: CONTEXT %u IS SWITCHED ON although no stream goes through it: somebody's, left alone\n", rpc_space.context);
		return false;
	}
	rpc_space.found = true;
	return true;
}

/* Tables of ours (nothing mapped yet) behind the stream's addresses from RPC_ADDRESSES on. With hakios_smmu_lock held. */
static bool
rpc_space_on(void)
{
	uint64_t *root, *second, table_root;
	uint32_t smr = SMMU_SMR(rpc_space.match), s2cr = SMMU_S2CR(rpc_space.match);
	uint32_t sees = 1u << 31 | (rpc_mask & 0x7fff) << 16 | (rpc_stream & 0x7fff);

	if (rpc_space.tables == 0 && kmem_alloc(kernel_map, &rpc_space.tables, (2 + rpc_thirds) * 4096, KMA_KOBJECT | KMA_ZERO |
	    KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		rpc_space.tables = 0;
		return false;
	}
	bzero((void *)rpc_space.tables, (2 + rpc_thirds) * 4096);
	root = (uint64_t *)rpc_space.tables;
	second = (uint64_t *)(rpc_space.tables + 4096);
	root[RPC_ADDRESSES >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	for (unsigned t = 0; t < rpc_thirds; t++) {
		second[(RPC_ADDRESSES >> 21 & 0x1ff) + t] = kvtophys(rpc_space.tables + 8192 + 4096 * t) | 3;
	}
	for (vm_offset_t line = rpc_space.tables; line < rpc_space.tables + (2 + rpc_thirds) * 4096; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	rpc_space.given = 0;
	table_root = kvtophys(rpc_space.tables) | (uint64_t)rpc_space.context << 48;
	printf("cdsp: rpc: THE SMMU IS ABOUT TO BE WRITTEN: context %u gets page tables of ours (root %#llx) for %u MB of addresses at "
	    "%#llx, and match register %u sends stream %#x (mask %#x) through it\n", rpc_space.context, kvtophys(rpc_space.tables),
	    rpc_thirds * 2, RPC_ADDRESSES, rpc_space.match, rpc_stream, rpc_mask);
	hold();
	rpc_space.on = true;            /* (even a setup that fails is undone) */
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, 0);
	put(&apps_smmu_second, "cba2r", SMMU_CBA2R(rpc_space.context), SMMU_CBA2R_64_BIT);
	put(&apps_smmu_second, "cbar", SMMU_CBAR(rpc_space.context), SMMU_CBAR_STAGE_1);
	put(&apps_smmu_context, "tcr2", SMMU_CB_TCR2, SMMU_TCR2);
	put(&apps_smmu_context, "tcr", SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0, (uint32_t)table_root);
	put(&apps_smmu_context, "ttbr0, high", SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32));
	put(&apps_smmu_context, "ttbr1, low", SMMU_CB_TTBR1, 0);
	put(&apps_smmu_context, "ttbr1, high", SMMU_CB_TTBR1 + 4, 0);
	put(&apps_smmu_context, "mair0", SMMU_CB_MAIR0, SMMU_MAIR0);
	put(&apps_smmu_context, "mair1", SMMU_CB_MAIR1, 0);
	put(&apps_smmu_context, "fsr", SMMU_CB_FSR, SMMU_FSR_ALL);
	if (!rpc_tlb_sync()) {
		return false;
	}
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	put(&apps_smmu, "s2cr", s2cr, rpc_space.context);
	put(&apps_smmu, "smr", smr, sees);
	{
		uint32_t smr_back = get(&apps_smmu, "smr", smr), s2cr_back = get(&apps_smmu, "s2cr", s2cr);
		uint32_t sctlr_back = get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR);

		if (smr_back != sees || (s2cr_back & 0x300ff) != rpc_space.context || !(sctlr_back & 1)) {
			printf("cdsp: rpc: THE SMMU DID NOT TAKE WHAT WAS WRITTEN: stream %#x does not go through context %u\n", rpc_stream,
			    rpc_space.context);
			tell("cdsp: smmu SMR %u = %#x written, %#x READ BACK (s2cr %#x, sctlr %#x): refused -- try cdsp_cb_mask=0\n",
			    rpc_space.match, sees, smr_back, s2cr_back, sctlr_back);
			return false;
		}
	}
	printf("cdsp: rpc: THE cDSP's COMPUTE STREAM GOES THROUGH CONTEXT %u of the SMMU, with our tables\n", rpc_space.context);
	tell("cdsp: smmu SMR %u = %#x -> CB %u, read back ok, window %#llx + %u MB%s\n", rpc_space.match, sees, rpc_space.context,
	    RPC_ADDRESSES | RPC_STREAM_BITS, rpc_thirds * 2, rpc_thirds > RPC_THIRDS ? " (32 MB given out, then the fixed slots)" : "");
	return true;
}

/*
 * (12-12) Check 4's suspects, each off by default -- except cdsp_map_align, ON since 12-13 (check 4 passed only with it):
 *   cdsp_map_align     each mapping's address to the DSP aligned to its size rounded up to a power of two (2 MB at
 *                      most), as Android's allocator places its blocks (80 KB -> 128 KB, the process's 4 MB -> 2 MB);
 *                      =0: the old placement, 4 KB apart (open -1: the DSP's loader copies the skel, never relocates it)
 *                      (12-13, to tell which alignment check 4 needs) =2: only the new process's memory (INIT_CREATE)
 *                      aligned; =3: only the blocks the DSP asks for with ADD_PAGES (apps_mem, not adspmsgd's ring);
 *                      every other mapping 4 KB apart
 *   cdsp_cached=1      the process's memory and apps_mem's heap pages (ADD_PAGES) mapped RPC_PTE_CACHED; the slots'
 *                      buffers, adspmsgd's ring and check 6's buffers stay RPC_PTE
 */
static uint32_t rpc_map_align;
static bool rpc_cached;

#define ALIGN_ALL               (rpc_map_align == 1)
#define ALIGN_INIT              (rpc_map_align == 1 || rpc_map_align == 2)
#define ALIGN_APPS_MEM          (rpc_map_align == 1 || rpc_map_align == 3)

/*
 * `bytes` of ours at `memory` (whole 4 KB pages) where the DSP can reach them, with `attributes` (RPC_PTE or
 * RPC_PTE_CACHED), at an address aligned to their size if `align` (cdsp_map_align): their address to it, 0 if there is
 * no room. With hakios_smmu_lock held.
 */
static uint64_t
rpc_space_map(vm_offset_t memory, uint32_t bytes, uint64_t attributes, bool align_it)
{
	uint64_t *third = (uint64_t *)(rpc_space.tables + 8192);
	uint32_t pages = (bytes + 4095) / 4096, start = rpc_space.given, first;
	uint64_t address;

	if (align_it) {
		uint32_t align = 4096;

		while (align < 4096 * pages && align < 0x200000u) {
			align <<= 1;
		}
		start = (start + align - 1) & ~(align - 1);
	}
	if (!rpc_space.on || start + 4096ull * pages > RPC_WINDOW) {
		printf("cdsp: rpc: no room for %u more bytes in the DSP's addresses (%u given out)\n", bytes, rpc_space.given);
		return 0;
	}
	first = start / 4096;
	for (uint32_t page = 0; page < pages; page++) {
		third[first + page] = kvtophys(memory + 4096 * page) | attributes;
	}
	for (vm_offset_t line = (vm_offset_t)&third[first] & ~63ul; line < (vm_offset_t)&third[first + pages]; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	(void)rpc_tlb_sync();
	address = RPC_ADDRESSES + start;
	rpc_space.given = start + 4096 * pages;
	return address | RPC_STREAM_BITS;
}

/*
 * (P6.4) The fixed slots above the first 32 MB (camera_dsp=1, cdsp_selftest): slot n's place in the window and size.
 * Mapped and unmapped in place -- each of its 4 KB entries written, the rest of the slot's zeroed, the table's lines
 * pushed out and the SMMU's translations forgotten -- by whoever holds the memory (the camera, the self-test), only
 * while no call that uses the slot is out.
 */
static uint32_t
fixed_place(unsigned n, uint32_t *room)
{
	if (n < RPC_RING_SLOTS) {
		*room = RPC_RING_SLOT_BYTES;
		return RPC_FIXED_BASE + n * RPC_RING_SLOT_BYTES;
	}
	*room = RPC_SURFACE_SLOT_BYTES;
	return RPC_FIXED_BASE + RPC_RING_SLOTS * RPC_RING_SLOT_BYTES + (n - RPC_RING_SLOTS) * RPC_SURFACE_SLOT_BYTES;
}

static uint64_t
fixed_write(unsigned n, vm_offset_t memory, uint64_t bytes)
{
	uint32_t room, at, pages, entries;
	uint64_t *third;
	bool synced;

	if (n >= RPC_RING_SLOTS + RPC_SURFACE_SLOTS || rpc_thirds < RPC_THIRDS_CAMERA) {
		return 0;
	}
	at = fixed_place(n, &room);
	if (bytes > room || (memory & 4095) != 0) {
		return 0;
	}
	pages = (uint32_t)((bytes + 4095) / 4096);
	entries = room / 4096;
	lck_mtx_lock(&hakios_smmu_lock);
	if (!rpc_space.on || rpc_space.tables == 0) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return 0;
	}
	third = (uint64_t *)(rpc_space.tables + 8192) + at / 4096;
	for (uint32_t p = 0; p < entries; p++) {
		third[p] = p < pages ? kvtophys(memory + 4096ul * p) | RPC_PTE : 0;
	}
	for (vm_offset_t line = (vm_offset_t)third & ~63ul; line < (vm_offset_t)&third[entries]; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	synced = rpc_tlb_sync();
	lck_mtx_unlock(&hakios_smmu_lock);
	return synced && pages != 0 ? (RPC_ADDRESSES + at) | RPC_STREAM_BITS : 0;
}

uint64_t
hakios_cdsp_map_fixed(unsigned n, vm_offset_t memory, uint64_t bytes)
{
	return bytes == 0 ? 0 : fixed_write(n, memory, bytes);
}

void
hakios_cdsp_unmap_fixed(unsigned n)
{
	(void)fixed_write(n, 0, 0);
}

/* What the SMMU refused the DSP, said (the context's fault status and address, the SMMU's global one). */
static uint32_t smmu_faults;

static void
rpc_space_faults(void)
{
	uint32_t status = rd(apps_smmu_context.base + SMMU_CB_FSR), global = rd(apps_smmu.base + SMMU_SGFSR);

	if ((status & SMMU_FSR_ALL) != 0 || global != 0) {
		smmu_faults++;
		printf("cdsp: rpc: THE SMMU HAS REFUSED THE DSP A REQUEST: context %u: status %#x, address %#llx, syndrome %#x; the "
		    "SMMU as a whole: status %#x, stream %#x\n", rpc_space.context, status, (uint64_t)rd(apps_smmu_context.base +
		    SMMU_CB_FAR + 4) << 32 | rd(apps_smmu_context.base + SMMU_CB_FAR), rd(apps_smmu_context.base + SMMU_CB_FSYNR0),
		    global, rd(apps_smmu.base + SMMU_SGFSYNR1));
	}
}

/* After the DSP is down: the stream and the context as they were found, and what the SMMU refused said. */
static void
rpc_space_release(void)
{
	uint32_t s2cr;

	lck_mtx_lock(&hakios_smmu_lock);
	if (rpc_space.on) {
		rpc_space_faults();
		printf("cdsp: rpc: the stream and context %u of the SMMU are put back as they were found\n", rpc_space.context);
		s2cr = rd(apps_smmu.base + SMMU_S2CR(rpc_space.match));
		put(&apps_smmu, "s2cr (blocked while it is restored)", SMMU_S2CR(rpc_space.match), (s2cr & ~0x300ffu) | 2u << 16 |
		    rpc_space.context);
		rpc_context_restore();
		rpc_space.on = false;
	}
	rpc_space.found = rpc_space.reclaimed = false;
	rpc_space.given = 0;
	lck_mtx_unlock(&hakios_smmu_lock);
}

/*
 * TrustZone did not shut the DSP down: its stream is made to fault (S2CR type 2) instead of reaching memory through
 * our tables -- the memory stays ours for good, the context stays as it is. Without the lock on a panic's way back
 * (one processor, interrupts off).
 */
static void
rpc_space_block(void)
{
	if (!leaving) {
		lck_mtx_lock(&hakios_smmu_lock);
	}
	if (rpc_space.on && rpc_space.match != ~0u) {
		uint32_t s2cr = rd(apps_smmu.base + SMMU_S2CR(rpc_space.match));

		wr(apps_smmu.base + SMMU_S2CR(rpc_space.match), (s2cr & ~0x300ffu) | 2u << 16 | rpc_space.context);
		printf("cdsp: rpc: the DSP's stream is blocked: s2cr %u = %#x\n", rpc_space.match, rd(apps_smmu.base +
		    SMMU_S2CR(rpc_space.match)));
	}
	if (!leaving) {
		lck_mtx_unlock(&hakios_smmu_lock);
	}
}

/* -- calls to the DSP (fastrpc.c: fastrpc_get_args(), fastrpc_invoke_send(), fastrpc_put_args()) -- */

struct rpc_message {                    /* struct fastrpc_msg */
	int32_t pid, tid;
	uint64_t context;
	uint32_t handle, scalars;
	uint64_t address, size;
};
struct rpc_answer {                     /* struct fastrpc_invoke_rsp */
	uint64_t context;
	int32_t result;
} __attribute__((packed));
struct rpc_remote_buf { uint64_t pv, length; };
struct rpc_invoke_buf { uint32_t num, page_index; };
struct rpc_page { uint64_t address, size; };
struct rpc_arg {
	void *data;                     /* an input's bytes are taken from here, an output's put here; a mapped one's: ours */
	uint32_t length;
	uint64_t mapped;                /* not 0: the buffer is mapped already (rpc_memory()), at this address to the DSP */
	/*
	 * (P6.4) a mapped input the processors never wrote -- the camera's frame, written by the IFE, only read here: no
	 * cache upkeep for it, which over 15 MB is 0.4-1.7 ms a call (the lines a read() brought in are clean)
	 */
	bool untouched;
};

/*
 * Memory the DSP can reach: allocated and mapped into the window once, given back only once TrustZone has shut the
 * DSP down (dsp_shutdown(): rpc_heap_free()) -- an answer that comes after a call was given up may still be written
 * into it. The slots' buffers, the new process's memory, check 6's buffers, what the DSP asks for (apps_mem).
 */
#define RPC_MEMORIES            32
static struct {
	vm_offset_t memory;
	uint32_t bytes;
	uint64_t address;
} rpc_memories[RPC_MEMORIES];

/* The same with the DSP's view of it mapped with `attributes` (RPC_PTE, or RPC_PTE_CACHED for cdsp_cached=1), aligned
 * to its size if `align_it` (cdsp_map_align's ALIGN_*). */
static void *
rpc_memory_mapped(uint32_t bytes, uint64_t *address, uint64_t attributes, bool align_it)
{
	vm_offset_t memory = 0;
	unsigned slot;

	bytes = (bytes + PAGE_SIZE - 1) & ~(uint32_t)(PAGE_SIZE - 1);
	if (bytes == 0 || kmem_alloc(kernel_map, &memory, bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		return NULL;
	}
	/* (the run's thread and the listener's -- apps_mem -- both come here: the table under the SMMU's lock too) */
	lck_mtx_lock(&hakios_smmu_lock);
	for (slot = 0; slot < RPC_MEMORIES && rpc_memories[slot].memory != 0; slot++) {
	}
	*address = slot < RPC_MEMORIES ? rpc_space_map(memory, bytes, attributes, align_it) : 0;
	if (*address != 0) {
		rpc_memories[slot].memory = memory;
		rpc_memories[slot].bytes = bytes;
		rpc_memories[slot].address = *address;
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	if (*address == 0) {
		kmem_free(kernel_map, memory, bytes);
		return NULL;
	}
	return (void *)memory;
}

static void *
rpc_memory(uint32_t bytes, uint64_t *address)
{
	return rpc_memory_mapped(bytes, address, RPC_PTE, ALIGN_ALL);
}

/*
 * (12-12) What apps_mem handed out for the process's heap (ADD_PAGES), kept for a look at it when remotectl open fails
 * (rpc_open_failed_look()): the loader's copy of our skel should be in it. Under hakios_smmu_lock; the memory itself
 * stays until rpc_heap_free().
 */
#define RPC_ADDED               8
static struct {
	vm_offset_t memory;
	uint32_t bytes, rflags;
	uint64_t address, theirs;
} rpc_added[RPC_ADDED];
static uint32_t rpc_added_n;
static vm_offset_t rpc_init_block;      /* the process's own memory (INIT_CREATE), looked at too */
static uint64_t rpc_init_at;

/* -- calls to the DSP (fastrpc.c: fastrpc_get_args(), fastrpc_invoke_send(), fastrpc_put_args()) -- */

static LCK_MTX_DECLARE(rpc_lock_main, &cdsp_lock_group);
static LCK_MTX_DECLARE(rpc_lock_listener, &cdsp_lock_group);
static LCK_MTX_DECLARE(rpc_lock_camera, &cdsp_lock_group);
static struct rpc_slot {
	lck_mtx_t *lock;                /* one call at a time in a slot */
	vm_offset_t buffer;             /* where a call's arguments are put */
	uint32_t bytes;
	uint64_t address;               /* the DSP's address for it */
	volatile uint64_t waiting_for;  /* the context of the call that waits for its answer */
	volatile bool answered;
	volatile bool poisoned;         /* a call given up: the DSP may still write its buffer -- no more calls in it */
	volatile int32_t result;
	uint32_t serial;
} rpc_slots[RPC_SLOTS] = {
	[RPC_SLOT_MAIN] = { .lock = &rpc_lock_main },
	[RPC_SLOT_LISTENER] = { .lock = &rpc_lock_listener },
	[RPC_SLOT_CAMERA] = { .lock = &rpc_lock_camera },       /* (its buffer only with camera_dsp=1 / cdsp_selftest) */
};
static volatile bool rpc_gone;
static uint32_t rpc_strays;
static struct {
	uint32_t calls, served, failed, unknown;
} rpc_count;

/* An answer from the DSP (the link's thread, or a caller looking for its own: link_look()). */
static void
rpc_input(const uint8_t *data, uint32_t length)
{
	struct rpc_answer answer;

	if (length < sizeof(answer)) {
		printf("cdsp: rpc: %u bytes on the channel, too few for an answer\n", length);
		return;
	}
	memcpy(&answer, data, sizeof(answer));
	/* (fastrpc.c matches the context's ctxid bits only: here bits 4-11, the slot in bits 4-5, rpc_call()'s serial above) */
	for (unsigned s = 0; s < RPC_SLOTS; s++) {
		struct rpc_slot *slot = &rpc_slots[s];

		if (slot->waiting_for != 0 && (answer.context & 0xff0) == (slot->waiting_for & 0xff0) && !slot->answered) {
			slot->result = answer.result;
			__asm__ volatile ("dmb ish" ::: "memory");
			slot->answered = true;
			thread_wakeup((event_t)(uintptr_t)&slot->answered);
			return;
		}
	}
	if (rpc_strays++ < 8) {
		printf("cdsp: rpc: an answer for context %#llx (%d), which no call waits for\n", answer.context, answer.result);
	}
}

/* No more answers: the DSP is going (link_stop()); a call that waits gives up. */
static void
rpc_end(void)
{
	rpc_gone = true;
	for (unsigned s = 0; s < RPC_SLOTS; s++) {
		thread_wakeup((event_t)(uintptr_t)&rpc_slots[s].answered);
	}
}

static void
rpc_clean(vm_offset_t from, uint32_t bytes)
{
	for (vm_offset_t line = from & ~63ul; line < from + bytes; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));        /* the DSP reads memory, not our caches */
	}
	__asm__ volatile ("dsb sy");
}

static void
rpc_discard(vm_offset_t from, uint32_t bytes)
{
	for (vm_offset_t line = from & ~63ul; line < from + bytes; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));       /* what the DSP wrote, not what our caches kept */
	}
	__asm__ volatile ("dsb sy");
}

/*
 * The FastRPC channel's answers taken out of GLINK by the caller itself while it waits (the link's thread looks every
 * millisecond at best): the round trips check 4 measures are the DSP's, not our polling's.
 */
static void
link_look(void)
{
	struct glink_channel *channel = &glink.channel[CHANNEL_FASTRPC];

	for (;;) {
		struct glink_packet *packet;

		lck_mtx_lock(&glink_lock);
		glink_pump();
		if ((packet = channel->first) != NULL) {
			channel->first = packet->next;
			channel->last = channel->first == NULL ? NULL : channel->last;
		}
		lck_mtx_unlock(&glink_lock);
		if (packet == NULL) {
			return;
		}
		rpc_input(packet->data, packet->length);
		kfree_data(packet, sizeof(*packet) + packet->length);
	}
}

/*
 * Until the call in `slot` is answered, the DSP goes, or `timeout_ms` (0: no end) is over. True: answered. block: a
 * call known to be long (the camera's, P6.4) waits blocked from the start -- looked at every millisecond -- instead
 * of looking every ~20 us for its first 3 ms.
 */
static bool
rpc_wait(struct rpc_slot *slot, uint32_t timeout_ms, bool block)
{
	uint64_t began = now_us();

	while (!slot->answered && !rpc_gone) {
		uint64_t waited = now_us() - began;

		if (timeout_ms != 0 && waited >= timeout_ms * 1000ull) {
			break;
		}
		if (waited < 3000 && timeout_ms != 0 && !block) {
			link_look();            /* (the first 3 ms: looked at every ~20 us by the caller itself) */
			if (!slot->answered) {
				sleep_us(20);
			}
			continue;
		}
		link_look();
		assert_wait_timeout((event_t)(uintptr_t)&slot->answered, THREAD_UNINT, timeout_ms != 0 ? 1 : 200, NSEC_PER_MSEC);
		if (slot->answered || rpc_gone) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			break;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	return slot->answered;
}

/*
 * One call: method and buffers in `scalars`, the inputs first in `args`, then the outputs; a buffer with `mapped` set
 * is not copied, only its place told. kernel: one of the driver's own (INIT_CREATE, INIT_MMAP, INIT_RELEASE), with
 * process 0, as fastrpc.c makes them; the rest are the process's (RPC_PID). Every call is to our user process
 * (context bits 0-3: USER_PD). Returns an errno for the call not made or not answered (ETIMEDOUT: given up after
 * timeout_ms, and the slot is not used again); the DSP's result in *result.
 */
static uint32_t rpc_call_ms = 5000;     /* cdsp_call_ms= */
static uint32_t rpc_vadsp32;            /* cdsp_vadsp32=1: apps_mem gives the DSP the low 32 bits of its address (before 12-10) */
/*
 * (12-12) What Android's side does where ours differs -- check 4 fails under this kernel (remotectl open -> -1 once the
 * loader has read our skel, after the DSP asked apps_mem for 16 KB and 80 KB more), and the SAME skel opens, answers
 * INFO and adds 4096 bytes right under Android on this phone (dsp/android/hkdsp_fastrpc_test.c, 12-12 05:08):
 *   cdsp_initmem_mb=N  the new process's memory, N MB (1..16; default 4, Linux's ALIGN(max(2 MB, 4 x the shell), 1 MB)).
 *                      Android's adsprpc.c gives an unsigned process 2 MB more "because of the additional static heap
 *                      initialized within the process": ALIGN(max(3 MB + 2 MB, 4 x the shell), 1 MB) = 5 MB here.
 *   cdsp_vapps=1       apps_mem's answer to ADD_PAGES (rflags 0x1000) carries our address of the pages as vapps, as
 *                      Android's apps_mem does (its buffer's address there); 0 until now.
 */
static uint32_t rpc_init_memory = RPC_INIT_MEMORY;
static uint32_t rpc_vapps_ours;

static int
rpc_call_ex(unsigned which, uint32_t handle, uint32_t scalars, struct rpc_arg *args, bool kernel, uint32_t timeout_ms,
    bool block, int32_t *result)
{
	struct rpc_slot *slot = &rpc_slots[which];
	unsigned n = RPC_INBUFS(scalars) + RPC_OUTBUFS(scalars), in = RPC_INBUFS(scalars);
	uint32_t meta = (uint32_t)(sizeof(struct rpc_remote_buf) + sizeof(struct rpc_invoke_buf) + sizeof(struct rpc_page)) * n +
	    8 * 16 + 4 * 64;            /* (fastrpc_get_meta_size(): FASTRPC_MAX_FDLIST, FASTRPC_MAX_CRCLIST) */
	uint32_t at = meta, offset[RPC_ARGS_MAX];
	struct rpc_remote_buf *remote;
	struct rpc_invoke_buf *list;
	struct rpc_page *pages;
	struct rpc_message message;
	int error;

	if (n > RPC_ARGS_MAX || which >= RPC_SLOTS) {
		return EINVAL;
	}
	for (unsigned i = 0; i < n; i++) {
		offset[i] = 0;
		if (args[i].mapped != 0) {
			continue;
		}
		if (args[i].length != 0) {
			at = (at + RPC_ALIGN - 1) & ~(RPC_ALIGN - 1);
		}
		offset[i] = at;
		at += args[i].length;
	}
	lck_mtx_lock(slot->lock);
	if (rpc_gone || slot->poisoned || slot->buffer == 0) {
		lck_mtx_unlock(slot->lock);
		return ENOTCONN;
	}
	if (at > slot->bytes) {
		lck_mtx_unlock(slot->lock);
		printf("cdsp: rpc: a call of %u bytes, more than the %u slot %u has room for\n", at, slot->bytes, which);
		return E2BIG;
	}
	remote = (struct rpc_remote_buf *)slot->buffer;
	list = (struct rpc_invoke_buf *)(remote + n);
	pages = (struct rpc_page *)(list + n);
	bzero((void *)slot->buffer, meta);
	for (unsigned i = 0; i < n; i++) {
		uint64_t place = args[i].mapped != 0 ? args[i].mapped : slot->address + offset[i];
		uint64_t first = place & ~0xfffull, last = (place + (args[i].length ? args[i].length - 1 : 0)) & ~0xfffull;

		/* (fastrpc.c: pv is the caller's address; only its offset in its page counts to the DSP, the same as place's) */
		remote[i].pv = args[i].mapped != 0 ? (uint64_t)(uintptr_t)args[i].data : slot->buffer + offset[i];
		remote[i].length = args[i].length;
		list[i].num = args[i].length ? 1 : 0;
		list[i].page_index = i;
		if (args[i].length != 0) {
			pages[i].address = first;
			pages[i].size = last - first + 4096;
			if (args[i].mapped != 0 && !args[i].untouched) {
				rpc_discard((vm_offset_t)args[i].data, args[i].length);    /* (in: written out; out: nothing of ours to fall on it) */
			} else if (args[i].mapped == 0 && i < in) {
				memcpy((void *)(slot->buffer + offset[i]), args[i].data, args[i].length);
			}
		}
	}
	rpc_clean(slot->buffer, at);
	bzero(&message, sizeof(message));
	message.pid = kernel ? 0 : RPC_PID;
	message.tid = RPC_PID + 1 + (int32_t)which;     /* (a thread of ours per slot: the DSP serves each on its own) */
	slot->serial = slot->serial % 63 + 1;
	message.context = (uint64_t)(slot->serial << 2 | which) << 4 | RPC_USER_PD;
	message.handle = handle;
	message.scalars = scalars;
	message.address = n ? slot->address : 0;
	message.size = n ? (at + 4095) & ~4095u : 0;
	slot->answered = false;
	slot->waiting_for = message.context;
	rpc_count.calls++;
	error = glink_send(&glink.channel[CHANNEL_FASTRPC], &message, sizeof(message));
	if (error == 0 && !rpc_wait(slot, timeout_ms, block)) {
		error = rpc_gone ? ENOTCONN : ETIMEDOUT;
		if (error == ETIMEDOUT) {
			slot->poisoned = true;
			printf("cdsp: rpc: handle %u, scalars %#x: NO ANSWER in %u ms; slot %u is not used again\n", handle, scalars,
			    timeout_ms, which);
		}
	}
	slot->waiting_for = 0;
	if (error == 0) {
		*result = slot->result;
		rpc_discard(slot->buffer, at);
		for (unsigned i = in; i < n; i++) {
			uint32_t length = remote[i].length < args[i].length ? (uint32_t)remote[i].length : args[i].length;

			if (args[i].mapped != 0) {
				rpc_discard((vm_offset_t)args[i].data, args[i].length);
				continue;
			}
			memcpy(args[i].data, (void *)(slot->buffer + offset[i]), length);
			if (length < args[i].length) {
				bzero((uint8_t *)args[i].data + length, args[i].length - length);
			}
		}
	}
	lck_mtx_unlock(slot->lock);
	return error;
}

static int
rpc_call(unsigned which, uint32_t handle, uint32_t scalars, struct rpc_arg *args, bool kernel, uint32_t timeout_ms,
    int32_t *result)
{
	return rpc_call_ex(which, handle, scalars, args, kernel, timeout_ms, false, result);
}

/* -- the files the DSP reads: fw/cdsp/ (our skel; the shell's loader asks for it by name) -- */

/*
 * The shape of the upstream HakiOS kernel's file service (drivers/board/fastrpc.c, vcvkk): files read whole, from
 * the RAM disks, by a name of the DSP's; here only names of fw/cdsp/ itself -- whatever directory the DSP puts in
 * front (fopen_with_env's search path is ours to choose: ADSP_LIBRARY_PATH = fw/cdsp), only the last part counts, so
 * nothing outside fw/cdsp can be named. Read only; a file opened to be written takes what is written and drops it.
 */
#define RPC_FILES               16

static struct rpc_file {
	bool used;
	bool sink;                      /* opened to be written: what is written is taken and dropped (nothing changes) */
	bool ours;                      /* data is memory of ours (from the root), given back on close */
	const uint8_t *data;
	uint64_t size, offset;
	char name[64];
} rpc_files[RPC_FILES];

/*
 * cdsp_fd100=1 (12-12): the DSP sees our file numbers + 100, as quic/fastrpc's apps_std hands them out (APPS_FD_BASE);
 * ours start at 0 otherwise. Every apps_std call that gives or takes one goes through these two.
 */
static uint32_t rpc_fd_base;

static uint32_t
rpc_fd_theirs(int fd)
{
	return (uint32_t)fd + rpc_fd_base;
}

/* Ours for the DSP's number: RPC_FILES (no such file) for one below the base. */
static uint32_t
rpc_fd_ours(uint32_t theirs)
{
	return theirs >= rpc_fd_base ? theirs - rpc_fd_base : RPC_FILES;
}

/* The last part of the DSP's name for a file, if it is a plain file name. */
static bool
rpc_base_name(const char *theirs, char *ours, size_t room)
{
	const char *base = theirs;

	for (const char *p = theirs; *p != 0; p++) {
		if (*p == '/') {
			base = p + 1;
		}
	}
	if (base[0] == 0 || strcmp(base, ".") == 0 || strcmp(base, "..") == 0 || strlen(base) >= room) {
		return false;
	}
	strlcpy(ours, base, room);
	return true;
}

static int
rpc_file_new(void)
{
	for (int i = 0; i < RPC_FILES; i++) {
		if (!rpc_files[i].used) {
			bzero(&rpc_files[i], sizeof(rpc_files[i]));
			rpc_files[i].used = true;
			return i;
		}
	}
	return -1;
}

static void
rpc_file_close(uint32_t fd)
{
	if (fd < RPC_FILES && rpc_files[fd].used) {
		if (rpc_files[fd].ours && rpc_files[fd].data != NULL) {
			void *data = (void *)(uintptr_t)rpc_files[fd].data;

			kfree_data(data, rpc_files[fd].size);
		}
		bzero(&rpc_files[fd], sizeof(rpc_files[fd]));
	}
}

/* A file of fw/cdsp/ opened for the DSP: its number, or -1. */
static int
rpc_open_file(const char *theirs)
{
	char name[64];
	uint64_t size = 0;
	bool ours = false;
	const uint8_t *data;
	int fd;

	if (!rpc_base_name(theirs, name, sizeof(name)) || (data = cdsp_file(name, &size, &ours)) == NULL) {
		return -1;
	}
	if ((fd = rpc_file_new()) < 0) {
		if (ours) {
			void *mine = (void *)(uintptr_t)data;

			kfree_data(mine, size);
		}
		return -1;
	}
	rpc_files[fd].data = data;
	rpc_files[fd].size = size;
	rpc_files[fd].ours = ours;
	strlcpy(rpc_files[fd].name, name, sizeof(rpc_files[fd].name));
	return fd;
}

static int
rpc_read(struct rpc_file *file, uint8_t *to, uint32_t bytes, uint32_t *got)
{
	*got = 0;
	if (file->data == NULL || file->offset >= file->size || bytes == 0) {
		return 0;
	}
	if (bytes > file->size - file->offset) {
		bytes = (uint32_t)(file->size - file->offset);
	}
	memcpy(to, file->data + file->offset, bytes);
	file->offset += bytes;
	*got = bytes;
	return 0;
}

/* -- the reverse calls: what the DSP asks, answered (hexagonrpcd's localctl.c, apps_std.c, apps_mem.c) -- */

struct rpc_in {
	const uint8_t *data;
	uint32_t length;
};
struct rpc_out {
	uint8_t *data;
	uint32_t length;
};

static uint8_t *rpc_out_space;          /* RPC_REPLY_BYTES: the outputs of the call being answered (the listener's) */
static uint32_t rpc_out_used;

static uint8_t *
rpc_out_take(struct rpc_out *out, uint32_t length)
{
	if (rpc_out_space == NULL || rpc_out_used + length > RPC_REPLY_BYTES) {
		out->data = NULL;
		out->length = 0;
		return NULL;
	}
	out->data = rpc_out_space + rpc_out_used;
	out->length = length;
	bzero(out->data, length);
	rpc_out_used += (length + 7) & ~7u;
	return out->data;
}

static uint32_t
rpc_word(const struct rpc_in *in, unsigned index)
{
	uint32_t word = 0;

	if (in->length >= 4 * (index + 1)) {
		memcpy(&word, in->data + 4 * index, 4);
	}
	return word;
}

/* A string the DSP sent (with its 0 at the end), or NULL. */
static const char *
rpc_string(const struct rpc_in *in)
{
	return in->length > 0 && in->data[in->length - 1] == 0 ? (const char *)in->data : NULL;
}

static uint32_t rpc_lines;

static void
rpc_note(const char *format, ...) __printflike(1, 2);

static void
rpc_note(const char *format, ...)
{
	char line[300];
	va_list list;

	if (rpc_lines++ >= 900) {
		return;                 /* (the first 900 are what tells how it went) */
	}
	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("cdsp: rpc: %s\n", line);
}

/*
 * -- the DSP's own words (cdsp_msgd=1): what the shell and the code it runs say by FARF / HAP_debug, which otherwise
 * goes nowhere -- a failure on the DSP's side explains itself (work/notes/cdsp-adspmsgd.md) --
 *
 * The phone's fastrpc_shell_unsigned_3 has adspmsgd built in, as Android's libadsprpc drives it (quic/fastrpc
 * src/adspmsgd.c, BSD-3; read for the protocol, and the shell's own code disassembled for what it does):
 *   - adspmsgd_adsp1 is the shell's constant handle 5 (mod_table_register_const_handle1(5, 5, "adspmsgd_adsp1", ...));
 *     its method 4, init3(heapid, ion_flags, filter, buf_size, rout buff_addr), asks OUR apps_mem for buf_size bytes
 *     -- request_map64 with rflags 0: a plain map of our pages into the process, not pages for its heap -- and from
 *     then on its HAP_debug hook writes every message of a level whose bit is set in the filter into that memory:
 *     "file:line:0xPID:PID: text" with its 0, at most 512 bytes, the ring's last 4 bytes the DSP's index (where its
 *     next message goes), its caches cleaned after each. init3 answers with apps_mem's vapps: the address WE gave.
 *   - Android reads from its own index up to the DSP's (method 5, wait, blocks until there is something): here a
 *     thread of ours looks every MSGD_LOOK_MS instead -- no call of the DSP's held, nothing to give up.
 *   - adsp_current_process1, constant handle 4, method 4 set_logging_params(mask, files): the RUNTIME_ levels
 *     (HAP_setFARFRuntimeLoggingParams; this shell refuses a mask above 0x1f).
 * The older way (init / init2: the DSP calls adspmsgd_apps_log of ours, 256-byte records) is not used: init3 is what
 * Android tries first, and this shell has it.
 */
#define MSGD_RING_BYTES         (64u << 10)     /* the ring the DSP writes (Android's adspmsgd.c asks for 256 KB) */
#define MSGD_FILTER             0x1f001fu       /* HAP levels 0-4 (FARF LOW .. FATAL) and 16-20 (the RPC ones): Android's */
#define MSGD_RUNTIME_LEVELS     0x1fu           /* RUNTIME_LOW .. RUNTIME_FATAL */
#define MSGD_LINE               512u            /* the shell's hook writes at most this much of a message, its 0 included */
#define MSGD_SHOWN              240u            /* what of a message is said */
#define MSGD_PER_SECOND         25u             /* messages said a second at most (the rest counted) */
#define MSGD_MOST               600u            /* and in all, in one run */
#define MSGD_LOOK_MS            20u
#define MSGD_PATIENCE           25u             /* looks a reserved message may stay unwritten before it is skipped */

static uint32_t msgd_filter;                    /* cdsp_msgd=: 0 (the default) none of this; 1 MSGD_FILTER; else the filter */
static volatile bool msgd_asking;               /* our init3 is in flight: apps_mem's one request with rflags 0 is the ring */
static LCK_MTX_DECLARE(msgd_lock, &cdsp_lock_group);
static struct {
	uint8_t *ring;                  /* our address for it; NULL: nothing to read (none, or no longer) */
	uint32_t bytes;                 /* all of it, the DSP's index word (the last 4 bytes) included */
	uint64_t at, theirs;            /* where the SMMU has it for the DSP; INIT_MMAP's answer (the DSP's address for it) */
	uint32_t read;                  /* where our next look begins */
	uint32_t seen, said, dropped, waits, skipped;
	uint32_t in_second;
	uint64_t second;                /* when the current second of MSGD_PER_SECOND began */
	bool bad_index;
	volatile bool stop, running;
} msgd;

/* One message of the DSP's, said: control characters as dots, its end trimmed, MSGD_SHOWN at most, rate-limited. */
static void
msgd_say(char *text, uint32_t length)
{
	uint64_t now = now_us();

	msgd.seen++;
	while (length > 0 && (text[length - 1] == '\n' || text[length - 1] == '\r' || text[length - 1] == ' ')) {
		text[--length] = 0;
	}
	for (uint32_t i = 0; i < length; i++) {
		if ((uint8_t)text[i] < 0x20 || (uint8_t)text[i] > 0x7e) {
			text[i] = '.';
		}
	}
	if (now - msgd.second >= 1000000) {
		if (msgd.in_second > MSGD_PER_SECOND) {
			tell("cdsp: dsp says: (%u more in that second, not said)\n", msgd.in_second - MSGD_PER_SECOND);
		}
		msgd.second = now;
		msgd.in_second = 0;
	}
	if (++msgd.in_second > MSGD_PER_SECOND || msgd.said >= MSGD_MOST) {
		msgd.dropped++;
		return;
	}
	msgd.said++;
	tell("cdsp: dsp says: %.*s%s\n", (int)(length < MSGD_SHOWN ? length : MSGD_SHOWN), text, length > MSGD_SHOWN ? " ..." : "");
}

/*
 * What the DSP has put into the ring since the last look, said (under msgd_lock). As Android's readMessage(): the 0s
 * between messages skipped, each message up to its 0. The DSP moves its index first and writes after: a message that
 * is not all there yet waits for the next look (MSGD_PATIENCE looks, then it is skipped).
 */
static void
msgd_drain(void)
{
	uint32_t size, end;

	if (msgd.ring == NULL || msgd.bytes <= 4 + MSGD_LINE) {
		return;
	}
	size = msgd.bytes - 4;
	rpc_discard((vm_offset_t)msgd.ring + size, 4);
	end = *(volatile uint32_t *)(void *)(msgd.ring + size);
	if (end >= size) {
		if (!msgd.bad_index) {
			msgd.bad_index = true;
			printf("cdsp: dsp log: the DSP's index %u is outside its ring of %u bytes: not read until it is inside\n", end,
			    size);
		}
		return;
	}
	if (end == msgd.read) {
		msgd.waits = 0;
		return;
	}
	rpc_discard((vm_offset_t)msgd.ring, size);
	while (msgd.read != end) {
		char line[MSGD_LINE + 1];
		uint32_t at = msgd.read, n = 0;
		bool whole = false;

		while (at != end && msgd.ring[at] == 0) {
			at = at + 1 == size ? 0 : at + 1;
		}
		while (at != end && n < MSGD_LINE) {
			char c = (char)msgd.ring[at];

			at = at + 1 == size ? 0 : at + 1;
			if (c == 0) {
				whole = true;
				break;
			}
			line[n++] = c;
		}
		if (!whole && n < MSGD_LINE) {
			if (++msgd.waits < MSGD_PATIENCE) {
				return;         /* (reserved, not written yet: the next look) */
			}
			msgd.skipped += (end + size - msgd.read) % size;
			msgd.read = end;
			msgd.waits = 0;
			return;
		}
		line[n] = 0;
		msgd.read = at;
		msgd.waits = 0;
		if (n != 0) {
			msgd_say(line, n);
		}
	}
}

/* The thread that looks into the ring (cdsp_msgd=1), until msgd_stop(). */
static void
msgd_reader(__unused void *parameter, __unused wait_result_t wait)
{
	for (;;) {
		lck_mtx_lock(&msgd_lock);
		if (msgd.stop || msgd.ring == NULL) {
			lck_mtx_unlock(&msgd_lock);
			break;
		}
		msgd_drain();
		lck_mtx_unlock(&msgd_lock);
		sleep_ms(MSGD_LOOK_MS);
	}
	msgd.running = false;
	thread_terminate(current_thread());
}

/*
 * The last look, and no more (the reader ends): before the DSP's memory is given back (rpc_heap_free()), and at the
 * run's end whether TrustZone shut the DSP down or not. Any number of times; says its sums the first time.
 */
static void
msgd_stop(void)
{
	bool had;

	if (msgd_filter == 0) {
		return;
	}
	lck_mtx_lock(&msgd_lock);
	msgd.stop = true;
	had = msgd.ring != NULL;
	msgd_drain();
	msgd.ring = NULL;
	lck_mtx_unlock(&msgd_lock);
	for (unsigned ms = 0; ms < 1000 && msgd.running; ms++) {
		sleep_ms(1);
	}
	if (had) {
		tell("cdsp: dsp log: %u messages from the DSP, %u said, %u not (more than %u a second or %u in all); %u bytes "
		    "reserved but never written, skipped\n", msgd.seen, msgd.said, msgd.dropped, MSGD_PER_SECOND, MSGD_MOST,
		    msgd.skipped);
	}
}

/*
 * cdsp_msgd=1, once our process and its listener are there (step 11): init3 on handle 5 -- the DSP asks our apps_mem
 * for the ring meanwhile (rpc_serve(): rflags 0 while msgd_asking) -- then the RUNTIME_ levels on handle 4, then the
 * reader. Each call has rpc_call_ms; none of it is a reason for a check to fail.
 */
static void
msgd_start(void)
{
	struct {
		int32_t heapid;
		uint32_t ion_flags, filter, pad;
		uint64_t bytes;
	} in0 = { 0, RPCMEM_HEAP_DEFAULT, msgd_filter, 0, MSGD_RING_BYTES };
	struct {
		uint16_t mask, pad;
		uint32_t files;
	} levels = { MSGD_RUNTIME_LEVELS, 0, 0 };
	uint64_t vapps = 0;
	struct rpc_arg args[2] = { { &in0, sizeof(in0), 0 }, { &vapps, sizeof(vapps), 0 } };
	struct rpc_arg level_args[2] = { { &levels, sizeof(levels), 0 }, { NULL, 0, 0 } };
	int32_t result = -1;
	thread_t thread;
	bool ours;
	int error;

	if (msgd_filter == 0) {
		return;
	}
	lck_mtx_lock(&msgd_lock);
	bzero(&msgd, sizeof(msgd));
	lck_mtx_unlock(&msgd_lock);
	msgd_asking = true;
	error = rpc_call(RPC_SLOT_MAIN, RPC_MSGD_HANDLE, RPC_SCALARS(4, 1, 1), args, false, rpc_call_ms, &result);
	msgd_asking = false;
	lck_mtx_lock(&msgd_lock);
	ours = error == 0 && result == 0 && msgd.ring != NULL && vapps == (uint64_t)(uintptr_t)msgd.ring;
	if (!ours) {
		msgd.ring = NULL;       /* (whatever was mapped stays in rpc_memories until the DSP is shut down) */
	}
	lck_mtx_unlock(&msgd_lock);
	tell("cdsp: dsp log: adspmsgd_adsp1 init3 (handle %u, filter %#x, %u KB): %d (%#x)%s, buffer %#llx: %s\n", RPC_MSGD_HANDLE,
	    msgd_filter, MSGD_RING_BYTES >> 10, error != 0 ? -error : result, (uint32_t)result, error != 0 ?
	    " -- the call itself failed (errno)" : "", vapps, ours ? "the ring apps_mem gave, the DSP's words follow (\"dsp says\")" :
	    error == 0 && result == 0 && vapps == 0 ? "NO RING (one made before?), its words do not reach us" :
	    "NOT THE RING apps_mem gave, its words do not reach us");
	if (!ours) {
		return;
	}
	printf("cdsp: dsp log: the ring: ours at %p, at %#llx for the DSP, its own address %#llx\n", (void *)msgd.ring, msgd.at,
	    msgd.theirs);
	result = -1;
	error = rpc_call(RPC_SLOT_MAIN, RPC_PROCESS_HANDLE, RPC_SCALARS(4, 2, 0), level_args, false, rpc_call_ms, &result);
	tell("cdsp: dsp log: RUNTIME_ levels %#x on (adsp_current_process1 set_logging_params, handle %u): %d (%#x)\n",
	    MSGD_RUNTIME_LEVELS, RPC_PROCESS_HANDLE, error != 0 ? -error : result, (uint32_t)result);
	msgd.running = true;
	if (kernel_thread_start(msgd_reader, NULL, &thread) != KERN_SUCCESS) {
		msgd.running = false;
		printf("cdsp: dsp log: no thread for the reader: the ring is read only at the end\n");
		return;
	}
	thread_set_thread_name(thread, "cdsp:msgd");
	thread_deallocate(thread);
}

/*
 * Everything the DSP could reach given back (rpc_memories: the slots' buffers, the process's memory, check 6's,
 * apps_mem's) -- called by dsp_shutdown() only once TrustZone has shut the DSP down and the SMMU is as it was.
 */
static void
rpc_heap_free(void)
{
	msgd_stop();                    /* (the ring's last words read, and no more looks into it) */
	/* (each slot's lock taken first: a call still in it -- one that rpc_end() is ending -- is out before its buffer goes) */
	for (unsigned s = 0; s < RPC_SLOTS; s++) {
		lck_mtx_lock(rpc_slots[s].lock);
		rpc_slots[s].buffer = 0;
		rpc_slots[s].address = 0;
		rpc_slots[s].bytes = 0;
		lck_mtx_unlock(rpc_slots[s].lock);
	}
	lck_mtx_lock(&hakios_smmu_lock);
	rpc_added_n = 0;
	rpc_init_block = 0;
	lck_mtx_unlock(&hakios_smmu_lock);
	for (unsigned i = 0; i < RPC_MEMORIES; i++) {
		if (rpc_memories[i].memory != 0) {
			kmem_free(kernel_map, rpc_memories[i].memory, rpc_memories[i].bytes);
		}
	}
	bzero(rpc_memories, sizeof(rpc_memories));
}

/*
 * One reverse call: handle 0 is ours to open others with (remotectl), 1 apps_std (files), 2 apps_mem (memory) --
 * the methods hakios.slpi.c answers on this phone, the directory ones left out (the shell's loader opens our skel by
 * name). Fills outs (as many as the call has output buffers, each of the size the DSP expects) and gives the result.
 */
static uint32_t
rpc_serve(uint32_t handle, uint32_t scalars, const struct rpc_in *ins, struct rpc_out *outs)
{
	uint32_t method = RPC_METHOD(scalars), n_in = RPC_INBUFS(scalars), n_out = RPC_OUTBUFS(scalars);
	struct rpc_in first = n_in > 0 ? ins[0] : (struct rpc_in){ NULL, 0 };
	uint8_t *o;

	if (method == 31 && first.length >= 4) {
		method = rpc_word(&first, 0);   /* (a method of 31 and up: its number is the first word) */
		first.data += 4;
		first.length -= 4;
	}
	if (scalars & 0xff) {
		rpc_note("handle %u method %u with handles of its own (%#x): not supported", handle, method, scalars);
		return AEE_EBADPARM;
	}
#define WANT(i, o)      do { if (n_in < (i) || n_out < (o)) { rpc_note("handle %u method %u: %u inputs and %u outputs, " \
	                     "too few", handle, method, n_in, n_out); return AEE_EBADPARM; } } while (0)
	switch (handle << 8 | method) {
	case 0 << 8 | 0: {              /* remotectl open(name, rout handle, rout dlerror, rout error) */
		const char *name;

		WANT(2, 2);
		name = rpc_string(&ins[1]);
		o = rpc_out_take(&outs[0], 8);
		rpc_out_take(&outs[1], rpc_word(&first, 1));
		if (o == NULL || name == NULL) {
			return AEE_EBADPARM;
		}
		uint32_t local = strcmp(name, "apps_std") == 0 ? 1 : strcmp(name, "apps_mem") == 0 ? 2 : 0;
		rpc_note("the DSP opens our \"%s\": %s", name, local ? "there" : "NOT HERE");
		if (local == 0) {
			uint32_t error = (uint32_t)-5;

			memcpy(o + 4, &error, 4);
			return (uint32_t)-5;    /* (as hexagonrpcd's localctl_open()) */
		}
		memcpy(o, &local, 4);
		return 0;
	}
	case 0 << 8 | 1:                /* remotectl close(handle, rout dlerror, rout error) */
		WANT(1, 2);
		rpc_out_take(&outs[0], 4);
		rpc_out_take(&outs[1], rpc_word(&first, 1));
		return 0;
	case 1 << 8 | 0:                /* apps_std fopen(name, mode, rout file) */
	case 1 << 8 | 19: {             /* fopen_with_env(variable, delimiter, name, mode, rout file) */
		const char *name, *mode, *variable;
		uint32_t theirs;
		int fd;

		WANT(method == 0 ? 3 : 5, 1);
		name = rpc_string(&ins[method == 0 ? 1 : 3]);
		mode = rpc_string(&ins[method == 0 ? 2 : 4]);
		variable = method == 0 ? "" : rpc_string(&ins[1]);
		o = rpc_out_take(&outs[0], 4);
		if (o == NULL || name == NULL || mode == NULL || variable == NULL) {
			return AEE_EBADPARM;
		}
		if (mode[0] == 'w' || mode[0] == 'a' || strchr(mode, '+') != NULL) {
			/* (to be written: taken and dropped, as hakios.slpi.c does -- nothing on the phone changes) */
			if ((fd = rpc_file_new()) < 0) {
				return AEE_ENOMEMORY;
			}
			rpc_files[fd].sink = true;
			strlcpy(rpc_files[fd].name, name, sizeof(rpc_files[fd].name));
			theirs = rpc_fd_theirs(fd);
			rpc_note("open %s (%s) to write: taken, and what is written dropped (file %u)", name, mode, theirs);
			memcpy(o, &theirs, 4);
			return 0;
		}
		if ((fd = rpc_open_file(name)) < 0) {
			rpc_note("open %s%s%s: NOT THERE (fw/cdsp/)", variable[0] ? variable : "", variable[0] ? " " : "", name);
			if (method == 19) {
				tell("cdsp: listener: fopen_with_env %s -> not in fw/cdsp\n", name);
			}
			return AEE_EFAILED;
		}
		theirs = rpc_fd_theirs(fd);
		rpc_note("open %s: %u bytes, file %u", name, (uint32_t)rpc_files[fd].size, theirs);
		tell("cdsp: listener: %s %s -> %u B, file %u\n", method == 19 ? "fopen_with_env" : "fopen", rpc_files[fd].name,
		    (uint32_t)rpc_files[fd].size, theirs);
		memcpy(o, &theirs, 4);
		return 0;
	}
	case 1 << 8 | 2:                /* fflush(file): nothing kept to flush (any number) */
		return 0;
	case 1 << 8 | 3:                /* fclose(file) */
		WANT(1, 0);
		rpc_file_close(rpc_fd_ours(rpc_word(&first, 0)));
		return 0;
	case 1 << 8 | 4: {              /* fread(file, rout buffer, rout read, rout eof) */
		uint32_t theirs = rpc_word(&first, 0), fd = rpc_fd_ours(theirs), want = rpc_word(&first, 1), got = 0;
		uint8_t *data;

		WANT(1, 2);
		o = rpc_out_take(&outs[0], 8);
		data = rpc_out_take(&outs[1], want);
		if (o == NULL || data == NULL || fd >= RPC_FILES || !rpc_files[fd].used || rpc_files[fd].sink) {
			rpc_note("read %u bytes of file %u: %s", want, theirs, data == NULL ? "MORE THAN THERE IS ROOM FOR" : "no such file");
			return AEE_EFAILED;
		}
		uint64_t from = rpc_files[fd].offset;

		(void)rpc_read(&rpc_files[fd], data, want, &got);
		uint32_t eof = got < want;
		rpc_note("read file %u at %llu: %u of %u bytes%s", theirs, from, got, want, eof ? " (the end)" : "");
		memcpy(o, &got, 4);
		memcpy(o + 4, &eof, 4);
		return 0;
	}
	case 1 << 8 | 5: {              /* fwrite(file, buffer, rout written, rout eof): into a sink, all of it */
		uint32_t fd = rpc_fd_ours(rpc_word(&first, 0)), length = n_in > 1 ? ins[1].length : 0;

		WANT(1, 1);
		o = rpc_out_take(&outs[0], 8);
		if (o == NULL || fd >= RPC_FILES || !rpc_files[fd].used || !rpc_files[fd].sink) {
			return AEE_EFAILED;
		}
		rpc_files[fd].offset += length;
		memcpy(o, &length, 4);
		return 0;
	}
	case 1 << 8 | 8:                /* ftell(file, rout position) */
	case 1 << 8 | 10:               /* flen(file, rout length) */
	case 1 << 8 | 12: {             /* feof(file, rout eof) */
		uint32_t fd = rpc_fd_ours(rpc_word(&first, 0));
		uint64_t value;

		WANT(1, 1);
		o = rpc_out_take(&outs[0], method == 10 ? 8 : 4);
		if (o == NULL || fd >= RPC_FILES || !rpc_files[fd].used) {
			return AEE_EFAILED;
		}
		value = method == 8 ? rpc_files[fd].offset : method == 10 ? rpc_files[fd].size :
		    rpc_files[fd].offset >= rpc_files[fd].size;
		memcpy(o, &value, method == 10 ? 8 : 4);
		return 0;
	}
	case 1 << 8 | 9: {              /* fseek(file, offset, whence) */
		uint32_t theirs = rpc_word(&first, 0), fd = rpc_fd_ours(theirs), whence = rpc_word(&first, 2);
		int32_t by = (int32_t)rpc_word(&first, 1);
		int64_t to;

		WANT(1, 0);
		if (fd >= RPC_FILES || !rpc_files[fd].used || whence > 2) {
			rpc_note("seek file %u (whence %u, by %d): no such file", theirs, whence, by);
			return AEE_EFAILED;
		}
		to = (whence == 0 ? 0 : whence == 1 ? (int64_t)rpc_files[fd].offset : (int64_t)rpc_files[fd].size) + by;
		if (to < 0 || (uint64_t)to > rpc_files[fd].size) {
			rpc_note("seek file %u to %lld (whence %u, by %d): OUTSIDE its %llu bytes", theirs, to, whence, by,
			    rpc_files[fd].size);
			return AEE_EFAILED;
		}
		rpc_files[fd].offset = (uint64_t)to;
		rpc_note("seek file %u to %lld (whence %u, by %d)", theirs, to, whence, by);
		return 0;
	}
	case 1 << 8 | 11: {             /* rewind(file) */
		uint32_t fd = rpc_fd_ours(rpc_word(&first, 0));

		if (fd < RPC_FILES && rpc_files[fd].used) {
			rpc_files[fd].offset = 0;
		}
		return 0;
	}
	case 1 << 8 | 15: {             /* print_string(text): the DSP's word to us, said */
		const char *text = n_in > 1 ? rpc_string(&ins[1]) : NULL;

		rpc_note("the DSP says: %s", text != NULL ? text : "?");
		return 0;
	}
	case 1 << 8 | 23:               /* fsync(file) */
		return 0;
	case 1 << 8 | 31: {             /* stat(name, rout stat): 12 fields, 96 bytes (apps_std.idl's STAT) */
		const char *name = n_in > 1 ? rpc_string(&ins[1]) : NULL;
		char base[64];
		uint64_t size = 0;
		bool ours = false;
		const uint8_t *data;

		WANT(2, 1);
		o = rpc_out_take(&outs[0], 96);
		if (o == NULL || name == NULL) {
			return AEE_EBADPARM;
		}
		if (!rpc_base_name(name, base, sizeof(base)) || (data = cdsp_file(base, &size, &ours)) == NULL) {
			rpc_note("stat %s: NOT THERE (fw/cdsp/)", name);
			return AEE_EFAILED;
		}
		if (ours) {
			void *mine = (void *)(uintptr_t)data;

			kfree_data(mine, size);
		}
		uint32_t mode = S_IFREG | 0644, links = 1;
		memcpy(o + 24, &mode, 4);
		memcpy(o + 28, &links, 4);
		memcpy(o + 40, &size, 8);
		rpc_note("stat %s: %llu bytes", name, size);
		return 0;
	}
	case 2 << 8 | 2: {              /* apps_mem request_map64(heap, lflags, rflags, vin, len, rout vapps, rout vadsp) */
		uint32_t rflags = rpc_word(&first, 2);
		uint64_t length = 0, address = 0;
		void *memory;
		/*
		 * (rflags 0x1000, ADSP_MMAP_ADD_PAGES: pages for the process's heap -- the loader's. rflags 0, a plain map of our
		 * pages into the process, only while our init3 is in flight (cdsp_msgd=1): adspmsgd's ring. It goes to the DSP as
		 * INIT_MMAP with flags 0 and our address in vaddrin, as Android's adsprpc.c sends a buffer's; vapps is our address
		 * too, as Android's apps_mem gives -- init3 hands it back, and msgd_start() knows the ring by it.)
		 */
		bool ring = rflags == 0 && msgd_asking && msgd.ring == NULL;

		WANT(1, 1);
		if (first.length >= 32) {
			memcpy(&length, first.data + 24, 8);
		}
		o = rpc_out_take(&outs[0], 16);
		if (o == NULL || (!(rflags & 0x1000) && !ring) || length == 0 || length > (1u << 20)) {
			rpc_note("the DSP asks for %llu bytes of memory (flags %#x): NOT GIVEN", length, rflags);
			return AEE_EUNSUPPORTED;
		}
		length = (length + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
		if ((memory = rpc_memory_mapped((uint32_t)length, &address, rpc_cached && !ring ? RPC_PTE_CACHED : RPC_PTE,
		    ring ? ALIGN_ALL : ALIGN_APPS_MEM)) == NULL) {
			rpc_note("the DSP asks for %llu bytes of memory: NO ROOM", length);
			return AEE_ENOMEMORY;
		}
		rpc_clean((vm_offset_t)memory, (uint32_t)length);
		{
			/* (the upstream HakiOS kernel's apps_mem the same way: the pages handed to the DSP by INIT_MMAP) */
			struct {
				int32_t pgid;
				uint32_t flags;
				uint64_t vaddr;
				int32_t num;
				uint32_t pad;
			} request = { RPC_PID, rflags, ring ? (uint64_t)(uintptr_t)memory : 0, (int32_t)sizeof(struct rpc_page), 0 };
			struct rpc_page page = { address, length };
			uint64_t theirs = 0;
			struct rpc_arg args[3] = { { &request, 24, 0 }, { &page, sizeof(page), 0 }, { &theirs, 8, 0 } };
			int32_t result = -1;
			int error = rpc_call(RPC_SLOT_LISTENER, RPC_INIT_HANDLE, RPC_SCALARS(RPC_INIT_MMAP, 2, 1), args, true, rpc_call_ms,
			    &result);

			/*
			 * (the DSP's answer is handed back WHOLE, as Linux's fastrpc_req_mmap() does -- req.vaddrout = rsp_msg.vaddr,
			 * then apps_mem's *vadsp: the first boot's 0x180680000 has the stream in bit 32; its low 32 bits alone,
			 * 0x80680000, were what this gave until 2026-12-10 -- cdsp_vadsp32=1 for those, to compare)
			 */
			uint64_t vapps = ring || rpc_vapps_ours ? (uint64_t)(uintptr_t)memory : 0;
			uint64_t vadsp = rpc_vadsp32 ? theirs & 0xffffffffu : theirs;

			rpc_note("the DSP asks for %llu bytes of memory (heap %u, flags %#x): ours at %#llx, %s (%d, %d), at %#llx for "
			    "it -> %#llx, vapps %#llx%s%s%s", length, rpc_word(&first, 0), rflags, address,
			    error == 0 && result == 0 ? "MAPPED" : "NOT MAPPED", error, result, theirs, vadsp, vapps,
			    rpc_vadsp32 ? " (cdsp_vadsp32=1: low 32 bits)" : "", ring ? " -- adspmsgd's ring" : "",
			    rpc_cached && !ring ? " (cdsp_cached=1: cacheable, inner shareable)" : "");
			if (error != 0 || result != 0) {
				return AEE_EFAILED;
			}
			if (!ring) {
				lck_mtx_lock(&hakios_smmu_lock);
				if (rpc_added_n < RPC_ADDED) {
					rpc_added[rpc_added_n].memory = (vm_offset_t)memory;
					rpc_added[rpc_added_n].bytes = (uint32_t)length;
					rpc_added[rpc_added_n].rflags = rflags;
					rpc_added[rpc_added_n].address = address;
					rpc_added[rpc_added_n].theirs = vadsp;
					rpc_added_n++;
				}
				lck_mtx_unlock(&hakios_smmu_lock);
			}
			if (ring) {
				lck_mtx_lock(&msgd_lock);
				msgd.ring = memory;
				msgd.bytes = (uint32_t)length;
				msgd.at = address;
				msgd.theirs = vadsp;
				msgd.read = 0;
				lck_mtx_unlock(&msgd_lock);
			}
			memcpy(o, &vapps, 8);
			memcpy(o + 8, &vadsp, 8);
		}
		return 0;
	}
	default:
		rpc_count.unknown++;
		rpc_note("handle %u method %u (%u inputs, %u outputs; the first %u bytes): NOT ANSWERED", handle, method, n_in, n_out,
		    first.length);
		for (unsigned i = 0; i < n_out; i++) {
			outs[i].data = NULL;
			outs[i].length = 0;
		}
		return AEE_EUNSUPPORTED;
	}
#undef WANT
}

/* next2's inputs taken apart: per buffer a word of its size, then (if any) its bytes from the next multiple of 8 on. */
static bool
rpc_decode(const uint8_t *from, uint32_t length, unsigned count, struct rpc_in *ins)
{
	uint32_t at = 0;

	for (unsigned i = 0; i < count; i++) {
		uint32_t size;

		if (at + 4 > length) {
			return false;
		}
		memcpy(&size, from + at, 4);
		at += 4;
		if (size != 0) {
			at = (at + 7) & ~7u;
		}
		if (at + size > length) {
			return false;
		}
		ins[i].data = from + at;
		ins[i].length = size;
		at += size;
	}
	return true;
}

/* An answer's outputs put together for next2, the same way (hexagonrpcd's outbufs_encode()). */
static uint32_t
rpc_encode(const struct rpc_out *outs, unsigned count, uint8_t *to, uint32_t room)
{
	uint32_t at = 0;

	for (unsigned i = 0; i < count; i++) {
		uint32_t size = outs[i].data != NULL ? outs[i].length : 0;

		if (at + 4 > room) {
			return 0;
		}
		memcpy(to + at, &size, 4);
		at += 4;
		if (size != 0) {
			uint32_t aligned = (at + 7) & ~7u;

			if (aligned + size > room) {
				return 0;
			}
			bzero(to + at, aligned - at);
			memcpy(to + aligned, outs[i].data, size);
			at = aligned + size;
		}
	}
	return at;
}

static volatile bool rpc_listening;
static volatile int32_t rpc_listener_init2 = 1;         /* init2's answer: 1 not yet; 0 done; else the error */

/*
 * The user process's listener (Android's listener_android.c, hexagonrpcd's listener.c): adsp_listener init2, then
 * next2 after next2 -- each takes the answer to the DSP's last call to us and returns its next one -- on slot 1, so
 * that the run's own calls go on meanwhile on slot 0. Its buffers are allocated here (cdsp=1 only).
 */
static void
rpc_listener(__unused void *parameter, __unused wait_result_t wait)
{
	uint8_t *request = kalloc_data(RPC_REQUEST_BYTES, Z_WAITOK | Z_ZERO), *reply = kalloc_data(RPC_REPLY_BYTES, Z_WAITOK | Z_ZERO);
	uint32_t rctx = 0, answer = 0xffffffffu, reply_length = 0;
	int32_t result = -1;
	int error = ENOMEM;

	if (rpc_out_space == NULL) {
		rpc_out_space = kalloc_data(RPC_REPLY_BYTES, Z_WAITOK | Z_ZERO);
	}
	if (request != NULL && reply != NULL && rpc_out_space != NULL) {
		struct rpc_arg none[1] = { { NULL, 0, 0 } };

		error = rpc_call(RPC_SLOT_LISTENER, RPC_LISTENER_HANDLE, RPC_SCALARS(3, 0, 0), none, false, rpc_call_ms, &result);
		printf("cdsp: rpc: the listener's init2: %s (%d, %d)\n", error == 0 && result == 0 ? "DONE" : "FAILED", error, result);
	}
	rpc_listener_init2 = error != 0 ? -error : result;
	while (error == 0 && result == 0 && !rpc_gone) {
		struct {
			uint32_t rctx, result, reply_length, request_room;
		} in0 = { rctx, answer, reply_length, RPC_REQUEST_BYTES };
		struct {
			uint32_t rctx, handle, scalars, request_length;
		} out0 = { 0, 0, 0, 0 };
		struct rpc_arg args[4] = { { &in0, sizeof(in0), 0 }, { reply, reply_length, 0 }, { &out0, sizeof(out0), 0 },
			                   { request, RPC_REQUEST_BYTES, 0 } };
		struct rpc_in ins[RPC_ARGS_MAX];
		struct rpc_out outs[RPC_ARGS_MAX];

		/* (no time limit: the DSP holds it until it has a call for us) */
		error = rpc_call(RPC_SLOT_LISTENER, RPC_LISTENER_HANDLE, RPC_SCALARS(4, 2, 2), args, false, 0, &result);
		if (error != 0 || result != 0) {
			if (!rpc_gone) {
				printf("cdsp: rpc: THE LISTENER'S NEXT2 FAILED (%d, %d): no more of the DSP's calls are answered\n", error, result);
			}
			break;
		}
		rctx = out0.rctx;
		bzero(ins, sizeof(ins));
		bzero(outs, sizeof(outs));
		rpc_out_used = 0;
		if (RPC_INBUFS(out0.scalars) > RPC_ARGS_MAX || RPC_OUTBUFS(out0.scalars) > RPC_ARGS_MAX ||
		    out0.request_length > RPC_REQUEST_BYTES ||
		    !rpc_decode(request, out0.request_length, RPC_INBUFS(out0.scalars), ins)) {
			rpc_note("a call of the DSP's that does not decode: handle %u, scalars %#x, %u bytes", out0.handle, out0.scalars,
			    out0.request_length);
			answer = AEE_EBADPARM;
		} else {
			answer = rpc_serve(out0.handle, out0.scalars, ins, outs);
		}
		rpc_count.served++;
		rpc_count.failed += answer != 0;
		reply_length = rpc_encode(outs, answer == 0 ? RPC_OUTBUFS(out0.scalars) : 0, reply, RPC_REPLY_BYTES);
	}
	for (uint32_t fd = 0; fd < RPC_FILES; fd++) {
		rpc_file_close(fd);
	}
	if (request != NULL) {
		kfree_data(request, RPC_REQUEST_BYTES);
	}
	if (reply != NULL) {
		kfree_data(reply, RPC_REPLY_BYTES);
	}
	rpc_listening = false;
	thread_terminate(current_thread());
}

/* ---- the link's thread ----------------------------------------------------------------------------- */

static volatile bool link_wanted, link_runs;

/*
 * Boot-arg glink_idle=N: after LINK_QUIET looks in a row that found nothing -- no ring of the DSP's, no change in its
 * words, no packet, no message of ours -- the next looks are N ms apart (a message of ours, link_wake(), ends the wait
 * at once) until something comes again. 0, the default: a look every millisecond, the old way.
 */
#define LINK_QUIET 10      /* (~10 ms: a burst's packets come well within it; backboardd's orientation asks every 100 ms) */

static void
link_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct smp2p words, last;
	struct glink_packet *packet;
	bool gave_up = false;
	uint32_t idle_ms = 0, idle_looks = 0, kicks = link_kick, rings = doorbell.glink + doorbell.smp2p;

	/* (polled always: IPCC's interrupt is the audio and sensor DSPs' -- see step_start()) */
	(void)hakios_idle_arg("glink_idle", &idle_ms, HAKIOS_IDLE_GLINK);
	if (idle_ms != 0) {
		printf("cdsp: link: looks %u ms apart after %u quiet ones (glink_idle)\n", idle_ms, LINK_QUIET);
	}
	bzero(&last, sizeof(last));
	dsp_words(&last);
	while (link_wanted) {
		bool busy = false, kicked;
		uint32_t rang;

		if (idle_ms != 0 && idle_looks >= LINK_QUIET) {
			/*
			 * (11-24) armed first, then looked at: a message of ours since the last look -- during it included, which
			 * the look after the sleep alone would have slept through for idle_ms -- ends the wait before it begins.
			 */
			assert_wait_timeout((event_t)(uintptr_t)&link_kick, THREAD_UNINT, idle_ms, NSEC_PER_MSEC);
			if (link_kick != kicks || !link_wanted) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			sleep_us(1000);
		}
		kicked = link_kick != kicks;
		if (kicked) {
			kicks = link_kick;
			busy = true;
		}
		doorbells();
		rang = doorbell.glink + doorbell.smp2p - rings;
		if (rang != 0) {
			rings = doorbell.glink + doorbell.smp2p;
			busy = true;
		}
		if (dsp_words(&words) && memcmp(&words, &last, sizeof(words)) != 0) {
			busy = true;
			last = words;
			dsp_listen(&words);
			if ((dsp_state(&words) & DSP_FATAL) && !gave_up) {
				gave_up = true;
				camera_ready = false;   /* (P6.4: the camera's road given up for the boot) */
				camera_off = true;
				printf("cdsp: link: THE COMPUTE DSP SAYS IT HAS GIVEN UP (\"slave-kernel\" = %#x)\n", dsp_state(&words));
				show_crash_reason();
			}
		}
		for (;;) {
			unsigned from = CHANNELS;

			lck_mtx_lock(&glink_lock);
			glink_pump();
			packet = NULL;
			for (unsigned c = 0; c < CHANNELS && packet == NULL; c++) {
				struct glink_channel *channel = &glink.channel[c];

				if ((packet = channel->first) != NULL) {
					channel->first = packet->next;
					channel->last = channel->first == NULL ? NULL : channel->last;
					from = c;
				}
			}
			lck_mtx_unlock(&glink_lock);
			if (packet == NULL) {
				break;
			}
			busy = true;
			if (from == CHANNEL_QRTR) {
				qrtr_input(packet->data, packet->length);
			} else if (from == CHANNEL_FASTRPC) {
				rpc_input(packet->data, packet->length);
			}
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
		idle_looks = busy ? 0 : idle_looks + 1;
	}
	link_runs = false;
	thread_terminate(current_thread());
}

static void
link_stop(void)
{
	struct glink_packet *packet;

	rpc_end();                      /* (a call of ours that waits for an answer, next2 above all, gives up) */
	if (link_runs) {
		link_wanted = false;
		link_kick++;
		thread_wakeup((event_t)(uintptr_t)&link_kick);     /* (glink_idle, glink_irq: it may be in a long wait) */
		for (unsigned ms = 0; ms < 2000 && link_runs; ms++) {
			sleep_ms(1);
		}
		printf("cdsp: link: %s; GLINK said %u and heard %u messages, QRTR sent %u and received %u datagrams; "
		    "its doorbells heard: GLINK %u, SMP2P %u\n", link_runs ? "THE THREAD DOES NOT END" : "down", glink.said,
		    glink.heard, qrtr_out, qrtr_in, doorbell.glink, doorbell.smp2p);
	}
	lck_mtx_lock(&glink_lock);
	glink.up = false;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->open = false;
		while ((packet = channel->first) != NULL) {
			channel->first = packet->next;
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
		channel->last = NULL;
	}
	lck_mtx_unlock(&glink_lock);
	bzero(qrtr_servers, sizeof(qrtr_servers));
	qrtr_peer = 0;
}

/* ---- step 8: GLINK's queues, looked at -------------------------------------------------------------- */

static bool
step_queues(void)
{
	struct glink_message message;
	uint32_t head, tail;

	announce("find GLINK's descriptor and the two queues, and read what the compute DSP has put into its own");
	if (!glink_find()) {
		printf("cdsp: %u: GLINK's items are not all there, or not of a shape this knows (descriptor %#x, ours %#x of %u bytes, "
		    "the DSP's %#x of %u)\n", step, glink.descriptor, glink.ours, glink.ours_size, glink.theirs, glink.theirs_size);
		return false;
	}
	head = smem_word(glink.descriptor + GLINK_THEIR_HEAD);
	tail = smem_word(glink.descriptor + GLINK_THEIR_TAIL);
	printf("cdsp: %u: our queue: %u bytes at %#lx, written to %#x, read by the DSP to %#x; the DSP's: %u bytes at %#lx, written "
	    "to %#x, read by us to %#x\n", step, glink.ours_size, SMEM_PHYS + glink.ours, smem_word(glink.descriptor + GLINK_OUR_HEAD),
	    smem_word(glink.descriptor + GLINK_OUR_TAIL), glink.theirs_size, SMEM_PHYS + glink.theirs, head, tail);
	for (uint32_t at = 0, shown = 0; at + sizeof(message) <= head && head < glink.theirs_size && tail == 0 && shown < 8; shown++) {
		char name[33] = "";
		uint32_t length = sizeof(message);

		glink_peek(&message, at, sizeof(message));
		if (message.command == GLINK_OPEN) {
			glink_peek(name, at + 8, message.param2 < 32 ? message.param2 : 32);
			length += message.param2;
		}
		printf("cdsp: %u:   in the DSP's queue at %#x: %s %u %#x %s\n", step, at, glink_name(message.command), message.param1,
		    message.param2, name);
		if (message.command != GLINK_VERSION && message.command != GLINK_OPEN) {
			break;
		}
		at += (length + 7) & ~7u;
	}
	return true;
}

/* ---- step 9: GLINK, spoken -------------------------------------------------------------------------- */

static bool
step_link(void)
{
	thread_t thread;
	uint64_t began;

	if (!dsp_started || glink.descriptor == 0) {
		return false;
	}
	announce("take up GLINK with the compute DSP: our version, then whatever its messages call for; a thread of ours listens "
	    "from here on, every millisecond");
	snprintf(last_write, sizeof(last_write), "step %u took up GLINK", step);
	lck_mtx_lock(&glink_lock);
	glink.features = GLINK_INTENT_REUSE;
	glink.agreed = glink.broken = false;
	glink.said = glink.heard = 0;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->asked = channel->acknowledged = channel->open = false;
		channel->theirs = channel->our_intent_count = 0;
		bzero(channel->their_intents, sizeof(channel->their_intents));
	}
	bzero(glink.others, sizeof(glink.others));
	glink.trace = 60;
	glink.up = true;
	qrtr_hellos = qrtr_in = qrtr_out = qrtr_lookups = 0;
	doorbell.since = began = now_us();
	glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
	lck_mtx_unlock(&glink_lock);
	link_wanted = link_runs = true;
	if (kernel_thread_start(link_thread, NULL, &thread) != KERN_SUCCESS) {
		link_wanted = link_runs = false;
		printf("cdsp: %u: no thread\n", step);
		return false;
	}
	thread_set_thread_name(thread, "cdsp:link_thread");
	thread_deallocate(thread);
	for (unsigned ms = 0; ms < 5000 && !(glink.channel[CHANNEL_QRTR].open && glink.channel[CHANNEL_FASTRPC].open) &&
	    !glink.broken; ms++) {
		sleep_ms(1);
	}
	sleep_ms(50);
	printf("cdsp: %u: %llu ms after our version: versions %s (features %#x); the channel \"IPCRTR\" is %s, "
	    "\"fastrpcglink-apps-dsp\" %s; the DSP also opened \"%s\" \"%s\" \"%s\" \"%s\"\n", step, (now_us() - began) / 1000,
	    glink.agreed ? "agreed" : "NOT AGREED", glink.features, glink.channel[CHANNEL_QRTR].open ? "OPEN" : "NOT OPEN",
	    glink.channel[CHANNEL_FASTRPC].open ? "OPEN" : "not open yet", glink.others[0], glink.others[1], glink.others[2],
	    glink.others[3]);
	if (!glink.agreed || glink.broken) {
		tell("cdsp: glink %s within 5 s\n", glink.broken ? "BROKEN (a message this does not know)" : "versions NOT AGREED");
		return false;
	}
	return true;
}

/* ---- step 10: QRTR heard, and the FastRPC channel up (the end of check 2) ------------------------------ */

static bool
step_channels(void)
{
	struct glink_channel *channel = &glink.channel[CHANNEL_FASTRPC];
	unsigned services = 0;

	PE_parse_boot_argn("cdsp_listen", &listen_seconds, sizeof(listen_seconds));
	announce("listen to QRTR for a while (the DSP's hello, the services it tells of: for the log), and make sure the channel "
	    "\"fastrpcglink-apps-dsp\" is open both ways (the DSP's opening waited for, else ours)");
	for (unsigned ms = 0; ms < listen_seconds * 1000; ms++) {
		sleep_ms(1);
	}
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		services += qrtr_servers[i].there;
	}
	printf("cdsp: %u: after %u s: %s; the DSP is node %u and has told of %u services; it looked for %u of ours; QRTR received %u "
	    "and sent %u datagrams\n", step, listen_seconds, qrtr_hellos ? "HELLO BOTH WAYS" : "NO HELLO FROM THE DSP", qrtr_peer,
	    services, qrtr_lookups, qrtr_in, qrtr_out);
	for (unsigned ms = 0; ms < 3000 && !channel->open; ms++) {
		sleep_ms(1);
	}
	if (!channel->open) {
		uint32_t size = (uint32_t)strlen(channel->name) + 1;
		char name[40];

		printf("cdsp: %u: the DSP has not opened \"%s\": we open it\n", step, channel->name);
		bzero(name, sizeof(name));
		strlcpy(name, channel->name, sizeof(name));
		lck_mtx_lock(&glink_lock);
		if (!channel->asked) {
			glink_say(GLINK_OPEN, channel->ours, size, name, (size + 7) & ~7u);
			channel->asked = true;
		}
		lck_mtx_unlock(&glink_lock);
		for (unsigned ms = 0; ms < 3000 && !channel->open; ms++) {
			sleep_ms(1);
		}
	}
	if (!channel->open) {
		printf("cdsp: %u: THE CHANNEL \"%s\" DID NOT OPEN (acknowledged %d, the DSP's number %u)\n", step, channel->name,
		    channel->acknowledged, channel->theirs);
		tell("cdsp: channel %s NOT OPEN within 6 s (no intents)\n", channel->name);
		return false;
	}
	if (!glink.channel[CHANNEL_QRTR].open) {
		tell("cdsp: channel IPCRTR not open (not needed for FastRPC; noted)\n");
	}
	return true;
}

/* ---- made-up inputs for check 6: the same generator as devices/redmi-k40/dsp/test/synth.h (ours, MIT) ---------- */

static uint32_t
synth_rand(uint32_t *s)
{
	uint32_t x = *s;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	return *s = x;
}

static void
synth_put(uint8_t *line, uint32_t x, uint32_t v)
{
	uint8_t *g = line + (x >> 2) * 5;
	uint32_t k = x & 3;

	g[k] = (uint8_t)(v >> 2);
	g[4] = (uint8_t)((g[4] & ~(3u << (2 * k))) | (v & 3) << (2 * k));
}

/* a RAW10 frame: gradients, hard edges, noise, values under the black level and clipped ones; every byte written */
static void
synth_frame(uint8_t *raw, uint32_t width, uint32_t height, uint32_t stride, uint32_t seed)
{
	uint32_t s = seed | 1;

	for (uint32_t y = 0; y < height; y++) {
		uint8_t *line = raw + y * stride;

		for (uint32_t i = 0; i < stride; i++) {
			line[i] = (uint8_t)synth_rand(&s);
		}
		for (uint32_t x = 0; x < width; x++) {
			uint32_t site = (y & 1) * 2 + (x & 1), r = synth_rand(&s);
			int v = 40 + (int)((x * 3 + y * 2 + site * 97) & 511) + ((x >> 6 ^ y >> 6) & 1) * 330 + (int)(r & 63) - 32;

			if ((r >> 8 & 255) == 7) {
				v = 1023;
			} else if ((r >> 8 & 255) == 9) {
				v = (int)(r >> 16 & 63);
			}
			synth_put(line, x, (uint32_t)(v < 0 ? 0 : v > 1023 ? 1023 : v));
		}
	}
}

/* a monotone 8-bit curve over 4096 steps (the integer square root of i * 16) */
static void
synth_gamma(uint8_t *g)
{
	for (uint32_t i = 0; i < 4096; i++) {
		uint32_t v = i * 16, r = 0;

		for (uint32_t b = 1u << 15; b != 0; b >>= 1) {
			if ((r + b) * (r + b) <= v) {
				r += b;
			}
		}
		g[i] = (uint8_t)(r > 255 ? 255 : r);
	}
}

/* synth.h's frame 1 (1000x752, stride 1264) and a whole-frame picture of it, one pixel per 2x2 cell: 500x376 */
#define FRAME_W                 1000u
#define FRAME_H                 752u
#define FRAME_STRIDE            1264u
#define FRAME_BYTES             (FRAME_STRIDE * FRAME_H)
#define PIC_W                   (FRAME_W / 2)
#define PIC_H                   (FRAME_H / 2)
#define PIC_Y_BYTES             (PIC_W * PIC_H)
#define PIC_UV_BYTES            (PIC_W * (PIC_H / 2))
#define ADD_BYTES               (1u << 20)
enum { ROAD_HVX, ROAD_GATHER, ROAD_PLAIN, ROADS };

/* ---- the process of ours on the DSP, and what check 4-6 use ------------------------------------------------ */

static bool pd_created, skel_open;
static uint32_t skel_handle;
/*
 * cdsp_uri=calc (12-12): instead of our skel, the Hexagon SDK's calculator example skel, as a check of the transport
 * alone -- step 12 opens and closes it, nothing else, and the run ends there. The owner's machine puts
 * libcalculator_skel.so into fw/cdsp beside ours (served the same way); it is never in the repository.
 * (12-13: the example skel on hand exports calculator_skel_invoke, the older single-domain entry, not
 * calculator_skel_handle_invoke: with the mappings aligned the shell's loader relocated it and then answered
 * 'Undefined symbol "calculator_skel_handle_invoke"' -- the transport was fine, the name was ours. Only opened and
 * closed here, so the entry's calling convention never matters.)
 */
#define CALC_SKEL_FILE          "libcalculator_skel.so"
#define CALC_SKEL_URI           "file:///libcalculator_skel.so?calculator_skel_invoke&_modver=1.0&_dom=cdsp"
static bool uri_calc;
static uint32_t rpc_calls_n = 100;      /* cdsp_calls=: check 4's round trips */
static uint32_t create_inputs = 6;      /* cdsp_create_in=4: INIT_CREATE_ATTR with mainline Linux's four inputs */
static struct hkdsp_info info_first;
static struct {
	uint8_t *raw, *y[ROADS], *uv[ROADS], *a, *b, *sum;
	uint64_t raw_at, y_at[ROADS], uv_at[ROADS], a_at, b_at, sum_at;
	bool ready;
	uint32_t preview_us[ROADS];
} bufs;

/* ---- step 11: the SMMU context, and an unsigned process of ours on the DSP (check 3) ----------------------- */

static bool
step_pd(void)
{
	struct glink_channel *channel = &glink.channel[CHANNEL_FASTRPC];
	const uint8_t *shell;
	uint64_t shell_size = 0, init_at = 0;
	bool shell_ours = false;
	void *init_memory;
	thread_t thread;
	int32_t result = -1;
	int error;

	if (!channel->open) {
		return false;
	}
	announce("FastRPC: the cDSP's compute context of the SMMU (stream 0x1001, mask 0x460) with page tables of ours, the "
	    "calls' buffers and 4 MB for the new process behind it, then INIT_CREATE: an unsigned process running "
	    "fastrpc_shell_unsigned_3, and our listener for its calls");
	rpc_gone = false;
	rpc_lines = 0;
	rpc_strays = 0;
	rpc_listener_init2 = 1;
	smmu_faults = 0;
	bzero(&rpc_count, sizeof(rpc_count));
	for (unsigned s = 0; s < RPC_SLOTS; s++) {
		rpc_slots[s].poisoned = false;
		rpc_slots[s].serial = 0;
		rpc_slots[s].waiting_for = 0;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	if (!rpc_space.found && !rpc_space_find()) {
		lck_mtx_unlock(&hakios_smmu_lock);
		tell("cdsp: smmu: no free match register and context for stream %#x mask %#x, or one overlaps it: stopped\n",
		    rpc_stream, rpc_mask);
		return false;
	}
	if (!rpc_space.on && !rpc_space_on()) {
		lck_mtx_unlock(&hakios_smmu_lock);
		rpc_space_release();
		return false;
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	{
		static const uint32_t bytes[RPC_SLOTS] = { RPC_MAIN_BYTES, RPC_LISTENER_BYTES, RPC_CAMERA_BYTES };

		for (unsigned s = 0; s < RPC_SLOTS; s++) {
			uint64_t at = 0;
			void *buffer;

			if (s == RPC_SLOT_CAMERA && !camera_parts) {
				continue;               /* (no camera slot without camera_dsp=1 / cdsp_selftest: as before) */
			}
			buffer = rpc_memory(bytes[s], &at);

			if (buffer == NULL) {
				printf("cdsp: %u: no memory, or no room in the window, for slot %u's buffer\n", step, s);
				return false;
			}
			lck_mtx_lock(rpc_slots[s].lock);
			rpc_slots[s].buffer = (vm_offset_t)buffer;
			rpc_slots[s].address = at;
			rpc_slots[s].bytes = bytes[s];
			lck_mtx_unlock(rpc_slots[s].lock);
			printf("cdsp: %u: slot %u's buffer: %u KB, at %#llx for the DSP\n", step, s, bytes[s] >> 10, at);
		}
	}
	if ((init_memory = rpc_memory_mapped(rpc_init_memory, &init_at, rpc_cached ? RPC_PTE_CACHED : RPC_PTE, ALIGN_INIT)) ==
	    NULL) {
		printf("cdsp: %u: no memory, or no room in the window, for the process's %u MB\n", step, rpc_init_memory >> 20);
		return false;
	}
	rpc_clean((vm_offset_t)init_memory, rpc_init_memory);
	lck_mtx_lock(&hakios_smmu_lock);
	rpc_init_block = (vm_offset_t)init_memory;
	rpc_init_at = init_at;
	rpc_added_n = 0;
	lck_mtx_unlock(&hakios_smmu_lock);
	printf("cdsp: %u: the process's %u MB at %#llx for the DSP%s\n", step, rpc_init_memory >> 20, init_at, rpc_cached ?
	    ", cacheable and inner shareable (cdsp_cached=1)" : "");
	shell = cdsp_file("fastrpc_shell_unsigned_3", &shell_size, &shell_ours);
	if (shell == NULL || shell_size < 64 || shell_size > RPC_MAIN_BYTES - 64 * 1024 || memcmp(shell, "\177ELF", 4) != 0) {
		printf("cdsp: %u: fw/cdsp/fastrpc_shell_unsigned_3 is %s (%llu bytes): the phone's /vendor/dsp/cdsp/ has it "
		    "(work/wsl/mk-fw-cdsp.sh)\n", step, shell == NULL ? "not there" : "not a shell this takes", shell_size);
		if (shell != NULL && shell_ours) {
			void *mine = (void *)(uintptr_t)shell;

			kfree_data(mine, shell_size);
		}
		return false;
	}
	printf("cdsp: %u: the shell: %llu bytes, ELF machine %#x, flags %#x (Hexagon v%x)\n", step, shell_size,
	    (unsigned)(shell[18] | shell[19] << 8), (unsigned)(shell[36] | shell[37] << 8), (unsigned)shell[36]);
	{
		/* (Linux's struct fastrpc_create_process_inbuf; Android's adsprpc.c the same six words) */
		struct {
			int32_t client_id;
			uint32_t namelen, filelen, pageslen, attrs, siglen;
		} inbuf = { RPC_PID, 12, (uint32_t)shell_size, 1, RPC_ATTR_UNSIGNED, 0 };
		static const char name[12] = "hakios_cdsp";
		struct rpc_page pages = { init_at, rpc_init_memory };
		struct rpc_arg args[6] = {
			{ &inbuf, sizeof(inbuf), 0 }, { (void *)(uintptr_t)name, sizeof(name), 0 },
			{ (void *)(uintptr_t)shell, (uint32_t)shell_size, 0 }, { &pages, sizeof(pages), 0 },
			{ &inbuf.attrs, sizeof(inbuf.attrs), 0 }, { &inbuf.siglen, sizeof(inbuf.siglen), 0 },
		};

		printf("cdsp: %u: about to ask the DSP for a new process: handle 1, method %u, %u inputs (client %#x, name \"%s\", shell "
		    "%llu bytes, its memory %#llx + %u MB, attributes %#x)\n", step, RPC_INIT_CREATE_ATTR, create_inputs, RPC_PID, name,
		    shell_size, init_at, rpc_init_memory >> 20, RPC_ATTR_UNSIGNED);
		snprintf(last_write, sizeof(last_write), "step %u asked for INIT_CREATE", step);
		hold();
		error = rpc_call(RPC_SLOT_MAIN, RPC_INIT_HANDLE, RPC_SCALARS(RPC_INIT_CREATE_ATTR, create_inputs, 0), args, true,
		    rpc_call_ms * 2, &result);
	}
	if (shell_ours) {
		void *mine = (void *)(uintptr_t)shell;

		kfree_data(mine, shell_size);   /* (it was copied into slot 0's buffer) */
	}
	tell("cdsp: INIT_CREATE unsigned \"hakios_cdsp\", shell %llu B, init %u MB: %d (%#x)%s\n", shell_size, rpc_init_memory >> 20,
	    error != 0 ? -error : result, (uint32_t)result, error != 0 ? " -- the call itself failed (errno)" :
	    (uint32_t)result == 0x80000453u ? " -- AEE_EBADASID: the shell and the image are of different builds" : "");
	if (error != 0 || result != 0) {
		lck_mtx_lock(&hakios_smmu_lock);
		rpc_space_faults();
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	pd_created = true;
	rpc_listening = true;
	if (kernel_thread_start(rpc_listener, NULL, &thread) != KERN_SUCCESS) {
		rpc_listening = false;
		printf("cdsp: %u: no thread for the listener\n", step);
		return false;
	}
	thread_set_thread_name(thread, "cdsp:rpc_listener");
	thread_deallocate(thread);
	for (unsigned ms = 0; ms < rpc_call_ms && rpc_listener_init2 == 1; ms++) {
		sleep_ms(1);
	}
	tell("cdsp: listener: init2 %d\n", rpc_listener_init2);
	if (rpc_listener_init2 == 0) {
		msgd_start();           /* (cdsp_msgd=1: the DSP's own words from here on, the loader's for our skel above all) */
	}
	return rpc_listener_init2 == 0;
}

/* ---- step 12: our skel opened, the hello, round trips (check 4) ------------------------------------------- */

/* Ours to the DSP's remotectl (handle 0): open(name, rout handle, rout dlerror, rout error) -- quic/fastrpc's stub. */
static bool
rpc_remote_open(const char *name, uint32_t *handle, char *dlerror, uint32_t dlerror_size, int32_t *code)
{
	struct {
		uint32_t name_length, dlerror_length;
	} in0 = { (uint32_t)strlen(name) + 1, dlerror_size };
	struct {
		uint32_t handle, error;
	} out0 = { 0, 0 };
	struct rpc_arg args[4] = { { &in0, sizeof(in0), 0 }, { (void *)(uintptr_t)name, in0.name_length, 0 },
		                   { &out0, sizeof(out0), 0 }, { dlerror, dlerror_size, 0 } };
	int32_t result = -1;
	int error;

	bzero(dlerror, dlerror_size);
	/* (the shell's loader fetches the file through our listener meanwhile: more time than a plain call) */
	error = rpc_call(RPC_SLOT_MAIN, 0, RPC_SCALARS(0, 2, 2), args, false, rpc_call_ms * 2, &result);
	dlerror[dlerror_size - 1] = 0;
	*handle = out0.handle;
	*code = error != 0 ? -error : result != 0 ? result : (int32_t)out0.error;
	printf("cdsp: rpc: remotectl open %s: call %d, result %d (%#x), nErr %d (%#x), handle %#x, dlerror[0..3] %02x %02x %02x %02x\n",
	    name, error, result, (uint32_t)result, (int32_t)out0.error, out0.error, out0.handle, (uint8_t)dlerror[0],
	    (uint8_t)dlerror[1], (uint8_t)dlerror[2], (uint8_t)dlerror[3]);
	return error == 0 && result == 0 && out0.error == 0;
}

/* remotectl close(handle, rout dlerror, rout error): 0, an errno (negative), or the DSP's answer / nErr. */
static int32_t
rpc_remote_close(uint32_t handle)
{
	struct {
		uint32_t handle, dlerror_length;
	} in0 = { handle, 256 };
	uint32_t out0 = 0;
	char dlerror[256];
	struct rpc_arg args[3] = { { &in0, sizeof(in0), 0 }, { &out0, sizeof(out0), 0 }, { dlerror, sizeof(dlerror), 0 } };
	int32_t result = -1;
	int error = rpc_call(RPC_SLOT_MAIN, 0, RPC_SCALARS(1, 1, 2), args, false, rpc_call_ms, &result);

	dlerror[sizeof(dlerror) - 1] = 0;
	printf("cdsp: rpc: remotectl close of %#x: %d, %d, %#x %s\n", handle, error, result, out0, dlerror);
	return error != 0 ? -error : result != 0 ? result : (int32_t)out0;
}

/* ---- (12-12) when remotectl open fails: what our side can still see ------------------------------------- */

struct rpc_load {                       /* a LOAD segment of a 32-bit ELF (Hexagon's) */
	uint32_t offset, vaddr, filesz, memsz, flags;
};

/* The LOAD segments of the 32-bit little-endian ELF `file`, at most `max`: how many (0: not such an ELF). */
static unsigned
rpc_elf_loads(const uint8_t *file, uint64_t size, struct rpc_load *loads, unsigned max)
{
	uint32_t phoff = 0;
	uint16_t phentsize = 0, phnum = 0;
	unsigned n = 0;

	if (size < 52 || memcmp(file, "\177ELF", 4) != 0 || file[4] != 1 || file[5] != 1) {
		return 0;
	}
	memcpy(&phoff, file + 28, 4);
	memcpy(&phentsize, file + 42, 2);
	memcpy(&phnum, file + 44, 2);
	for (uint32_t i = 0; i < phnum && n < max && phentsize >= 32; i++) {
		uint64_t at = phoff + (uint64_t)i * phentsize;
		uint32_t type = 0;

		if (at + 32 > size) {
			break;
		}
		memcpy(&type, file + at, 4);
		if (type != 1) {
			continue;
		}
		memcpy(&loads[n].offset, file + at + 4, 4);
		memcpy(&loads[n].vaddr, file + at + 8, 4);
		memcpy(&loads[n].filesz, file + at + 16, 4);
		memcpy(&loads[n].memsz, file + at + 20, 4);
		memcpy(&loads[n].flags, file + at + 24, 4);
		if (loads[n].offset >= size) {
			loads[n].filesz = 0;
		} else if (loads[n].filesz > size - loads[n].offset) {
			loads[n].filesz = (uint32_t)(size - loads[n].offset);
		}
		n++;
	}
	return n;
}

/*
 * The best place in `block` for the `length` bytes at `part`, among `phase` + N x 4 KB (a segment's place in its
 * page): there, how many of the part's non-zero bytes are equal, and whether all its bytes are. *at ~0u: no place
 * it fits.
 */
static void
rpc_block_find(const uint8_t *block, uint32_t bytes, const uint8_t *part, uint32_t length, uint32_t phase, uint32_t *at,
    uint32_t *equal, bool *same)
{
	*at = ~0u;
	*equal = 0;
	*same = false;
	for (uint32_t place = phase; length != 0 && place < bytes && length <= bytes - place; place += 4096) {
		uint32_t here = 0;

		if (memcmp(block + place, part, length) == 0) {
			*same = true;
			*at = place;
			for (uint32_t i = 0; i < length; i++) {
				here += part[i] != 0;
			}
			*equal = here;
			return;
		}
		for (uint32_t i = 0; i < length; i++) {
			here += part[i] != 0 && block[place + i] == part[i];
		}
		if (*at == ~0u || here > *equal) {
			*at = place;
			*equal = here;
		}
	}
}

/*
 * remotectl open failed (check 4: -1, no outputs, the skel's own open never ran): at once the SMMU's fault registers
 * (said even when they hold nothing), then the process's memory and each block apps_mem handed out for its heap
 * (ADD_PAGES) -- how much of it is not 0, its first 32 bytes, and for each LOAD segment of `file_name` (fw/cdsp) the
 * best place for its file bytes at 4 KB steps, how much of it is there, where each of its 4 KB pages is as it is in
 * the file, and whether what follows its file bytes up to its memsz (.bss) is 0. Our caches are discarded first; what
 * the DSP's own caches still hold is not seen.
 */
static void
rpc_open_failed_look(const char *file_name)
{
	struct {
		vm_offset_t memory;
		uint32_t bytes, rflags;
		uint64_t address, theirs;
	} blocks[1 + RPC_ADDED];
	struct rpc_load loads[4];
	unsigned n_blocks = 0, n_loads = 0, init_blocks = 0;
	uint64_t size = 0;
	bool ours = false;
	const uint8_t *file;
	char text[160] = "";

	lck_mtx_lock(&hakios_smmu_lock);
	if (rpc_space.on) {
		uint32_t fsr = rd(apps_smmu_context.base + SMMU_CB_FSR), fsynr0 = rd(apps_smmu_context.base + SMMU_CB_FSYNR0);
		uint64_t far = (uint64_t)rd(apps_smmu_context.base + SMMU_CB_FAR + 4) << 32 | rd(apps_smmu_context.base + SMMU_CB_FAR);
		uint32_t sgfsr = rd(apps_smmu.base + SMMU_SGFSR), sgfsynr1 = rd(apps_smmu.base + SMMU_SGFSYNR1);

		tell("cdsp: open failed: smmu CB %u FSR %#x FAR %#llx FSYNR0 %#x; global SGFSR %#x SGFSYNR1 %#x%s\n", rpc_space.context,
		    fsr, far, fsynr0, sgfsr, sgfsynr1, (fsr & SMMU_FSR_ALL) != 0 || sgfsr != 0 ? " -- A FAULT" : " (no fault)");
	} else {
		tell("cdsp: open failed: the SMMU context is not on\n");
	}
	if (rpc_init_block != 0) {
		blocks[n_blocks].memory = rpc_init_block;
		blocks[n_blocks].bytes = rpc_init_memory;
		blocks[n_blocks].rflags = 0;
		blocks[n_blocks].address = rpc_init_at;
		blocks[n_blocks].theirs = 0;
		n_blocks++;
		init_blocks = 1;
	}
	for (uint32_t i = 0; i < rpc_added_n && n_blocks < 1 + RPC_ADDED; i++) {
		blocks[n_blocks].memory = rpc_added[i].memory;
		blocks[n_blocks].bytes = rpc_added[i].bytes;
		blocks[n_blocks].rflags = rpc_added[i].rflags;
		blocks[n_blocks].address = rpc_added[i].address;
		blocks[n_blocks].theirs = rpc_added[i].theirs;
		n_blocks++;
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	tell("cdsp: open failed: the listener %s (%u calls of the DSP's served, %u with an error), %u blocks from apps_mem\n",
	    rpc_listening ? "still runs" : "HAS STOPPED", rpc_count.served, rpc_count.failed, n_blocks - init_blocks);

	file = cdsp_file(file_name, &size, &ours);
	if (file != NULL) {
		n_loads = rpc_elf_loads(file, size, loads, 4);
	}
	for (unsigned l = 0; l < n_loads; l++) {
		size_t used = strlen(text);

		snprintf(text + used, sizeof(text) - used, " [file %#x+%#x at %#x, memsz %#x, %c%c%c]", loads[l].offset, loads[l].filesz,
		    loads[l].vaddr, loads[l].memsz, loads[l].flags & 4 ? 'r' : '-', loads[l].flags & 2 ? 'w' : '-', loads[l].flags & 1 ?
		    'x' : '-');
	}
	tell("cdsp: open failed: fw/cdsp/%s: %s%llu bytes, %u LOAD segments%s\n", file_name, file == NULL ? "NOT THERE, " : "", size,
	    n_loads, text);

	for (unsigned b = 0; b < n_blocks; b++) {
		const uint8_t *block = (const uint8_t *)blocks[b].memory;
		uint32_t bytes = blocks[b].bytes, nonzero = 0;
		char head[100] = "";

		rpc_discard(blocks[b].memory, bytes);
		for (uint32_t i = 0; i < bytes; i++) {
			nonzero += block[i] != 0;
		}
		for (unsigned i = 0; i < 32 && i < bytes; i++) {
			snprintf(head + 3 * i, sizeof(head) - 3 * i, "%02x ", block[i]);
		}
		if (b < init_blocks) {
			tell("cdsp: open failed: the process's memory (INIT_CREATE): ours %p, %#llx for the DSP, %u KB: %u bytes not 0; first "
			    "32: %s\n", (const void *)block, blocks[b].address, bytes >> 10, nonzero, head);
		} else {
			tell("cdsp: open failed: apps_mem block %u (rflags %#x): ours %p, %#llx for the DSP (its %#llx), %u KB: %u bytes not 0; "
			    "first 32: %s\n", b - init_blocks + 1, blocks[b].rflags, (const void *)block, blocks[b].address, blocks[b].theirs,
			    bytes >> 10, nonzero, head);
		}
		for (unsigned l = 0; l < n_loads; l++) {
			const uint8_t *part = file + loads[l].offset;
			uint32_t at, equal, wanted = 0, phase = loads[l].vaddr & 0xfff;
			bool same;
			char bss[96] = "", pages[96] = "";

			for (uint32_t i = 0; i < loads[l].filesz; i++) {
				wanted += part[i] != 0;
			}
			/* (each 4 KB of its file bytes on its own as well: a copy in pieces, or of the first page only, shows) */
			for (uint32_t p = 0; p < 8 && 4096 * p < loads[l].filesz; p++) {
				uint32_t length = loads[l].filesz - 4096 * p < 4096 ? loads[l].filesz - 4096 * p : 4096, found = ~0u;
				size_t used = strlen(pages);

				for (uint32_t place = phase; place < bytes && length <= bytes - place; place += 4096) {
					if (memcmp(block + place, part + 4096 * p, length) == 0) {
						found = place;
						break;
					}
				}
				if (found == ~0u) {
					snprintf(pages + used, sizeof(pages) - used, " -");
				} else {
					snprintf(pages + used, sizeof(pages) - used, " +%#x", found);
				}
			}
			rpc_block_find(block, bytes, part, loads[l].filesz, phase, &at, &equal, &same);
			if (at == ~0u) {
				tell("cdsp: open failed:   LOAD %u (%#x bytes): does not fit in it as a whole; its pages at:%s\n", l + 1,
				    loads[l].filesz, pages);
				continue;
			}
			if (equal != 0 && loads[l].memsz > loads[l].filesz) {
				uint32_t from = at + loads[l].filesz, to = loads[l].memsz - loads[l].filesz > bytes - from ? bytes : at +
				    loads[l].memsz, left = 0;

				for (uint32_t i = from; i < to; i++) {
					left += block[i] != 0;
				}
				snprintf(bss, sizeof(bss), "; after it to memsz: %u of %u bytes not 0%s", left, to - from, to - from <
				    loads[l].memsz - loads[l].filesz ? " (the rest is past the block)" : "");
			}
			tell("cdsp: open failed:   LOAD %u (file %#x+%#x): best at +%#x, %u of its %u non-zero bytes there%s%s; its pages "
			    "at:%s\n", l + 1, loads[l].offset, loads[l].filesz, at, equal, wanted, same ? " -- THE FILE'S BYTES EXACTLY" :
			    equal == 0 ? " -- NOT IN IT" : "", bss, pages);
		}
	}
	if (file != NULL && ours) {
		void *mine = (void *)(uintptr_t)file;

		kfree_data(mine, size);
	}
}

/* Our skel's INFO (hkdsp_abi.h): 0 or an errno / the DSP's answer. */
static int
skel_info(struct hkdsp_info *info)
{
	struct rpc_arg args[1] = { { info, sizeof(*info), 0 } };
	int32_t result = -1;
	int error;

	bzero(info, sizeof(*info));
	error = rpc_call(RPC_SLOT_MAIN, skel_handle, HKDSP_SC_INFO, args, false, rpc_call_ms, &result);
	return error != 0 ? error : result;
}

static bool
step_hello(void)
{
	char dlerror[256];
	uint32_t *times = NULL, n = rpc_calls_n, done = 0;
	int32_t code = 0;
	int error;

	if (!pd_created) {
		return false;
	}
	if (uri_calc) {
		uint32_t handle = 0;
		int32_t closed;

		announce("FastRPC transport check (cdsp_uri=calc): open the Hexagon SDK's calculator example skel by its URI (the "
		    "shell's loader fetches libcalculator_skel.so from fw/cdsp through our listener), then close it -- nothing else");
		if (!rpc_remote_open(CALC_SKEL_URI, &handle, dlerror, sizeof(dlerror), &code)) {
			tell("cdsp: transport check: remotectl open of the calculator skel -> NOT OPENED, %d (%#x) (dlerror \"%s\")\n", code,
			    (uint32_t)code, dlerror);
			rpc_open_failed_look(CALC_SKEL_FILE);
			return false;
		}
		tell("cdsp: transport check: remotectl open of the calculator skel -> handle %#x (dlerror \"%s\")\n", handle, dlerror);
		closed = rpc_remote_close(handle);
		tell("cdsp: transport check: remotectl close -> %d (%#x)\n", closed, (uint32_t)closed);
		return closed == 0;
	}
	announce("FastRPC: open our skel by its URI (remotectl; the shell's loader fetches libhakios_hvx_skel.so through our "
	    "listener), its INFO (the hello), then INFO again and again, timed");
	if (!rpc_remote_open(HKDSP_SKEL_URI, &skel_handle, dlerror, sizeof(dlerror), &code)) {
		tell("cdsp: remotectl open -> NOT OPENED, %d (%#x) (dlerror \"%s\")\n", code, (uint32_t)code, dlerror);
		rpc_open_failed_look(HKDSP_SKEL_FILE);
		return false;
	}
	skel_open = true;
	tell("cdsp: remotectl open -> handle %#x (dlerror \"%s\")\n", skel_handle, dlerror);
	error = skel_info(&info_first);
	if (error != 0 || info_first.magic != HKDSP_MAGIC) {
		tell("cdsp: INFO: %d (%#x), magic %#x: NOT OUR SKEL'S ANSWER\n", error, (uint32_t)error, info_first.magic);
		return false;
	}
	tell("cdsp: INFO magic %#x v%u arch %u, imports %#x (HVX %u bytes, calls %u)\n", info_first.magic, info_first.version,
	    info_first.arch, info_first.imports, info_first.hvx_bytes, info_first.calls);
	if (n == 0 || n > 1000) {
		n = 100;
	}
	times = kalloc_data(n * sizeof(uint32_t), Z_WAITOK | Z_ZERO);
	if (times == NULL) {
		return false;
	}
	for (; done < n && !stopping; done++) {
		struct hkdsp_info info;
		uint64_t began = now_us();

		if ((error = skel_info(&info)) != 0 || info.magic != HKDSP_MAGIC) {
			break;
		}
		times[done] = (uint32_t)(now_us() - began);
	}
	if (done == n) {
		for (uint32_t i = 1; i < n; i++) {
			uint32_t t = times[i], j = i;

			for (; j > 0 && times[j - 1] > t; j--) {
				times[j] = times[j - 1];
			}
			times[j] = t;
		}
		tell("cdsp: round trip %u calls: min %u us, median %u us, max %u us\n", n, times[0], times[n / 2], times[n - 1]);
	} else {
		tell("cdsp: round trip: call %u of %u failed (%d)\n", done + 1, n, error);
	}
	kfree_data(times, n * sizeof(uint32_t));
	return done == n;
}

/* ---- step 13: HVX in 128-byte mode, the DSP's clock, VTCM (check 5) ---------------------------------------- */

static void
preview_params(struct hkdsp_isp *p, uint32_t flags)
{
	static const uint32_t gains[3] = { 1843, 1024, 1567 };   /* (synth.h's case A: m * 256) */

	bzero(p, sizeof(*p));
	p->width = FRAME_W, p->height = FRAME_H, p->stride = FRAME_STRIDE;
	p->bayer = 0;
	p->black = 64;
	for (int i = 0; i < 3; i++) {
		p->gain_q8[i] = gains[i];
	}
	p->out_width = PIC_W;
	p->first_row = 0, p->end_row = PIC_H;
	p->y_stride = PIC_W, p->uv_stride = PIC_W;
	p->flags = flags;
}

/* check 5 and 6's buffers, mapped into the window once; the frame made up into its own */
static bool
bufs_make(void)
{
	if (bufs.ready) {
		return true;
	}
	if ((bufs.raw = rpc_memory(FRAME_BYTES, &bufs.raw_at)) == NULL ||
	    (bufs.a = rpc_memory(ADD_BYTES, &bufs.a_at)) == NULL || (bufs.b = rpc_memory(ADD_BYTES, &bufs.b_at)) == NULL ||
	    (bufs.sum = rpc_memory(ADD_BYTES, &bufs.sum_at)) == NULL) {
		printf("cdsp: %u: no memory, or no room in the window, for the test's buffers\n", step);
		return false;
	}
	for (unsigned r = 0; r < ROADS; r++) {
		if ((bufs.y[r] = rpc_memory(PIC_Y_BYTES, &bufs.y_at[r])) == NULL ||
		    (bufs.uv[r] = rpc_memory(PIC_UV_BYTES, &bufs.uv_at[r])) == NULL) {
			printf("cdsp: %u: no memory, or no room in the window, for the pictures\n", step);
			return false;
		}
	}
	synth_frame(bufs.raw, FRAME_W, FRAME_H, FRAME_STRIDE, 0x9e3779b9u + 0x85ebca6bu);      /* (synth.h's SYNTH_SEED(1)) */
	bufs.ready = true;
	return true;
}

/* PREVIEW_NV12 of the made-up frame by one road into that road's picture: 0 or an errno / the DSP's answer */
static int
preview_road(unsigned road)
{
	static const uint32_t flags[ROADS] = { 0, HKDSP_ISP_GATHER, HKDSP_ISP_SCALAR };
	static uint8_t gamma[4096];
	struct hkdsp_isp p;
	struct rpc_arg args[5];
	int32_t result = -1;
	uint64_t began;
	int error;

	synth_gamma(gamma);
	preview_params(&p, flags[road]);
	memset(bufs.y[road], 0xa5, PIC_Y_BYTES);
	memset(bufs.uv[road], 0xa5, PIC_UV_BYTES);
	args[0] = (struct rpc_arg){ &p, sizeof(p), 0 };
	args[1] = (struct rpc_arg){ bufs.raw, FRAME_BYTES, bufs.raw_at };
	args[2] = (struct rpc_arg){ gamma, sizeof(gamma), 0 };
	args[3] = (struct rpc_arg){ bufs.y[road], PIC_Y_BYTES, bufs.y_at[road] };
	args[4] = (struct rpc_arg){ bufs.uv[road], PIC_UV_BYTES, bufs.uv_at[road] };
	began = now_us();
	error = rpc_call(RPC_SLOT_MAIN, skel_handle, HKDSP_SC_PREVIEW_NV12, args, false, rpc_call_ms * 2, &result);
	bufs.preview_us[road] = (uint32_t)(now_us() - began);
	return error != 0 ? error : result;
}

static bool
step_hvx(void)
{
	struct hkdsp_info a, b;
	uint64_t pcycles, ticks;
	int error;

	if (!skel_open) {
		return false;
	}
	announce("our skel's word on HVX (qurt_hvx_lock in 128-byte mode, inside INFO), the DSP's clock from two INFOs 100 ms "
	    "apart, and VTCM: a PREVIEW by vgather, which asks for 16 KB of it (HAP_request_VTCM)");
	tell("cdsp: HVX lock %d, mode %u (%s), units %#x\n", info_first.hvx_lock, info_first.hvx_mode, info_first.hvx_mode == 1 ?
	    "128B" : info_first.hvx_mode == ~0u ? "qurt_hvx_get_mode not exported" : "NOT 128B", info_first.hvx_units);
	if ((error = skel_info(&a)) != 0) {
		return false;
	}
	sleep_ms(100);
	if ((error = skel_info(&b)) != 0) {
		return false;
	}
	pcycles = b.pcycles - a.pcycles;
	ticks = b.utimer - a.utimer;
	if (ticks != 0) {
		/* (MHz = pcycles / (ticks / 19.2 MHz) / 1e6 = pcycles * 192 / ticks / 10) */
		tell("cdsp: DSP clock ~%llu MHz (%llu pcycles in %llu ticks of its 19.2 MHz timer; no power vote: HAP_power_set is "
		    "not asked)\n", pcycles * 192 / ticks / 10, pcycles, ticks);
	} else {
		tell("cdsp: DSP clock: its timer did not move between two INFOs (%llu, %llu)\n", a.utimer, b.utimer);
	}
	if (!bufs_make()) {
		return false;
	}
	error = preview_road(ROAD_GATHER);
	if (error != 0) {
		tell("cdsp: PREVIEW by vgather: %d (%#x)\n", error, (uint32_t)error);
		return false;
	}
	if ((error = skel_info(&b)) != 0) {
		return false;
	}
	tell("cdsp: VTCM %u B%s (PREVIEW by vgather in %u us)\n", b.vtcm_bytes, b.vtcm_bytes ? "" :
	    ": none given to an unsigned process -- the PREVIEW ran with plain gamma loads", bufs.preview_us[ROAD_GATHER]);
	return info_first.hvx_lock == 0 && info_first.hvx_mode == 1;
}

/* ---- step 14: buffers mapped into the context, no copy: ADD_U8 and PREVIEW (check 6) ------------------------ */

static bool
step_buffers(void)
{
	struct rpc_arg args[3];
	uint32_t s = 0x2545f491u, wrong = 0, ys = 0, uvs = 0, ysg = 0, uvsg = 0;
	int32_t result = -1;
	uint64_t began, took;
	int error;

	if (!skel_open || !bufs_make()) {
		return false;
	}
	announce("ADD_U8 on 1 MiB buffers mapped into the compute context (no copy), checked against the CPU; PREVIEW_NV12 of a "
	    "made-up RAW10 frame by HVX and by the plain road, compared byte for byte");
	for (uint32_t i = 0; i < ADD_BYTES; i++) {
		uint32_t r = synth_rand(&s);

		bufs.a[i] = (uint8_t)r;
		bufs.b[i] = (uint8_t)(r >> 8);
	}
	memset(bufs.sum, 0x5a, ADD_BYTES);
	args[0] = (struct rpc_arg){ bufs.a, ADD_BYTES, bufs.a_at };
	args[1] = (struct rpc_arg){ bufs.b, ADD_BYTES, bufs.b_at };
	args[2] = (struct rpc_arg){ bufs.sum, ADD_BYTES, bufs.sum_at };
	began = now_us();
	error = rpc_call(RPC_SLOT_MAIN, skel_handle, HKDSP_SC_ADD_U8, args, false, rpc_call_ms, &result);
	took = now_us() - began;
	if (error != 0 || result != 0) {
		tell("cdsp: ADD_U8 1 MiB: %d (%#x)\n", error != 0 ? error : result, (uint32_t)(error != 0 ? error : result));
		return false;
	}
	for (uint32_t i = 0; i < ADD_BYTES; i++) {
		uint32_t want = bufs.a[i] + bufs.b[i];

		wrong += bufs.sum[i] != (want > 255 ? 255 : want);
	}
	tell("cdsp: ADD_U8 1 MiB: %s, %llu us\n", wrong == 0 ? "identical to the CPU's" : "BYTES DIFFER FROM THE CPU'S", took);
	if (wrong != 0) {
		printf("cdsp: %u: ADD_U8: %u of %u bytes differ\n", step, wrong, ADD_BYTES);
		return false;
	}
	if ((error = preview_road(ROAD_HVX)) != 0 || (error = preview_road(ROAD_PLAIN)) != 0) {
		tell("cdsp: PREVIEW_NV12: %d (%#x)\n", error, (uint32_t)error);
		return false;
	}
	for (uint32_t i = 0; i < PIC_Y_BYTES; i++) {
		ys += bufs.y[ROAD_HVX][i] != bufs.y[ROAD_PLAIN][i];
		ysg += bufs.y[ROAD_GATHER][i] != bufs.y[ROAD_PLAIN][i];
	}
	for (uint32_t i = 0; i < PIC_UV_BYTES; i++) {
		uvs += bufs.uv[ROAD_HVX][i] != bufs.uv[ROAD_PLAIN][i];
		uvsg += bufs.uv[ROAD_GATHER][i] != bufs.uv[ROAD_PLAIN][i];
	}
	tell("cdsp: PREVIEW_NV12 synthetic %ux%u -> %ux%u: HVX %s DSP plain road (%u us HVX, %u us plain); by vgather %s\n",
	    FRAME_W, FRAME_H, PIC_W, PIC_H, ys + uvs == 0 ? "=" : "!=", bufs.preview_us[ROAD_HVX], bufs.preview_us[ROAD_PLAIN],
	    ysg + uvsg == 0 ? "= too" : "DIFFERS");
	if (ys + uvs + ysg + uvsg != 0) {
		printf("cdsp: %u: PREVIEW: Y %u and CbCr %u bytes differ by HVX, Y %u and CbCr %u by vgather\n", step, ys, uvs, ysg, uvsg);
	}
	lck_mtx_lock(&hakios_smmu_lock);
	rpc_space_faults();
	lck_mtx_unlock(&hakios_smmu_lock);
	return ys + uvs + ysg + uvsg == 0 && smmu_faults == 0;
}

/* ---- (P6.4) the camera's service: PREVIEW2 through the camera's slot, the S1 self-test --------------------------- */

/*
 * One PREVIEW2 (devices/redmi-k40/dsp/isp2_hvx.c) through the camera's slot, for the camera and the self-test: the
 * parameters and the gamma table copied into the slot's buffer, the frame and the two planes in fixed slots already --
 * the frame untouched by the processors (no cache upkeep), the planes cleaned and invalidated around the call by
 * rpc_call_ex(). The call blocks at once (it takes tens of milliseconds). Not answered in timeout_ms: the slot is
 * poisoned (rpc_call_ex()) and the camera's road given up for the boot -- the DSP may still read the frame's place and
 * write the surface, which therefore stay mapped and are never given back (the camera's side keeps them).
 */
static int
camera_call(const void *params, uint32_t params_bytes, const uint8_t *gamma, vm_offset_t frame, uint64_t frame_at,
    uint32_t frame_bytes, vm_offset_t y, uint64_t y_at, uint32_t y_bytes, vm_offset_t uv, uint64_t uv_at, uint32_t uv_bytes,
    uint32_t timeout_ms, int32_t *result)
{
	struct rpc_arg args[5] = {
		{ (void *)(uintptr_t)params, params_bytes, 0, false },
		{ (void *)(uintptr_t)frame, frame_bytes, frame_at, true },
		{ (void *)(uintptr_t)gamma, 4096, 0, false },
		{ (void *)(uintptr_t)y, y_bytes, y_at, false },
		{ (void *)(uintptr_t)uv, uv_bytes, uv_at, false },
	};
	int error;

	if (!skel_open || camera_off || rpc_gone || stopping) {
		return ENXIO;
	}
	error = rpc_call_ex(RPC_SLOT_CAMERA, skel_handle, HKDSP_SC_PREVIEW2, args, false, timeout_ms, true, result);
	if (error == ETIMEDOUT) {
		camera_off = true;
		camera_ready = false;
		tell("cdsp: camera: PREVIEW2 NOT ANSWERED within %u ms: the DSP's road is given up for this boot (the slot, the "
		    "frame's place and the picture's surface are never used or given back again)\n", timeout_ms);
	}
	return error;
}

int
hakios_cdsp_camera_state(void)
{
	if (!camera_dsp || !hakios_cdsp_active) {
		return HAKIOS_CDSP_CAMERA_OFF;
	}
	if (camera_off || stopping) {
		return HAKIOS_CDSP_CAMERA_GONE;
	}
	return camera_ready ? HAKIOS_CDSP_CAMERA_READY : HAKIOS_CDSP_CAMERA_STARTING;
}

int
hakios_cdsp_camera_render(const void *params, uint32_t params_bytes, const uint8_t *gamma, vm_offset_t frame,
    uint64_t frame_at, uint32_t frame_bytes, vm_offset_t y, uint64_t y_at, uint32_t y_bytes, vm_offset_t uv, uint64_t uv_at,
    uint32_t uv_bytes, uint32_t timeout_ms, int32_t *result)
{
	if (!camera_ready) {
		return ENXIO;
	}
	return camera_call(params, params_bytes, gamma, frame, frame_at, frame_bytes, y, y_at, y_bytes, uv, uv_at, uv_bytes,
	           timeout_ms, result);
}

/*
 * cdsp_selftest=1 (S1, after check 6): PREVIEW2 at the camera's real size through the camera's slot and the fixed
 * slots, as the camera will call it -- hkdsp_abi.h's self-test picture: a made-up 4000x3000 RAW10 frame (15 MB, in
 * the first ring slot) to a 1504x1128 420f picture (the first surface slot), turned, lens-shaded, through a colour
 * matrix; timed with 16, 64 and 128 KB of VTCM asked for (INFO says what was given), by plain gathers and by the
 * plain road; every road's bytes compared with the first's and their checksum with dsp-check's (HKDSP_SELFTEST_SUM,
 * what qemu-hexagon computes); the DSP's clock read inside one busy call (CLOCK).
 */
#define SELFTEST_FRAME_BYTES    (5000u * 3000u)
#define SELFTEST_Y_BYTES        (HKDSP_SELFTEST_W * HKDSP_SELFTEST_H)
#define SELFTEST_PICTURE_BYTES  (SELFTEST_Y_BYTES + SELFTEST_Y_BYTES / 2)
#define SELFTEST_RUNS           5

static void
selftest_clock(void)
{
	struct hkdsp_clock_ask ask = { 192000, ~0u };   /* (10 ms of the 19.2 MHz timer) */
	struct hkdsp_clock c;
	struct rpc_arg args[2] = { { &ask, sizeof(ask), 0, false }, { &c, sizeof(c), 0, false } };
	int32_t result = -1;
	int error;

	bzero(&c, sizeof(c));
	error = rpc_call(RPC_SLOT_MAIN, skel_handle, HKDSP_SC_CLOCK, args, false, rpc_call_ms, &result);
	if (error != 0 || result != 0) {
		tell("cdsp: self-test: CLOCK: %d (%#x)\n", error != 0 ? error : result, (uint32_t)(error != 0 ? error : result));
	} else if (c.ticks == 0) {
		tell("cdsp: self-test: CLOCK: the DSP's timer did not move in %u turns\n", c.loops);
	} else {
		tell("cdsp: self-test: DSP clock ~%llu MHz inside one busy call (%llu pcycles in %llu ticks of its 19.2 MHz timer; "
		    "%u turns of a loop, %llu a microsecond)\n", c.pcycles * 192 / c.ticks / 10, c.pcycles, c.ticks, c.loops,
		    (uint64_t)c.loops * 192 / c.ticks / 10);
	}
}

static void
selftest(void)
{
	static const struct {
		const char *name;
		uint32_t vtcm, flags, runs, timeout_ms;
	} roads[] = {
		{ "HVX, 16 KB of VTCM asked for", 16384, 0, SELFTEST_RUNS, 2000 },
		{ "HVX, 64 KB of VTCM asked for", 65536, 0, SELFTEST_RUNS, 2000 },
		{ "HVX, 128 KB of VTCM asked for", 131072, 0, SELFTEST_RUNS, 2000 },
		{ "HVX, plain gathers (no VTCM)", 16384, HKDSP_ISP2_NO_VTCM, 3, 2000 },
		{ "the plain road (no HVX)", 16384, HKDSP_ISP_SCALAR, 1, 10000 },
	};
	vm_offset_t frame = 0, picture = 0;
	uint64_t frame_alloc = round_page(SELFTEST_FRAME_BYTES), picture_alloc = round_page(SELFTEST_PICTURE_BYTES);
	uint64_t frame_at = 0, picture_at = 0;
	uint8_t *params = NULL, *first = NULL, *gamma = NULL;
	uint32_t best_us = ~0u, differ_total = 0, sums_bad = 0, faults_before = smmu_faults;
	bool failed = false, hung = false;

	announce("(cdsp_selftest) PREVIEW2 at the camera's real size through the camera's slot: a made-up 4000x3000 RAW10 frame "
	    "(15 MB, the first ring slot) to a 1504x1128 420f picture (the first surface slot), timed with 16, 64 and 128 KB of "
	    "VTCM asked for, by plain gathers and by the plain road, each picture compared; the DSP's clock in one busy call");
	if (kmem_alloc(kernel_map, &frame, frame_alloc, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		frame = 0;
	}
	if (kmem_alloc(kernel_map, &picture, picture_alloc, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		picture = 0;
	}
	params = kalloc_data(HKDSP_SELFTEST_PARAMS, Z_WAITOK | Z_ZERO);
	first = kalloc_data(SELFTEST_PICTURE_BYTES, Z_WAITOK);
	gamma = kalloc_data(4096, Z_WAITOK);
	if (frame == 0 || picture == 0 || params == NULL || first == NULL || gamma == NULL) {
		tell("cdsp: self-test: no memory for it: not done\n");
		failed = true;
		goto out;
	}
	synth_frame((uint8_t *)frame, 4000, 3000, 5000, 0x9e3779b9u);         /* (synth.h's SYNTH_SEED(0): frame 0) */
	rpc_clean(frame, SELFTEST_FRAME_BYTES);         /* (written by a processor once; then untouched, as the camera's) */
	synth_gamma(gamma);
	hkdsp_selftest_params(params);
	frame_at = hakios_cdsp_map_fixed(0, frame, frame_alloc);
	picture_at = hakios_cdsp_map_fixed(RPC_RING_SLOTS, picture, picture_alloc);
	if (frame_at == 0 || picture_at == 0) {
		tell("cdsp: self-test: the fixed slots could not be written (window %u MB): not done\n", rpc_thirds * 2);
		failed = true;
		goto out;
	}
	tell("cdsp: self-test: the frame, %u B, at %#llx (ring slot 0); the picture, %u B, at %#llx (surface slot 0)\n",
	    SELFTEST_FRAME_BYTES, frame_at, SELFTEST_PICTURE_BYTES, picture_at);
	selftest_clock();
	for (unsigned r = 0; r < sizeof(roads) / sizeof(roads[0]) && !failed && !stopping; r++) {
		struct hkdsp_isp2 *p = (struct hkdsp_isp2 *)(void *)params;
		struct hkdsp_info info;
		uint32_t us[SELFTEST_RUNS] = { 0 }, n = 0, sum, differ = 0;

		p->vtcm_bytes = roads[r].vtcm;
		p->flags = HKDSP_ISP2_LSC | roads[r].flags;
		for (; n < roads[r].runs; n++) {
			int32_t result = -1;
			uint64_t began;
			int error;

			memset((void *)picture, 0xa5, SELFTEST_PICTURE_BYTES);
			began = now_us();
			error = camera_call(params, HKDSP_SELFTEST_PARAMS, gamma, frame, frame_at, SELFTEST_FRAME_BYTES, picture,
			    picture_at, SELFTEST_Y_BYTES, picture + SELFTEST_Y_BYTES, picture_at + SELFTEST_Y_BYTES, SELFTEST_Y_BYTES / 2,
			    roads[r].timeout_ms, &result);
			us[n] = (uint32_t)(now_us() - began);
			if (error != 0 || result != 0) {
				tell("cdsp: self-test: %s: %s %d (%#x) after %u us\n", roads[r].name, error != 0 ? "the call failed," :
				    "the skel answered", error != 0 ? error : result, (uint32_t)(error != 0 ? error : result), us[n]);
				failed = true;
				hung = error == ETIMEDOUT;
				break;
			}
		}
		if (failed) {
			break;
		}
		for (uint32_t i = 1; i < n; i++) {
			uint32_t t = us[i], j = i;

			for (; j > 0 && us[j - 1] > t; j--) {
				us[j] = us[j - 1];
			}
			us[j] = t;
		}
		sum = hkdsp_fnv1a(HKDSP_FNV1A_START, (const uint8_t *)picture, SELFTEST_PICTURE_BYTES);
		if (r == 0) {
			memcpy(first, (const void *)picture, SELFTEST_PICTURE_BYTES);
		} else {
			for (uint32_t i = 0; i < SELFTEST_PICTURE_BYTES; i++) {
				differ += first[i] != ((const uint8_t *)picture)[i];
			}
		}
		differ_total += differ;
		sums_bad += sum != HKDSP_SELFTEST_SUM;
		if (roads[r].flags == 0 && us[0] < best_us) {
			best_us = us[0];
		}
		bzero(&info, sizeof(info));
		(void)skel_info(&info);
		tell("cdsp: self-test: %s: %u B of VTCM given; %u calls: min %u, median %u, max %u us; checksum %#x (%s)%s\n",
		    roads[r].name, info.vtcm_bytes, n, us[0], us[n / 2], us[n - 1], sum, sum == HKDSP_SELFTEST_SUM ?
		    "= dsp-check's" : "NOT dsp-check's", r == 0 ? "" : differ == 0 ? ", the first road's bytes" :
		    ", BYTES DIFFER FROM THE FIRST ROAD'S");
	}
	lck_mtx_lock(&hakios_smmu_lock);
	rpc_space_faults();
	lck_mtx_unlock(&hakios_smmu_lock);
	failed = failed || differ_total != 0 || sums_bad != 0 || smmu_faults != faults_before;
	tell("cdsp: self-test %s: the fastest picture %u.%03u ms by HVX (%u a second from the DSP alone; 30 a second needs "
	    "under 33 ms), %u bytes differ between the roads, %u checksums not dsp-check's (%#x), SMMU %s\n",
	    failed ? "FAILED" : "PASSED", best_us == ~0u ? 0 : best_us / 1000, best_us == ~0u ? 0 : best_us % 1000,
	    best_us == ~0u || best_us == 0 ? 0 : 1000000 / best_us, differ_total, sums_bad, HKDSP_SELFTEST_SUM,
	    smmu_faults != faults_before ? "FAULTS (above)" : "no faults");
out:
	if (hung) {
		tell("cdsp: self-test: a call not answered: its frame and picture stay mapped and are never given back\n");
	} else {
		if (frame_at != 0) {
			hakios_cdsp_unmap_fixed(0);
		}
		if (picture_at != 0) {
			hakios_cdsp_unmap_fixed(RPC_RING_SLOTS);
		}
		if (frame != 0) {
			kmem_free(kernel_map, frame, frame_alloc);
		}
		if (picture != 0) {
			kmem_free(kernel_map, picture, picture_alloc);
		}
	}
	if (params != NULL) {
		kfree_data(params, HKDSP_SELFTEST_PARAMS);
	}
	if (first != NULL) {
		kfree_data(first, SELFTEST_PICTURE_BYTES);
	}
	if (gamma != NULL) {
		kfree_data(gamma, 4096);
	}
}

/* ---- the steps, and their end -------------------------------------------------------------------------- */

static bool (*const steps[STEPS])(void) = {
	step_survey, step_firmware, step_mailbox, step_header, step_image, step_our_item, step_start,  /* check 1 */
	step_queues, step_link, step_channels,                                                          /* check 2 */
	step_pd,                                                                                        /* check 3 */
	step_hello,                                                                                     /* check 4 */
	step_hvx,                                                                                       /* check 5 */
	step_buffers,                                                                                   /* check 6 */
};
static const char *const check_names[CHECKS] = {
	"TrustZone takes and starts the image", "SMP2P, GLINK and the FastRPC channel", "an unsigned process created",
	"our skel answers", "HVX in 128-byte mode", "buffers mapped into the compute context",
};

static volatile bool run_alive;         /* the run's thread has not ended */

/*
 * The orderly end, whatever happened (cdsp_stage=N's too): our skel closed and the process released while the DSP
 * still answers, then the DSP stopped (stop-ack) and shut down by TrustZone, the SMMU context put back. Under dsp_lock.
 */
static void
cdsp_end(const char *why)
{
	bool down;

	lck_mtx_lock(&dsp_lock);
	if (!dsp_started) {
		lck_mtx_unlock(&dsp_lock);
		return;
	}
	if (!stopping && !rpc_gone) {
		if (skel_open) {
			rpc_remote_close(skel_handle);
		}
		if (pd_created) {
			int32_t pid = RPC_PID, result = -1;
			struct rpc_arg args[1] = { { &pid, sizeof(pid), 0 } };
			int error = rpc_call(RPC_SLOT_MAIN, RPC_INIT_HANDLE, RPC_SCALARS(RPC_INIT_RELEASE, 1, 0), args, true, rpc_call_ms,
			    &result);

			printf("cdsp: rpc: INIT_RELEASE of our process: %d, %d (%#x)\n", error, result, (uint32_t)result);
		}
	}
	if (rpc_space.on) {
		lck_mtx_lock(&hakios_smmu_lock);
		rpc_space_faults();
		lck_mtx_unlock(&hakios_smmu_lock);
	}
	tell("cdsp: rpc: %u calls of ours, %u of the DSP's answered (%u with an error, %u not known here)\n", rpc_count.calls,
	    rpc_count.served, rpc_count.failed, rpc_count.unknown);
	down = dsp_shutdown(why);
	msgd_stop();                    /* (done already if TrustZone shut it down: rpc_heap_free(); else its last look here) */
	for (unsigned ms = 0; ms < 2000 && rpc_listening; ms++) {
		sleep_ms(1);
	}
	tell("cdsp: stopped (%s), %s, %s\n", stopped_by_its_word ? "stop-ack" : "NO STOP-ACK", down ? "SMMU context released" :
	    "TRUSTZONE DID NOT SHUT IT DOWN: its stream blocked, its memory kept", smmu_faults ? "SMMU FAULTS (above)" : "no faults");
	pd_created = skel_open = false;
	bufs.ready = false;
	lck_mtx_unlock(&dsp_lock);
}

static void
cdsp_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t done = 0, delay = 0;
	uint64_t began = now_us();

	/* (the firmware may be on the root file system: a minute at most; cdsp_delay=S: S seconds more) */
	for (unsigned waited = 0; waited < 300 && rootvnode == NULLVP; waited++) {
		sleep_ms(200);
	}
	if (PE_parse_boot_argn("cdsp_delay", &delay, sizeof(delay)) && delay != 0 && delay <= 600) {
		sleep_ms(delay * 1000);
	}
	{
		unsigned last_check = CHECKS;

		for (unsigned c = 0; c < CHECKS; c++) {
			if (check_end[c] == last_step) {
				last_check = c + 1;
			}
		}
		tell("cdsp: the compute DSP's checks begin: up to check %u (step %u)%s\n", last_check, last_step,
		    quiet ? " (cdsp_quiet)" : "");
	}
	for (step = 1; step <= last_step && !stopping; step++) {
		if (!steps[step - 1]()) {
			printf("cdsp: step %u: FAILED; the steps after it are not attempted\n", step);
			break;
		}
		printf("cdsp: step %u: done\n", step);
		done = step;
	}
	for (unsigned c = 0; c < CHECKS && check_end[c] <= last_step; c++) {
		bool passed = done >= check_end[c];

		tell("cdsp: check %u (%s): %s\n", c + 1, c == 3 && uri_calc ? "transport check: the SDK's calculator skel opened and "
		    "closed, cdsp_uri=calc" : check_names[c], passed ? "PASSED" : "FAILED");
		if (!passed) {
			break;
		}
	}
	step = done;
	new_from = STEPS + 1;
	if (done == STEPS && selftest_mode != 0 && !stopping) {
		selftest();
	}
	if (done == STEPS && camera_dsp && !stopping && !camera_off) {
		/*
		 * (P6.4) service mode: no cdsp_end() -- the DSP, our process, our skel, the listener and the link stay up for the
		 * camera's pictures until the run ends (hakios_cdsp_stop(), or the panic's hakios_cdsp_quiesce(), as before)
		 */
		camera_ready = true;
		tell("cdsp: service mode (camera_dsp=1): READY -- the DSP, our process and skel stay up for the camera's pictures "
		    "until the run ends; the camera's calls in slot %u, %u MB of addresses (3 ring slots of 16 MB, 12 surface "
		    "slots of 4 MB); %llu ms after the start\n", RPC_SLOT_CAMERA, rpc_thirds * 2, (now_us() - began) / 1000);
		run_alive = false;
		thread_terminate(current_thread());
		return;
	}
	if (camera_dsp) {
		camera_off = true;
		tell("cdsp: camera_dsp=1: no service mode (%s): the camera's pictures stay on the CPU for this boot\n",
		    stopping ? "the run is ending" : done != STEPS ? "the checks did not all pass, or cdsp_stage cut them short" :
		    "the self-test's call was not answered");
	}
	cdsp_end(done == last_step ? "the checks are over" : "a check failed");
	tell("cdsp: over after step %u of %u, %llu ms; %s\n", done, last_step, (now_us() - began) / 1000, last_write);
	run_alive = false;
	thread_terminate(current_thread());
}

/* When the run ends in order (loader_return.c, hakios.input.c; only with cdsp=1): the DSP, if it runs, shut down. */
void
hakios_cdsp_stop(void)
{
	stopping = true;
	camera_ready = false;                   /* (P6.4: the camera's calls end here; service mode's DSP goes down below) */
	rpc_end();                              /* (a call that waits gives up: the run's thread does its own end) */
	for (unsigned ms = 0; ms < 8000 && run_alive; ms++) {
		sleep_ms(1);
	}
	lck_mtx_lock(&dsp_lock);
	if (dsp_started) {
		bool down;

		shutdown_frees = !run_alive;    /* (memory the run's thread may still look at is not given back from here) */
		down = dsp_shutdown("the run is about to end");
		msgd_stop();
		tell("cdsp: the compute DSP is off: it %s, and TrustZone %s\n", stopped_by_its_word ? "stopped when asked" :
		    "DID NOT SAY IT HAD STOPPED", down ? "has shut it down" : "DID NOT SHUT IT DOWN");
	}
	lck_mtx_unlock(&dsp_lock);
	if (cdsp_history_at != 0) {
		lck_mtx_lock(&say_lock);
		history_tell();
		lck_mtx_unlock(&say_lock);
	}
}

/* The same on a panic's way back to the loader: one processor, interrupts off, no lock, no sleep but delays. */
void
hakios_cdsp_quiesce(void)
{
	if (!dsp_started) {
		return;
	}
	leaving = true;
	new_from = ~0u;
	dsp_shutdown("the kernel is on its way back to the loader");
}

/*
 * cdsp=1 (the caller has tested the boot-arg; hakios.input.c): the checks on a thread of their own, after the root
 * is mounted. Boot-args (all of them only with cdsp=1):
 *   cdsp_stage=N     stop after check N (1-6), with the orderly stop       cdsp_wait=S     "ready" waited for (5 s)
 *   cdsp_again=1     start a DSP that a kernel before left without stop-ack (it reset the phone with the Wi-Fi's DSP)
 *   cdsp_ipcc=1      enable the DSP's IPCC signals (default: read from the shared memory only)
 *   cdsp_cx=N        cx.lvl corner while it boots (384; 0: no vote)        cdsp_pause=MS   wait after each announcement (500)
 *   cdsp_cb_sid=0x.. cdsp_cb_mask=0x..: the SMMU stream (0x1001, 0x460)    cdsp_calls=N    check 4's round trips (100)
 *   cdsp_call_ms=MS  a call's time limit (5000)                            cdsp_create_in=4: INIT_CREATE with 4 inputs
 *   cdsp_quiet=1     the steps' lines to the kernel's log only             cdsp_delay=S    S seconds after the root
 *   cdsp_msgd=1      the DSP's own words (FARF / HAP_debug, via the shell's adspmsgd) said as "cdsp: dsp says: ...";
 *                    cdsp_msgd=0x...: that level filter instead of 0x1f001f (bit N: HAP level N)
 * Check 4's suspects (12-12; off, but cdsp_map_align is on since 12-13): cdsp_initmem_mb=N cdsp_vapps=1 (rpc_call()'s comment), cdsp_map_align cdsp_cached=1
 * (rpc_space_map()'s), cdsp_fd100=1 (rpc_fd_base), cdsp_uri=calc (the SDK's calculator skel: a transport check, CALC_SKEL_URI).
 * When remotectl open fails, rpc_open_failed_look() says what our side can see, always.
 * (P6.4) camera_dsp=1: the camera's pictures on the DSP -- service mode after check 6 (bsd/dev/hakios.camera.c asks);
 * cdsp_selftest=1: S1's self-test after check 6 (selftest()), then service mode with camera_dsp=1, else the orderly end.
 */
void
hakios_cdsp_init(void)
{
	uint32_t on = 0, stage = 0, value;
	char stage_text[24] = "", msgd_text[56] = "", uri_text[16] = "";
	thread_t thread;

	if (!PE_parse_boot_argn("cdsp", &on, sizeof(on)) || on != 1 || hakios_cdsp_active) {
		return;
	}
	if (pe_arm_get_soc_base_phys() != HAKIOS_SOC_BASE) {
		printf("cdsp: cdsp=1 is for the phone's compute DSP, and this is not the phone\n");
		return;
	}
	/* pil_cdsp_region on THIS phone: board_pil_cdsp=0x... board_pil_cdsp_size=0x... (tools/dt-regions.py), else the dt's */
	cdsp_memory = (uint32_t)hakios_board_addr("pil_cdsp", HAKIOS_CDSP_MEMORY);
	cdsp_memory_size = hakios_board_number("pil_cdsp_size", HAKIOS_CDSP_SIZE);
	if (PE_parse_boot_argn("cdsp_stage", &stage, sizeof(stage)) && stage >= 1 && stage <= CHECKS) {
		last_step = check_end[stage - 1];
		snprintf(stage_text, sizeof(stage_text), ", cdsp_stage=%u", stage);
	}
	PE_parse_boot_argn("cdsp_pause", &pause_ms, sizeof(pause_ms));
	PE_parse_boot_argn("cdsp_cx", &cx_corner, sizeof(cx_corner));
	PE_parse_boot_argn("cdsp_calls", &rpc_calls_n, sizeof(rpc_calls_n));
	PE_parse_boot_argn("cdsp_vadsp32", &rpc_vadsp32, sizeof(rpc_vadsp32));
	PE_parse_boot_argn("cdsp_vapps", &rpc_vapps_ours, sizeof(rpc_vapps_ours));
	if (PE_parse_boot_argn("cdsp_initmem_mb", &value, sizeof(value)) && value >= 1 && value <= 16) {
		rpc_init_memory = value << 20;
	}
	if (PE_parse_boot_argn("cdsp_call_ms", &value, sizeof(value)) && value >= 100 && value <= 60000) {
		rpc_call_ms = value;
	}
	if (PE_parse_boot_argn("cdsp_cb_sid", &value, sizeof(value)) && value != 0 && value <= 0x7fff) {
		rpc_stream = value;
	}
	if (PE_parse_boot_argn("cdsp_cb_mask", &value, sizeof(value)) && value <= 0x7fff) {
		rpc_mask = value;
	}
	if (PE_parse_boot_argn("cdsp_create_in", &value, sizeof(value)) && (value == 4 || value == 6)) {
		create_inputs = value;
	}
	if (PE_parse_boot_argn("cdsp_msgd", &value, sizeof(value)) && value != 0) {
		msgd_filter = value == 1 ? MSGD_FILTER : value;
	}
	/* (12-13) ON with cdsp=1: check 4 passed only with it -- every mapping aligned to its size, as Linux's allocator places
	 * them (notes/cdsp-bringup-design.md section 14); cdsp_map_align=0 = the old placement, 4 KB apart */
	value = 1;
	(void)PE_parse_boot_argn("cdsp_map_align", &value, sizeof(value));
	rpc_map_align = value <= 3 ? value : 1;  /* (0 none, 1 all, 2 the process's memory only, 3 apps_mem's blocks only) */
	rpc_cached = option("cdsp_cached");
	rpc_fd_base = option("cdsp_fd100") ? 100 : 0;
	if (PE_parse_boot_arg_str("cdsp_uri", uri_text, sizeof(uri_text)) && uri_text[0] != 0) {
		uri_calc = strcmp(uri_text, "calc") == 0;
		if (uri_calc && last_step > check_end[3]) {
			last_step = check_end[3];       /* (a transport check: nothing after step 12) */
		}
	}
	quiet = option("cdsp_quiet");
	camera_dsp = option("camera_dsp");
	(void)PE_parse_boot_argn("cdsp_selftest", &selftest_mode, sizeof(selftest_mode));
	camera_parts = camera_dsp || selftest_mode != 0;
	rpc_thirds = camera_parts ? RPC_THIRDS_CAMERA : RPC_THIRDS;
	if (camera_parts && last_step != STEPS) {
		tell("cdsp: camera_dsp / cdsp_selftest want all six checks: cdsp_stage=%u leaves no service mode and no self-test\n",
		    stage);
	}
	cdsp_history = kalloc_data(CDSP_HISTORY, Z_WAITOK | Z_ZERO);
	hakios_cdsp_active = 1;
	run_alive = true;
	if (kernel_thread_start(cdsp_thread, NULL, &thread) != KERN_SUCCESS) {
		run_alive = false;
		printf("cdsp: no thread: the compute DSP is not brought up\n");
		return;
	}
	thread_set_thread_name(thread, "cdsp:checks");
	thread_deallocate(thread);
	if (msgd_filter != 0) {
		snprintf(msgd_text, sizeof(msgd_text), ", cdsp_msgd: the DSP's log, filter %#x", msgd_filter);
	}
	tell("cdsp: the compute DSP's checks start once the root is mounted (cdsp=1%s%s): region %#x+%#x, cx %u, stream %#x mask "
	    "%#x, INIT_CREATE with %u inputs -- not run on the phone before: the owner watches\n", stage_text, msgd_text, cdsp_memory,
	    cdsp_memory_size, cx_corner, rpc_stream, rpc_mask, create_inputs);
	if (camera_parts) {
		tell("cdsp: P6.4: %s%s -- a 128 MB window with fixed slots, a third slot of calls for the camera; then %s\n",
		    camera_dsp ? "camera_dsp=1" : "", selftest_mode != 0 ? (camera_dsp ? ", cdsp_selftest" : "cdsp_selftest") : "",
		    camera_dsp ? "service mode for the camera after check 6" : "the self-test after check 6, then the orderly end");
	}
	if (rpc_map_align || rpc_cached || rpc_fd_base != 0 || uri_text[0] != 0) {
		tell("cdsp: check 4's switches: cdsp_map_align %u, cdsp_cached %u, cdsp_fd100 %u, cdsp_uri %s%s\n",
		    (unsigned)rpc_map_align, (unsigned)rpc_cached, (unsigned)(rpc_fd_base != 0), uri_text[0] != 0 ? uri_text : "(ours)",
		    uri_text[0] == 0 ? "" : uri_calc ? ": the SDK's calculator skel, a transport check -- the run ends after step 12" :
		    ": NOT KNOWN (calc is), our skel");
	}
}
