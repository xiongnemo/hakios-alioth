/*
 * (2026-12-12, the system sleep's stage S0; work/research/system-sleep-1212.md section 3) Boot-arg sleep_census=1: a
 * census, read only, of what decides whether this SoC (SM8250) ever reaches its own sleep states -- the crystal
 * oscillator off ("XO shutdown", AOSS "aosd") and the main logic rail collapsed ("CX collapse", "cxsd") -- and of what
 * holds it back. Off by default; nothing at all is read without it, and the sysctls below only say so.
 *
 * What is looked at, every address the phone's own device tree's (work/out/dt-pixelos-1211.dts) or mainline Linux's
 * sm8250.dtsi, and each a register or memory whose reading changes nothing:
 *   - the SoC's sleep records in the always-on processor's message RAM: qcom,rpmh-stats at 0xc3f0000 (0x400), three
 *     records of {type, count, last entered, last exited, accumulated} from 0x48 on (Linux drivers/soc/qcom/qcom_stats.c,
 *     rpmh_data), types "aosd", "cxsd", "ddr"; and the two offset words the vendor kernel's qcom,rpm-stats and
 *     qcom,ddr-stats go by (0xc3f0004, 0xc3f001c, from 0xc300000);
 *   - each subsystem's own record in the shared memory, items 605-631 (qcom_stats.c's table: modem 605, adsp 606, cdsp
 *     607, slpi 608, gpu 609, display 610, the islands 613, apss 631), found as qcom_smem_get() finds them: in the
 *     partition shared with that subsystem, else the global one -- headers and items only read (as bsd/dev/hakios.adsp.c
 *     reads its own);
 *   - the APSS master stats, qcom,rpmh-master-stats-v1 at 0xb221200 (0x60, inside the PDC at 0xb220000): the vendor
 *     kernel's rpmh_master_stat.c reads four timestamp units of {valid, low, high} 0x14 apart there, written by the
 *     hardware when the application processors' subsystem powers down and up -- never, so far. ONLY with
 *     sleep_census_apss=1: on the phone (12-13) the first look's read here took a bus error (SError) and panicked;
 *   - the application processors' RPMh voter, DRV 2 of apps_rsc at 0x18220000 (tcs-offset 0xd00, 0x2a0 per command
 *     set, tcs-config ACTIVE 2, SLEEP 3, WAKE 3): its id, solver and config words and every command of its 8 sets
 *     (Linux rpmh-rsc.c's register layout, as bsd/dev/hakios.cpufreq.c ddr_slots() and umi_rpmh.c read them), the
 *     resources named from the command database; the CONTROL set is not read (where it is on this RSC is not known);
 *   - the display's RSC, disp_rsc at 0xaf20000 (DRV 0, tcs-offset 0x1c00, SLEEP 1, WAKE 1) the same way, but only while
 *     its bus clock runs: GCC's display AHB clock (0xb00c), the display's power switch (dispcc 0x3000) and the RSC's
 *     own AHB clock (dispcc 0x400c, drivers/clk/qcom/dispcc-sm8250.c) -- a read of a block without its clock hangs the
 *     bus (bsd/dev/hakios.display.c regs_alive());
 *   - GCC (drivers/clk/qcom/gcc-sm8250.c): the power switches (GDSCR, bit 31 on) of PCIe 0 (0x6b004, the Wi-Fi), PCIe 2
 *     (0x6004, the modem), the UFS PHY (0x77004) and the primary USB (0xf004); the application processors' clock votes
 *     (0x52000, 0x52008, 0x52010) and PLL votes (0x52018: GPLL0 bit 0, GPLL4 bit 4, GPLL9 bit 9); the mode words of
 *     GPLL0 (0x0), GPLL4 (0x76000), GPLL9 (0x1c000) (bit 31 locked, bit 0 output on) -- a PLL that runs keeps XO on;
 *   - the UFS host controller at 0x1d84000: CAP, VER and AHIT (0x18, the auto-hibernate idle timer; 0: never), as
 *     xnu/files/bsd/dev/hakios.ufshc.c reads them (never 0x38-0x48, which clear when read).
 * Not read: the fuel gauge's coulomb counter -- fg-gen4 keeps CC_SOC in its SRAM, reached only through the gauge's
 * memory interface, which takes writes (an access request); the battery's 5-s readings stay hakios.battery.c's.
 *
 * When: once 30 s after the drivers' start, then every 60 s of awake time (the kernel's clock stops while the system
 * sleeps, syssleep=1: the first look after a sleep shows what it did), and a second after each change of the display's
 * power (hakios_screen_power(): the edges of a dark measurement), at most one such look every 5 s. A look is a few
 * compact lines, "sleep_census: ...", in the kernel's log and the loader's; the RPMh command sets only when the sleep
 * and wake ones have changed (and all of them at the first look). The whole of it, read when asked:
 *   sysctl kern.hakios.sleep_counters   one line of counters (name=count/ms, '*' while in that state now)
 *   sysctl kern.hakios.sleep_soc        the AOSS records, the SMEM records, the APSS master stats, the raw words
 *   sysctl kern.hakios.sleep_rpmh       DRV 2's and the display RSC's command sets, every command
 *   sysctl kern.hakios.sleep_clocks     the power switches, the clock and PLL votes, the PLLs, UFS auto-hibernate
 * The SoC's records count in ticks of its 19.2 MHz always-on timer; ms below are ticks / 19200.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.board.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <vm/memory_types.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern uint64_t umi_camera_iomap_free(void);           /* osfmk/arm/io_map.c (xnu-device.patch): room left for ml_io_map() */
extern void loader_log_line(const char *line);
extern uint32_t psci_sleep_count;                       /* osfmk/arm64/psci_smp.c: the system's sleeps (syssleep=1) */
extern uint64_t psci_sleep_last_ticks;
extern void (*hakios_screen_power_hook)(bool on);       /* bsd/dev/hakios.cpufreq.c */

void hakios_sleep_census_init(void);

/* ---- where -------------------------------------------------------------------------------------------------------- */

#define AOSS_PHYS               0x0c3f0000ULL   /* qcom,rpmh-stats (sm8250.dtsi sram@c3f0000), the AOP's message RAM */
#define AOSS_SIZE               0x400u
#define AOSS_RECORDS_AT         0x48u           /* qcom_stats.c rpmh_data: stats_offset 0x48, num_records 3 */
#define AOSS_RECORDS            3u
#define AOSS_RECORD_SIZE        32u             /* struct sleep_stats: u32 type, u32 count, u64 entered, exited, accumulated */
#define AOSS_RPM_OFFSET         0x04u           /* the vendor DT's qcom,rpm-stats offset_addr (0xc3f0004), from 0xc300000 */
#define AOSS_DDR_OFFSET         0x1cu           /* ... and qcom,ddr-stats' (0xc3f001c) */
#define AOP_RAM_PHYS            0x0c300000ULL
#define APSS_PHYS               0x0b221200ULL   /* qcom,rpmh-master-stats-v1, 0x60 (in the PDC, 0xb220000) */
#define APSS_SIZE               0x60u
#define APSS_UNITS              4u              /* rpmh_master_stat.c: power down start, power up end, power down end, power up start */
#define APSS_UNIT_DIST          0x14u           /* ... each {valid, data low, data high} */
#define RSC2_PHYS               0x18220000ULL   /* apps_rsc drv-2 */
#define RSC2_TCS                0xd00u
#define RSC2_DRV                2u
#define RSC2_SETS               8u              /* tcs-config: ACTIVE 2 (0-1), SLEEP 3 (2-4), WAKE 3 (5-7) */
#define DRSC_PHYS               0x0af20000ULL   /* disp_rsc drv-0 */
#define DRSC_TCS                0x1c00u
#define DRSC_SETS               2u              /* tcs-config: ACTIVE 0, SLEEP 1 (0), WAKE 1 (1) */
#define TCS_STRIDE              0x2a0u
#define TCS_ENABLE              0x1cu
#define TCS_MSGID(c)            (0x30u + 20u * (c))
#define TCS_ADDR(c)             (0x34u + 20u * (c))
#define TCS_DATA(c)             (0x38u + 20u * (c))
#define TCS_CMDS                16u
#define GCC_PHYS                0x00100000ULL
#define GCC_DISP_AHB_CBCR       0x0b00cu
#define DISPCC_PHYS             0x0af00000ULL
#define DISPCC_MDSS_GDSCR       0x3000u
#define DISPCC_RSCC_AHB_CBCR    0x400cu
#define UFSHC_PHYS              0x01d84000ULL
#define SMEM_PHYS               0x80900000ULL   /* as bsd/dev/hakios.adsp.c */
#define SMEM_SIZE               0x200000u
#define CMD_DB_PHYS             0x80860000ULL   /* as bsd/dev/umi_rpmh.c */
#define CMD_DB_SIZE             0x20000u

#define CBCR_ENABLE             (1u << 0)
#define CBCR_OFF                (1u << 31)
#define GDSC_ON                 (1u << 31)
#define TICKS_PER_MS            19200ULL

static const struct {
	const char *name;
	uint32_t offset;
} gcc_regs[] = {
	{ "gdsc_pcie0", 0x6b004 }, { "gdsc_pcie2", 0x6004 }, { "gdsc_ufs_phy", 0x77004 }, { "gdsc_usb30_prim", 0xf004 },
	{ "branch_vote_52000", 0x52000 }, { "branch_vote_52008", 0x52008 }, { "branch_vote_52010", 0x52010 },
	{ "gpll_vote_52018", 0x52018 }, { "gpll0_mode", 0x0 }, { "gpll4_mode", 0x76000 }, { "gpll9_mode", 0x1c000 },
};
#define GCC_REGS                (sizeof(gcc_regs) / sizeof(gcc_regs[0]))

static const struct {
	const char *name;
	uint32_t item;
	int host;                       /* the partition shared with this host; -1: the global one (QCOM_SMEM_HOST_ANY) */
} subsystems[] = {
	{ "modem", 605, 1 }, { "adsp", 606, 2 }, { "cdsp", 607, 5 }, { "slpi", 608, 3 }, { "gpu", 609, 0 },
	{ "display", 610, 0 }, { "adsp_island", 613, 2 }, { "slpi_island", 613, 3 }, { "apss", 631, -1 },
};
#define SUBSYSTEMS              (sizeof(subsystems) / sizeof(subsystems[0]))

/* ---- what one look saw ------------------------------------------------------------------------------------------- */

struct record {
	bool there;
	uint32_t type, count;
	uint64_t entered, exited, accumulated;
};

struct tcs {
	uint32_t enable;
	uint32_t msgid[TCS_CMDS], addr[TCS_CMDS], data[TCS_CMDS];
};

struct look {
	uint64_t at_ns;
	struct record soc[AOSS_RECORDS];
	uint32_t aoss_raw[AOSS_SIZE / 4];
	uint32_t rpm_offset, ddr_offset;
	struct record sub[SUBSYSTEMS];
	uint32_t sub_size[SUBSYSTEMS];
	uint32_t apss[APSS_SIZE / 4];
	uint32_t rsc2_id, rsc2_solver, rsc2_config;
	unsigned rsc2_sets;
	struct tcs rsc2[RSC2_SETS];
	bool drsc_read;
	uint32_t drsc_gate[3];          /* GCC display AHB CBCR, the MDSS GDSCR, the RSC's AHB CBCR */
	uint32_t drsc_id, drsc_solver, drsc_config;
	unsigned drsc_sets;
	struct tcs drsc[DRSC_SETS];
	uint32_t gcc[GCC_REGS];
	uint32_t ufs_cap, ufs_ver, ufs_ahit;
	uint32_t sleeps;
	uint64_t last_sleep_ticks;
};

static LCK_GRP_DECLARE(census_grp, "hakios-sleep-census");
static LCK_MTX_DECLARE(census_mtx, &census_grp);
static bool census_on;                  /* sleep_census=1, on this board, and everything mapped */
/* (12-13) sleep_census_apss=1: read the APSS master stats too. Off by default: the first run on the phone (12-13 01:59)
 * took an SError (ESR 0xbe000411, "implementation specific error") in look_read's APSS loop at its first look -- the
 * block in the PDC answered the load with a bus error -- and the phone panicked. */
static uint32_t census_apss;
static struct look now_look, logged_look;
static bool logged_any;
static uint32_t looks;
static thread_call_t tick_call, edge_call;
static uint64_t edge_last_abs;
static int edge_state = 1;              /* (the display is on at the start) */

enum why { WHY_BOOT, WHY_TICK, WHY_OFF, WHY_ON };
static const char *const why_text[] = { "boot", "every 60 s", "display off", "display on" };

/* ---- mapping and reading (only ever loads) ------------------------------------------------------------------------- */

#define PAGE_WINDOW             0x4000ULL
#define PAGES_MAX               24u

static struct {
	uint64_t pa;
	vm_offset_t va;
} mapped[PAGES_MAX];
static unsigned mapped_count;
static vm_offset_t smem, cmd_db;

/* the 16 KB window holding pa, mapped once (census_map(), before the first look) */
static vm_offset_t
reg_at(uint64_t pa, bool may_map)
{
	uint64_t page = pa & ~(PAGE_WINDOW - 1);
	vm_offset_t va;

	for (unsigned i = 0; i < mapped_count; i++) {
		if (mapped[i].pa == page) {
			return mapped[i].va + (vm_offset_t)(pa - page);
		}
	}
	if (!may_map || mapped_count == PAGES_MAX) {
		return 0;
	}
	va = ml_io_map((vm_offset_t)page, (vm_size_t)PAGE_WINDOW);
	if (va == 0) {
		return 0;
	}
	mapped[mapped_count].pa = page;
	mapped[mapped_count].va = va;
	mapped_count++;
	return va + (vm_offset_t)(pa - page);
}

static uint32_t
rd(uint64_t pa)
{
	vm_offset_t va = reg_at(pa, false);

	return va != 0 ? *(volatile uint32_t *)va : 0xffffffffu;
}

static bool
mem_peek(vm_offset_t base, uint32_t limit, uint64_t offset, void *to, uint32_t size)
{
	if (base == 0 || offset + size > limit) {
		return false;
	}
	for (uint32_t i = 0; i < size; i++) {
		((uint8_t *)to)[i] = *(const volatile uint8_t *)(base + (vm_offset_t)offset + i);
	}
	return true;
}

static bool
census_map(void)
{
	static const uint64_t windows[] = {
		AOSS_PHYS, APSS_PHYS, RSC2_PHYS, DRSC_PHYS, DISPCC_PHYS + DISPCC_MDSS_GDSCR, DISPCC_PHYS + DISPCC_RSCC_AHB_CBCR,
		GCC_PHYS + GCC_DISP_AHB_CBCR, UFSHC_PHYS,
	};
	uint64_t room = umi_camera_iomap_free();

	/* (ml_io_map() takes from a fixed window and panics when it is full: 15 windows of 16 KB, with room to spare) */
	if (room < (1ULL << 20)) {
		printf("sleep_census: only %llu KB left for device mappings: nothing read\n", (unsigned long long)(room >> 10));
		return false;
	}
	for (unsigned i = 0; i < sizeof(windows) / sizeof(windows[0]); i++) {
		if (reg_at(windows[i], true) == 0) {
			return false;
		}
	}
	for (unsigned i = 0; i < GCC_REGS; i++) {
		if (reg_at(GCC_PHYS + gcc_regs[i].offset, true) == 0) {
			return false;
		}
	}
	/* (memory: the shared memory and the command database, as hakios.adsp.c and hakios.cpufreq.c map them) */
	smem = ml_io_map_unmappable((vm_offset_t)SMEM_PHYS, SMEM_SIZE, VM_WIMG_WCOMB);
	cmd_db = ml_io_map_unmappable((vm_offset_t)CMD_DB_PHYS, CMD_DB_SIZE, VM_WIMG_WCOMB);
	return true;
}

/* ---- the command database: a resource's name for an RPMh address (cmd-db's ARC, VRM and BCM entries) --------------- */

#define NAMES_MAX               512u
#define CMD_DB_HEADER           144u            /* version, magic, 8 slaves of 16 bytes, checksum, reserved */
#define CMD_DB_ENTRY            24u             /* id[8], priority[2], address, length, offset */

static struct {
	uint32_t address;
	char id[9];
} res_names[NAMES_MAX];
static unsigned res_count;

static void
names_load(void)
{
	uint8_t head[CMD_DB_HEADER];

	if (!mem_peek(cmd_db, CMD_DB_SIZE, 0, head, sizeof(head)) || head[4] != 0xdb || head[5] != 0x30 || head[6] != 0x03 ||
	    head[7] != 0x0c) {
		printf("sleep_census: no command database at %#llx: RPMh addresses unnamed\n", (unsigned long long)CMD_DB_PHYS);
		return;
	}
	for (unsigned s = 0; s < 8; s++) {
		uint16_t id, header_offset, count;

		memcpy(&id, head + 8 + 16 * s, sizeof(id));
		memcpy(&header_offset, head + 8 + 16 * s + 2, sizeof(header_offset));
		memcpy(&count, head + 8 + 16 * s + 6, sizeof(count));
		if (id < 3 || id > 5 || count > NAMES_MAX) {    /* 3 ARC, 4 VRM, 5 BCM */
			continue;
		}
		for (unsigned i = 0; i < count && res_count < NAMES_MAX; i++) {
			uint8_t entry[CMD_DB_ENTRY];

			if (!mem_peek(cmd_db, CMD_DB_SIZE, (uint64_t)CMD_DB_HEADER + header_offset + (uint64_t)CMD_DB_ENTRY * i, entry,
			    sizeof(entry))) {
				break;
			}
			for (unsigned c = 0; c < 8; c++) {
				char ch = (char)entry[c];

				res_names[res_count].id[c] = (char)(ch == 0 || (ch > ' ' && ch < 0x7f) ? ch : '?');
			}
			res_names[res_count].id[8] = 0;
			memcpy(&res_names[res_count].address, entry + 16, sizeof(uint32_t));
			res_count++;
		}
	}
}

static void
res_name(uint32_t address, char *out, size_t size)
{
	static const char *const vrm_reg[4] = { "", ".en", ".mode", ".hr" };   /* a VRM's voltage, enable, mode, headroom */

	for (unsigned i = 0; i < res_count; i++) {
		if (res_names[i].address == address && res_names[i].id[0] != 0) {
			strlcpy(out, res_names[i].id, size);
			return;
		}
	}
	if (((address >> 16) & 0xf) == 4) {
		for (unsigned i = 0; i < res_count; i++) {
			if (res_names[i].address == (address & ~0xfu) && res_names[i].id[0] != 0) {
				snprintf(out, size, "%s%s", res_names[i].id, vrm_reg[(address >> 2) & 3]);
				return;
			}
		}
	}
	snprintf(out, size, "%#x", address);
}

/* ---- the shared memory: an item's place, as qcom_smem_get() finds it (read only: hakios.adsp.c's walk) ------------- */

#define SMEM_GLOBAL             0xfffeu
#define SMEM_CANARY             0xa5a5u

struct smem_toc {
	uint8_t magic[4];
	uint32_t version, count, reserved[5];
};
struct smem_toc_entry {
	uint32_t offset, size, flags;
	uint16_t host0, host1;
	uint32_t cacheline, reserved[7];
};
struct smem_part {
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

static bool
smem_peek(uint64_t offset, void *to, uint32_t size)
{
	return mem_peek(smem, SMEM_SIZE, offset, to, size);
}

static uint32_t
smem_partition(uint16_t one, uint16_t other, uint32_t *cacheline)
{
	struct smem_toc toc;
	struct smem_toc_entry entry;
	struct smem_part header;

	if (!smem_peek(SMEM_SIZE - 0x1000, &toc, sizeof(toc)) || memcmp(toc.magic, "$TOC", 4) != 0 || toc.version != 1 ||
	    toc.count > 64) {
		return 0;
	}
	for (uint32_t i = 0; i < toc.count; i++) {
		if (!smem_peek(SMEM_SIZE - 0x1000 + sizeof(toc) + i * sizeof(entry), &entry, sizeof(entry)) || entry.offset == 0 ||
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
		return entry.offset;
	}
	return 0;
}

/* where item is in the partition (its data, and its size); 0: not there */
static uint32_t
smem_lookup(uint32_t partition, uint32_t cacheline, uint32_t item, uint32_t *size)
{
	struct smem_part header;
	struct smem_entry entry;
	uint32_t at, step_back;

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.size ||
	    header.free_cached > header.size) {
		return 0;
	}
	for (at = sizeof(header); at + sizeof(entry) <= header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > header.size ||
		    entry.padding_data > entry.size ||
		    (uint64_t)at + sizeof(entry) + entry.padding_header + entry.size > header.size) {
			break;
		}
		if (entry.item == item) {
			*size = entry.size - entry.padding_data;
			return partition + at + (uint32_t)sizeof(entry) + entry.padding_header;
		}
		at += (uint32_t)sizeof(entry) + entry.padding_header + entry.size;
	}
	if (cacheline == 0 || (cacheline & (cacheline - 1))) {
		return 0;
	}
	step_back = ((uint32_t)sizeof(entry) + cacheline - 1) & ~(cacheline - 1);
	for (at = header.size - step_back; at > header.free_cached && at < header.size;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > at ||
		    entry.padding_data > entry.size) {
			break;
		}
		if (entry.item == item) {
			*size = entry.size - entry.padding_data;
			return partition + at - entry.size;
		}
		if (entry.size + step_back > at) {
			break;
		}
		at -= entry.size + step_back;
	}
	return 0;
}

static uint32_t
smem_find(uint32_t item, int host, uint32_t *size)
{
	uint32_t cacheline = 0, partition = 0;

	if (host > 0) {
		partition = smem_partition(0, (uint16_t)host, &cacheline);
	}
	if (partition == 0) {
		partition = smem_partition(SMEM_GLOBAL, SMEM_GLOBAL, &cacheline);
	}
	return smem_lookup(partition, cacheline, item, size);
}

/* ---- one look ------------------------------------------------------------------------------------------------------ */

static void
record_from(struct record *r, const uint32_t w[8])
{
	r->there = true;
	r->type = w[0];
	r->count = w[1];
	r->entered = (uint64_t)w[3] << 32 | w[2];
	r->exited = (uint64_t)w[5] << 32 | w[4];
	r->accumulated = (uint64_t)w[7] << 32 | w[6];
}

static void
tcs_read(uint64_t base, struct tcs *t)
{
	t->enable = rd(base + TCS_ENABLE);
	for (uint32_t c = 0; c < TCS_CMDS; c++) {
		t->msgid[c] = rd(base + TCS_MSGID(c));
		t->addr[c] = rd(base + TCS_ADDR(c));
		t->data[c] = rd(base + TCS_DATA(c));
	}
}

static unsigned
rsc_sets(uint32_t id, uint32_t config, uint32_t drv, unsigned most)
{
	uint32_t major = (id >> 16) & 0xff, count = (config >> (6 * drv)) & 0x3f;

	/* (the layout read here is the one before version 3, as umi_rpmh.c; anything else is not read) */
	if (id == 0xffffffffu || config == 0xffffffffu || (major != 1 && major != 2)) {
		return 0;
	}
	return count < most ? count : most;
}

/* (12-13) at the first look only: which group is read next, in the kernel's log -- a bus error (SError) panics without
 * saying where, and the panic's pc is only near the load that caused it */
static void
stage(const char *what)
{
	char line[96];

	if (looks <= 1) {
		snprintf(line, sizeof(line), "sleep_census: first look: %s\n", what);
		loader_log_line(line);  /* (as say(), below: a kernel printf alone does not reach the loader's log) */
		printf("%s", line);
	}
}

static void
look_read(struct look *l)
{
	uint64_t ns;

	memset(l, 0, sizeof(*l));
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	l->at_ns = ns;
	l->sleeps = psci_sleep_count;
	l->last_sleep_ticks = psci_sleep_last_ticks;

	stage("the AOSS message RAM's sleep records");
	for (uint32_t i = 0; i < AOSS_SIZE / 4; i++) {
		l->aoss_raw[i] = rd(AOSS_PHYS + 4 * i);
	}
	l->rpm_offset = l->aoss_raw[AOSS_RPM_OFFSET / 4];
	l->ddr_offset = l->aoss_raw[AOSS_DDR_OFFSET / 4];
	for (uint32_t r = 0; r < AOSS_RECORDS; r++) {
		record_from(&l->soc[r], &l->aoss_raw[(AOSS_RECORDS_AT + AOSS_RECORD_SIZE * r) / 4]);
	}

	stage("the SMEM sleep records");
	for (unsigned s = 0; s < SUBSYSTEMS; s++) {
		uint32_t size = 0, at = smem_find(subsystems[s].item, subsystems[s].host, &size), w[8];

		if (at != 0 && size >= sizeof(w) && smem_peek(at, w, sizeof(w))) {
			record_from(&l->sub[s], w);
			l->sub_size[s] = size;
		}
	}

	if (census_apss == 1) {
		stage("the APSS master stats (sleep_census_apss=1)");
		for (uint32_t i = 0; i < APSS_SIZE / 4; i++) {
			l->apss[i] = rd(APSS_PHYS + 4 * i);
		}
	}

	stage("apps_rsc DRV 2");
	l->rsc2_id = rd(RSC2_PHYS);
	l->rsc2_solver = rd(RSC2_PHYS + 0x04);
	l->rsc2_config = rd(RSC2_PHYS + 0x0c);
	l->rsc2_sets = rsc_sets(l->rsc2_id, l->rsc2_config, RSC2_DRV, RSC2_SETS);
	for (unsigned t = 0; t < l->rsc2_sets; t++) {
		tcs_read(RSC2_PHYS + RSC2_TCS + (uint64_t)TCS_STRIDE * t, &l->rsc2[t]);
	}

	/* the display's RSC: only with GCC's clock for the display block, its power switch and the RSC's clock all on */
	stage("the display RSC's clocks, then the RSC if they run");
	l->drsc_gate[0] = rd(GCC_PHYS + GCC_DISP_AHB_CBCR);
	if (l->drsc_gate[0] != 0xffffffffu && (l->drsc_gate[0] & CBCR_ENABLE) && !(l->drsc_gate[0] & CBCR_OFF)) {
		l->drsc_gate[1] = rd(DISPCC_PHYS + DISPCC_MDSS_GDSCR);
		l->drsc_gate[2] = rd(DISPCC_PHYS + DISPCC_RSCC_AHB_CBCR);
		l->drsc_read = l->drsc_gate[1] != 0xffffffffu && (l->drsc_gate[1] & GDSC_ON) && l->drsc_gate[2] != 0xffffffffu &&
		    (l->drsc_gate[2] & CBCR_ENABLE) && !(l->drsc_gate[2] & CBCR_OFF);
	}
	if (l->drsc_read) {
		l->drsc_id = rd(DRSC_PHYS);
		l->drsc_solver = rd(DRSC_PHYS + 0x04);
		l->drsc_config = rd(DRSC_PHYS + 0x0c);
		l->drsc_sets = rsc_sets(l->drsc_id, l->drsc_config, 0, DRSC_SETS);
		for (unsigned t = 0; t < l->drsc_sets; t++) {
			tcs_read(DRSC_PHYS + DRSC_TCS + (uint64_t)TCS_STRIDE * t, &l->drsc[t]);
		}
	}

	stage("GCC's power switches, votes and PLLs");
	for (unsigned i = 0; i < GCC_REGS; i++) {
		l->gcc[i] = rd(GCC_PHYS + gcc_regs[i].offset);
	}
	stage("the UFS host's CAP, VER, AHIT");
	l->ufs_cap = rd(UFSHC_PHYS + 0x00);
	l->ufs_ver = rd(UFSHC_PHYS + 0x08);
	l->ufs_ahit = rd(UFSHC_PHYS + 0x18);
}

/* ---- text -------------------------------------------------------------------------------------------------------- */

struct text {
	char *buf;
	size_t size, len;
};

static void tadd(struct text *t, const char *format, ...) __printflike(2, 3);

static void
tadd(struct text *t, const char *format, ...)
{
	va_list list;
	int n;

	if (t->len + 1 >= t->size) {
		return;
	}
	va_start(list, format);
	n = vsnprintf(t->buf + t->len, t->size - t->len, format, list);
	va_end(list);
	if (n > 0) {
		t->len = MIN(t->size - 1, t->len + (size_t)n);
	}
}

/* a line to the kernel's log and the loader's (which keeps it with Wi-Fi off) */
static void
say(const char *line)
{
	loader_log_line(line);
	printf("%s", line);
}

static void
type_text(uint32_t type, char out[5])
{
	for (unsigned i = 0; i < 4; i++) {
		char c = (char)(type >> (8 * i));

		out[i] = (char)(c > ' ' && c < 0x7f ? c : '.');
	}
	out[4] = 0;
}

static bool
in_state(const struct record *r)
{
	return r->entered > r->exited;
}

/* "name=count/ms" for every record ('*': in that state now, '-': no such record) */
static void
counters_text(struct text *t, const struct look *l)
{
	char type[5];

	for (unsigned r = 0; r < AOSS_RECORDS; r++) {
		type_text(l->soc[r].type, type);
		tadd(t, "%s%s=%u/%llums%s", r ? " " : "", type, l->soc[r].count,
		    (unsigned long long)(l->soc[r].accumulated / TICKS_PER_MS), in_state(&l->soc[r]) ? "*" : "");
	}
	for (unsigned s = 0; s < SUBSYSTEMS; s++) {
		if (!l->sub[s].there) {
			tadd(t, " %s=-", subsystems[s].name);
		} else {
			tadd(t, " %s=%u/%llums%s", subsystems[s].name, l->sub[s].count,
			    (unsigned long long)(l->sub[s].accumulated / TICKS_PER_MS), in_state(&l->sub[s]) ? "*" : "");
		}
	}
	tadd(t, " syssleep=%u", l->sleeps);
}

static const char *
rsc2_kind(unsigned t)
{
	return t < 2 ? "active" : t < 5 ? "sleep" : "wake";
}

static const char *
drsc_kind(unsigned t)
{
	return t == 0 ? "sleep" : "wake";
}

static bool
tcs_empty(const struct tcs *t)
{
	for (unsigned c = 0; c < TCS_CMDS; c++) {
		if (t->addr[c] != 0 || t->data[c] != 0) {
			return false;
		}
	}
	return t->enable == 0;
}

static bool
tcs_same(const struct tcs *a, const struct tcs *b)
{
	return memcmp(a, b, sizeof(*a)) == 0;
}

/* a command set into log lines: "name=data" six to a line, '-' before a command whose enable bit is clear */
static void
tcs_log(const char *rsc, unsigned t, const char *kind, const struct tcs *s)
{
	char line[320], name[24];
	struct text x = { line, sizeof(line), 0 };
	unsigned on_line = 0;

	tadd(&x, "sleep_census: %s set %u (%s) enable %#x:", rsc, t, kind, s->enable);
	for (unsigned c = 0; c < TCS_CMDS; c++) {
		if (s->addr[c] == 0 && s->data[c] == 0) {
			continue;
		}
		if (on_line == 6) {
			tadd(&x, "\n");
			say(line);
			x.len = 0;
			tadd(&x, "sleep_census: %s set %u (%s) ...", rsc, t, kind);
			on_line = 0;
		}
		res_name(s->addr[c], name, sizeof(name));
		tadd(&x, " %s%s=%#x", (s->enable >> c) & 1 ? "" : "-", name, s->data[c]);
		on_line++;
	}
	tadd(&x, "\n");
	say(line);
}

static void
look_log(const struct look *l, enum why why)
{
	char line[400], type[5];
	struct text x = { line, sizeof(line), 0 };
	bool first = !logged_any, changed = false, empty_any = false;
	uint32_t ahit = l->ufs_ahit;

	tadd(&x, "sleep_census: look %u (%s, %llu s awake): ", looks, why_text[why], (unsigned long long)(l->at_ns / NSEC_PER_SEC));
	counters_text(&x, l);
	if (l->sleeps != 0) {
		tadd(&x, " (the last %llu ms)", (unsigned long long)(l->last_sleep_ticks / (TICKS_PER_MS)));
	}
	tadd(&x, "\n");
	say(line);

	if (census_apss == 1) {
		x.len = 0;
		tadd(&x, "sleep_census: apss master (pdc 0xb221200): ");
		for (unsigned u = 0; u < APSS_UNITS; u++) {
			const uint32_t *w = &l->apss[u * APSS_UNIT_DIST / 4];

			tadd(&x, "%s%s valid %#x at %#llx", u ? ", " : "", u == 0 ? "down start" : u == 1 ? "up end" : u == 2 ?
			    "down end" : "up start", w[0], (unsigned long long)((uint64_t)w[2] << 32 | w[1]));
		}
		tadd(&x, "\n");
		say(line);
	}

	/* AHIT: [9:0] the timer, [12:10] its scale (0: 1 us ... 5: 100 ms); 0: no auto-hibernate */
	x.len = 0;
	tadd(&x, "sleep_census: gcc gdsc pcie0 %#x pcie2 %#x ufs_phy %#x usb30 %#x; votes %#x %#x %#x gpll %#x; "
	    "gpll0 %#x gpll4 %#x gpll9 %#x; ufs ahit %#x (timer %u, scale %u; auto-hibernate %s)\n", l->gcc[0], l->gcc[1],
	    l->gcc[2], l->gcc[3], l->gcc[4], l->gcc[5], l->gcc[6], l->gcc[7], l->gcc[8], l->gcc[9], l->gcc[10], ahit, ahit & 0x3ff,
	    (ahit >> 10) & 7, (l->ufs_cap >> 23) & 1 ? "supported" : "NOT supported");
	say(line);

	for (unsigned t = 2; t < l->rsc2_sets; t++) {
		changed |= first || !tcs_same(&l->rsc2[t], &logged_look.rsc2[t]);
	}
	changed |= first || l->drsc_read != logged_look.drsc_read || l->drsc_sets != logged_look.drsc_sets;
	for (unsigned t = 0; t < l->drsc_sets; t++) {
		changed |= !tcs_same(&l->drsc[t], &logged_look.drsc[t]);
	}
	x.len = 0;
	tadd(&x, "sleep_census: rsc2 id %#x solver %#x config %#x (%u sets read); disp rsc ", l->rsc2_id, l->rsc2_solver,
	    l->rsc2_config, l->rsc2_sets);
	if (l->drsc_read) {
		tadd(&x, "id %#x solver %#x config %#x (%u sets read)", l->drsc_id, l->drsc_solver, l->drsc_config, l->drsc_sets);
	} else {
		tadd(&x, "not read (clocks %#x %#x %#x: off)", l->drsc_gate[0], l->drsc_gate[1], l->drsc_gate[2]);
	}
	tadd(&x, "; sleep/wake sets %s\n", first ? "below" : changed ? "CHANGED, below" : "as at the last look");
	say(line);
	if (changed) {
		x.len = 0;
		tadd(&x, "sleep_census: empty sets:");
		for (unsigned t = first ? 0 : 2; t < l->rsc2_sets; t++) {
			if (tcs_empty(&l->rsc2[t])) {
				tadd(&x, " rsc2 %u (%s)", t, rsc2_kind(t));
				empty_any = true;
			} else {
				tcs_log("rsc2", t, rsc2_kind(t), &l->rsc2[t]);
			}
		}
		for (unsigned t = 0; t < l->drsc_sets; t++) {
			if (tcs_empty(&l->drsc[t])) {
				tadd(&x, " disp %u (%s)", t, drsc_kind(t));
				empty_any = true;
			} else {
				tcs_log("disp", t, drsc_kind(t), &l->drsc[t]);
			}
		}
		if (empty_any) {
			tadd(&x, "\n");
			say(line);
		}
	}
	if (first) {
		x.len = 0;
		type_text(l->soc[0].type, type);
		tadd(&x, "sleep_census: the vendor DT's offsets: rpm-stats [0xc3f0004] %#x (0xc300000 + it: %#llx), ddr-stats "
		    "[0xc3f001c] %#x; the records read at %#llx (first type '%s')\n", l->rpm_offset,
		    (unsigned long long)(AOP_RAM_PHYS + (l->rpm_offset & 0xfffff)), l->ddr_offset,
		    (unsigned long long)(AOSS_PHYS + AOSS_RECORDS_AT), type);
		say(line);
	}
	logged_look = *l;
	logged_any = true;
}

/* ---- when ---------------------------------------------------------------------------------------------------------- */

static void
census_work(thread_call_param_t p0, thread_call_param_t p1)
{
	bool tick = p0 != NULL;
	enum why why = (enum why)(uintptr_t)p1;
	uint64_t next;

	lck_mtx_lock(&census_mtx);
	looks++;
	look_read(&now_look);
	look_log(&now_look, why);
	lck_mtx_unlock(&census_mtx);
	if (tick) {
		nanoseconds_to_absolutetime(60 * NSEC_PER_SEC, &next);
		thread_call_enter1_delayed(tick_call, (thread_call_param_t)(uintptr_t)WHY_TICK, mach_absolute_time() + next);
	} else {
		edge_last_abs = mach_absolute_time();
	}
}

/* the display's power changed (hakios_screen_power(): a thread, never with interrupts off): a look a second later */
static void
census_edge(bool on)
{
	uint64_t now = mach_absolute_time(), second, gap, at;

	if (__atomic_exchange_n(&edge_state, on ? 1 : 0, __ATOMIC_RELAXED) == (on ? 1 : 0)) {
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
	nanoseconds_to_absolutetime(5 * NSEC_PER_SEC, &gap);
	at = MAX(now + second, edge_last_abs + gap);
	thread_call_enter1_delayed(edge_call, (thread_call_param_t)(uintptr_t)(on ? WHY_ON : WHY_OFF), at);
}

void
hakios_sleep_census_init(void)
{
	uint32_t on = 0;
	uint64_t later;

	if (!PE_parse_boot_argn("sleep_census", &on, sizeof(on)) || on != 1) {
		return;
	}
	if (!hakios_board_is_alioth()) {
		printf("sleep_census=1: the addresses are the Redmi K40's (SM8250) and this is not one: nothing read\n");
		return;
	}
	(void)PE_parse_boot_argn("sleep_census_apss", &census_apss, sizeof(census_apss));
	lck_mtx_lock(&census_mtx);
	if (!census_map()) {
		lck_mtx_unlock(&census_mtx);
		printf("sleep_census=1: the registers could not all be mapped: nothing read\n");
		return;
	}
	names_load();
	lck_mtx_unlock(&census_mtx);
	tick_call = thread_call_allocate_with_options(census_work, (thread_call_param_t)(uintptr_t)1, THREAD_CALL_PRIORITY_LOW,
	    0);
	edge_call = thread_call_allocate_with_options(census_work, NULL, THREAD_CALL_PRIORITY_LOW, 0);
	if (tick_call == NULL || edge_call == NULL) {
		printf("sleep_census=1: no thread call: nothing read\n");
		return;
	}
	census_on = true;
	hakios_screen_power_hook = census_edge;
	nanoseconds_to_absolutetime(30 * NSEC_PER_SEC, &later);
	thread_call_enter1_delayed(tick_call, (thread_call_param_t)(uintptr_t)WHY_BOOT, mach_absolute_time() + later);
	printf("sleep_census=1: read only: the SoC's sleep records, RPMh's command sets, the power switches and PLLs, in 30 s, "
	    "then every 60 s and at each change of the display's power (%u resource names from the command database)\n",
	    res_count);
}

/* ---- the sysctls (a fresh look each time; with sleep_census off they only say so) ------------------------------------ */

SYSCTL_DECL(_kern_hakios);

#define SYSCTL_TEXT             (32 * 1024)

static void
soc_text(struct text *t, const struct look *l)
{
	char type[5];

	tadd(t, "AOSS sleep records at %#llx (qcom_stats rpmh_data; ticks of 19.2 MHz):\n",
	    (unsigned long long)(AOSS_PHYS + AOSS_RECORDS_AT));
	for (unsigned r = 0; r < AOSS_RECORDS; r++) {
		const struct record *x = &l->soc[r];

		type_text(x->type, type);
		tadd(t, "  %s: count %u, last entered %#llx, last exited %#llx, accumulated %llu (%llu ms)%s\n", type, x->count,
		    (unsigned long long)x->entered, (unsigned long long)x->exited, (unsigned long long)x->accumulated,
		    (unsigned long long)(x->accumulated / TICKS_PER_MS), in_state(x) ? ", in it now" : "");
	}
	tadd(t, "the vendor DT's offsets: rpm-stats [0xc3f0004] = %#x (0xc300000 + it = %#llx), ddr-stats [0xc3f001c] = %#x\n",
	    l->rpm_offset, (unsigned long long)(AOP_RAM_PHYS + (l->rpm_offset & 0xfffff)), l->ddr_offset);
	tadd(t, "SMEM sleep records (items 605-631):\n");
	for (unsigned s = 0; s < SUBSYSTEMS; s++) {
		const struct record *x = &l->sub[s];

		if (!x->there) {
			tadd(t, "  %s (item %u, host %d): not there\n", subsystems[s].name, subsystems[s].item, subsystems[s].host);
			continue;
		}
		type_text(x->type, type);
		tadd(t, "  %s (item %u, host %d, %u bytes, type '%s'): count %u, last entered %#llx, last exited %#llx, "
		    "accumulated %llu (%llu ms)%s\n", subsystems[s].name, subsystems[s].item, subsystems[s].host, l->sub_size[s],
		    type, x->count, (unsigned long long)x->entered, (unsigned long long)x->exited,
		    (unsigned long long)x->accumulated, (unsigned long long)(x->accumulated / TICKS_PER_MS),
		    in_state(x) ? ", in it now" : "");
	}
	if (census_apss != 1) {
		tadd(t, "APSS master stats at %#llx: not read (sleep_census_apss=1 reads them; their read took a bus error, 12-13)\n",
		    (unsigned long long)APSS_PHYS);
	} else {
		tadd(t, "APSS master stats at %#llx (rpmh_master_stat.c: {valid, low, high} 0x14 apart):\n",
		    (unsigned long long)APSS_PHYS);
		for (unsigned u = 0; u < APSS_UNITS; u++) {
			const uint32_t *w = &l->apss[u * APSS_UNIT_DIST / 4];

			tadd(t, "  %s: valid %#x, value %#llx\n", u == 0 ? "power down start" : u == 1 ? "power up end" : u == 2 ?
			    "power down end" : "power up start", w[0], (unsigned long long)((uint64_t)w[2] << 32 | w[1]));
		}
	}
	tadd(t, "syssleep: %u sleeps, the last %llu counter ticks\n", l->sleeps, (unsigned long long)l->last_sleep_ticks);
	tadd(t, "raw %#llx..+%#x:\n", (unsigned long long)AOSS_PHYS, AOSS_SIZE);
	for (unsigned i = 0; i < AOSS_SIZE / 4; i += 8) {
		tadd(t, "  +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n", 4 * i, l->aoss_raw[i], l->aoss_raw[i + 1],
		    l->aoss_raw[i + 2], l->aoss_raw[i + 3], l->aoss_raw[i + 4], l->aoss_raw[i + 5], l->aoss_raw[i + 6],
		    l->aoss_raw[i + 7]);
	}
	if (census_apss != 1) {
		return;
	}
	tadd(t, "raw %#llx..+%#x:\n", (unsigned long long)APSS_PHYS, APSS_SIZE);
	for (unsigned i = 0; i < APSS_SIZE / 4; i += 8) {
		tadd(t, "  +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n", 4 * i, l->apss[i], l->apss[i + 1], l->apss[i + 2],
		    l->apss[i + 3], l->apss[i + 4], l->apss[i + 5], l->apss[i + 6], l->apss[i + 7]);
	}
}

static void
tcs_text(struct text *t, const char *rsc, unsigned n, const char *kind, const struct tcs *s)
{
	char name[24];

	tadd(t, "  %s set %u (%s): enable %#x%s\n", rsc, n, kind, s->enable, tcs_empty(s) ? ", empty" : "");
	for (unsigned c = 0; c < TCS_CMDS; c++) {
		if (s->addr[c] == 0 && s->data[c] == 0) {
			continue;
		}
		res_name(s->addr[c], name, sizeof(name));
		tadd(t, "    %2u%s: message %#x, address %#x (%s), data %#x\n", c, (s->enable >> c) & 1 ? " (on)" : "", s->msgid[c],
		    s->addr[c], name, s->data[c]);
	}
}

static void
rpmh_text(struct text *t, const struct look *l)
{
	tadd(t, "apps RSC DRV 2 at %#llx: id %#x, solver %#x, config %#x; %u command sets read (0-1 active, 2-4 sleep, "
	    "5-7 wake; the control set not read)\n", (unsigned long long)RSC2_PHYS, l->rsc2_id, l->rsc2_solver, l->rsc2_config,
	    l->rsc2_sets);
	for (unsigned n = 0; n < l->rsc2_sets; n++) {
		tcs_text(t, "rsc2", n, rsc2_kind(n), &l->rsc2[n]);
	}
	if (!l->drsc_read) {
		tadd(t, "display RSC DRV 0 at %#llx: not read: its clocks are off (GCC disp AHB %#x, MDSS GDSC %#x, RSCC AHB %#x)\n",
		    (unsigned long long)DRSC_PHYS, l->drsc_gate[0], l->drsc_gate[1], l->drsc_gate[2]);
		return;
	}
	tadd(t, "display RSC DRV 0 at %#llx: id %#x, solver %#x, config %#x; %u command sets read (0 sleep, 1 wake)\n",
	    (unsigned long long)DRSC_PHYS, l->drsc_id, l->drsc_solver, l->drsc_config, l->drsc_sets);
	for (unsigned n = 0; n < l->drsc_sets; n++) {
		tcs_text(t, "disp", n, drsc_kind(n), &l->drsc[n]);
	}
}

static void
clocks_text(struct text *t, const struct look *l)
{
	tadd(t, "GCC at %#llx (gdsc: bit 31 on; gpllN_mode: bit 31 locked, bit 0 output on; gpll vote: bit 0 GPLL0, 4 GPLL4, "
	    "9 GPLL9):\n", (unsigned long long)GCC_PHYS);
	for (unsigned i = 0; i < GCC_REGS; i++) {
		tadd(t, "  %-18s +%#07x: %#010x\n", gcc_regs[i].name, gcc_regs[i].offset, l->gcc[i]);
	}
	tadd(t, "UFS host controller at %#llx: CAP %#x (auto-hibernate %s), VER %#x, AHIT %#x (timer %u, scale %u: %s)\n",
	    (unsigned long long)UFSHC_PHYS, l->ufs_cap, (l->ufs_cap >> 23) & 1 ? "supported" : "not supported", l->ufs_ver,
	    l->ufs_ahit, l->ufs_ahit & 0x3ff, (l->ufs_ahit >> 10) & 7, (l->ufs_ahit & 0x3ff) ? "on" : "off");
	tadd(t, "display RSC's clocks: GCC disp AHB CBCR %#x, dispcc MDSS GDSCR %#x, dispcc RSCC AHB CBCR %#x\n",
	    l->drsc_gate[0], l->drsc_gate[1], l->drsc_gate[2]);
}

enum which { SHOW_COUNTERS, SHOW_SOC, SHOW_RPMH, SHOW_CLOCKS };

static int
census_sysctl(struct sysctl_req *req, enum which which)
{
	char *buf = kalloc_data(SYSCTL_TEXT, Z_WAITOK | Z_ZERO);
	struct text t = { buf, SYSCTL_TEXT, 0 };
	int error;

	if (buf == NULL) {
		return ENOMEM;
	}
	if (!census_on) {
		tadd(&t, "boot-arg sleep_census=1 is not set (or it found nothing to read): nothing read\n");
	} else {
		static struct look l;           /* (under the lock: too big for a kernel stack) */

		lck_mtx_lock(&census_mtx);
		look_read(&l);
		switch (which) {
		case SHOW_COUNTERS:
			counters_text(&t, &l);
			break;
		case SHOW_SOC:
			soc_text(&t, &l);
			break;
		case SHOW_RPMH:
			rpmh_text(&t, &l);
			break;
		case SHOW_CLOCKS:
			clocks_text(&t, &l);
			break;
		}
		lck_mtx_unlock(&census_mtx);
	}
	error = SYSCTL_OUT(req, buf, t.len + 1);
	kfree_data(buf, SYSCTL_TEXT);
	return error;
}

static int
sleep_counters_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return census_sysctl(req, SHOW_COUNTERS);
}

static int
sleep_soc_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return census_sysctl(req, SHOW_SOC);
}

static int
sleep_rpmh_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return census_sysctl(req, SHOW_RPMH);
}

static int
sleep_clocks_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return census_sysctl(req, SHOW_CLOCKS);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, sleep_counters, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sleep_counters_sysctl, "A", "sleep_census=1: the SoC's and the subsystems' sleep counters, name=count/ms");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sleep_soc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sleep_soc_sysctl,
    "A", "sleep_census=1: the AOSS and SMEM sleep records (and the APSS master stats with sleep_census_apss=1), read now");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sleep_rpmh, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sleep_rpmh_sysctl,
    "A", "sleep_census=1: the apps RSC's and the display RSC's RPMh command sets, read now");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sleep_clocks, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sleep_clocks_sysctl, "A", "sleep_census=1: GCC power switches, clock and PLL votes, PLLs, UFS auto-hibernate, read now");
