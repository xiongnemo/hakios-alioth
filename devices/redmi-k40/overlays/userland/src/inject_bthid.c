/*
 * libhakios.bthid.dylib: inside BTLEServer and bluetoothd (etc/inject.conf), Bluetooth keyboards and mice.
 *
 * (2026-11-30, the phone's owner with a BLE keyboard and a Logitech mouse) Both daemons hand a HID device's input to
 * iOS through an IOHIDUserDevice of their own: IOHIDUserDeviceCreateWithOptions() with the device's report descriptor,
 * then IOHIDUserDeviceHandleReport[WithTimeStamp]() for every input report. That needs the kernel's IOHIDResource
 * (IOHIDFamily), which this kernel has not got: the creation gives NULL, and nothing the keyboard or mouse sends ever
 * gets anywhere. (inject_at.c met the same wall with AssistiveTouch's Home.)
 *
 * With boot-arg bt_hid (on unless bt_hid=0, since 2026-11-30; off before), where the real creation gives nothing, a
 * stand-in object is handed back instead (a CFData
 * of ours, so the daemon's CFRelease is fine), the descriptor is read (its input fields: keys, buttons, X, Y, the
 * wheel, AC Pan), and each report becomes records on /dev/hakios-touch -- the touch screen's and the buttons' way
 * into backboardd -- of the kinds that libhakios.dylib there (inject.c, the same boot-arg) sends as the events of a
 * keyboard service and a mouse service of its own (the kernel passes button records on as they are):
 *   a key (usage pages 7 and 0x0c):  HAKIOS_BUTTON_DOWN / _UP, finger 0x01PPUUUU (page PP, usage UUUU)
 *   the pointer:                     HAKIOS_BUTTON_DOWN, finger 0x02000000 | buttons, x and y 32768 + the motion
 *   scrolling:                       HAKIOS_BUTTON_DOWN, finger 0x03000000, x 32768 + AC Pan, y 32768 + the wheel
 * Where the real creation works, and without the boot-arg, every call goes to IOKit as it is.
 *
 * The log says which devices were made and how many reports and keys went through -- never which keys (a password
 * can be typed on such a keyboard).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "hakios.input.h"

/* (the record kinds above; inject.c has the same) */
#define BTHID_KEY       0x01000000u
#define BTHID_POINTER   0x02000000u
#define BTHID_SCROLL    0x03000000u
#define BTHID_PRESENCE  0x04000000u     /* | 1 keyboards, 2 mice; x = how many (say_present) */

typedef struct __IOHIDUserDevice *IOHIDUserDeviceRef;
extern IOHIDUserDeviceRef IOHIDUserDeviceCreateWithOptions(CFAllocatorRef allocator, CFDictionaryRef properties,
    IOOptionBits options);
extern void IOHIDUserDeviceScheduleWithDispatchQueue(IOHIDUserDeviceRef device, dispatch_queue_t queue);
extern void IOHIDUserDeviceUnscheduleFromDispatchQueue(IOHIDUserDeviceRef device, dispatch_queue_t queue);
extern void IOHIDUserDeviceRegisterGetReportWithReturnLengthCallback(IOHIDUserDeviceRef device, void *callback,
    void *refcon);
extern void IOHIDUserDeviceRegisterSetReportCallback(IOHIDUserDeviceRef device, void *callback, void *refcon);
extern IOReturn IOHIDUserDeviceHandleReport(IOHIDUserDeviceRef device, const uint8_t *report, CFIndex length);
extern IOReturn IOHIDUserDeviceHandleReportWithTimeStamp(IOHIDUserDeviceRef device, uint64_t timestamp,
    const uint8_t *report, CFIndex length);
extern io_service_t IOHIDUserDeviceCopyService(IOHIDUserDeviceRef device);

#define PAGE_GENERIC_DESKTOP    0x01
#define PAGE_KEYBOARD           0x07
#define PAGE_BUTTON             0x09
#define PAGE_CONSUMER           0x0c
#define USAGE_X                 0x30
#define USAGE_Y                 0x31
#define USAGE_WHEEL             0x38
#define USAGE_AC_PAN            0x238

#define MAX_FIELDS      96
#define MAX_KEYS        32
#define MAX_DEVICES     8
#define MAX_REPORT_IDS  16

/* One input field of the descriptor: count values of size bits from bit offset on, in report `id`. */
struct field {
	uint8_t id;
	uint16_t offset, size, count;
	uint16_t page;
	bool variable, relative, is_signed;
	int32_t logical_min;
	uint32_t usage_min, usage_max;  /* an array's (or a variable field's) range of usages... */
	uint32_t usages[16];            /* ... or its list (usage page in the high 16 bits where the item said so) */
	unsigned nusages;
};

/* A held key: page and usage, the report it came in. */
struct key {
	uint8_t id;
	uint16_t page, usage;
};

struct device {
	CFDataRef handle;               /* the stand-in the daemon was given (kept: its address names this device) */
	char product[64];
	struct field fields[MAX_FIELDS];
	unsigned nfields;
	bool ids;                       /* the reports begin with a report ID */
	struct key held[MAX_KEYS];
	unsigned nheld;
	uint32_t buttons;
	unsigned reports, keys, moves;
	bool scheduled;                 /* (the daemon has it on a queue: connected) */
};

static struct device devices[MAX_DEVICES];
static unsigned ndevices;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int enabled = -1;
static int console = -1, input = -1;
static char who[48];

static void
say(const char *format, ...)
{
	char line[400];
	va_list ap;
	int n = snprintf(line, sizeof(line), "hakios: bthid: %s: ", who);

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (console < 0) {
		console = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	if (console >= 0 && n > 0) {
		(void)write(console, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
	}
}

/* the boot line has WORD (e.g. "bt_hid=0") as a word of its own */
static bool
boot_word(const char *args, const char *word)
{
	size_t n = strlen(word);

	for (const char *at = strstr(args, word); at != NULL; at = strstr(at + 1, word)) {
		if ((at == args || at[-1] == ' ') && (at[n] == 0 || at[n] == ' ')) {
			return true;
		}
	}
	return false;
}

/* bt_hid: on unless the boot line says bt_hid=0 (built in since 2026-11-30, the phone's owner: boot-args off by default
   cost space on a line that is nearly full) */
static bool
on(void)
{
	if (enabled < 0) {
		char args[1100] = "";
		size_t n = sizeof(args) - 1;

		enabled = 0;
		if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) == 0) {
			enabled = !boot_word(args, "bt_hid=0");
		}
		snprintf(who, sizeof(who), "%s[%d]", getprogname(), getpid());
	}
	return enabled == 1;
}

/* With lock held. */
static struct device *
find(IOHIDUserDeviceRef handle)
{
	for (unsigned i = 0; i < ndevices; i++) {
		if ((const void *)devices[i].handle == (const void *)handle) {
			return &devices[i];
		}
	}
	return NULL;
}

/* ---- the report descriptor --------------------------------------------------------------------- */

static uint32_t
item_value(const uint8_t *data, unsigned size)
{
	return size == 1 ? data[0] : size == 2 ? (uint32_t)(data[0] | data[1] << 8) :
	    size == 4 ? (uint32_t)(data[0] | data[1] << 8 | data[2] << 16 | (uint32_t)data[3] << 24) : 0;
}

static int32_t
item_signed(const uint8_t *data, unsigned size)
{
	return size == 1 ? (int8_t)data[0] : size == 2 ? (int16_t)(data[0] | data[1] << 8) :
	    size == 4 ? (int32_t)item_value(data, 4) : 0;
}

static void
parse_descriptor(struct device *d, const uint8_t *p, size_t length)
{
	struct { uint16_t page; int32_t logical_min; uint16_t size, count; uint8_t id; } global = { 0 }, stack[4];
	unsigned depth = 0;
	uint32_t usages[16], usage_min = 0, usage_max = 0;
	unsigned nusages = 0;
	bool have_min = false, have_max = false;
	uint16_t offsets[MAX_REPORT_IDS + 1] = { 0 };   /* bits so far, per report ID (0 = none) */
	const uint8_t *end = p + length;

	while (p < end) {
		uint8_t prefix = *p++;
		unsigned size = prefix & 3, type = (prefix >> 2) & 3, tag = prefix >> 4;

		if (prefix == 0xfe) {                   /* a long item: skipped */
			if (p + 2 > end) {
				break;
			}
			p += 2 + p[0];
			continue;
		}
		size = size == 3 ? 4 : size;
		if (p + size > end) {
			break;
		}
		uint32_t value = item_value(p, size);
		int32_t signed_value = item_signed(p, size);

		if (type == 1) {                        /* global */
			switch (tag) {
			case 0: global.page = (uint16_t)value; break;
			case 1: global.logical_min = signed_value; break;
			case 7: global.size = (uint16_t)value; break;
			case 8: global.id = (uint8_t)value; d->ids = true; break;
			case 9: global.count = (uint16_t)value; break;
			case 10: if (depth < 4) { stack[depth++] = global; } break;
			case 11: if (depth > 0) { global = stack[--depth]; } break;
			}
		} else if (type == 2) {                 /* local */
			uint32_t usage = size == 4 ? value : value | (uint32_t)global.page << 16;

			switch (tag) {
			case 0: if (nusages < 16) { usages[nusages++] = usage; } break;
			case 1: usage_min = usage; have_min = true; break;
			case 2: usage_max = usage; have_max = true; break;
			}
		} else if (type == 0) {                 /* main */
			if (tag == 8) {                 /* Input */
				unsigned slot = global.id <= MAX_REPORT_IDS ? global.id : MAX_REPORT_IDS;
				uint32_t bits = (uint32_t)global.size * global.count;

				if (!(value & 1) && d->nfields < MAX_FIELDS && global.size > 0 && global.size <= 32) {
					struct field *f = &d->fields[d->nfields++];

					memset(f, 0, sizeof(*f));
					f->id = global.id;
					f->offset = offsets[slot];
					f->size = global.size;
					f->count = global.count;
					f->page = global.page;
					f->variable = (value & 2) != 0;
					f->relative = (value & 4) != 0;
					f->logical_min = global.logical_min;
					f->is_signed = global.logical_min < 0;
					if (have_min && have_max) {
						f->usage_min = usage_min;
						f->usage_max = usage_max;
					}
					memcpy(f->usages, usages, sizeof(usages));
					f->nusages = nusages;
				}
				offsets[slot] = (uint16_t)(offsets[slot] + bits);
			}
			if (tag == 8 || tag == 9 || tag == 11 || tag == 10) {   /* the locals go with any main item */
				nusages = 0;
				have_min = have_max = false;
			}
		}
		p += size;
	}
}

static uint32_t
bits_at(const uint8_t *report, size_t length, unsigned offset, unsigned size)
{
	uint64_t value = 0;

	for (unsigned i = 0; i < size; i++) {
		unsigned bit = offset + i;

		if (bit / 8 >= length) {
			break;
		}
		value |= (uint64_t)((report[bit / 8] >> (bit % 8)) & 1) << i;
	}
	return (uint32_t)value;
}

static int32_t
field_value(const struct field *f, const uint8_t *report, size_t length, unsigned index)
{
	uint32_t raw = bits_at(report, length, f->offset + index * f->size, f->size);

	if (f->is_signed && f->size < 32 && (raw & (1u << (f->size - 1)))) {
		return (int32_t)(raw | ~((1u << f->size) - 1));
	}
	return (int32_t)raw;
}

/* A variable field's usage for value `index` (page in the high half). */
static uint32_t
variable_usage(const struct field *f, unsigned index)
{
	uint32_t usage;

	if (f->nusages > 0) {
		usage = f->usages[index < f->nusages ? index : f->nusages - 1];
	} else if (f->usage_max >= f->usage_min && f->usage_max != 0) {
		usage = f->usage_min + index;
	} else {
		return 0;
	}
	return usage > 0xffff ? usage : usage | (uint32_t)f->page << 16;
}

/* An array field's usage for a value (0: none). */
static uint32_t
array_usage(const struct field *f, int32_t value)
{
	int32_t i = value - f->logical_min;
	uint32_t usage;

	if (i < 0) {
		return 0;
	}
	if (f->nusages > 0) {
		if ((unsigned)i >= f->nusages) {
			return 0;
		}
		usage = f->usages[i];
	} else {
		usage = f->usage_min + (uint32_t)i;
		if (usage > f->usage_max) {
			return 0;
		}
	}
	if ((usage & 0xffff) == 0) {
		return 0;
	}
	return usage > 0xffff ? usage : usage | (uint32_t)f->page << 16;
}

/* ---- the records ------------------------------------------------------------------------------- */

static bool
input_open(void)
{
	if (input < 0) {
		input = open(HAKIOS_TOUCH_DEVICE, O_WRONLY);
		if (input < 0) {
			static bool told;

			if (!told) {
				told = true;
				say("%s: cannot open it\n", HAKIOS_TOUCH_DEVICE);
			}
			return false;
		}
	}
	return true;
}

static void
post(uint32_t type, uint32_t finger, int32_t x, int32_t y)
{
	struct hakios_touch t = { 0 };

	if (!input_open()) {
		return;
	}
	x = x < -32767 ? -32767 : x > 32767 ? 32767 : x;
	y = y < -32767 ? -32767 : y > 32767 ? 32767 : y;
	t.type = type;
	t.finger = finger;
	t.x = (uint32_t)(32768 + x);
	t.y = (uint32_t)(32768 + y);
	(void)write(input, &t, sizeof(t));
}

static void
key(struct device *d, uint16_t page, uint16_t usage, bool down)
{
	post(down ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, BTHID_KEY | (uint32_t)(page & 0xff) << 16 | usage, 0, 0);
	if (down) {
		d->keys++;
	}
}

/* With lock held: one input report of a device. */
static void
handle(struct device *d, const uint8_t *report, size_t length)
{
	uint8_t id = 0;
	struct key now[MAX_KEYS];
	unsigned nnow = 0;
	int32_t dx = 0, dy = 0, wheel = 0, pan = 0;
	uint32_t buttons = d->buttons;
	bool pointer = false, keys = false;

	if (d->ids) {
		if (length < 1) {
			return;
		}
		id = report[0];
		report++;
		length--;
	}
	d->reports++;
	for (unsigned i = 0; i < d->nfields; i++) {
		const struct field *f = &d->fields[i];

		if (f->id != id) {
			continue;
		}
		if (!f->variable) {                     /* an array: the usages held now */
			uint32_t first = f->nusages > 0 ? f->usages[0] : f->usage_min;
			uint16_t field_page = first > 0xffff ? (uint16_t)(first >> 16) : f->page;

			/* (a keyboard's report with no key down is all zeros: it still says what was released) */
			keys |= field_page == PAGE_KEYBOARD || field_page == PAGE_CONSUMER;
			for (unsigned j = 0; j < f->count; j++) {
				uint32_t usage = array_usage(f, field_value(f, report, length, j));
				uint16_t page = (uint16_t)(usage >> 16);

				if (usage == 0 || (page != PAGE_KEYBOARD && page != PAGE_CONSUMER)) {
					continue;
				}
				if (page == PAGE_KEYBOARD && (usage & 0xffff) <= 3) {
					return;                 /* ErrorRollOver and the like: nothing to learn */
				}
				keys = true;
				if (nnow < MAX_KEYS) {
					now[nnow++] = (struct key){ id, page, (uint16_t)usage };
				}
			}
			continue;
		}
		for (unsigned j = 0; j < f->count; j++) {
			uint32_t usage = variable_usage(f, j);
			uint16_t page = (uint16_t)(usage >> 16), u = (uint16_t)usage;
			int32_t value = field_value(f, report, length, j);

			if (page == PAGE_KEYBOARD || (page == PAGE_CONSUMER && !f->relative && u != (USAGE_AC_PAN & 0xffff))) {
				keys = true;
				if (value != 0 && nnow < MAX_KEYS) {
					now[nnow++] = (struct key){ id, page, u };
				}
			} else if (page == PAGE_BUTTON && u >= 1 && u <= 32) {
				pointer = true;
				buttons = value ? buttons | 1u << (u - 1) : buttons & ~(1u << (u - 1));
			} else if (page == PAGE_GENERIC_DESKTOP && (u == USAGE_X || u == USAGE_Y) && f->relative) {
				pointer = true;
				*(u == USAGE_X ? &dx : &dy) += value;
			} else if (page == PAGE_GENERIC_DESKTOP && u == USAGE_WHEEL) {
				pointer = true;
				wheel += value;
			} else if (page == PAGE_CONSUMER && u == (USAGE_AC_PAN & 0xffff)) {
				pointer = true;
				pan += value;
			}
		}
	}
	if (keys) {
		/* released: held before (from this report), not now */
		for (unsigned i = 0; i < d->nheld;) {
			bool still = false;

			for (unsigned j = 0; j < nnow; j++) {
				still |= now[j].page == d->held[i].page && now[j].usage == d->held[i].usage;
			}
			if (d->held[i].id == id && !still) {
				key(d, d->held[i].page, d->held[i].usage, false);
				d->held[i] = d->held[--d->nheld];
			} else {
				i++;
			}
		}
		for (unsigned j = 0; j < nnow; j++) {
			bool was = false;

			for (unsigned i = 0; i < d->nheld; i++) {
				was |= now[j].page == d->held[i].page && now[j].usage == d->held[i].usage;
			}
			if (!was && d->nheld < MAX_KEYS) {
				d->held[d->nheld++] = now[j];
				key(d, now[j].page, now[j].usage, true);
			}
		}
	}
	if (pointer) {
		if (dx != 0 || dy != 0 || buttons != d->buttons) {
			post(HAKIOS_BUTTON_DOWN, BTHID_POINTER | (buttons & 0xffff), dx, dy);
			d->moves++;
		}
		if (wheel != 0 || pan != 0) {
			post(HAKIOS_BUTTON_DOWN, BTHID_SCROLL, pan, wheel);
		}
		d->buttons = buttons;
	}
	if (d->reports == 1 || d->reports % 500 == 0) {
		say("\"%s\": %u reports so far, %u keys pressed, %u pointer records\n", d->product, d->reports, d->keys,
		    d->moves);
	}
}

/* ---- IOKit's IOHIDUserDevice, interposed ----------------------------------------------------------- */

static IOHIDUserDeviceRef
my_create(CFAllocatorRef allocator, CFDictionaryRef properties, IOOptionBits options)
{
	IOHIDUserDeviceRef real = IOHIDUserDeviceCreateWithOptions(allocator, properties, options);
	CFDataRef descriptor;
	CFTypeRef product;
	struct device *d;
	static const uint8_t mark[] = "hakios bthid";

	if (real != NULL || !on() || properties == NULL) {
		return real;
	}
	descriptor = CFDictionaryGetValue(properties, CFSTR("ReportDescriptor"));
	if (descriptor == NULL || CFGetTypeID(descriptor) != CFDataGetTypeID()) {
		say("a device without a report descriptor: left to IOKit (nothing)\n");
		return NULL;
	}
	pthread_mutex_lock(&lock);
	if (ndevices == MAX_DEVICES) {
		/* the oldest place again (its stand-in stays alive: a late report for it is dropped, as unknown) */
		memmove(&devices[0], &devices[1], sizeof(devices[0]) * (MAX_DEVICES - 1));
		ndevices--;
	}
	d = &devices[ndevices++];
	memset(d, 0, sizeof(*d));
	d->handle = CFDataCreate(NULL, mark, sizeof(mark));
	CFRetain(d->handle);                    /* (one for the daemon, one kept: the address stays this device's) */
	product = CFDictionaryGetValue(properties, CFSTR("Product"));
	if (product == NULL || CFGetTypeID(product) != CFStringGetTypeID() ||
	    !CFStringGetCString(product, d->product, sizeof(d->product), kCFStringEncodingUTF8)) {
		snprintf(d->product, sizeof(d->product), "?");
	}
	parse_descriptor(d, CFDataGetBytePtr(descriptor), (size_t)CFDataGetLength(descriptor));
	{
		unsigned k = 0, b = 0, xy = 0, w = 0;

		for (unsigned i = 0; i < d->nfields; i++) {
			const struct field *f = &d->fields[i];
			uint16_t page = f->page;

			k += page == PAGE_KEYBOARD || page == PAGE_CONSUMER;
			b += page == PAGE_BUTTON;
			xy += page == PAGE_GENERIC_DESKTOP && f->relative;
			w += f->nusages > 0 && (f->usages[0] & 0xffff) == USAGE_WHEEL;
		}
		say("\"%s\": a stand-in for its IOHIDUserDevice (no IOHIDResource here); descriptor %ld bytes, %u input "
		    "fields (keys %u, buttons %u, relative axes %u, wheel %u)%s\n", d->product,
		    (long)CFDataGetLength(descriptor), d->nfields, k, b, xy, w, d->ids ? ", report IDs" : "");
	}
	pthread_mutex_unlock(&lock);
	return (IOHIDUserDeviceRef)d->handle;
}

static bool
ours(IOHIDUserDeviceRef device)
{
	bool found;

	pthread_mutex_lock(&lock);
	found = find(device) != NULL;
	pthread_mutex_unlock(&lock);
	return found;
}

/*
 * (2026-12-01) How many keyboards and mice of ours the daemon has on a queue, said to backboardd (inject.c: its
 * Bluetooth keyboard and mouse services go when the count is 0 -- an unplugged USB keyboard showed that a service left
 * behind keeps iOS from giving a software keyboard): finger 0x04000000 | 1 or 2, x = the count, as it is.
 */
static void
say_present(void)
{
	unsigned keyboards = 0, mice = 0;
	struct hakios_touch t = { 0 };

	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < ndevices; i++) {
		const struct device *d = &devices[i];
		bool k = false, m = false;

		for (unsigned j = 0; d->scheduled && j < d->nfields; j++) {
			k |= d->fields[j].page == PAGE_KEYBOARD;
			m |= d->fields[j].page == PAGE_GENERIC_DESKTOP && d->fields[j].relative;
		}
		keyboards += k;
		mice += m;
	}
	pthread_mutex_unlock(&lock);
	if (!input_open()) {
		return;
	}
	t.type = HAKIOS_BUTTON_UP;
	t.finger = BTHID_PRESENCE | 1;
	t.x = keyboards;
	(void)write(input, &t, sizeof(t));
	t.finger = BTHID_PRESENCE | 2;
	t.x = mice;
	(void)write(input, &t, sizeof(t));
	say("now %u keyboards and %u mice of ours on the daemon's queues\n", keyboards, mice);
}

static bool
set_scheduled(IOHIDUserDeviceRef device, bool scheduled)
{
	struct device *d;

	pthread_mutex_lock(&lock);
	if ((d = find(device)) != NULL) {
		d->scheduled = scheduled;
	}
	pthread_mutex_unlock(&lock);
	if (d != NULL) {
		say_present();
	}
	return d != NULL;
}

static void
my_schedule(IOHIDUserDeviceRef device, dispatch_queue_t queue)
{
	if (!set_scheduled(device, true)) {
		IOHIDUserDeviceScheduleWithDispatchQueue(device, queue);
	}
}

static void
my_unschedule(IOHIDUserDeviceRef device, dispatch_queue_t queue)
{
	if (!set_scheduled(device, false)) {
		IOHIDUserDeviceUnscheduleFromDispatchQueue(device, queue);
	}
}

static void
my_get_report(IOHIDUserDeviceRef device, void *callback, void *refcon)
{
	if (!ours(device)) {
		IOHIDUserDeviceRegisterGetReportWithReturnLengthCallback(device, callback, refcon);
	}
}

static void
my_set_report(IOHIDUserDeviceRef device, void *callback, void *refcon)
{
	if (!ours(device)) {
		IOHIDUserDeviceRegisterSetReportCallback(device, callback, refcon);
	}
}

static io_service_t
my_copy_service(IOHIDUserDeviceRef device)
{
	return ours(device) ? IO_OBJECT_NULL : IOHIDUserDeviceCopyService(device);
}

static IOReturn
report_to_us(IOHIDUserDeviceRef device, const uint8_t *report, CFIndex length, bool *taken)
{
	struct device *d;

	pthread_mutex_lock(&lock);
	d = find(device);
	*taken = d != NULL;
	if (d != NULL && report != NULL && length > 0) {
		handle(d, report, (size_t)length);
	}
	pthread_mutex_unlock(&lock);
	return kIOReturnSuccess;
}

static IOReturn
my_handle_report(IOHIDUserDeviceRef device, const uint8_t *report, CFIndex length)
{
	bool taken;
	IOReturn result = report_to_us(device, report, length, &taken);

	return taken ? result : IOHIDUserDeviceHandleReport(device, report, length);
}

static IOReturn
my_handle_report_time(IOHIDUserDeviceRef device, uint64_t timestamp, const uint8_t *report, CFIndex length)
{
	bool taken;
	IOReturn result = report_to_us(device, report, length, &taken);

	return taken ? result : IOHIDUserDeviceHandleReportWithTimeStamp(device, timestamp, report, length);
}

/* ---- boot-arg bt_trace=1: bluetoothd's HCI traffic and the pairing (SMP) PDUs, on the console ------------------- */
/*
 * (2026-11-30, run 012204: both the BLE keyboard and the mouse answered our pairing with SMP Pairing Failed, reason 4
 * "Confirm Value Failed" -- one of the values in the confirm (the addresses of both ends, the two pairing PDUs, the
 * temporary key) is not what the peer has.) bluetoothd's H4 transport is a kernel-control socket (connect() to
 * com.hakios.bluetooth, then read() and write()): every command with its parameters, the events that answer them
 * (advertising reports left out), and on the ACL links the L2CAP channel 6 PDUs -- SMP. Addresses and the pairing's
 * random numbers are in it: a log for this computer only.
 */
#include <sys/socket.h>
#ifndef AF_SYSTEM
#define AF_SYSTEM 32                    /* (the iOS SDK has no sys/kern_control.h; a kernel control's family) */
#endif

static int trace_on = -1, h4_fd = -1;
static unsigned trace_lines;
#define TRACE_MOST 6000

static bool
tracing(void)
{
	if (trace_on < 0) {
		char args[1100] = "";
		size_t n = sizeof(args) - 1;

		trace_on = sysctlbyname("kern.bootargs", args, &n, NULL, 0) == 0 && strstr(args, "bt_trace=1") != NULL &&
		    strcmp(getprogname(), "bluetoothd") == 0;
	}
	return trace_on == 1;
}

static void
trace_bytes(const char *what, const uint8_t *p, size_t n, size_t most)
{
	char line[300];
	int k;

	if (trace_lines >= TRACE_MOST) {
		return;
	}
	if (++trace_lines == TRACE_MOST) {
		say("bt_trace: no more lines\n");
		return;
	}
	k = snprintf(line, sizeof(line), "bt_trace: %s", what);
	for (size_t i = 0; i < n && i < most && k < (int)sizeof(line) - 4; i++) {
		k += snprintf(line + k, sizeof(line) - (size_t)k, " %02x", p[i]);
	}
	say("%s%s\n", line, n > most ? " .." : "");
}

/*
 * What bluetoothd told the controller about its own LE addresses, kept: the console log that comes back keeps only
 * its first 256 KB and its last megabyte, and bluetoothd's start (when it sets the random address it then pairs with)
 * falls between -- so it is said again with every connection made (LE Create Connection) and every 50th scan start.
 */
static struct {
	uint8_t random[6];              /* the last LE Set Random Address (0x2005), lowest octet first */
	unsigned random_set, random_status, resets, commands, scans;
	int random_answer;              /* its Command Complete status, -1 before one came */
	uint16_t vendor_last;           /* the last vendor command (OGF 0x3f) and how many */
	unsigned vendor_count;
} own = { .random_answer = -1 };

/* every distinct command opcode since the start, how often, and the status of its last Command Complete/Status */
#define OPCODES_KEPT 96
static struct { uint16_t opcode; uint16_t count; int16_t status; } opcodes[OPCODES_KEPT];
static unsigned nopcodes;

static void
opcode_seen(uint16_t opcode)
{
	for (unsigned i = 0; i < nopcodes; i++) {
		if (opcodes[i].opcode == opcode) {
			opcodes[i].count++;
			return;
		}
	}
	if (nopcodes < OPCODES_KEPT) {
		opcodes[nopcodes++] = (typeof(opcodes[0])){ opcode, 1, -1 };
	}
}

static void
opcode_answered(uint16_t opcode, uint8_t status)
{
	for (unsigned i = 0; i < nopcodes; i++) {
		if (opcodes[i].opcode == opcode) {
			opcodes[i].status = status;
		}
	}
}

static void
own_say(const char *when)
{
	char text[48] = "none", line[300];
	int k = 0;

	if (own.random_set) {
		snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X", own.random[5], own.random[4], own.random[3],
		    own.random[2], own.random[1], own.random[0]);
	}
	say("bt_trace: (%s) bluetoothd's commands so far %u, resets %u; LE Set Random Address %u times, the last %s "
	    "answered %d; vendor commands %u (last %04x)\n", when, own.commands, own.resets, own.random_set, text,
	    own.random_answer, own.vendor_count, own.vendor_last);
	/* (opcode x count (status of the last answer, -1: none seen)), 16 to a line */
	for (unsigned i = 0; i < nopcodes; i++) {
		k += snprintf(line + k, sizeof(line) - (size_t)k, " %04x x%u (%d)", opcodes[i].opcode, opcodes[i].count,
		    opcodes[i].status);
		if (i % 16 == 15 || i + 1 == nopcodes) {
			say("bt_trace: (opcodes %u-%u)%s\n", i / 16 * 16, i, line);
			k = 0;
		}
	}
}

/* One whole H4 packet, out (true: host to controller) or in. */
static void
trace_packet(bool out, const uint8_t *p, size_t n)
{
	char what[64];

	if (n < 1) {
		return;
	}
	if (p[0] == 1 && n >= 4) {                      /* a command */
		uint16_t opcode = (uint16_t)(p[1] | p[2] << 8);

		own.commands++;
		opcode_seen(opcode);
		if (opcode == 0x0c03) {
			own.resets++;
		} else if (opcode == 0x2005 && n >= 10) {
			memcpy(own.random, p + 4, 6);
			own.random_set++;
			own.random_answer = -1;
		} else if ((opcode >> 10) == 0x3f) {
			own.vendor_last = opcode;
			own.vendor_count++;
		} else if (opcode == 0x200d || opcode == 0x2043) {
			own_say(opcode == 0x200d ? "LE Create Connection" : "LE Extended Create Connection");
		} else if (opcode == 0x200c && n >= 5 && p[4] == 1 && own.scans++ % 5 == 0) {
			own_say("a scan starts");
		}

		snprintf(what, sizeof(what), "cmd %04x len %u:", opcode, p[3]);
		trace_bytes(what, p + 4, n - 4, 48);
	} else if (p[0] == 4 && n >= 3) {               /* an event */
		uint8_t code = p[1];

		if (code == 0x3e && n >= 4 && (p[3] == 0x02 || p[3] == 0x0d || p[3] == 0x0b)) {
			return;                         /* advertising reports: many, and not the question */
		}
		if (code == 0x0e && n >= 7 && (uint16_t)(p[4] | p[5] << 8) == 0x2005) {
			own.random_answer = p[6];
		}
		if (code == 0x0e && n >= 7) {
			opcode_answered((uint16_t)(p[4] | p[5] << 8), p[6]);
		} else if (code == 0x0f && n >= 7) {
			opcode_answered((uint16_t)(p[5] | p[6] << 8), p[3]);
		}
		if (code == 0x0e && n >= 6) {
			snprintf(what, sizeof(what), "evt complete %04x status %02x:", (uint16_t)(p[4] | p[5] << 8),
			    n >= 7 ? p[6] : 0xff);
			trace_bytes(what, p + 7, n > 7 ? n - 7 : 0, 40);
		} else if (code == 0x0f && n >= 7) {
			snprintf(what, sizeof(what), "evt status %04x status %02x", (uint16_t)(p[5] | p[6] << 8), p[3]);
			trace_bytes(what, NULL, 0, 0);
		} else {
			snprintf(what, sizeof(what), "evt %02x:", code);
			trace_bytes(what, p + 3, n - 3, 48);
		}
	} else if (p[0] == 2 && n >= 9) {               /* ACL data: L2CAP, channel 6 = SMP */
		uint16_t handle = (uint16_t)((p[1] | p[2] << 8) & 0x0fff), flags = (uint16_t)(p[2] >> 4);
		uint16_t cid = (uint16_t)(p[7] | p[8] << 8);

		if ((flags & 3) != 1 && cid == 0x0006) {        /* (not a continuation fragment) */
			snprintf(what, sizeof(what), "SMP %s handle %03x:", out ? "out" : "in", handle);
			trace_bytes(what, p + 9, n - 9, 64);
		}
	}
}

/* H4 bytes, reassembled into packets per direction (the socket may give parts or several at once). */
struct h4_assembly {
	uint8_t bytes[1100];
	size_t used;
};

static void
trace_stream(struct h4_assembly *a, bool out, const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		size_t need = 0;

		if (a->used < sizeof(a->bytes)) {
			a->bytes[a->used++] = p[i];
		} else {
			a->used = 0;                    /* lost: start again at the next byte */
			continue;
		}
		switch (a->bytes[0]) {
		case 1: need = a->used >= 4 ? 4u + a->bytes[3] : 0; break;
		case 2: need = a->used >= 5 ? 5u + (size_t)(a->bytes[3] | a->bytes[4] << 8) : 0; break;
		case 4: need = a->used >= 3 ? 3u + a->bytes[2] : 0; break;
		default: a->used = 0; continue;         /* not a packet start (the transport's own bytes?) */
		}
		if (need != 0 && a->used >= need) {
			trace_packet(out, a->bytes, need);
			a->used = 0;
		}
	}
}

static struct h4_assembly from_host, from_controller;

static struct h4_assembly vsc_host;

static bool
write_all(int fd, const uint8_t *p, size_t n)
{
	unsigned tries = 0;

	while (n > 0) {
		ssize_t w = write(fd, p, n);

		if (w > 0) {
			p += w;
			n -= (size_t)w;
		} else if (w < 0 && (errno == EINTR || errno == EAGAIN) && tries++ < 200) {
			usleep(1000);
		} else {
			return false;
		}
	}
	return true;
}

/*
 * In bluetoothd one Broadcom vendor command still reaches our QCA6390, 0xfd48 (inject_bluetooth.c turns the others
 * off): its parameters are 01 + a 6-byte address, the same address bluetoothd puts in the 0x2005 LE Set Random
 * Address that follows it (akshaynexus/iOSPlus10 patches/xnu/README-bluetooth.md, 0337 review). The QCA6390 answers it
 * status 0x01 with no data; bluetoothd's BCM_ByteStreamEventParser then logs "Invalid data size 0" and never calls
 * the command's callback -- so that 0x2005 never comes: the controller keeps the static random address set at the
 * start, while SMP computes the confirm with the private address bluetoothd connects as (smp-c1.py, run 013507):
 * "Confirm Value Failed" on every device. kiwiiiii-eth's OnePlus 6T port (hakios.bthci.c vendor_answer), whose BLE
 * keyboards pair, answers 0xfd48 in its kernel: status 0 and one data byte 0x00. Here, from userland: the 0xfd48 goes
 * to the controller as Read Scan Enable (0x0c19: no effect; answered with status + one byte), and that answer's opcode
 * is changed back to 0xfd48 on its way to bluetoothd, its byte to 0x00 (my_read). The 0xfd48's address is said.
 */
static int vsc_on = -1;
static volatile int vsc_pending;        /* a 0xfd48 sent on as 0x0c19: its answer is to be changed back */
static unsigned vsc_said;

static bool
vsc(void)
{
	if (vsc_on < 0) {
		const char *name = getprogname();

		vsc_on = name != NULL && strcmp(name, "bluetoothd") == 0;
		if (vsc_on) {
			say("bt_vsc: bluetoothd's vendor command 0xfd48 answered as done (status 0, one byte), as Apple's controller would\n");
		}
	}
	return vsc_on == 1;
}

/* (bt_vsc) a whole host command 0xfd48: on as 0x0c19 Read Scan Enable; true if it was one */
static bool
vsc_packet(int fd, const uint8_t *p, size_t n, bool *ok)
{
	static const uint8_t read_scan_enable[4] = { 1, 0x19, 0x0c, 0 };
	char line[96];
	int at = 0;

	if (!vsc() || n < 4 || p[0] != 1 || (p[2] & 0xfc) != 0xfc) {
		return false;                   /* (not a vendor command: OGF 0x3f) */
	}
	if (p[1] != 0x48 || p[2] != 0xfd) {
		/* (run 114041: with fd48 answered, fd4e came too -- the QCA6390 answers it status 1: what it carries) */
		static unsigned others;

		if (others++ < 12) {
			for (size_t i = 4; i < n && at < (int)sizeof(line) - 4; i++) {
				at += snprintf(line + at, sizeof(line) - (size_t)at, " %02x", p[i]);
			}
			say("bt_vsc: vendor command %02x%02x (%u bytes:%s) goes to the controller as it is\n", p[2], p[1],
			    (unsigned)(n - 4), line);
		}
		return false;
	}
	for (size_t i = 4; i < n && at < (int)sizeof(line) - 4; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %02x", p[i]);
	}
	vsc_pending = 1;
	*ok = write_all(fd, read_scan_enable, sizeof(read_scan_enable));
	if (vsc_said++ < 8) {
		say("bt_vsc: vendor command fd48 (%u bytes:%s) goes to the controller as 0c19; its answer comes back as fd48 "
		    "status 0\n", (unsigned)(n - 4), line);
	}
	return true;
}

/*
 * (bt_vsc) in what the controller gives: the 0x0c19 answer standing for a 0xfd48, changed back. bluetoothd reads a
 * packet in parts (run 112822: the type byte, the header, the rest -- an 8-byte match in one read never matched, and
 * the unchanged 0c19 answer made it restart: reason 635 "OI_DHCI_READ_SCAN_ENABLE_OPCODE"), so the incoming bytes are
 * followed one by one across reads: where in which packet each is. The answer: 04 0e 05 <n> 19 0c <status> <enable>.
 */
static struct {
	size_t pos, need;               /* this byte's place in its packet; the packet's whole length once known (0: not yet) */
	uint8_t head[5];                /* its first bytes */
	bool changing;                  /* this packet is the 0c19 answer being changed */
} vsc_in;

static void
vsc_answer(uint8_t *p, size_t n)
{
	if (vsc_on != 1) {
		return;
	}
	for (size_t j = 0; j < n; j++) {
		size_t pos = vsc_in.pos;

		if (pos == 0 && p[j] != 2 && p[j] != 3 && p[j] != 4) {
			continue;                       /* (not a packet start) */
		}
		if (pos < sizeof(vsc_in.head)) {
			vsc_in.head[pos] = p[j];
		}
		if (vsc_in.need == 0) {
			switch (vsc_in.head[0]) {
			case 4: vsc_in.need = pos >= 2 ? 3u + vsc_in.head[2] : 0; break;
			case 3: vsc_in.need = pos >= 3 ? 4u + vsc_in.head[3] : 0; break;
			case 2: vsc_in.need = pos >= 4 ? 5u + (size_t)(vsc_in.head[3] | vsc_in.head[4] << 8) : 0; break;
			}
		}
		if (vsc_pending && vsc_in.head[0] == 4 && pos >= 3 && vsc_in.head[1] == 0x0e && vsc_in.head[2] == 5) {
			if (pos == 4 && p[j] == 0x19) {
				vsc_in.changing = true;
				p[j] = 0x48;
			} else if (pos == 5 && vsc_in.changing) {
				if (p[j] == 0x0c) {
					p[j] = 0xfd;
				} else {
					vsc_in.changing = false;        /* (not it after all: a one-byte slip, said below) */
					say("bt_vsc: an 0e answer 19 %02x half-changed (not 0c19)\n", p[j]);
				}
			} else if (pos == 7 && vsc_in.changing) {
				if (vsc_said++ < 8) {
					say("bt_vsc: the 0c19 answer (status %02x) given to bluetoothd as fd48's, data 00\n",
					    pos >= 1 && j >= 1 ? p[j - 1] : 0xff);
				}
				p[j] = 0x00;
				vsc_pending = 0;
			}
		}
		vsc_in.pos = pos + 1;
		if (vsc_in.need != 0 && vsc_in.pos >= vsc_in.need) {
			vsc_in.pos = vsc_in.need = 0;
			vsc_in.changing = false;
		}
	}
}

/* The H4 socket carries a byte stream. Translate only complete vendor commands. */
static bool
vsc_send_packet(int fd, const uint8_t *p, size_t n)
{
	bool ok = true;

	if (vsc_packet(fd, p, n, &ok)) {
		return ok;
	}
	return write_all(fd, p, n);
}

/* bluetoothd's write on the H4 socket: whole packets on, a part held; n, or -1 (errno) */
static ssize_t
vsc_write(int fd, const uint8_t *p, size_t n)
{
	struct h4_assembly *a = &vsc_host;

	for (size_t i = 0; i < n; i++) {
		size_t need = 0;

		if (a->used >= sizeof(a->bytes)) {      /* (cannot be a packet: on as it is) */
			if (!write_all(fd, a->bytes, a->used)) {
				a->used = 0;
				return -1;
			}
			a->used = 0;
		}
		a->bytes[a->used++] = p[i];
		switch (a->bytes[0]) {
		case 1: need = a->used >= 4 ? 4u + a->bytes[3] : 0; break;                      /* command */
		case 2: need = a->used >= 5 ? 5u + (size_t)(a->bytes[3] | a->bytes[4] << 8) : 0; break; /* ACL */
		case 3: need = a->used >= 4 ? 4u + a->bytes[3] : 0; break;                      /* SCO */
		default: need = 1; break;               /* not a packet start: on as it is */
		}
		if (need != 0 && a->used >= need) {
			bool ok = vsc_send_packet(fd, a->bytes, need);

			a->used = 0;
			if (!ok) {
				return -1;
			}
		}
	}
	return (ssize_t)n;
}

static int
my_connect(int fd, const struct sockaddr *address, socklen_t length)
{
	int result = connect(fd, address, length);

	if (result == 0 && address != NULL && address->sa_family == AF_SYSTEM && (tracing() | vsc())) {
		h4_fd = fd;
		from_host.used = from_controller.used = 0;
		say("bt_trace/bt_vsc: the H4 socket is fd %d\n", fd);
	}
	return result;
}

static ssize_t
my_write(int fd, const void *buffer, size_t n)
{
	ssize_t result;

	if (fd == h4_fd && h4_fd >= 0 && vsc()) {
		result = vsc_write(fd, buffer, n);      /* Translate 0xfd48 only at a packet boundary. */
	} else {
		result = write(fd, buffer, n);
	}

	if (fd == h4_fd && h4_fd >= 0 && result > 0) {
		trace_stream(&from_host, true, buffer, (size_t)result);
	}
	return result;
}

static ssize_t
my_read(int fd, void *buffer, size_t n)
{
	ssize_t result = read(fd, buffer, n);

	if (fd == h4_fd && h4_fd >= 0 && result > 0) {
		vsc_answer(buffer, (size_t)result);     /* (bt_vsc: before the trace, which then shows what bluetoothd gets) */
		trace_stream(&from_controller, false, buffer, (size_t)result);
	}
	return result;
}

/* (pointeruid's probe, defined below) */
typedef struct __IOHIDEvent *IOHIDEventRef_;
extern void IOHIDEventGetFloatMultiple(IOHIDEventRef_ event, const uint32_t *fields, double *values, CFIndex count);
static void my_get_float_multiple(IOHIDEventRef_ event, const uint32_t *fields, double *values, CFIndex count);

/* (dyld's interposing: this library is inserted, DYLD_INSERT_LIBRARIES; both daemons call these from their own code) */
__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement, *original;
} interposed[] = {
	{ (const void *)my_create, (const void *)IOHIDUserDeviceCreateWithOptions },
	{ (const void *)my_schedule, (const void *)IOHIDUserDeviceScheduleWithDispatchQueue },
	{ (const void *)my_unschedule, (const void *)IOHIDUserDeviceUnscheduleFromDispatchQueue },
	{ (const void *)my_get_report, (const void *)IOHIDUserDeviceRegisterGetReportWithReturnLengthCallback },
	{ (const void *)my_set_report, (const void *)IOHIDUserDeviceRegisterSetReportCallback },
	{ (const void *)my_copy_service, (const void *)IOHIDUserDeviceCopyService },
	{ (const void *)my_handle_report, (const void *)IOHIDUserDeviceHandleReport },
	{ (const void *)my_handle_report_time, (const void *)IOHIDUserDeviceHandleReportWithTimeStamp },
	{ (const void *)my_connect, (const void *)connect },
	{ (const void *)my_write, (const void *)write },
	{ (const void *)my_read, (const void *)read },
	{ (const void *)my_get_float_multiple, (const void *)IOHIDEventGetFloatMultiple },     /* (pointeruid's probe) */
};

/*
 * Boot-arg bt_hid_test=1 (bluetoothd only, with bt_hid=1; 2026-11-30, while BLE pairing is still to be seen working):
 * the input half without a radio. (bluetoothd: BTLEServer starts only when an LE HID device connects -- run 115437 had\r\n * none, so a test in it never ran.) From 120 s after bluetoothd starts, every 30 s, 12 times, it types "hakios" as key
 * records (usage page 7) and moves the pointer 20 steps down and right -- through post(), as a paired device's reports
 * go -- so backboardd's libhakios.dylib (inject.c send_bthid) makes its Bluetooth keyboard and mouse services and
 * their events. A test opens Spotlight (a text field with the focus) and takes pictures (tools/bthid-test.ps1).
 */
static void
hid_selftest(void *context)
{
	static const uint16_t word[] = { 0x0b, 0x04, 0x0e, 0x0c, 0x12, 0x16 };      /* h a k i o s */
	static unsigned rounds;

	(void)context;
	for (unsigned i = 0; i < sizeof(word) / sizeof(word[0]); i++) {
		post(HAKIOS_BUTTON_DOWN, BTHID_KEY | 7u << 16 | word[i], 0, 0);
		usleep(40000);
		post(HAKIOS_BUTTON_UP, BTHID_KEY | 7u << 16 | word[i], 0, 0);
		usleep(60000);
	}
	/* (run 120418: keys typed, no pointer in the pictures -- 20 steps down-right only, then still: iOS hides a still
	   pointer within seconds. Now a square, 3 times round, ~5 s of motion. Run 121322: the pointer drawn, but parked
	   in the top-left corner where it starts -- a square ends where it began: first towards the middle, round 1) */
	if (rounds == 0) {
		for (int i = 0; i < 40; i++) {
			post(HAKIOS_BUTTON_DOWN, BTHID_POINTER, 5, 10);
			usleep(16000);
		}
	}
	for (int lap = 0; lap < 3; lap++) {
		static const int8_t side[4][2] = { { 10, 0 }, { 0, 10 }, { -10, 0 }, { 0, -10 } };

		for (int s = 0; s < 4; s++) {
			for (int i = 0; i < 25; i++) {
				post(HAKIOS_BUTTON_DOWN, BTHID_POINTER, side[s][0], side[s][1]);
				usleep(16000);
			}
		}
	}
	say("bt_hid_test=1: round %u: typed \"hakios\" and moved the pointer round a square 3 times\n", ++rounds);
}

/*
 * (bt_hid=1 + bt_hid_test=1, pointeruid only; 11-30 run 145938: backboardd's pointer model moves, but its controller
 * holds no layer -- the picture is pointeruid's, and it stays at 0,0.) A census of pointeruid's pointer classes: every
 * class whose name holds "Pointer" (not NS*), with its methods whose names hold "osition", "Layer", "update" or
 * "Frame", into /var/tmp/hakios-pointeruid.txt (pointeruid runs as mobile: a file, read over usbsh), 5 s after start
 * and again 60 s on (classes loaded late).
 */
#include <objc/runtime.h>

/*
 * (run 151405's census: pointeruid keeps a PUIDPointerState whose modelPointerReferencePosition backboardd's updates
 * set.) Does pointeruid get the position at all: -[PUIDMutablePointerState setModelPointerReferencePosition:] hooked
 * (encoding checked), its calls written to the file (the first 30, then every 200th).
 */
struct pt { double x, y; };
static IMP model_position_original;
static unsigned model_position_calls;

static void
model_position_hook(id self, SEL cmd, struct pt p)
{
	if (++model_position_calls <= 30 || model_position_calls % 200 == 0) {
		FILE *f = fopen("/var/tmp/hakios-pointeruid.txt", "a");

		if (f != NULL) {
			fprintf(f, "setModelPointerReferencePosition #%u: %.1f, %.1f\n", model_position_calls, p.x, p.y);
			/* (run 152536: always 0,0 although backboardd's model moves -- who sets it: the first calls' callers,
			   as image + offset, from the frame-pointer chain) */
			if (model_position_calls <= 3) {
				uintptr_t fp = (uintptr_t)__builtin_frame_address(0);

				for (int i = 0; i < 6 && fp != 0 && (fp & 7) == 0; i++) {
					uintptr_t ret = ((uintptr_t *)fp)[1] & 0x0000007fffffffffUL;
					Dl_info info;

					if (ret != 0 && dladdr((void *)ret, &info) && info.dli_fname != NULL) {
						const char *base = strrchr(info.dli_fname, '/');

						fprintf(f, "  caller %d: %s + %#lx (%s)\n", i, base ? base + 1 : info.dli_fname,
						    (unsigned long)(ret - (uintptr_t)info.dli_fbase), info.dli_sname ? info.dli_sname : "?");
					}
					fp = ((uintptr_t *)fp)[0];
				}
			}
			fclose(f);
		}
	}
	((void (*)(id, SEL, struct pt))model_position_original)(self, cmd, p);
}

/*
 * (run 154059: pointeruid's model position comes from IOHIDEventGetFloatMultiple(event, {PointerX, PointerY}, ...) on
 * the event backboardd routes to it -- pointeruid+0xc5b8 -- and is always 0,0.) Interposed in pointeruid (its main
 * executable calls it): the event's type, the values, and its whole description (children included), the first 6.
 */
typedef struct __IOHIDEvent *IOHIDEventRef_;
extern void IOHIDEventGetFloatMultiple(IOHIDEventRef_ event, const uint32_t *fields, double *values, CFIndex count);
extern uint32_t IOHIDEventGetType(IOHIDEventRef_ event);
static bool in_pointeruid_test;

static void
my_get_float_multiple(IOHIDEventRef_ event, const uint32_t *fields, double *values, CFIndex count)
{
	static unsigned seen;

	IOHIDEventGetFloatMultiple(event, fields, values, count);
	if (in_pointeruid_test && event != NULL && count >= 2 && seen < 6 && (fields[0] >> 16) == 0x11) {
		FILE *f = fopen("/var/tmp/hakios-pointeruid.txt", "a");

		if (f != NULL) {
			char text[1600] = "?";
			CFStringRef d = CFCopyDescription((CFTypeRef)event);

			seen++;
			if (d != NULL) {
				CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8);
				CFRelease(d);
			}
			fprintf(f, "GetFloatMultiple #%u: type %u, fields %#x %#x -> %.2f %.2f\n%s\n", seen, IOHIDEventGetType(event),
			    fields[0], fields[1], values[0], values[1], text);
			fclose(f);
		}
	}
}

static void
pointeruid_hook(void)
{
	Class cls = objc_getClass("PUIDMutablePointerState");
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName("setModelPointerReferencePosition:")) : NULL;
	const char *e = m ? method_getTypeEncoding(m) : "(none)";
	FILE *f = fopen("/var/tmp/hakios-pointeruid.txt", "a");

	if (m != NULL && strcmp(e, "v32@0:8{CGPoint=dd}16") == 0 && model_position_original == NULL) {
		model_position_original = method_setImplementation(m, (IMP)model_position_hook);
	}
	if (f != NULL) {
		fprintf(f, "hook setModelPointerReferencePosition: %s -> %s\n", e, model_position_original ? "hooked" : "not hooked");
		fclose(f);
	}
}

static void
pointeruid_census(void *context)
{
	FILE *f;

	if (context == NULL) {
		pointeruid_hook();
	}
	f = fopen("/var/tmp/hakios-pointeruid.txt", "a");
	unsigned n = 0, shown = 0;
	Class *classes;

	if (f == NULL) {
		return;
	}
	fprintf(f, "== census %s (pid %d)\n", context != NULL ? "at 60 s" : "at 5 s", getpid());
	classes = objc_copyClassList(&n);
	for (unsigned i = 0; i < n && shown < 120; i++) {
		const char *name = class_getName(classes[i]);
		unsigned m = 0;
		Method *methods;

		if (strstr(name, "Pointer") == NULL || strncmp(name, "NS", 2) == 0) {
			continue;
		}
		shown++;
		fprintf(f, "class %s (image %s)\n", name, class_getImageName(classes[i]) ? class_getImageName(classes[i]) : "?");
		methods = class_copyMethodList(classes[i], &m);
		for (unsigned j = 0; j < m; j++) {
			const char *sel = sel_getName(method_getName(methods[j]));

			if (strstr(sel, "osition") || strstr(sel, "Layer") || strstr(sel, "update") || strstr(sel, "Frame")) {
				fprintf(f, "  -%s %s\n", sel, method_getTypeEncoding(methods[j]) ? method_getTypeEncoding(methods[j]) : "");
			}
		}
		free(methods);
	}
	free(classes);
	fprintf(f, "== %u classes looked at, %u with Pointer\n", n, shown);
	fclose(f);
}

__attribute__((constructor))
static void
bthid_init(void)
{
	if (strcmp(getprogname(), "pointeruid") == 0) {
		char args[1100] = "";
		size_t n = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) == 0 && strstr(args, "bt_hid_test=1") != NULL) {
			in_pointeruid_test = true;
			dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), NULL,
			    pointeruid_census);
			dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_main_queue(), (void *)1,
			    pointeruid_census);
		}
		return;
	}
	if (on()) {
		char args[1100] = "";
		size_t n = sizeof(args) - 1;

		say("bt_hid=1: Bluetooth keyboards and mice to backboardd through %s\n", HAKIOS_TOUCH_DEVICE);
		if (strcmp(getprogname(), "bluetoothd") == 0 && sysctlbyname("kern.bootargs", args, &n, NULL, 0) == 0 &&
		    strstr(args, "bt_hid_test=1") != NULL) {
			for (int i = 0; i < 12; i++) {
				dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(120 + 30 * i) * NSEC_PER_SEC),
				    dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), NULL, hid_selftest);
			}
			say("bt_hid_test=1: \"hakios\" typed and the pointer moved every 30 s from 120 s on, 12 times\n");
		}
	}
}
