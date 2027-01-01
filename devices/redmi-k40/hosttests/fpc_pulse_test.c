/* A model of the two pins and the AP's votes, answering real DRV2 messages
 * on the driver's barriers. No GPIO, PMIC or system calls to real hardware. */
#include "fakekernel.h"
typedef vm_offset_t vm_map_offset_t;
typedef int vm_prot_t;
typedef int lck_mtx_t;
#define VM_PROT_READ 1
#define VM_PROT_WRITE 2
#define VM_WIMG_IO 7
#define lck_mtx_try_lock(l) (!blocked && (fake_locks_held++, true))
lck_mtx_t hakios_rsc_lock;

static bool board = true, blocked, regular, bad_restore, raced;
#define ml_get_interrupts_enabled() true
static boolean_t
PE_parse_boot_arg_str(const char *name, char *dst, int size)
{
	CHECK(!strcmp(name, "fpc_diag"), "wrong option");
	snprintf(dst, (size_t)size, "pulse");
	return true;
}

static unsigned pin_writes;
static void barrier(void);
#define volatile(...) ("" ::: "memory"); barrier()
#include "bsd/dev/umi_rpmh.c"
#undef printf
#undef volatile
#define volatile(...) ("" ::: "memory"); pin_writes++; barrier()
#include "bsd/dev/hakios.fpc.c"
#undef volatile

bool hakios_board_is_alioth(void) { return board; }
static uint32_t north[PAGE_SIZE / 4], south[PAGE_SIZE / 4];
static uint32_t *irq = north + 0x3000 / 4, *rst = south;
static unsigned maps, unmaps, map_fail;

vm_offset_t
io_map(vm_map_offset_t pa, vm_size_t size, unsigned flags, vm_prot_t prot, bool temporary)
{
	CHECK((pa == 0x0f914000 || pa == 0x0f518000) && size == PAGE_SIZE && flags == VM_WIMG_IO &&
	    prot == (VM_PROT_READ | VM_PROT_WRITE) && temporary, "wrong GPIO mapping");
	if (++maps == map_fail) return 0;
	return (vm_offset_t)(pa == 0x0f914000 ? north : south);
}

void
ml_io_unmap(vm_offset_t va, vm_size_t size)
{
	CHECK((va == (vm_offset_t)north || va == (vm_offset_t)south) && size == PAGE_SIZE, "unmap");
	unmaps++;
}

static uint32_t rsc[0x10000 / 4], db[0x20000 / 4], gic[0x10000 / 4];
static uint32_t *tcs = rsc + 0xd00 / 4, *slot = rsc + (0xd00 + 0x2a0) / 4;
static uint32_t voltage, enabled;
static unsigned sent, changes, highs, stuck, wrong, drop, fail_input;
static bool silent, held_high, high;
static uint64_t at[4], on_at, off_at;

static void
barrier(void)
{
	if (regular) {
		if (tcs[0x08/4]) {
			CHECK(tcs[0x08/4] == 1, "wrong acknowledgement");
			tcs[1] &= ~1u;
			tcs[0x08/4] = 0;
		}
		if (tcs[0x14/4] == 0x1010000) {
			CHECK(tcs[0x1c/4] == 7, "ordinary write command mask");
			tcs[1] |= 1;
			for (unsigned i = 0; i < 3; ++i) tcs[(0x3c + 20 * i)/4] = 0x10101;
		}
		return;
	}
	if (bad_restore && off_at && rst[0] == 1) rst[0] = 0x200;
	/* Model the pad following the driven output, except when a fault is injected. */
	bool raised = (rst[0] & 0x200) && (rst[1] & 2);
	if (high != raised) {
		CHECK(enabled && voltage == 3304 && (irq[0] & 0x3ff) == 1, "pulse outside supply, pull-down missing");
		if (highs < 4) at[highs++] = fake_now_ns;
		high = raised;
	}
	if (rst[0] & 0x200) rst[1] = (rst[1] & ~1u) | (raised && highs != fail_input);
	else rst[1] &= ~1u;
	irq[1] = enabled && (held_high || (high && !silent));
	if (tcs[0x08/4]) {
		CHECK(tcs[0x08/4] == 2, "another slot acknowledged");
		tcs[0x04/4] &= ~tcs[0x08/4];
		tcs[0x08/4] = 0;
	}
	static bool triggered;
	if (!(slot[0x14/4] & (1u << 24))) { triggered = false; return; }
	if (triggered) return;
	triggered = true;
	sent++;
	CHECK(rh_lock && fake_locks_held == 1, "request without both locks");
	CHECK(slot[0x10/4] == 1 && slot[0x1c/4] == 1, "non-single request");
	uint32_t addr = slot[0x34/4], value = slot[0x38/4];
	CHECK(addr == 0x40120 || addr == 0x40124, "not ldoa13 voltage or enable");
	uint32_t *vote = addr == 0x40120 ? &voltage : &enabled;
	if (raced && sent == 2) irq[2] = 1;
	if (sent == stuck) return;    /* stale DONE and response, no fresh IRQ */
	if (slot[0x30/4] == 0x108) {
		slot[0x40/4] = sent == wrong ? 0xffffffffu : *vote;
	} else {
		CHECK(slot[0x30/4] == 0x10108 && !(rst[1] & 3), "invalid vote or reset not held");
		if (vote == &enabled) {
			CHECK(voltage == 3304 && value <= 1, "wrong enable");
			if (value) on_at = fake_now_ns;
			else off_at = fake_now_ns;
		} else CHECK(!enabled && (value == 3304 || value == 0), "unsafe voltage");
		changes++;
		if (sent != drop) *vote = value;
	}
	tcs[0x04/4] |= 2;
	slot[0x3c/4] = 0x10101;
}

static void
setup(void)
{
	fake_io_region(0x18220000, rsc, sizeof(rsc));
	fake_io_region(0x80860000, db, sizeof(db));
	fake_io_region(0x17a00000, gic, sizeof(gic));
	rsc[0] = 0x20000;
	rsc[3] = 0x800c8104;
	db[0] = 1;
	db[1] = 0x0c0330db;
	db[2] = 4;
	db[3] = 1 << 16;
	memcpy(db + 36, "ldoa13", 6);
	db[40] = 0x40120;
	tcs[0] = 0x91;
	tcs[1] = 0x10;
	tcs[0x18/4] = 1;
	slot[0x14/4] = 0x10000;
	slot[0x18/4] = 1;
	slot[0x3c/4] = 0x10101;
	slot[0x30/4] = 8;
	slot[0x34/4] = 0x40400;
	slot[0x38/4] = 999;
	irq[0] = 0x1800;
	rst[0] = 1;
	rst[1] = 2;
}

static void
run(void)
{
	uint32_t a = irq[0], b = rst[0], latch = rst[1] & 2;
	hakios_fpc_init();
	CHECK(!rh_lock && !fake_locks_held && !fake_nstarted, "leaked resource");
	CHECK(unmaps + (map_fail != 0) == maps, "GPIO mappings leaked");
	if (bad_restore) CHECK(!(rst[1] & 2), "latch raised despite bad restoration");
	else CHECK(irq[0] == a && rst[0] == b && (rst[1] & 2) == latch, "GPIOs not restored");
	CHECK(tcs[0] == 0x91 && tcs[1] == 0x10, "interfered with other IRQs");
	if (sent && !stuck) {
		CHECK(slot[0x14/4] == 0x10000 && !slot[0x10/4] && !slot[0x1c/4], "slot leaked");
		CHECK(slot[0x30/4] == 8 && slot[0x34/4] == 0x40400 && slot[0x38/4] == 999, "payload leaked");
	}
}

static void
responds(void)
{
	setup();
	run();
	CHECK(highs == 4 && on_at && off_at && changes == 4 && !enabled && !voltage, "cycle and return");
	CHECK(at[0] >= on_at + 100000 && at[1] >= at[0] + 100000 &&
	    at[2] >= at[1] + 5000000 && at[3] >= at[2] + 5000000 && off_at >= at[3], "timing");
	CHECK(logged("held=0 released=1") && logged("restored=yes"), "missing evidence");
}

static void
preset(void)
{
	setup();
	voltage = 3304;
	rst[0] = 0x200;
	rst[1] = 0;
	run();
	CHECK(changes == 2 && highs == 4 && !enabled && voltage == 3304, "previous voltage or reset changed");
}

static void
no_rise(void)
{
	setup();
	silent = true;
	run();
	CHECK(logged("held=0 released=0 rise=0 restored=yes") && !enabled && !voltage, "low throughout");
}

static void
high_throughout(void)
{
	setup();
	held_high = true;
	run();
	CHECK(logged("held=1 released=1 rise=0 restored=yes") && !enabled && !voltage, "false rise");
}

static void
refused(void)
{
	uint32_t mv = voltage, en = enabled;
	run();
	CHECK(!highs && !changes && mv == voltage && en == enabled && !logged("rise="), "state was borrowed");
	CHECK(!pin_writes, "pins touched before ownership");
	CHECK(logged("skipped"), "no explanation for refusal");
}

static void busy_lock(void) { setup(); blocked = true; refused(); }
static void late_busy(void) { setup(); raced = true; refused(); }
static void not_alioth(void) { setup(); board = false; refused(); CHECK(!maps, "board"); }
static void missing_page(void) { setup(); map_fail = 2; refused(); }
static void muxed(void) { setup(); irq[0] |= 4; refused(); }
static void delegated(void) { setup(); rst[0] = 0x800; refused(); }
static void armed(void) { setup(); irq[2] = 0x10; refused(); }
static void driven(void) { setup(); irq[0] |= 0x200; refused(); }
static void high_line(void) { setup(); rst[1] = 3; refused(); }
static void other_id(void) { setup(); rsc[0] = 0x20100; refused(); }
static void bad_db(void) { setup(); db[40] = 0x50120; refused(); }
static void occupied(void) { setup(); slot[0x18/4] = 0; refused(); }
static void unknown_level(void) { setup(); voltage = 3008; refused(); }
static void inherited(void) { setup(); voltage = 3304; enabled = 1; refused(); }
static void bad_reply(void) { setup(); wrong = 1; refused(); }
static void queued(void)
{
	setup();
	tcs[(0x2a0 * 7 + 0x1c)/4] = 1;
	tcs[(0x2a0 * 7 + 0x34)/4] = 0x40124;
	refused();
	CHECK(!sent, "command while queued");
}

static void
rollback(unsigned bad_read, unsigned bad_write, unsigned bad_pad)
{
	setup();
	wrong = bad_read;
	drop = bad_write;
	fail_input = bad_pad;
	run();
	CHECK(!enabled && !voltage && changes && !logged("rise=") && logged("incomplete"), "failed rollback");
	if (!bad_pad) CHECK(!highs, "reset released before verification");
}

static void mv_dropped(void) { rollback(0, 3, 0); }
static void enable_dropped(void) { rollback(0, 5, 0); }
static void enable_check(void) { rollback(6, 0, 0); }
static void mv_check(void) { rollback(7, 0, 0); }
static void first_high(void) { rollback(0, 0, 1); }
static void second_high(void) { rollback(0, 0, 3); }

static void
uncertain(unsigned timeout, unsigned lost)
{
	setup();
	stuck = timeout;
	drop = lost;
	run();
	CHECK(logged("RESTORE UNCONFIRMED") && !logged("rise="), "success after uncertain result");
	if (stuck) CHECK(sent == stuck && !rh_free(1) && rh_free(0) && !rh_poisoned, "retry or wrong slot isolated");
}

static void stale(void) { uncertain(1, 0); CHECK(!changes, "stale completion accepted"); }
static void stuck_on(void) { uncertain(6, 0); CHECK(!highs && enabled, "triggered without proof"); }
static void disable_lost(void) { uncertain(0, 8); CHECK(voltage == 3304 && enabled, "lost vote"); }
static void restore_lost(void) { uncertain(0, 10); CHECK(voltage == 3304 && !enabled, "lost voltage"); }

static void
pin_failure(void)
{
	setup();
	bad_restore = true;
	run();
	CHECK(!enabled && !voltage && logged("RESTORE UNCONFIRMED pins=0") && !logged("rise="), "bad restore hidden");
}

/* The regular client still gets its three acknowledged writes on TCS0. */
static void
ordinary(void)
{
	setup();
	regular = true;
	CHECK(rh_map() == 0 && rh_send(0x40200, 1800, true) == 0, "ordinary client failed");
	static const uint32_t expected[] = { 1800, 7, 1 }, offsets[] = { 0, 8, 4 };
	for (unsigned i = 0; i < 3; i++) {
		CHECK(tcs[(0x30 + 20 * i)/4] == 0x10108 &&
		    tcs[(0x34 + 20 * i)/4] == 0x40200 + offsets[i] &&
		    tcs[(0x38 + 20 * i)/4] == expected[i], "ordinary client command %u", i);
	}
	CHECK(!fake_locks_held && !rh_poisoned && rh_free(0) && rh_free(1) && !sent, "ordinary client cleanup");
}

#define TEST(n) { #n, n }
static const struct fake_scenario cases[] = {
	TEST(responds), TEST(preset), TEST(no_rise), TEST(high_throughout),
	TEST(not_alioth), TEST(missing_page), TEST(muxed), TEST(delegated),
	TEST(armed), TEST(driven), TEST(high_line), TEST(other_id), TEST(bad_db),
	TEST(occupied), TEST(queued), TEST(unknown_level), TEST(inherited), TEST(bad_reply),
	TEST(mv_dropped), TEST(enable_dropped), TEST(enable_check), TEST(mv_check),
	TEST(first_high), TEST(second_high), TEST(stale), TEST(stuck_on),
	TEST(disable_lost), TEST(restore_lost), TEST(busy_lock), TEST(late_busy), TEST(pin_failure), TEST(ordinary),
};
FAKE_MAIN(cases)
