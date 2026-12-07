/*
 * The vibration motor of the POCO X5 Pro (redwood): a linear resonant actuator driven by an
 * Awinic AW86927 (chip ID 0x9270), Android's "haptic_hv" (Xiaomi's driver aw8692x, version 1.7.0).
 * Every address and number below belongs to this phone, from Android's own device tree, its
 * kernel's log and the chip's registers as Android leaves them (read from sysfs, read-only):
 *
 *   I2C        the serial engine 9 (qupv3_se9_i2c at 0xa84000, function qup11 on GPIO 36 data and
 *              37 clock, internal pull-ups, 400 kHz under Android), address 0x5a; done by hand here
 *              as for the amplifiers (hakios.speaker.c), the two pins taken for each transaction
 *              and given back as they were found
 *   reset      GPIO 35, high = running (Android: low for 5 ms, then high, at its driver's start)
 *   interrupt  GPIO 18, pulled up, low when the chip has something to say (not used: polled)
 *   the motor  f0 175.5 Hz as Android calibrated it (f0_pre 170.0 Hz, calibration data 0x0d)
 *   effects    Android's RAM waveforms, /vendor/firmware/aw8697_haptic.bin of the phone (fw-haptic/
 *              here, not in the repository; userland/build.sh puts it into /fw of the system image):
 *              eleven of them, 1..10 short (Android's effects 0..9), 11 the one looped for a
 *              vibration of some length
 *
 * Nothing here is done unless a boot-arg asks for it:
 *
 *   haptic=1   a look, reading only: the pins, and whether the chip answers (its ID and registers,
 *              against what Android leaves in them). Out of Android's bootloader the reset pin is an
 *              input with a pull-down: the chip is held in reset and does not answer.
 *   haptic=2   ... and the reset released as Android's driver releases it (low 5 ms, then high; it
 *              stays released until the run ends), and the chip's registers read as they come out
 *              of reset, against Android's. Nothing is written to the chip.
 *   haptic=3   ... and Android's configuration written (every write read back), Android's
 *              waveforms loaded into its RAM and read back; then standby. Nothing moves.
 *   haptic=4   ... and one short effect played (haptic_effect=N, default 1: Android's effect 0)
 *   haptic=5   ... configured and loaded as for 3, and instead of the effect the motor for iOS until
 *              the run ends: what iOS plays on its "Actuator" device (the HAL plug-in's,
 *              userland/src/audio_plugin.c: the system's feedbacks and vibrations, CoreHaptics'
 *              patterns, UIKit's feedbacks) is written to /dev/hakios-haptic as samples of one
 *              channel, and the motor plays Android's waveforms by it: each waveform of iOS's (a
 *              stretch of samples after a pause) a short tap (waveform 1), and one that goes on for
 *              longer than a tap the waveform Android loops for vibrations (11), until it ends -- or
 *              for HAPTIC_MAX_MS at most, after which the motor rests for as long before it plays
 *              again. Gain follows how loud iOS's waveform is. HK tops out at its stock 0x80;
 *              UMI tops out at 0x40 after the AW8697 reported a boost short-circuit at 0x60. Both taper
 *              to five eighths of their limit for the softest input (gain_for()).
 *              haptic_tap_wave=N: a tap plays the RAM's waveform N (1..10) instead of 1;
 *              haptic_tap_floor=P: the softest taps at P % of the limit instead of five eighths (11-28).
 *              11-29, the owner's pick, the UMI defaults: waveform 2, every tap at the limit, the limit 0x80 and
 *              the boost at the K40's own Android's setting, after a warm-up (hakios_haptic_init()).
 *
 * UMI selects the separate AW8697 path with umi_haptic=1..5. QUP11 is on GPIO 60/61,
 * reset GPIO 130, and the south TLMM tile is at 0x0f500000. Firmware is UMI's /vendor/firmware/aw8697_haptic.bin. Levels 1..4
 * probe, configure/load, and play a short test effect; level 5 runs the same iOS actuator service.
 *
 * Limits, whatever asks: Android's own boost and drive levels and waveforms; its gain 0x80 on
 * HK and UMI's safer ceiling of 0x40. No effect is longer than HAPTIC_MAX_MS, and the
 * chip is told to stop and put into standby when that is over whether it has stopped or not; any
 * fault the chip reports (under-
 * voltage, over-current, over-temperature, the boost's short circuit or over-voltage), a write that
 * does not read back or a byte nobody acknowledges, and the chip is put into reset and nothing more
 * is done for the rest of the run. At the run's end (and on a panic's way out) the chip goes back
 * into reset. Nothing is written anywhere but to the chip's registers and its RAM.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.idle.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/hakios.audio.h>
#include <sys/hakios.input.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);
extern void thread_set_thread_name(thread_t thread, const char *name);

static vm_offset_t tlmm;
static uint32_t level;
static bool broken, released, leaving, umi_chip;
static bool wait_standby(unsigned ms);
static bool start_waveform(unsigned waveform, bool forever, uint8_t gain);
static bool umi_stop_waveform(void);

/* every line to the loader's log as well (and to the console when that may be written) */
static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (!leaving && ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
	return length;
}

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static void
spin_us(uint32_t us)
{
	uint64_t until;

	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &until);
	until += mach_absolute_time();
	while (mach_absolute_time() < until) {
	}
}

static void
wait_ms(uint32_t ms)
{
	if (leaving) {
		spin_us(ms * 1000);
	} else {
		delay_for_interval(ms, NSEC_PER_MSEC);
	}
}

/* ---- pins ------------------------------------------------------------------------------------------ */

#define TLMM_PHYS               0x0f100000UL
#define TLMM_UMI_PHYS           0x0f500000UL
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))         /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)     /* bit 0 in, bit 1 out */
#define CFG_PULL_UP             3
#define CFG_OUTPUT              (1u << 9)

#define PIN_SDA                 36      /* HK I2C pins */
#define PIN_SCL                 37
#define UMI_PIN_SDA             60      /* SM8250 QUP11 pins from UMI DTB */
#define UMI_PIN_SCL             61
#define PIN_RESET               35
#define PIN_INT                 18

static unsigned
data_gpio(void)
{
	return umi_chip ? UMI_PIN_SDA : PIN_SDA;
}

static unsigned
clock_gpio(void)
{
	return umi_chip ? UMI_PIN_SCL : PIN_SCL;
}

static unsigned
reset_gpio(void)
{
	return umi_chip ? 130 : PIN_RESET;
}

static unsigned
interrupt_gpio(void)
{
	return umi_chip ? 129 : PIN_INT;
}

static void
show_pins(void)
{
	const struct {
		unsigned pin;
		const char *what;
	} pins[] = { { data_gpio(), "I2C data" }, { clock_gpio(), "I2C clock" }, { reset_gpio(), "reset" },
	    { interrupt_gpio(), "interrupt" } };

	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		uint32_t cfg = rd(GPIO_CFG(pins[i].pin)), io = rd(GPIO_IO(pins[i].pin));

		say("haptic: gpio%u (%s): function %u, pull %u, %u mA, %s, reads %u\n", pins[i].pin, pins[i].what, (cfg >> 2) & 15,
		    cfg & 3, (((cfg >> 6) & 7) + 1) * 2, (cfg & CFG_OUTPUT) ? (io & 2 ? "drives high" : "drives low") : "input", io & 1);
	}
}

/* the reset pin as an output of the GPIO function, driving `high' (2 mA, no pull, as Android has it) */
static void
reset_pin(bool high)
{
	unsigned pin = reset_gpio();
	wr(GPIO_IO(pin), high ? 2 : 0);
	wr(GPIO_CFG(pin), CFG_OUTPUT);
	released = high;
}

/* ---- I2C by hand (as in hakios.speaker.c) ---------------------------------------------------------- */

static void
half_bit(void)
{
	spin_us(5);                     /* 100 kHz at most */
}

/*
 * The bus's timing as hakios.speaker.c's (umi_i2c_careful; haptic_i2c_fix=0: as it was before 2026-11-03): a change
 * of a line read back before its delay counts, the clock low a whole low time before a repeated START (it went up
 * within a microsecond of the ACK's clock, and a chip may then miss the START and take the read for a write), the
 * data line seen high before the clock goes up.
 */
static bool careful = true;

static void
line(unsigned pin, bool high)
{
	wr(GPIO_IO(pin), 0);
	wr(GPIO_CFG(pin), CFG_PULL_UP | (high ? 0 : CFG_OUTPUT));
	if (careful) {
		(void) rd(GPIO_CFG(pin));       /* (the write has reached the pin once this read is back) */
	}
}

static bool
level_of(unsigned pin)
{
	return rd(GPIO_IO(pin)) & 1;
}

static void
clock_up(void)
{
	line(clock_gpio(), true);
	for (unsigned stretched = 0; !level_of(clock_gpio()) && stretched < 100; stretched++) {
		half_bit();
	}
}

static void
i2c_start(void)
{
	if (careful) {
		half_bit();                     /* (the clock low a whole low time: an ACK before is let go of) */
		line(data_gpio(), true);
		for (unsigned waited = 0; !level_of(data_gpio()) && waited < 20; waited++) {
			half_bit();
		}
		spin_us(1);
		clock_up();
	} else {
		line(data_gpio(), true);
		line(clock_gpio(), true);
	}
	half_bit();
	line(data_gpio(), false);
	half_bit();
	line(clock_gpio(), false);
	half_bit();
}

static void
i2c_stop(void)
{
	line(data_gpio(), false);
	half_bit();
	if (careful) {
		clock_up();
	} else {
		line(clock_gpio(), true);
	}
	half_bit();
	line(data_gpio(), true);
	half_bit();
}

static bool
i2c_bit(bool out)
{
	bool in;

	line(data_gpio(), out);
	half_bit();
	clock_up();
	half_bit();
	in = level_of(data_gpio());
	line(clock_gpio(), false);
	if (careful) {
		spin_us(1);                     /* (the data line held past the clock's fall before it changes) */
	}
	return in;
}

static bool
i2c_write(uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		i2c_bit((byte >> bit) & 1);
	}
	return !i2c_bit(true);
}

static uint8_t
i2c_read(bool more)
{
	uint8_t byte = 0;

	for (int bit = 7; bit >= 0; bit--) {
		byte = (uint8_t)(byte << 1 | i2c_bit(true));
	}
	i2c_bit(!more);
	return byte;
}

static uint32_t taken_cfg[2], taken_io[2];

static bool
bus_take(void)
{
	taken_cfg[0] = rd(GPIO_CFG(data_gpio()));
	taken_cfg[1] = rd(GPIO_CFG(clock_gpio()));
	taken_io[0] = rd(GPIO_IO(data_gpio()));
	taken_io[1] = rd(GPIO_IO(clock_gpio()));
	line(data_gpio(), true);
	line(clock_gpio(), true);
	half_bit();
	if (!level_of(data_gpio()) || !level_of(clock_gpio())) {
		wr(GPIO_IO(data_gpio()), taken_io[0] & 2);
		wr(GPIO_IO(clock_gpio()), taken_io[1] & 2);
		wr(GPIO_CFG(data_gpio()), taken_cfg[0]);
		wr(GPIO_CFG(clock_gpio()), taken_cfg[1]);
		say("haptic: the I2C bus is not at rest (gpio%u reads %u, gpio%u reads %u): not touched\n", data_gpio(),
		    level_of(data_gpio()), clock_gpio(), level_of(clock_gpio()));
		return false;
	}
	return true;
}

static void
bus_give_back(void)
{
	wr(GPIO_IO(data_gpio()), taken_io[0] & 2);
	wr(GPIO_IO(clock_gpio()), taken_io[1] & 2);
	wr(GPIO_CFG(data_gpio()), taken_cfg[0]);
	wr(GPIO_CFG(clock_gpio()), taken_cfg[1]);
}

#define AW_ADDRESS              0x5a

/* `count' 8-bit registers from `reg' on (the chip's address counts up, but for its RAM data port) */
static bool
regs_read(uint8_t reg, uint8_t *values, unsigned count)
{
	bool answered;

	if (!bus_take()) {
		return false;
	}
	i2c_start();
	answered = i2c_write(AW_ADDRESS << 1) && i2c_write(reg);
	if (answered) {
		i2c_start();
		answered = i2c_write(AW_ADDRESS << 1 | 1);
	}
	for (unsigned i = 0; answered && i < count; i++) {
		values[i] = i2c_read(i + 1 < count);
	}
	i2c_stop();
	bus_give_back();
	return answered;
}

static bool
regs_write(uint8_t reg, const uint8_t *values, unsigned count)
{
	bool answered;

	if (!bus_take()) {
		return false;
	}
	i2c_start();
	answered = i2c_write(AW_ADDRESS << 1) && i2c_write(reg);
	for (unsigned i = 0; answered && i < count; i++) {
		answered = i2c_write(values[i]);
	}
	i2c_stop();
	bus_give_back();
	return answered;
}

/* ---- the chip -------------------------------------------------------------------------------------- */

#define AW_RSTCFG               0x00            /* 0xaa: a soft reset */
#define AW_SYSST                0x01
#define AW_SYSINT               0x02            /* read: cleared */
#define AW_SYSINTM              0x03
#define AW_PLAYCFG1             0x06            /* [7] boost on, [6:0] its voltage */
#define AW_PLAYCFG2             0x07            /* the gain */
#define AW_PLAYCFG3             0x08            /* [1:0] the play mode: 0 RAM */
#define AW_PLAYCFG4             0x09            /* [1] stop, [0] go */
#define AW_WAVCFG1              0x0a            /* the first waveform to play, 1..127 (0: the end) */
#define AW_WAVCFG2              0x0b
#define AW_WAVCFG9              0x12            /* [7:4] how often the first is repeated, 15: until told to stop */
#define AW_BASEADDRH            0x2d
#define AW_BASEADDRL            0x2e
#define AW_GLBRD5               0x3f            /* [3:0] the state: 0 standby */
#define AW_RAMADDRH             0x40
#define AW_RAMADDRL             0x41
#define AW_RAMDATA              0x42
#define AW_SYSCTRL3             0x45            /* [5] standby, [2] the RAM open for loading */
#define AW_TMCFG                0x5b            /* 0x7d opens the analog registers 0x70.. for writing, 0 closes them */
#define AW_TRIM_LRA             0x79            /* the motor's f0 calibration */
#define AW_CHIPIDH              0x57
#define AW_CHIPIDL              0x58
#define AW_CHIPID               0x9270

#define SYSINT_FAULTS           0xe6            /* boost short circuit and over-voltage, under-voltage, over-current, over-temperature */
#define HAPTIC_MAX_MS           1000
#define UMI_HAPTIC_MAX_GAIN     0x40            /* the 0x60 gain tripped AW8697 boost short-circuit protection */

/*
 * (11-29, N45) The K40's own Android leaves the AW8697 at DATDBG (gain) 0x80 and BSTDBG4 0x62 (BST_VO 0x11); the
 * UMI path writes UMI's (the Mi 10's) BST_VO 0x0c and caps the gain at 0x40 -- a lower boost voltage than this
 * phone's own software and half its gain. Boot-args:
 *   haptic_bst_vo=N   BST_VO N, 0x0c..0x11 (0x11: what the K40's Android leaves)
 *   haptic_cap=G      the gain's cap G, 1..0x80 (0x80: the K40's Android's gain)
 * Since 11-29 (the owner's pick, hakios_haptic_init()) 0x11 and 0x80 are the defaults on this phone, with the
 * warm-up; the values below are the old ones, put back by haptic_bst_vo=0x0c haptic_cap=0x40.
 */
static uint32_t umi_bst_vo = 0x0c;
/*
 * (2026-12-07, issue #5 by @quanliew28) The AW8697's 0x5b is TRIM_LRA, the motor's resonance trim from its own f0
 * calibration -- each phone's differs (Android: /mnt/vendor/persist/haptics/vib_cal_f0, the value in the chip's
 * 0x5b as Android leaves it). 0x05 is UMI's (the Mi 10's) and works on the owner's K40; a POCO F3 with 0x0a tripped
 * BOOST SHORT CIRCUIT on every tap. haptic_trim=N (0..0x3f) writes N instead; the kit puts the phone's own there.
 */
static uint32_t umi_trim = 0x05;
static uint32_t umi_cap = UMI_HAPTIC_MAX_GAIN;
static bool faulted;                    /* (given up on because the chip reported a fault: serve() may set it up again) */
/*
 * (2026-12-07, issue #5) haptic_bst_ignore=1: a BOOST SHORT CIRCUIT flag alone (0x80, no other fault) is said and played
 * through instead of putting the chip into reset. On a POCO F3 the chip raises it in Android too, with Android's own
 * driver: SYSINT read 0x81 after the first vibration after set-up, 0x01 after every later one, and the motor runs --
 * Android masks it (SYSINTM 0xb9) and never looks. Here every reset made the next tap a first one again, so the flag
 * came back at each and recover() gave up after three. Any other fault still stops the chip.
 */
static uint32_t haptic_bst_ignore;
static unsigned bst_ignored;

static void
give_up(const char *why)
{
	broken = true;
	say("haptic: %s: THE CHIP IS PUT INTO RESET (gpio%u low) and nothing more is done\n", why, reset_gpio());
	if (tlmm != 0) {
		reset_pin(false);
	}
}

static bool
get(uint8_t reg, uint8_t *value)
{
	if (!regs_read(reg, value, 1)) {
		say("haptic: %#04x NOT READ\n", reg);
		return false;
	}
	return true;
}

/* One register written and read back. */
static bool
put(uint8_t reg, uint8_t value)
{
	uint8_t after = 0;

	if (broken) {
		return false;
	}
	if (!regs_write(reg, &value, 1)) {
		say("haptic: %#04x <- %#04x NOT ACKNOWLEDGED\n", reg, value);
		give_up("a write was not acknowledged");
		return false;
	}
	if (!regs_read(reg, &after, 1)) {
		give_up("a register could not be read back");
		return false;
	}
	say("haptic: %#04x <- %#04x, reads %#04x%s\n", reg, value, after, after == value ? "" : ": NOT AS WRITTEN");
	if (after != value) {
		give_up("a register did not read back as written");
		return false;
	}
	return true;
}

/* The chip's interrupt flags (reading clears them): false, and the chip given up on, if one is a fault. */
static bool
healthy(const char *when)
{
	uint8_t flags = 0;

	if (!get(AW_SYSINT, &flags)) {
		give_up("the flags could not be read");
		return false;
	}
	if ((flags & SYSINT_FAULTS) == 0x80 && haptic_bst_ignore) {
		if (bst_ignored++ < 8) {
			say("haptic: %s: the chip reports %#04x: BOOST SHORT CIRCUIT alone -- played through (haptic_bst_ignore, %u)\n",
			    when, flags, bst_ignored);
		}
		return true;
	}
	if (flags & SYSINT_FAULTS) {
		int mv, ma, c, status, soc;

		say("haptic: %s: the chip reports %#04x:%s%s%s%s%s\n", when, flags, flags & 0x80 ? " BOOST SHORT CIRCUIT" : "",
		    flags & 0x40 ? " BOOST OVER-VOLTAGE" : "", flags & 0x20 ? " UNDER-VOLTAGE" : "", flags & 0x04 ? " OVER-CURRENT" : "",
		    flags & 0x02 ? " OVER-TEMPERATURE" : "");
		/*
		 * (12-02) The boost faults come in stretches of hours -- the 12-01 day, 12-02 from 03:22 -- with the same kernel,
		 * arguments and chip set-up as runs without any; most of the faulty ones began near a full battery on the
		 * computer's USB. So each fault says what the battery and the charger were doing (the DSP's last report).
		 */
		hakios_battery_now(&mv, &ma, &c, &status, &soc);
		say("haptic: at that fault the battery: %d mV, %d mA, %d C, %d%%, status %d (1 charging, 2 discharging, "
		    "3 not charging, 4 full)\n", mv, ma, c, soc, status);
		faulted = (flags & SYSINT_FAULTS) == 0x80;      /* (a boost short circuit alone: see recover()) */
		give_up("a fault");
		return false;
	}
	return true;
}

/* Android's registers as its driver leaves them, read from the phone's sysfs (fw-haptic/android/haptic-sysfs.txt) */
static const uint8_t android_regs[0x7d] = {
	[0x00] = 0x82, [0x01] = 0x10, [0x02] = 0x11, [0x03] = 0x59, [0x04] = 0x09, [0x05] = 0x00, [0x06] = 0x47, [0x07] = 0x80,
	[0x08] = 0x07, [0x09] = 0x00, [0x0a] = 0x0b, [0x12] = 0xf0, [0x18] = 0x1e, [0x19] = 0x8d, [0x1a] = 0x71, [0x1b] = 0x06,
	[0x1c] = 0x58, [0x1d] = 0xcf, [0x1e] = 0x28, [0x1f] = 0x04, [0x20] = 0x06, [0x21] = 0x08, [0x22] = 0x0c, [0x23] = 0x0c,
	[0x24] = 0x62, [0x25] = 0x08, [0x26] = 0xa0, [0x27] = 0x08, [0x28] = 0x8c, [0x2d] = 0x08, [0x2f] = 0x46, [0x33] = 0x01,
	[0x34] = 0x01, [0x35] = 0x01, [0x36] = 0x02, [0x37] = 0x02, [0x38] = 0x02, [0x3b] = 0x05, [0x3c] = 0x08, [0x3e] = 0x1b,
	[0x40] = 0x08, [0x41] = 0x03, [0x45] = 0x12, [0x46] = 0x09, [0x47] = 0x5a, [0x49] = 0x28, [0x4a] = 0xbf, [0x4b] = 0x32,
	[0x4d] = 0x24, [0x4e] = 0x04, [0x4f] = 0x0a, [0x51] = 0x07, [0x57] = 0x92, [0x58] = 0x70, [0x59] = 0x04, [0x5a] = 0x98,
	[0x5d] = 0xf5, [0x5e] = 0x0d, [0x5f] = 0xf5, [0x60] = 0x41, [0x61] = 0xf6, [0x62] = 0x5c, [0x63] = 0x0e, [0x64] = 0xf9,
	[0x68] = 0x05, [0x69] = 0x21, [0x6b] = 0x02, [0x6c] = 0x15, [0x6d] = 0x89, [0x6e] = 0xc2, [0x6f] = 0x48, [0x70] = 0x0f,
	[0x71] = 0x93, [0x72] = 0x69, [0x73] = 0xa4, [0x74] = 0x89, [0x75] = 0x88, [0x77] = 0x40, [0x79] = 0x0d,
};

/* What the chip holds now, against Android's (registers 0x00..0x7c; 0x32 and 0x42 are data ports, not read). */
static void
show_registers(void)
{
	unsigned differ = 0;
	if (umi_chip) {
		static const uint8_t registers[] = {
			0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x07, 0x08, 0x0f, 0x20, 0x21, 0x22, 0x23, 0x24,
			0x25, 0x26, 0x2e, 0x34, 0x39, 0x3a, 0x40, 0x41, 0x46,
		};

		for (unsigned i = 0; i < sizeof(registers); i++) {
			uint8_t value = 0;
			if (regs_read(registers[i], &value, 1)) {
				say("haptic: AW8697 register %#04x = %#04x\n", registers[i], value);
			} else {
				say("haptic: AW8697 register %#04x NOT READ\n", registers[i]);
				return;
			}
		}
		return;
	}

	for (unsigned reg = 0; reg <= 0x7c; reg++) {
		uint8_t value = 0;

		if (reg == 0x32 || reg == 0x42) {
			continue;
		}
		if (!regs_read((uint8_t)reg, &value, 1)) {
			say("haptic: %#04x NOT READ\n", reg);
			return;
		}
		if (value != android_regs[reg]) {
			differ++;
			say("haptic: %#04x = %#04x (Android leaves %#04x)\n", reg, value, android_regs[reg]);
		}
	}
	say("haptic: %u registers differ from what Android leaves in them\n", differ);
}

static bool
chip_answers(void)
{
	uint8_t id[2] = { 0, 0 };
	if (umi_chip) {
		if (!regs_read(0x00, id, 1)) {
			say("haptic: nobody answers at %#x on the UMI QUP11 bus gpio%u/%u\n", AW_ADDRESS, data_gpio(), clock_gpio());
			return false;
		}
		say("haptic: the chip at %#x identifies as %#04x%s\n", AW_ADDRESS, id[0], id[0] == 0x97 ? " (AW8697)" :
		    " (not AW8697)");
		return id[0] == 0x97;
	}

	if (!regs_read(AW_CHIPIDH, id, 2)) {
		say("haptic: nobody answers at %#x on the bus of gpio%u/%u\n", AW_ADDRESS, data_gpio(), clock_gpio());
		return false;
	}
	say("haptic: the chip at %#x is %#06x%s\n", AW_ADDRESS, id[0] << 8 | id[1], (id[0] << 8 | id[1]) == AW_CHIPID ? ", an AW86927" :
	    ": NOT THE AW86927 EXPECTED");
	return (id[0] << 8 | id[1]) == AW_CHIPID;
}

/*
 * Android's configuration: the registers its driver sets (and the mainline Linux driver aw86927.c sets the
 * same way), with Android's values -- those that differ from the chip's own after a reset, as the phone
 * showed (haptic=2). Not written: the status and interrupt flags, the RAM's address and data ports, the
 * results of the chip's measurements (0x25..0x28: they do not take what is written, they are what its f0
 * tracking found under Android; 0x4f, 0x51, 0x59, 0x5a likewise), and what is set for each playing (0x08 the mode,
 * 0x0a/0x12 the waveform and its repeats). The values are all read from the chip as Android leaves it.
 */
static const uint8_t android_config[][2] = {
	{ 0x03, 0x59 },         /* the interrupt mask */
	{ 0x06, 0x47 },         /* PLAYCFG1: the boost in bypass, its voltage setting 0x47 (Android's vmax 7938 mV) */
	{ 0x1a, 0x71 },         /* CONTCFG3 */
	{ 0x1d, 0xcf },         /* CONTCFG6: f0 tracking on, the first drive level 0x4f */
	{ 0x1e, 0x28 },         /* CONTCFG7: the second drive level */
	{ 0x2f, 0x46 },         /* the FIFO's thresholds */
	{ 0x36, 0x02 }, { 0x37, 0x02 }, { 0x38, 0x02 },  /* the trigger pins' waveforms (the triggers stay off) */
	{ 0x39, 0x00 }, { 0x3a, 0x00 },  /* ... and off */
	{ 0x46, 0x09 },         /* SYSCTRL4: 24 kHz waveforms, the gain applied as it is */
	{ 0x47, 0x5a },
};
/*
 * ... and the analog ones, behind AW_TMCFG (the boost: skip mode, peak current 3.45 A, peak back, slew).
 * These too are Android's: what the phone's registers hold under Android (they differ from the chip's
 * own after a reset, so Android's driver set them); mainline Linux's aw86927.c sets the same values.
 */
static const uint8_t android_analog[][2] = {
	{ 0x70, 0x0f }, { 0x71, 0x93 }, { 0x72, 0x69 }, { 0x74, 0x89 }, { 0x75, 0x88 },
	{ AW_TRIM_LRA, 0x0d },  /* Android's f0 calibration of this motor (its log: "f0_cali_data = 0x0D") */
};

/* AW8697 (UMI) uses its own register layout; these values follow the device-tree settings and
 * the matching Linux driver's AW8697 9X path. Keep the HK AW86927 table untouched. */
static bool
umi_update_bits(uint8_t reg, uint8_t preserve, uint8_t value)
{
	uint8_t old;
	return get(reg, &old) && put(reg, (uint8_t)((old & preserve) | value));
}

static bool
umi_soft_reset(void)
{
	uint8_t command = 0xaa, id = 0;

	say("haptic: AW8697 software reset, then wait for its VDD and registers\n");
	if (!regs_write(0x00, &command, 1)) {
		say("haptic: AW8697 software reset was not acknowledged\n");
		return false;
	}
	wait_ms(2);
	if (!regs_read(0x00, &id, 1) || id != 0x97) {
		say("haptic: AW8697 software reset read back chip ID %#04x, expected 0x97\n", id);
		return false;
	}
	wait_ms(15);
	return true;
}

static void
umi_report_status(const char *when)
{
	uint8_t status = 0;

	if (get(0x01, &status)) {
		/*
		 * (12-02) In standby SYSST is 0x30 in every run, as found right after the reset (UVLS and FIFO almost empty):
		 * the UVLO bit there is the standby's, not a low supply -- umi_activate() looks at it again once active, and
		 * it is clear then in every run that played. The VBAT measurement above is the supply.
		 */
		say("haptic: %s: AW8697 SYSST=%#04x%s\n", when, status,
		    status & 0x20 ? " (its UVLO bit, as in every standby: checked again once active)" : "");
	}
}

/* The stock driver clears standby-time interrupt latches after entering active mode. UVLO is
 * checked against live SYSST only after that transition, before the GO register can start motion. */
static bool
umi_activate(void)
{
	uint8_t flags = 0, status = 0;

	if (!umi_update_bits(0x04, 0xf2, 0x00)) {                   /* active RAM mode with boost */
		return false;
	}
	if (!get(0x02, &flags)) {
		give_up("standby interrupt flags could not be cleared");
		return false;
	}
	say("haptic: AW8697 cleared standby interrupt flags %#04x on activation\n", flags);
	wait_ms(3);
	if (!get(0x01, &status)) {
		give_up("active AW8697 status could not be read");
		return false;
	}
	if (status & 0x20) {
		say("haptic: active AW8697 SYSST=%#04x still reports UVLO; no waveform will start\n", status);
		give_up("active-mode under-voltage");
		return false;
	}
	return healthy("after UMI AW8697 activation");
}

/* Measure VBAT without starting the actuator. Xiaomi's AW8697 driver scales VBATDET as
 * 6100 mV * code / 256; this distinguishes an actual low supply from a stale UVLO interrupt. */
static bool
umi_measure_vbat(void)
{
	uint8_t control = 0, code = 0;
	bool measured = false, ok = true;

	if (!umi_update_bits(0x04, 0xdf, 0x20)) {                   /* open RAM/measurement block */
		return false;
	}
	if (!get(0x5f, &control)) {
		ok = false;
		goto out;
	}
	control = (uint8_t)((control & 0xfc) | 0x02);             /* DETCTRL.VBAT_GO */
	if (!regs_write(0x5f, &control, 1)) {
		say("haptic: AW8697 VBAT measurement command was not acknowledged\n");
		ok = false;
		goto out;
	}
	for (unsigned i = 0; i < 100; i++) {
		wait_ms(1);
		if (!get(0x5f, &control)) {
			ok = false;
			goto out;
		}
		if ((control & 0x02) == 0) {
			measured = true;
			break;
		}
	}
	if (!get(0x62, &code)) {
		ok = false;
		goto out;
	}
	say("haptic: AW8697 VBAT measurement %s: raw=%#04x, estimated %u mV\n",
	    measured ? "complete" : "timed out", code, 6100u * code / 256u);
	if (!measured) {
		ok = false;
	}
out:
	if (!umi_update_bits(0x5f, 0xfd, 0x00) || !umi_update_bits(0x04, 0xdf, 0x00)) {
		ok = false;
	}
	return ok;
}

/* Match the stock AW8697 driver's non-actuating ADC offset calibration. */
static bool
umi_offset_calibrate(void)
{
	uint8_t control = 0;
	bool measured = false, ok = true;

	if (!umi_update_bits(0x04, 0xdf, 0x20)) {                   /* open RAM/measurement block */
		return false;
	}
	if (!get(0x5f, &control)) {
		ok = false;
		goto out;
	}
	control &= 0xfe;
	control |= 0x01;                                           /* DETCTRL.DIAG_GO */
	if (!regs_write(0x5f, &control, 1)) {
		say("haptic: AW8697 offset calibration command was not acknowledged\n");
		ok = false;
		goto out;
	}
	for (unsigned i = 0; i < 100; i++) {
		wait_ms(1);
		if (!get(0x5f, &control)) {
			ok = false;
			goto out;
		}
		if ((control & 0x01) == 0) {
			measured = true;
			break;
		}
	}
	say("haptic: AW8697 ADC offset calibration %s\n", measured ? "complete" : "timed out");
	if (!measured) {
		ok = false;
	}
out:
	if (!umi_update_bits(0x5f, 0xfe, 0x00) || !umi_update_bits(0x04, 0xdf, 0x00)) {
		ok = false;
	}
	return ok;
}

static bool
umi_configure(void)
{
	say("haptic: configure UMI AW8697 from its stock device tree and driver, keep it in standby\n");
	if (!wait_standby(250) || !umi_measure_vbat() || !put(0x03, 0xff) || /* SYSINTM: polled, no IRQ path */
	    !umi_update_bits(0x04, 0xf0, 0x03) ||                     /* SYSCTRL: explicitly select RAM, boost, standby */
	    !umi_update_bits(0x2e, 0x9f, 0x40) ||                     /* PWMDBG: 24 kHz */
	    !umi_update_bits(0x5f, 0xdf, 0x20) ||                     /* DETCTRL: stock protection mode */
	    !umi_update_bits(0x2d, 0x7f, 0x00) ||                     /* PWMPRC: stock protection setting */
	    !umi_update_bits(0x3e, 0x7f, 0x00) ||                     /* PRLVL: stock protection setting */
	    !umi_update_bits(0x66, 0xbf, 0x40) ||                     /* ADCTEST: hardware VBAT compensation */
	    !put(0x31, 0x30) || !put(0x32, 0xeb) || !put(0x33, 0xd4) || /* UMI's vib_bstdbg */
	    !put(0x4d, 0x12) || !put(0x5d, 0x68) ||                   /* UMI's TSET and R_SPARE */
	    !umi_update_bits(0x35, 0xf3, 0x0c) ||                     /* ANADBG: stock 4.65 A setting */
	    !umi_update_bits(0x34, 0xf8, 0x05) ||                     /* BSTCFG: stock 3.5 A limit */
	    !umi_update_bits(0x47, 0xfb, 0x00) ||                     /* BST_AUTO: stock manual boost */
	    !umi_offset_calibrate() ||
	    !umi_update_bits(0x3a, 0xc1, (uint8_t)(umi_bst_vo << 1)) ||  /* BSTDBG4.BST_VO: 0x0c (UMI), haptic_bst_vo */
	    !put(0x5b, (uint8_t)umi_trim) ||                          /* TRIM_LRA: UMI's 0x05, or haptic_trim (the phone's own) */
	    !put(0x74, 0x00) || !put(0x75, 0x08) || !put(0x76, 0x03) || !put(0x77, 0xf8)) { /* BEMF thresholds */
		return false;
	}
	umi_report_status("after UMI AW8697 configuration");
	return true;                                                /* UVLO latches are checked after activation */
}

static bool
umi_load_waveforms(void)
{
	uint64_t size = 0;
	const uint8_t *file = hakios_wifi_file("aw8697_haptic.bin", &size);
	uint32_t sum = 0, base, length;
	uint8_t address[2], back[64];

	if (file == NULL || size < 8) {
		say("haptic: no UMI aw8697_haptic.bin in fw/ of the small image\n");
		return false;
	}
	for (uint64_t i = 2; i < size; i++) {
		sum += file[i];
	}
	if ((sum & 0xffff) != (uint32_t)(file[0] << 8 | file[1])) {
		say("haptic: UMI AW8697 firmware checksum mismatch (%#x != %#x)\n", sum & 0xffff, file[0] << 8 | file[1]);
		return false;
	}
	base = (uint32_t)(file[2] << 8 | file[3]);
	length = (uint32_t)size - 4;
	if (base < 0x100 || (uint64_t)base + length > 0x2000) {
		say("haptic: UMI AW8697 firmware range %#x+%#x exceeds its RAM\n", base, length);
		return false;
	}
	say("haptic: UMI AW8697 RAM firmware: %u bytes from %#x\n", length, base);
	if (!wait_standby(250) || !umi_update_bits(0x04, 0xdf, 0x20)) { /* SYSCTRL.RAMINIT */
		give_up("UMI AW8697 RAM could not be opened");
		return false;
	}
	address[0] = (uint8_t)(base >> 8);
	address[1] = (uint8_t)base;
	if (!put(0x21, address[0]) || !put(0x22, address[1]) ||       /* BASE_ADDRH/L */
	    !put(0x23, (uint8_t)((base >> 2) >> 8)) || !put(0x24, (uint8_t)(base >> 2)) ||
	    !put(0x25, (uint8_t)((base - (base >> 2)) >> 8)) || !put(0x26, (uint8_t)(base - (base >> 2))) ||
	    !regs_write(0x40, address, 2)) {                          /* RAMADDRH/L */
		give_up("UMI AW8697 RAM address could not be set");
		return false;
	}
	for (uint32_t at = 0; at < length; at += 32) {
		unsigned n = length - at < 32 ? length - at : 32;
		if (!regs_write(0x42, file + 4 + at, n)) {                 /* RAMDATA */
			give_up("UMI AW8697 RAM could not be written");
			return false;
		}
	}
	if (!regs_write(0x40, address, 2)) {
		give_up("UMI AW8697 RAM readback address could not be set");
		return false;
	}
	for (uint32_t at = 0; at < length; at += sizeof(back)) {
		unsigned n = length - at < sizeof(back) ? length - at : sizeof(back);
		if (!regs_read(0x42, back, n) || memcmp(back, file + 4 + at, n) != 0) {
			say("haptic: UMI AW8697 RAM differs at %#x\n", base + at);
			give_up("UMI AW8697 waveforms did not load");
			return false;
		}
	}
	if (!umi_update_bits(0x04, 0xdf, 0x00)) {                    /* RAMINIT off */
		give_up("UMI AW8697 RAM could not be closed");
		return false;
	}
	say("haptic: UMI AW8697 waveforms loaded and verified\n");
	umi_report_status("after loading UMI AW8697 waveforms");
	return true;                                                /* loading is done in standby, no motor output */
}

/* The analog registers opened or closed for writing (AW_TMCFG reads back as 0 either way: what tells is that the writes stick). */
static bool
unlock(bool open)
{
	uint8_t value = open ? 0x7d : 0x00;

	if (broken || !regs_write(AW_TMCFG, &value, 1)) {
		give_up("the analog registers could not be opened");
		return false;
	}
	say("haptic: %#04x <- %#04x (the analog registers %s)\n", AW_TMCFG, value, open ? "opened" : "closed");
	return true;
}

static bool
configure(void)
{
	if (umi_chip) {
		return umi_configure();
	}
	say("haptic: Android's configuration is written\n");
	for (unsigned i = 0; i < sizeof(android_config) / sizeof(android_config[0]); i++) {
		if (!put(android_config[i][0], android_config[i][1])) {
			return false;
		}
	}
	if (!unlock(true)) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(android_analog) / sizeof(android_analog[0]); i++) {
		if (!put(android_analog[i][0], android_analog[i][1])) {
			(void)unlock(false);
			return false;
		}
	}
	return unlock(false) && healthy("after the configuration");
}

static uint32_t states_seen;           /* the GLBRD5 states seen by the last wait, a bit each */

/* until the chip says it is in standby (GLBRD5 state 0), at most `ms' */
static bool
wait_standby(unsigned ms)
{
	states_seen = 0;
	for (unsigned waited = 0; waited <= ms; waited += 2) {
		uint8_t state = 0xff;

		if (!get(umi_chip ? 0x46 : AW_GLBRD5, &state)) {
			return false;
		}
		states_seen |= 1u << (state & 0x0f);
		if ((state & 0x0f) == 0) {
			return true;
		}
		wait_ms(2);
	}
	return false;
}

/*
 * Android's waveforms into the chip's RAM: the file is a checksum (16 bits, of all that follows), the
 * address the RAM's contents begin at (0x0800), and those contents -- a version byte, the start and end
 * address of each waveform, the waveforms. Written through the data port with the address counting up,
 * then read back the same way and compared.
 */
static bool
load_waveforms(void)
{
	uint64_t size = 0;
	if (umi_chip) {
		return umi_load_waveforms();
	}
	const uint8_t *file = hakios_wifi_file("aw8697_haptic.bin", &size);
	uint32_t sum = 0, base, length;
	uint8_t address[2], back[64];

	if (file == NULL || size < 8) {
		say("haptic: no aw8697_haptic.bin in fw/ of the small image (fw-haptic/ when it is built)\n");
		return false;
	}
	for (uint64_t i = 2; i < size; i++) {
		sum += file[i];
	}
	if ((sum & 0xffff) != (uint32_t)(file[0] << 8 | file[1])) {
		say("haptic: aw8697_haptic.bin does not add up (%#x, it says %#x): not loaded\n", sum & 0xffff, file[0] << 8 | file[1]);
		return false;
	}
	base = (uint32_t)(file[2] << 8 | file[3]);
	length = (uint32_t)size - 4;
	say("haptic: Android's waveforms: %u bytes from %#x on, %u waveforms\n", length, base, (unsigned)(((file[5] << 8 | file[6]) -
	    base - 1) / 4));
	if (!wait_standby(250) || !put(AW_SYSCTRL3, (uint8_t)(android_regs[AW_SYSCTRL3] | 0x04))) {
		give_up("the RAM could not be opened");
		return false;
	}
	address[0] = (uint8_t)(base >> 8);
	address[1] = (uint8_t)base;
	if (!put(AW_BASEADDRH, address[0]) || !put(AW_BASEADDRL, address[1]) || !regs_write(AW_RAMADDRH, address, 2)) {
		give_up("the RAM's address could not be set");
		return false;
	}
	for (uint32_t at = 0; at < length; at += 32) {
		unsigned n = length - at < 32 ? length - at : 32;

		if (!regs_write(AW_RAMDATA, file + 4 + at, n)) {
			give_up("the RAM could not be written");
			return false;
		}
	}
	if (!regs_write(AW_RAMADDRH, address, 2)) {
		give_up("the RAM's address could not be set again");
		return false;
	}
	for (uint32_t at = 0; at < length; at += sizeof(back)) {
		unsigned n = length - at < sizeof(back) ? length - at : sizeof(back);

		if (!regs_read(AW_RAMDATA, back, n) || memcmp(back, file + 4 + at, n) != 0) {
			say("haptic: the RAM reads back differently at %#x\n", base + at);
			give_up("the waveforms did not load");
			return false;
		}
	}
	if (!put(AW_SYSCTRL3, android_regs[AW_SYSCTRL3])) {
		return false;
	}
	say("haptic: Android's waveforms are in the chip's RAM and read back as written\n");
	return healthy("after the waveforms");
}

/* One waveform played once (Android's effect `effect' - 1), stopped at HAPTIC_MAX_MS at the latest. */
static bool
play_effect(unsigned effect)
{
	uint64_t began = mach_absolute_time(), ended;
	bool done;
	if (umi_chip) {
		uint32_t gain = 0x40;

		(void)PE_parse_boot_argn("haptic_gain", &gain, sizeof(gain));
		if (umi_chip && gain > umi_cap) {
			gain = umi_cap;
		}
		say("haptic: UMI AW8697 waveform %u is played at diagnostic gain %#x\n", effect, gain);
		if (!start_waveform(effect, false, (uint8_t)gain) || !healthy("before UMI playback")) {
			return false;
		}
		wait_ms(2);
		done = wait_standby(HAPTIC_MAX_MS);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ended);
		if (!done) {
			say("haptic: UMI waveform is still playing at %u ms; stopping it\n", HAPTIC_MAX_MS);
			if (!umi_stop_waveform()) {
				return false;
			}
		}
		say("haptic: UMI waveform returned to standby after %llu ms\n", ended / NSEC_PER_MSEC);
		return healthy("after UMI playback");
	}

	say("haptic: waveform %u is played once, at Android's gain %#x\n", effect, android_regs[AW_PLAYCFG2]);
	if (!wait_standby(250) || !put(AW_PLAYCFG3, 0x04) || !put(AW_WAVCFG1, (uint8_t)effect) || !put(AW_WAVCFG2, 0x00) ||
	    !put(AW_WAVCFG9, 0x00) || !put(AW_PLAYCFG2, android_regs[AW_PLAYCFG2]) || !healthy("before playing")) {
		return false;
	}
	{
		uint8_t go = 0x01;

		if (!regs_write(AW_PLAYCFG4, &go, 1)) {
			give_up("the start was not acknowledged");
			return false;
		}
	}
	wait_ms(2);
	done = wait_standby(HAPTIC_MAX_MS);
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &ended);
	if (!done) {
		uint8_t stop = 0x02;

		say("haptic: STILL PLAYING after %u ms: stopped\n", HAPTIC_MAX_MS);
		(void)regs_write(AW_PLAYCFG4, &stop, 1);
		if (!wait_standby(50)) {
			give_up("it does not stop");
			return false;
		}
	}
	say("haptic: the waveform has played: back in standby after %llu ms (states seen meanwhile: %#x, a bit each; 0 is "
	    "standby)\n", ended / NSEC_PER_MSEC, states_seen);
	return healthy("after playing");
}

/* ---- haptic=5: the motor for iOS ------------------------------------------------------------------- */

#define ACTIVE_US               30000           /* a write that was not silence counts for this long */
#define SILENT_BELOW            256             /* of 32768: samples no larger are silence */
#define TAP_US                  60000           /* longer than this, and it is a vibration, not a tap */
#define SETTLE_US               8000            /* how long iOS's waveform is listened to before a tap: its loudness */
#define FOLLOW_US               20000           /* how often a vibration's strength follows iOS's */

#define TOLD_EVENTS             24              /* the first so many taps and vibrations are each said */

static volatile uint64_t heard_us;              /* when the last write that was not silence came */
static volatile uint64_t quiet_us;              /* when the last write that was silence came */
static volatile uint64_t onset_us;              /* when iOS's last waveform began: the first write not silence after a pause */
static volatile uint32_t heard_peak;            /* the largest sample of that waveform, or since the service last looked */
static uint64_t written_frames;
static unsigned taps, loops, capped;            /* what has been played, for the run's end */
/*
 * (11-23, WEEK-1121 N18) boot-arg haptic_idle=N (1..1000 ms): serve() looks every 4 ms even with nothing playing (~225
 * wakes a second on an idle phone, census 212837). With N, while it is IDLE and nothing has been heard for ACTIVE_US,
 * it waits on onset_us for up to N ms instead: a write that begins a waveform wakes it at once (haptic_wake), and from
 * there it looks every 4 ms as before -- a tap still starts SETTLE_US after its onset. 0 / absent, the default: every
 * 4 ms, the old way.
 */
static uint32_t haptic_idle_ms;

static void
haptic_wake(void)
{
	if (haptic_idle_ms != 0) {
		thread_wakeup((event_t)&onset_us);
	}
}

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}

/* From the audio server's I/O thread: never waits. */
static int
haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t samples[256];
	int error = 0;

	while (uio_resid(uio) >= 2) {
		user_ssize_t bytes = uio_resid(uio);
		uint32_t peak = 0;

		if (bytes > (user_ssize_t)sizeof(samples)) {
			bytes = sizeof(samples);
		}
		bytes &= ~(user_ssize_t)1;
		if ((error = uiomove((caddr_t)samples, (int)bytes, uio)) != 0) {
			break;
		}
		for (unsigned i = 0; i < bytes / 2; i++) {
			uint32_t v = samples[i] < 0 ? (uint32_t)-(int32_t)samples[i] : (uint32_t)samples[i];

			peak = v > peak ? v : peak;
		}
		written_frames += (uint64_t)bytes / 2;
		if (peak > SILENT_BELOW) {
			uint64_t now = now_us();
			bool began = heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US;

			if (began) {
				onset_us = now;
				heard_peak = 0;
			}
			heard_us = now;
			if (peak > heard_peak) {
				heard_peak = peak;
			}
			if (began) {
				haptic_wake();
			}
		} else {
			quiet_us = now_us();
		}
	}
	return error;
}

/*
 * A test's stand-in for iOS's waveform (hakios.mic.c, mic_tap=1: the microphone hears the motor): as if
 * a write of this loudness (of 32767) had just come, or silence for 0. The service plays it with all its
 * own limits, as it plays iOS's.
 */
void
hakios_haptic_pretend(uint32_t peak)
{
	uint64_t now = now_us();

	if (peak <= SILENT_BELOW) {
		quiet_us = now;
		return;
	}
	bool began = heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US;

	if (began) {
		onset_us = now;
		heard_peak = 0;
	}
	heard_us = now;
	if (peak > heard_peak) {
		heard_peak = peak;
	}
	if (began) {
		haptic_wake();
	}
}

static int
haptic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw haptic_cdevsw = {
	.d_open = haptic_open, .d_close = haptic_open, .d_read = eno_rdwrt, .d_write = haptic_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool
umi_start_waveform(unsigned waveform, bool forever, uint8_t gain)
{
	uint8_t go = 1;
	if (!wait_standby(250) || !put(0x07, (uint8_t)waveform) || !put(0x08, 0) ||
	    !put(0x0f, forever ? 0xf0 : 0x00) ||                        /* WAVSEQ1/2 and WAVLOOP1 */
	    !umi_activate() ||
	    !umi_update_bits(0x3a, 0xc1, (uint8_t)(umi_bst_vo << 1)) || !put(0x39, gain)) {  /* BSTDBG4 and DATDBG, after RAM mode is active */
		return false;
	}
	if (!regs_write(0x05, &go, 1)) {                               /* GO */
		give_up("UMI AW8697 playback did not start");
		return false;
	}
	return true;
}

static bool
umi_stop_waveform(void)
{
	uint8_t stop = 0;
	if (!regs_write(0x05, &stop, 1) || !wait_standby(100)) {
		give_up("UMI AW8697 did not stop");
		return false;
	}
	if (!umi_update_bits(0x04, 0xf0, 0x01) || !wait_standby(50)) {
		give_up("UMI AW8697 did not return to standby");
		return false;
	}
	return true;
}

/* Start a waveform without waiting for it: once, or (`forever') until stopped. */
static bool
start_waveform(unsigned waveform, bool forever, uint8_t gain)
{
	uint8_t go = 0x01;
	if (umi_chip) {
		return umi_start_waveform(waveform, forever, gain);
	}

	if (!put(AW_PLAYCFG3, 0x04) || !put(AW_WAVCFG1, (uint8_t)waveform) || !put(AW_WAVCFG2, 0x00) ||
	    !put(AW_WAVCFG9, forever ? 0xf0 : 0x00) || !put(AW_PLAYCFG2, gain)) {
		return false;
	}
	if (!regs_write(AW_PLAYCFG4, &go, 1)) {
		give_up("the start was not acknowledged");
		return false;
	}
	return true;
}

static bool
stop_waveform(void)
{
	uint8_t stop = 0x02;
	if (umi_chip) {
		return umi_stop_waveform();
	}

	if (!regs_write(AW_PLAYCFG4, &stop, 1) || !wait_standby(50)) {
		give_up("it does not stop");
		return false;
	}
	return true;
}

/* the chip's state (GLBRD5: 0 standby, 7 and 11 seen while a waveform plays), 0xff if it cannot be read */
static unsigned
chip_state(void)
{
	uint8_t state = 0xff;

	return get(umi_chip ? 0x46 : AW_GLBRD5, &state) ? state & 0x0f : 0xff;
}

/*
 * How strong to play what iOS plays. iOS drives its Taptic Engine with waveforms far under full
 * scale for most feedbacks (a tap's peak anywhere from 1000 to 33000 of 32768, a vibration's
 * about 17000), and followed in proportion (gain = Android's * peak / full scale) most of them came
 * out at a tenth of Android's gain or less: not felt at all. Android plays its own clicks and
 * vibrations at gain 0x80. UMI's AW8697 reported boost short-circuit protection at gain 0x60, so cap it
 * at 0x40. Use the chip's top gain from a third of full scale up, then taper down to five eighths
 * of it for the softest effects.
 *
 * Boot-arg haptic_tap_floor=P (11-28, N45: the owner found the keyboard's taps "not crisp enough"; iOS plays them
 * softly, so they sat at the floor): the softest effects at P percent of the top instead of five eighths (1..100;
 * 100 = every tap at the top). Never above the top: the cap above stays what it is.
 */
static uint32_t tap_floor_pct;  /* 0: five eighths, the old way */
static unsigned tap_wave = 1;   /* boot-arg haptic_tap_wave: the RAM waveform a tap plays (Android's effect N - 1) */

/*
 * Boot-arg haptic_warm=1 (11-29, N45): one waveform played at a gain nobody feels before iOS gets the motor. With
 * haptic_tap_floor=100 the run's FIRST tap (waveform 1 at 0x40, straight out of the chip's first activation) made
 * the AW8697 report a boost short circuit, twice -- while session A, whose first tap was 0x29, played waveform 1
 * at 0x3e and 0x40 later on without a word. So the first activation is the weak one; this spends it on the loop
 * waveform (11, peak 38 of 127) at gain 0x08 -- 304 against the 4838 of a first tap that played -- and waits for
 * standby. A fault here is handled as any other (the chip into reset, the motor given up).
 */
static uint32_t haptic_warm;

static void
warm_up(void)
{
	if (!start_waveform(11, false, 0x08)) {
		return;
	}
	if (!wait_standby(HAPTIC_MAX_MS)) {
		(void)stop_waveform();
	}
	say("haptic: haptic_warm=1: a warm-up played (waveform 11 at gain 0x08); the chip's state %u\n", chip_state());
}

static uint8_t
gain_for(uint32_t peak)
{
	uint32_t top = umi_chip ? umi_cap : android_regs[AW_PLAYCFG2], third = 32767 / 3;
	uint32_t low = tap_floor_pct ? top * tap_floor_pct / 100 : top * 5 / 8;

	return (uint8_t)(peak >= third ? top : low + (top - low) * peak / third);
}

/*
 * After a boost short circuit (12-01: the run's FIRST tap tripped it in 7 of the day's 8 runs, warm-up and all, at the
 * 11-29 cap 0x80 with BST_VO 0x11; every later tap of 11-29's runs at 0x3e..0x80 played): the chip out of reset and
 * set up again, the cap a step lower (0x80 -> 0x60 -> 0x40), at most HAPTIC_RECOVERIES times a run -- until 12-01 one
 * such report left the whole run without haptics. Any other fault, or an I2C error, still gives the motor up.
 * Boot-arg haptic_recover=0: the old way (given up at once).
 */
#define HAPTIC_RECOVERIES       3
static unsigned recoveries;
static uint32_t haptic_recover = 1;

static bool
recover(void)
{
	uint32_t was_cap = umi_cap;
	bool ready;

	if (!faulted || !umi_chip || !haptic_recover || recoveries >= HAPTIC_RECOVERIES || leaving) {
		return false;
	}
	recoveries++;
	faulted = false;
	broken = false;
	if (umi_cap > 0x40) {
		umi_cap = umi_cap > 0x60 ? 0x60 : 0x40;
	}
	say("haptic: after the boost short circuit: the chip set up again (%u of %u), the gain's cap %#x -> %#x\n", recoveries,
	    HAPTIC_RECOVERIES, was_cap, umi_cap);
	wait_ms(100);                   /* (in reset since the fault; the boost discharged) */
	reset_pin(true);
	wait_ms(8);
	ready = umi_soft_reset() && configure() && load_waveforms();
	if (ready && haptic_warm) {
		warm_up();
	}
	if (!ready || broken) {
		if (!broken) {
			give_up("setting the chip up again failed");
		}
		return false;
	}
	say("haptic: the motor plays again\n");
	return true;
}

static void
serve(void)
{
	enum { IDLE, TAP, LOOP, REST } state = IDLE;
	uint64_t since = 0, rest_until = 0, last_look = 0, tap_onset = 0, followed = 0;
	uint8_t playing_gain = 0;
	unsigned follows = 0;                   /* how often the vibration playing now has changed strength */
	int major = cdevsw_add(-1, &haptic_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL) {
		say("haptic: /dev/hakios-haptic cannot be made\n");
		return;
	}
	say("haptic: THE MOTOR PLAYS WHAT IOS PLAYS ON ITS ACTUATOR (/dev/hakios-haptic) from here on, until the run ends\n");
	if (haptic_idle_ms != 0) {
		say("haptic: with nothing playing it waits for iOS's next waveform, %u ms at most (haptic_idle)\n", haptic_idle_ms);
	}
	for (;;) {
		if (broken) {
			if (!recover()) {
				break;
			}
			state = IDLE;
			tap_onset = onset_us;   /* (what iOS played meanwhile is not played late) */
			continue;
		}
		uint64_t now = now_us();
		bool active = heard_us != 0 && now - heard_us < ACTIVE_US;
		uint32_t peak = heard_peak;
		uint8_t gain = gain_for(peak);

		switch (state) {
		case IDLE:
		case TAP:
			/*
			 * A waveform of iOS's that has begun (after a pause: a tap of a series is a tap of its own) is
			 * a tap -- once its first milliseconds are heard: a waveform begins softly, and they say how
			 * loud it is; one that goes on without a pause, a vibration.
			 */
			if (active && onset_us != tap_onset && now - onset_us >= SETTLE_US) {
				uint64_t began = onset_us;

				if (state == TAP && !wait_standby(0) && !stop_waveform()) {
					break;
				}
				if (!start_waveform(tap_wave, false, gain ? gain : 1)) {
					break;
				}
				state = TAP;
				since = now;
				tap_onset = began;
				taps++;
				if (taps + loops <= TOLD_EVENTS) {
					wait_ms(4);
					say("haptic: tap %u: iOS's waveform peaks at %u of 32768: Android's waveform %u at gain %#04x; the "
					    "chip's state %u\n", taps, peak, tap_wave, gain ? gain : 1, chip_state());
				}
				break;
			}
			if (state == IDLE) {
				break;
			}
			if (active && quiet_us < tap_onset && now - since > TAP_US) {
				if (stop_waveform() && start_waveform(11, true, gain ? gain : 1)) {
					state = LOOP;
					since = followed = now;
					playing_gain = gain ? gain : 1;
					follows = 0;
					loops++;
					heard_peak = 0;
					if (taps + loops <= TOLD_EVENTS) {
						wait_ms(4);
						say("haptic: vibration %u: iOS goes on playing (peak %u): Android's waveform 11 over and over at "
						    "gain %#04x, %u ms at most; the chip's state %u\n", loops, peak, gain ? gain : 1,
						    HAPTIC_MAX_MS, chip_state());
					}
				}
			} else if (!active && now - since > TAP_US) {
				state = wait_standby(0) || stop_waveform() ? IDLE : state;
			}
			break;
		case LOOP:
			/* as strong as iOS's waveform is now (Android's gain at full scale, never more) */
			if (active && now - followed >= FOLLOW_US) {
				followed = now;
				heard_peak = 0;
				if (peak != 0 && (gain > playing_gain + 8 || gain + 8 < playing_gain)) {
					if (!put(umi_chip ? 0x39 : AW_PLAYCFG2, gain)) {
						break;
					}
					playing_gain = gain;
					follows++;
				}
			}
			if (!active || now - since > HAPTIC_MAX_MS * 1000ull) {
				bool cut = now - since > HAPTIC_MAX_MS * 1000ull;

				if (cut) {
					capped++;
					rest_until = now + HAPTIC_MAX_MS * 1000ull;
				}
				if (stop_waveform()) {
					state = rest_until > now ? REST : IDLE;
					if (taps + loops <= TOLD_EVENTS + 1) {
						say("haptic: vibration %u: %s after %llu ms (its strength changed %u times, last to gain %#04x); "
						    "the chip is in standby\n", loops, cut ? "CUT at the limit" : "iOS stopped, and so does the motor",
						    (now - since) / 1000, follows, playing_gain);
					}
				}
			}
			break;
		case REST:
			if (now >= rest_until) {
				state = IDLE;
			}
			break;
		}
		if (state != IDLE && state != REST && now - last_look > 50000) {
			last_look = now;
			if (!healthy("while playing")) {
				continue;       /* (broken: set up again, or given up, at the loop's top) */
			}
		}
		if (haptic_idle_ms != 0 && state == IDLE && !leaving) {
			/* (a waveform begun after `seen` is read wakes it, or is seen before it blocks: none is missed) */
			uint64_t seen = onset_us, heard = heard_us;

			if (heard == 0 || now_us() - heard >= ACTIVE_US) {
				assert_wait_timeout((event_t)&onset_us, THREAD_UNINT, haptic_idle_ms, NSEC_PER_MSEC);
				if (onset_us != seen || heard_us != heard) {
					clear_wait(current_thread(), THREAD_AWAKENED);
				} else {
					(void)thread_block(THREAD_CONTINUE_NULL);
				}
				continue;
			}
		}
		wait_ms(4);
	}
	say("haptic: the motor is given up on (%u taps and %u vibrations played, %u cut at %u ms)\n", taps, loops, capped,
	    HAPTIC_MAX_MS);
}

static void
haptic_thread(__unused void *parameter, __unused wait_result_t result)
{
	unsigned reset = reset_gpio();
	tlmm = ml_io_map(umi_chip ? TLMM_UMI_PHYS : TLMM_PHYS, TLMM_SIZE);
	say("haptic: level %u: %s\n", level, level == 1 ? "a look, reading only" : level == 2 ? "the reset released, registers read" :
	    level == 3 ? "the chip configured and its waveforms loaded, nothing played" : level == 4 ? "one effect played" :
	    "the motor for iOS");
	show_pins();
	if ((umi_chip || level >= 2) && !((rd(GPIO_CFG(reset)) & CFG_OUTPUT) && (rd(GPIO_IO(reset)) & 2))) {
		/* (Android's driver: the pin low, 5 ms, high, and the chip ready for I2C 8 ms later) */
		say("haptic: the reset is released: gpio%u low for 5 ms, then high\n", reset);
		reset_pin(false);
		wait_ms(5);
		reset_pin(true);
		wait_ms(8);
	}
	if (!chip_answers()) {
		say("haptic: (the reset pin %s)\n", (rd(GPIO_CFG(reset)) & CFG_OUTPUT) && (rd(GPIO_IO(reset)) & 2) ?
		    "drives high: the chip should answer" : "does not drive high: the chip is held in reset or not powered");
		if (released) {
			give_up("the chip does not answer");
		}
	} else {
		show_registers();
		if (level >= 3) {
			bool reset_ok = !umi_chip || umi_soft_reset();
			bool ready = reset_ok && configure() && load_waveforms();

			if (ready && level == 4) {
				uint32_t effect = 1;

				PE_parse_boot_argn("haptic_effect", &effect, sizeof(effect));
				if (effect < 1 || effect > 10) {
					effect = 1;     /* (the short ones only) */
				}
				(void)play_effect(effect);
			} else if (ready && level == 5) {
				if (haptic_warm) {
					warm_up();
				}
				serve();
			} else if (!ready && !broken) {
				give_up("configuration or waveform loading failed");
			}
		}
	}
	if (umi_chip && released) {
		reset_pin(false);
		say("haptic: UMI AW8697 held in reset after the diagnostic or service exit\n");
	}
	say("haptic: done\n");
	thread_terminate(current_thread());
}

void
hakios_haptic_init(void)
{
	thread_t thread;

	if (PE_parse_boot_argn("umi_haptic", &level, sizeof(level))) {
		umi_chip = true;
	} else if (!PE_parse_boot_argn("haptic", &level, sizeof(level))) {
		return;
	}
	if (level == 0) {
		return;
	}
	if (level > 5) {
		level = 5;
	}
	if (hakios_idle_arg("haptic_idle", &haptic_idle_ms, HAKIOS_IDLE_HAPTIC) && haptic_idle_ms > 1000) {
		haptic_idle_ms = 1000;
	}
	/*
	 * boot-args haptic_tap_wave=N (1..10, the short RAM waveforms) and haptic_tap_floor=P (gain_for()) -- 11-28, N45,
	 * an A/B by the owner's fingers. 11-29, the owner picked (V5, "this one; make it the default"): on this phone's
	 * AW8697 (UMI path) taps play waveform 2 (it ends dying out: no spring after the tap, which waveform 1 had) with
	 * every tap at the cap, the cap 0x80 and BST_VO 0x11 (the K40's own Android's gain and boost setting), after the
	 * warm-up (haptic_warm). The old way back, each on its own: haptic_tap_wave=1 haptic_tap_floor=0 haptic_cap=0x40
	 * haptic_bst_vo=0x0c haptic_warm=0.
	 */
	if (umi_chip) {
		tap_wave = 2;
		tap_floor_pct = 100;
		umi_cap = 0x80;
		umi_bst_vo = 0x11;
		haptic_warm = 1;
	}
	uint32_t wave = 0;
	if (PE_parse_boot_argn("haptic_tap_wave", &wave, sizeof(wave)) && wave >= 1 && wave <= 10) {
		tap_wave = wave;
		say("haptic: haptic_tap_wave=%u: taps play Android's waveform %u\n", wave, wave);
	}
	(void)PE_parse_boot_argn("haptic_warm", &haptic_warm, sizeof(haptic_warm));
	(void)PE_parse_boot_argn("haptic_recover", &haptic_recover, sizeof(haptic_recover));   /* (recover(): 0 = the old way) */
	if (PE_parse_boot_argn("haptic_bst_ignore", &haptic_bst_ignore, sizeof(haptic_bst_ignore)) && haptic_bst_ignore) {
		say("haptic: haptic_bst_ignore=1: a boost short circuit flag alone is played through, as Android does\n");
	}
	uint32_t v = 0;
	if (PE_parse_boot_argn("haptic_bst_vo", &v, sizeof(v)) && v >= 0x0c && v <= 0x11) {
		umi_bst_vo = v;
		say("haptic: haptic_bst_vo=%#x: the boost's output setting %#x (0x11 the K40's Android's, the default; 0x0c UMI's)\n",
		    v, v);
	}
	if (PE_parse_boot_argn("haptic_trim", &v, sizeof(v)) && v <= 0x3f) {
		umi_trim = v;
		say("haptic: haptic_trim=%#x: the AW8697's resonance trim (TRIM_LRA, 0x5b) %#x -- this motor's own, instead of UMI's 0x05\n",
		    v, v);
	}
	if (PE_parse_boot_argn("haptic_cap", &v, sizeof(v)) && v >= 1 && v <= 0x80) {
		umi_cap = v;
		say("haptic: haptic_cap=%#x: the gain's cap %#x (0x80 the K40's Android's gain, the default; 0x40 before 11-29)\n",
		    v, v);
	}
	if (PE_parse_boot_argn("haptic_tap_floor", &tap_floor_pct, sizeof(tap_floor_pct))) {
		if (tap_floor_pct > 100) {
			tap_floor_pct = 100;
		}
		say("haptic: haptic_tap_floor=%u: the softest taps at %u%% of the top gain (0: five eighths, the old way)\n",
		    tap_floor_pct, tap_floor_pct);
	}
	if (umi_chip) {
		say("haptic: taps: waveform %u, softest at %u%% of the cap %#x, BST_VO %#x, warm-up %s (the owner's 11-29 picks: "
		    "2, 100, 0x80, 0x11, on)\n", tap_wave, tap_floor_pct ? tap_floor_pct : 62, umi_cap, umi_bst_vo,
		    haptic_warm ? "on" : "off");
	}
	uint32_t fix = 1;
	if (PE_parse_boot_argn("haptic_i2c_fix", &fix, sizeof(fix)) && fix == 0) {
		careful = false;
		say("haptic: haptic_i2c_fix=0: the bus's timing as it was before 2026-11-03\n");
	}
	if (kernel_thread_start(haptic_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "haptic:haptic_thread");
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out: the chip back into reset, if it was let out. */
void
hakios_haptic_quiesce(void)
{
	if (released && tlmm != 0) {
		leaving = true;
		reset_pin(false);
		if (level == 5) {
			say("haptic: at the run's end: %u taps and %u vibrations played (%u cut at %u ms), from %llu frames iOS "
			    "wrote; the chip is held in reset\n", taps, loops, capped, HAPTIC_MAX_MS, written_frames);
		}
	}
}
