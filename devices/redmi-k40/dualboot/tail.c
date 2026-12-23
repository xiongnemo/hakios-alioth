/*
 * The tail: the code at 0x40 of boot_a's kernel Image (dualboot.h), run by ABL's jump to the kernel before Linux.
 * tail.S calls tail_main() on its own stack; it returns 0 for Android (tail.S then branches to code1, the original
 * `b stext`, with x0..x3 as ABL gave them) or the address to enter the UEFI at, after the copies below.
 *
 * MMU off, D-cache off (ABL's PreparePlatformHardware): every load and store here is to Device memory, so aligned
 * only (-mstrict-align) and nothing written outside the copies, the handoff record and the stack. The iOS path does
 * what prebuilt/BootShim.bin does for `fastboot boot` today -- the FD to its base, the XNUP container to the payload
 * window -- and refuses (Android) when a copy could overlap the kernel slot itself, where this code and its stack are.
 */
#include "dualboot.h"

_Static_assert(__builtin_offsetof(struct db_params, stack_off) == 72, "tail.S DB_STACK_OFF");
_Static_assert(sizeof(struct db_params) == 88, "mkdualboot's layout");
_Static_assert(sizeof(struct db_handoff) == DB_HANDOFF_SIZE, "handoff size");

__attribute__((section(".params"), used, aligned(8)))
struct db_params db_params = {
	.magic = DB_PARAMS_MAGIC,
	.version = 1,
	.rules = DB_RULE_ALARM,
};

static int
overlaps(db_u64 a, db_u64 an, db_u64 b, db_u64 bn)
{
	return a < b + bn && b < a + an;
}

/* "HKDTAIL1" as a little-endian word: compared as a number, so that the string is in the image once (mkdualboot finds
   the parameters by it) */
#define DB_PARAMS_MAGIC_LE 0x314c494154444b48ULL

static void
copy64(db_u64 dst, db_u64 src, db_u64 n)
{
	volatile db_u64 *d = (volatile db_u64 *)dst;
	const volatile db_u64 *s = (const volatile db_u64 *)src;

	for (db_u64 i = 0; i < n / 8; i++) {
		d[i] = s[i];
	}
}

static db_u64
read_current_el(void)
{
	db_u64 v;
	__asm__ volatile("mrs %0, CurrentEL" : "=r"(v));
	return v;
}

static db_u64
read_sctlr_el1(void)
{
	db_u64 v;
	__asm__ volatile("mrs %0, sctlr_el1" : "=r"(v));
	return v;
}

db_u64
tail_main(db_u64 image, const db_u8 *fdt, db_u64 abl_sp)
{
	const struct db_params *p = &db_params;
	struct db_seen seen;
	db_u64 fd_src, xnup_src, xnup_n, slot_end;

	if (!db_decide(fdt, p->rules, &seen)) {
		return 0;
	}
	/* iOS: the parameters as mkdualboot left them, and copies that cannot land on this code or its stack */
	fd_src = image + p->fd_off;
	xnup_src = image + p->xnup_off;
	xnup_n = p->xnup_size;
	slot_end = image + p->image_size;
	if (*(const db_u64 *)(const void *)p->magic != DB_PARAMS_MAGIC_LE || p->version != 1 || p->fd_size == 0 || ((p->fd_size | xnup_n) & 15) ||
	    ((p->fd_base | p->payload_base | fd_src | xnup_src) & 15) || p->fd_off + p->fd_size > p->image_size ||
	    p->xnup_off + xnup_n > p->image_size || xnup_n < 16 || xnup_n > DB_BUNDLE_MAX ||
	    overlaps(p->fd_base, p->fd_size, image, slot_end - image) ||
	    overlaps(p->payload_base, xnup_n, image, slot_end - image) ||
	    overlaps(p->fd_base, p->fd_size, p->payload_base, xnup_n) ||
	    p->handoff_off + DB_HANDOFF_SIZE > xnup_n || (p->handoff_off & 7)) {
		return 0;
	}
	copy64(p->fd_base, fd_src, p->fd_size);
	copy64(p->payload_base, xnup_src, xnup_n);
	if (*(volatile db_u32 *)p->payload_base != 0x50554e58u) {      /* "XNUP" */
		return 0;
	}
	if (p->handoff_off != 0) {
		struct db_handoff h;
		db_u8 *hb = (db_u8 *)&h;

		for (unsigned i = 0; i < sizeof(h); i++) {
			hb[i] = 0;
		}
		for (int i = 0; i < 8; i++) {
			h.magic[i] = DB_HANDOFF_MAGIC[i];
		}
		h.version = 1;
		h.verdict = 1;
		h.why = seen.why;
		h.pureason = seen.pureason;
		h.rules = p->rules;
		h.fdt_size = seen.fdt_size;
		h.dtb = (db_u64)fdt;
		h.image_base = image;
		h.abl_sp = abl_sp;
		h.current_el = read_current_el();
		h.sctlr_el1 = read_sctlr_el1();
		for (int i = 0; i < 8; i++) {
			h.slot_suffix[i] = seen.slot_suffix[i];
		}
		copy64(p->payload_base + p->handoff_off, (db_u64)&h, sizeof(h));
	}
	return p->fd_base;
}
