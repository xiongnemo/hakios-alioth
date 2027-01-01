/* UMI PM8150A L1 ACTIVE vote through the SM8250 RPMh apps DRV.
 * Adapted from the validated older UMI project; bounded waits, no recovery
 * or sleep/wake programming. Used by the gated UMI touch and PCIe clients. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <machine/machine_routines.h>

/* Preserve hardware diagnostics in the USB log even in quiet UI boots. */
extern void hakios_tl(const char *, ...) __printflike(1, 2);
#define printf hakios_tl
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern lck_mtx_t hakios_rsc_lock;
int umi_rpmh_vreg_enable(const char *res, unsigned mv);
int umi_rpmh_wifi_power(void);
int umi_rpmh_bluetooth_power(void);
int umi_rpmh_camera_vreg(unsigned rail, bool enable);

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
#define RH_REPLY        0x40u
#define RH_READ_ACK     (8u | (1u << 8))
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
static bool rh_slot1_quarantined;     /* only the FPC probe borrows TCS1 exclusively */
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
	if (t == 1 && rh_slot1_quarantined) return false;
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

/* Only the one-command FPC transactions use TCS1 exclusively. `read' makes it
 * a read (Linux rpmh-rsc.c, pre-v3 register layout). The rest is what the
 * request saw, for the log: a way out that said nothing cost a phone round. */
struct rh_probe {
	bool read;
	uint32_t reply;                 /* of a read, as it came */
	uint32_t was, late;             /* the reply register before the request, and after the clean-up */
	uint32_t status, irq, idle;     /* at the last look */
	unsigned us;
	const char *stop;               /* where it ended; NULL: answered and cleaned up */
};

static int
rh_stop(struct rh_probe *probe, const char *why, int error)
{
	if (probe) probe->stop = why;
	return error;
}

/* One ACTIVE request of up to three commands to one resource. */
static int
rh_send_cmds_locked(uint32_t address, const uint32_t *offsets, const uint32_t *values, unsigned commands,
    struct rh_probe *probe)
{
	bool *quarantine = probe ? &rh_slot1_quarantined : &rh_poisoned;
	bool reading = probe && probe->read;
	if (probe && (commands != 1 || *quarantine)) return rh_stop(probe, "not sent, TCS1 is quarantined", EIO);
	int chosen = -1;
	for (unsigned t = 0; t < RH_ACTIVE_N; ++t) {
		uint32_t b = t * RH_TCS_STRIDE;
		uint32_t enabled = rh_read(rh_tcs, b + RH_ENABLE);
		if (!probe) printf("UMI RPMH: ACTIVE TCS%u idle=%#x control=%#x enable=%#x wait=%#x\n",
		    t, rh_read(rh_tcs, b + RH_STATUS), rh_read(rh_tcs, b + RH_CONTROL),
		    enabled, rh_read(rh_tcs, b + RH_WAIT));
		if (enabled & ~((1u << rh_ncpt) - 1u)) {
			return rh_stop(probe, "not sent, a command beyond a set's size", EIO);
		}
		for (unsigned c = 0; c < rh_ncpt; ++c) {
			if ((enabled & (1u << c)) &&
			    (rh_read(rh_tcs, b + RH_ADDR + c * RH_CMD_STRIDE) & ~15u) == address) {
				printf("UMI RPMH: conflicting inherited VRM request in TCS%u\n", t);
				return rh_stop(probe, "not sent, the rail's request waits in a set", EBUSY);
			}
		}
		if (chosen < 0 && (!probe || t == 1) && rh_free(t)) {
			chosen = (int)t;
		}
	}
	if (chosen < 0) {
		printf("UMI RPMH: no empty idle ACTIVE TCS; leaving inherited state intact\n");
		return rh_stop(probe, "not sent, TCS1 is not free", EBUSY);
	}
	unsigned t = (unsigned)chosen;
	uint32_t b = t * RH_TCS_STRIDE, bit = 1u << t;
	uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
	uint32_t inherited_control = rh_read(rh_tcs, b + RH_CONTROL);
	if (irq_en == 0xffffffffu || !rh_free(t)) {
		return rh_stop(probe, "not sent, TCS1 was taken", EBUSY);
	}
	rh_uncertain_irq = bit;
	/* Only this TCS's source is masked. Other sources/CPU IRQs remain intact. */
	if (!rh_sync(RH_IRQ_EN, irq_en & ~bit)) {
		*quarantine = true;
		return rh_stop(probe, "not sent, its interrupt cannot be masked", EIO);
	}
	if (!rh_free(t)) {
		/* No payload was touched. Do not acknowledge somebody else's IRQ. */
		if (!rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
			*quarantine = true;
		}
		return rh_stop(probe, "not sent, TCS1 was taken late", EBUSY);
	}
	/* From here an uncertain write/timeout quarantines our slot for this boot. */
	*quarantine = true;
	uint32_t command_mask = (1u << commands) - 1;
	if (!probe) printf("UMI RPMH: TCS%u ACTIVE %#x = %u commands=%u second=%u irq-enable=%#x\n",
	    t, address, values[0], commands, commands > 1 ? values[1] : 0, irq_en);
	for (unsigned c = 0; c < commands; ++c) {
		uint32_t cmd = b + c * RH_CMD_STRIDE;
		if (!rh_sync(cmd + RH_MSGID, reading ? RH_READ_ACK : RH_WRITE_ACK) ||
		    !rh_sync(cmd + RH_ADDR, address + offsets[c]) ||
		    (!reading && !rh_sync(cmd + RH_DATA, values[c]))) {
			return rh_stop(probe, "not sent, the command does not stay", EIO);
		}
	}
	if (!rh_sync(b + RH_WAIT, command_mask) || !rh_sync(b + RH_ENABLE, command_mask) ||
	    !rh_sync(b + RH_CONTROL, 0) || !rh_sync(b + RH_CONTROL, RH_AMC_EN)) {
		return rh_stop(probe, "not sent, TCS1 cannot be armed", EIO);
	}
	/* The live DT's DRV2 interrupt is SPI5 (GIC INTID37), level high.
	 * Latch a completion IRQ only while that line is masked at the GIC and
	 * belongs to nonsecure Group1. No GIC state is changed. Without this
	 * latch, a fast transaction can finish before the first busy sample and
	 * leave only CMD_STATUS values identical to the previous transaction.
	 */
	bool latch_irq = rh_gic && (rh_read(rh_gic, 0x84) & (1u << 5)) &&
	    !(rh_read(rh_gic, 0x104) & (1u << 5)) && !(rh_read(rh_gic, 0xc08) & (2u << 10));
	if (latch_irq && !rh_sync(RH_IRQ_EN, rh_read(rh_tcs, RH_IRQ_EN) | bit)) {
		return rh_stop(probe, "not sent, its interrupt cannot be latched", EIO);
	}
	if (probe) probe->was = rh_read(rh_tcs, b + RH_REPLY);
	rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
	uint32_t irq = 0, idle = 0, status[3] = {0, 0, 0};
	bool done = false, progress = false;
	unsigned us = 0;
	for (; us < RH_TIMEOUT_US; ++us) {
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
	if (probe) {
		probe->status = status[0];
		probe->irq = irq;
		probe->idle = idle;
		probe->us = us;
	}
	if (!probe || !done) printf("UMI RPMH: TCS%u done=%d latch=%d irq=%#x idle=%#x control=%#x cmd-status=%#x/%#x/%#x\n",
	    t, done, latch_irq, irq, idle, rh_read(rh_tcs, b + RH_CONTROL), status[0], status[1], status[2]);
	if (!done) {
		printf("UMI RPMH: timeout; TCS quarantined, IRQ remains masked; no reset/retry\n");
		return rh_stop(probe, "no completion", ETIMEDOUT);
	}
	if (reading) probe->reply = rh_read(rh_tcs, b + RH_REPLY);
	/* Proven completion: clear trigger before mode, then free only our commands. */
	if (!rh_sync(RH_IRQ_EN, rh_read(rh_tcs, RH_IRQ_EN) & ~bit) ||
	    !rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, inherited_control) ||
	    !rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		return rh_stop(probe, "answered, but TCS1 cannot be cleaned", EIO);
	}
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit); /* W1C: never clear other TCS bits */
	uint32_t left = rh_read(rh_tcs, RH_IRQ_STATUS);
	if (left & bit) {
		if (probe) probe->irq = left;
		return rh_stop(probe, "answered, but its interrupt stays pending", EIO);
	}
	if (!rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
		return rh_stop(probe, "answered, but the interrupt mask does not return", EIO);
	}
	if (probe) probe->late = rh_read(rh_tcs, b + RH_REPLY);
	*quarantine = false;
	if (!probe) printf("UMI RPMH: ACTIVE vote complete (rail voltage requires hardware verification)\n");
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
	int error = rh_send_cmds_locked(address, offsets, values, commands, NULL);
	if (rh_poisoned && rh_uncertain_irq) {
		uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
		if (irq_en != 0xffffffffu) (void)rh_sync(RH_IRQ_EN, irq_en & ~rh_uncertain_irq);
	}
	if (!rh_poisoned) rh_uncertain_irq = 0;
	lck_mtx_unlock(&hakios_rsc_lock);
	return error;
}

static void rh_fpc_control(uint32_t address, unsigned mv, bool enable);

static int
rh_send_state(uint32_t address, unsigned mv, bool set_ldo_mode, bool enable)
{
	/* Touch's PMIC5 LDO needs HPM. Wi-Fi's shared SMPS/LDO rails retain
	 * their inherited mode; a PMIC5 LDO mode must not be applied to an SMPS. */
	const uint32_t offsets[3] = {0, set_ldo_mode ? 8u : 4u, 4};
	const uint32_t values[3] = {mv, set_ldo_mode ? 7u : (uint32_t)enable, (uint32_t)enable};
	int error = rh_send_cmds(address, offsets, values, set_ldo_mode ? 3 : 2);
	if (!error) rh_fpc_control(address, mv, enable);        /* (fpc_diag=vote only; no say in the result) */
	return error;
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
int umi_rpmh_bcm_vote(const char *res, unsigned vote_x, unsigned vote_y);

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

		printf("UMI RPMH: %s BCM unit data %#x %#x\n", res, len >= 4 ? rh_read(rh_db, aux & ~3u) : 0, len);
		error = rh_send_cmds(address, offsets, values, 1);
	}
out:
	printf("UMI RPMH: %s ACTIVE bus vote %#x/%#x: error %d\n", res, vote_x, vote_y, error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

int
umi_rpmh_arc_level(const char *res, unsigned corner)
{
	uint32_t address = 0, aux = 0, len = 0, level = 0;
	int error = EIO;
	char levels[96];
	int n = 0;
	bool found = false;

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
	}
	if (!error) {
		printf("UMI RPMH: %s levels:%s; corner %u is level %u\n", res, levels, corner, found ? level : 99);
		if (!found) error = ERANGE;
	}
	if (!error) {
		const uint32_t offsets[1] = {0}, values[1] = {level};

		error = rh_send_cmds(address, offsets, values, 1);
	}
out:
	printf("UMI RPMH: %s ACTIVE corner %u: error %d\n", res, corner, error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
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
	if (!error) error = rh_send_state(address, rails[rail].mv, true, enable);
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
	if (!error) error = rh_send_state(address, mv, true, enable);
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
	if (!error) error = rh_send_state(address, 3072, true, true);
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
		error = rh_send(address, mv, true);
	}
out:
	if (error) {
		printf("UMI RPMH: enable failed errno=%d\n", error);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/* Exact UMI supplies from the merged stock DT, not a generic regulator API.
 * ACTIVE votes are held until reset; no SLEEP/WAKE votes or shared-rail disable.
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
		error = rh_send(addresses[i], rails[i].mv, false);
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
		error = rh_send(addresses[i], rails[i].mv, false);
	}
out:
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/*
 * PM8150 L13A, only the two alternative side sensor nodes on alioth.
 * A read returns the application processors' own DRV2 vote, not the
 * aggregate of all voters. No SLEEP, WAKE, mode or direct PMIC writes.
 * Keep both locks across the pulse. The caller must leave reset asserted.
 *
 * What a read may hold (Linux qcom-rpmh-regulator.c): bit 0 of the enable
 * register, bits 12:0 of the voltage, in mV. Measured on the phone with
 * fpc_diag=vote (2027-01-02): a register nobody here voted on answers 0;
 * after a vote it answers the value and bit 31 (1800 mV: 0x80000708, on:
 * 0x80000001), for seven rails of seven. No vote for off was among them: an
 * off with the bit and one without it are both taken. The pulse of
 * 2027-01-01 compared that bit too, and ended as a vote that had not been
 * undone. So bit 31, and it alone, is left out of a comparison. Any other
 * bit beyond the field is still a difference, and the log prints the whole
 * word.
 */
#define FPC_MV 3304u
#define FPC_VOLTAGE 0u
#define FPC_ENABLE 4u
#define FPC_ENABLE_FIELD 1u
#define FPC_VOLTAGE_FIELD 0x1fffu
#define FPC_VOTED 0x80000000u           /* this processor has voted on the register */
#define FPC_SLOT RH_TCS_STRIDE

int umi_rpmh_fpc_vote(bool *restored);
int umi_rpmh_fpc_cycle(bool (*prepare)(void *), void (*pulse)(void *), void *arg, bool *restored);

/* What ended a probe: the first reason only, with the value wanted and the one found. */
struct rh_fpc_end {
	const char *phase, *why;
	uint32_t want, got;
};

/* One pass, no retries: at most two first reads, two write and read pairs,
 * one check and two pairs on the way back. Said once both locks are free. */
struct rh_fpc_step {
	const char *phase;
	uint32_t offset, value;
	int error;
	struct rh_probe probe;
};
struct rh_fpc_trace {
	uint32_t base, msg, addr, data;
	unsigned count;
	struct rh_fpc_step steps[11];
	struct rh_fpc_end first, back;  /* on the way in, and giving back */
};

static int
rh_fpc_stop(struct rh_fpc_end *end, const char *phase, const char *why, uint32_t want, uint32_t got, int error)
{
	if (!end->phase) *end = (struct rh_fpc_end){ .phase = phase, .why = why, .want = want, .got = got };
	return error;
}

static int
rh_fpc_command(struct rh_fpc_trace *trace, struct rh_fpc_end *end, const char *phase,
    uint32_t offset, uint32_t value, uint32_t *reply)
{
	if (trace->count >= sizeof(trace->steps) / sizeof(trace->steps[0])) {
		return rh_fpc_stop(end, phase, "too many requests", 0, trace->count, EIO);
	}
	struct rh_fpc_step *step = &trace->steps[trace->count++];
	step->phase = phase;
	step->offset = offset;
	step->value = value;
	step->probe.read = reply != NULL;
	step->probe.reply = ~0u;
	int error = rh_send_cmds_locked(trace->base, &offset, &value, 1, &step->probe);
	step->error = error;
	if (rh_slot1_quarantined && rh_uncertain_irq) {
		uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
		if (irq_en != ~0u) (void)rh_sync(RH_IRQ_EN, irq_en & ~rh_uncertain_irq);
	}
	rh_uncertain_irq = 0;
	if (error) return rh_fpc_stop(end, phase, step->probe.stop, value, step->probe.reply, error);
	if (reply) *reply = step->probe.reply;
	return 0;
}

/* What was voted, of what a read answered. All ones is no answer, and stays what it is. */
static uint32_t
rh_fpc_value(uint32_t reply)
{
	return reply == ~0u ? reply : reply & ~FPC_VOTED;
}

static int
rh_fpc_set(struct rh_fpc_trace *trace, struct rh_fpc_end *end, const char *phase, uint32_t offset, uint32_t value)
{
	uint32_t readback = ~0u;
	int error = rh_fpc_command(trace, end, phase, offset, value, NULL);
	if (!error) error = rh_fpc_command(trace, end, phase, offset, 0, &readback);
	if (error) return error;
	return rh_fpc_value(readback) == value ? 0 : rh_fpc_stop(end, phase, "the vote reads back different", value, readback, EIO);
}

/* Why TCS1 is not free: the register that says so, in the order rh_free() asks. */
static int
rh_fpc_busy(struct rh_fpc_end *end, const char *phase)
{
	uint32_t idle = rh_read(rh_tcs, FPC_SLOT + RH_STATUS), control = rh_read(rh_tcs, FPC_SLOT + RH_CONTROL);
	uint32_t enabled = rh_read(rh_tcs, FPC_SLOT + RH_ENABLE), wait = rh_read(rh_tcs, FPC_SLOT + RH_WAIT);
	uint32_t irq = rh_read(rh_tcs, RH_IRQ_STATUS);
	if (rh_slot1_quarantined) return rh_fpc_stop(end, phase, "quarantined before", 0, 1, false);
	if (!idle || idle == ~0u) return rh_fpc_stop(end, phase, "not idle (status)", 1, idle, false);
	if (control & ~RH_AMC_EN) return rh_fpc_stop(end, phase, "in use (control)", RH_AMC_EN, control, false);
	if (enabled) return rh_fpc_stop(end, phase, "in use (commands)", 0, enabled, false);
	if (wait) return rh_fpc_stop(end, phase, "in use (wait mask)", 0, wait, false);
	if (irq & 2u) return rh_fpc_stop(end, phase, "its interrupt is pending", 0, irq, false);
	return rh_fpc_stop(end, phase, "in use a moment ago", 0, 0, false);
}

static bool
rh_fpc_available(struct rh_fpc_trace *trace)
{
	/* Only this board's known geometry. Reject a pending vote in any of
	 * the eight ordinary command sets, including SLEEP and WAKE. */
	static const char phase[] = "TCS1";
	struct rh_fpc_end *end = &trace->first;
	uint32_t id = rh_read(rh_rsc, 0), config = rh_read(rh_rsc, 0x0c);
	if (id != 0x20000) return rh_fpc_stop(end, phase, "another sequencer", 0x20000, id, false);
	if (config != 0x800c8104) return rh_fpc_stop(end, phase, "another geometry", 0x800c8104, config, false);
	if (!rh_free(1)) return rh_fpc_busy(end, phase);
	for (unsigned t = 0; t < RH_NORMAL_N; t++) {
		uint32_t b = t * RH_TCS_STRIDE;
		uint32_t enabled = rh_read(rh_tcs, b + RH_ENABLE);
		if (enabled >> rh_ncpt) return rh_fpc_stop(end, phase, "a command beyond a set's size", 0, enabled, false);
		for (unsigned c = 0; c < rh_ncpt; c++) {
			if (!(enabled & (1u << c))) continue;
			uint32_t addr = rh_read(rh_tcs, b + RH_ADDR + c * RH_CMD_STRIDE);
			if (addr == ~0u || (addr & ~15u) == trace->base) {
				return rh_fpc_stop(end, phase, "a vote for the rail waits in a set", t, addr, false);
			}
		}
	}
	return true;
}

/* hakios_rsc_lock and TCS1, or neither. rh_lock is the caller's. */
static bool
rh_fpc_borrow(struct rh_fpc_trace *trace)
{
	if (!lck_mtx_try_lock(&hakios_rsc_lock)) {
		return rh_fpc_stop(&trace->first, "TCS1", "the sequencer's lock is taken", 0, 1, false);
	}
	if (!rh_fpc_available(trace)) {
		lck_mtx_unlock(&hakios_rsc_lock);
		return false;
	}
	trace->msg = rh_read(rh_tcs, FPC_SLOT + RH_MSGID);
	trace->addr = rh_read(rh_tcs, FPC_SLOT + RH_ADDR);
	trace->data = rh_read(rh_tcs, FPC_SLOT + RH_DATA);
	return true;
}

/* TCS1 as it was found, then the lock. `restored': whether every vote is known to be back. */
static bool
rh_fpc_give_back(struct rh_fpc_trace *trace, bool restored)
{
	static const char phase[] = "giving TCS1 back";
	struct rh_fpc_end *end = &trace->back;
	if (rh_slot1_quarantined) {
		restored = rh_fpc_stop(end, phase, "a request left it uncertain", 0, 1, false);
	} else if (!rh_free(1)) {
		restored = rh_fpc_busy(end, phase);
	} else if (!rh_sync(FPC_SLOT + RH_MSGID, trace->msg) || !rh_sync(FPC_SLOT + RH_ADDR, trace->addr) ||
	    !rh_sync(FPC_SLOT + RH_DATA, trace->data)) {
		restored = rh_fpc_stop(end, phase, "its old command does not stay", trace->addr,
		    rh_read(rh_tcs, FPC_SLOT + RH_ADDR), false);
	}
	if (!restored) rh_slot1_quarantined = true;
	lck_mtx_unlock(&hakios_rsc_lock);
	return restored;
}

/* Map, find L13A and borrow TCS1. Nothing is sent. */
static int
rh_fpc_open(struct rh_fpc_trace *trace, const char *mode)
{
	uint32_t aux = 0, len = 0, kind = 0;
	struct rh_fpc_end *end = &trace->first;
	if (rh_poisoned) return rh_fpc_stop(end, "start", "TCS0 is poisoned", 0, 1, EIO);
	if (rh_slot1_quarantined) return rh_fpc_stop(end, "start", "TCS1 is quarantined", 0, 1, EIO);
	int error = rh_map();
	if (error) return rh_fpc_stop(end, "start", "no sequencer or command database", 0, 0, error);
	error = rh_lookup_slave("ldoa13", RH_VRM, &trace->base, &aux, &len);
	if (error) return rh_fpc_stop(end, "start", "no ldoa13 in the command database", 0, 0, error);
	/* A rail the firmware gave an enable-only slot ("XOB", type 2 in the low four bits) has no voltage
	 * register, and a request to it is never answered (Linux abbc1c46276c). 1 is a regulator's slot. */
	if (len >= 4) kind = rh_db16(aux) | (uint32_t)rh_db16(aux + 2) << 16;
	printf("fpc: %s: ldoa13 at %#x, slot kind %#x (%u bytes)\n", mode, trace->base, kind, len);
	if (len >= 4 && (kind & 15u) == 2) return rh_fpc_stop(end, "start", "ldoa13 has no voltage register", 1, kind, ENODEV);
	return rh_fpc_borrow(trace) ? 0 : EBUSY;
}

/* The two reads and nothing else. Both values are kept as they came. */
static int
rh_fpc_look(struct rh_fpc_trace *trace, uint32_t *en, uint32_t *mv)
{
	int error = rh_fpc_command(trace, &trace->first, "enable", FPC_ENABLE, 0, en);
	if (!error) error = rh_fpc_command(trace, &trace->first, "voltage", FPC_VOLTAGE, 0, mv);
	return error;
}

static void
rh_fpc_say_steps(const struct rh_fpc_trace *trace)
{
	/* (hakios_tl cuts a line at 191 characters.) `was' and `late' are the reply register before the
	 * request and after the slot was cleaned: a reply that comes after its completion shows there. */
	for (unsigned i = 0; i < trace->count; i++) {
		const struct rh_fpc_step *s = &trace->steps[i];
		const struct rh_probe *p = &s->probe;
		uint32_t word = p->read ? p->reply : s->value;
		printf("fpc: %u %s %s +%u %#x field=%u was=%#x late=%#x status=%#x irq=%#x idle=%#x us=%u error=%d%s%s\n",
		    i + 1, s->phase, p->read ? "read" : "write", s->offset, word,
		    word & (s->offset == FPC_ENABLE ? FPC_ENABLE_FIELD : FPC_VOLTAGE_FIELD), p->was, p->late,
		    p->status, p->irq, p->idle, p->us, s->error, p->stop ? ": " : "", p->stop ? p->stop : "");
	}
}

static void
rh_fpc_say_end(const char *way, const struct rh_fpc_end *end)
{
	if (end->phase) {
		printf("fpc: %s stopped at %s: %s, want=%#x got=%#x\n", way, end->phase,
		    end->why ? end->why : "no reason kept", end->want, end->got);
	}
}

/*
 * fpc_diag=vote. What the sequencer answers for L13A, and nothing else: no
 * vote, no pin. A read does use TCS1, which is handed back as it was found.
 *
 * L13A alone cannot show why the pulse of 2027-01-01 was not undone: every
 * word it reads there was accepted in that round too. The question is what
 * a read returns AFTER a vote of ours. So the next ordinary votes of this
 * boot, which the radios and the cameras cast anyway, are read back too, in
 * the order the pulse does it. Their number is bounded, and one reading
 * without an answer ends it: the vote itself stands, TCS1 stays quarantined,
 * and only a later vote for that same rail is refused, as for any request
 * that still waits. (rh_send_state() calls this with rh_lock held.)
 */
static unsigned rh_fpc_controls[2];     /* how many are still to be read: of votes for off, for on */

static void
rh_fpc_control(uint32_t address, unsigned mv, bool enable)
{
	if (!rh_fpc_controls[enable] || !ml_get_interrupts_enabled()) return;
	rh_fpc_controls[enable]--;

	struct rh_fpc_trace trace = { .base = address };
	uint32_t en = ~0u, volts = ~0u;
	int error = EBUSY;
	bool returned = true;
	if (rh_fpc_borrow(&trace)) {
		error = rh_fpc_look(&trace, &en, &volts);
		returned = rh_fpc_give_back(&trace, true);
	}
	if (!error && returned) {
		bool same = rh_fpc_value(en) == enable && rh_fpc_value(volts) == mv;
		printf("fpc: control %#x: wrote enable=%u voltage=%u, read %#x %#x: %s\n", address, enable, mv, en, volts,
		    same ? "SAME" : "DIFFERENT");
		if (same) return;
		rh_fpc_say_steps(&trace);
		return;
	}
	/* Nothing sent (the lock was taken): the next one may do. Anything else: no more of them. */
	if (trace.count || !returned) rh_fpc_controls[0] = rh_fpc_controls[1] = 0;
	rh_fpc_say_steps(&trace);
	rh_fpc_say_end("control", &trace.first);
	rh_fpc_say_end("control", &trace.back);
	printf("fpc: control %#x: NO READING, error=%d slot=%s, %u more may come\n", address, error,
	    returned ? "returned" : "QUARANTINED", rh_fpc_controls[0] + rh_fpc_controls[1]);
}

int
umi_rpmh_fpc_vote(bool *restored)
{
	struct rh_fpc_trace trace = {0};
	uint32_t en = ~0u, mv = ~0u;

	*restored = true;
	if (!ml_get_interrupts_enabled() || !rh_take()) {
		printf("fpc: vote stopped at start: interrupts off or the votes' lock taken\n");
		return EBUSY;
	}
	int error = rh_fpc_open(&trace, "vote");
	if (!error) {
		error = rh_fpc_look(&trace, &en, &mv);
		*restored = rh_fpc_give_back(&trace, true);
		if (!*restored && !error) error = EIO;
	}
	if (!error) {
		rh_fpc_controls[0] = 4;         /* (a camera's rails as it is closed) */
		rh_fpc_controls[1] = 10;        /* (Wi-Fi's six and Bluetooth's four) */
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	rh_fpc_say_steps(&trace);
	rh_fpc_say_end("vote", &trace.first);
	rh_fpc_say_end("vote", &trace.back);
	if (!error) {
		uint32_t on = rh_fpc_value(en), level = rh_fpc_value(mv);
		printf("fpc: vote: ldoa13 enable=%#x voltage=%#x: %s\n", en, mv,
		    on == 0 && (level == 0 || level == FPC_MV) ? "what the pulse starts from" :
		    (on & ~FPC_ENABLE_FIELD) || (level & ~FPC_VOLTAGE_FIELD) ? "BITS BEYOND THE FIELDS" :
		    on ? "ALREADY VOTED ON" : "ANOTHER VOLTAGE");
	}
	return error;
}

int
umi_rpmh_fpc_cycle(bool (*prepare)(void *), void (*pulse)(void *), void *arg, bool *restored)
{
	struct rh_fpc_trace trace = {0};
	struct rh_fpc_end *end = &trace.first;
	uint32_t mv = ~0u, en = ~0u, check = ~0u;
	bool touched_enable = false, touched_voltage = false, ran = false;

	*restored = true;
	if (!ml_get_interrupts_enabled() || !rh_take()) {
		printf("fpc: pulse stopped at start: interrupts off or the votes' lock taken\n");
		return EBUSY;
	}
	int error = rh_fpc_open(&trace, "pulse");
	if (error) goto out;

	error = rh_fpc_command(&trace, end, "first-enable", FPC_ENABLE, 0, &en);
	if (!error && rh_fpc_value(en) != 0) error = rh_fpc_stop(end, "first-enable", "the rail is voted on", 0, en, EBUSY);
	if (!error) error = rh_fpc_command(&trace, end, "first-voltage", FPC_VOLTAGE, 0, &mv);
	uint32_t before = rh_fpc_value(mv);     /* what is voted again at the end */
	if (!error && before != 0 && before != FPC_MV) {
		error = rh_fpc_stop(end, "first-voltage", "another voltage is voted", FPC_MV, mv, EBUSY);
	}
	if (!error && !prepare(arg)) error = rh_fpc_stop(end, "pins", "see the pins' line", 1, 0, EBUSY);
	if (!error && before == 0) {
		touched_voltage = true;
		error = rh_fpc_set(&trace, end, "set-voltage", FPC_VOLTAGE, FPC_MV);
	}
	if (!error) {
		touched_enable = true;
		error = rh_fpc_set(&trace, end, "set-enable", FPC_ENABLE, 1);
	}
	if (!error) error = rh_fpc_command(&trace, end, "check-voltage", FPC_VOLTAGE, 0, &check);
	if (!error && rh_fpc_value(check) != FPC_MV) {
		error = rh_fpc_stop(end, "check-voltage", "the vote reads back different", FPC_MV, check, EIO);
	}
	if (!error) {
		ran = true;
		pulse(arg);
	}

	/* Do not erase a voltage vote until disable is confirmed. Never
	 * retry on a slot with an outstanding or ambiguous transaction. */
	if (touched_enable && rh_fpc_set(&trace, &trace.back, "undo-enable", FPC_ENABLE, 0)) *restored = false;
	if (touched_voltage && *restored && rh_fpc_set(&trace, &trace.back, "undo-voltage", FPC_VOLTAGE, before)) *restored = false;
	*restored = rh_fpc_give_back(&trace, *restored);
	if (!*restored && !error) error = EIO;
out:
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	rh_fpc_say_steps(&trace);
	rh_fpc_say_end("pulse", &trace.first);
	rh_fpc_say_end("undo", &trace.back);
	printf("fpc: pulse: %s; votes changed: voltage=%d enable=%d\n", ran ? "the reset was worked" : "the reset was left low",
	    touched_voltage, touched_enable);
	if (!*restored) printf("fpc: L13A or TCS1 restore unconfirmed, TCS1 quarantined\n");
	return error;
}
