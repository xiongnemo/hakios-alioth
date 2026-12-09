/* SPDX-License-Identifier: BSD-2-Clause
 *
 * The call's sound (Phase C), the sound's side: the modem's voice mailbox and the playback port handed to a call.
 *
 * Included at the end of hakios.sound.c (it uses that file's SMMU context, AFE commands, amplifiers and logging).
 * The voice worker (umi_voice_audio_control.inc, in the baseband bridge) is the only caller of everything here, one
 * call at a time; nothing here runs unless boot-arg voice_audio=N (N >= 1) is set and a call is in CONVERSATION.
 *
 * Stage 1 of 2026-12-03 (Antigravity) allocated the mailbox here, sent VSS_IPKTEXG_CMD_SET_MAILBOX_MEMORY_CONFIG from
 * this file and read the mailbox from the feeder. Phase C stage 2 changes three things:
 *   - the DSP's page-table entries were kvtophys() of the allocator's (possibly write-combined I/O) view: now the
 *     allocator's own physical address (hakios_audio_dsp_mailbox(), hakios.sound.c) -- a robustness change;
 *   - the command went to MVM port 0x103 (dest_port): voice_mhi.c sends it to port 0, from port 0x103 -- and the
 *     answer was never seen (the APR reply now goes through umi_voice_audio_apr.inc in hakios.adsp.c);
 *   - it was started from period_write(), i.e. only while the feeder runs: now from the voice worker at a call's start.
 * The AP never reads or writes the live mailbox (vendor voice_mhi.c does not either): no PCM ABI is assumed.
 *
 * Ported from the Mi 10 (umi) port's umi_voice_audio_route.inc / _memory.inc (xm6661885/hakios-xnu-kernel-umi-fixes,
 * BSD-2-Clause), adapted to the Redmi K40: both CS35L41 amplifiers sit on the one TERT_MI2S_RX port 0x1004 (@40 the
 * earpiece "RCV" in slot 0, @41 the loudspeaker in slot 1), so the receiver route is the same port with the
 * loudspeaker amplifier muted -- no WCD938x EAR path as on the Mi 10.
 */
#include "umi_voice_audio.h"

/* ---- the mailbox ------------------------------------------------------------------------------------------ */

/*
 * The mailbox, mapped for the modem (its SMMU window, from alioth_mdm.c's allocator) and for the DSP (the audio
 * context, at MAILBOX_ADDRESS): its two addresses. Pinned until reboot, as the Mi 10's: VSS_IPKTEXG has no "unset",
 * and the DSP may hold on to it after the command. 0, or an error number.
 */
int
umi_voice_audio_memory_alioth(uint64_t *adsp, uint64_t *pcie)
{
	static bool pinned;
	static uint64_t dsp_address, pcie_address;
	uintptr_t memory = 0;
	uint32_t bytes = 0;

	if (adsp == NULL || pcie == NULL) {
		return EINVAL;
	}
	if (!pinned) {
		if (!running || taken_down) {
			return ENXIO;           /* (no sound run: no audio context to map it into) */
		}
		if (!hakios_audio_dsp_mailbox(&memory, &dsp_address, &pcie_address, &bytes) || bytes != UVA_MAILBOX_BYTES) {
			return ENOMEM;
		}
		pinned = true;          /* (shared_get(2) is never given back: the DSP keeps the addresses) */
	}
	*adsp = dsp_address;
	*pcie = pcie_address;
	return 0;
}

/* ---- the playback port and the amplifiers ---------------------------------------------------------------- */

static bool uva_media_suspended, uva_mic_claim, uva_output_on;

/*
 * The call takes the port from iOS's sound: the feeder and the watcher park (the amplifiers are stopped), the
 * stream and the device path are closed (ASM/ADM), the AFE port 0x1004 is kept running -- the call's vocproc plays
 * into it. Then the microphone (hakios.mic.c), without its own stream: CVP reads TX_CDC_DMA_TX_3 itself. A failed
 * microphone is not fatal (boot-arg voice_mic=0 skips it): the call is heard, the other side hears nothing.
 */
int
umi_voice_route_take(void)
{
	uint32_t mic = 1;

	if (!umi_profile || !running || taken_down || level != 4) {
		say("voice-audio: owner media->voice rc=%d (no sound=4 run with the K40/UMI profile)\n", ENXIO);
		return ENXIO;
	}
	__atomic_store_n(&voice_claimed, true, __ATOMIC_RELEASE);
	uva_media_suspended = true;     /* (from here on, release gives the claim back) */
	thread_wakeup((event_t)&watcher_kick);  /* (sound_idle: the watcher may be napping) */
	thread_wakeup((event_t)&returned);      /* (sound_feed_wait: the feeder may be waiting) */
	for (unsigned ms = 0; ms < 3000; ms++) {
		if ((!feeder_runs || __atomic_load_n(&voice_feeder_parked, __ATOMIC_ACQUIRE)) &&
		    (!watcher_runs || __atomic_load_n(&voice_watcher_parked, __ATOMIC_ACQUIRE))) {
			break;
		}
		if (ms == 2999) {
			say("voice-audio: owner media->voice rc=%d (the feeder or the watcher did not park)\n", ETIMEDOUT);
			return ETIMEDOUT;
		}
		sleep_ms(1);
	}
	lck_mtx_lock(&sound_lock);
	stream_off();
	lck_mtx_unlock(&sound_lock);
	PE_parse_boot_argn("voice_mic", &mic, sizeof(mic));
	if (mic != 0) {
		int error = umi_voice_mic_take();

		uva_mic_claim = true;   /* (even partial: release undoes what was done) */
		if (error != 0) {
			say("voice-audio: mic rc=%d: the call goes on without the microphone (downlink only)\n", error);
			if (umi_voice_mic_release() == 0) {
				uva_mic_claim = false;
			}
		} else {
			say("voice-audio: mic rc=0 (TX_CDC_DMA_TX_3 0xb037 running for the call)\n");
		}
	} else {
		say("voice-audio: mic skipped (voice_mic=0): downlink only\n");
	}
	say("voice-audio: owner media->voice rc=0\n");
	return 0;
}

bool
umi_voice_route_mic(void)
{
	return uva_mic_claim;
}

/*
 * The port running (started again if iOS's sound had not), the amplifiers on, at `percent' of the call's volume:
 * never louder than voice_below (default 240 = -30 dB digital, never under 96 = -12 dB; 3d: applied as is) -- there is no guard in the
 * vocproc's path. Receiver: the loudspeaker amplifier (@41) muted, the earpiece (@40) alone; speaker: both.
 */
int
umi_voice_route_set(enum umi_voice_route route, uint32_t percent)
{
	uint32_t floor = 240, attenuation;
	int error = 0;

	if (!uva_media_suspended) {
		return EBUSY;
	}
	PE_parse_boot_argn("voice_below", &floor, sizeof(floor));
	floor = floor < 96 ? 96 : floor > 816 ? 816 : floor;
	lck_mtx_lock(&sound_lock);
	if (!port_on && !afe_on()) {
		error = EIO;
	}
	lck_mtx_unlock(&sound_lock);
	if (error == 0 && !uva_output_on) {
		uva_output_on = true;   /* (a partial set-up needs the stop too) */
		if (!speaker_start()) {
			error = EIO;
		}
	}
	/*
	 * (3d) voice_below is the call's own loudest level. It was put through sound_attenuation(), whose base is iOS
	 * sound's sound_below (240 = -30 dB): voice_below=96 still gave -30 dB (estagio3c log). Now: voice_below, plus
	 * 0.5 dB per volume point under 100, never under 96 (-12 dB), never over 816 (-102 dB).
	 */
	attenuation = floor + (100 - percent) * 4;
	if (attenuation > 816) {
		attenuation = 816;
	}
	if (percent == 0) {
		attenuation = 816;
	}
	if (error == 0 && !speaker_set_volume(attenuation, 1)) {
		error = EIO;
	}
	if (error == 0 && !umi_speaker_voice_receiver(route == UMI_VOICE_RECEIVER)) {
		error = EIO;
	}
	say("voice-audio: route=%u (%s) volume=%u attenuation=%u.%03u dB rc=%d\n", (unsigned)route,
	    route == UMI_VOICE_RECEIVER ? "earpiece amp @40 only" : "both amps", percent, attenuation / 8,
	    attenuation % 8 * 125, error);
	return error;
}

/* The two outputs share one AFE port. Reuse the already running voice session and volume. */
int
umi_voice_route_switch(enum umi_voice_route route)
{
	if (!uva_media_suspended || !uva_output_on) return EBUSY;
	return umi_speaker_voice_receiver(route == UMI_VOICE_RECEIVER) ? 0 : EIO;
}

/* Everything given back to iOS's sound: the amplifiers stopped, the microphone undone, the stream opened again. */
int
umi_voice_route_release(void)
{
	int error = 0;

	if (uva_output_on) {
		speaker_stop();
		uva_output_on = false;
	}
	if (uva_mic_claim) {
		error = umi_voice_mic_release();
		if (error != 0) {
			return error;
		}
		uva_mic_claim = false;
	}
	if (!uva_media_suspended && !__atomic_load_n(&voice_claimed, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	lck_mtx_lock(&sound_lock);
	stream_off();           /* (a partial close finished first) */
	if (!port_on && !afe_on()) {
		error = EIO;
	}
	if (error == 0 && !stream_on()) {
		error = EIO;
	}
	ring_tail = ring_head;
	last_sound_us = 0;
	sound_paused = false;
	hold_until_us = 0;
	lag_frames = 0;
	/*
	 * The claim is given back even when the stream could not be opened again: the feeder's writes then fail as
	 * they would without a call, and iOS's sound is lost until the run ends -- better than a feeder parked for good.
	 */
	uva_media_suspended = false;
	__atomic_store_n(&voice_claimed, false, __ATOMIC_RELEASE);
	lck_mtx_unlock(&sound_lock);
	say("voice-audio: owner voice->media rc=%d\n", error);
	return error;
}

int
umi_voice_route_health(void)
{
	return uva_output_on && !umi_speaker_healthy() ? EIO : 0;
}

/* ---- (3d) diagnostics: the mailbox sampled, read-only ------------------------------------------------------ */

/* The loader keeps only the beginning and end of the console. Retain aggregates from
 * the serialized worker so calls in the same boot can be compared in conversation order.
 * No dialed numbers, audio data or mailbox words are replayed. */
struct uva_call_summary {
	uint32_t id, direction, rat, samples, changes, first_nonzero, last_nonzero, last_sum;
	int route, mic;
};
#define UVA_HISTORY 8u
static struct uva_call_summary uva_history[UVA_HISTORY];
static unsigned uva_history_count;

void
umi_voice_diag_begin(uint32_t call, unsigned direction, unsigned rat)
{
	unsigned n = uva_history_count;
	uva_history[n % UVA_HISTORY] = (struct uva_call_summary){ .id = call, .direction = direction,
	    .rat = rat, .route = -1, .mic = -1 };
	__atomic_store_n(&uva_history_count, n + 1, __ATOMIC_RELEASE);
}

/* On the way back to the loader, with the other cores stopped. No locks, DSP or MMIO. */
void
umi_voice_diag_replay(void)
{
	unsigned n = __atomic_load_n(&uva_history_count, __ATOMIC_ACQUIRE);
	for (unsigned left = n < UVA_HISTORY ? n : UVA_HISTORY; left; left--) {
		unsigned i = n - left;
		const struct uva_call_summary *h = &uva_history[i % UVA_HISTORY];
		char line[180];
		snprintf(line, sizeof(line), "voice-audio: summary #%u id=%u dir=%u RAT=%u post-START route=%d mic=%d samples=%u nonzero=%u->%u checksum-changes=%u\n",
		    i + 1, h->id, h->direction, h->rat, h->route, h->mic, h->samples, h->first_nonzero, h->last_nonzero, h->changes);
		for (const char *p = line; *p; p++) loader_log_putc(*p);
	}
}

/*
 * Does anything write into the voice mailbox during a call? The AP never writes it; vendor voice_mhi.c never reads it
 * either -- this only looks: the lines are invalidated first (dc ivac: what the AP's cache holds of it is never its
 * own data), then every word is read. Logged: how many words are not zero, how many of 256 sampled words (every
 * 512 bytes) changed since the previous sample, a sum, and the first four words (packet headers, if the modem's
 * format puts them there; no more than 16 bytes are printed). Nothing is decoded.
 */
void
umi_voice_diag_mailbox(const char *when, bool started, enum umi_voice_route route)
{
	static uint32_t shadow[256];
	static bool have_shadow;
	const volatile uint32_t *words;
	uint32_t nonzero = 0, changed = 0, sum = 0;

	if (mailbox == 0) {
		say("voice-audio: diag mailbox %s: no mailbox yet\n", when);
		return;
	}
	for (vm_offset_t line = mailbox; line < mailbox + UVA_MAILBOX_BYTES; line += 64) {
		__asm__ volatile ("dc ivac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" : : : "memory");
	words = (const volatile uint32_t *)mailbox;
	for (unsigned i = 0; i < UVA_MAILBOX_BYTES / 4; i++) {
		uint32_t w = words[i];

		nonzero += w != 0;
		sum = (sum << 1 | sum >> 31) ^ w;
		if ((i & 127) == 0) {
			if (have_shadow && shadow[i >> 7] != w) {
				changed++;
			}
			shadow[i >> 7] = w;
		}
	}
	if (uva_history_count) {
		struct uva_call_summary *h = &uva_history[(uva_history_count - 1) % UVA_HISTORY];
		if (!h->samples) h->first_nonzero = nonzero;
		else if (h->last_sum != sum) h->changes++;
		h->last_nonzero = nonzero;
		h->last_sum = sum;
		h->samples++;
		if (started) { h->route = route; h->mic = umi_voice_route_mic(); }
	}
	say("voice-audio: diag mailbox %s: nonzero=%u/%u changed=%u/256%s sum=%08x head=%08x %08x %08x %08x\n", when,
	    nonzero, UVA_MAILBOX_BYTES / 4, changed, have_shadow ? "" : "(first)", sum, words[0], words[1], words[2],
	    words[3]);
	have_shadow = true;
}
