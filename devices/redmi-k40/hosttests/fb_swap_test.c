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
	/* The old done-id check returned success for both until the first retirement. */
	CHECK(fbw_answer(0, 101, 101, 0x80000000u, 0, false) == FBW_BUSY, "no retirement yet");
	CHECK(fbw_answer(0, 101, 101, 0x80000001u, 0, false) == FBW_BUSY, "no latch yet");
	CHECK(fbw_answer(101, 101, 101, 0x80000001u, 0, false) == FBW_DONE, "first latch");
	CHECK(fbw_answer(101, 101, 101, 0x80000000u, 0, false) == FBW_BUSY, "still scanned");
}

static void
retirement(void)
{
	/* When the next frame is queued, neither surface may be recycled yet. */
	CHECK(fbw_answer(101, 102, 102, FBW_NOWAIT, 0, false) == FBW_BUSY, "queued");
	CHECK(fbw_answer(101, 102, 101, FBW_NOWAIT, 0, false) == FBW_BUSY, "front");
	CHECK(fbw_answer(101, 102, 101, FBW_NOWAIT | FBW_SHOWN, 0, false) == FBW_DONE, "front is shown");
	CHECK(fbw_answer(101, 102, 100, FBW_NOWAIT, 0, false) == FBW_DONE, "third released");
	CHECK(fbw_answer(102, 102, 101, FBW_NOWAIT, 0, false) == FBW_DONE, "front retired");
}

static void
blocking(void)
{
	CHECK(fbw_answer(40, 41, 41, 1, 0, false) == FBW_SLEEP, "wait for 41");
	CHECK(fbw_answer(41, 41, 41, 1, 0, false) == FBW_DONE, "41 on panel");
	CHECK(fbw_answer(41, 42, 41, 0, 0, false) == FBW_SLEEP, "wait for 42");
	CHECK(fbw_answer(41, 42, 41, 0, 0, true) == FBW_EXPIRED, "blocking wait bounded");
	CHECK(fbw_answer(42, 42, 41, 0, 0, true) == FBW_DONE, "latch at the deadline");
	CHECK(FBW_MS == 50, "50 ms total");
}

static void
absent(void)
{
	CHECK(fbw_answer(98, 0, 98, FBW_NOWAIT, 0, false) == FBW_DONE, "staged");
	CHECK(fbw_answer(98, 99, 0, FBW_NOWAIT, 0, false) == FBW_DONE, "no swap");
	CHECK(fbw_answer(98, 99, 100, FBW_NOWAIT, 0, false) == FBW_DONE, "not submitted");
	CHECK(fbw_answer(0, 99, 90, FBW_NOWAIT, 0, false) == FBW_DONE, "old sequence");
	CHECK(fbw_answer(98, 99, 99, 2, 0, false) == FBW_DONE, "unknown flags");
	CHECK(fbw_answer(98, 99, 99, FBW_NOWAIT | FBW_SHOWN, 100001, false) == FBW_EXPIRED, "late");
	CHECK(fbw_answer(98, 99, 98, FBW_NOWAIT, 100001, false) == FBW_BUSY, "front does not age out");
}

static void
wrap(void)
{
	CHECK(fbw_answer(0xffffffffu, 1, 1, FBW_NOWAIT | FBW_SHOWN, 0, false) == FBW_BUSY, "1 is new");
	CHECK(fbw_answer(1, 2, 0xffffffffu, FBW_NOWAIT, 0, false) == FBW_DONE, "last retired");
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
};
FAKE_MAIN(scenarios)
