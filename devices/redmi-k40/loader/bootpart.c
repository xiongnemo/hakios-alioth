/* ------------------------------------------------------------------------ */
/* Dual boot from boot_a: the tail's handoff record, the iOS bundle         */
/*
 * Included by loader.c after flashboot.c (crypto.c's sha256, fb_fnv) when built with LOADER_BOOTPART
 * (build-loader.sh: LOADER_BOOTPART=1). Off by default: without it the loader is the one it was, byte for byte.
 *
 * boot_a holds Android's boot image with a tail at 0x40 of its kernel (docs/alioth/dualboot.md, devices/redmi-k40/
 * dualboot/). On `reboot rtc` from Android the tail copies the Silicium UEFI and an XNUP container to where
 * prebuilt/BootShim.bin puts them for `fastboot boot`, and this loader starts with that container: loader.efi, a
 * "handoff" record the tail filled (what it saw in ABL's device tree), and a "bundle" entry -- "boot_a 4000000": the
 * iOS bundle is in boot_a's free space at that offset, a 4 KiB header (size, SHA-256: dualboot.h) and an XNUP container
 * with the kernel, its root disk and its arguments. It is read through the firmware's BlockIo (UFS), read only, into
 * the payload window, checked, and then run as the one-shot payload of `fastboot boot ios-boot.img` is: the system
 * image from the DSU, the kernel, a reset at the end -- the restart reason is 0 then, so the reset is Android's.
 *
 * Anything wrong -- no such partition, a header or a hash that does not match -- is said on the screen, and after
 * ten seconds the phone resets into Android. A payload from the tail never reaches fb_standalone() (the menu of an
 * installed device, which writes darwin's boot state). Nothing in this file writes to any storage.
 */
#include "../dualboot/dualboot.h"

static const char bootpart_mark[] = "bootpart: v1";         /* mkdualboot.py and dualboot/check.py look for it */

static struct db_handoff bp_handoff;    /* the tail's record, copied out before the window is read into */
static int bp_have_handoff;
static char bp_part[40];                /* where the bundle is: a GPT name and a byte offset */
static uint64_t bp_offset;
static int bp_have_bundle;

static int
bp_ends_with(const char *s, const char *tail)
{
	unsigned n = 0, m = 0;

	while (s[n]) n++;
	while (tail[m]) m++;
	return m <= n && str_eq(s + n - m, tail);
}

/* the "handoff" and "bundle" entries of the payload at payload_at (parse_payload's walk; kept apart from it) */
static void
bootpart_scan(void)
{
	const struct payload_header *ph = (const struct payload_header *)(uintptr_t)payload_at;

	if (ph->magic != PAYLOAD_MAGIC) {
		return;
	}
	const uint8_t *p = (const uint8_t *)(ph + 1), *pend = p + ph->size;
	while (p + sizeof(struct payload_entry) <= pend) {
		const struct payload_entry *e = (const struct payload_entry *)p;
		const uint8_t *data = p + sizeof(*e);

		if (e->name[0] == 0) {
			break;
		}
		if (str_eq(e->name, "handoff") && e->size >= sizeof(bp_handoff) &&
		    memcmp(data, DB_HANDOFF_MAGIC, 8) == 0) {
			memcpy(&bp_handoff, data, sizeof(bp_handoff));
			bp_handoff.slot_suffix[sizeof(bp_handoff.slot_suffix) - 1] = 0;
			bp_have_handoff = 1;
		} else if (str_eq(e->name, "bundle") && e->size > 2 && e->size < sizeof(bp_part)) {
			unsigned k = 0;
			while (k < e->size && data[k] != ' ' && data[k] != 0 && k < sizeof(bp_part) - 1) {
				bp_part[k] = (char)data[k];
				k++;
			}
			bp_part[k] = 0;
			if (k > 0 && k < e->size && data[k] == ' ') {
				bp_offset = parse_number((const char *)data + k + 1, 16);
				bp_have_bundle = 1;
			}
		}
		p += sizeof(*e) + ((e->size + 15) & ~15u);
	}
}

static void
bootpart_print_handoff(void)
{
	if (!bp_have_handoff) {
		return;
	}
	print("dualboot (%s): started by boot_a's tail: why %x, pureason %x, rules %x, slot '%s'\n", bootpart_mark,
	    (uint64_t)bp_handoff.why, (uint64_t)bp_handoff.pureason, (uint64_t)bp_handoff.rules, bp_handoff.slot_suffix);
	print("dualboot: ABL's FDT at %x (%d bytes), the kernel slot at %x, ABL's sp %x, EL%d, SCTLR_EL1 %x\n",
	    bp_handoff.dtb, (uint64_t)bp_handoff.fdt_size, bp_handoff.image_base, bp_handoff.abl_sp,
	    bp_handoff.current_el >> 2, bp_handoff.sctlr_el1);
	if (bp_have_bundle) {
		print("dualboot: the iOS bundle: %s at %x\n", bp_part, bp_offset);
	}
}

/* the bundle into the payload window and checked: NULL, or why not */
static const char *
bootpart_load(void)
{
	struct db_bundle_header h;
	efi_block_io *bio;
	uint64_t bs, addr = payload_at, rounded, done = 0, t0 = READ_SYSREG(CNTVCT_EL0);
	uint8_t sum[32];

	if (bp_have_handoff && bp_handoff.slot_suffix[0] && !bp_ends_with(bp_part, bp_handoff.slot_suffix)) {
		return "the bundle's partition is not of the slot ABL booted";
	}
	if ((bio = partition_named(bp_part)) == NULL) {
		return "no partition of that name";
	}
	bs = bio->media->block_size;
	if (bs < 512 || bs > DB_BUNDLE_HDR || DB_BUNDLE_HDR % bs || bp_offset % bs) {
		return "the partition's block size does not divide the bundle's place";
	}
	if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, bp_offset / bs, DB_BUNDLE_HDR, ufs_buffer))) {
		return "the bundle's header cannot be read";
	}
	memcpy(&h, ufs_buffer, sizeof(h));
	if (memcmp(h.magic, DB_BUNDLE_MAGIC, 8) != 0) {
		return "no bundle there (boot_a was written by something else since: Magisk?)";
	}
	if (fb_fnv((const uint8_t *)&h, 80, 0xcbf29ce484222325ULL) != h.header_sum) {
		return "the bundle's header is torn";
	}
	h.label[sizeof(h.label) - 1] = 0;
	rounded = (h.size + bs - 1) / bs * bs;
	if (h.size <= 16 || h.size > DB_BUNDLE_MAX || h.size > PAYLOAD_MAX_SIZE - 0x100000ULL ||
	    (bp_offset + DB_BUNDLE_HDR + rounded) / bs > bio->media->last_block + 1) {
		return "the bundle's size is out of bounds";
	}
	/* the payload window: reserved in the phone's memory map -- claim it if the firmware lets us (fb_load_slot) */
	(void)BS->allocate_pages(2 /* AllocateAddress */, 2 /* EfiLoaderData */, PAYLOAD_MAX_SIZE >> 12, &addr);
	SAY("dualboot: reading the iOS bundle \"%s\" (%d bytes) from %s at %x\n", h.label, h.size, bp_part, bp_offset);
	while (done < rounded) {
		uint64_t n = rounded - done < (4ULL << 20) ? rounded - done : (4ULL << 20);
		if (EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, (bp_offset + DB_BUNDLE_HDR + done) / bs, n,
		    (uint8_t *)(uintptr_t)(payload_at + done)))) {
			return "a read error in the bundle";
		}
		done += n;
		wdt_pet();
	}
	sha256((const void *)(uintptr_t)payload_at, h.size, sum);
	if (memcmp(sum, h.sha256, 32) != 0) {
		return "the bundle does not match its SHA-256";
	}
	if (((const struct payload_header *)(uintptr_t)payload_at)->magic != PAYLOAD_MAGIC ||
	    ((const struct payload_header *)(uintptr_t)payload_at)->size + 8ULL > h.size) {
		return "the bundle is not an XNUP container";
	}
	clean_dcache(payload_at, payload_at + h.size);
	SAY("dualboot: the bundle is in and its SHA-256 matches (%d ms)\n",
	    (READ_SYSREG(CNTVCT_EL0) - t0) / (READ_SYSREG(CNTFRQ_EL0) / 1000));
	return NULL;
}

static void __attribute__((noreturn))
bootpart_give_up(const char *why)
{
	SAY("dualboot: iOS cannot start: %s\n", why);
	SAY("dualboot: Android starts in 10 s (nothing was written)\n");
	for (int i = 0; i < 10; i++) {
		wdt_pet();
		BS->stall(1000000);
	}
	reboot();
	for (;;) {
	}
}

/*
 * From efi_main, after the USB mode had its chance: a payload from boot_a's tail has no kernel; the bundle gives it
 * one, or the phone resets into Android. Returns only with the kernel's payload in the window.
 */
static void
bootpart_one_shot(int have_payload, const struct payload_info *pi)
{
	const char *why;

	if (!have_payload || pi->kernel != NULL || (!bp_have_bundle && !bp_have_handoff)) {
		return;
	}
	if (!bp_have_bundle) {
		bootpart_give_up("the payload says nothing of a bundle");
	}
	if ((why = bootpart_load()) != NULL) {
		bootpart_give_up(why);
	}
}

/* "oem handoff": the tail's record (read only) */
static unsigned
bp_put(char *b, unsigned at, const char *s, uint64_t v, int hex)
{
	char t[20];
	int i = 0;

	while (*s && at < 59) {
		b[at++] = *s++;
	}
	if (hex >= 0) {
		do {
			t[i++] = "0123456789abcdef"[hex ? v & 15 : v % 10];
			v = hex ? v >> 4 : v / 10;
		} while (v);
		while (i && at < 59) {
			b[at++] = t[--i];
		}
	}
	b[at] = 0;
	return at;
}

static void
bootpart_command(void)
{
	char b[64];
	unsigned n;

	if (!bp_have_handoff) {
		fb_reply("FAIL", "no handoff record: not started by boot_a's tail");
		return;
	}
	n = bp_put(b, 0, "why ", bp_handoff.why, 1);
	n = bp_put(b, n, " pureason ", bp_handoff.pureason, 1);
	n = bp_put(b, n, " rules ", bp_handoff.rules, 1);
	n = bp_put(b, n, " slot ", 0, -1);
	bp_put(b, n, bp_handoff.slot_suffix[0] ? bp_handoff.slot_suffix : "-", 0, -1);
	fb_reply("INFO", b);
	n = bp_put(b, 0, "fdt ", bp_handoff.dtb, 1);
	n = bp_put(b, n, " size ", bp_handoff.fdt_size, 0);
	bp_put(b, n, " kernel slot ", bp_handoff.image_base, 1);
	fb_reply("INFO", b);
	n = bp_put(b, 0, "EL", bp_handoff.current_el >> 2, 0);
	n = bp_put(b, n, " SCTLR_EL1 ", bp_handoff.sctlr_el1, 1);
	bp_put(b, n, " ABL sp ", bp_handoff.abl_sp, 1);
	fb_reply("INFO", b);
	if (bp_have_bundle) {
		n = bp_put(b, 0, "bundle in ", 0, -1);
		n = bp_put(b, n, bp_part, 0, -1);
		bp_put(b, n, " at ", bp_offset, 1);
		fb_reply("INFO", b);
	}
	fb_reply("OKAY", "");
}
