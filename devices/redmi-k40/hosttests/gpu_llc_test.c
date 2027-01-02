/*
 * The system cache given to the GPU (bsd/dev/hakios.gpu_llc.h, boot-arg gpu_llc=N, 2027-01-02), against registers of its
 * own: four banks and the address that writes to all of them, a slice that goes on or off only when its command has
 * been written with and then without its start bit, and the GPU's bus interface's word. What must hold: the phone's state at
 * the start (every slice "no room", nothing set up) becomes the vendor's two slices, everything else untouched; all of it
 * is as it was after the end; and where anything is not as expected, nothing is left changed.
 *
 *   gpu_llc_test SCENARIO     (no argument: the list)
 */
#include "fakekernel.h"
#include <string.h>

#define GBIF_BASE       0x03d0f000u
#define BANK0           0x09200000u
#define ALL             0x09600000u
#define BANKSTRIDE      0x80000u
#define WORDS           (0x31000u / 4)

static uint32_t bank[4][WORDS], gbif_word[0x1000 / 4];
static unsigned writes, lost_bank = 4, slept;      /* lost_bank: a bank that does not hear writes to all */
static uint32_t lost_at = ~0u, stuck_slice;        /* stuck_slice: one that never goes on */
static bool stays_on;                              /* no slice goes off */

static uint32_t
rd(vm_offset_t address)
{
	if (address >= GBIF_BASE && address < GBIF_BASE + 0x1000) {
		return gbif_word[(address - GBIF_BASE) / 4];
	}
	uint32_t a = (uint32_t)(address >= ALL ? address - ALL : address - BANK0), n = address >= ALL ? 0 : a / BANKSTRIDE;

	CHECK(n < 4 && a % BANKSTRIDE / 4 < WORDS, "read of %#llx", (unsigned long long)address);
	return bank[n][a % BANKSTRIDE / 4];
}

static void
wr(vm_offset_t address, uint32_t value)
{
	writes++;
	if (address >= GBIF_BASE && address < GBIF_BASE + 0x1000) {
		gbif_word[(address - GBIF_BASE) / 4] = value;
		return;
	}
	CHECK(address >= ALL && (address - ALL) / 4 < WORDS, "a write to one bank alone: %#llx", (unsigned long long)address);
	uint32_t at = (uint32_t)(address - ALL);

	for (unsigned n = 0; n < 4; n++) {
		uint32_t old = bank[n][at / 4];

		if (n == lost_bank && at == lost_at) {
			continue;
		}
		bank[n][at / 4] = value;
		if (at < 0x20000 && at % 0x1000 == 0 && (old & 1) && !(value & 1)) {   /* the start bit taken away: done */
			if ((value & 2) && at / 0x1000 != stuck_slice) {
				bank[n][at / 4 + 1] = 1;
			} else if ((value & 4) && !stays_on) {
				bank[n][at / 4 + 1] = 2;
			}
		}
	}
}

static void sleep_us(uint32_t us) { (void)us; slept++; }
#define ml_io_map(phys, size) ((vm_offset_t)(phys))
#include "bsd/dev/hakios.gpu_llc.h"

static uint32_t before[4][WORDS];

/* the phone as the boot loader leaves it (read on the K40 by iOS 27's driver, run LLC0) */
static void
phone(void)
{
	for (unsigned n = 0; n < 4; n++) {
		bank[n][0x30000 / 4] = 0x02000000;
		bank[n][0x3000c / 4] = 4u << 28;
		bank[n][0x21f00 / 4] = 0xffffffff;
		bank[n][0x21f04 / 4] = 0xffffdfff;
		bank[n][0x21f20 / 4] = 0xffffffff;
		for (unsigned i = 0; i < 32; i++) {
			bank[n][(0x1000 * i + 4) / 4] = 2;
		}
	}
	gbif_word[2] = 0x42000000;
	memcpy(before, bank, sizeof(bank));
}

static bool
as_before(void)
{
	return memcmp(before, bank, sizeof(bank)) == 0 && gbif_word[2] == 0x42000000;
}

static void
untouched_with_0(void)
{
	phone();
	boot_args = "gpu_llc=0";
	CHECK(!llc_start(GBIF_BASE) && writes == 0, "%u writes", writes);
}

/* without the boot-arg, and with a size there is not: 1 MB */
static void
on_by_default(void)
{
	phone();
	CHECK(llc_start(GBIF_BASE) && llc.mb == 1 && bank[2][(0x21004 + 8 * 12) / 4] == 0x10000010, "%u MB", llc.mb);
	CHECK(llc_stop(GBIF_BASE, true) && as_before(), "not as before");
	boot_args = "gpu_llc=4";
	CHECK(llc_start(GBIF_BASE) && llc.mb == 1, "%u MB", llc.mb);
}

static void
on_as_the_vendor_has_it(void)
{
	phone();
	boot_args = "gpu_llc=1";
	CHECK(llc_start(GBIF_BASE) && llc.online, "not started");
	for (unsigned n = 0; n < 4; n++) {
		CHECK(bank[n][0x21f00 / 4] == 0xffffe7ff, "dis %#x", bank[n][0x21f00 / 4]);
		CHECK(bank[n][0x21f04 / 4] == 0xffffdfff, "pcb %#x", bank[n][0x21f04 / 4]);
		CHECK(bank[n][0x21f20 / 4] == 0xfffff7ff, "wrsc %#x", bank[n][0x21f20 / 4]);
		CHECK(bank[n][(0x21000 + 8 * 11) / 4] == 0x0fff0000 && bank[n][(0x21004 + 8 * 11) / 4] == 0x10000018, "slice 11");
		CHECK(bank[n][(0x21000 + 8 * 12) / 4] == 0x0fff0000 && bank[n][(0x21004 + 8 * 12) / 4] == 0x10000010, "slice 12");
		CHECK(bank[n][0xb004 / 4] == 1 && bank[n][0xc004 / 4] == 1 && bank[n][0xd004 / 4] == 2, "states");
	}
	CHECK(gbif_word[2] == (0x42000000 | 0x00c6318c), "route %#x", gbif_word[2]);
}

static void
its_size(void)
{
	phone();
	boot_args = "gpu_llc=3";
	CHECK(llc_start(GBIF_BASE), "not started");
	CHECK(bank[3][(0x21004 + 8 * 12) / 4] == 0x30000010 && bank[3][(0x21004 + 8 * 11) / 4] == 0x10000018, "%#x",
	    bank[3][(0x21004 + 8 * 12) / 4]);
	CHECK(llc_stop(GBIF_BASE, true) && as_before(), "not as before");
}

static void
all_back_at_the_end(void)
{
	phone();
	boot_args = "gpu_llc=1";
	CHECK(llc_start(GBIF_BASE), "not started");
	gbif_word[2] = 0;                               /* (the core started again: a reset took the word away) */
	llc_route_again(GBIF_BASE);
	CHECK(gbif_word[2] == (0x42000000 | 0x00c6318c), "route %#x", gbif_word[2]);
	CHECK(llc_stop(GBIF_BASE, true) && as_before() && !llc.online, "not as before");
	writes = 0;
	llc_route_again(GBIF_BASE);
	CHECK(writes == 0, "the route written after the end");
	CHECK(llc_start(GBIF_BASE), "not started a second time");
}

/* the GPU has not finished: its cache is not taken away from under it, and nobody starts it again */
static void
left_alone_when_the_gpu_is_stuck(void)
{
	phone();
	boot_args = "gpu_llc=1";
	CHECK(llc_start(GBIF_BASE), "not started");
	writes = 0;
	CHECK(!llc_stop(GBIF_BASE, false) && writes == 0, "%u writes", writes);
	CHECK(!llc_start(GBIF_BASE) && writes == 0, "started again");
}

static void
refused(const char *why)
{
	boot_args = "gpu_llc=1";
	memcpy(before, bank, sizeof(bank));
	CHECK(!llc_start(GBIF_BASE) && !llc.online, "%s: started", why);
	CHECK(writes == 0, "%s: %u writes", why, writes);
}

static void refused_another_cache(void) { phone(); bank[0][0x30000 / 4] = 0x03000000; refused("version"); }
static void refused_two_banks(void) { phone(); bank[0][0x3000c / 4] = 2u << 28; refused("banks"); }
static void refused_a_slice_in_use(void) { phone(); for (int n = 0; n < 4; n++) { bank[n][0xc004 / 4] = 1; } refused("in use"); }
static void refused_banks_that_differ(void) { phone(); bank[2][0x21f20 / 4] = 0; refused("differ"); }

static void
refused_a_bus_with_slices(void)
{
	phone();
	gbif_word[2] = 5;
	refused("route");
}

/* one bank does not hear the write that gives room: undone in the three that did */
static void
undone_when_a_bank_is_deaf(void)
{
	phone();
	boot_args = "gpu_llc=1";
	lost_bank = 2;
	lost_at = 0x21f00;
	CHECK(!llc_start(GBIF_BASE) && as_before() && !llc.poisoned, "not undone");
	lost_bank = 4;
	CHECK(llc_start(GBIF_BASE), "not started afterwards");
}

static void
undone_when_a_slice_does_not_go_on(void)
{
	phone();
	boot_args = "gpu_llc=1";
	stuck_slice = 12;
	CHECK(!llc_start(GBIF_BASE) && as_before(), "not undone");
	CHECK(logged("slice 12 does not go on") && slept >= 200, "said, %u looks", slept);
}

/* a slice that does not go off keeps its settings: what it holds may not be in the memory yet */
static void
kept_when_a_slice_does_not_go_off(void)
{
	phone();
	boot_args = "gpu_llc=1";
	CHECK(llc_start(GBIF_BASE), "not started");
	stays_on = true;
	CHECK(!llc_stop(GBIF_BASE, true) && llc.poisoned, "said to be off");
	CHECK(bank[0][(0x21004 + 8 * 12) / 4] == 0x10000010 && bank[0][0x21f00 / 4] == 0xffffe7ff, "settings taken away");
	CHECK(gbif_word[2] == 0x42000000, "the bus still names it");
}

/* somebody else's slice set up meanwhile stays as it is */
static void
others_stay(void)
{
	phone();
	boot_args = "gpu_llc=1";
	CHECK(llc_start(GBIF_BASE), "not started");
	for (int n = 0; n < 4; n++) {
		bank[n][0x21f04 / 4] &= ~(1u << 3);
	}
	CHECK(llc_stop(GBIF_BASE, true), "not put back");
	CHECK(bank[1][0x21f04 / 4] == (0xffffdfff & ~(1u << 3)), "pcb %#x", bank[1][0x21f04 / 4]);
}

static const struct fake_scenario scenarios[] = {
	{ "untouched_with_0", untouched_with_0 },
	{ "on_by_default", on_by_default },
	{ "on_as_the_vendor_has_it", on_as_the_vendor_has_it },
	{ "its_size", its_size },
	{ "all_back_at_the_end", all_back_at_the_end },
	{ "left_alone_when_the_gpu_is_stuck", left_alone_when_the_gpu_is_stuck },
	{ "refused_another_cache", refused_another_cache },
	{ "refused_two_banks", refused_two_banks },
	{ "refused_a_slice_in_use", refused_a_slice_in_use },
	{ "refused_banks_that_differ", refused_banks_that_differ },
	{ "refused_a_bus_with_slices", refused_a_bus_with_slices },
	{ "undone_when_a_bank_is_deaf", undone_when_a_bank_is_deaf },
	{ "undone_when_a_slice_does_not_go_on", undone_when_a_slice_does_not_go_on },
	{ "kept_when_a_slice_does_not_go_off", kept_when_a_slice_does_not_go_off },
	{ "others_stay", others_stay },
};
FAKE_MAIN(scenarios)
