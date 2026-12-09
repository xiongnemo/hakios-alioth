/*
 * The phone's sound, step 3: what the audio DSP's services are told so that the speakers play.
 * The default profile is the POCO X5 Pro (redwood). With adsp_umi=1, sound=1/2 use
 * UMI's tertiary MI2S port (0x1004), SD1, 16-bit stereo at 48 kHz, without touching its
 * CS35L41 amplifiers. Nothing here happens
 * unless boot-arg sound=N asks for it, with adsp=1 (hakios.adsp.c), which starts the DSP and
 * calls hakios_sound_dsp_up() once its audio services are up.
 *
 * Under Android the speakers' sound goes from the audio server through three of the DSP's
 * services: ASM, a stream the samples are written into; ADM, the matrix that routes a stream to
 * a device path ("COPP"); and AFE, the port at the SoC's interface. The two amplifiers
 * (hakios.speaker.c) sit on the primary TDM interface, which the DSP runs: Android's
 * PRI_TDM_RX_0, AFE port 0x9000 in group 0x9100 (with 0x9002, unused). The samples themselves
 * lie in memory of ours that the DSP reads through the application processors' SMMU, as
 * stream 0x1801 (Android: qcom,msm-audio-ion, iommus <&apps_smmu 0x1801 0>, its addresses from
 * 0x10000000, and the stream's low four bits in bits 32 to 35 of every address the DSP is given:
 * qcom,smmu-sid-mask 0xf, msm_audio_ion.c).
 *
 *   sound=1  the port: the TDM pins to the interface, the interface's bit clock, the group, the
 *            port, started; whether the bit clock and the frame sync then toggle at the pins is
 *            looked at; held for sound_secs (default 3), then everything stopped and put back
 *   sound=2  ... and a stream: our memory shown to the DSP through the SMMU, a device path
 *            (ADM) to the port, an ASM stream routed to it, and a test tone -- 1 kHz at -20 dBFS,
 *            both channels -- written into it for sound_secs (at most 3); the DSP's "written"
 *            events say whether it takes the samples at 48 kHz. The amplifiers stay off.
 *   sound=3  ... and the amplifiers, with the tone playing: set up as Android's driver sets them
 *            up, started once the clock runs, faded in to sound_below eighths of a dB under
 *            Android's own level (default 160: 20 dB under, the least it may be is 0), faded
 *            out and powered down at the end. Audible.
 *   sound=4  what iOS plays (/dev/hakios-audio, hakios.audio.c), until the run ends: the port
 *            and the stream as above, kept running (silence when iOS writes nothing); the
 *            amplifiers set up once and powered down, started and faded in (the driver's quick
 *            fade) whenever a write is not silence, stopped after three seconds of silence; their
 *            level is what is set on the plug-in's volume control (ioctl HAKIOS_AUDIO_SET_VOLUME):
 *            so far under sound_below, which stays the loudest, and at 0 they stay off. (iOS sets
 *            that control only once, to the top, and applies its volume to the samples itself --
 *            see userland/src/audio_plugin.c --; at its volume 0 it writes silence, and the
 *            amplifiers stay off for that too.) On their way the samples go through the speakers'
 *            guard (hakios.guard.c), in place of the DSP's speaker protection that Android has:
 *            sound_gain eighths of a dB of gain (default and most 96, 12 dB: iOS's own processing
 *            keeps its top that far under full scale), a high-pass filter, three averages of the
 *            power at the speakers and a peak limiter. sound_guard_as=N, for a test: the guard
 *            reckons the amplifiers N eighths of a dB under Android's level (louder than they are)
 *            and holds back as it would there -- with sound_below=720 (the amplifiers at -90 dB)
 *            what it does at the loudest can be seen in the log and the recording without a sound.
 *
 * The numbers are Android's own, from the phone's live device tree (qcom,msm-dai-tdm-pri-rx and
 * its port, the pins pri_tdm_*_active), its mixer paths (the speaker: PRI_TDM_RX_0 at 48 kHz,
 * two channels, S32_LE) and its kernel (Xiaomi's hakios-s-oss, techpack/audio: asoc/lahaina.c,
 * asoc/msm-dai-q6-v2.c, dsp/q6afe.c, dsp/q6adm.c, dsp/q6asm.c):
 *   - the bit clock: the interface's internal one (clock 0x200, "PRI_TDM_IBIT"), attribute 4
 *     ("invert, couple no", msm-dai-q6-v2.c's default; the tree names none), at 48000 x 32 bits x
 *     2 slots = 3.072 MHz -- the machine driver sets that rate itself (lahaina.c, which on redwood
 *     halves its four slots to two: "Using default tdm max slot: 4" in Android's log), not the
 *     tree's 1.536 MHz
 *   - the group: ports 0x9000 and 0x9002, two 32-bit slots, mask 3, 48 kHz
 *   - the port: two channels of 32 bits at 48 kHz, linear PCM; sync mode 0, sync source 1, data
 *     out 0, inverted sync 1, data delay 1; slot mapping: channels at byte offsets 0 and 4 (slot
 *     0, the amplifier at 0x35; slot 1, the one at 0x34), MSB-aligned
 *   - the pins: GPIO 97 (bit clock) and 100 (frame sync) function mi2s0, 8 mA, no pull, output
 *     high; 98 and 99 (data in and out) function mi2s0, 8 mA, no pull (pinctrl-yupik.c: function
 *     1 for all four)
 *   - the path: ADM's device open (version 5) for playback to port 0x9000 with no processing
 *     (topology 0x10312), two channels, 24 bits, 48 kHz; the stream: ASM session 1, stream 1,
 *     opened for writing linear PCM of 16 bits, no processing (0x10c68), routed to that path
 *
 * What is started is stopped, and what is written is put back, when the time is over -- or, if
 * the DSP is to be shut down earlier (the run's end), before that (hakios_sound_dsp_down()).
 * The amplifiers are powered down on a panic's way out (hakios_sound_quiesce()).
 *
 * Message layouts: the files above, and Linux's sound/soc/qcom/qdsp6/ (q6afe.c, q6adm.c,
 * q6asm.c); the SMMU: hakios.wifi.c, which does the same for the Wi-Fi's stream.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.idle.h>
#include <sys/systm.h>
#include <sys/hakios.audio.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);

/* The SMMU's match registers and contexts are found free and taken by the Wi-Fi's start as well (hakios.wifi.c). */
extern lck_mtx_t hakios_smmu_lock;
extern void thread_set_thread_name(thread_t thread, const char *name);

static LCK_GRP_DECLARE(sound_lock_group, "hakios-sound");
static LCK_MTX_DECLARE(sound_lock, &sound_lock_group);  /* the path being set up or taken down */

static uint32_t level, seconds = 3, below = 240, pause_ms = 1000, gain = HAKIOS_GUARD_MAX_GAIN;
static uint32_t guard_as = UINT32_MAX;  /* boot-arg sound_guard_as=N: the guard reckons the amplifiers at most N under (a test) */
/* UMI uses tertiary MI2S and Cirrus protection; level 3 is a capped tone test. */
static bool umi_profile;
static uint16_t active_port = 0x9000;
/* (Phase C stage 3, hakios.voice.inc) the call owns the playback AFE port and the amplifiers: the feeder and the
 * watcher park, iOS's writes are taken and let go; set and cleared only by the voice worker */
static bool voice_claimed;
static char last_write[96] = "nothing written";

/* ---- what is said: to the loader's log as well, as it happens ---------------------------------------- */

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	return length;
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static uint64_t
now_us(void)
{
	uint64_t nanoseconds;

	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	return nanoseconds / 1000;
}

/* The time of day (UTC, as the host gave it: boot-arg epoch) and since the kernel began, for whoever listens. */
static void
say_when(const char *what)
{
	clock_sec_t secs;
	clock_usec_t usecs;
	uint64_t up = now_us();

	clock_get_calendar_microtime(&secs, &usecs);
	say("sound: %s at %02lu:%02lu:%02lu.%01u UTC (%llu.%01llu s after the kernel began)\n", what, (unsigned long)(secs / 3600 % 24),
	    (unsigned long)(secs / 60 % 60), (unsigned long)(secs % 60), (unsigned)(usecs / 100000), up / 1000000, up / 100000 % 10);
}

/* Time for the loader to note what has just been said, before something not yet seen to be harmless. */
static void
announce(const char *what)
{
	say("sound: %s\n", what);
	if (pause_ms) {
		sleep_ms(pause_ms);
	}
}

static uint32_t __attribute__((noinline))
rd(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}

static void __attribute__((noinline))
wr(vm_offset_t address, uint32_t value)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (value), "r" (address) : "memory");
}

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	value = rd(b->base + offset);
	say("sound: %s %s (%#x) = %#x\n", b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	say("sound: about to write %s %s at %#x: %#x\n", b->name, name, b->phys + offset, value);
	snprintf(last_write, sizeof(last_write), "wrote %#x to %s %s at %#x", value, b->name, name, b->phys + offset);
	wr(b->base + offset, value);
}

/* ---- the TDM pins ------------------------------------------------------------------------------------- */

static struct block tlmm = { "pin controller", 0x0f100000, 0x100000 };
#define GPIO_CFG(n)             (0x1000u * (n))         /* [1:0] pull, [5:2] function, [8:6] drive (mA / 2 - 1), [9] output */
#define GPIO_IO(n)              (0x1000u * (n) + 4)     /* bit 0 in, bit 1 out */
#define CFG_MI2S0               (1u << 2)
#define CFG_8MA                 (3u << 6)
#define CFG_OUTPUT              (1u << 9)

struct sound_pin {
	unsigned pin;
	const char *name;
	uint32_t cfg, io;               /* Android's active state */
};
static const struct sound_pin hakios_pins[] = {
	{ 97, "gpio97 (bit clock)", CFG_MI2S0 | CFG_8MA | CFG_OUTPUT, 2 },
	{ 100, "gpio100 (frame sync)", CFG_MI2S0 | CFG_8MA | CFG_OUTPUT, 2 },
	{ 98, "gpio98 (data in)", CFG_MI2S0 | CFG_8MA, 0 },
	{ 99, "gpio99 (data out)", CFG_MI2S0 | CFG_8MA, 0 },
};
/* Kona: GPIO133/135 use mux 1; GPIO137 uses mux 3 for mi2s2_data1.
 * All three are in TLMM WEST (0x0f100000), as in pinctrl-kona.c. */
static const struct sound_pin umi_pins[] = {
	{ 133, "gpio133 (MI2S2 bit clock)", (1u << 2) | CFG_8MA | CFG_OUTPUT, 2 },
	{ 135, "gpio135 (MI2S2 word select)", (1u << 2) | CFG_8MA | CFG_OUTPUT, 2 },
	{ 137, "gpio137 (MI2S2 SD1)", (3u << 2) | CFG_8MA, 0 },
};
static const struct sound_pin *tdm_pins = hakios_pins;
static unsigned pin_count = sizeof(hakios_pins) / sizeof(hakios_pins[0]);
#define TDM_PINS 4
static uint32_t found_cfg[TDM_PINS], found_io[TDM_PINS];
static bool pins_taken;

static void
pins_on(void)
{
	for (unsigned i = 0; i < pin_count; i++) {
		found_cfg[i] = get(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin));
		found_io[i] = get(&tlmm, tdm_pins[i].name, GPIO_IO(tdm_pins[i].pin));
	}
	pins_taken = true;
	for (unsigned i = 0; i < pin_count; i++) {
		put(&tlmm, tdm_pins[i].name, GPIO_IO(tdm_pins[i].pin), tdm_pins[i].io);
		put(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin), tdm_pins[i].cfg);
	}
}

static void
pins_off(void)
{
	if (!pins_taken) {
		return;
	}
	for (unsigned i = 0; i < pin_count; i++) {
		put(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin), found_cfg[i]);
		put(&tlmm, tdm_pins[i].name, GPIO_IO(tdm_pins[i].pin), found_io[i] & 2);
		get(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin));
	}
	pins_taken = false;
}

/* Whether a pin toggles: read many times as fast as it goes. */
static void
pin_activity(unsigned pin, const char *name, uint32_t *changes, uint32_t *ones)
{
	uint32_t last = rd(tlmm.base + GPIO_IO(pin)) & 1, reads = 20000;
	uint64_t began = now_us();

	*changes = *ones = 0;
	for (uint32_t i = 0; i < reads; i++) {
		uint32_t now = rd(tlmm.base + GPIO_IO(pin)) & 1;

		*changes += now != last;
		*ones += now;
		last = now;
	}
	say("sound: %s: %u changes and %u ones in %u reads (%llu us)\n", name, *changes, *ones, reads, now_us() - began);
}

/* ---- APR ------------------------------------------------------------------------------------------- */

#define APR_SVC_AFE             4
#define APR_SVC_ASM             7
#define APR_SVC_ADM             8
#define APR_BASIC_RSP_RESULT    0x000110e8u
#define APR_WAIT_MS             1000

static const char *
dsp_error(uint32_t status)
{
	static const char *const names[] = { "ok", "failed", "bad parameter", "unsupported", "version", "unexpected", "panic",
		                             "no resource", "bad handle", "already", "not ready", "pending", "busy", "aborted",
		                             "preempted", "continue", "immediate", "not implemented", "need more", "no memory",
		                             "not there" };

	return status < sizeof(names) / sizeof(names[0]) ? names[status] : "an error this does not know";
}

/*
 * One command, its answer waited for: true if the answer is the basic one with status 0, or the
 * opcode `wanted' (then in *answer).
 */
static bool
command(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint32_t length, uint32_t wanted,
    struct hakios_apr_answer *answer)
{
	struct hakios_apr_answer local;

	if (answer == NULL) {
		answer = &local;
	}
	snprintf(last_write, sizeof(last_write), "sent %s (opcode %#x)", what, opcode);
	if (!hakios_adsp_apr(service, port, 0, opcode, payload, length, APR_WAIT_MS, answer)) {
		say("sound: %s (opcode %#x to service %u, port %#x): NO ANSWER\n", what, opcode, service, port);
		return false;
	}
	if (answer->opcode == APR_BASIC_RSP_RESULT && answer->words[0] == opcode) {
		say("sound: %s: %s%s\n", what, answer->words[1] == 0 ? "done" : "REFUSED: ", answer->words[1] == 0 ? "" :
		    dsp_error(answer->words[1]));
		return answer->words[1] == 0 && wanted == 0;
	}
	if (wanted != 0 && answer->opcode == wanted) {
		return true;
	}
	say("sound: %s: an answer not expected: opcode %#x, %u bytes: %#x %#x\n", what, answer->opcode, answer->length,
	    answer->words[0], answer->words[1]);
	return false;
}

/* ---- AFE: the port ---------------------------------------------------------------------------------- */

#define AFE_PORT_CMD_DEVICE_START               0x000100e5u
#define AFE_PORT_CMD_DEVICE_STOP                0x000100e6u
#define AFE_PORT_CMD_SET_PARAM_V2               0x000100efu
#define AFE_SVC_CMD_SET_PARAM                   0x000100f3u
#define AFE_MODULE_AUDIO_DEV_INTERFACE          0x0001020cu
#define AFE_PARAM_ID_I2S_CONFIG                 0x0001020du
#define AFE_PARAM_ID_TDM_CONFIG                 0x0001029du
#define AFE_MODULE_TDM                          0x0001028au
#define AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG   0x00010297u
#define AFE_MODULE_GROUP_DEVICE                 0x00010254u
#define AFE_PARAM_ID_GROUP_DEVICE_ENABLE        0x00010256u
#define AFE_PARAM_ID_GROUP_DEVICE_TDM_CONFIG    0x0001029eu
#define AFE_MODULE_CLOCK_SET                    0x0001028fu
#define AFE_PARAM_ID_CLOCK_SET                  0x00010290u

#define PORT                    0x9000          /* PRI_TDM_RX_0 */
#define GROUP                   0x9100          /* PRI_TDM_RX */
#define GROUP_OTHER_PORT        0x9002
#define PORT_INVALID            0xffff
#define CLOCK_PRI_TDM_IBIT      0x200
#define CLOCK_INVERT_COUPLE_NO  4
#define RATE                    48000
#define SLOTS                   2
#define SLOT_BITS               32
#define PORT_BITS               32              /* the mixer path's S32_LE */

struct afe_param {
	uint32_t module, param;
	uint16_t size, reserved;
} __attribute__((packed));

struct afe_clock_set {
	uint32_t version, id, hz;
	uint16_t attribute, root;
	uint32_t enable;
} __attribute__((packed));

struct afe_group_tdm {
	uint32_t version;
	uint16_t group, reserved;
	uint16_t ports[8];
	uint32_t channels, rate, bits;
	uint16_t slots, slot_bits;
	uint32_t slot_mask;
} __attribute__((packed));

struct afe_group_enable {
	uint16_t group, enable;
} __attribute__((packed));

struct afe_tdm {
	uint32_t version, channels, rate, bits;
	uint16_t data_format, sync_mode, sync_source, slots, data_out, invert_sync, data_delay, slot_bits;
	uint32_t slot_mask;
} __attribute__((packed));

struct afe_i2s {
	uint32_t version;
	uint16_t bits, channel_mode, stereo, ws_source;
	uint32_t rate;
	uint16_t data_format, reserved;
} __attribute__((packed));

struct afe_slot_mapping {
	uint32_t version;
	uint16_t channels, bits;
	uint32_t align;
	uint16_t offsets[8];
} __attribute__((packed));

/* A parameter for the AFE as a whole (its clocks, its groups): in the packet, not in shared memory. */
static bool
afe_service_param(const char *what, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	uint32_t *head = (uint32_t *)packet;
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	head[0] = (uint32_t)sizeof(*p) + size;          /* payload size; address 0 and handle 0: in band */
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, 0, AFE_SVC_CMD_SET_PARAM, packet, 16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

/* A parameter of the port. */
static bool
afe_port_param(const char *what, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	*(uint16_t *)packet = active_port;
	*(uint16_t *)(packet + 2) = (uint16_t)(sizeof(*p) + size);
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, 0, AFE_PORT_CMD_SET_PARAM_V2, packet, 16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

static bool clock_on, group_on, port_on;

static bool
afe_clock(bool on)
{
	struct afe_clock_set clock = { 1, CLOCK_PRI_TDM_IBIT, RATE * SLOT_BITS * SLOTS, CLOCK_INVERT_COUPLE_NO, 0, on };
	if (umi_profile) {
		clock.id = 0x104; /* Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT */
		clock.hz = RATE * 16 * 2;
		clock.attribute = 1; /* COUPLE_NO, without TDM's inversion */
		return afe_service_param(on ? "UMI tertiary MI2S clock: 1.536 MHz, on" : "UMI tertiary MI2S clock, off",
		    AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
	}

	return afe_service_param(on ? "the TDM bit clock (0x200) at 3.072 MHz, on" : "the TDM bit clock, off", AFE_MODULE_CLOCK_SET,
	           AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
}

static bool
afe_on(void)
{
	struct afe_group_tdm group = {
		.version = 1, .group = GROUP, .ports = { PORT, GROUP_OTHER_PORT, PORT_INVALID, PORT_INVALID, PORT_INVALID,
		                                         PORT_INVALID, PORT_INVALID, PORT_INVALID },
		.channels = SLOTS, .rate = RATE, .bits = SLOT_BITS, .slots = SLOTS, .slot_bits = SLOT_BITS, .slot_mask = 3,
	};
	struct afe_group_enable enable = { GROUP, 1 };
	struct afe_tdm tdm = {
		.version = 1, .channels = 2, .rate = RATE, .bits = PORT_BITS, .data_format = 0, .sync_mode = 0, .sync_source = 1,
		.slots = SLOTS, .data_out = 0, .invert_sync = 1, .data_delay = 1, .slot_bits = SLOT_BITS, .slot_mask = 3,
	};
	struct afe_slot_mapping mapping = { .version = 1, .channels = 2, .bits = PORT_BITS, .align = 0,
		                            .offsets = { 0, 4, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff } };
	uint16_t start[2] = { active_port, 0 };

	if (umi_profile) {
		/* Stock UMI: TERT_MI2S_RX, SD1, stereo S16_LE, internal WS, 48 kHz. */
		struct afe_i2s i2s = { 1, 16, 2, 1, 1, RATE, 0, 0 };
		announce("UMI tertiary MI2S port 0x1004: stereo 16-bit, SD1, 48 kHz");
		if (!afe_port_param("UMI I2S configuration", AFE_MODULE_AUDIO_DEV_INTERFACE,
		    AFE_PARAM_ID_I2S_CONFIG, &i2s, sizeof(i2s))) {
			return false;
		}
		clock_on = afe_clock(true);
		if (!clock_on) {
			return false;
		}
		port_on = command("UMI port 0x1004, started", APR_SVC_AFE, 0,
		    AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0, NULL);
		return port_on;
	}

	announce("the DSP is asked for the TDM interface's bit clock, the group, the port and its start (AFE)");
	clock_on = afe_clock(true);
	if (!clock_on) {
		return false;
	}
	group_on = afe_service_param("the group 0x9100: ports 0x9000 0x9002, 2 slots of 32 bits, 48 kHz", AFE_MODULE_GROUP_DEVICE,
	    AFE_PARAM_ID_GROUP_DEVICE_TDM_CONFIG, &group, sizeof(group)) &&
	    afe_service_param("the group 0x9100, on", AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_DEVICE_ENABLE, &enable,
	    sizeof(enable));
	if (!group_on) {
		return false;
	}
	if (!afe_port_param("the port 0x9000: 2 channels of 32 bits at 48 kHz in 2 slots, sync 0 1, inverted, delay 1",
	    AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_TDM_CONFIG, &tdm, sizeof(tdm)) ||
	    !afe_port_param("the port's slots: channels at bytes 0 and 4", AFE_MODULE_TDM, AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG,
	    &mapping, sizeof(mapping))) {
		return false;
	}
	port_on = command("the port 0x9000, started", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0, NULL);
	return port_on;
}

static void
afe_off(void)
{
	uint16_t stop[2] = { active_port, 0 };
	struct afe_group_enable disable = { GROUP, 0 };

	if (port_on) {
		command(umi_profile ? "UMI port 0x1004, stopped" : "the port 0x9000, stopped", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0, NULL);
		port_on = false;
	}
	if (group_on) {
		afe_service_param("the group 0x9100, off", AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_DEVICE_ENABLE, &disable,
		    sizeof(disable));
		group_on = false;
	}
	if (clock_on) {
		afe_clock(false);
		clock_on = false;
	}
}

/* ---- the DSP's view of our memory: stream 0x1801 of the SMMU ------------------------------------------- */

static struct block apps_smmu = { "apps smmu", 0x15000000, 0x2000 };
static struct block apps_smmu_second = { "apps smmu", 0, 0x1000 };              /* the second page: a word per context */
static struct block apps_smmu_context = { "apps smmu, the audio context", 0, 0x1000 };
#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR1           0x054
#define SMMU_SMR(n)             (0x800 + 4 * (n))       /* bit 31 valid, [30:16] mask, [14:0] stream */
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))       /* [17:16] 0 translate 1 bypass 2 fault, [7:0] context */
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CBA2R_64_BIT       1
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
#define PTE_ADDRESS             0x0000fffffffff000ull
#define AUDIO_PTE               (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)       /* as hakios.wifi.c's */

#define AUDIO_STREAM            0x1801
#define AUDIO_ADDRESSES         0x10000000ull   /* dt: qcom,iommu-dma-addr-pool of qcom,msm-audio-ion */
#define AUDIO_STREAM_BITS       (1ull << 32)    /* the stream's low bits (0x1801 & 0xf), where the DSP takes them from */

#define PERIODS                 8
#define PERIOD_FRAMES           960             /* 20 ms */
#define PERIOD_BYTES            (PERIOD_FRAMES * 4)
#define BUFFER_BYTES            (PERIODS * 4096)        /* a page each */
#define MIC_BYTES               (16 * 4096)             /* the microphones' (hakios.mic.c), behind the periods */
#define SHARED_BYTES            (BUFFER_BYTES + MIC_BYTES)

static struct {
	bool found, on, passed;         /* passed: the boot chain lets the stream through untranslated */
	bool reclaimed, saved;
	uint32_t page, pages, match, context, old_smr, old_s2cr;
	uint32_t old_cbar, old_cba2r, old_sctlr, old_tcr2, old_tcr;
	uint32_t old_ttbr0_low, old_ttbr0_high, old_ttbr1_low, old_ttbr1_high, old_mair0, old_mair1;
	vm_offset_t tables;             /* three of 4K: the root, one of the second level, one of the third */
} space;
static vm_offset_t buffer;              /* BUFFER_BYTES of ours, the periods (and MIC_BYTES behind them: the microphones') */
static uint64_t buffer_address;         /* as the DSP is to know it */

/*
 * The modem's voice mailbox (hakios.voice.inc). The modem writes a call's downlink into it over PCIe and reads the
 * uplink from it; the DSP sees the same memory at MAILBOX_ADDRESS of its own view. 128 KB, as the vendor's
 * reserved-memory node has it (mailbox_region: size 0x20000, alignment 0x400000). It sits a megabyte above the
 * periods, in third-level entries of its own, so it never moves the sound's or the microphones' addresses.
 */
#define MAILBOX_BYTES           (32 * 4096)
#define MAILBOX_ADDRESS         (AUDIO_ADDRESSES + 0x100000ull)
static vm_offset_t mailbox;             /* the memory itself (the modem's allocator: one piece, physical) */
static uint64_t mailbox_physical;       /* (Phase C stage 2) its physical address, as the allocator gave it */
static uint64_t mailbox_address;        /* as the DSP is to know it */

static void
space_context_save(void)
{
	space.old_cbar = get(&apps_smmu_second, "cbar", SMMU_CBAR(space.context));
	space.old_cba2r = get(&apps_smmu_second, "cba2r", SMMU_CBA2R(space.context));
	space.old_sctlr = get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR);
	space.old_tcr2 = get(&apps_smmu_context, "tcr2", SMMU_CB_TCR2);
	space.old_tcr = get(&apps_smmu_context, "tcr", SMMU_CB_TCR);
	space.old_ttbr0_low = get(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0);
	space.old_ttbr0_high = get(&apps_smmu_context, "ttbr0, high", SMMU_CB_TTBR0 + 4);
	space.old_ttbr1_low = get(&apps_smmu_context, "ttbr1, low", SMMU_CB_TTBR1);
	space.old_ttbr1_high = get(&apps_smmu_context, "ttbr1, high", SMMU_CB_TTBR1 + 4);
	space.old_mair0 = get(&apps_smmu_context, "mair0", SMMU_CB_MAIR0);
	space.old_mair1 = get(&apps_smmu_context, "mair1", SMMU_CB_MAIR1);
	space.saved = true;
}

static void
space_context_restore(void)
{
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, 0);
	put(&apps_smmu_context, "tlbiasid", SMMU_CB_TLBIASID, space.context);
	put(&apps_smmu_context, "tlbsync", SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; rd(apps_smmu_context.base + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			say("sound: the SMMU does not finish forgetting our audio translations before restore\n");
			break;
		}
		sleep_ms(1);
	}
	put(&apps_smmu_context, "tcr2", SMMU_CB_TCR2, space.old_tcr2);
	put(&apps_smmu_context, "tcr", SMMU_CB_TCR, space.old_tcr);
	put(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0, space.old_ttbr0_low);
	put(&apps_smmu_context, "ttbr0, high", SMMU_CB_TTBR0 + 4, space.old_ttbr0_high);
	put(&apps_smmu_context, "ttbr1, low", SMMU_CB_TTBR1, space.old_ttbr1_low);
	put(&apps_smmu_context, "ttbr1, high", SMMU_CB_TTBR1 + 4, space.old_ttbr1_high);
	put(&apps_smmu_context, "mair0", SMMU_CB_MAIR0, space.old_mair0);
	put(&apps_smmu_context, "mair1", SMMU_CB_MAIR1, space.old_mair1);
	put(&apps_smmu_second, "cba2r", SMMU_CBA2R(space.context), space.old_cba2r);
	put(&apps_smmu_second, "cbar", SMMU_CBAR(space.context), space.old_cbar);
	put(&apps_smmu, "s2cr", SMMU_S2CR(space.match), space.old_s2cr);
	put(&apps_smmu, "smr", SMMU_SMR(space.match), space.old_smr);
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, space.old_sctlr);
	get(&apps_smmu, "smr", SMMU_SMR(space.match));
	get(&apps_smmu, "s2cr", SMMU_S2CR(space.match));
	get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR);
}

static bool
space_find(void)
{
	bool used[256] = { false };
	uint32_t context_users[256] = { 0 }, covered = 0, covered_match = ~0u, covered_smr = 0, covered_s2cr = 0;
	uint32_t scr0 = get(&apps_smmu, "scr0", SMMU_SCR0), idr0 = get(&apps_smmu, "idr0", SMMU_IDR0);
	uint32_t idr1 = get(&apps_smmu, "idr1", SMMU_IDR1), matches = idr0 & 0xff, contexts = idr1 & 0xff;

	if (scr0 & 1u << 3) {
		say("sound: this SMMU numbers its streams with 16 bits, which nothing here is written for\n");
		return false;
	}
	space.page = idr1 >> 31 ? 0x10000 : 0x1000;
	space.pages = 2u << (idr1 >> 28 & 7);
	if (2 * space.pages * space.page != 0x100000) {
		say("sound: the SMMU says it has 2 x %u pages of %#x bytes, not a megabyte: its contexts are not looked for\n",
		    space.pages, space.page);
		return false;
	}
	apps_smmu_second.phys = apps_smmu.phys + space.page;
	space.match = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(apps_smmu.base + SMMU_SMR(n)), s2cr = rd(apps_smmu.base + SMMU_S2CR(n));
		uint32_t stream = smr & 0x7fff, mask = smr >> 16 & 0x7fff;

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if ((s2cr >> 16 & 3) == 0) {
				context_users[s2cr & 0xff]++;
			}
			if (((stream ^ AUDIO_STREAM) & ~mask) == 0) {
				say("sound: match register %u covers the audio stream already: stream %#x mask %#x, s2cr %#x\n", n,
				    stream, mask, s2cr);
				covered++;
				covered_match = n;
				covered_smr = smr;
				covered_s2cr = s2cr;
			}
		} else if (space.match == ~0u) {
			space.match = n;
			space.old_smr = smr;
			space.old_s2cr = s2cr;
		}
	}
	if (covered) {
		uint32_t kind = covered_s2cr >> 16 & 3, context = covered_s2cr & 0xff;

		if (covered != 1) {
			say("sound: %u match registers cover the audio stream; it is ambiguous and left alone\n", covered);
			return false;
		}
		if (kind == 1) {
			space.passed = true;
			return true;
		}
		if (kind != 0 || (covered_smr & 0x7fff) != AUDIO_STREAM || (covered_smr >> 16 & 0x7fff) != 0 || context >= contexts) {
			say("sound: the existing match is not an exact translated audio stream; it is left alone\n");
			return false;
		}
		if (context_users[context] != 1) {
			say("sound: audio context %u also serves %u other translated SMMU streams; it is left alone\n", context,
			    context_users[context] - 1);
			return false;
		}
		space.match = covered_match;
		space.context = context;
		space.old_smr = covered_smr;
		space.old_s2cr = covered_s2cr;
		apps_smmu_context.phys = apps_smmu.phys + (space.pages + space.context) * space.page;
		say("sound: reclaiming the exact audio-only translated stream in match register %u and context %u; its complete state will be restored "
		    "when audio stops\n", space.match, space.context);
		space_context_save();
		space.reclaimed = true;
		space.found = true;
		return true;
	}
	for (space.context = 0; space.context < contexts && used[space.context]; space.context++) {
	}
	if (space.match == ~0u || space.context >= contexts) {
		say("sound: the SMMU has no match register or no context left\n");
		return false;
	}
	apps_smmu_context.phys = apps_smmu.phys + (space.pages + space.context) * space.page;
	say("sound: the boot chain has set nothing up for stream %#x; free: match register %u (smr %#x, s2cr %#x) and context %u, at "
	    "%#x\n", AUDIO_STREAM, space.match, space.old_smr, space.old_s2cr, space.context, apps_smmu_context.phys);
	space_context_save();
	if (space.old_sctlr & 1) {
		say("sound: CONTEXT %u IS SWITCHED ON although no stream is sent through it: it is somebody's, and is left alone\n",
		    space.context);
		return false;
	}
	space.found = true;
	return true;
}

static void
space_faults(void)
{
	uint32_t status, global;

	if (!space.on) {
		return;
	}
	status = rd(apps_smmu_context.base + SMMU_CB_FSR);
	global = rd(apps_smmu.base + SMMU_SGFSR);
	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		say("sound: the SMMU has refused the DSP nothing (context %u: fsr %#x; sgfsr 0)\n", space.context, status);
		return;
	}
	say("sound: THE SMMU HAS REFUSED A REQUEST: context %u: status %#x, address %#llx, syndrome %#x; the SMMU as a whole: status "
	    "%#x, stream %#x\n", space.context, status, (uint64_t)rd(apps_smmu_context.base + SMMU_CB_FAR + 4) << 32 |
	    rd(apps_smmu_context.base + SMMU_CB_FAR), rd(apps_smmu_context.base + SMMU_CB_FSYNR0), global,
	    rd(apps_smmu.base + SMMU_SGFSYNR1));
}

/* Our buffer behind the DSP's addresses from AUDIO_ADDRESSES on, through a context of ours. */
static bool
space_on(void)
{
	uint64_t *root, *second, *third, table_root;
	uint32_t smr = SMMU_SMR(space.match), s2cr = SMMU_S2CR(space.match), sees = 1u << 31 | AUDIO_STREAM;

	if (kmem_alloc(kernel_map, &space.tables, 3 * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	root = (uint64_t *)space.tables;
	second = (uint64_t *)(space.tables + 4096);
	third = (uint64_t *)(space.tables + 8192);
	root[AUDIO_ADDRESSES >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	second[AUDIO_ADDRESSES >> 21 & 0x1ff] = kvtophys((vm_offset_t)third) | 3;
	for (unsigned page = 0; page < SHARED_BYTES / 4096; page++) {
		third[(AUDIO_ADDRESSES >> 12 & 0x1ff) + page] = kvtophys(buffer + 4096 * page) | AUDIO_PTE;
	}
	if (mailbox != 0) {
		/* the voice mailbox's own entries, a megabyte above the periods (hakios_voice_mailbox_map) */
		for (unsigned page = 0; page < MAILBOX_BYTES / 4096; page++) {
			third[(MAILBOX_ADDRESS >> 12 & 0x1ff) + page] = (mailbox_physical + 4096 * page) | AUDIO_PTE;
		}
	}
	for (vm_offset_t line = space.tables; line < space.tables + 3 * 4096; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	table_root = kvtophys(space.tables) | (uint64_t)space.context << 48;
	say("sound: THE SMMU IS ABOUT TO BE WRITTEN: context %u gets page tables of ours (root %#llx) for the %u KB of the periods and the microphones' "
	    "at %#llx, and match register %u sends stream %#x through it\n", space.context, table_root & PTE_ADDRESS,
	    SHARED_BYTES / 1024, AUDIO_ADDRESSES, space.match, AUDIO_STREAM);
	if (pause_ms) {
		sleep_ms(pause_ms);
	}
	space.on = true;                /* even a failed setup must restore the saved stream/context */
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, 0);
	put(&apps_smmu_second, "cba2r", SMMU_CBA2R(space.context), SMMU_CBA2R_64_BIT);
	put(&apps_smmu_second, "cbar", SMMU_CBAR(space.context), SMMU_CBAR_STAGE_1);
	put(&apps_smmu_context, "tcr2", SMMU_CB_TCR2, SMMU_TCR2);
	put(&apps_smmu_context, "tcr", SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0, (uint32_t)table_root);
	put(&apps_smmu_context, "ttbr0, high", SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32));
	put(&apps_smmu_context, "ttbr1, low", SMMU_CB_TTBR1, 0);
	put(&apps_smmu_context, "ttbr1, high", SMMU_CB_TTBR1 + 4, 0);
	put(&apps_smmu_context, "mair0", SMMU_CB_MAIR0, SMMU_MAIR0);
	put(&apps_smmu_context, "mair1", SMMU_CB_MAIR1, 0);
	put(&apps_smmu_context, "fsr", SMMU_CB_FSR, SMMU_FSR_ALL);
	put(&apps_smmu_context, "tlbiasid", SMMU_CB_TLBIASID, space.context);
	put(&apps_smmu_context, "tlbsync", SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; rd(apps_smmu_context.base + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			say("sound: the SMMU does not finish forgetting old translations\n");
			return false;
		}
		sleep_ms(1);
	}
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	put(&apps_smmu, "s2cr", s2cr, space.context);
	put(&apps_smmu, "smr", smr, sees);
	if (get(&apps_smmu, "smr", smr) != sees || (get(&apps_smmu, "s2cr", s2cr) & 0x300ff) != space.context ||
	    !(get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR) & 1) ||
	    get(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0) != (uint32_t)table_root) {
		say("sound: THE SMMU DID NOT TAKE WHAT WAS WRITTEN: stream %#x is not going through context %u\n", AUDIO_STREAM,
		    space.context);
		return false;
	}
	say("sound: THE AUDIO STREAM GOES THROUGH CONTEXT %u of the SMMU, with our page tables\n", space.context);
	return true;
}

static void
space_off(void)
{
	if (!space.on) {
		return;
	}
	space_faults();
	say("sound: the audio stream and context %u of the SMMU are put back as they were found\n", space.context);
	uint32_t s2cr = rd(apps_smmu.base + SMMU_S2CR(space.match));
	s2cr = (s2cr & ~0x300ffu) | (2u << 16) | space.context;  /* fault while the old context is restored */
	put(&apps_smmu, "s2cr (block during restore)", SMMU_S2CR(space.match), s2cr);
	space_context_restore();
	space.on = false;
}

/*
 * The DSP's view of our memory is one: the sound's periods and the microphones' buffers behind them
 * (hakios.mic.c), through the same stream and context. Whoever comes first sets it up, whoever
 * leaves last takes it down. user: 0 the sound, 1 the microphones. With hakios_smmu_lock held.
 */
static uint32_t space_users;

static bool
shared_get(unsigned user)
{
	if (space_users == 0) {
		if (buffer == 0 && kmem_alloc(kernel_map, &buffer, SHARED_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			buffer = 0;
			say("sound: no memory for the DSP's buffers\n");
			return false;
		}
		if (!space.found && !space.passed && !space_find()) {
			return false;
		}
		if (!space.passed && !space.on && !space_on()) {
			space_off();
			return false;
		}
		buffer_address = space.passed ? (kvtophys(buffer) | AUDIO_STREAM_BITS) : (AUDIO_ADDRESSES | AUDIO_STREAM_BITS);
		if (space.passed) {
			for (unsigned page = 1; page < SHARED_BYTES / 4096; page++) {
				if (kvtophys(buffer + 4096 * page) != kvtophys(buffer) + 4096 * page) {
					say("sound: the DSP's buffers are not one piece of memory, and the stream is not translated\n");
					return false;
				}
			}
		}
	}
	space_users |= 1u << user;
	return true;
}

static void
shared_put(unsigned user)
{
	if (!(space_users & 1u << user)) {
		return;
	}
	space_users &= ~(1u << user);
	if (space_users == 0) {
		space_off();
	}
}

bool
hakios_audio_dsp_memory(uintptr_t *memory, uint64_t *dsp_address, uint32_t *bytes)
{
	bool ok;

	lck_mtx_lock(&hakios_smmu_lock);
	ok = shared_get(1);
	lck_mtx_unlock(&hakios_smmu_lock);
	if (ok) {
		*memory = buffer + BUFFER_BYTES;
		*dsp_address = buffer_address + BUFFER_BYTES;
		*bytes = MIC_BYTES;
	}
	return ok;
}

void
hakios_audio_dsp_memory_put(void)
{
	lck_mtx_lock(&hakios_smmu_lock);
	shared_put(1);
	lck_mtx_unlock(&hakios_smmu_lock);
}

/*
 * The modem's voice mailbox in the DSP's view (hakios.voice.inc): 128 KB at MAILBOX_ADDRESS, in entries of the
 * audio context's third-level table that nothing else uses. The memory comes from the modem's allocator, so it is
 * one piece of physical memory and the modem's SMMU maps the same piece. With hakios_smmu_lock held by this.
 */
bool
hakios_audio_dsp_mailbox(uintptr_t *memory, uint64_t *dsp_address, uint64_t *pcie_address, uint32_t *bytes)
{
	uint64_t pcie = 0, physical = 0;
	void *ours = NULL;
	bool ok;

	if (memory == NULL || dsp_address == NULL || pcie_address == NULL || bytes == NULL) {
		return false;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	ok = shared_get(2);
	if (ok && mailbox == 0) {
		if (hakios_mdm_dma_allocate(MAILBOX_BYTES, &pcie, &ours, &physical) != 0 || ours == NULL) {
			say("sound: the modem has no room for the voice mailbox\n");
			ok = false;
		} else {
			mailbox = (vm_offset_t)ours;
			/*
			 * (Phase C stage 2) `ours' may be the allocator's write-combined I/O view (ml_io_map_unmappable),
			 * whose kvtophys() is not something to count on: the allocator's own physical address is used. It is
			 * one piece (kmem_alloc_contig), so page N is physical + N * 4096.
			 */
			mailbox_physical = physical;
		}
	}
	if (ok && !space.passed) {
		uint64_t *third = (uint64_t *)(space.tables + 8192);

		if (!space.on) {
			say("sound: the voice mailbox needs the audio context, and it is not up\n");
			ok = false;
		} else {
			for (unsigned page = 0; page < MAILBOX_BYTES / 4096; page++) {
				third[(MAILBOX_ADDRESS >> 12 & 0x1ff) + page] = (mailbox_physical + 4096 * page) | AUDIO_PTE;
			}
			for (vm_offset_t line = space.tables + 8192; line < space.tables + 3 * 4096; line += 64) {
				__asm__ volatile ("dc civac, %0" : : "r" (line));
			}
			__asm__ volatile ("dsb sy");
			put(&apps_smmu_context, "tlbiasid", SMMU_CB_TLBIASID, space.context);
			put(&apps_smmu_context, "tlbsync", SMMU_CB_TLBSYNC, 1);
			for (unsigned ms = 0; rd(apps_smmu_context.base + SMMU_CB_TLBSTATUS) & 1; ms++) {
				if (ms == 100) {
					say("sound: the SMMU does not finish forgetting before the mailbox is mapped\n");
					break;
				}
				sleep_ms(1);
			}
			mailbox_address = MAILBOX_ADDRESS | AUDIO_STREAM_BITS;
		}
	} else if (ok && space.passed) {
		mailbox_address = mailbox_physical | AUDIO_STREAM_BITS;
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	if (!ok) {
		return false;
	}
	*memory = mailbox;
	*dsp_address = mailbox_address;
	*pcie_address = pcie;
	*bytes = MAILBOX_BYTES;
	say("sound: the voice mailbox is the DSP's at %#llx (%u KB, third-level entries %u to %u)\n", mailbox_address,
	    MAILBOX_BYTES / 1024, MAILBOX_ADDRESS >> 12 & 0x1ff, (MAILBOX_ADDRESS >> 12 & 0x1ff) + MAILBOX_BYTES / 4096 - 1);
	return true;
}

void
hakios_audio_dsp_mailbox_put(void)
{
	lck_mtx_lock(&hakios_smmu_lock);
	shared_put(2);
	lck_mtx_unlock(&hakios_smmu_lock);
}

/* ---- ADM and ASM: the path and the stream --------------------------------------------------------------- */

#define ADM_CMD_DEVICE_OPEN_V5                  0x00010326u
#define ADM_CMDRSP_DEVICE_OPEN_V5               0x00010329u
#define ADM_CMD_DEVICE_CLOSE_V5                 0x00010327u
#define ADM_CMD_MATRIX_MAP_ROUTINGS_V5          0x00010325u
#define ADM_PATH_PLAYBACK                       1
#define ADM_MATRIX_AUDIO_RX                     0
#define ADM_TOPOLOGY_NONE                       0x00010312u
#define ADM_BITS                                24

#define ASM_CMD_SHARED_MEM_MAP_REGIONS          0x00010d92u
#define ASM_CMDRSP_SHARED_MEM_MAP_REGIONS       0x00010d93u
#define ASM_CMD_SHARED_MEM_UNMAP_REGIONS        0x00010d94u
#define ASM_STREAM_CMD_OPEN_WRITE_V3            0x00010db3u
#define ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2        0x00010d98u
#define ASM_SESSION_CMD_RUN_V2                  0x00010daau
#define ASM_SESSION_CMD_PAUSE                   0x00010bd3u     /* (sound_pause) */
#define ASM_DATA_CMD_WRITE_V2                   0x00010dabu
#define ASM_DATA_EVENT_WRITE_DONE_V2            0x00010d99u
#define ASM_SESSION_EVENT_RX_UNDERFLOW          0x00010c17u
#define ASM_STREAM_CMD_CLOSE                    0x00010bcdu
#define ASM_TOPOLOGY_NONE                       0x00010c68u
#define ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2      0x00010da5u
#define ASM_SHMEM_4K_POOL                       3
#define SESSION                                 1
#define STREAM_PORT                             (SESSION << 8 | 1)
#define WRITE_TOKEN                             0x80000000u     /* | the period: what a write's "done" carries back */
#define PCM_CHANNEL_FL                          1
#define PCM_CHANNEL_FR                          2

static volatile bool stopping;          /* the run is ending: whatever plays stops */
static bool mapped, copp_open, stream_open;
static uint32_t map_handle, copp;
static volatile uint32_t returned;      /* the periods the DSP has said it is done with (a bit each) */
static volatile uint32_t written_done, underflows, write_errors;
/*
 * (11-23, WEEK-1121 N18) boot-arg sound_feed_wait=N (1..20 ms): sound=4's feeder looks at `returned' every 2 ms (~443
 * wakes a second on an idle phone, census 212837) for a period back every 20 ms. With N it waits on `returned' for up
 * to N ms instead, and the DSP's done (events(), on the link's thread) wakes it at once: a period is filled again as
 * soon as it is back, not up to 2 ms later. 0 / absent, the default: every 2 ms, the old way.
 */
static uint32_t feed_wait_ms;
/*
 * (2026-11-26, WEEK-1121 N36) boot-arg sound_pause=N (1..600 s; 0 / absent, the default: as before). At rest the
 * DSP takes a period of silence every 20 ms for good: the feeder fills and writes it (~50 wakes a second), the audio
 * DSP's link carries its write and its done (~100). Once the amplifiers have stopped (amp_hold_ms) and N s more of
 * silence have gone by (whatever the ring holds then is silence: iOS may go on writing it for minutes after a
 * key click), the watcher pauses the session (ASM_SESSION_CMD_PAUSE): the periods queued stay queued, nothing comes
 * back, the feeder waits up to 1 s at a time, and iOS's silence is let go as it comes (ios_sink()). The first sound
 * has the session run again (ASM_SESSION_CMD_RUN_V2, at once) before the amplifiers start: the queued silence plays
 * first, as before, so a first sound waits what it waited. A pause the DSP refuses: not tried again in the run.
 */
static volatile bool sound_paused;
static uint64_t paused_silence;         /* (frames of iOS's silence let go while paused: ios_sink()) */

static void
period_back(uint32_t token)
{
	OSBitOrAtomic(1u << (token & 31), &returned);
	if (feed_wait_ms != 0) {
		thread_wakeup((event_t)&returned);
	}
}

/* The DSP's events: the "done" of every write, and underflows. On the link's thread. */
static bool
events(uint8_t service, __unused uint16_t port, uint32_t opcode, uint32_t token, const uint32_t *payload, uint32_t length)
{
	if (service != APR_SVC_ASM) {
		return false;
	}
	if (opcode == ASM_DATA_EVENT_WRITE_DONE_V2 && (token & WRITE_TOKEN)) {
		if (length >= 16 && payload[3] != 0) {
			OSIncrementAtomic((volatile SInt32 *)&write_errors);
		}
		OSIncrementAtomic((volatile SInt32 *)&written_done);
		period_back(token);
		return true;
	}
	if (opcode == APR_BASIC_RSP_RESULT && (token & WRITE_TOKEN)) {
		/* (a write the DSP refused outright: it answers it as a command) */
		OSIncrementAtomic((volatile SInt32 *)&write_errors);
		OSIncrementAtomic((volatile SInt32 *)&written_done);
		period_back(token);
		return true;
	}
	if (opcode == ASM_SESSION_EVENT_RX_UNDERFLOW) {
		OSIncrementAtomic((volatile SInt32 *)&underflows);
		return true;
	}
	return false;
}

static bool
stream_on(void)
{
	struct {
		uint16_t pool, regions;
		uint32_t property;
		uint32_t low, high, size;
	} __attribute__((packed)) map = { ASM_SHMEM_4K_POOL, 1, 0, (uint32_t)buffer_address, (uint32_t)(buffer_address >> 32),
		                          BUFFER_BYTES };
	struct {
		uint16_t flags, mode, endpoint1, endpoint2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} __attribute__((packed)) open = { 0, ADM_PATH_PLAYBACK, active_port, 0xffff, ADM_TOPOLOGY_NONE, 2, ADM_BITS, RATE,
		                           { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	struct {
		uint32_t matrix, sessions;
		uint16_t session, copps;
		uint16_t copp[2];
	} __attribute__((packed)) route = { ADM_MATRIX_AUDIO_RX, 1, SESSION, 1, { 0, 0 } };
	struct {
		uint32_t flags;
		uint16_t sink, bits;
		uint32_t topology, format;
	} __attribute__((packed)) write = { 0, 0, 16, ASM_TOPOLOGY_NONE, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 };
	struct {
		uint32_t size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} __attribute__((packed)) format = { 20, 2, 16, RATE, 1, 0, { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	uint32_t run[3] = { 0, 0, 0 };
	struct hakios_apr_answer answer;

	announce("the DSP is given our periods (ASM), a device path to the port (ADM) and a stream routed to it (ASM)");
	if (!command("our periods, mapped for the DSP", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_MAP_REGIONS, &map, sizeof(map),
	    ASM_CMDRSP_SHARED_MEM_MAP_REGIONS, &answer)) {
		return false;
	}
	mapped = true;
	map_handle = answer.words[0];
	say("sound: our %u KB at %#llx are the DSP's handle %#x\n", BUFFER_BYTES / 1024, buffer_address, map_handle);
	if (!command("a device path to the port: playback, no processing, 2 channels of 24 bits at 48 kHz", APR_SVC_ADM, active_port,
	    ADM_CMD_DEVICE_OPEN_V5, &open, sizeof(open), ADM_CMDRSP_DEVICE_OPEN_V5, &answer)) {
		return false;
	}
	if (answer.words[0] != 0) {
		say("sound: the device path: REFUSED: %s\n", dsp_error(answer.words[0]));
		return false;
	}
	copp_open = true;
	copp = answer.words[1] & 0xffff;        /* (the upper half is reserved) */
	route.copp[0] = (uint16_t)copp;
	say("sound: the device path is open: COPP %u\n", copp);
	if (!command("the stream, opened for writing: 16-bit linear PCM, no processing", APR_SVC_ASM, STREAM_PORT,
	    ASM_STREAM_CMD_OPEN_WRITE_V3, &write, sizeof(write), 0, NULL)) {
		return false;
	}
	stream_open = true;
	return command("session 1 routed to the device path", APR_SVC_ADM, 0, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &route, sizeof(route),
	           0, NULL) &&
	       command("the stream's format: 2 channels of 16 bits at 48 kHz, left and right", APR_SVC_ASM, STREAM_PORT,
	           ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2, &format, sizeof(format), 0, NULL) &&
	       command("the session, run", APR_SVC_ASM, STREAM_PORT, ASM_SESSION_CMD_RUN_V2, run, sizeof(run), 0, NULL);
}

static void
stream_off(void)
{
	uint32_t handle = map_handle;

	if (stream_open) {
		command("the stream, closed", APR_SVC_ASM, STREAM_PORT, ASM_STREAM_CMD_CLOSE, NULL, 0, 0, NULL);
		stream_open = false;
	}
	if (copp_open) {
		command("the device path, closed", APR_SVC_ADM, (uint16_t)copp, ADM_CMD_DEVICE_CLOSE_V5, NULL, 0, 0, NULL);
		copp_open = false;
	}
	if (mapped) {
		command("our periods, unmapped", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, &handle, sizeof(handle), 0, NULL);
		mapped = false;
	}
}

/* ---- the test tone ----------------------------------------------------------------------------------- */

/* 1 kHz at 48 kHz, -20 dBFS (a peak of 3277): one cycle */
static const int16_t tone[48] = {
	0, 428, 848, 1254, 1638, 1995, 2317, 2600, 2838, 3028, 3165, 3249,
	3277, 3249, 3165, 3028, 2838, 2600, 2317, 1995, 1638, 1254, 848, 428,
	0, -428, -848, -1254, -1638, -1995, -2317, -2600, -2838, -3028, -3165, -3249,
	-3277, -3249, -3165, -3028, -2838, -2600, -2317, -1995, -1638, -1254, -848, -428,
};
static uint32_t tone_at;

static void
period_fill(unsigned period, bool silent)
{
	int16_t *samples = (int16_t *)(buffer + 4096 * period);

	for (unsigned frame = 0; frame < PERIOD_FRAMES; frame++) {
		int16_t sample = silent ? 0 : tone[tone_at++ % 48];

		samples[2 * frame] = sample;
		samples[2 * frame + 1] = sample;
	}
	for (vm_offset_t line = (vm_offset_t)samples; line < (vm_offset_t)samples + PERIOD_BYTES; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));        /* the DSP reads memory, not our caches */
	}
	__asm__ volatile ("dsb sy");
}

static bool
period_write(unsigned period)
{
	uint32_t write[8] = { (uint32_t)(buffer_address + 4096 * period), (uint32_t)((buffer_address + 4096 * period) >> 32),
		              map_handle, PERIOD_BYTES, period, 0, 0, 0 };

	return hakios_adsp_apr(APR_SVC_ASM, STREAM_PORT, WRITE_TOKEN | period, ASM_DATA_CMD_WRITE_V2, write, sizeof(write), 0, NULL);
}

/*
 * The tone, written period after period as the DSP gives them back, for `ms'; then silence until
 * the DSP has given every period back. What came back and how fast is said.
 */
static bool
play(uint32_t ms, bool amplifiers)
{
	uint64_t began, last_look, ended;
	uint32_t sent = 0, done_before = written_done, healthy_looks = 0;
	bool ok = true, tone_over = false;

	returned = 0;
	tone_at = 0;
	for (unsigned p = 0; p < PERIODS; p++) {
		period_fill(p, false);
	}
	began = last_look = now_us();
	for (unsigned p = 0; p < PERIODS; p++) {
		if (!period_write(p)) {
			say("sound: the write of period %u could not be sent\n", p);
			return false;
		}
		sent++;
	}
	for (;;) {
		uint32_t back = returned;
		uint64_t now = now_us();

		if (back != 0) {
			OSBitAndAtomic(~back, &returned);
			for (unsigned p = 0; p < PERIODS; p++) {
				if (!(back & 1u << p) || tone_over) {
					continue;
				}
				period_fill(p, false);
				if (!period_write(p)) {
					say("sound: the write of period %u could not be sent\n", p);
					ok = false;
					tone_over = true;
					break;
				}
				sent++;
			}
		}
		if (!tone_over && (now - began >= ms * 1000ull || stopping)) {
			tone_over = true;
		}
		if (tone_over && written_done - done_before >= sent) {
			break;
		}
		if (now - began > ms * 1000ull + 2000000) {
			say("sound: THE DSP HAS NOT GIVEN EVERY PERIOD BACK 2 s after the end (%u of %u)\n", written_done - done_before,
			    sent);
			ok = false;
			break;
		}
		if (written_done == done_before && now - began > 1000000) {
			say("sound: THE DSP HAS GIVEN NO PERIOD BACK IN A SECOND\n");
			ok = false;
			break;
		}
		if (amplifiers && now - last_look >= 200000) {
			last_look = now;
			healthy_looks++;
			if (!(umi_profile ? umi_speaker_healthy() : hakios_speaker_healthy())) {
				ok = false;
				tone_over = true;
			}
		}
		sleep_ms(2);
	}
	ended = now_us();
	{
		uint32_t done = written_done - done_before;
		uint64_t frames = (uint64_t)done * PERIOD_FRAMES, us = ended - began;

		say("sound: %u periods written, %u given back (%u with an error), %u underflows, in %llu ms: the DSP took %llu frames a "
		    "second%s\n", sent, done, write_errors, underflows, us / 1000, us ? frames * 1000000 / us : 0,
		    amplifiers ? "" : " (the amplifiers off: nothing to hear)");
		if (amplifiers) {
			say("sound: the amplifiers' status looked at %u times while it played\n", healthy_looks);
		}
	}
	return ok;
}

/* ---- sound=4: what iOS plays ------------------------------------------------------------------------------ */

/*
 * /dev/hakios-audio's writer (the audio server's real-time thread, hakios.audio.c) puts frames
 * into a ring and does not wait; the feeder, a thread of ours, takes them from there into each
 * period the DSP gives back (and silence when there is nothing), so the stream never stops
 * while the run lasts. The amplifiers are only on while there is sound: the watcher starts them
 * (and fades them in to sound_below) when a write is not silence, and stops them after three
 * seconds of silence or no writes.
 */
#define RING_FRAMES             32768           /* 0.68 s; a power of two, the indices run on and wrap */
#define SILENCE                 8               /* samples no larger than this are silence (as hakios.audio.c's) */
#define QUIET_BEFORE_OFF_US     3000000ull

static int16_t ring[RING_FRAMES * 2];
static volatile uint32_t ring_head, ring_tail;  /* frames: written by the sink, taken by the feeder */
static volatile uint64_t last_sound_us;         /* when the latest write that was not silence came */
static volatile bool feeder_runs, watcher_runs;
static bool voice_feeder_parked, voice_watcher_parked;  /* (hakios.voice.inc) parked while voice_claimed */
static uint64_t fed_frames, silent_frames, ios_frames;
static volatile uint32_t ios_peak;              /* the largest sample since the amplifiers last started */
/* boot-arg sound_idle=N (E8, 11-22): the watcher, amplifiers off, naps up to N ms; the sink's sound wakes it */
static volatile uint32_t watcher_kick, watcher_kicks;
static volatile bool watcher_napping;
/*
 * (2026-11-22, N11) The amplifiers come up 170-182 ms after iOS's first sound (32 starts in 3 days), its first sample
 * reaches them 160 ms after it was written (PERIODS x 20 ms at the DSP): the first ~15 ms and their fade-in are lost,
 * most of a key click after 3 s of silence. Boot-arg amp_lead_ms=N (1..200; 40 the default since 2026-11-26; 0: as before): when the
 * amplifiers are off and sound comes, the feeder holds it back N ms (silence goes out, the ring is not taken from), so
 * it reaches them after they are up; the N ms it then lags are won back by dropping silence (never sound) from the ring.
 */
static uint32_t lead_ms;
static volatile bool guard_on;                  /* (declared again, with its words, below) */
static volatile uint64_t hold_until_us;         /* the feeder holds the ring back until then (0: not holding) */
static uint32_t lag_frames, held_periods, dropped_silence;

/* From the writer's thread, under hakios.audio.c's lock: never waits. */
static uint32_t
ios_sink(const int16_t *frames, uint32_t count)
{
	if (__atomic_load_n(&voice_claimed, __ATOMIC_ACQUIRE)) {
		return count;            /* (a call owns the port: iOS's silence is taken and let go) */
	}
	uint32_t head = ring_head, room = RING_FRAMES - (head - ring_tail), taken = count < room ? count : room;
	bool sound = false;

	if (sound_paused) {
		/* (sound_pause) silence while paused is taken and let go: the ring is kept for the sound that runs it again */
		bool any = false;

		for (uint32_t i = 0; i < 2 * count && !any; i++) {
			any = frames[i] > SILENCE || frames[i] < -SILENCE;
		}
		if (!any) {
			ios_frames += count;
			paused_silence += count;
			return count;
		}
	}
	for (uint32_t i = 0; i < taken; i++) {
		int16_t left = frames[2 * i], right = frames[2 * i + 1];
		uint32_t l = left < 0 ? (uint32_t)-(int32_t)left : (uint32_t)left, r = right < 0 ? (uint32_t)-(int32_t)right : (uint32_t)right;

		ring[2 * ((head + i) % RING_FRAMES)] = left;
		ring[2 * ((head + i) % RING_FRAMES) + 1] = right;
		sound |= l > SILENCE || r > SILENCE;
		if (l > ios_peak || r > ios_peak) {
			ios_peak = l > r ? l : r;
		}
	}
	OSMemoryBarrier();
	ring_head = head + taken;
	ios_frames += taken;
	if (sound) {
		last_sound_us = now_us();
		if (lead_ms != 0 && !guard_on && hold_until_us == 0 && lag_frames == 0) {
			hold_until_us = last_sound_us + (uint64_t)lead_ms * 1000;       /* amp_lead_ms: the feeder holds it back */
		}
		OSMemoryBarrier();              /* (the time before the look at watcher_napping: see watch()) */
		if (watcher_napping) {
			watcher_napping = false;
			watcher_kicks++;
			thread_wakeup((event_t)&watcher_kick);
		}
	}
	return taken;
}

static uint32_t guard_periods;                  /* periods through the guard */
static volatile bool guard_on;                  /* the amplifiers are on: what the guard lets through is heard */

/* tenths of a dB as text: "-5.7" */
static const char *
db_text(char *text, int tenths)
{
	snprintf(text, 16, "%s%d.%d", tenths < 0 ? "-" : "", (tenths < 0 ? -tenths : tenths) / 10, (tenths < 0 ? -tenths : tenths) % 10);
	return text;
}

/* What the guard has done since it was last said (hakios.guard.c), as one line; nothing if `quiet'. */
static void
guard_say(const char *when, bool quiet)
{
	struct hakios_guard_report r;
	char t[6][16];

	hakios_guard_take_report(&r);
	if (r.blocks == 0 || quiet) {
		return;
	}
	/* (levels at the speakers: dB under a full-scale square wave at Android's level; gains in dB) */
	say("sound: the guard%s: peaks in %u, out %u (of 32768); gain now %s dB, least %s dB, held down by the 0.2 s/3 s/60 s "
	    "averages in %u/%u/%u of %u periods; peaks limited in %u frames (by %s dB at most); averages %s/%s/%s dB\n",
	    when, r.peak_in, r.peak_out, db_text(t[0], hakios_guard_decibels(r.gain * r.gain >> 30)),
	    db_text(t[1], hakios_guard_decibels(r.least_gain * r.least_gain >> 30)), r.rms_blocks, r.fast_blocks, r.slow_blocks,
	    r.blocks, r.limited_frames, db_text(t[2], hakios_guard_decibels((uint64_t)r.least_peak_gain * r.least_peak_gain >> 2)),
	    db_text(t[3], hakios_guard_decibels(r.rms)), db_text(t[4], hakios_guard_decibels(r.fast)),
	    db_text(t[5], hakios_guard_decibels(r.slow)));
}

/* A period from the ring, the rest of it silence. */
static void
period_fill_ios(unsigned period)
{
	int16_t *samples = (int16_t *)(buffer + 4096 * period);
	uint32_t tail = ring_tail, available = ring_head - tail, n = available < PERIOD_FRAMES ? available : PERIOD_FRAMES;
	uint64_t hold = hold_until_us;

	if (hold != 0 && now_us() < hold) {
		/* amp_lead_ms: silence out, the ring kept -- the sound waits for the amplifiers */
		n = 0;
		held_periods++;
		lag_frames += PERIOD_FRAMES;
	} else if (hold != 0) {
		hold_until_us = 0;
	}
	if (lag_frames != 0 && n == PERIOD_FRAMES) {
		/* won back: silence at the ring's tail, as much as it lags, is dropped (never a sample that is sound) */
		uint32_t drop = 0;

		while (drop < lag_frames && drop < available - n) {
			int16_t l = ring[2 * ((tail + drop) % RING_FRAMES)], r = ring[2 * ((tail + drop) % RING_FRAMES) + 1];

			if (l > SILENCE || l < -SILENCE || r > SILENCE || r < -SILENCE) {
				break;
			}
			drop++;
		}
		tail += drop;
		lag_frames -= drop;
		dropped_silence += drop;
	}
	OSMemoryBarrier();
	for (uint32_t i = 0; i < n; i++) {
		samples[2 * i] = ring[2 * ((tail + i) % RING_FRAMES)];
		samples[2 * i + 1] = ring[2 * ((tail + i) % RING_FRAMES) + 1];
	}
	bzero(samples + 2 * n, (PERIOD_FRAMES - n) * 4);
	OSMemoryBarrier();
	ring_tail = tail + n;
	fed_frames += n;
	silent_frames += PERIOD_FRAMES - n;
	/* the guard, on every period, silence too: its filter and its averages go on (hakios.guard.c) */
	hakios_guard_process(samples, PERIOD_FRAMES);
	if (n != 0 && hakios_audio_recording_fed()) {
		hakios_audio_record_fed(samples, n);
	}
	guard_periods++;
	for (vm_offset_t line = (vm_offset_t)samples; line < (vm_offset_t)samples + PERIOD_BYTES; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
}

static void
feeder_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t sent = 0, failed = 0, waits = 0;

	if (hakios_idle_arg("sound_feed_wait", &feed_wait_ms, HAKIOS_IDLE_FEED) && feed_wait_ms > 20) {
		feed_wait_ms = 20;
	}
	if (feed_wait_ms != 0) {
		say("sound: the feeder waits for the DSP's done, %u ms at most (sound_feed_wait)\n", feed_wait_ms);
	}
	returned = 0;
	for (unsigned p = 0; p < PERIODS; p++) {
		period_fill_ios(p);
		sent += period_write(p);
	}
	while (!stopping) {
		if (__atomic_load_n(&voice_claimed, __ATOMIC_ACQUIRE)) {
			/* (hakios.voice.inc) a call owns the port: parked until it gives it back, then the periods again */
			__atomic_store_n(&voice_feeder_parked, true, __ATOMIC_RELEASE);
			while (__atomic_load_n(&voice_claimed, __ATOMIC_ACQUIRE) && !stopping) {
				sleep_ms(2);
			}
			__atomic_store_n(&voice_feeder_parked, false, __ATOMIC_RELEASE);
			if (stopping) {
				break;
			}
			returned = 0;
			for (unsigned p = 0; p < PERIODS; p++) {
				period_fill_ios(p);
				sent += period_write(p);
			}
		}
		uint32_t back = returned;
		static bool was_on;

		if (guard_on && !was_on) {
			guard_say("", true);    /* (what it did to the silence meanwhile is of no interest) */
			guard_periods = 0;
		} else if (was_on && !guard_on) {
			guard_say(" until the amplifiers stopped", false);
		} else if (guard_on && guard_periods >= 250) {
			guard_say(", 5 s", false);
			guard_periods = 0;
		}
		was_on = guard_on;
		if (back != 0) {
			OSBitAndAtomic(~back, &returned);
			for (unsigned p = 0; p < PERIODS; p++) {
				if (back & 1u << p) {
					period_fill_ios(p);
					if (period_write(p)) {
						sent++;
					} else {
						failed++;
					}
				}
			}
		}
		if (feed_wait_ms != 0 || sound_paused) {
			bool paused = sound_paused;

			/* (a done after the look at `returned' wakes it, or is seen before it blocks: none is missed; sound_pause:
			 * the resume wakes it) */
			assert_wait_timeout((event_t)&returned, THREAD_UNINT, paused ? 1000 : feed_wait_ms, NSEC_PER_MSEC);
			if (returned != 0 || stopping || (paused && !sound_paused)) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				(void)thread_block(THREAD_CONTINUE_NULL);
				waits++;
			}
		} else {
			sleep_ms(2);
		}
	}
	say("sound: the feeder stops: %u periods written (%u could not be sent), %u given back (%u with an error), %u underflows; "
	    "from iOS %llu frames came, %llu went to the DSP, %llu of silence filled in\n", sent, failed, written_done, write_errors,
	    underflows, ios_frames, fed_frames, silent_frames);
	if (feed_wait_ms != 0) {
		say("sound: the feeder waited %u times (sound_feed_wait=%u)\n", waits, feed_wait_ms);
	}
	feeder_runs = false;
	thread_terminate(current_thread());
}

/* The amplifiers' level as the guard is to reckon with it (sound_guard_as: louder than it is, for a test). */
static void
guard_level(uint32_t level_below)
{
	hakios_guard_attenuation(level_below < guard_as ? level_below : guard_as);
}

static uint32_t
sound_attenuation(uint32_t extra)
{
	uint32_t maximum = umi_profile ? 816 : 2048;
	uint32_t base = below > maximum ? maximum : below;
	return extra > maximum - base ? maximum : base + extra;
}

static bool
speaker_set_volume(uint32_t attenuation, uint32_t step_ms)
{
	return umi_profile ? umi_speaker_volume(attenuation, step_ms) : hakios_speaker_volume(attenuation, step_ms);
}

static bool
speaker_start(void)
{
	return umi_profile ? umi_speaker_start() : hakios_speaker_start();
}

static void
speaker_stop(void)
{
	if (umi_profile) umi_speaker_stop();
	else hakios_speaker_stop();
}

/*
 * The amplifiers are off. The guard goes on at their level all the same: what it lets through now reaches them
 * 160 ms later, behind the periods queued at the DSP, and if that is sound, they will have been started by then
 * (70 ms after it comes). While they are off nothing but silence comes, and the averages fall as a speaker cools.
 * Only when nothing can be heard at all -- iOS's volume at 0, the amplifiers given up on -- is the guard told so.
 */
static void
guard_off(bool unheard)
{
	guard_on = false;
	if (unheard) {
		hakios_guard_attenuation(HAKIOS_GUARD_SILENT);
	}
}

/*
 * The amplifiers on while there is sound, at the volume iOS has set (hakios_audio_volume(): how
 * far under the loudest, sound_below under Android's level), and off while iOS's volume is 0;
 * their status looked at every 200 ms while they are on (boot-arg amp_look_ms=N: every N ms, 20..5000). On the sound's
 * thread, every 5 ms -- or, with boot-arg sound_idle=N (1..1000; E8, 11-22: 183 wakes a second while nothing plays),
 * while the amplifiers are off up to N ms apart, the sink's first sound after a nap waking it at once (ios_sink()).
 */
static void
watch(void)
{
	bool on = false, given_up = false, muted = false;
	uint64_t last_look = 0, last_monitor = 0, setup_next = 0, set_up_at = 0, last_test = 0;
	uint32_t starts = 0, changes = 0, generation = 0, extra = 0, monitor = 0, monitor_looks = 0, set_ups = 0;
	uint32_t i2c_test = 0, idle_ms = 0, look_ms = 200, naps = 0, hold_ms = (uint32_t)(QUIET_BEFORE_OFF_US / 1000), lead = 40; /* (2026-11-26, 精简) amp_lead_ms */
	/* (sound_pause) */
	uint32_t pause_s = 0, pauses = 0, resumes = 0, run_fails = 0;
	uint64_t watch_began = now_us(), resume_us_max = 0;
	/* (after a set-up that failed, the next one no sooner than this, in seconds: the last one for ever after) */
	static const uint32_t setup_gap_s[] = { 2, 10, 60, 300 };

	(void)hakios_idle_arg("sound_idle", &idle_ms, HAKIOS_IDLE_SOUND);
	PE_parse_boot_argn("amp_look_ms", &look_ms, sizeof(look_ms));
	idle_ms = idle_ms > 1000 ? 1000 : idle_ms;
	look_ms = look_ms < 20 ? 20 : look_ms > 5000 ? 5000 : look_ms;
	if (idle_ms != 0 || look_ms != 200) {
		say("sound: the watcher looks every %u ms while the amplifiers are off (sound_idle; a sound wakes it), their "
		    "status every %u ms while on (amp_look_ms)\n", idle_ms ? idle_ms : 5, look_ms);
	}
	/*
	 * (2026-11-22, N11) Boot-arg amp_hold_ms=N (1000..600000; 3000, the default: as before): N ms of silence before the
	 * amplifiers stop -- fewer starts (each loses the first ~15 ms, see amp_lead_ms) for their idle power meanwhile.
	 */
	PE_parse_boot_argn("amp_hold_ms", &hold_ms, sizeof(hold_ms));
	hold_ms = hold_ms < 1000 ? 1000 : hold_ms > 600000 ? 600000 : hold_ms;
	PE_parse_boot_argn("amp_lead_ms", &lead, sizeof(lead));
	lead_ms = lead > 200 ? 200 : lead;
	if (hold_ms != QUIET_BEFORE_OFF_US / 1000 || lead_ms != 0) {
		say("sound: the amplifiers stop after %u ms of silence (amp_hold_ms); a first sound waits %u ms for them (amp_lead_ms)\n",
		    hold_ms, lead_ms);
	}
	PE_parse_boot_argn("sound_pause", &pause_s, sizeof(pause_s));
	pause_s = pause_s > 600 ? 600 : pause_s;
	if (pause_s != 0) {
		say("sound: sound_pause=%u: %u s of silence after the amplifiers stop, the DSP's session is paused; the first "
		    "sound runs it again\n", pause_s, pause_s);
	}
	guard_level(below);                     /* (from the first sample on: see guard_off()) */
	if (umi_profile && PE_parse_boot_argn("sound_i2c_test", &i2c_test, sizeof(i2c_test)) && i2c_test != 0) {
		say("sound: sound_i2c_test=%u: the amplifiers' chip IDs read so many times now and every 2 minutes while "
		    "nothing plays\n", i2c_test);
	}

	while (!stopping) {
		if (__atomic_load_n(&voice_claimed, __ATOMIC_ACQUIRE)) {
			/* (hakios.voice.inc) a call owns the amplifiers: they are its until it gives them back */
			guard_off(true);
			if (on) {
				speaker_stop();
				on = false;
			}
			__atomic_store_n(&voice_watcher_parked, true, __ATOMIC_RELEASE);
			while (__atomic_load_n(&voice_claimed, __ATOMIC_ACQUIRE) && !stopping) {
				sleep_ms(2);
			}
			__atomic_store_n(&voice_watcher_parked, false, __ATOMIC_RELEASE);
			generation = 0;         /* (iOS's volume, read again) */
			if (stopping) {
				break;
			}
			continue;
		}
		uint64_t now = now_us(), sounded = last_sound_us;
		uint32_t extra_now, generation_now;
		bool muted_now;

		if (hakios_audio_volume(&extra_now, &muted_now, &generation_now) && generation_now != generation) {
			generation = generation_now;
			extra = extra_now;
			muted = muted_now;
			changes++;
			say("sound: iOS sets the volume: %s%u.%03u dB under the loudest, which is %u.%03u dB under Android's level%s\n",
			    muted ? "muted (0), " : "", extra / 8, extra % 8 * 125, below / 8, below % 8 * 125,
			    on ? (muted ? ": the amplifiers are stopped" : ": the amplifiers follow") : "");
			if (muted) {
				guard_off(true);
				if (on) {
					speaker_stop();
					on = false;
				}
			} else if (on && !speaker_set_volume(sound_attenuation(extra), 1)) {
				guard_off(true);
				on = false;
				given_up = true;
			} else if (!given_up) {
				guard_level(sound_attenuation(extra));
			}
		}
		/*
		 * Amplifiers given up on (a health look failed: they are held in reset) are set up again from scratch -- reset,
		 * firmware, calibration -- the next time iOS plays. Before, one bad look was silence until the run's end
		 * (2026-11-02 04:35, Minecraft: the protection DSP's error word read as all ones); then two set-ups were
		 * allowed a run, and both went in 18 s (2026-11-03 00:53, the bus's timing: umi_i2c_careful). Now a failed
		 * one is tried again after 2, 10 and 60 s, then every 5 minutes, and ten good minutes begin the count again.
		 */
		if (given_up && umi_profile && now >= setup_next && !muted && sounded != 0 && now - sounded < 100000) {
			uint32_t gap = setup_gap_s[set_ups < 3 ? set_ups : 3];

			set_ups++;
			say_when("iOS plays and the amplifiers had been given up on: they are set up again");
			if (umi_speaker_prepare()) {
				given_up = false;
				set_up_at = now_us();
				say("sound: the amplifiers are set up again (try %u)\n", set_ups);
			} else {
				say("sound: THE AMPLIFIERS COULD NOT BE SET UP AGAIN (try %u): once more in %u s, if iOS plays then\n",
				    set_ups, gap);
			}
			now = now_us();
			setup_next = now + (uint64_t)gap * 1000000;
		}
		if (set_ups != 0 && !given_up && now - set_up_at >= 600000000ull) {
			say("sound: ten minutes well since the amplifiers were set up again: the count of tries begins again\n");
			set_ups = 0;
			setup_next = 0;
		}
		if (i2c_test != 0 && !on && !given_up && (last_test == 0 || now - last_test >= 120000000ull)) {
			umi_speaker_i2c_test(i2c_test);
			now = last_test = now_us();
		}
		if (sound_paused && sounded != 0 && now - sounded < 100000) {
			uint32_t run[3] = { 0, 0, 0 };
			uint64_t asked = now_us();

			/* (sound_pause) the session first, the amplifiers after: what is queued -- silence -- plays first */
			if (command("the session, run again (sound_pause)", APR_SVC_ASM, STREAM_PORT, ASM_SESSION_CMD_RUN_V2, run,
			    sizeof(run), 0, NULL)) {
				sound_paused = false;
				resumes++;
				thread_wakeup((event_t)&returned);      /* (the feeder, waiting up to 1 s) */
				now = now_us();
				resume_us_max = now - asked > resume_us_max ? now - asked : resume_us_max;
			} else if (++run_fails % 50 == 1) {
				say("sound: sound_pause: THE SESSION DID NOT RUN AGAIN (%u tries): iOS's sound waits\n", run_fails);
			}
		}
		if (!on && !given_up && !muted && sounded != 0 && now - sounded < 100000) {
			say_when("iOS plays: the amplifiers are started");
			starts++;
			ios_peak = 0;
			if (!speaker_start() || !speaker_set_volume(sound_attenuation(extra), 1)) {
				say("sound: THE AMPLIFIERS DID NOT START; iOS's sound goes on to the DSP, unheard\n");
				guard_off(true);
				given_up = true;
			} else {
				on = true;
				guard_on = true;
				last_look = now_us();
				last_monitor = 0;
				monitor_looks = 0;
				/* (what is written now is heard after the periods already queued at the DSP: PERIODS x 20 ms) */
				say("sound: the amplifiers are up %llu ms after the first write that was not silence; that write reaches "
				    "them %u ms after it was made, behind the periods queued at the DSP%s; margin %lld ms (under 0: its start "
				    "is lost)\n", (last_look - sounded) / 1000, PERIODS * PERIOD_FRAMES / 48 + lead_ms, lead_ms ? " and amp_lead_ms" : "",
				    (long long)(PERIODS * PERIOD_FRAMES / 48 + lead_ms) - (long long)((last_look - sounded) / 1000));
			}
		} else if (on && now - sounded > (uint64_t)hold_ms * 1000) {
			say_when(hold_ms == QUIET_BEFORE_OFF_US / 1000 ? "three seconds of silence: the amplifiers are stopped" :
			    "amp_hold_ms of silence: the amplifiers are stopped");
			say("sound: what iOS wrote while they were on peaked at %u%% of full scale (%u)\n", ios_peak * 100 / 32768,
			    ios_peak);
			guard_off(false);
			speaker_stop();
			on = false;
		} else if (on && now - last_look >= (uint64_t)look_ms * 1000) {
			last_look = now;
			if (!(umi_profile ? umi_speaker_healthy() : hakios_speaker_healthy())) {
				guard_off(true);
				on = false;
				given_up = true;
			} else if (!umi_profile && now - last_monitor >= 1000000) {
				/* the amplifiers' temperature and the battery as they see it, every second: a reduction if Android's table asks for one */
				uint32_t wanted;

				last_monitor = now;
				wanted = hakios_speaker_monitor(monitor_looks++ % 10 == 0);
				if (wanted != monitor) {
					say("sound: the amplifiers' watch asks for %u.%03u dB less (it was %u.%03u)\n", wanted / 8, wanted % 8 * 125,
					    monitor / 8, monitor % 8 * 125);
					monitor = wanted;
					hakios_guard_monitor(monitor);
				}
			}
		}
		if (pause_s != 0 && !sound_paused && !on && !stopping &&
		    now - (sounded != 0 ? sounded : watch_began) > ((uint64_t)hold_ms + (uint64_t)pause_s * 1000) * 1000) {
			if (command("the session, paused (sound_pause)", APR_SVC_ASM, STREAM_PORT, ASM_SESSION_CMD_PAUSE, NULL, 0, 0,
			    NULL)) {
				sound_paused = true;
				pauses++;
			} else {
				say("sound: sound_pause: the DSP did not pause the session: not tried again in this run\n");
				pause_s = 0;
			}
			now = now_us();
		}
		if (idle_ms != 0 && !on && !stopping) {
			/*
			 * sound_idle: amplifiers off, nothing to follow but a sound to come (and a volume, which matters at their
			 * next start, read then), a retried set-up (on a sound too) and sound_i2c_test's 2 minutes. The sink sets
			 * last_sound_us, then looks at watcher_napping; this sets watcher_napping, then looks at last_sound_us
			 * (both behind a barrier): a sound is never slept through.
			 */
			watcher_napping = true;
			OSMemoryBarrier();
			assert_wait_timeout((event_t)&watcher_kick, THREAD_UNINT, idle_ms, NSEC_PER_MSEC);
			if (last_sound_us != sounded || stopping) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			watcher_napping = false;
			naps++;
		} else {
			sleep_ms(5);
		}
	}
	guard_off(true);
	say("sound: the watcher stops; the amplifiers were started %u times, iOS set the volume %u times%s\n", starts, changes,
	    given_up ? ", and the amplifiers were then given up on" : "");
	if (idle_ms != 0) {
		say("sound: the watcher napped %u times (sound_idle=%u), woken by a sound %u times\n", naps, idle_ms, watcher_kicks);
	}
	if (pauses != 0 || run_fails != 0) {
		say("sound: sound_pause: the session was paused %u times, run again %u times (the longest %llu us), %u runs "
		    "refused; %llu frames of iOS's silence let go while paused%s\n", pauses, resumes, resume_us_max, run_fails, paused_silence,
		    sound_paused ? "; paused at the end" : "");
	}
	if (lead_ms != 0) {
		say("sound: amp_lead_ms=%u: %u periods held back for the amplifiers, %u frames of silence dropped to catch up, %u "
		    "frames still behind\n", lead_ms, held_periods, dropped_silence, lag_frames);
	}
	watcher_runs = false;
}

/* ---- the whole ---------------------------------------------------------------------------------------- */

static bool running, taken_down;

static void
take_down(void)
{
	stopping = true;
	thread_wakeup((event_t)&watcher_kick);  /* (sound_idle: it may be napping) */
	thread_wakeup((event_t)&returned);      /* (sound_feed_wait: the feeder may be waiting) */
	if (umi_profile) {
		umi_speaker_abort();            /* (a set-up of 12-25 s on the way gives up: not two of us on the bus) */
	}
	if (level >= 4) {
		hakios_audio_set_sink("nothing", NULL);
	}
	for (unsigned ms = 0; ms < 3000 && (feeder_runs || watcher_runs); ms++) {
		sleep_ms(1);
	}
	lck_mtx_lock(&sound_lock);
	if (running && !taken_down) {
		taken_down = true;
		if (umi_profile) {
			umi_speaker_shutdown();
		} else {
			hakios_speaker_stop();
		}
		stream_off();
		afe_off();
		pins_off();
		lck_mtx_lock(&hakios_smmu_lock);
		shared_put(0);
		lck_mtx_unlock(&hakios_smmu_lock);
		hakios_adsp_apr_events(NULL);
		say("sound: everything of the sound's is stopped and put back\n");
	}
	lck_mtx_unlock(&sound_lock);
}

static void
sound_thread(__unused void *parameter, __unused wait_result_t result)
{
	const uint8_t *acf = NULL;
	uint64_t acf_size = 0;
	uint32_t changes, ones, sync_changes, sync_ones;
	bool ok = false;

	lck_mtx_lock(&sound_lock);
	if (taken_down) {
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	if (level == 4) {
		say("sound: level 4: what iOS plays, through the port, a stream and the amplifiers, until the run ends\n");
	} else {
		say("sound: level %u: %s, for %u s\n", level, level == 1 ? (umi_profile ? "UMI tertiary MI2S port (amps untouched)" : "the speakers' TDM port") : level == 2 ?
		    "the port and a stream with a test tone, the amplifiers off" :
		    (umi_profile ? "the port, stream and protection DSP, with output disabled" :
		    "the port, a stream with a test tone, and the amplifiers"), seconds);
	}
	if (level >= 3 && !umi_profile) {
		acf = hakios_adsp_fw_file("aw882xx_acf.bin", &acf_size);
		if (acf == NULL) {
			say("sound: no /fw/aw882xx_acf.bin: put the phone's /vendor/etc/aw882xx_acf.bin into fw-audio/ and run SYSTEM=1 "
			    "userland/build.sh\n");
			goto out;
		}
	}
	if (level >= 2) {
		lck_mtx_lock(&hakios_smmu_lock);
		ok = shared_get(0);
		lck_mtx_unlock(&hakios_smmu_lock);
		if (!ok) {
			goto out;
		}
		ok = false;
		hakios_adsp_apr_events(events);
	}
	announce(umi_profile ? "UMI MI2S2 pins: GPIO133 SCK, GPIO135 WS, GPIO137 SD1" :
	    "the TDM pins (GPIO 97 to 100) to the interface, as Android's active state has them");
	pins_on();
	if (!afe_on()) {
		goto out;
	}
	sleep_ms(20);
	pin_activity(umi_profile ? 133 : 97, "the bit clock", &changes, &ones);
	pin_activity(umi_profile ? 135 : 100, "the frame sync", &sync_changes, &sync_ones);
	say("sound: %s\n", changes > 100 && sync_changes > 4 ? "THE AUDIO CLOCK AND FRAME SYNC RUN at the pins" :
	    "THE PINS DO NOT SHOW A RUNNING AUDIO CLOCK");
	if (level == 1) {
		sleep_ms(seconds * 1000);
		ok = true;
		goto out;
	}
	if (!stream_on()) {
		goto out;
	}
	if (umi_profile && level == 3) {
		announce("UMI protected speaker test: OTP trims, board limits, firmware and a capped one-second tone");
		if (!umi_speaker_prepare() || !umi_speaker_start()) goto out;
		say("sound: UMI QUIET TONE NOW: one second, protected output at -40 dB digital\n");
		ok = play(1000, true);
		goto out;
	}
	if (level == 4) {
		thread_t feeder;

		announce(umi_profile ? "UMI CS35L41 protection, powered down until iOS plays" :
		    "the amplifiers, set up from Android's Music profile, powered down until iOS plays");
		if (umi_profile) {
			if (!umi_speaker_prepare()) goto out;
			uint32_t requested_below;
			if (umi_speaker_calibrated() && !PE_parse_boot_argn("sound_below", &requested_below, sizeof(requested_below))) {
				below = 12 * 8;
				say("sound: both per-unit calibrations loaded: playback ceiling -12 dB (18 dB above bring-up)\n");
			} else if (!umi_speaker_calibrated()) {
				/* (2026-12-07, issue #5 by @quanliew28: a phone whose persist lost its factory files is very quiet, unsaid) */
				say("sound: the speakers' per-unit calibration is missing or out of range (fw/cs35l41/cs35l41_cal.bin, "
				    "cs35l41_cal_right.bin, from the phone's /mnt/vendor/persist): playback stays at the bring-up level, "
				    "about -30 dB, to protect them -- quiet. Restore the phone's persist (its factory calibration), then pull "
				    "the firmware again\n");
			}
		} else {
			if (!hakios_speaker_prepare(acf, acf_size)) goto out;
			hakios_adsp_fw_free(acf, acf_size);
			acf = NULL;
		}
		feeder_runs = true;
		if (kernel_thread_start(feeder_thread, NULL, &feeder) != KERN_SUCCESS) {
			feeder_runs = false;
			say("sound: no thread for the feeder\n");
			goto out;
		}
		thread_set_thread_name(feeder, "sound:feeder_thread");
		thread_deallocate(feeder);
		watcher_runs = true;
		hakios_audio_set_sink("the speakers (the audio DSP, hakios.sound.c)", ios_sink);
		say("sound: WHAT IOS PLAYS GOES TO THE SPEAKERS from here on, %u.%03u dB under Android's level, until the run ends\n",
		    below / 8, below % 8 * 125);
		say("sound: through the guard (hakios.guard.c): %u.%03u dB of gain first (sound_gain), then high-pass at 200 Hz; peaks "
		    "3 dB, the 0.2 s/3 s/60 s power 6/9/12 dB under full scale at Android's level\n", gain / 8, gain % 8 * 125);
		if (guard_as < below) {
			say("sound: sound_guard_as=%u: FOR A TEST the guard reckons the amplifiers %u.%03u dB under Android's level, louder "
			    "than they are, and holds back as much as it would there\n", guard_as, guard_as / 8, guard_as % 8 * 125);
		}
		lck_mtx_unlock(&sound_lock);
		watch();
		thread_terminate(current_thread());
	}
	if (level >= 3) {
		/* the clock runs (the port is started, the stream as well): the amplifiers can lock to it */
		announce("the amplifiers, set up from Android's Music profile, then started at the lowest volume");
		if (!hakios_speaker_prepare(acf, acf_size) || !hakios_speaker_start()) {
			goto out;
		}
	}
	/* (the amplifiers are faded in before the tone begins: they fade in on silence, and the tone starts at that level) */
	if (level >= 3 && !hakios_speaker_volume(below, 50)) {
		goto out;
	}
	if (level >= 3) {
		say("sound: THE TONE PLAYS NOW for %u s: 1 kHz at -20 dBFS, both speakers, %u.%03u dB under Android's level\n",
		    seconds, below / 8, below % 8 * 125);
	}
	say_when("the tone begins");
	ok = play(seconds * 1000, level >= 3);
	say_when("the tone has ended");
	space_faults();
out:
	if (acf != NULL) {
		hakios_adsp_fw_free(acf, acf_size);
	}
	lck_mtx_unlock(&sound_lock);
	take_down();
	say("sound: %s; last: %s\n", ok ? "LEVEL DONE" : "STOPPED SHORT", last_write);
	thread_terminate(current_thread());
}

void
hakios_sound_dsp_up(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("sound", &level, sizeof(level)) || level == 0) {
		return;
	}
	uint32_t umi = 0;
	umi_profile = PE_parse_boot_argn("adsp_umi", &umi, sizeof(umi)) && umi == 1;
	if (umi_profile) {
		/* UMI media can already reach full-scale PCM. Redwood's fixed +12 dB
		 * bring-up compensation drives the limiter throughout music playback. */
		gain = 0;
		if (level > 4) {
			say("sound: UMI supports sound levels 1 through 4\n");
			return;
		}
		active_port = 0x1004;
		tdm_pins = umi_pins;
		pin_count = sizeof(umi_pins) / sizeof(umi_pins[0]);
	}
	if (level > 4) {
		level = 4;
	}
	PE_parse_boot_argn("sound_secs", &seconds, sizeof(seconds));
	PE_parse_boot_argn("sound_below", &below, sizeof(below));
	if (below > 2048) below = 2048;
	PE_parse_boot_argn("sound_pause", &pause_ms, sizeof(pause_ms));
	PE_parse_boot_argn("sound_guard_as", &guard_as, sizeof(guard_as));
	PE_parse_boot_argn("sound_gain", &gain, sizeof(gain));
	if (gain > HAKIOS_GUARD_MAX_GAIN) {
		gain = HAKIOS_GUARD_MAX_GAIN;
	}
	hakios_guard_configure(true, gain);
	if (level >= 2 && level <= 3 && seconds > 3) {
		seconds = 3;            /* the test tone: three seconds at most */
	}
	running = true;
	if (kernel_thread_start(sound_thread, NULL, &thread) != KERN_SUCCESS) {
		running = false;
		say("sound: no thread\n");
		return;
	}
	thread_set_thread_name(thread, "sound:sound_thread");
	thread_deallocate(thread);
}

void
hakios_sound_dsp_down(void)
{
	if (running) {
		take_down();
	}
}

void
hakios_sound_quiesce(void)
{
	if (umi_profile) umi_speaker_quiesce();
	else hakios_speaker_quiesce();
}

#include "hakios.voice.inc"
