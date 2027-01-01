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

static const char *mode = "pulse";
static bool board = true, blocked, regular, bad_restore, raced;
#define ml_get_interrupts_enabled() true
static boolean_t
PE_parse_boot_arg_str(const char *name, char *dst, int size)
{
	CHECK(!strcmp(name, "fpc_diag"), "wrong option");
	snprintf(dst, (size_t)size, "%s", mode);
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
static bool voted[2];           /* the sensor's two registers: has this processor voted on them in this boot? */
static unsigned sent, changes, highs, stuck, wrong, drop, fail_input, sticky;
static bool silent, held_high, high;
static uint64_t at[4], on_at, off_at;

/* What a read of a vote returns. TAGGED is the phone (fpc_diag=vote, 2027-01-02): every scenario that does
 * not choose another one runs with it. Linux documents EXACT for the defined bits. The other four are the
 * ways a sequencer could differ that end a pulse as the phone's ended on 2027-01-01. */
static enum {
	TAGGED,         /* bit 31 once this processor has voted */
	EXACT,
	FOREIGN,        /* another bit beyond the field once this processor has voted */
	LATE,           /* the reply register changes after the completion: a read sees the one before */
	SLOW_OFF,       /* a rail voted off still reads on */
	NO_ZERO,        /* a vote for 0 mV is answered and not taken */
} answer;
static bool owing;
static uint32_t owed;

/* A rail that is not the sensor's: the ordinary clients' three writes on TCS0, the controls' reads on TCS1. */
static uint32_t rail, rail_votes[3];

static void
barrier(void)
{
	if (regular && (tcs[0x08/4] & 1)) {
		CHECK(tcs[0x08/4] == 1, "wrong acknowledgement");
		tcs[1] &= ~1u;
		tcs[0x08/4] = 0;
	}
	if (regular && tcs[0x14/4] == 0x1010000) {
		CHECK(tcs[0x1c/4] == 7, "ordinary write command mask");
		tcs[1] |= 1;
		rail = tcs[0x34/4];
		for (unsigned i = 0; i < 3; ++i) {
			tcs[(0x3c + 20 * i)/4] = 0x10101;
			uint32_t to = tcs[(0x34 + 20 * i)/4] - rail;
			CHECK(to <= 8 && !(to & 3), "ordinary write address");
			rail_votes[to / 4] = tcs[(0x38 + 20 * i)/4];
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
		if (!sticky || sent != sticky) tcs[0x04/4] &= ~tcs[0x08/4];
		tcs[0x08/4] = 0;
	}
	static bool triggered;
	if (!(slot[0x14/4] & (1u << 24))) {
		triggered = false;
		if (owing) slot[0x40/4] = owed;
		owing = false;
		return;
	}
	if (triggered) return;
	triggered = true;
	sent++;
	CHECK(rh_lock && fake_locks_held == 1, "request without both locks");
	CHECK(slot[0x10/4] == 1 && slot[0x1c/4] == 1, "non-single request");
	uint32_t addr = slot[0x34/4], value = slot[0x38/4];
	bool other = rail && (addr & ~15u) == rail;
	CHECK(addr == 0x40120 || addr == 0x40124 || (other && (addr & 15) <= 4), "not a voltage or an enable register of ours");
	if (other) CHECK(slot[0x30/4] == 0x108, "the probe voted for another rail");
	uint32_t *vote = other ? &rail_votes[(addr & 15) / 4] : addr == 0x40120 ? &voltage : &enabled;
	if (raced && sent == 2) irq[2] = 1;
	if (sent == stuck) return;    /* stale DONE and response, no fresh IRQ */
	if (slot[0x30/4] == 0x108) {
		uint32_t reply = *vote;
		if (answer == TAGGED && (other || voted[(addr & 4) / 4])) reply |= 0x80000000u;
		if (answer == FOREIGN && (other || voted[(addr & 4) / 4])) reply |= 0x40000000u;
		if (answer == SLOW_OFF && (addr & 4) && (other || off_at)) reply = 1;
		if (sent == wrong) reply = 0xffffffffu;
		if (answer == LATE) {
			owed = reply;
			owing = true;
		} else slot[0x40/4] = reply;
	} else {
		CHECK(slot[0x30/4] == 0x10108 && !(rst[1] & 3), "invalid vote or reset not held");
		if (vote == &enabled) {
			CHECK(voltage == 3304 && value <= 1, "wrong enable");
			if (value) on_at = fake_now_ns;
			else off_at = fake_now_ns;
		} else CHECK(!enabled && (value == 3304 || value == 0), "unsafe voltage");
		changes++;
		if (sent != drop) voted[(addr & 4) / 4] = true;
		if (sent != drop && !(answer == NO_ZERO && vote == &voltage && !value)) *vote = value;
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
	memcpy(db + 36, "ldoa13", 6);
	db[40] = 0x40120;
	memcpy(db + 42, "ldoa2", 5);
	db[46] = 0x41f00;
	memcpy(db + 48, "ldoc7", 5);
	db[52] = 0x42600;
	db[3] = 3 << 16;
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

/* hakios_tl() has 192 bytes for a line: a longer one loses its end, and its newline with it. */
static void
short_lines(void)
{
	for (const char *line = log_text(), *end; (end = strchr(line, '\n')); line = end + 1) {
		CHECK(end - line < 191, "a line of %u characters", (unsigned)(end - line));
	}
}

static void
run(void)
{
	uint32_t a = irq[0], b = rst[0], latch = rst[1] & 2;
	hakios_fpc_init();
	short_lines();
	CHECK(!rh_lock && !fake_locks_held && !fake_nstarted, "leaked resource");
	CHECK(unmaps + (map_fail != 0) == maps, "GPIO mappings leaked");
	if (bad_restore) CHECK(!(rst[1] & 2), "latch raised despite bad restoration");
	else CHECK(irq[0] == a && rst[0] == b && (rst[1] & 2) == latch, "GPIOs not restored");
	CHECK(tcs[0] == 0x91 && tcs[1] == (sticky ? 0x12 : 0x10), "interfered with other IRQs");
	if (sent && !stuck && !sticky) {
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
	CHECK(log_count(" error=0\n") == 11 && !logged("stopped at") && logged("the reset was worked"), "steps of a good pulse");
	if (answer == TAGGED) CHECK(logged("4 set-voltage read +0 0x80000ce8 field=3304 ") &&
	    logged("11 undo-voltage read +0 0x80000000 field=0 "), "the whole word in the log");
}

/* The same with a sequencer that answers the value and nothing more. */
static void responds_exact(void) { answer = EXACT; responds(); }

/* Once more in the same boot: the registers now say that a vote for off and for 0 mV stands. */
static void
responds_twice(void)
{
	responds();
	hakios_fpc_init();
	CHECK(highs == 4 && changes == 8 && !enabled && !voltage && log_count("rise=1 restored=yes") == 2 && !logged("stopped at"),
	    "a second pulse after the votes of the first");
	CHECK(logged("1 first-enable read +4 0x80000000 field=0 ") && logged("2 first-voltage read +0 0x80000000 field=0 "),
	    "what the second one starts from");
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
refused(const char *reason)
{
	uint32_t mv = voltage, en = enabled;
	run();
	CHECK(!highs && !changes && mv == voltage && en == enabled && !logged("rise="), "state was borrowed");
	CHECK(!pin_writes, "pins touched before ownership");
	CHECK(logged("skipped"), "no explanation for refusal");
	CHECK(logged(reason), "the step that refused is not named: %s", reason);
}

/* An interrupt of TCS1 that nobody took: somebody's, and not ours to clear. */
static void
refuse_leftover(void)
{
	hakios_fpc_init();
	CHECK(!sent && !changes && !pin_writes && tcs[1] == 0x12 && logged("TCS1: its interrupt is pending, want=0 got=0x12"),
	    "somebody's completion taken or not named");
}

static void busy_lock(void) { setup(); blocked = true; refused("pulse stopped at TCS1: the sequencer's lock is taken"); }
static void
late_busy(void)
{
	setup();
	raced = true;
	refused("pins stopped at gpio23 no longer idle");
	CHECK(logged("pulse stopped at pins"), "the cycle does not point at the pins");
}
static void not_alioth(void) { setup(); board = false; refused("skipped on this board"); CHECK(!maps, "board"); }
static void missing_page(void) { setup(); map_fail = 2; refused("stopped at the map of gpio24"); }

static void
pins_in_use(const char *reason)
{
	refused(reason);
	CHECK(!sent && logged("busy pins"), "RPMh asked although the pins are in use");
}

static void muxed(void) { setup(); irq[0] |= 4; pins_in_use("NOT IDLE: gpio23 cfg=0x1804 io=0 intr=0 gpio24"); }
static void delegated(void) { setup(); rst[0] = 0x800; pins_in_use("NOT IDLE: gpio23 cfg=0x1800 io=0 intr=0 gpio24 cfg=0x800"); }
static void armed(void) { setup(); irq[2] = 0x10; pins_in_use("NOT IDLE: gpio23 cfg=0x1800 io=0 intr=0x10"); }
static void driven(void) { setup(); irq[0] |= 0x200; pins_in_use("NOT IDLE: gpio23 cfg=0x1a00"); }
static void high_line(void) { setup(); rst[1] = 3; pins_in_use("gpio24 cfg=0x1 io=0x3"); }
static void other_id(void) { setup(); rsc[0] = 0x20100; refused("TCS1: another sequencer, want=0x20000 got=0x20100"); }
static void bad_db(void) { setup(); db[40] = 0x50120; refused("start: no ldoa13 in the command database"); }
static void occupied(void) { setup(); slot[0x18/4] = 0; refused("TCS1: not idle (status), want=0x1 got=0\n"); }
static void leftover(void) { setup(); tcs[1] |= 2; refuse_leftover(); }
static void unknown_level(void) { setup(); voltage = 3008; refused("first-voltage: another voltage is voted, want=0xce8 got=0xbc0"); }
static void inherited(void) { setup(); voltage = 3304; enabled = 1; refused("first-enable: the rail is voted on, want=0 got=0x1"); }
static void bad_reply(void) { setup(); wrong = 1; refused("first-enable: the rail is voted on, want=0 got=0xffffffff"); }
static void
queued(void)
{
	setup();
	tcs[(0x2a0 * 7 + 0x1c)/4] = 1;
	tcs[(0x2a0 * 7 + 0x34)/4] = 0x40124;
	refused("a vote for the rail waits in a set, want=0x7 got=0x40124");
	CHECK(!sent, "command while queued");
}

/* The firmware gave the rail an enable-only slot: its voltage register never answers. */
static void
enable_only(void)
{
	setup();
	db[41] = 4 | 0x60 << 16;
	db[(144 + 0x60) / 4] = 2;
	refused("start: ldoa13 has no voltage register, want=0x1 got=0x2");
	CHECK(!sent, "a request to a slot without a voltage");
}

static void
rollback(unsigned bad_read, unsigned bad_write, unsigned bad_pad, const char *reason)
{
	setup();
	wrong = bad_read;
	drop = bad_write;
	fail_input = bad_pad;
	run();
	CHECK(!enabled && !voltage && changes && !logged("rise=") && logged("incomplete"), "failed rollback");
	if (!bad_pad) CHECK(!highs, "reset released before verification");
	CHECK(logged(reason) && !logged("undo stopped"), "the step is not named: %s", reason);
}

static void mv_dropped(void) { rollback(0, 3, 0, "pulse stopped at set-voltage: the vote reads back different, want=0xce8 got=0\n"); }
static void enable_dropped(void) { rollback(0, 5, 0, "pulse stopped at set-enable: the vote reads back different, want=0x1 got=0\n"); }
static void enable_check(void) { rollback(6, 0, 0, "set-enable: the vote reads back different, want=0x1 got=0xffffffff"); }
static void mv_check(void) { rollback(7, 0, 0, "check-voltage: the vote reads back different, want=0xce8 got=0xffffffff"); }
static void first_high(void) { rollback(0, 0, 1, "pins stopped at gpio24 first high, io: want=0x3 got=0x2"); }
static void second_high(void) { rollback(0, 0, 3, "pins stopped at gpio24 second high, io: want=0x3 got=0x2"); }

static void
uncertain(unsigned timeout, unsigned lost, const char *reason)
{
	setup();
	stuck = timeout;
	drop = lost;
	run();
	CHECK(logged("RESTORE UNCONFIRMED") && !logged("rise="), "success after uncertain result");
	if (stuck) CHECK(sent == stuck && !rh_free(1) && rh_free(0) && !rh_poisoned, "retry or wrong slot isolated");
	CHECK(logged(reason), "the step is not named: %s", reason);
}

static void
stale(void)
{
	uncertain(1, 0, "pulse stopped at first-enable: no completion");
	CHECK(!changes, "stale completion accepted");
	CHECK(logged("undo stopped at giving TCS1 back: a request left it uncertain"), "the slot's fate is not said");
}

static void
stuck_on(void)
{
	uncertain(6, 0, "pulse stopped at set-enable: no completion");
	CHECK(!highs && enabled, "triggered without proof");
	CHECK(logged("undo stopped at undo-enable: not sent, TCS1 is quarantined") && logged("the reset was left low"), "undo not named");
}

static void disable_lost(void)
{
	uncertain(0, 8, "undo stopped at undo-enable: the vote reads back different, want=0 got=0x80000001");
	CHECK(voltage == 3304 && enabled, "lost vote");
}

static void restore_lost(void)
{
	uncertain(0, 10, "undo stopped at undo-voltage: the vote reads back different, want=0 got=0x80000ce8");
	CHECK(voltage == 3304 && !enabled, "lost voltage");
}

/*
 * The phone's round of 2027-01-01: no timeout, no readback that failed, only these two lines. Four kinds of
 * answers give them, two before the reset was ever released and two after a pulse that was fine.
 */
static void
as_on_the_phone(const char *way_in, const char *way_back, bool pulsed)
{
	setup();
	run();
	CHECK(logged("fpc: L13A or TCS1 restore unconfirmed, TCS1 quarantined\n") &&
	    logged("fpc: RESTORE UNCONFIRMED pins=1 vote_and_slot=0 error=5\n") && !logged("rise=") &&
	    !logged("timeout"), "not the lines of that round");
	CHECK((highs != 0) == pulsed, "another way through");
	CHECK(rh_slot1_quarantined && !rh_poisoned, "the slot is free after an unconfirmed undo");
	CHECK(way_in ? logged(way_in) : !logged("pulse stopped"), "the way in is not named");
	CHECK(logged(way_back) && logged(pulsed ? "the reset was worked" : "the reset was left low"), "the way back is not named");
	CHECK(logged(pulsed ? "pulse: 0 with reset held, 1 after release" : "pulse: -1 with reset held, -1 after"), "samples lost");
}

static void
late_replies(void)
{
	answer = LATE;
	as_on_the_phone("pulse stopped at set-voltage: the vote reads back different, want=0xce8 got=0\n",
	    "undo stopped at undo-voltage: the vote reads back different, want=0 got=0xce8\n", false);
	CHECK(logged("4 set-voltage read +0 0 field=0 was=0 late=0xce8 "), "a late reply does not show");
}

static void
late_replies_preset(void)
{
	answer = LATE;
	voltage = 3304;
	slot[0x40/4] = 0;
	as_on_the_phone("pulse stopped at set-enable: the vote reads back different",
	    "undo stopped at undo-enable: the vote reads back different", false);
}

/* Bit 31 was measured; no other bit is let through with it. */
static void
foreign_replies(void)
{
	answer = FOREIGN;
	as_on_the_phone("pulse stopped at set-voltage: the vote reads back different, want=0xce8 got=0x40000ce8\n",
	    "undo stopped at undo-voltage: the vote reads back different, want=0 got=0x40000000\n", false);
	CHECK(logged("4 set-voltage read +0 0x40000ce8 field=3304 "), "the field beside the whole word");
}

static void
slow_off(void)
{
	answer = SLOW_OFF;
	as_on_the_phone(NULL, "undo stopped at undo-enable: the vote reads back different, want=0 got=0x1\n", true);
	CHECK(voltage == 3304 && !enabled, "the voltage's vote undone without a confirmed off");
}

static void
no_zero(void)
{
	answer = NO_ZERO;
	as_on_the_phone(NULL, "undo stopped at undo-voltage: the vote reads back different, want=0 got=0xce8\n", true);
	CHECK(voltage == 3304 && !enabled, "the end of it: off, with a voltage kept");
}

/* A fifth way, which that round excludes: the next driver found no interrupt pending (its line 60). */
static void
irq_pending(void)
{
	setup();
	sticky = 1;
	run();
	CHECK(logged("RESTORE UNCONFIRMED pins=1 vote_and_slot=0 error=5") && !highs && sent == 1 && !changes &&
	    rh_slot1_quarantined, "an interrupt that stays was accepted");
	CHECK(logged("pulse stopped at first-enable: answered, but its interrupt stays pending") && logged("irq=0x12 "), "not named");
}

/* ---- fpc_diag=vote: reads, and nothing else -------------------------------------------------------- */

static void
look(const char *result)
{
	mode = "vote";
	run();
	CHECK(!maps && !pin_writes && !changes, "a look that touched a pin or a vote");
	CHECK(logged(result), "missing: %s", result);
}

static void
vote_clean(void)
{
	setup();
	look("fpc: vote: ldoa13 enable=0 voltage=0: what the pulse starts from\n");
	CHECK(sent == 2 && logged("1 enable read +4 0 field=0 ") && logged("2 voltage read +0 0 field=0 ") &&
	    logged("fpc: vote ended: error=0 slot=returned\n"), "the two reads");
}

static void vote_preset(void) { setup(); voltage = 3304; look("enable=0 voltage=0xce8: what the pulse starts from"); }
static void vote_held(void) { setup(); voltage = 3304; enabled = 1; look("enable=0x1 voltage=0xce8: ALREADY VOTED ON"); }
static void vote_other(void) { setup(); voltage = 3008; look("enable=0 voltage=0xbc0: ANOTHER VOLTAGE"); }
static void vote_bits(void) { setup(); wrong = 2; look("enable=0 voltage=0xffffffff: BITS BEYOND THE FIELDS"); }

/* After a pulse in the same boot, and with a level of somebody's own. */
static void
vote_after(void)
{
	responds();
	mode = "vote";
	hakios_fpc_init();
	CHECK(logged("fpc: vote: ldoa13 enable=0x80000000 voltage=0x80000000: what the pulse starts from\n") && changes == 4, "votes for off");
	voltage = 3008;
	hakios_fpc_init();
	CHECK(logged("enable=0x80000000 voltage=0x80000bc0: ANOTHER VOLTAGE\n"), "another level");
	enabled = 1;
	hakios_fpc_init();
	CHECK(logged("enable=0x80000001 voltage=0x80000bc0: ALREADY VOTED ON\n"), "on");
}

static void
vote_refused(void)
{
	setup();
	slot[0x18/4] = 0;
	look("vote stopped at TCS1: not idle (status), want=0x1 got=0\n");
	CHECK(!sent && logged("vote ended: error=16 slot=returned"), "borrowed TCS1");
}

static void
vote_stuck(void)
{
	setup();
	stuck = 2;
	look("vote stopped at voltage: no completion");
	CHECK(sent == 2 && !rh_free(1) && rh_free(0) && !rh_poisoned && logged("vote ended: error=60 slot=QUARANTINED") == (ETIMEDOUT == 60) &&
	    logged("slot=QUARANTINED"), "a slot without an answer was handed back");
}

static void
vote_twice(void)
{
	setup();
	look("vote ended: error=0 slot=returned");
	mode = "pulse";
	run();
	CHECK(logged("held=0 released=1 rise=1 restored=yes"), "the look left something behind");
}

/* The ordinary votes after the look: the same results as without it, each read back on TCS1. */
static void
controls(const char *on, const char *off)
{
	setup();
	look("vote ended: error=0 slot=returned");
	regular = true;
	CHECK(umi_rpmh_pdphy_ldo() == 0 && rail == 0x41f00 && rail_votes[0] == 3072 && rail_votes[1] == 1, "the vote for on");
	CHECK(umi_rpmh_camera_ldo("ldoc7", 2856, false) == 0 && rail == 0x42600 && !rail_votes[1], "the vote for off");
	short_lines();
	CHECK(logged(on), "missing: %s", on);
	CHECK(logged(off), "missing: %s", off);
	CHECK(!rh_lock && !fake_locks_held && !rh_poisoned && !changes && !pin_writes, "a control changed something");
	CHECK(slot[0x30/4] == 8 && slot[0x34/4] == 0x40400 && slot[0x38/4] == 999, "payload leaked");
}

static void
controls_same(void)
{
	answer = EXACT;
	controls("fpc: control 0x41f00: wrote enable=1 voltage=3072, read 0x1 0xc00: SAME\n",
	    "fpc: control 0x42600: wrote enable=0 voltage=2856, read 0 0xb28: SAME\n");
	CHECK(sent == 6, "reads %u", sent);
	for (unsigned i = 0; i < 12; i++) {
		CHECK(umi_rpmh_pdphy_ldo() == 0 && umi_rpmh_camera_ldo("ldoc7", 2856, false) == 0, "ordinary votes");
	}
	CHECK(sent == 2 + 2 * (10 + 4), "the controls have no end: %u reads", sent);
}

static void
controls_late(void)
{
	answer = LATE;
	controls("control 0x41f00: wrote enable=1 voltage=3072, read 0 0x1: DIFFERENT",
	    "control 0x42600: wrote enable=0 voltage=2856, read 0xc00 0: DIFFERENT");
	CHECK(logged("1 enable read +4 0 field=0 was=0 late=0x1 "), "the steps of a difference");
}

static void
controls_tagged(void)
{
	controls("read 0x80000001 0x80000c00: SAME\n", "read 0x80000000 0x80000b28: SAME\n");
}

static void
controls_foreign(void)
{
	answer = FOREIGN;
	controls("read 0x40000001 0x40000c00: DIFFERENT", "read 0x40000000 0x40000b28: DIFFERENT");
}

static void
controls_slow_off(void)
{
	answer = SLOW_OFF;
	controls("read 0x1 0xc00: SAME", "read 0x1 0xb28: DIFFERENT");
}

static void
controls_stuck(void)
{
	setup();
	look("vote ended: error=0 slot=returned");
	regular = true;
	stuck = 3;
	CHECK(umi_rpmh_pdphy_ldo() == 0 && rail_votes[1] == 1, "the vote pays for its control");
	CHECK(umi_rpmh_camera_ldo("ldoc7", 2856, true) == 0 && rail == 0x42600 && rail_votes[1] == 1, "another rail pays for it");
	/* (TCS1 still holds the request for that rail: TCS0 is not put at stake on a rail that does not answer) */
	CHECK(umi_rpmh_pdphy_ldo() == EBUSY && !rh_poisoned, "a second request to a rail that does not answer");
	CHECK(sent == 3 && logged("control 0x41f00: NO READING") && logged("slot=QUARANTINED, 0 more may come") &&
	    log_count("NO READING") == 1 && !rh_poisoned && rh_free(0) && !rh_free(1), "another read after one without an answer");
}

static void
controls_busy(void)
{
	setup();
	look("vote ended: error=0 slot=returned");
	regular = true;
	slot[0x18/4] = 0;
	CHECK(umi_rpmh_pdphy_ldo() == 0 && sent == 2 && logged("slot=returned, 13 more may come"), "a slot in use was taken");
	slot[0x18/4] = 1;
	CHECK(umi_rpmh_pdphy_ldo() == 0 && sent == 4 && logged("read 0x80000001 0x80000c00: SAME"), "no reading once it is free");
}

static void
pin_failure(void)
{
	setup();
	bad_restore = true;
	run();
	CHECK(!enabled && !voltage && logged("RESTORE UNCONFIRMED pins=0") && !logged("rise="), "bad restore hidden");
	CHECK(logged("pins NOT RESTORED: gpio23 cfg=0x1800 io=0 intr=0 gpio24 cfg=0x200"), "no values");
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
	TEST(responds), TEST(responds_exact), TEST(responds_twice), TEST(preset), TEST(no_rise), TEST(high_throughout),
	TEST(not_alioth), TEST(missing_page), TEST(muxed), TEST(delegated),
	TEST(armed), TEST(driven), TEST(high_line), TEST(other_id), TEST(bad_db),
	TEST(occupied), TEST(queued), TEST(unknown_level), TEST(inherited), TEST(bad_reply),
	TEST(mv_dropped), TEST(enable_dropped), TEST(enable_check), TEST(mv_check),
	TEST(first_high), TEST(second_high), TEST(stale), TEST(stuck_on),
	TEST(disable_lost), TEST(restore_lost), TEST(busy_lock), TEST(late_busy), TEST(pin_failure), TEST(ordinary),
	TEST(enable_only), TEST(leftover), TEST(late_replies), TEST(late_replies_preset), TEST(foreign_replies), TEST(slow_off),
	TEST(no_zero), TEST(irq_pending),
	TEST(vote_clean), TEST(vote_preset), TEST(vote_held), TEST(vote_other), TEST(vote_bits), TEST(vote_refused),
	TEST(vote_stuck), TEST(vote_twice), TEST(vote_after),
	TEST(controls_same), TEST(controls_late), TEST(controls_tagged), TEST(controls_foreign), TEST(controls_slow_off), TEST(controls_stuck),
	TEST(controls_busy),
};
FAKE_MAIN(cases)
