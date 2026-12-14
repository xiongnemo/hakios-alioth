/*
 * RPMh's sleep and wake sets (bsd/dev/umi_rpmh.c, boot-arg rpmh_sleep=1: the system sleep's stage S1, 12-15), the whole
 * file compiled as committed, against a model of the application processors' RSC -- DRV 2 at 0x18220000: its id, solver
 * and config words, TCS 0-7 in memory; an ACTIVE TCS that is triggered goes busy at the next wait and is done at the one
 * after, its enabled commands then in force in a model of RPMh -- and a small command database (cmd-db) with the K40's
 * level tables. What it shows: off, every vote goes out as before and nothing of TCS 2-7 is written; on, the ACTIVE vote
 * is the highest of the clients', the sets hold what Linux's rpmh_flush() would write (and the WAKE value of each command
 * is the ACTIVE vote in force), every refusal writes nothing, and the way back to the loader clears them.
 *
 *   rpmh_sleep_test SCENARIO     (no argument: the list)
 */
#include <sys/param.h>
#include <sys/errno.h>
#include "fakekernel.h"

/* ---- what umi_rpmh.c needs besides the fake kernel ---------------------------------------------------------------- */

typedef int lck_mtx_t;
lck_mtx_t hakios_rsc_lock;

static bool ht_rsc_busy;                /* another thread holds hakios_rsc_lock (for the try-lock) */
static bool ht_interrupts = true;
static bool ht_alioth = true;

static bool
ht_try_lock(void)
{
	if (ht_rsc_busy) {
		return false;
	}
	fake_locks_held++;
	return true;
}

bool hakios_board_is_alioth(void) { return ht_alioth; }

/* thread calls: noted with their deadline, run by the test (ht_run_calls) */
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
struct ht_call {
	thread_call_func_t fn;
	thread_call_param_t p0;
	uint64_t at;
	bool pending;
};
typedef struct ht_call *thread_call_t;
#define THREAD_CALL_PRIORITY_LOW        2
static struct ht_call ht_calls[4];
static unsigned ht_ncalls;

static thread_call_t
thread_call_allocate_with_options(thread_call_func_t fn, thread_call_param_t p0, int priority, int options)
{
	(void)priority;
	(void)options;
	if (ht_ncalls == sizeof(ht_calls) / sizeof(ht_calls[0])) {
		return NULL;
	}
	ht_calls[ht_ncalls].fn = fn;
	ht_calls[ht_ncalls].p0 = p0;
	return &ht_calls[ht_ncalls++];
}

static bool
thread_call_enter_delayed(thread_call_t call, uint64_t at)
{
	bool was = call->pending;

	call->pending = true;
	call->at = at;
	return was;
}

/* everything due by `until`, in time order (the clock moved to each); how many ran */
static unsigned
ht_run_calls(uint64_t until)
{
	unsigned ran = 0;

	for (;;) {
		struct ht_call *next = NULL;

		for (unsigned i = 0; i < ht_ncalls; i++) {
			if (ht_calls[i].pending && ht_calls[i].at <= until && (next == NULL || ht_calls[i].at < next->at)) {
				next = &ht_calls[i];
			}
		}
		if (next == NULL) {
			return ran;
		}
		if (next->at > fake_now_ns) {
			fake_now_ns = next->at;
		}
		next->pending = false;
		next->fn(next->p0, NULL);
		ran++;
	}
}

/* ---- the RSC: DRV 2's registers in memory, and RPMh behind them ------------------------------------------------------- */

#define RSC_PA                  0x18220000ull
#define CMDDB_PA                0x80860000ull
#define TCSR(t, reg)            (0xd00u + 0x2a0u * (t) + (reg))
#define CMDR(t, c, reg)         (TCSR(t, 0) + 0x14u * (c) + (reg))
#define R_WAIT                  0x10u
#define R_CONTROL               0x14u
#define R_STATUS                0x18u
#define R_ENABLE                0x1cu
#define R_MSGID                 0x30u
#define R_ADDR                  0x34u
#define R_DATA                  0x38u
#define R_CMDSTATUS             0x3cu
#define AMC                     (1u << 16)
#define TRIGGER                 (1u << 24)
#define SETS_FROM               TCSR(2, 0)      /* TCS 2-7, the sets */
#define SETS_TO                 TCSR(8, 0)

static uint8_t rsc_mem[0x10000] __attribute__((aligned(64)));
static uint8_t db_mem[0x20000] __attribute__((aligned(64)));
static unsigned phase[2], transactions;
static struct { uint32_t addr, data; } rpmh[128];
static unsigned nrpmh;

static uint32_t
r32(uint32_t off)
{
	uint32_t v;

	memcpy(&v, rsc_mem + off, sizeof(v));
	return v;
}

static void
w32(uint32_t off, uint32_t v)
{
	memcpy(rsc_mem + off, &v, sizeof(v));
}

static void
rpmh_set(uint32_t addr, uint32_t data)
{
	for (unsigned i = 0; i < nrpmh; i++) {
		if (rpmh[i].addr == addr) {
			rpmh[i].data = data;
			return;
		}
	}
	if (nrpmh < sizeof(rpmh) / sizeof(rpmh[0])) {
		rpmh[nrpmh].addr = addr;
		rpmh[nrpmh++].data = data;
	}
}

/* the ACTIVE vote in force for a command (0xdead: never voted) */
static uint32_t
rpmh_get(uint32_t addr)
{
	for (unsigned i = 0; i < nrpmh; i++) {
		if (rpmh[i].addr == addr) {
			return rpmh[i].data;
		}
	}
	return 0xdead;
}

/*
 * The hardware, at every wait of the driver's: a triggered ACTIVE TCS goes busy, then is done (its commands in force).
 * (The model marks a request done by clearing its wait mask, which the driver writes anew -- never 0 -- for every
 * request: a trigger still set with a wait mask again is the next request, not the last one.)
 */
static void
rsc_delay(int usec)
{
	for (unsigned t = 0; t < 2; t++) {
		if (!(r32(TCSR(t, R_CONTROL)) & TRIGGER)) {
			phase[t] = 0;
			continue;
		}
		if (phase[t] == 2 && r32(TCSR(t, R_WAIT)) != 0) {
			phase[t] = 0;
		}
		if (phase[t] == 0) {
			phase[t] = 1;
			w32(TCSR(t, R_STATUS), 0);
			for (unsigned c = 0; c < 16; c++) {
				w32(CMDR(t, c, R_CMDSTATUS), 0);
			}
		} else if (phase[t] == 1) {
			uint32_t enable = r32(TCSR(t, R_ENABLE));

			for (unsigned c = 0; c < 16; c++) {
				if (enable & (1u << c)) {
					rpmh_set(r32(CMDR(t, c, R_ADDR)), r32(CMDR(t, c, R_DATA)));
					w32(CMDR(t, c, R_CMDSTATUS), 0x10101);
				}
			}
			w32(TCSR(t, R_STATUS), 1);
			w32(TCSR(t, R_WAIT), 0);
			phase[t] = 2;
			transactions++;
		}
	}
	delay(usec);
}

/* ---- umi_rpmh.c itself (its barriers are inline assembly for arm64: empty here) ------------------------------------- */

#define delay(n)                        rsc_delay(n)
#define lck_mtx_try_lock(lock)          ((void)(lock), ht_try_lock())
#define ml_get_interrupts_enabled()     ht_interrupts
#define __asm__
#define volatile(...)
#include "bsd/dev/umi_rpmh.c"
#undef volatile
#undef __asm__
#undef ml_get_interrupts_enabled
#undef lck_mtx_try_lock
#undef delay

/* ---- the command database: the K40's names, made-up addresses of the right kinds, its level tables -------------------- */

static const uint16_t cx_levels[] = { 0, 16, 48, 64, 128, 192, 256, 320, 384, 416 };
static const uint16_t mx_levels[] = { 0, 16, 128, 192, 224, 256, 320, 384, 416 };
static const uint16_t xo_levels[] = { 0, 1, 2, 3 };
static const uint16_t lcx_levels[] = { 0, 16, 48, 64, 128, 256, 384 };
static const uint16_t lmx_levels[] = { 0, 16, 128, 256, 384 };
static const uint16_t mmcx_levels[] = { 0, 64, 128, 192, 256, 384 };

#define CX      0x30000u
#define MX      0x30010u
#define XO      0x30020u
#define LCX     0x30030u
#define LMX     0x30040u
#define MMCX    0x30080u
#define LDOA2   0x40170u
#define LDOC2   0x40190u
#define LDOC5   0x401b0u
#define MC0     0x50000u
#define SH0     0x50004u
#define ACV     0x5000cu
#define SN12    0x50030u
#define BCM(x, y)       (0x60000000u | (uint32_t)(x) << 14 | (uint32_t)(y))
#define NOREQ           0x40000000u

static const struct {
	const char *name;
	unsigned slave;
	uint32_t addr;
	const uint16_t *levels;
	unsigned nlevels;
} db_list[] = {
	{ "cx.lvl", 3, CX, cx_levels, 10 }, { "mx.lvl", 3, MX, mx_levels, 9 }, { "xo.lvl", 3, XO, xo_levels, 4 },
	{ "lcx.lvl", 3, LCX, lcx_levels, 7 }, { "lmx.lvl", 3, LMX, lmx_levels, 5 }, { "mmcx.lvl", 3, MMCX, mmcx_levels, 6 },
	{ "smpa4", 4, 0x40100u, NULL, 0 }, { "smpa5", 4, 0x40110u, NULL, 0 }, { "smpa6", 4, 0x40120u, NULL, 0 },
	{ "smpc8", 4, 0x40130u, NULL, 0 }, { "ldoa5", 4, 0x40140u, NULL, 0 }, { "ldoa9", 4, 0x40150u, NULL, 0 },
	{ "ldoa16", 4, 0x40160u, NULL, 0 }, { "ldoa2", 4, LDOA2, NULL, 0 }, { "ldoc1", 4, 0x40180u, NULL, 0 },
	{ "ldoc2", 4, LDOC2, NULL, 0 }, { "ldoc3", 4, 0x401a0u, NULL, 0 }, { "ldoc5", 4, LDOC5, NULL, 0 },
	{ "ldoc7", 4, 0x401c0u, NULL, 0 },
	{ "MC0", 5, MC0, NULL, 0 }, { "SH0", 5, SH0, NULL, 0 }, { "ACV", 5, ACV, NULL, 0 }, { "SN12", 5, SN12, NULL, 0 },
};

static void
put16(uint32_t off, uint16_t v)
{
	memcpy(db_mem + off, &v, sizeof(v));
}

static void
put32(uint32_t off, uint32_t v)
{
	memcpy(db_mem + off, &v, sizeof(v));
}

static void
db_build(void)
{
	static const uint32_t header_off[3] = { 0x000, 0x400, 0x600 }, data_off[3] = { 0x800, 0x900, 0xa00 };
	uint32_t count[3] = { 0, 0, 0 }, aux[3] = { 0, 0, 0 };

	memset(db_mem, 0, sizeof(db_mem));
	put32(0, 1);                            /* version */
	put32(4, 0x0c0330db);                   /* magic */
	for (unsigned i = 0; i < sizeof(db_list) / sizeof(db_list[0]); i++) {
		unsigned s = db_list[i].slave - 3;
		uint32_t e = 144 + header_off[s] + 24 * count[s];

		memcpy(db_mem + e, db_list[i].name, strlen(db_list[i].name) < 8 ? strlen(db_list[i].name) : 8);
		put32(e + 16, db_list[i].addr);
		put16(e + 20, (uint16_t)(2 * db_list[i].nlevels));
		put16(e + 22, (uint16_t)aux[s]);
		for (unsigned l = 0; l < db_list[i].nlevels; l++) {
			put16(144 + data_off[s] + aux[s] + 2 * l, db_list[i].levels[l]);
		}
		aux[s] += (2 * db_list[i].nlevels + 3) & ~3u;
		count[s]++;
	}
	for (unsigned s = 0; s < 3; s++) {
		put16(8 + 16 * s, (uint16_t)(3 + s));
		put16(8 + 16 * s + 2, (uint16_t)header_off[s]);
		put16(8 + 16 * s + 4, (uint16_t)data_off[s]);
		put16(8 + 16 * s + 6, (uint16_t)count[s]);
	}
}

/* ---- the phone at the start, and helpers ---------------------------------------------------------------------------- */

static void
fixture(const char *args)
{
	boot_args = args;
	memset(rsc_mem, 0, sizeof(rsc_mem));
	w32(0x0, 0x20000);                      /* id (major 2), solver, config: as logs/000016-comp1.log:567 */
	w32(0x4, 0x4010100);
	w32(0xc, 0x800c8104);
	for (unsigned t = 0; t < 8; t++) {
		w32(TCSR(t, R_STATUS), 1);      /* idle */
	}
	fake_io_region(RSC_PA, rsc_mem, sizeof(rsc_mem));
	db_build();
	fake_io_region(CMDDB_PA, db_mem, sizeof(db_mem));
	ht_interrupts = true;
}

static bool
same_bytes(const uint8_t *before, uint32_t from, uint32_t to)
{
	return memcmp(before + from, rsc_mem + from, to - from) == 0;
}

/* the votes of a usual boot, as the drivers make them (rpmh_sleep on or off alike) */
static void
usual_votes(void)
{
	CHECK(umi_rpmh_bcm_vote("MC0", 0x3fff, 0x3fff) == 0, "MC0");
	CHECK(umi_rpmh_bcm_vote("SH0", 0x3fff, 0x3fff) == 0, "SH0");
	/* (cpufreq's ddr_raise(): its own write, then the note) */
	rpmh_set(ACV, BCM(0, 8));
	umi_rpmh_sleep_note("ddr", "ACV", ACV, BCM(0, 8), NOREQ, true);
	CHECK(umi_rpmh_arc_vote("display", "mmcx.lvl", 256) == 0, "display mmcx");
	CHECK(umi_rpmh_arc_vote("camera", "mx.lvl", 256) == 0, "camera mx");
	CHECK(umi_rpmh_camera_ldo("ldoc5", 1800, true) == 0, "ldoc5");
	CHECK(umi_rpmh_camera_ldo("ldoc2", 1200, true) == 0, "ldoc2");
	CHECK(umi_rpmh_wifi_power() == 0, "wifi");
}

/* command c of TCS t: message id, address, data */
static bool
cmd_is(unsigned t, unsigned c, uint32_t msgid, uint32_t addr, uint32_t data)
{
	return r32(CMDR(t, c, R_MSGID)) == msgid && r32(CMDR(t, c, R_ADDR)) == addr && r32(CMDR(t, c, R_DATA)) == data;
}

static void
init_and_first_flush(void)
{
	umi_rpmh_sleep_init();
	CHECK(ht_ncalls == 1 && ht_calls[0].pending, "no thread call at the start");
	CHECK(ht_run_calls(fake_now_ns + 21 * NSEC_PER_SEC) == 1, "the ownership step and the first flush did not run");
}

/* ---- the scenarios ---------------------------------------------------------------------------------------------------- */

/* off (the default): every vote as before -- the last writer's -- and nothing of the sets, the table or the thread */
static void
off_votes_as_before(void)
{
	uint8_t before[sizeof(rsc_mem)];

	fixture("");
	memcpy(before, rsc_mem, sizeof(before));
	usual_votes();
	CHECK(rpmh_get(MC0) == BCM(0x3fff, 0x3fff) && rpmh_get(MMCX) == 4 && rpmh_get(MX) == 5, "MC0 %#x mmcx %u mx %u",
	    rpmh_get(MC0), rpmh_get(MMCX), rpmh_get(MX));
	CHECK(rpmh_get(LDOC5) == 1800 && rpmh_get(LDOC5 + 8) == 7 && rpmh_get(LDOC5 + 4) == 1, "ldoc5");
	CHECK(rpmh_get(0x40100u) == 1800 && rpmh_get(0x40104u) == 1, "smpa4");
	CHECK(umi_rpmh_arc_vote("camera", "mmcx.lvl", 64) == 0 && rpmh_get(MMCX) == 1,
	    "off: the camera's lower vote must replace the display's, as always (mmcx %u)", rpmh_get(MMCX));
	CHECK(same_bytes(before, SETS_FROM, SETS_TO), "TCS 2-7 written with rpmh_sleep off");
	CHECK(rh_agg_n == 0 && !rh_agg_dirty, "the table used with rpmh_sleep off (%u)", rh_agg_n);
	CHECK(umi_rpmh_sleep_vote_locked("adsp", "lcx.lvl", LCX, 6, 6) == 6 && rh_agg_n == 0, "vote_locked off");
	umi_rpmh_sleep_sent_locked(LCX, 6, true);
	umi_rpmh_sleep_init();
	CHECK(ht_ncalls == 0, "a thread call with rpmh_sleep off");
	CHECK(umi_rpmh_sleep_flush() == ENOTSUP, "flush off");
	umi_rpmh_sleep_quiesce();
	CHECK(same_bytes(before, SETS_FROM, SETS_TO), "TCS 2-7 written with rpmh_sleep off (quiesce)");
	CHECK(!logged("rpmh_sleep"), "rpmh_sleep said something while off");
	CHECK(!umi_rpmh_sleep_enabled(), "enabled while off");
}

/* rpmh_sleep=1 on a phone that is not a K40: off */
static void
not_alioth_off(void)
{
	ht_alioth = false;
	fixture("rpmh_sleep=1");
	CHECK(umi_rpmh_arc_vote("display", "mmcx.lvl", 256) == 0, "mmcx");
	CHECK(rh_agg_n == 0, "the table used on another phone");
	umi_rpmh_sleep_init();
	CHECK(ht_ncalls == 0 && logged("rpmh_sleep=1: not a Redmi K40"), "init on another phone");
}

/* on: the ACTIVE vote is the highest of the clients' (a lower one no longer replaces a higher) */
static void
on_highest_of_the_clients(void)
{
	fixture("rpmh_sleep=1");
	CHECK(umi_rpmh_sleep_enabled(), "not on");
	CHECK(umi_rpmh_arc_vote("camera", "mmcx.lvl", 256) == 0 && rpmh_get(MMCX) == 4, "camera mmcx %u", rpmh_get(MMCX));
	CHECK(umi_rpmh_arc_vote("display", "mmcx.lvl", 64) == 0 && rpmh_get(MMCX) == 4,
	    "the display's lower vote replaced the camera's (mmcx %u)", rpmh_get(MMCX));
	/* the DSPs' rails (hakios.adsp.c / hakios.slpi.c rails(), under hakios_rsc_lock) */
	CHECK(umi_rpmh_sleep_vote_locked("adsp", "lcx.lvl", LCX, 6, 6) == 6, "adsp 6");
	umi_rpmh_sleep_sent_locked(LCX, 6, true);
	CHECK(umi_rpmh_sleep_vote_locked("slpi", "lcx.lvl", LCX, 6, 6) == 6, "slpi 6");
	umi_rpmh_sleep_sent_locked(LCX, 6, true);
	CHECK(umi_rpmh_sleep_vote_locked("adsp", "lcx.lvl", LCX, 0, 0) == 6, "the audio DSP gave the rails back under the sensor DSP");
	CHECK(umi_rpmh_sleep_vote_locked("slpi", "lcx.lvl", LCX, 0, 0) == 0, "both gave them back: not 0");
	/* a BCM: x and y each the highest */
	CHECK(umi_rpmh_sleep_vote_locked("bus", "SN12", SN12, BCM(100, 5), NOREQ) == BCM(100, 5), "bus");
	CHECK(umi_rpmh_sleep_vote_locked("own", "SN12", SN12, BCM(3, 200), NOREQ) == BCM(100, 200), "x and y each: %#x",
	    umi_rpmh_sleep_vote_locked("own", "SN12", SN12, BCM(3, 200), NOREQ));
	CHECK(fake_locks_held == 0, "a lock kept: %d", fake_locks_held);
}

/* on: "ddr" is one client -- the screen-off vote still lowers MC0 (cpufreq's and the display's votes replace each other) */
static void
ddr_client_replaces_itself(void)
{
	fixture("rpmh_sleep=1");
	CHECK(umi_rpmh_bcm_vote("MC0", 0x3fff, 0x3fff) == 0 && rpmh_get(MC0) == BCM(0x3fff, 0x3fff), "MC0 up");
	CHECK(umi_rpmh_bcm_vote("MC0", 1024, 1024) == 0 && rpmh_get(MC0) == BCM(1024, 1024),
	    "the screen-off vote did not lower MC0: %#x", rpmh_get(MC0));
}

/*
 * The sets after the usual votes: the sleep set (TCS 2) the buses first, then the regulators, the rails last, no
 * response asked; the wake set (TCS 5) the other way round, a response asked, the BCMs waited for; only what differs
 * asleep (not the display's mmcx, not ldoc2, not the Wi-Fi rails); every WAKE value the ACTIVE vote in force; nothing
 * triggered, TCS 0-1 and the interrupt registers untouched.
 */
static void
flush_writes_the_sets(void)
{
	uint8_t before[sizeof(rsc_mem)];
	unsigned sent;

	fixture("rpmh_sleep=1");
	usual_votes();
	memcpy(before, rsc_mem, sizeof(before));
	sent = transactions;
	init_and_first_flush();
	CHECK(rh_last.error == 0, "flush error %d: %s", rh_last.error, rh_last.what ? rh_last.what : "");
	CHECK(transactions == sent, "an ACTIVE vote went out at the flush (ownership: nothing new is known)");
	CHECK(same_bytes(before, 0, SETS_FROM), "TCS 0-1 or the interrupt registers written by the flush");
	CHECK(r32(TCSR(2, R_ENABLE)) == 0x1f && r32(TCSR(3, R_ENABLE)) == 0 && r32(TCSR(4, R_ENABLE)) == 0,
	    "sleep enable %#x %#x %#x", r32(TCSR(2, R_ENABLE)), r32(TCSR(3, R_ENABLE)), r32(TCSR(4, R_ENABLE)));
	CHECK(cmd_is(2, 0, 0x10008, MC0, NOREQ) && cmd_is(2, 1, 0x10008, SH0, NOREQ) && cmd_is(2, 2, 0x10008, ACV, NOREQ),
	    "the sleep set's BCMs");
	CHECK(cmd_is(2, 3, 0x10008, LDOC5 + 4, 0), "ldoc5 off asleep: %#x %#x %#x", r32(CMDR(2, 3, R_MSGID)),
	    r32(CMDR(2, 3, R_ADDR)), r32(CMDR(2, 3, R_DATA)));
	CHECK(cmd_is(2, 4, 0x10008, MX, 1), "mx at retention asleep (level 1)");
	CHECK(r32(TCSR(5, R_ENABLE)) == 0x1f && r32(TCSR(6, R_ENABLE)) == 0 && r32(TCSR(7, R_ENABLE)) == 0,
	    "wake enable %#x", r32(TCSR(5, R_ENABLE)));
	CHECK(cmd_is(5, 0, 0x10108, MX, 5) && cmd_is(5, 1, 0x10108, LDOC5 + 4, 1) &&
	    cmd_is(5, 2, 0x10108, MC0, BCM(0x3fff, 0x3fff)) && cmd_is(5, 3, 0x10108, SH0, BCM(0x3fff, 0x3fff)) &&
	    cmd_is(5, 4, 0x10108, ACV, BCM(0, 8)), "the wake set");
	CHECK(r32(TCSR(5, R_WAIT)) == 0x1c && r32(TCSR(2, R_WAIT)) == 0, "wait: wake %#x (the BCMs), sleep %#x",
	    r32(TCSR(5, R_WAIT)), r32(TCSR(2, R_WAIT)));
	for (unsigned t = 2; t < 8; t++) {
		CHECK(r32(TCSR(t, R_CONTROL)) == 0, "TCS %u control %#x", t, r32(TCSR(t, R_CONTROL)));
	}
	for (unsigned c = 0; c < 5; c++) {
		CHECK(rpmh_get(r32(CMDR(5, c, R_ADDR))) == r32(CMDR(5, c, R_DATA)), "WAKE %#x = %#x, but the vote in force is %#x",
		    r32(CMDR(5, c, R_ADDR)), r32(CMDR(5, c, R_DATA)), rpmh_get(r32(CMDR(5, c, R_ADDR))));
	}
	CHECK(rh_last.same == 18 && rh_last.unpaired == 0 && rh_last.unsent == 0, "left out: %u same, %u unpaired, %u unsent",
	    rh_last.same, rh_last.unpaired, rh_last.unsent);
	CHECK(logged("rpmh_sleep: flush 1 (the first, after the ownership step): the sleep set 5 commands"), "the flush's line");
	CHECK(logged("rpmh_sleep: sleep: MC0=none SH0=none ACV=none ldoc5.en=0 mx.lvl=1"), "the sleep set's line");
	CHECK(logged("rpmh_sleep: wake: mx.lvl=5 ldoc5.en=1 MC0=16383/16383 SH0=16383/16383 ACV=0/8"), "the wake set's line");
	CHECK(logged("rpmh_sleep: ownership: xo.lvl (0x30020) left out") && logged("ownership: ACV (0x5000c) ours already"),
	    "the ownership lines");
	CHECK(fake_locks_held == 0 && rh_lock == 0, "a lock kept");

	/* the screen goes off: MC0/SH0 lowered, the flush a second later has the new WAKE values */
	CHECK(umi_rpmh_bcm_vote("MC0", 1024, 1024) == 0 && umi_rpmh_bcm_vote("SH0", 1024, 1024) == 0, "screen off");
	CHECK(ht_calls[0].pending, "no flush scheduled after a vote");
	CHECK(ht_run_calls(fake_now_ns + 2 * NSEC_PER_SEC) == 1 && rh_last.error == 0, "the second flush");
	CHECK(cmd_is(5, 2, 0x10108, MC0, BCM(1024, 1024)) && cmd_is(5, 3, 0x10108, SH0, BCM(1024, 1024)),
	    "the wake set's MC0 %#x", r32(CMDR(5, 2, R_DATA)));
	CHECK(cmd_is(2, 0, 0x10008, MC0, NOREQ), "the sleep set's MC0");
	/* nothing changed: nothing scheduled, and an S2 flush returns at once without writing */
	memcpy(before, rsc_mem, sizeof(before));
	CHECK(umi_rpmh_bcm_vote("MC0", 1024, 1024) == 0, "the same vote again");
	CHECK(!ht_calls[0].pending, "a flush scheduled for a vote that changed nothing");
	ht_interrupts = false;
	CHECK(umi_rpmh_sleep_flush() == 0 && same_bytes(before, SETS_FROM, SETS_TO), "an unchanged S2 flush wrote");
}

/* every refusal writes nothing: rh_lock or hakios_rsc_lock held, an ACTIVE TCS busy, a set's TCS not idle, poisoned */
static void
flush_refusals_write_nothing(void)
{
	uint8_t before[sizeof(rsc_mem)];

	fixture("rpmh_sleep=1");
	usual_votes();
	memcpy(before, rsc_mem, sizeof(before));
	ht_interrupts = false;                  /* (the S2 caller's way: interrupts off, nothing waited for) */
	rh_lock = 1;
	CHECK(umi_rpmh_sleep_flush() == EBUSY, "rh_lock held");
	rh_lock = 0;
	ht_rsc_busy = true;
	CHECK(umi_rpmh_sleep_flush() == EBUSY && rh_lock == 0, "hakios_rsc_lock held");
	ht_rsc_busy = false;
	w32(TCSR(1, R_STATUS), 0);
	CHECK(umi_rpmh_sleep_flush() == EBUSY, "an ACTIVE TCS busy");
	w32(TCSR(1, R_STATUS), 1);
	w32(TCSR(6, R_STATUS), 0);
	CHECK(umi_rpmh_sleep_flush() == EBUSY && rh_last.busy_tcs == 6, "a wake TCS not idle (TCS %u)", rh_last.busy_tcs);
	w32(TCSR(6, R_STATUS), 1);
	rh_poisoned = true;
	CHECK(umi_rpmh_sleep_flush() == EIO, "poisoned");
	rh_poisoned = false;
	CHECK(same_bytes(before, 0, sizeof(rsc_mem)), "a refused flush wrote");
	CHECK(fake_locks_held == 0 && rh_lock == 0, "a lock kept");
	CHECK(!logged("rpmh_sleep: flush"), "a flush with interrupts off said something");
	CHECK(umi_rpmh_sleep_flush() == 0 && r32(TCSR(2, R_ENABLE)) == 0x1f, "then it goes: %d", rh_last.error);
}

/* unpaired (a value missing) and unsent (the ACTIVE vote did not go through) commands are left out; the rest written */
static void
unpaired_and_unsent_left_out(void)
{
	fixture("rpmh_sleep=1");
	usual_votes();
	CHECK(umi_rpmh_sleep_vote_locked("adsp", "lcx.lvl", LCX, 6, RH_UNSET) == 6, "lcx");
	umi_rpmh_sleep_sent_locked(LCX, 6, true);
	/* no ACTIVE TCS free: SN12's vote is refused, so its WAKE value is not the one in force */
	w32(TCSR(0, R_WAIT), 3);
	w32(TCSR(1, R_WAIT), 3);
	CHECK(umi_rpmh_bcm_vote("SN12", 0x3fff, 0x3fff) == EBUSY, "SN12 went out");
	w32(TCSR(0, R_WAIT), 0);
	w32(TCSR(1, R_WAIT), 0);
	umi_rpmh_sleep_note("ddr", "SH0", SH0, BCM(5, 5), NOREQ, false);       /* (cpufreq's own write that failed) */
	ht_interrupts = false;
	CHECK(umi_rpmh_sleep_flush() == 0, "flush %d", rh_last.error);
	CHECK(rh_last.unpaired == 1 && rh_last.unsent == 2, "unpaired %u unsent %u", rh_last.unpaired, rh_last.unsent);
	for (unsigned t = 2; t < 8; t++) {
		for (unsigned c = 0; c < 16; c++) {
			uint32_t a = r32(CMDR(t, c, R_ADDR));

			CHECK(a != LCX && a != SN12 && a != SH0, "TCS %u command %u: %#x written", t, c, a);
		}
	}
	/* (sleep: MC0 ACV ldoc5.en mx.lvl; wake: mx.lvl ldoc5.en MC0 ACV) */
	CHECK(cmd_is(2, 0, 0x10008, MC0, NOREQ) && cmd_is(5, 2, 0x10108, MC0, BCM(0x3fff, 0x3fff)) &&
	    cmd_is(5, 3, 0x10108, ACV, BCM(0, 8)) && r32(TCSR(5, R_ENABLE)) == 0xf, "MC0 and ACV still in the sets");
}

/* the sets' TCSes as the boot chain may leave them, in AMC mode: the mode (and the trigger) cleared, trigger first */
static void
inherited_amc_cleared(void)
{
	fixture("rpmh_sleep=1");
	usual_votes();
	w32(TCSR(3, R_CONTROL), AMC | TRIGGER);
	w32(TCSR(6, R_CONTROL), AMC);
	ht_interrupts = false;
	CHECK(umi_rpmh_sleep_flush() == 0, "flush %d", rh_last.error);
	CHECK(r32(TCSR(3, R_CONTROL)) == 0 && r32(TCSR(6, R_CONTROL)) == 0, "control %#x %#x", r32(TCSR(3, R_CONTROL)),
	    r32(TCSR(6, R_CONTROL)));
	CHECK(rh_last.control[1] == (AMC | TRIGGER) && rh_last.control[4] == AMC, "as found %#x %#x", rh_last.control[1],
	    rh_last.control[4]);
}

/* the way back to the loader: TCS 2-7 emptied (enable, wait, every command), TCS 0-1 untouched; once */
static void
quiesce_clears_the_sets(void)
{
	uint8_t before[sizeof(rsc_mem)];

	fixture("rpmh_sleep=1");
	usual_votes();
	init_and_first_flush();
	CHECK(r32(TCSR(2, R_ENABLE)) != 0, "nothing written");
	memcpy(before, rsc_mem, sizeof(before));
	ht_interrupts = false;
	umi_rpmh_sleep_quiesce();
	CHECK(same_bytes(before, 0, SETS_FROM), "TCS 0-1 written by the quiesce");
	for (unsigned t = 2; t < 8; t++) {
		CHECK(r32(TCSR(t, R_ENABLE)) == 0 && r32(TCSR(t, R_WAIT)) == 0, "TCS %u enable %#x", t, r32(TCSR(t, R_ENABLE)));
		for (unsigned c = 0; c < 16; c++) {
			CHECK(r32(CMDR(t, c, R_MSGID)) == 0 && r32(CMDR(t, c, R_ADDR)) == 0 && r32(CMDR(t, c, R_DATA)) == 0,
			    "TCS %u command %u left", t, c);
		}
	}
	CHECK(log_count("rpmh_sleep: the sleep and wake sets cleared for the loader (TCS 2-7 enable 0)") == 1, "the line");
	umi_rpmh_sleep_quiesce();
	CHECK(log_count("cleared for the loader") == 1, "a second quiesce did it again");
	CHECK(fake_locks_held == 0, "a lock taken on the way back");
}

/* the ownership step votes only what is known: ACV (0/8) when nothing of ours voted it; everything else left out */
static void
ownership_votes_only_what_is_known(void)
{
	fixture("rpmh_sleep=1");
	CHECK(umi_rpmh_arc_vote("display", "mmcx.lvl", 256) == 0, "mmcx");
	init_and_first_flush();
	CHECK(rpmh_get(ACV) == BCM(0, 8), "ACV not owned: %#x", rpmh_get(ACV));
	CHECK(logged("rpmh_sleep: ownership: ACV (0x5000c) no vote of ours yet: owned with 0x60000008 (asleep 0x40000000): error 0"),
	    "the ACV line");
	CHECK(rpmh_get(XO) == 0xdead && rpmh_get(CX) == 0xdead && rpmh_get(MX) == 0xdead && rpmh_get(MC0) == 0xdead &&
	    rpmh_get(SH0) == 0xdead, "a level guessed");
	CHECK(logged("ownership: cx.lvl (0x30000) left out") && logged("ownership: MC0 (0x50000) left out") &&
	    logged("ownership: mmcx.lvl (0x30080) ours already: display=4>4"), "the lines");
	CHECK(cmd_is(2, 0, 0x10008, ACV, NOREQ) && cmd_is(5, 0, 0x10108, ACV, BCM(0, 8)), "ACV in the sets");
}

/* a vote the table cannot take: no set is written any more (WAKE = ACTIVE could not be vouched for) */
static void
table_full_refuses(void)
{
	uint8_t before[sizeof(rsc_mem)];

	fixture("rpmh_sleep=1");
	memcpy(before, rsc_mem, sizeof(before));
	for (uint32_t i = 0; i <= RH_AGG_MAX; i++) {
		(void)umi_rpmh_sleep_vote_locked("bus", "SN12", 0x50100u + 4 * i, BCM(1, 1), NOREQ);
	}
	CHECK(rh_agg_lost, "the table took %u", RH_AGG_MAX + 1);
	rh_tcs = ml_io_map(RSC_PA + 0xd00, 0x3000);     /* (mapped, as by any earlier vote) */
	rh_ncpt = 16;
	ht_interrupts = false;
	CHECK(umi_rpmh_sleep_flush() == ENOSPC && same_bytes(before, 0, sizeof(rsc_mem)), "flush %d", rh_last.error);
}

/* kern.hakios.rpmh_sleep: the table and TCS 2-7 as read now */
static void
sysctl_readback(void)
{
	static char text[16 * 1024];
	struct sysctl_req req = { text, sizeof(text), 0, NULL, 0 };

	fixture("rpmh_sleep=1");
	usual_votes();
	init_and_first_flush();
	CHECK(rh_sleep_sysctl(NULL, NULL, 0, &req) == 0, "sysctl");
	CHECK(strstr(text, "rpmh_sleep=1: 23 commands in the table; the ownership step done; 1 flushes") != NULL, "head: %.120s",
	    text);
	CHECK(strstr(text, "ddr=16383/16383>none | awake 16383/16383, asleep none; sent 16383/16383 (done): in the sets") != NULL,
	    "MC0's line");
	CHECK(strstr(text, "display=4>4 | awake 4, asleep 4; sent 4 (done): the same asleep") != NULL, "mmcx's line");
	CHECK(strstr(text, "TCS 2 (sleep): status 0x1 control 0 enable 0x1f wait 0: MC0=none(0x10008) SH0=none(0x10008)") != NULL,
	    "TCS 2's line");
	CHECK(strstr(text, "TCS 5 (wake): status 0x1 control 0 enable 0x1f wait 0x1c: mx.lvl=5(0x10108)") != NULL, "TCS 5's line");
	fake_log_clear();
	boot_args = "";
	rh_sleep_state = 0;
	memset(text, 0, sizeof(text));
	CHECK(rh_sleep_sysctl(NULL, NULL, 0, &req) == 0 && strstr(text, "rpmh_sleep is off") != NULL, "off: %.80s", text);
}

static const struct fake_scenario scenarios[] = {
	{ "off_votes_as_before", off_votes_as_before },
	{ "not_alioth_off", not_alioth_off },
	{ "on_highest_of_the_clients", on_highest_of_the_clients },
	{ "ddr_client_replaces_itself", ddr_client_replaces_itself },
	{ "flush_writes_the_sets", flush_writes_the_sets },
	{ "flush_refusals_write_nothing", flush_refusals_write_nothing },
	{ "unpaired_and_unsent_left_out", unpaired_and_unsent_left_out },
	{ "inherited_amc_cleared", inherited_amc_cleared },
	{ "quiesce_clears_the_sets", quiesce_clears_the_sets },
	{ "ownership_votes_only_what_is_known", ownership_votes_only_what_is_known },
	{ "table_full_refuses", table_full_refuses },
	{ "sysctl_readback", sysctl_readback },
};
FAKE_MAIN(scenarios)
