/*
 * Dual boot from boot_a: what the tail (tail.S, tail.c, decide.c), the packer (tools/mkdualboot.py), its check
 * (dualboot/check.py) and the loader (loader/bootpart.c) agree on. Plain C, no includes: the tail is freestanding.
 *
 * The image (docs/alioth/dualboot.md): Android's own boot_a, its kernel Image patched the way Project-Aloha's
 * DualBootKernelPatcher (MIT) lays it out -- code0 branches to a selector at 0x40, the original branch moves to code1,
 * the UEFI firmware is appended -- with our own selector: it reads the device tree ABL passes in x0, and only on a
 * deliberate signal starts the Silicium UEFI and our loader instead of Linux. No DBKP code is used here.
 *
 *   kernel slot: [Image: code0 = b 0x40, code1 = b stext, tail at 0x40..0xfff] [pad] [FD] [XNUP: loader.efi, handoff,
 *                bundle] -- all of it below the Image's own image_size (its BSS), which ABL keeps free for the kernel
 *   free space of boot_a (past the AVB vbmeta): the iOS bundle -- a block-sized header + an XNUP container (the
 *                kernel, its root disk, its arguments), read by the loader through UFS and checked by SHA-256
 */
#ifndef DUALBOOT_H
#define DUALBOOT_H

typedef unsigned char db_u8;
typedef unsigned int db_u32;
typedef unsigned long long db_u64;

#define DB_TAIL_AT          0x40u            /* the tail's place in the Image: after the 64-byte header */
#define DB_TAIL_END         0x1000u          /* the first byte of the stock Image's .text (checked by mkdualboot) */

/* the rules (db_params.rules); the decision itself is decide.c's */
#define DB_RULE_ALARM       0x001u           /* iOS on androidboot.alarmboot=true after a software reboot (`reboot rtc`) */
#define DB_RULE_KEY         0x002u           /* (optional) iOS on recovery mode from a cold power-key boot (vol-up + power) */
#define DB_RULE_FORCE_IOS   0x100u           /* RAM tests only (V4): iOS whatever the device tree says */

/* what the tail saw (db_seen.why, db_handoff.why) */
#define DB_WHY_FDT          0x0001u          /* a sound FDT header */
#define DB_WHY_CHOSEN       0x0002u          /* /chosen found */
#define DB_WHY_BOOTARGS     0x0004u          /* /chosen/bootargs, NUL-terminated */
#define DB_WHY_PUREASON     0x0008u          /* /chosen/pureason, 4 bytes */
#define DB_WHY_ALARMBOOT    0x0010u          /* the token androidboot.alarmboot=true */
#define DB_WHY_NORMAL       0x0020u          /* the token androidboot.force_normal_boot=1 (absent: ABL's recovery mode) */
#define DB_WHY_PU_SOFT      0x0040u          /* pureason: a restart reason was written (class 0x40000), no RTC/key power-on */
#define DB_WHY_PU_COLDKEY   0x0080u          /* pureason: cold power-key boot (class 0x80000, PON byte = KPDPWR only) */
#define DB_WHY_RULE_ALARM   0x0100u          /* -> iOS by DB_RULE_ALARM */
#define DB_WHY_RULE_KEY     0x0200u          /* -> iOS by DB_RULE_KEY */
#define DB_WHY_FORCED       0x0400u          /* -> iOS by DB_RULE_FORCE_IOS */
#define DB_WHY_BAD          0x8000u          /* the FDT is not sound: Android (unless forced) */
#define DB_WHY_COPY_REFUSED 0x10000u         /* (tail) iOS was chosen, but the copies would overlap: Android */

/* pureason (ABL LinuxLoader, work/notes/untethered-signals-1214.md 1.2): bits 0-7 the PMIC PON_REASON1 byte,
   bit 8 warm reset, bits 16-23 the class of the restart reason ABL read (and cleared) */
#define DB_PU_PON_HARD      0x01u
#define DB_PU_PON_RTC       0x04u
#define DB_PU_PON_KPDPWR    0x80u
#define DB_PU_WARM          0x100u
#define DB_PU_CLASS_MASK    0x00ff0000u
#define DB_PU_CLASS_WRITTEN 0x00040000u      /* restart reason 1, 2, 3 (rtc), 7 or 0x20 */
#define DB_PU_CLASS_NONE    0x00080000u      /* restart reason 0: cold power-on, oem-NN, resets without a reason */

#define DB_FDT_MAX          0x00800000u      /* a larger FDT is not taken (ABL's is < 2 MiB) */

/* the tail's parameters, filled in by mkdualboot (the tail finds them, mkdualboot by DB_PARAMS_MAGIC) */
#define DB_PARAMS_MAGIC     "HKDTAIL1"
struct db_params {
	char magic[8];
	db_u32 version;                      /* 1 */
	db_u32 rules;                        /* DB_RULE_* */
	db_u64 fd_off;                       /* the FD: offset from the Image's first byte, size, where it runs */
	db_u64 fd_size;
	db_u64 fd_base;
	db_u64 xnup_off;                     /* the XNUP container: offset, bytes to copy (16-aligned), where it goes */
	db_u64 xnup_size;
	db_u64 payload_base;
	db_u64 handoff_off;                  /* the handoff record inside the XNUP (0: none) */
	db_u64 stack_off;                    /* the tail's stack top, from the Image's first byte (below image_size) */
	db_u64 image_size;                   /* the Image header's image_size: what ABL keeps free from the Image on */
};

/* written by the tail into the XNUP copy (entry "handoff") on the iOS path; read by the loader (oem handoff) */
#define DB_HANDOFF_MAGIC    "HKDHAND1"
struct db_handoff {
	char magic[8];
	db_u32 version;                      /* 1 */
	db_u32 verdict;                      /* 1: iOS (only that ever reaches the loader) */
	db_u32 why;                          /* DB_WHY_* */
	db_u32 pureason;                     /* host order; 0 when there was none (see why) */
	db_u32 rules;
	db_u32 fdt_size;
	db_u64 dtb;                          /* x0 from ABL */
	db_u64 image_base;                   /* where ABL put the kernel slot */
	db_u64 abl_sp;
	db_u64 current_el;
	db_u64 sctlr_el1;
	char slot_suffix[8];                 /* androidboot.slot_suffix, NUL-terminated ("" when none) */
	db_u8 reserved[48];
};                                           /* 128 bytes */
#define DB_HANDOFF_SIZE     128u

/* the iOS bundle in boot_a's free space: a header block (DB_BUNDLE_HDR bytes), then `size` bytes of XNUP */
#define DB_BUNDLE_MAGIC     "HKDBNDL1"
#define DB_BUNDLE_HDR       4096u
#define DB_BUNDLE_MAX       0x03f00000u      /* the payload window (64 MiB) less the panic log's last MiB */
struct db_bundle_header {
	char magic[8];
	db_u64 size;                         /* bytes of XNUP after the header block */
	db_u8 sha256[32];                    /* of those bytes */
	char label[32];                      /* for the screen and the log */
	db_u64 header_sum;                   /* FNV-1a 64 of the 80 bytes above */
};

/* the decision: 1 = iOS, 0 = Android; `seen` says what was found (decide.c, also built for the host) */
struct db_seen {
	db_u32 why;
	db_u32 pureason;
	db_u32 fdt_size;
	char slot_suffix[8];
};
int db_decide(const db_u8 *fdt, db_u32 rules, struct db_seen *seen);

#endif
