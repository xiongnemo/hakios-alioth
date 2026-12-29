/* Selector 6. Model only the measured slots, the direct queue and confirmed flips. */
#include "fakekernel.h"
#include "iokit/Kernel/MiniFBSwap.h"

static void
eligible(void)
{
	CHECK(fbw_enabled(2, 1, true, 4, 1125, 2436, 120, 120, 8241000), "K40 at the daily size");
	CHECK(fbw_enabled(2, 1, true, 3, 1080, 2400, 120, 120, 8237000), "K40 at native size");
}

static void
ineligible(void)
{
	CHECK(!fbw_enabled(0, 1, true, 4, 1125, 2436, 120, 120, 8241000), "the default must not enter mode 2");
	CHECK(!fbw_enabled(1, 1, true, 4, 1125, 2436, 120, 120, 8241000), "legacy poll");
	CHECK(!fbw_enabled(2, 0, true, 4, 1125, 2436, 120, 120, 8241000), "no async queue");
	CHECK(!fbw_enabled(2, 2, true, 4, 1125, 2436, 120, 120, 8241000), "no early guard release");
	CHECK(!fbw_enabled(2, 1, false, 4, 1125, 2436, 120, 120, 8241000), "staging");
	CHECK(!fbw_enabled(2, 1, true, 2, 1125, 2436, 120, 120, 8241000), "only two slots passed their scan test");
	CHECK(!fbw_enabled(2, 1, true, 4, 1125, 2400, 120, 120, 8241000), "wrong height");
	CHECK(!fbw_enabled(2, 1, true, 4, 1125, 2436, 60, 120, 8241000), "60 Hz panel");
	CHECK(!fbw_enabled(2, 1, true, 4, 1125, 2436, 120, 60, 8241000), "60 Hz advertised");
	CHECK(!fbw_enabled(2, 1, true, 4, 1125, 2436, 120, 120, 16480000), "slow TE");
	CHECK(!fbw_enabled(2, 1, true, 4, 1125, 2436, 120, 120, 0), "TE not measured");
}

static void
startup(void)
{
	struct fbw_flight f = {0};

	fbw_queue(&f, 101, true);
	CHECK(fbw_answer(0, &f, 101, 0x80000000u, false) == FBW_BUSY, "no retirement yet");
	CHECK(fbw_answer(0, &f, 101, 0x80000001u, false) == FBW_BUSY, "no latch yet");
	fbw_remove(&f, 101);
	CHECK(fbw_answer(101, &f, 101, 0x80000001u, false) == FBW_DONE, "first latch");
	CHECK(fbw_answer(101, &f, 101, 0x80000000u, false) == FBW_BUSY, "still scanned");
}

static void
retirement(void)
{
	struct fbw_flight f = {0};

	fbw_queue(&f, 102, true);
	CHECK(fbw_answer(101, &f, 102, FBW_NOWAIT, false) == FBW_BUSY, "queued");
	CHECK(fbw_answer(101, &f, 101, FBW_NOWAIT, false) == FBW_BUSY, "front");
	CHECK(fbw_answer(101, &f, 101, FBW_NOWAIT | FBW_SHOWN, false) == FBW_DONE, "front is shown");
	CHECK(fbw_answer(101, &f, 100, FBW_NOWAIT, false) == FBW_DONE, "third released");
	fbw_remove(&f, 102);
	CHECK(fbw_answer(102, &f, 101, FBW_NOWAIT, false) == FBW_DONE, "front retired");
}

static void
blocking(void)
{
	struct fbw_flight f = {0};

	fbw_queue(&f, 41, true);
	CHECK(fbw_answer(40, &f, 41, 1, false) == FBW_SLEEP, "wait for 41");
	fbw_remove(&f, 41);
	CHECK(fbw_answer(41, &f, 41, 1, false) == FBW_DONE, "41 on panel");
	CHECK(fbw_answer(41, &f, 41, 0, false) == FBW_SLEEP, "wait for 42");
	CHECK(fbw_answer(41, &f, 41, 0, true) == FBW_EXPIRED, "bounded wait, still not released");
	CHECK(fbw_answer(42, &f, 41, 0, true) == FBW_DONE, "latch at the deadline");
	CHECK(FBW_MS == 50, "50 ms total");
}

static void
absent(void)
{
	struct fbw_flight f = {0};

	fbw_queue(&f, 102, true);
	CHECK(fbw_answer(100, &f, 0, FBW_NOWAIT, false) == FBW_DONE, "no swap");
	CHECK(fbw_answer(100, &f, 101, FBW_NOWAIT, false) == FBW_DONE, "cancelled id in a gap");
	CHECK(fbw_answer(100, &f, 103, FBW_NOWAIT, false) == FBW_DONE, "not submitted");
	CHECK(fbw_answer(100, &f, 102, 2, false) == FBW_DONE, "unknown flags");
	CHECK(fbw_answer(0, &f, 99, FBW_NOWAIT, false) == FBW_DONE, "after a staged frame");
}

static void
wrap(void)
{
	struct fbw_flight f = {0};

	fbw_queue(&f, 1, true);
	CHECK(fbw_answer(0xffffffffu, &f, 1, FBW_NOWAIT | FBW_SHOWN, false) == FBW_BUSY, "1 is new");
	fbw_remove(&f, 1);
	CHECK(fbw_answer(1, &f, 0xffffffffu, FBW_NOWAIT, false) == FBW_DONE, "last retired");
}

static void
staged(void)
{
	struct fbw_flight f = {0};
	fbw_queue(&f, 102, false);
	CHECK(fbw_answer(101, &f, 101, FBW_NOWAIT, false) == FBW_BUSY, "staging still reads the old front");
	CHECK(fbw_answer(101, &f, 102, FBW_NOWAIT, false) == FBW_DONE, "copy itself needs no direct flip");
	fbw_queue(&f, 103, true);
	CHECK(fbw_answer(101, &f, 101, FBW_NOWAIT, false) == FBW_BUSY, "new request does not retire front");
	CHECK(fbw_answer(0, &f, 101, FBW_NOWAIT, false) == FBW_DONE, "staged latch confirmed");
	CHECK(fbw_answer(0, &f, 102, FBW_NOWAIT, false) == FBW_DONE, "staged id stays retired");
	CHECK(fbw_answer(0, &f, 103, FBW_NOWAIT, false) == FBW_BUSY, "new direct still pending");
}

static void
fallback(void)
{
	struct fbw_flight f = {0};
	fbw_queue(&f, 90, true);
	fbw_queue(&f, 92, true);
	fbw_queue(&f, 93, true);
	CHECK(fbw_has(&f, 90) && fbw_has(&f, 92) && fbw_has(&f, 93), "one early return and two queued");
	fbw_remove(&f, 90);
	CHECK(fbw_answer(89, &f, 89, FBW_NOWAIT, false) == FBW_BUSY, "direct fell back, old front held");
	CHECK(fbw_answer(89, &f, 90, FBW_NOWAIT, false) == FBW_DONE, "fallback copy");
	CHECK(fbw_has(&f, 92) && fbw_has(&f, 93), "still queued");
}

static void
direct_missed(void)
{
	struct fbw_flight f = {0};
	fbw_queue(&f, 102, true);
	fbw_queue(&f, 103, true);
	fbw_failed(&f, 102);
	CHECK(fbw_answer(101, &f, 101, 0, false) == FBW_BUSY, "old frame still protected");
	CHECK(fbw_answer(101, &f, 102, 1, false) == FBW_BUSY, "possible latch not confirmed");
	CHECK(fbw_answer(101, &f, 102, 0, false) == FBW_BUSY, "candidate cannot be reused");
	CHECK(fbw_answer(101, &f, 103, 0, false) == FBW_DONE, "later dropped frame");
	fbw_queue(&f, 104, true);
	CHECK(!fbw_has(&f, 104), "no more attempts");
	uint64_t blocked = (7ull << 32) | 11;
	CHECK(fbw_reject(blocked, 7) && fbw_reject(blocked, 11) && !fbw_reject(blocked, 8), "both possible sources");
}

static void
staged_missed(void)
{
	struct fbw_flight f = {0};
	fbw_queue(&f, 102, false);
	fbw_failed(&f, 0);
	CHECK(fbw_answer(101, &f, 101, 0, false) == FBW_BUSY, "fallback latch failed, old front held");
	CHECK(fbw_answer(101, &f, 102, 0, false) == FBW_DONE, "staged request");
	CHECK(fbw_reject(7ull << 32, 7) && !fbw_reject(7ull << 32, 0), "staged guard");
}

static void
turns(void)
{
	struct fbw_turns t = {0};
	const uint32_t sequence[] = { 1,2,1,2,0, 1,2,3,1,2,3, 1,1,1,0, 3,3,4,3,0, 4,5,5,4 };

	for (unsigned i = 0; i < sizeof(sequence) / sizeof(sequence[0]); i++) fbw_note(&t, sequence[i]);
	CHECK(t.frames == 21 && t.aba == 3 && t.abca == 4, "flips=%u aba=%u abca=%u", t.frames, t.aba, t.abca);
}

static const struct fake_scenario scenarios[] = {
	{ "eligible", eligible },
	{ "ineligible", ineligible },
	{ "startup", startup },
	{ "retirement", retirement },
	{ "blocking", blocking },
	{ "absent", absent },
	{ "wrap", wrap },
	{ "turns", turns },
	{ "staged", staged },
	{ "fallback", fallback },
	{ "direct_missed", direct_missed },
	{ "staged_missed", staged_missed },
};
FAKE_MAIN(scenarios)
