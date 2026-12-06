/*
 * HakiosBattery: the phone's battery as iOS looks for it, an IOPMPowerSource.
 *
 * powerd finds every service of the class IOPMPowerSource (it calls the first "InternalBattery-0"),
 * listens for its kIOPMMessageBatteryStatusHasChanged and then reads its properties: whether a
 * battery is installed, CurrentCapacity and MaxCapacity (without both it gives up on the battery),
 * whether a charger is connected and charging, voltage, current, cycles, the charger's details.
 * From them it makes the power sources list (IOPSCopyPowerSourcesInfo) and posts its notifications,
 * and everything else follows from that: the status bar's battery, the lock screen's "Charging",
 * the Batteries widget, Settings > Battery.
 *
 * What the values are comes from the audio DSP's battery manager (bsd/dev/hakios.adsp.c,
 * with adsp=1, unless battmgr=0), by way of bsd/dev/hakios.battery.c, which calls
 * HakiosBatteryReport() with every reading; the first one makes the service. Nothing here asks
 * the charger anything or tells it anything.
 *
 * As on Apple's newer batteries, CurrentCapacity is the percentage that the fuel gauge shows (and
 * MaxCapacity 100); the charges in mAh are AppleRawCurrentCapacity, AppleRawMaxCapacity (what the
 * gauge has learnt a full charge to be), NominalChargeCapacity and DesignCapacity.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>             /* (battery_time) mach_absolute_time, absolutetime_to_nanoseconds */
#include <pexpert/pexpert.h>        /* (battery_time) PE_parse_boot_argn */

/* The same as struct hakios_battery_state in bsd/sys/hakios.input.h, which is not seen from here. */
struct hakios_battery_state {
	uint32_t size;
	int32_t percent_hundredths;
	int32_t voltage_uv;
	int32_t current_ua;             /* more than 0 while the battery takes charge */
	int32_t temperature_hundredths;
	int32_t present, external, status;
	int32_t charge_uah, full_uah, design_uah, cycles;
	int32_t usb_type;
	int32_t usb_voltage_uv, usb_current_ua;
};

extern "C" void HakiosBatteryReport(const void * state, unsigned size);

class HakiosBattery : public IOPMPowerSource
{
	OSDeclareDefaultStructors(HakiosBattery);

public:
	void report(const struct hakios_battery_state * b);

private:
	void number(const char * key, long long value);
	void flag(const char * key, bool value);
	void object(const char * key, OSObject * value);
};

OSDefineMetaClassAndStructors(HakiosBattery, IOPMPowerSource);

static HakiosBattery * battery;

void
HakiosBattery::number(const char * key, long long value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);
	OSNumber * n = OSNumber::withNumber((unsigned long long) value, 32);

	if (symbol != NULL && n != NULL) {
		setPSProperty(symbol, n);
	}
	OSSafeReleaseNULL(n);
	OSSafeReleaseNULL(symbol);
}

void
HakiosBattery::flag(const char * key, bool value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);

	if (symbol != NULL) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
	}
	OSSafeReleaseNULL(symbol);
}

void
HakiosBattery::object(const char * key, OSObject * value)
{
	const OSSymbol * symbol = OSSymbol::withCString(key);

	if (symbol != NULL && value != NULL) {
		setPSProperty(symbol, value);
	}
	OSSafeReleaseNULL(symbol);
}

/*
 * What iOS calls the charger by (IOPSKeysPrivate.h's kIOPSFamilyCode*, iokit_family_err(sub_iokit_usb, n)),
 * from Linux's POWER_SUPPLY_USB_TYPE_*, as the DSP gives it.
 */
static unsigned
family_code(int usb_type)
{
	switch (usb_type) {
	case 1: return 0xe0004000;      /* SDP, a computer's port: kIOPSFamilyCodeUSBHost */
	case 2: return 0xe0004004;      /* DCP, a charger: kIOPSFamilyCodeUSBChargingPortDedicated */
	case 3: return 0xe0004005;      /* CDP, a computer's charging port: kIOPSFamilyCodeUSBChargingPortDownstream */
	case 5: return 0xe0004009;      /* USB-C: kIOPSFamilyCodeUSBCTypeC */
	case 6: case 7: case 8: return 0xe000400a;      /* USB Power Delivery: kIOPSFamilyCodeUSBCPD */
	default: return 0xe0004007;     /* kIOPSFamilyCodeUSBUnknown */
	}
}

/*
 * (the K40's, 2026-12-06; from oosexgang/hakios-xnu-kernel common 5b1f065b "the battery says how long", which follows
 * the idea of the OnePlus Nord 2 port's piece 0701) Boot-arg battery_time=1: how long, as Darwin's power source says
 * it -- TimeRemaining, AvgTimeToEmpty and AvgTimeToFull in minutes -- from the gauge's charge and the current averaged
 * over about a minute. The average begins again when a charger goes in or out; nothing is said in its first half minute,
 * under 20 mA, or with no charge known (the keys are then taken away). Which way it goes is decided by charging or
 * not, never by the current's sign (gauges disagree on it). battery_time=0 (the default for now): as before.
 */
static int battery_time = -1;
static uint64_t time_began_ns, time_last_ns;
/*
 * |current|, averaged, in uA (12-07: it was whole mA, and an integer step of (new - avg) * dt / 60 s then rounds to 0
 * within 60000 / dt_ms mA of the truth -- 6 mA at the 10 s readings: 25 then 15 mA stuck at 20 and showed 9000 minutes
 * under 20 mA; found by devices/redmi-k40/hosttests/battery_time_test.cpp's companion check). In uA the dead band is 6 uA.
 */
static long long time_avg_ua;
static bool time_external;

static void
battery_times(IOService * s, const struct hakios_battery_state * b)
{
	const char * keys[] = { "TimeRemaining", "AvgTimeToEmpty", "AvgTimeToFull" };
	uint64_t now_ns;
	long long ua = b->current_ua, time_avg_ma;

	if (battery_time < 0) {
		uint32_t on = 0;

		PE_parse_boot_argn("battery_time", &on, sizeof(on));
		battery_time = on != 0;
		if (battery_time) {
			IOLog("HakiosBattery: battery_time=1: minutes to empty / to full from a minute's average current\n");
		}
	}
	if (!battery_time) {
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	ua = ua < 0 ? -ua : ua;
	if (time_began_ns == 0 || (b->external != 0) != time_external || now_ns < time_last_ns) {
		/* a new average: the first reading, a charger in or out, or a clock that stepped back */
		time_began_ns = time_last_ns = now_ns;
		time_avg_ua = ua;
		time_external = b->external != 0;
	} else {
		uint64_t dt = now_ns - time_last_ns;

		if (dt > 60ull * NSEC_PER_SEC) {
			dt = 60ull * NSEC_PER_SEC;
		}
		/* an average over about a minute: each reading weighs by the time it stood for */
		time_avg_ua += (ua - time_avg_ua) * (long long) (dt / NSEC_PER_MSEC) / 60000;
		time_last_ns = now_ns;
	}
	time_avg_ma = time_avg_ua / 1000;
	bool charging = b->external && b->status == 1;
	long long minutes = -1;

	if (now_ns - time_began_ns >= 30ull * NSEC_PER_SEC && time_avg_ma >= 20 && b->charge_uah > 0) {
		if (charging && b->full_uah > b->charge_uah) {
			minutes = (long long) ((b->full_uah - b->charge_uah) / 1000) * 60 / time_avg_ma;
		} else if (!b->external) {
			minutes = (long long) (b->charge_uah / 1000) * 60 / time_avg_ma;
		}
	}
	if (minutes < 0 || minutes > 65534) {
		for (unsigned i = 0; i < 3; i++) {
			s->removeProperty(keys[i]);
		}
		return;
	}
	OSNumber * n = OSNumber::withNumber((unsigned long long) minutes, 32);
	OSNumber * none = OSNumber::withNumber(65535ull, 32);  /* Darwin's "not known" for the other direction */

	if (n != NULL && none != NULL) {
		s->setProperty(keys[0], n);
		s->setProperty(keys[1], charging ? none : n);
		s->setProperty(keys[2], charging ? n : none);
	}
	OSSafeReleaseNULL(n);
	OSSafeReleaseNULL(none);
}

void
HakiosBattery::report(const struct hakios_battery_state * b)
{
	int percent = (b->percent_hundredths + 50) / 100;
	bool charging = b->external && b->status == 1;          /* POWER_SUPPLY_STATUS_CHARGING */

	percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	setBatteryInstalled(b->present != 0);
	setExternalConnected(b->external != 0);
	setExternalChargeCapable(b->external != 0);
	setIsCharging(charging);
	flag("FullyCharged", b->external && (b->status == 4 || percent == 100));    /* POWER_SUPPLY_STATUS_FULL */
	flag("AppleRawExternalConnected", b->external != 0);
	setCurrentCapacity((unsigned) percent);
	setMaxCapacity(100);
	setVoltage((unsigned) (b->voltage_uv / 1000));
	setAmperage(b->current_ua / 1000);
	number("InstantAmperage", b->current_ua / 1000);
	number("Temperature", b->temperature_hundredths);
	if (b->charge_uah > 0) {
		number("AppleRawCurrentCapacity", b->charge_uah / 1000);
	}
	if (b->full_uah > 0) {
		number("AppleRawMaxCapacity", b->full_uah / 1000);
		number("NominalChargeCapacity", b->full_uah / 1000);
	}
	if (b->design_uah > 0) {
		number("DesignCapacity", b->design_uah / 1000);
	}
	if (b->cycles > 0) {
		setCycleCount((unsigned) b->cycles);
	}

	if (b->external) {
		OSDictionary * adapter = OSDictionary::withCapacity(6);
		long long mv = b->usb_voltage_uv / 1000, ma = b->usb_current_ua / 1000;
		OSNumber * n;

		if (adapter != NULL) {
			if ((n = OSNumber::withNumber((unsigned long long) ((mv * ma + 500000) / 1000000), 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsWattsKey, n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) ma, 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) mv, 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsVoltage, n);
				n->release();
			}
			if ((n = OSNumber::withNumber((unsigned long long) family_code(b->usb_type), 32)) != NULL) {
				adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, n);
				n->release();
			}
			adapter->setObject("IsWireless", kOSBooleanFalse);
			object(kIOPMPSAdapterDetailsKey, adapter);
			adapter->release();
		}
	} else {
		OSDictionary * none = OSDictionary::withCapacity(1);
		OSNumber * n = OSNumber::withNumber(0ULL, 32);    /* kIOPSFamilyCodeDisconnected */

		if (none != NULL && n != NULL) {
			none->setObject(kIOPMPSAdapterDetailsFamilyKey, n);
			object(kIOPMPSAdapterDetailsKey, none);
		}
		OSSafeReleaseNULL(n);
		OSSafeReleaseNULL(none);
	}
	battery_times(this, b);
	updateStatus();
}

/* With every reading of the battery (bsd/dev/hakios.battery.c); the first one makes the service. One caller at a time. */
void
HakiosBatteryReport(const void * state, unsigned size)
{
	const struct hakios_battery_state * b = (const struct hakios_battery_state *) state;
	IOService * platform;

	if (size != sizeof(struct hakios_battery_state) || b->size != sizeof(struct hakios_battery_state)) {
		static bool said;

		if (!said) {
			said = true;
			IOLog("HakiosBattery: the battery's state is %u bytes, not %lu: bsd/sys/hakios.input.h and this file disagree\n",
			    size, sizeof(struct hakios_battery_state));
		}
		return;
	}
	if (battery == NULL) {
		HakiosBattery * made = OSTypeAlloc(HakiosBattery);

		if ((platform = IOService::getPlatform()) == NULL || made == NULL || !made->init()) {
			OSSafeReleaseNULL(made);
			return;
		}
		made->report(b);        /* (the properties are there before anybody finds the service) */
		if (!made->attach(platform)) {
			made->release();
			return;
		}
		made->setName("HakiosBattery");
		if (!made->start(platform)) {
			made->detach(platform);
			made->release();
			return;
		}
		made->registerService();
		battery = made;
		IOLog("HakiosBattery: the battery's power source is up: %d%%, %s\n", (b->percent_hundredths + 50) / 100,
		    b->external ? (b->status == 1 ? "charging" : "on a charger, not charging") : "not on a charger");
		return;
	}
	battery->report(b);
}
