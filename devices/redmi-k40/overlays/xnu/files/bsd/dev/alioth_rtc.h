/*
 * K40 PM8150 RTC_RW. This is a counter, not a date. Leave the counter,
 * control, alarm and arbiter configuration alone. As on the 27 port, only
 * issue observer READ commands under the existing PMIC lock. The one
 * snapshot is independent of battery polling. Sysctl reads never touch SPMI.
 */
#ifndef ALIOTH_RTC_H
#define ALIOTH_RTC_H

#define ALIOTH_RTC_PPID 0x060u  /* slave 0, registers 0x6000..0x60ff */
#define ALIOTH_RTC_DATA 0x48

/* Same always-running counter as the K40 platform clock in syssleep.
 * mach_absolute_time stops in system sleep. Wall time can also be set by hand. */
extern uint64_t ml_get_hwclock(void);

/* The gauge thread and process 1 start after this one synchronous probe.
 * Keep its outcome even when late wall-clock or tick validation fails.
 * printf alone loses these early messages on a long boot. */
extern void hakios_tl(const char *, ...) __printflike(1, 2);
static int rtc_state;
SYSCTL_INT(_kern_hakios, OID_AUTO, rtc_state, CTLFLAG_RD | CTLFLAG_LOCKED, &rtc_state, 0,
    "boot RTC sample: 0 skipped, 1 no unique channel, 2 no count, 3 sampled");

static bool rtc_zero_seen;
static uint32_t rtc_boot_count;
static uint64_t rtc_boot_tick;

static bool
alioth_rtc_channel(uint16_t *channel)
{
	uint32_t version = batt_rd(batt_core);
	if (version < 0x50000000u || version >= 0x70000000u) return false;
	uint32_t channels = batt_rd(batt_core + BATT_ARB_CHANNELS) & 0x7ff;
	if (!channels || channels > 512) return false;

	/* Only the unambiguous RTC peripheral. Never assume an APID, change an
	 * owner or try a neighbouring channel when a transaction fails. */
	bool found = false;
	for (uint32_t n = 0; n < channels; ++n) {
		uint32_t map = batt_rd(batt_core + BATT_ARB_CHANNEL(n));
		if (((map >> 8) & 0xfffu) != ALIOTH_RTC_PPID) continue;
		if (found) return false;
		*channel = (uint16_t)n;
		found = true;
	}
	return found;
}

static bool
alioth_rtc_read(uint16_t channel, uint32_t *seconds)
{
	uint8_t kind[2], control, b[4], low;
	/* PM8150 RTC type 7 subtype 1 (RTC_RW, not the alarm). Never start
	 * a stopped clock. The four little-endian bytes are not latched.
	 * If the low byte rolled over, discard the whole sample and retry. */
	if (!batt_spmi_once(channel, 0x04, kind, 2) || kind[0] != 7 || kind[1] != 1 ||
	    !batt_spmi_once(channel, 0x46, &control, 1) || !(control & 0x80)) return false;
	for (unsigned attempt = 0; attempt < 2; ++attempt) {
		if (!batt_spmi_once(channel, ALIOTH_RTC_DATA, b, 4) ||
		    !batt_spmi_once(channel, ALIOTH_RTC_DATA, &low, 1)) return false;
		if (low < b[0]) continue;
		*seconds = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
		rtc_zero_seen = *seconds == 0;
		return *seconds != 0 && *seconds != UINT32_MAX;
	}
	return false;
}

static void
alioth_rtc_init(void)
{
	uint32_t enabled = 0, seconds;
	uint16_t channel = 0;

	/* rtc_offset=1 opts in. By default, do not even map the clock at boot. */
	if (!PE_parse_boot_argn("rtc_offset", &enabled, sizeof(enabled)) || enabled != 1) return;
	if (!hakios_board_is_alioth()) {
		hakios_tl("rtc: board not alioth, skipped state=0\n");
		return;
	}
	batt_core = ml_io_map(BATT_ARB_CORE_PHYS, BATT_ARB_CORE_SIZE);
	if (!batt_core || !alioth_rtc_channel(&channel)) {
		rtc_state = 1;
		hakios_tl("rtc: no unambiguous PM8150 channel state=%d\n", rtc_state);
		return;
	}
	batt_observer = ml_io_map(BATT_ARB_OBSERVER_PHYS, BATT_ARB_OBSERVER_SIZE);
	if (!batt_observer || !alioth_rtc_read(channel, &seconds)) {
		rtc_state = 2;
		hakios_tl("rtc: PM8150 channel %u, no running count state=%d\n", channel, rtc_state);
		return;
	}
	rtc_boot_tick = ml_get_hwclock();
	rtc_boot_count = seconds;
	rtc_state = 3;
	hakios_tl("rtc: PM8150 channel %u, %u seconds (kern.hakios.rtc_seconds) state=%d\n",
	    channel, seconds, rtc_state);
}

static int
sysctl_alioth_rtc_seconds SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint64_t now, ns;
	uint32_t seconds;

	if (rtc_zero_seen) return ERANGE; /* invalidate a saved calibration even on this boot */
	if (!rtc_boot_count) return ENXIO;
	now = ml_get_hwclock();
	if (now < rtc_boot_tick) return ENXIO;
	absolutetime_to_nanoseconds(now - rtc_boot_tick, &ns);
	if (ns / NSEC_PER_SEC >= UINT32_MAX - rtc_boot_count) return ENXIO;
	seconds = rtc_boot_count + (uint32_t)(ns / NSEC_PER_SEC);
	return SYSCTL_OUT(req, &seconds, sizeof(seconds));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, rtc_seconds, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_alioth_rtc_seconds, "IU", "seconds on the PM8150 counter, not calendar time");
#endif
