/* UMI PM8150A L1 ACTIVE vote through the SM8250 RPMh apps DRV.
 * Adapted from the validated older UMI project; bounded waits, no recovery.
 * Used by the gated UMI touch and PCIe clients. Sleep/wake programming only
 * with boot-arg rpmh_sleep=1 (2026-12-15, the system sleep's stage S1: below). */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/hakios.board.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

/* Preserve hardware diagnostics in the USB log even in quiet UI boots. */
extern void hakios_tl(const char *, ...) __printflike(1, 2);
#define printf hakios_tl
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern lck_mtx_t hakios_rsc_lock;
int umi_rpmh_vreg_enable(const char *res, unsigned mv);
int umi_rpmh_wifi_power(void);
int umi_rpmh_bluetooth_power(void);
int umi_rpmh_camera_vreg(unsigned rail, bool enable);
/* (12-15) rpmh_sleep=1, the system sleep's stage S1 (below, after rh_send()) */
bool umi_rpmh_sleep_enabled(void);
uint32_t umi_rpmh_sleep_vote_locked(const char *client, const char *res, uint32_t address, uint32_t value, uint32_t sleep);
void umi_rpmh_sleep_sent_locked(uint32_t address, uint32_t value, bool ok);
void umi_rpmh_sleep_note(const char *client, const char *res, uint32_t address, uint32_t value, uint32_t sleep, bool ok);
void umi_rpmh_sleep_init(void);
int umi_rpmh_sleep_flush(void);
void umi_rpmh_sleep_quiesce(void);

/* Live downstream DT has two positional reg entries, no reg-names. */
#define RH_RSC_PA       0x18220000u
#define RH_TCS_PA       0x18220d00u
#define RH_TCS_SIZE     0x3000u
#define RH_DICT_PA      0x0c3f000cu
#define RH_DRV          2u
#define RH_ACTIVE_N     2u       /* DT order: ACTIVE 2, SLEEP 3, WAKE 3 */
#define RH_NORMAL_N     8u       /* hidden CONTROL TCS is not in this bank */
#define RH_TCS_STRIDE   0x2a0u
#define RH_CMD_STRIDE   0x14u
#define RH_IRQ_EN       0x00u
#define RH_IRQ_STATUS   0x04u
#define RH_IRQ_CLEAR    0x08u
#define RH_WAIT         0x10u
#define RH_CONTROL      0x14u
#define RH_STATUS       0x18u
#define RH_ENABLE       0x1cu
#define RH_MSGID        0x30u
#define RH_ADDR         0x34u
#define RH_DATA         0x38u
#define RH_CMD_STATUS   0x3cu
#define RH_AMC_EN       (1u << 16)
#define RH_TRIGGER      (1u << 24)
#define RH_ISSUED       (1u << 8)
#define RH_COMPLETE     (1u << 16)
#define RH_WRITE_ACK    (8u | (1u << 8) | (1u << 16))
#define RH_DB_MAGIC     0x0c0330dbu
#define RH_DB_HEADER    144u
#define RH_DB_ENTRY     24u
#define RH_DB_MAX       0x100000u /* policy bound, not a DT size */
#define RH_VRM          4u
#define RH_BCM          5u       /* (a bus clock manager: umi_rpmh_bcm_vote) */
#define RH_TIMEOUT_US   100000u

static vm_offset_t rh_rsc, rh_tcs, rh_db, rh_gic;
static uint32_t rh_db_size;
static unsigned rh_ncpt;
static unsigned rh_lock;
static bool rh_poisoned;
static uint32_t rh_uncertain_irq;

/*
 * The one TCS is every voter's here (the GPU's and the bus's votes, the cameras' rails, the radios'),
 * and they come from different threads at boot: wait a while for it rather than fail. Bluetooth, finding
 * it taken by the cameras' rails at cam=5, gave up for the whole boot ("power/clock setup failed errno=16").
 */
static bool
rh_take(void)
{
	for (unsigned waited = 0; waited < 500; waited++) {
		if (!__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
			return true;
		}
		delay(1000);
	}
	printf("UMI RPMH: the TCS stayed busy for 500 ms\n");
	return false;
}

static uint32_t
rh_read(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
rh_write(vm_offset_t base, uint32_t off, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

static bool
rh_sync(uint32_t off, uint32_t value)
{
	rh_write(rh_tcs, off, value);
	for (unsigned i = 0; i < 1000; ++i) {
		if (rh_read(rh_tcs, off) == value) {
			return true;
		}
		delay(1);
	}
	printf("UMI RPMH: readback timeout off=%#x want=%#x got=%#x\n",
	    off, value, rh_read(rh_tcs, off));
	return false;
}

/* DB is little endian; avoid packed structs and unaligned Device loads. */
static uint16_t
rh_db16(uint32_t off)
{
	uint32_t v = rh_read(rh_db, off & ~3u);
	return (uint16_t)(v >> (8u * (off & 3u)));
}

static bool
rh_range(uint32_t off, uint32_t size)
{
	return off <= rh_db_size && size <= rh_db_size - off;
}

static int
rh_map(void)
{
	if (!rh_gic) rh_gic = ml_io_map(0x17a00000, 0x10000);
	if (!rh_rsc) {
		rh_rsc = ml_io_map(RH_RSC_PA, 0x100);
	}
	if (!rh_tcs) {
		rh_tcs = ml_io_map(RH_TCS_PA, RH_TCS_SIZE);
	}
	if (!rh_rsc || !rh_tcs) {
		printf("UMI RPMH: RSC/locator mapping failed\n");
		return ENOMEM;
	}
	uint32_t id = rh_read(rh_rsc, 0);
	uint32_t solver = rh_read(rh_rsc, 4);
	uint32_t config = rh_read(rh_rsc, 0x0c);
	unsigned major = (id >> 16) & 0xffu;
	unsigned count = (config >> (6u * RH_DRV)) & 0x3fu;
	rh_ncpt = (config >> 27) & 0x1fu;
	printf("UMI RPMH: rsc=%#x tcs=%#x DRV=%u id=%#x solver=%#x config=%#x TCS=%u ncpt=%u\n",
	    RH_RSC_PA, RH_TCS_PA, RH_DRV, id, solver, config, count, rh_ncpt);
	/* This client implements the pre-v3 layout only; do not guess v3 offsets. */
	if ((major != 1 && major != 2) || config == 0xffffffffu ||
	    solver == 0xffffffffu || count < RH_NORMAL_N ||
	    count > RH_TCS_SIZE / RH_TCS_STRIDE || rh_ncpt < 3 || rh_ncpt > 16) {
		printf("UMI RPMH: unsupported RSC geometry/revision\n");
		return ENODEV;
	}
	if (!rh_db) {
		/* umi live DT reserved-memory/cmd_db, not sweet's IMEM locator. */
		uint32_t pa = 0x80860000u;
		uint32_t size = 0x20000u;
		printf("UMI RPMH: cmd-db locator=%#x pa=%#x size=%#x\n", RH_DICT_PA, pa, size);
		/* Firmware supplies the reserved RAM address; never scan physical RAM. */
		if (pa < 0x80000000u || (pa & 3u) || (size & 3u) ||
		    size < RH_DB_HEADER || size > RH_DB_MAX ||
		    (uint64_t)pa + size > 0x100000000ULL) {
			printf("UMI RPMH: invalid cmd-db locator\n");
			return EINVAL;
		}
		rh_db = ml_io_map(pa, size);
		if (!rh_db) {
			return ENOMEM;
		}
		rh_db_size = size;
	}
	uint32_t db_version = rh_read(rh_db, 0);
	uint32_t magic = rh_read(rh_db, 4);
	uint32_t flags = rh_read(rh_db, 140);
	printf("UMI RPMH: cmd-db version=%#x magic=%#x checksum=%#x flags=%#x\n",
	    db_version, magic, rh_read(rh_db, 136), flags);
	/* Linux only checks magic; version 1 is an intentionally stricter policy. */
	if (magic != RH_DB_MAGIC || db_version != 1 || (flags & 1u)) {
		printf("UMI RPMH: unsupported/standalone cmd-db\n");
		return EINVAL;
	}
	return 0;
}

/* A resource of cmd-db: its address, and (ARC) where its levels are. VRM: rh_lookup(). */
static int
rh_lookup_slave(const char *res, unsigned want, uint32_t *address, uint32_t *aux_at, uint32_t *aux_len)
{
	uint32_t key[2] = {0, 0};
	for (unsigned i = 0; i < 8 && res[i]; ++i) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	unsigned matches = 0;
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		uint32_t aux = RH_DB_HEADER + rh_db16(h + 4);
		unsigned count = rh_db16(h + 6);
		if (slave < 3 || slave > 5 || (entries & 3u) ||
		    !rh_range(entries, count * RH_DB_ENTRY) || !rh_range(aux, 0)) {
			printf("UMI RPMH: malformed cmd-db slave header %u\n", i);
			return EINVAL;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			if (rh_read(rh_db, e) != key[0] || rh_read(rh_db, e + 4) != key[1]) {
				continue;
			}
			uint32_t addr = rh_read(rh_db, e + 16);
			/* (a regulator's address is 16-byte aligned, a bus clock manager's only 4: MC0 is 0x50000, SH0 is
			 * not -- its votes, the GPU's and the screen-off one, failed "invalid entry" until 2026-10-31) */
			if (slave != want || (addr >> 16) != want || (addr & (want == RH_BCM ? 3u : 15u)) ||
			    !rh_range(aux + rh_db16(e + 22), rh_db16(e + 20))) {
				printf("UMI RPMH: invalid entry for %s (slave %u, wanted %u)\n", res, slave, want);
				return EINVAL;
			}
			if (aux_at != NULL) *aux_at = aux + rh_db16(e + 22);
			if (aux_len != NULL) *aux_len = rh_db16(e + 20);
			/* UMI's firmware repeats some VRM entries across slave headers.
			 * An alias is harmless only when it resolves to the same register. */
			if (matches && *address != addr) {
				printf("UMI RPMH: conflicting addresses for %s: %#x / %#x\n", res, *address, addr);
				return EINVAL;
			}
			*address = addr;
			++matches;
			printf("UMI RPMH: %s addr=%#x slave=%u aux-version=%#x priority=%#x:%#x\n",
			    res, addr, slave, rh_db16(h + 8),
			    rh_read(rh_db, e + 8), rh_read(rh_db, e + 12));
		}
	}
	if (matches == 0) {
		printf("UMI RPMH: %s lookup matches=%u; refusing\n", res, matches);
		return ENODEV;
	}
	return 0;
}

static int
rh_lookup(const char *res, uint32_t *address)
{
	return rh_lookup_slave(res, RH_VRM, address, NULL, NULL);
}

static bool
rh_free(unsigned t)
{
	uint32_t b = t * RH_TCS_STRIDE;
	/* UEFI leaves AMC_EN set on an empty idle ACTIVE slot. No trigger,
	 * commands, wait mask or pending completion may remain. */
	return rh_read(rh_tcs, b + RH_STATUS) != 0 &&
	    rh_read(rh_tcs, b + RH_STATUS) != 0xffffffffu &&
	    (rh_read(rh_tcs, b + RH_CONTROL) & ~RH_AMC_EN) == 0 &&
	    rh_read(rh_tcs, b + RH_ENABLE) == 0 &&
	    rh_read(rh_tcs, b + RH_WAIT) == 0 &&
	    !(rh_read(rh_tcs, RH_IRQ_STATUS) & (1u << t));
}

/* One ACTIVE request of up to three commands (address + offsets[c] = values[c]) to one resource. */
static int
rh_send_cmds_locked(uint32_t address, const uint32_t *offsets, const uint32_t *values, unsigned commands)
{
	int chosen = -1;
	for (unsigned t = 0; t < RH_ACTIVE_N; ++t) {
		uint32_t b = t * RH_TCS_STRIDE;
		uint32_t enabled = rh_read(rh_tcs, b + RH_ENABLE);
		printf("UMI RPMH: ACTIVE TCS%u idle=%#x control=%#x enable=%#x wait=%#x\n",
		    t, rh_read(rh_tcs, b + RH_STATUS), rh_read(rh_tcs, b + RH_CONTROL),
		    enabled, rh_read(rh_tcs, b + RH_WAIT));
		if (enabled & ~((1u << rh_ncpt) - 1u)) {
			return EIO;
		}
		for (unsigned c = 0; c < rh_ncpt; ++c) {
			if ((enabled & (1u << c)) &&
			    (rh_read(rh_tcs, b + RH_ADDR + c * RH_CMD_STRIDE) & ~15u) == address) {
				printf("UMI RPMH: conflicting inherited VRM request in TCS%u\n", t);
				return EBUSY;
			}
		}
		if (chosen < 0 && rh_free(t)) {
			chosen = (int)t;
		}
	}
	if (chosen < 0) {
		printf("UMI RPMH: no empty idle ACTIVE TCS; leaving inherited state intact\n");
		return EBUSY;
	}
	unsigned t = (unsigned)chosen;
	uint32_t b = t * RH_TCS_STRIDE, bit = 1u << t;
	uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
	uint32_t inherited_control = rh_read(rh_tcs, b + RH_CONTROL);
	if (irq_en == 0xffffffffu || !rh_free(t)) {
		return EBUSY;
	}
	rh_uncertain_irq = bit;
	/* Only this TCS's source is masked. Other sources/CPU IRQs remain intact. */
	if (!rh_sync(RH_IRQ_EN, irq_en & ~bit)) {
		rh_poisoned = true;
		return EIO;
	}
	if (!rh_free(t)) {
		/* No payload was touched. Do not acknowledge somebody else's IRQ. */
		if (!rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
			rh_poisoned = true;
		}
		return EBUSY;
	}
	/* From here an uncertain write/timeout quarantines our slot for this boot. */
	rh_poisoned = true;
	uint32_t command_mask = (1u << commands) - 1;
	printf("UMI RPMH: TCS%u ACTIVE %#x = %u commands=%u second=%u irq-enable=%#x\n",
	    t, address, values[0], commands, commands > 1 ? values[1] : 0, irq_en);
	for (unsigned c = 0; c < commands; ++c) {
		uint32_t cmd = b + c * RH_CMD_STRIDE;
		if (!rh_sync(cmd + RH_MSGID, RH_WRITE_ACK) ||
		    !rh_sync(cmd + RH_ADDR, address + offsets[c]) ||
		    !rh_sync(cmd + RH_DATA, values[c])) {
			return EIO;
		}
	}
	if (!rh_sync(b + RH_WAIT, command_mask) || !rh_sync(b + RH_ENABLE, command_mask) ||
	    !rh_sync(b + RH_CONTROL, 0) || !rh_sync(b + RH_CONTROL, RH_AMC_EN)) {
		return EIO;
	}
	/* The live DT's DRV2 interrupt is SPI5 (GIC INTID37), level high.
	 * Latch a completion IRQ only while that line is masked at the GIC and
	 * belongs to nonsecure Group1. No GIC state is changed. Without this
	 * latch, a fast transaction can finish before the first busy sample and
	 * leave only CMD_STATUS values identical to the previous transaction.
	 */
	bool latch_irq = rh_gic && (rh_read(rh_gic, 0x84) & (1u << 5)) &&
	    !(rh_read(rh_gic, 0x104) & (1u << 5)) && !(rh_read(rh_gic, 0xc08) & (2u << 10));
	if (latch_irq && !rh_sync(RH_IRQ_EN, rh_read(rh_tcs, RH_IRQ_EN) | bit)) return EIO;
	rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
	uint32_t irq = 0, idle = 0, status[3] = {0, 0, 0};
	bool done = false, progress = false;
	for (unsigned us = 0; us < RH_TIMEOUT_US; ++us) {
		irq = rh_read(rh_tcs, RH_IRQ_STATUS);
		idle = rh_read(rh_tcs, b + RH_STATUS);
		bool complete = true;
		for (unsigned c = 0; c < commands; ++c) {
			status[c] = rh_read(rh_tcs, b + RH_CMD_STATUS + c * RH_CMD_STRIDE);
			complete &= status[c] != 0xffffffffu &&
			    (status[c] & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE);
		}
		/* A fresh IRQ or observed execution transition excludes stale CMD_STATUS. */
		progress |= idle == 0 || !complete;
		if (idle && idle != 0xffffffffu && irq != 0xffffffffu &&
		    ((irq & bit) || progress) && complete) {
			done = true;
			break;
		}
		delay(1);
	}
	printf("UMI RPMH: TCS%u done=%d latch=%d irq=%#x idle=%#x control=%#x cmd-status=%#x/%#x/%#x\n",
	    t, done, latch_irq, irq, idle, rh_read(rh_tcs, b + RH_CONTROL), status[0], status[1], status[2]);
	if (!done) {
		printf("UMI RPMH: timeout; TCS quarantined, IRQ remains masked; no reset/retry\n");
		return ETIMEDOUT;
	}
	/* Proven completion: clear trigger before mode, then free only our commands. */
	if (!rh_sync(RH_IRQ_EN, rh_read(rh_tcs, RH_IRQ_EN) & ~bit) ||
	    !rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, inherited_control) ||
	    !rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		return EIO;
	}
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit); /* W1C: never clear other TCS bits */
	if ((rh_read(rh_tcs, RH_IRQ_STATUS) & bit) ||
	    !rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
		return EIO;
	}
	rh_poisoned = false;
	printf("UMI RPMH: ACTIVE vote complete (rail voltage requires hardware verification)\n");
	return 0;
}

static int
rh_send_cmds(uint32_t address, const uint32_t *offsets, const uint32_t *values, unsigned commands)
{
	/* Share the sequencer lock with ADSP/MPSS. Panic cleanup cannot wait for
	 * a mutex held by another stopped CPU.
	 */
	if (ml_get_interrupts_enabled()) lck_mtx_lock(&hakios_rsc_lock);
	else if (!lck_mtx_try_lock(&hakios_rsc_lock)) return EBUSY;
	int error = rh_send_cmds_locked(address, offsets, values, commands);
	if (rh_poisoned && rh_uncertain_irq) {
		uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
		if (irq_en != 0xffffffffu) (void)rh_sync(RH_IRQ_EN, irq_en & ~rh_uncertain_irq);
	}
	if (!rh_poisoned) rh_uncertain_irq = 0;
	lck_mtx_unlock(&hakios_rsc_lock);
	return error;
}

static int
rh_send_state(uint32_t address, unsigned mv, bool set_ldo_mode, bool enable)
{
	/* Touch's PMIC5 LDO needs HPM. Wi-Fi's shared SMPS/LDO rails retain
	 * their inherited mode; a PMIC5 LDO mode must not be applied to an SMPS. */
	const uint32_t offsets[3] = {0, set_ldo_mode ? 8u : 4u, 4};
	const uint32_t values[3] = {mv, set_ldo_mode ? 7u : (uint32_t)enable, (uint32_t)enable};
	return rh_send_cmds(address, offsets, values, set_ldo_mode ? 3 : 2);
}

static int
rh_send(uint32_t address, unsigned mv, bool set_ldo_mode)
{
	return rh_send_state(address, mv, set_ldo_mode, true);
}

/*
 * An ACTIVE vote for a power domain's level (an ARC resource of cmd-db, "mmcx.lvl", say): the lowest of
 * its levels (cmd-db's aux data, 16-bit corners: 64 low SVS, 128 SVS, 192 SVS L1, 256 NOM, 384 turbo) that
 * is at least `corner`, sent as that level's index -- as Linux rpmhpd does. Held until reset; a vote
 * only raises the domain (the levels of the other voters still count).
 */
#define RH_ARC          3u
int umi_rpmh_arc_level(const char *res, unsigned corner);
int umi_rpmh_arc_vote(const char *who, const char *res, unsigned corner);
int umi_rpmh_bcm_vote(const char *res, unsigned vote_x, unsigned vote_y);

/*
 * ==== (2026-12-15) The system's sleep, stage S1 (work/research/system-sleep-1212.md): boot-arg rpmh_sleep=1 =========
 *
 * RPMh keeps three sets of commands per voter (this DRV): ACTIVE, sent at once -- every vote in this file --, and
 * SLEEP and WAKE, only stored: the hardware sends the SLEEP set by itself when the application processors' subsystem
 * powers down as a whole, and the WAKE set before any of its cores runs again. Ours were empty (sleep_census=1, 12-13),
 * so every ACTIVE vote stays in force through such a sleep. With rpmh_sleep=1 (on a Redmi K40 only):
 *   - every vote of ours goes into a table, command address x client -> the client's value awake and asleep, and the
 *     ACTIVE vote sent is the highest of the clients' (a BCM's x and y each the highest): the camera's mmcx vote no
 *     longer replaces the display's, nor the audio DSP's giving back of lcx/lmx the sensor DSP's. "ddr" is one client
 *     (cpufreq's and the display's MC0/SH0 votes replace each other as before: the screen-off vote still lowers them);
 *   - the SLEEP set (TCS 2-4) gets each command's highest value asleep and the WAKE set (TCS 5-7) the ACTIVE vote last
 *     sent for it, as Linux's rpmh_flush() writes them (rpmh.c): only commands whose value asleep differs
 *     (is_req_valid()), never one without both values or whose ACTIVE vote did not go through -- a rail left low after
 *     the wake hangs the SoC --, no trigger, the AMC mode off; then every command read back;
 *   - nothing sends these sets until the cluster really powers down, which nothing does yet (stage S2): what this stage
 *     shows is the readback (the "rpmh_sleep:" lines, sysctl kern.hakios.rpmh_sleep, sleep_census=1's DRV 2 dump);
 *   - the way back to the loader clears TCS 2-7 again (umi_rpmh_sleep_quiesce(), from osfmk/arm64/loader_return.c).
 * With rpmh_sleep off (the default) every vote is sent as it always was, byte for byte, and none of this runs.
 *
 * The values asleep (each client's own; the highest of them counts):
 *   ddr: MC0, SH0, ACV          no request (valid clear), as Linux's ACTIVE_ONLY paths: the DDR may self-refresh
 *   bus: other BCMs (SN12)      no request
 *   camera: mmcx.lvl / mx.lvl   0 / retention (corner 16): the camera is stopped before the system sleeps
 *   cdsp: cx.lvl                0 (its proxy vote, held until reset)
 *   display: mmcx.lvl           as awake: the display's power switch and PLLs stay on while it is dark
 *                               (notes/display-off-power-1206.md 1.2), and Linux's mmcx domain is not an _ao one
 *   adsp, slpi: lcx/lmx         as awake (Linux's proxy votes on them are not _ao either; given back at the handover)
 *   camera: LDOs                off -- but ldoc2, the display's DVDD too, as awake
 *   pdphy: ldoa2                as awake: with usb_hsphy=2 it is the USB HS PHY's 3.3 V
 *   wifi, bt, touch: rails      as awake
 */
#define RH_SLEEP_TCS            2u              /* TCS 2-4 SLEEP, 5-7 WAKE (dt qcom,tcs-config: ACTIVE 2, SLEEP 3, WAKE 3) */
#define RH_SET_TCS              3u
#define RH_SET_MAX              (RH_SET_TCS * 16u)
#define RH_MSGID_SLEEP          (RH_WRITE_ACK & ~(1u << 8))     /* a 4-byte write, no response: Linux's sleep commands */
#define RH_BCM_NONE             (1u << 30)      /* commit, valid clear: "no request" (Linux icc-bcm-voter.c tcs_cmd_gen()) */
#define RH_UNSET                0xffffffffu
#define RH_AGG_MAX              48u

enum { RHC_OWN, RHC_DDR, RHC_BUS, RHC_DISPLAY, RHC_CAMERA, RHC_CDSP, RHC_ADSP, RHC_SLPI, RHC_WIFI, RHC_BT, RHC_TOUCH,
	RHC_PDPHY, RHC_ARC, RHC_COUNT };
static const char *const rh_client_names[RHC_COUNT] = { "own", "ddr", "bus", "display", "camera", "cdsp", "adsp", "slpi",
	"wifi", "bt", "touch", "pdphy", "arc" };

struct rh_agg {
	uint32_t addr;                          /* the command's address (a VRM's voltage, .en, .mode: an entry each) */
	char name[16];
	uint32_t voters;                        /* a bit per client */
	uint32_t active[RHC_COUNT], sleep[RHC_COUNT];
	uint32_t sent;                          /* the ACTIVE value last sent for it (RH_UNSET: never) ... */
	bool sent_ok;                           /* ... and RPMh said it was done */
};

struct rh_cmd {
	uint32_t addr, data;
};

struct rh_flush {
	int error;
	const char *what;                       /* (why it was refused) */
	uint32_t busy_tcs, busy_status;
	bool wrote;                             /* TCS 2-7 touched (on an error they were invalidated) */
	unsigned sleep_n, wake_n, same, unpaired, unsent;
	uint32_t control[2 * RH_SET_TCS];       /* TCS 2-7's CONTROL as found */
	uint64_t at_ns;
	struct rh_cmd sleep[RH_SET_MAX], wake[RH_SET_MAX];
};

static int rh_sleep_state;                      /* 0: not looked at yet; 1: rpmh_sleep=1 on a K40; -1: off */
static struct rh_agg rh_agg[RH_AGG_MAX];        /* (the table and the flush's results: under hakios_rsc_lock) */
static unsigned rh_agg_n;
static bool rh_agg_lost;                        /* a vote the table could not take: no set is written any more */
static bool rh_agg_dirty;                       /* a value awake or asleep changed since the last flush */
static bool rh_sleep_written;                   /* TCS 2-7 written this boot (the return to the loader clears them) */
static bool rh_sleep_broken;                    /* a readback differed: the sets invalidated, never written again */
static bool rh_owned;                           /* the ownership step done (umi_rpmh_sleep_init() + 20 s) */
static bool rh_kick_pending;
static unsigned rh_flushes, rh_retries;
static thread_call_t rh_sleep_call;
static struct rh_flush rh_last;

static bool
rh_sleep_on(void)
{
	int state = __atomic_load_n(&rh_sleep_state, __ATOMIC_RELAXED);

	if (state == 0) {
		uint32_t on = 0;

		state = PE_parse_boot_argn("rpmh_sleep", &on, sizeof(on)) && on == 1 && hakios_board_is_alioth() ? 1 : -1;
		__atomic_store_n(&rh_sleep_state, state, __ATOMIC_RELAXED);
	}
	return state > 0;
}

static unsigned
rh_client(const char *name)
{
	for (unsigned c = 0; name != NULL && c < RHC_COUNT; c++) {
		if (strcmp(name, rh_client_names[c]) == 0) {
			return c;
		}
	}
	return RHC_ARC;
}

static unsigned
rh_kind(uint32_t addr)
{
	return (addr >> 16) & 0xfu;             /* cmd-db's slave: 3 ARC, 4 VRM, 5 BCM */
}

/* a BCM command: commit, valid only for a request (x or y not 0), the average x and the peak y, 14 bits each */
static uint32_t
rh_bcm_word(uint32_t x, uint32_t y)
{
	x = x > 0x3fffu ? 0x3fffu : x;
	y = y > 0x3fffu ? 0x3fffu : y;
	return RH_BCM_NONE | ((x | y) != 0 ? 1u << 29 : 0) | x << 14 | y;
}

/* the higher of two values of one command: a BCM's x and y each, anything else as a number (a level, mV, on, a mode) */
static uint32_t
rh_higher(uint32_t addr, uint32_t a, uint32_t b)
{
	if (rh_kind(addr) == RH_BCM) {
		uint32_t ax = (a >> 14) & 0x3fffu, bx = (b >> 14) & 0x3fffu, ay = a & 0x3fffu, by = b & 0x3fffu;

		return rh_bcm_word(ax > bx ? ax : bx, ay > by ? ay : by);
	}
	return a > b ? a : b;
}

/* the highest of the clients' values awake (or asleep); RH_UNSET: no voter, or one without that value (unpaired) */
static uint32_t
rh_agg_value(const struct rh_agg *e, bool asleep)
{
	uint32_t value = RH_UNSET;

	for (unsigned c = 0; c < RHC_COUNT; c++) {
		uint32_t v = asleep ? e->sleep[c] : e->active[c];

		if (!(e->voters & (1u << c))) {
			continue;
		}
		if (v == RH_UNSET) {
			return RH_UNSET;
		}
		value = rh_higher(e->addr, value == RH_UNSET ? v : value, v);
	}
	return value;
}

static struct rh_agg *
rh_agg_find(uint32_t addr)
{
	for (unsigned i = 0; i < rh_agg_n; i++) {
		if (rh_agg[i].addr == addr) {
			return &rh_agg[i];
		}
	}
	return NULL;
}

/* a client's vote for one command into the table (hakios_rsc_lock held); NULL: the table is full (rh_agg_lost) */
static struct rh_agg *
rh_agg_vote(unsigned client, const char *res, uint32_t addr, uint32_t active, uint32_t sleep)
{
	static const char *const vrm_part[4] = { "", ".en", ".mode", ".hr" };
	struct rh_agg *e = rh_agg_find(addr);
	uint32_t was_active, was_sleep;

	if (e == NULL) {
		if (rh_agg_n == RH_AGG_MAX) {
			rh_agg_lost = true;
			return NULL;
		}
		e = &rh_agg[rh_agg_n++];
		memset(e, 0, sizeof(*e));
		e->addr = addr;
		e->sent = RH_UNSET;
		snprintf(e->name, sizeof(e->name), "%s%s", res != NULL ? res : "?",
		    rh_kind(addr) == RH_VRM ? vrm_part[(addr >> 2) & 3u] : "");
	}
	was_active = rh_agg_value(e, false);
	was_sleep = rh_agg_value(e, true);
	e->voters |= 1u << client;
	e->active[client] = active;
	e->sleep[client] = sleep;
	if (rh_agg_value(e, false) != was_active || rh_agg_value(e, true) != was_sleep) {
		rh_agg_dirty = true;
	}
	return e;
}

static void
rh_agg_sent(struct rh_agg *e, uint32_t value, bool ok)
{
	if (e->sent != value || e->sent_ok != ok) {
		rh_agg_dirty = true;
	}
	e->sent = value;
	e->sent_ok = ok;
}

static void rh_sleep_kick(void);

/*
 * rpmh_sleep=1: a client's ACTIVE request of up to three commands (address + offsets[c]) and its values asleep, into the
 * table, and the highest of every client's sent instead of its own -- by rh_send_cmds_locked(), as rh_send_cmds() does
 * it (the same lock, the same try-lock with interrupts off, the same cleanup of an uncertain transaction).
 */
static int
rh_vote(unsigned client, const char *res, uint32_t address, const uint32_t *offsets, const uint32_t *values,
    const uint32_t *sleeps, unsigned commands)
{
	struct rh_agg *e[3] = { NULL, NULL, NULL };
	uint32_t send[3] = { 0, 0, 0 };
	int error;

	if (commands == 0 || commands > 3) {
		return EINVAL;
	}
	if (ml_get_interrupts_enabled()) lck_mtx_lock(&hakios_rsc_lock);
	else if (!lck_mtx_try_lock(&hakios_rsc_lock)) return EBUSY;
	for (unsigned c = 0; c < commands; c++) {
		e[c] = rh_agg_vote(client, res, address + offsets[c], values[c], sleeps[c]);
		send[c] = e[c] != NULL && rh_agg_value(e[c], false) != RH_UNSET ? rh_agg_value(e[c], false) : values[c];
	}
	printf("rpmh_sleep: %s %s: its %#x %#x %#x (asleep %#x %#x %#x), sent the highest: %#x %#x %#x\n",
	    rh_client_names[client], res, values[0], commands > 1 ? values[1] : 0, commands > 2 ? values[2] : 0, sleeps[0],
	    commands > 1 ? sleeps[1] : 0, commands > 2 ? sleeps[2] : 0, send[0], send[1], send[2]);
	error = rh_send_cmds_locked(address, offsets, send, commands);
	if (rh_poisoned && rh_uncertain_irq) {
		uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
		if (irq_en != 0xffffffffu) (void)rh_sync(RH_IRQ_EN, irq_en & ~rh_uncertain_irq);
	}
	if (!rh_poisoned) rh_uncertain_irq = 0;
	for (unsigned c = 0; c < commands; c++) {
		if (e[c] != NULL) {
			rh_agg_sent(e[c], send[c], error == 0);
		}
	}
	rh_sleep_kick();
	lck_mtx_unlock(&hakios_rsc_lock);
	return error;
}

/* rh_send_state()'s commands (the voltage; the LDO mode or enable; enable) through rh_vote(); off_asleep: .en 0 asleep */
static int
rh_vote_state(unsigned client, const char *res, uint32_t address, unsigned mv, bool set_ldo_mode, bool enable,
    bool off_asleep)
{
	const uint32_t offsets[3] = {0, set_ldo_mode ? 8u : 4u, 4};
	const uint32_t values[3] = {mv, set_ldo_mode ? 7u : (uint32_t)enable, (uint32_t)enable};
	uint32_t sleeps[3] = {values[0], values[1], values[2]};

	if (off_asleep) {
		sleeps[2] = 0;
		if (!set_ldo_mode) sleeps[1] = 0;
	}
	return rh_vote(client, res, address, offsets, values, sleeps, set_ldo_mode ? 3 : 2);
}

/* the corner a client's ARC vote may drop to while the system sleeps (the list above); the corner itself: as awake */
static unsigned
rh_arc_sleep_corner(unsigned client, const char *res, unsigned corner)
{
	if (client == RHC_DISPLAY || client == RHC_ADSP || client == RHC_SLPI) {
		return corner;
	}
	if (strcmp(res, "mx.lvl") == 0) {
		return corner < 16 ? corner : 16;       /* retention */
	}
	if (strcmp(res, "cx.lvl") == 0 || strcmp(res, "mmcx.lvl") == 0 || strcmp(res, "xo.lvl") == 0) {
		return 0;
	}
	return corner;
}

/* MC0, SH0 and ACV are the memory's ("ddr": cpufreq's and the display's votes), any other BCM a bus's (the modem's SN12) */
static unsigned
rh_bcm_client(const char *res)
{
	return strcmp(res, "MC0") == 0 || strcmp(res, "SH0") == 0 || strcmp(res, "ACV") == 0 ? RHC_DDR : RHC_BUS;
}

/*
 * An ACTIVE vote of a bus clock manager (a BCM resource of cmd-db: "MC0" the DDR, "SH0" the system
 * cache's fabric): x the average, y the peak, in the BCM's own units, 14 bits each (Linux
 * include/soc/qcom/tcs.h BCM_TCS_CMD: commit 30, valid 29, x << 14, y). 0x3fff each asks for the most
 * the bus has. Held until reset.
 */

int
umi_rpmh_bcm_vote(const char *res, unsigned vote_x, unsigned vote_y)
{
	uint32_t address = 0, aux = 0, len = 0;
	int error = EIO;

	if (!rh_take()) return EBUSY;
	if (rh_poisoned) goto out;
	error = rh_map();
	if (!error) error = rh_lookup_slave(res, RH_BCM, &address, &aux, &len);
	if (!error) {
		const uint32_t offsets[1] = {0};
		const uint32_t values[1] = {1u << 30 | 1u << 29 | (vote_x & 0x3fffu) << 14 | (vote_y & 0x3fffu)};
		const uint32_t sleeps[1] = {RH_BCM_NONE};

		printf("UMI RPMH: %s BCM unit data %#x %#x\n", res, len >= 4 ? rh_read(rh_db, aux & ~3u) : 0, len);
		error = rh_sleep_on() ? rh_vote(rh_bcm_client(res), res, address, offsets, values, sleeps, 1) :
		    rh_send_cmds(address, offsets, values, 1);
	}
out:
	printf("UMI RPMH: %s ACTIVE bus vote %#x/%#x: error %d\n", res, vote_x, vote_y, error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

static int
rh_arc_vote(unsigned client, const char *res, unsigned corner)
{
	uint32_t address = 0, aux = 0, len = 0, level = 0, sleep_level = 0;
	unsigned sleep_corner = rh_arc_sleep_corner(client, res, corner);
	int error = EIO;
	char levels[96];
	int n = 0;
	bool found = false, sleep_found = false;

	if (!rh_take()) return EBUSY;
	if (rh_poisoned) goto out;
	error = rh_map();
	if (!error) error = rh_lookup_slave(res, RH_ARC, &address, &aux, &len);
	if (!error && (len < 2 || len > 32 || (len & 1u))) {
		printf("UMI RPMH: %s has %u bytes of levels\n", res, len);
		error = EINVAL;
	}
	for (uint32_t i = 0; !error && i < len / 2; i++) {
		unsigned c = rh_db16(aux + 2 * i);

		n += snprintf(levels + n, sizeof(levels) - (size_t)n, " %u", c);
		if (!found && c >= corner) {
			level = i;
			found = true;
		}
		if (!sleep_found && c >= sleep_corner) {
			sleep_level = i;
			sleep_found = true;
		}
	}
	if (!error) {
		printf("UMI RPMH: %s levels:%s; corner %u is level %u\n", res, levels, corner, found ? level : 99);
		if (!found) error = ERANGE;
	}
	if (!error) {
		const uint32_t offsets[1] = {0}, values[1] = {level}, sleeps[1] = {sleep_found ? sleep_level : level};

		error = rh_sleep_on() ? rh_vote(client, res, address, offsets, values, sleeps, 1) :
		    rh_send_cmds(address, offsets, values, 1);
	}
out:
	printf("UMI RPMH: %s ACTIVE corner %u: error %d\n", res, corner, error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

int
umi_rpmh_arc_level(const char *res, unsigned corner)
{
	return rh_arc_vote(RHC_ARC, res, corner);
}

/* (12-15) the same as client `who` ("display", "camera", "cdsp"): with rpmh_sleep=1 the table tells the votes apart */
int
umi_rpmh_arc_vote(const char *who, const char *res, unsigned corner)
{
	return rh_arc_vote(rh_client(who), res, corner);
}

/* Camera owns these three PM8009 supplies. Wi-Fi, Bluetooth and touch use
 * other resources. Drop only votes successfully established by this client.
 * Values are the actual Android rear-1x startup requests, including L1's
 * PMIC voltage-step rounding to 1104 mV.
 */
int
umi_rpmh_camera_vreg(unsigned rail, bool enable)
{
	static const struct { const char *resource; unsigned mv; } rails[] = {
		{ "ldof6", 2850 }, { "ldof7", 1800 }, { "ldof1", 1104 },
	};
	static bool owned[3];
	if (rail >= sizeof(rails) / sizeof(rails[0])) return EINVAL;
	if (!rh_take()) return EBUSY;
	int error = 0;
	uint32_t address = 0;
	if (owned[rail] == enable) goto out;
	if (rh_poisoned) { error = EIO; goto out; }
	error = rh_map();
	if (!error) error = rh_lookup(rails[rail].resource, &address);
	if (!error) error = rh_sleep_on() ?
	    rh_vote_state(RHC_CAMERA, rails[rail].resource, address, rails[rail].mv, true, enable, true) :
	    rh_send_state(address, rails[rail].mv, true, enable);
	if (!error) owned[rail] = enable;
	printf("UMI RPMH: camera %s %u mV enable=%u error=%d\n",
	    rails[rail].resource, rails[rail].mv, enable, error);
out:
	if (error) printf("UMI RPMH: camera supply %u enable=%u refused errno=%d poisoned=%u\n",
	    rail, enable, error, rh_poisoned);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/*
 * alioth: the PM8150A LDOs its cameras use (hakios.camera.c), by name and only at the device tree's
 * voltages: L2C 1.2 V (the macro's VDIG; the display's DVDD too, which the camera driver never switches
 * off), L3C 1.2 V (the ultra-wide's VDIG), L5C 1.8 V (the four sensors' VIO), L7C 2.856 V (the wide one's
 * lens motor). PMIC5 LDO high power mode, enabled or not.
 */
int umi_rpmh_camera_ldo(const char *res, unsigned mv, bool enable);

int
umi_rpmh_camera_ldo(const char *res, unsigned mv, bool enable)
{
	static const struct { const char *resource; unsigned mv; } rails[] = {
		{ "ldoc2", 1200 }, { "ldoc3", 1200 }, { "ldoc5", 1800 }, { "ldoc7", 2856 },
	};
	bool known = false;

	for (unsigned i = 0; res != NULL && i < sizeof(rails) / sizeof(rails[0]); i++) {
		known |= strcmp(res, rails[i].resource) == 0 && mv == rails[i].mv;
	}
	if (!known) {
		printf("UMI RPMH: camera rail %s at %u mV is not one of alioth's\n", res ? res : "(none)", mv);
		return EINVAL;
	}
	if (!rh_take()) return EBUSY;
	int error = EIO;
	uint32_t address = 0;
	if (rh_poisoned) goto out;
	error = rh_map();
	if (!error) error = rh_lookup(res, &address);
	/* (rpmh_sleep=1: off asleep, but L2C, the display's DVDD too, as awake) */
	if (!error) error = rh_sleep_on() ?
	    rh_vote_state(RHC_CAMERA, res, address, mv, true, enable, strcmp(res, "ldoc2") != 0) :
	    rh_send_state(address, mv, true, enable);
	printf("UMI RPMH: camera %s %u mV enable=%u error=%d\n", res, mv, enable, error);
out:
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/*
 * (12-04) alioth: the PM8150B PD PHY's supply (hakios.pd.c, usb_pd=1): vdd-pdphy = PM8150 L2 ("ldoa2") at the device
 * tree's 3.072 V, PMIC5 LDO high power mode (Linux's PD PHY driver asks 3 mA of it), enabled. Held until reset.
 */
int umi_rpmh_pdphy_ldo(void);

int
umi_rpmh_pdphy_ldo(void)
{
	if (!rh_take()) return EBUSY;
	int error = EIO;
	uint32_t address = 0;
	if (rh_poisoned) goto out;
	error = rh_map();
	if (!error) error = rh_lookup("ldoa2", &address);
	if (!error) error = rh_sleep_on() ? rh_vote_state(RHC_PDPHY, "ldoa2", address, 3072, true, true, false) :
	    rh_send_state(address, 3072, true, true);
	printf("UMI RPMH: PD PHY ldoa2 3072 mV enable error=%d\n", error);
out:
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

int
umi_rpmh_vreg_enable(const char *res, unsigned mv)
{
	/* Board-specific helper: do not apply PMIC5-LDO policy to arbitrary resources. */
	/* umi: st,fts vdd-supply -> PM8150A L1, resource ldoc1, exactly 1.8V. */
	if (!res || strcmp(res, "ldoc1") || mv != 1800) {
		printf("UMI RPMH: expected ldoc1 at 1800 mV\n");
		return EINVAL;
	}
	if (!rh_take()) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t address = 0;
	if (rh_poisoned) {
		printf("UMI RPMH: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, &address);
	}
	if (!error) {
		error = rh_sleep_on() ? rh_vote_state(RHC_TOUCH, res, address, mv, true, true, false) :
		    rh_send(address, mv, true);
	}
out:
	if (error) {
		printf("UMI RPMH: enable failed errno=%d\n", error);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/* Exact UMI supplies from the merged stock DT, not a generic regulator API.
 * ACTIVE votes are held until reset; no shared-rail disable (with rpmh_sleep=1
 * the same asleep: never in the sleep set).
 * Called only by the explicit PCIe diagnostic, with the endpoint held in reset.
 */
int
umi_rpmh_wifi_power(void)
{
	static const struct { const char *resource; unsigned mv; } rails[] = {
		{ "smpa4", 1800 }, /* WLAN IO */
		{ "smpa6", 950 },  /* WLAN AON */
		{ "smpa5", 1900 }, /* WLAN RFA1 */
		{ "smpc8", 1350 }, /* WLAN RFA2 */
		{ "ldoa9", 1200 }, /* PCIe vreg-1p8: DT actually requests 1.2 V */
		{ "ldoa5", 880 },  /* PCIe vreg-0p9 */
	};
	if (!rh_take()) return EBUSY;
	int error = EIO;
	uint32_t addresses[sizeof(rails) / sizeof(rails[0])];
	if (rh_poisoned) goto out;
	error = rh_map();
	/* Validate every resource before starting the first power transaction. */
	for (unsigned i = 0; !error && i < sizeof(rails) / sizeof(rails[0]); ++i)
		error = rh_lookup(rails[i].resource, &addresses[i]);
	for (unsigned i = 0; !error && i < sizeof(rails) / sizeof(rails[0]); ++i) {
		printf("UMI RPMH: Wi-Fi/PCIe %s minimum=%u mV\n", rails[i].resource, rails[i].mv);
		error = rh_sleep_on() ? rh_vote_state(RHC_WIFI, rails[i].resource, addresses[i], rails[i].mv, false, true, false) :
		    rh_send(addresses[i], rails[i].mv, false);
	}
out:
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/* QCA6390 BT rails from the UMI stock DT; all are shared with WLAN. */
int
umi_rpmh_bluetooth_power(void)
{
	static const struct { const char *resource; unsigned mv; } rails[] = {
		{ "smpa6", 950 },  /* AON */
		{ "smpa5", 1900 }, /* RFA1 */
		{ "smpc8", 1350 }, /* RFA2 */
		{ "ldoa16", 3025 },/* ASD, minimum of stock 3025-3300 mV range */
	};
	if (!rh_take()) return EBUSY;
	int error = EIO;
	uint32_t addresses[sizeof(rails) / sizeof(rails[0])];
	if (rh_poisoned) goto out;
	error = rh_map();
	for (unsigned i = 0; !error && i < sizeof(rails) / sizeof(rails[0]); ++i)
		error = rh_lookup(rails[i].resource, &addresses[i]);
	for (unsigned i = 0; !error && i < sizeof(rails) / sizeof(rails[0]); ++i) {
		printf("UMI RPMH: Bluetooth %s minimum=%u mV\n", rails[i].resource, rails[i].mv);
		error = rh_sleep_on() ? rh_vote_state(RHC_BT, rails[i].resource, addresses[i], rails[i].mv, false, true, false) :
		    rh_send(addresses[i], rails[i].mv, false);
	}
out:
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/* ==== (12-15) rpmh_sleep=1, continued: the sets' flush, the ownership step, the readback ============================ */

/* a value of one command as the log shows it: a BCM's x/y ("none": no request), anything else a number; "-": none */
static void
rh_value_text(uint32_t addr, uint32_t value, char *out, size_t size)
{
	if (value == RH_UNSET) {
		snprintf(out, size, "-");
	} else if (rh_kind(addr) == RH_BCM) {
		if (value & (1u << 29)) {
			snprintf(out, size, "%u/%u", (value >> 14) & 0x3fffu, value & 0x3fffu);
		} else {
			snprintf(out, size, "none");
		}
	} else {
		snprintf(out, size, "%u", value);
	}
}

static void rh_tadd(char *buf, size_t size, size_t *len, const char *format, ...) __printflike(4, 5);

static void
rh_tadd(char *buf, size_t size, size_t *len, const char *format, ...)
{
	va_list list;
	int n;

	if (*len + 1 >= size) {
		return;
	}
	va_start(list, format);
	n = vsnprintf(buf + *len, size - *len, format, list);
	va_end(list);
	if (n > 0) {
		*len = *len + (size_t)n < size - 1 ? *len + (size_t)n : size - 1;
	}
}

/* (hakios_rsc_lock held) the flush in 1 s, once the ownership step is done; only from a thread */
static void
rh_sleep_kick(void)
{
	uint64_t later;

	if (rh_sleep_call == NULL || !rh_owned || !rh_agg_dirty || !ml_get_interrupts_enabled() ||
	    __atomic_exchange_n(&rh_kick_pending, true, __ATOMIC_RELAXED)) {
		return;
	}
	rh_retries = 0;
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &later);
	thread_call_enter_delayed(rh_sleep_call, mach_absolute_time() + later);
}

/* 0: into the sets; 1: the same asleep (nothing to write); 2: unpaired (a value missing); 3: its ACTIVE vote not sent */
static unsigned
rh_agg_class(const struct rh_agg *e, uint32_t *wake, uint32_t *sleep)
{
	*wake = rh_agg_value(e, false);
	*sleep = rh_agg_value(e, true);
	if (*wake == RH_UNSET || *sleep == RH_UNSET) {
		return 2;
	}
	if (!e->sent_ok || e->sent != *wake) {
		return 3;
	}
	return *sleep == *wake ? 1 : 0;
}

/* into the sleep set the buses go first, then the regulators, the rails last; into the wake set the other way round */
static unsigned
rh_order(uint32_t addr, bool asleep)
{
	unsigned rank = rh_kind(addr) == RH_BCM ? 0 : rh_kind(addr) == RH_VRM ? 1 : 2;

	return asleep ? rank : 2 - rank;
}

static void
rh_sets_build(struct rh_flush *r)
{
	uint32_t wake, sleep;

	for (unsigned i = 0; i < rh_agg_n; i++) {
		switch (rh_agg_class(&rh_agg[i], &wake, &sleep)) {
		case 0: break;
		case 1: r->same++; break;
		case 2: r->unpaired++; break;
		default: r->unsent++; break;
		}
	}
	for (unsigned rank = 0; rank < 3; rank++) {
		for (unsigned i = 0; i < rh_agg_n; i++) {
			if (rh_agg_class(&rh_agg[i], &wake, &sleep) != 0) {
				continue;
			}
			if (rh_order(rh_agg[i].addr, true) == rank && r->sleep_n < RH_SET_MAX) {
				r->sleep[r->sleep_n].addr = rh_agg[i].addr;
				r->sleep[r->sleep_n++].data = sleep;
			}
			if (rh_order(rh_agg[i].addr, false) == rank && r->wake_n < RH_SET_MAX) {
				r->wake[r->wake_n].addr = rh_agg[i].addr;
				r->wake[r->wake_n++].data = wake;
			}
		}
	}
}

/*
 * The flush (rh_lock and hakios_rsc_lock held; may run with interrupts off: nothing waited for but rh_sync()'s
 * readback, nothing said). As Linux's rpmh_flush(): every set invalidated, then the SLEEP commands (4-byte writes,
 * no response) into TCS 2-4 and the WAKE ones (a response asked for; a BCM's waited for, as icc-bcm-voter's commit
 * commands) into TCS 5-7, each set's TCSes filled in order; the enable masks last. No trigger, the AMC mode off, TCS 0
 * and 1 (ACTIVE) and the interrupt registers never written. Then all of it read back: any difference invalidates every
 * set for good (rh_sleep_broken).
 */
static int
rh_flush_held(struct rh_flush *r)
{
	uint32_t per = rh_ncpt, enable[2 * RH_SET_TCS], wait[2 * RH_SET_TCS];

	memset(r, 0, sizeof(*r));
	memset(enable, 0, sizeof(enable));
	memset(wait, 0, sizeof(wait));
	absolutetime_to_nanoseconds(mach_absolute_time(), &r->at_ns);
	rh_flushes++;
	if (rh_tcs == 0 || per < 3 || per > 16) {
		r->what = "the RSC is not mapped yet (no vote of ours so far)";
		return r->error = ENODEV;
	}
	if (rh_poisoned) {
		r->what = "an ACTIVE vote was left uncertain (its TCS quarantined)";
		return r->error = EIO;
	}
	if (rh_sleep_broken) {
		r->what = "an earlier readback differed";
		return r->error = EIO;
	}
	if (rh_agg_lost) {
		r->what = "a vote is not in the table (it was full): WAKE = ACTIVE cannot be vouched for";
		return r->error = ENOSPC;
	}
	/* every TCS idle: the ACTIVE ones (Linux rpmh_rsc_ctrlr_is_busy()), and the sets' own */
	for (uint32_t t = 0; t < RH_SLEEP_TCS + 2 * RH_SET_TCS; t++) {
		uint32_t status = rh_read(rh_tcs, t * RH_TCS_STRIDE + RH_STATUS);

		if (status == 0 || status == 0xffffffffu) {
			r->busy_tcs = t;
			r->busy_status = status;
			r->what = t < RH_ACTIVE_N ? "an ACTIVE TCS is busy" : "a sleep/wake TCS does not read idle";
			return r->error = EBUSY;
		}
	}
	rh_sets_build(r);
	if (r->sleep_n > RH_SET_TCS * per || r->wake_n > RH_SET_TCS * per) {
		r->what = "more commands than three TCSes hold";
		return r->error = E2BIG;
	}
	for (uint32_t t = 0; t < 2 * RH_SET_TCS; t++) {
		r->control[t] = rh_read(rh_tcs, (RH_SLEEP_TCS + t) * RH_TCS_STRIDE + RH_CONTROL);
	}
	r->wrote = true;
	rh_sleep_written = true;
	/* invalidated first (enable 0), the AMC mode off as Linux's __tcs_set_trigger() clears it: the trigger, then the mode */
	for (uint32_t t = 0; t < 2 * RH_SET_TCS; t++) {
		uint32_t b = (RH_SLEEP_TCS + t) * RH_TCS_STRIDE, control = r->control[t];

		if (!rh_sync(b + RH_ENABLE, 0) ||
		    ((control & RH_TRIGGER) && !rh_sync(b + RH_CONTROL, control & ~RH_TRIGGER)) ||
		    ((control & RH_AMC_EN) && !rh_sync(b + RH_CONTROL, control & ~(RH_TRIGGER | RH_AMC_EN)))) {
			goto fail;
		}
	}
	for (uint32_t set = 0; set < 2; set++) {
		const struct rh_cmd *list = set ? r->wake : r->sleep;
		uint32_t n = set ? r->wake_n : r->sleep_n;

		for (uint32_t i = 0; i < RH_SET_TCS * per; i++) {
			uint32_t t = set * RH_SET_TCS + i / per, c = i % per, b = (RH_SLEEP_TCS + t) * RH_TCS_STRIDE + c * RH_CMD_STRIDE;
			bool used = i < n;

			rh_write(rh_tcs, b + RH_MSGID, used ? (set ? RH_WRITE_ACK : RH_MSGID_SLEEP) : 0);
			rh_write(rh_tcs, b + RH_ADDR, used ? list[i].addr : 0);
			rh_write(rh_tcs, b + RH_DATA, used ? list[i].data : 0);
			if (used) {
				enable[t] |= 1u << c;
				if (set && rh_kind(list[i].addr) == RH_BCM) {
					wait[t] |= 1u << c;
				}
			}
		}
	}
	for (uint32_t t = 0; t < 2 * RH_SET_TCS; t++) {
		uint32_t b = (RH_SLEEP_TCS + t) * RH_TCS_STRIDE;

		if (!rh_sync(b + RH_WAIT, wait[t]) || !rh_sync(b + RH_ENABLE, enable[t])) {
			goto fail;
		}
	}
	/* read back: every command of the six TCSes, their enable, wait and control */
	for (uint32_t set = 0; set < 2; set++) {
		const struct rh_cmd *list = set ? r->wake : r->sleep;
		uint32_t n = set ? r->wake_n : r->sleep_n;

		for (uint32_t i = 0; i < RH_SET_TCS * per; i++) {
			uint32_t t = set * RH_SET_TCS + i / per, c = i % per, b = (RH_SLEEP_TCS + t) * RH_TCS_STRIDE + c * RH_CMD_STRIDE;
			bool used = i < n;

			if (rh_read(rh_tcs, b + RH_MSGID) != (used ? (set ? RH_WRITE_ACK : RH_MSGID_SLEEP) : 0) ||
			    rh_read(rh_tcs, b + RH_ADDR) != (used ? list[i].addr : 0) ||
			    rh_read(rh_tcs, b + RH_DATA) != (used ? list[i].data : 0)) {
				r->what = "a command read back differently (the sets invalidated)";
				goto fail;
			}
		}
	}
	for (uint32_t t = 0; t < 2 * RH_SET_TCS; t++) {
		uint32_t b = (RH_SLEEP_TCS + t) * RH_TCS_STRIDE;

		if (rh_read(rh_tcs, b + RH_ENABLE) != enable[t] || rh_read(rh_tcs, b + RH_WAIT) != wait[t] ||
		    (rh_read(rh_tcs, b + RH_CONTROL) & (RH_TRIGGER | RH_AMC_EN))) {
			r->what = "a set's enable, wait or control read back differently (the sets invalidated)";
			goto fail;
		}
	}
	rh_agg_dirty = false;
	return r->error = 0;
fail:
	for (uint32_t t = 0; t < 2 * RH_SET_TCS; t++) {
		rh_write(rh_tcs, (RH_SLEEP_TCS + t) * RH_TCS_STRIDE + RH_ENABLE, 0);
	}
	rh_sleep_broken = true;
	if (r->what == NULL) {
		r->what = "a register did not take its value (the sets invalidated)";
	}
	return r->error = EIO;
}

/* "rpmh_sleep: sleep: MC0=none SH0=none ...", as many lines as it takes (hakios_tl's lines hold 192 characters) */
static void
rh_cmds_say(const char *head, const struct rh_cmd *list, unsigned n)
{
	char line[176], value[16];
	size_t len = 0;

	rh_tadd(line, sizeof(line), &len, "%s", head);
	if (n == 0) {
		rh_tadd(line, sizeof(line), &len, " (empty)");
	}
	for (unsigned i = 0; i < n; i++) {
		const struct rh_agg *e = rh_agg_find(list[i].addr);

		if (len > 140) {
			printf("%s\n", line);
			len = 0;
			rh_tadd(line, sizeof(line), &len, "%s ...", head);
		}
		rh_value_text(list[i].addr, list[i].data, value, sizeof(value));
		if (e != NULL) {
			rh_tadd(line, sizeof(line), &len, " %s=%s", e->name, value);
		} else {
			rh_tadd(line, sizeof(line), &len, " %#x=%s", list[i].addr, value);
		}
	}
	printf("%s\n", line);
}

static void
rh_flush_say(const char *why, const struct rh_flush *r)
{
	if (r->error != 0) {
		printf("rpmh_sleep: flush %u (%s) REFUSED, error %d: %s (TCS %u status %#x); %s\n", rh_flushes, why, r->error,
		    r->what != NULL ? r->what : "?", r->busy_tcs, r->busy_status, r->wrote ? "TCS 2-7 invalidated" : "nothing written");
		return;
	}
	printf("rpmh_sleep: flush %u (%s): the sleep set %u commands (TCS 2-4), the wake set %u (TCS 5-7), every one read "
	    "back as written\n", rh_flushes, why, r->sleep_n, r->wake_n);
	printf("rpmh_sleep: left out: %u the same asleep, %u unpaired, %u whose ACTIVE vote did not go through; TCS 2-7's "
	    "control as found %#x %#x %#x %#x %#x %#x\n", r->same, r->unpaired, r->unsent, r->control[0], r->control[1],
	    r->control[2], r->control[3], r->control[4], r->control[5]);
	rh_cmds_say("rpmh_sleep: sleep:", r->sleep, r->sleep_n);
	rh_cmds_say("rpmh_sleep: wake:", r->wake, r->wake_n);
}

/* "display=4 camera=4": each client's vote awake (/asleep) */
static void
rh_voters_text(const struct rh_agg *e, char *out, size_t size, bool asleep_too)
{
	char a[16], s[16];
	size_t len = 0;

	out[0] = 0;
	for (unsigned c = 0; c < RHC_COUNT; c++) {
		if (!(e->voters & (1u << c))) {
			continue;
		}
		rh_value_text(e->addr, e->active[c], a, sizeof(a));
		rh_value_text(e->addr, e->sleep[c], s, sizeof(s));
		if (asleep_too) {
			rh_tadd(out, size, &len, "%s%s=%s>%s", len ? " " : "", rh_client_names[c], a, s);
		} else {
			rh_tadd(out, size, &len, "%s%s=%s", len ? " " : "", rh_client_names[c], a);
		}
	}
}

/*
 * The ownership step (the design's: an explicit ACTIVE vote of ours on what the boot chain may have voted in our name,
 * so that the WAKE value is known): a vote is made only where the level in force today is known. In practice that is
 * nothing new on the usual line: MC0/SH0/ACV are cpufreq's (ddr=2), mmcx.lvl the display's at 120 Hz -- they are
 * reported. Left out, not guessed: xo.lvl, cx.lvl, mx.lvl without their drivers' votes, and the other BCMs.
 */
static const struct {
	const char *res;
	unsigned kind;
	uint32_t value, sleep;          /* the vote to own it with when no client of ours votes it (RH_UNSET: not known) */
	const char *why;
} rh_own_list[] = {
	{ "xo.lvl", RH_ARC, RH_UNSET, RH_UNSET, "no client of ours votes it, and the level the boot chain left is not known" },
	{ "cx.lvl", RH_ARC, RH_UNSET, RH_UNSET, "only cdsp=1 votes it; the boot chain's vote is not readable" },
	{ "mx.lvl", RH_ARC, RH_UNSET, RH_UNSET, "only the camera votes it, once it ran; the boot chain's level is not known" },
	{ "mmcx.lvl", RH_ARC, RH_UNSET, RH_UNSET, "the display votes it at 120 Hz (mdp_clk=400); without that not known" },
	{ "MC0", RH_BCM, RH_UNSET, RH_UNSET, "cpufreq (ddr=2) and the display vote it; the boot chain's vote is not readable" },
	{ "SH0", RH_BCM, RH_UNSET, RH_UNSET, "as MC0" },
	/* (x 0, y 8: the application processors' bit, which the boot chain had voted already: hakios.cpufreq.c) */
	{ "ACV", RH_BCM, RH_BCM_NONE | 1u << 29 | 8u, RH_BCM_NONE, "" },
};

static void
rh_own(void)
{
	for (unsigned i = 0; i < sizeof(rh_own_list) / sizeof(rh_own_list[0]); i++) {
		const char *res = rh_own_list[i].res;
		uint32_t address = 0, aux = 0, len = 0, voters = 0;
		char held[112];
		int error;

		held[0] = 0;
		if (!rh_take()) {
			printf("rpmh_sleep: ownership: %s: left out (the TCS stayed busy)\n", res);
			continue;
		}
		error = rh_poisoned ? EIO : rh_map();
		if (!error) error = rh_lookup_slave(res, rh_own_list[i].kind, &address, &aux, &len);
		if (!error) {
			const struct rh_agg *e;

			lck_mtx_lock(&hakios_rsc_lock);
			e = rh_agg_find(address);
			if (e != NULL) {
				voters = e->voters;
				rh_voters_text(e, held, sizeof(held), true);
			}
			lck_mtx_unlock(&hakios_rsc_lock);
		}
		if (error) {
			printf("rpmh_sleep: ownership: %s: not voted (error %d)\n", res, error);
		} else if (voters != 0) {
			printf("rpmh_sleep: ownership: %s (%#x) ours already: %s\n", res, address, held);
		} else if (rh_own_list[i].value != RH_UNSET) {
			const uint32_t offsets[1] = {0}, values[1] = {rh_own_list[i].value}, sleeps[1] = {rh_own_list[i].sleep};

			error = rh_vote(RHC_OWN, res, address, offsets, values, sleeps, 1);
			printf("rpmh_sleep: ownership: %s (%#x) no vote of ours yet: owned with %#x (asleep %#x): error %d\n", res,
			    address, values[0], sleeps[0], error);
		} else {
			printf("rpmh_sleep: ownership: %s (%#x) left out: %s\n", res, address, rh_own_list[i].why);
		}
		__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	}
	printf("rpmh_sleep: ownership: the other BCMs (the boot chain's SN0, SN7, SN11, CN0 left in TCS 0) left out: their "
	    "levels are not known\n");
}

/* the thread call: the ownership step once (20 s after the drivers' start), then a flush whenever a vote changed */
static void
rh_sleep_work(thread_call_param_t p0, thread_call_param_t p1)
{
	bool first = !rh_owned;
	uint64_t later;
	int error = 0;

	(void)p0;
	(void)p1;
	if (first) {
		rh_own();
		rh_owned = true;
	}
	__atomic_store_n(&rh_kick_pending, false, __ATOMIC_RELAXED);
	lck_mtx_lock(&hakios_rsc_lock);
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		error = EBUSY;
		printf("rpmh_sleep: a vote in progress (rh_lock): the flush again in 1 s\n");
	} else {
		if (first || rh_agg_dirty) {
			error = rh_flush_held(&rh_last);
			rh_flush_say(first ? "the first, after the ownership step" : "a vote changed", &rh_last);
		}
		__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	}
	if (error == EBUSY) {
		if (rh_retries >= 10) {
			printf("rpmh_sleep: still busy after %u tries: no flush until the next vote\n", rh_retries);
		} else if (!__atomic_exchange_n(&rh_kick_pending, true, __ATOMIC_RELAXED)) {
			rh_retries++;
			nanoseconds_to_absolutetime(NSEC_PER_SEC, &later);
			thread_call_enter_delayed(rh_sleep_call, mach_absolute_time() + later);
		}
	}
	lck_mtx_unlock(&hakios_rsc_lock);
}

/* from hakios_input_init() (bsd/dev/hakios.input.c), once the drivers have started */
void
umi_rpmh_sleep_init(void)
{
	uint32_t on = 0;
	uint64_t later;

	if (!rh_sleep_on()) {
		if (PE_parse_boot_argn("rpmh_sleep", &on, sizeof(on)) && on == 1) {
			printf("rpmh_sleep=1: not a Redmi K40 (alioth): off\n");
		}
		return;
	}
	rh_sleep_call = thread_call_allocate_with_options(rh_sleep_work, NULL, THREAD_CALL_PRIORITY_LOW, 0);
	if (rh_sleep_call == NULL) {
		printf("rpmh_sleep=1: no thread call: the votes are aggregated, the sleep and wake sets never written\n");
		return;
	}
	nanoseconds_to_absolutetime(20 * NSEC_PER_SEC, &later);
	thread_call_enter_delayed(rh_sleep_call, mach_absolute_time() + later);
	printf("rpmh_sleep=1: DRV 2's votes by client (ACTIVE: the highest); in 20 s the ownership step, then the sleep set "
	    "(TCS 2-4) and the wake set (TCS 5-7), never sent before the stage S2\n");
}

/*
 * For the system's sleep (stage S2; nothing calls it yet): the sets made current right before the cluster powers down,
 * with interrupts off -- nothing waited for, nothing said. EBUSY while a vote is in progress (rh_lock or hakios_rsc_lock
 * held) or an ACTIVE TCS is busy, as Linux's rpmh_rsc_cpu_pm_callback() refuses; 0 at once when nothing changed.
 */
int
umi_rpmh_sleep_flush(void)
{
	int error = 0;

	if (!rh_sleep_on()) {
		return ENOTSUP;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	if (!lck_mtx_try_lock(&hakios_rsc_lock)) {
		__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
		return EBUSY;
	}
	for (uint32_t t = 0; rh_tcs != 0 && t < RH_ACTIVE_N; t++) {
		uint32_t status = rh_read(rh_tcs, t * RH_TCS_STRIDE + RH_STATUS);

		if (status == 0 || status == 0xffffffffu) {
			error = EBUSY;
		}
	}
	if (!error && (rh_agg_dirty || !rh_sleep_written || rh_sleep_broken)) {
		error = rh_flush_held(&rh_last);
	}
	lck_mtx_unlock(&hakios_rsc_lock);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/*
 * For the drivers that write ACTIVE TCS 0 themselves -- hakios.adsp.c's and hakios.slpi.c's rails() (lcx/lmx, under
 * hakios_rsc_lock), hakios.cpufreq.c's ddr_raise() (MC0, SH0, ACV) -- with rpmh_sleep=1 (else they are not called, and
 * would change nothing): a vote into the table and the value to send for it (the highest), then what went out.
 */
bool
umi_rpmh_sleep_enabled(void)
{
	return rh_sleep_on();
}

uint32_t
umi_rpmh_sleep_vote_locked(const char *client, const char *res, uint32_t address, uint32_t value, uint32_t sleep)
{
	const struct rh_agg *e;

	if (!rh_sleep_on() || address == 0) {
		return value;
	}
	e = rh_agg_vote(rh_client(client), res, address, value, sleep);
	return e != NULL && rh_agg_value(e, false) != RH_UNSET ? rh_agg_value(e, false) : value;
}

void
umi_rpmh_sleep_sent_locked(uint32_t address, uint32_t value, bool ok)
{
	struct rh_agg *e;

	if (!rh_sleep_on() || (e = rh_agg_find(address)) == NULL) {
		return;
	}
	rh_agg_sent(e, value, ok);
	rh_sleep_kick();
}

/* (a vote already made by the caller itself, when its client is the only voter of that command: ddr_raise()) */
void
umi_rpmh_sleep_note(const char *client, const char *res, uint32_t address, uint32_t value, uint32_t sleep, bool ok)
{
	if (!rh_sleep_on() || address == 0) {
		return;
	}
	if (ml_get_interrupts_enabled()) {
		lck_mtx_lock(&hakios_rsc_lock);
	} else if (!lck_mtx_try_lock(&hakios_rsc_lock)) {
		rh_agg_lost = true;
		return;
	}
	(void)umi_rpmh_sleep_vote_locked(client, res, address, value, sleep);
	umi_rpmh_sleep_sent_locked(address, value, ok);
	lck_mtx_unlock(&hakios_rsc_lock);
}

/*
 * On the way back to the loader (osfmk/arm64/loader_return.c loader_return(): the other processors stopped, interrupts
 * off; no lock taken -- a stopped processor may hold one): TCS 2-7 cleared, if this kernel wrote them, so that nothing
 * of ours is left to be sent by the hardware for the loader or the next kernel. The loader's log only.
 */
void
umi_rpmh_sleep_quiesce(void)
{
	uint32_t left = 0;

	if (!rh_sleep_written || rh_tcs == 0 || rh_ncpt < 3 || rh_ncpt > 16) {
		return;
	}
	for (uint32_t t = RH_SLEEP_TCS; t < RH_SLEEP_TCS + 2 * RH_SET_TCS; t++) {
		uint32_t b = t * RH_TCS_STRIDE;

		rh_write(rh_tcs, b + RH_ENABLE, 0);
		rh_write(rh_tcs, b + RH_WAIT, 0);
		for (uint32_t c = 0; c < rh_ncpt; c++) {
			rh_write(rh_tcs, b + c * RH_CMD_STRIDE + RH_MSGID, 0);
			rh_write(rh_tcs, b + c * RH_CMD_STRIDE + RH_ADDR, 0);
			rh_write(rh_tcs, b + c * RH_CMD_STRIDE + RH_DATA, 0);
		}
		left |= rh_read(rh_tcs, b + RH_ENABLE);
	}
	rh_sleep_written = false;
	printf("rpmh_sleep: the sleep and wake sets cleared for the loader (TCS 2-7 enable %s)\n", left ? "NOT 0" : "0");
}

/* kern.hakios.rpmh_sleep: the table, the last flush, and TCS 2-7 read now */
static size_t
rh_sleep_text(char *buf, size_t size)
{
	static const char *const class_text[4] = { "in the sets", "the same asleep", "UNPAIRED", "its ACTIVE vote NOT sent" };
	size_t len = 0;
	char voters[200], a[16], s[16], sent[16];

	if (!rh_sleep_on()) {
		rh_tadd(buf, size, &len, "rpmh_sleep is off (boot-arg rpmh_sleep=1, on a Redmi K40): every vote goes to RPMh as "
		    "it always did, and TCS 2-7 are not written\n");
		return len;
	}
	lck_mtx_lock(&hakios_rsc_lock);
	rh_tadd(buf, size, &len, "rpmh_sleep=1: %u commands in the table%s; the ownership step %s; %u flushes\n", rh_agg_n,
	    rh_agg_lost ? " (a vote was LOST: no set is written)" : "", rh_owned ? "done" : "not yet (20 s after the drivers' start)",
	    rh_flushes);
	rh_tadd(buf, size, &len, "the votes (client=awake>asleep), the highest awake and asleep, what was sent:\n");
	for (unsigned i = 0; i < rh_agg_n; i++) {
		const struct rh_agg *e = &rh_agg[i];
		uint32_t wake, sleep;
		unsigned how = rh_agg_class(e, &wake, &sleep);

		rh_voters_text(e, voters, sizeof(voters), true);
		rh_value_text(e->addr, wake, a, sizeof(a));
		rh_value_text(e->addr, sleep, s, sizeof(s));
		rh_value_text(e->addr, e->sent, sent, sizeof(sent));
		rh_tadd(buf, size, &len, "  %-11s %#07x  %s | awake %s, asleep %s; sent %s (%s): %s\n", e->name, e->addr, voters, a, s,
		    sent, e->sent_ok ? "done" : "NOT done", class_text[how]);
	}
	if (rh_flushes == 0) {
		rh_tadd(buf, size, &len, "no flush yet\n");
	} else {
		rh_tadd(buf, size, &len, "the last flush (%u): error %d%s%s, %llu ms after the start: sleep %u + wake %u commands; "
		    "left out: %u the same asleep, %u unpaired, %u not sent; TCS 2-7 were %s, now %s\n", rh_flushes, rh_last.error,
		    rh_last.what != NULL ? ", " : "", rh_last.what != NULL ? rh_last.what : "",
		    (unsigned long long)(rh_last.at_ns / 1000000ULL), rh_last.sleep_n, rh_last.wake_n, rh_last.same,
		    rh_last.unpaired, rh_last.unsent, rh_last.wrote ? "written" : "not touched",
		    rh_sleep_broken ? "INVALIDATED for good" : rh_sleep_written ? "ours" : "not ours");
	}
	if (rh_tcs == 0 || rh_ncpt < 3 || rh_ncpt > 16) {
		rh_tadd(buf, size, &len, "TCS 2-7: not read (the RSC is not mapped yet)\n");
	} else {
		for (uint32_t t = RH_SLEEP_TCS; t < RH_SLEEP_TCS + 2 * RH_SET_TCS; t++) {
			uint32_t b = t * RH_TCS_STRIDE, enable = rh_read(rh_tcs, b + RH_ENABLE);

			rh_tadd(buf, size, &len, "TCS %u (%s): status %#x control %#x enable %#x wait %#x:", t,
			    t < RH_SLEEP_TCS + RH_SET_TCS ? "sleep" : "wake", rh_read(rh_tcs, b + RH_STATUS),
			    rh_read(rh_tcs, b + RH_CONTROL), enable, rh_read(rh_tcs, b + RH_WAIT));
			for (uint32_t c = 0; c < rh_ncpt; c++) {
				uint32_t at = b + c * RH_CMD_STRIDE, addr = rh_read(rh_tcs, at + RH_ADDR), data = rh_read(rh_tcs, at + RH_DATA);
				const struct rh_agg *e = rh_agg_find(addr);

				if (addr == 0 && data == 0) {
					continue;
				}
				rh_value_text(addr, data, a, sizeof(a));
				rh_tadd(buf, size, &len, " %s%s=%s(%#x)", (enable >> c) & 1u ? "" : "-", e != NULL ? e->name : "?", a,
				    rh_read(rh_tcs, at + RH_MSGID));
			}
			rh_tadd(buf, size, &len, "\n");
		}
	}
	lck_mtx_unlock(&hakios_rsc_lock);
	return len;
}

SYSCTL_DECL(_kern_hakios);

static int
rh_sleep_sysctl SYSCTL_HANDLER_ARGS
{
	const size_t size = 16 * 1024;
	char *buf = kalloc_data(size, Z_WAITOK | Z_ZERO);
	size_t n;
	int error;

	(void)oidp;
	(void)arg1;
	(void)arg2;
	if (buf == NULL) {
		return ENOMEM;
	}
	n = rh_sleep_text(buf, size);
	error = SYSCTL_OUT(req, buf, n + 1);
	kfree_data(buf, size);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, rpmh_sleep, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, rh_sleep_sysctl,
    "A", "rpmh_sleep=1: DRV 2's votes by client, the last flush of the sleep and wake sets, TCS 2-7 read now");
