/*
 * The tail's decision: Android or iOS, from the flattened device tree ABL hands the kernel in x0.
 *
 * Built twice from this one file: into the tail (aarch64, freestanding, MMU off -- every data access is Device memory,
 * so only naturally aligned loads: -mstrict-align, and the FDT is read a 32-bit word at a time) and for the host
 * (dualboot/test: the same function on made-up device trees and on the ones dumped from the phone).
 *
 * The rule (work/notes/untethered-signals-1214.md): Android always, unless
 *   DB_RULE_ALARM  /chosen/bootargs has the token androidboot.alarmboot=true -- ABL adds it for restart reason 3, which
 *                  the PixelOS kernel writes for `reboot rtc` and ABL clears as it reads it (one boot) -- and
 *                  /chosen/pureason says a software reboot: class 0x40000 (a restart reason was written) with neither
 *                  the RTC nor the power-key bit in the PMIC's PON byte (a real RTC-alarm power-on has bit 2);
 *   DB_RULE_KEY    (off unless asked for) bootargs lacks androidboot.force_normal_boot=1 (ABL's recovery mode: vol-up,
 *                  or a recovery request) and pureason is a cold power-key boot: class 0x80000 (no restart reason),
 *                  PON byte exactly KPDPWR, not warm. The key itself is not in the device tree.
 *   DB_RULE_FORCE_IOS  RAM tests only.
 * Anything that does not parse is Android.
 */
#include "dualboot.h"

#define FDT_MAGIC       0xd00dfeedu
#define FDT_BEGIN_NODE  1u
#define FDT_END_NODE    2u
#define FDT_PROP        3u
#define FDT_NOP         4u
#define FDT_END         9u

/* a big-endian word at a 4-byte aligned address */
static db_u32
be32(const db_u8 *p)
{
	db_u32 v = *(const db_u32 *)(const void *)p;

	return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
}

/* is the NUL-terminated string at s (no further than end) exactly want */
static int
str_is(const db_u8 *s, const db_u8 *end, const char *want)
{
	while (s < end && *want && *s == (db_u8)*want) {
		s++;
		want++;
	}
	return s < end && *want == 0 && *s == 0;
}

static int
tok_is(const db_u8 *t, db_u32 n, const char *want)
{
	db_u32 i = 0;

	while (i < n && want[i] && t[i] == (db_u8)want[i]) {
		i++;
	}
	return i == n && want[i] == 0;
}

static int
tok_starts(const db_u8 *t, db_u32 n, const char *prefix, db_u32 *plen)
{
	db_u32 i = 0;

	while (prefix[i]) {
		if (i >= n || t[i] != (db_u8)prefix[i]) {
			return 0;
		}
		i++;
	}
	*plen = i;
	return 1;
}

static int
is_space(db_u8 c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* the tokens of the kernel command line that matter here */
static void
scan_bootargs(const db_u8 *s, db_u32 len, struct db_seen *seen)
{
	db_u32 i = 0, start, n, plen;

	while (i < len && s[i]) {
		while (i < len && s[i] && is_space(s[i])) {
			i++;
		}
		start = i;
		while (i < len && s[i] && !is_space(s[i])) {
			i++;
		}
		n = i - start;
		if (n == 0) {
			continue;
		}
		if (tok_is(s + start, n, "androidboot.alarmboot=true")) {
			seen->why |= DB_WHY_ALARMBOOT;
		} else if (tok_is(s + start, n, "androidboot.force_normal_boot=1")) {
			seen->why |= DB_WHY_NORMAL;
		} else if (tok_starts(s + start, n, "androidboot.slot_suffix=", &plen)) {
			db_u32 k;
			for (k = 0; k < sizeof(seen->slot_suffix) - 1 && plen + k < n; k++) {
				seen->slot_suffix[k] = (char)s[start + plen + k];
			}
			seen->slot_suffix[k] = 0;
		}
	}
}

/* walk the FDT for /chosen/bootargs and /chosen/pureason; 0 when it is not a sound FDT */
static int
read_chosen(const db_u8 *fdt, struct db_seen *seen)
{
	db_u32 total, off_struct, off_strings, version, size_strings, size_struct, at, end, depth = 0;
	int in_chosen = 0;

	if (fdt == 0 || ((unsigned long)fdt & 3) != 0 || be32(fdt) != FDT_MAGIC) {
		return 0;
	}
	total = be32(fdt + 4);
	off_struct = be32(fdt + 8);
	off_strings = be32(fdt + 12);
	version = be32(fdt + 20);
	size_strings = be32(fdt + 32);
	size_struct = be32(fdt + 36);
	if (total < 40 || total > DB_FDT_MAX || version < 17 || (off_struct & 3) != 0 ||
	    off_struct > total || size_struct > total - off_struct ||
	    off_strings > total || size_strings > total - off_strings) {
		return 0;
	}
	seen->fdt_size = total;
	seen->why |= DB_WHY_FDT;
	at = off_struct;
	end = off_struct + size_struct;
	while (at + 4 <= end) {
		db_u32 tok = be32(fdt + at);

		at += 4;
		if (tok == FDT_BEGIN_NODE) {
			db_u32 n = 0;
			while (at + n < end && fdt[at + n] != 0) {
				n++;
			}
			if (at + n >= end) {
				return 0;
			}
			depth++;
			if (depth == 2 && !in_chosen && !(seen->why & DB_WHY_CHOSEN) &&
			    str_is(fdt + at, fdt + end, "chosen")) {
				in_chosen = 1;
				seen->why |= DB_WHY_CHOSEN;
			}
			at += (n + 1 + 3) & ~3u;
		} else if (tok == FDT_END_NODE) {
			if (depth == 0) {
				return 0;
			}
			if (in_chosen && depth == 2) {
				return 1;                       /* all of /chosen has been seen */
			}
			depth--;
		} else if (tok == FDT_PROP) {
			db_u32 len, nameoff;
			if (at + 8 > end) {
				return 0;
			}
			len = be32(fdt + at);
			nameoff = be32(fdt + at + 4);
			at += 8;
			if (len > end - at) {
				return 0;
			}
			if (in_chosen && depth == 2) {
				const db_u8 *name = fdt + off_strings + nameoff, *names_end = fdt + off_strings + size_strings;
				if (nameoff >= size_strings) {
					return 0;
				}
				if (str_is(name, names_end, "bootargs")) {
					if (len > 0 && fdt[at + len - 1] == 0) {
						seen->why |= DB_WHY_BOOTARGS;
						scan_bootargs(fdt + at, len, seen);
					}
				} else if (str_is(name, names_end, "pureason")) {
					if (len == 4) {
						/* the value sits right after the 12 bytes of token, len and nameoff: 4-aligned */
						seen->pureason = be32(fdt + at);
						seen->why |= DB_WHY_PUREASON;
					}
				}
			}
			at += (len + 3) & ~3u;
		} else if (tok == FDT_NOP) {
			continue;
		} else if (tok == FDT_END) {
			return depth == 0;
		} else {
			return 0;
		}
	}
	return 0;                                       /* ran off the structure block */
}

int
db_decide(const db_u8 *fdt, db_u32 rules, struct db_seen *seen)
{
	db_u32 pu;
	int ok;

	seen->why = 0;
	seen->pureason = 0;
	seen->fdt_size = 0;
	seen->slot_suffix[0] = 0;
	ok = read_chosen(fdt, seen);
	if (!ok) {
		seen->why |= DB_WHY_BAD;
	}
	pu = seen->pureason;
	if (seen->why & DB_WHY_PUREASON) {
		if ((pu & DB_PU_CLASS_MASK) == DB_PU_CLASS_WRITTEN && (pu & (DB_PU_PON_RTC | DB_PU_PON_KPDPWR)) == 0) {
			seen->why |= DB_WHY_PU_SOFT;
		}
		if ((pu & DB_PU_CLASS_MASK) == DB_PU_CLASS_NONE && (pu & (0xffu | DB_PU_WARM)) == DB_PU_PON_KPDPWR) {
			seen->why |= DB_WHY_PU_COLDKEY;
		}
	}
	if (rules & DB_RULE_FORCE_IOS) {
		seen->why |= DB_WHY_FORCED;
		return 1;
	}
	if (!ok) {
		return 0;
	}
	if ((rules & DB_RULE_ALARM) && (seen->why & DB_WHY_ALARMBOOT) && (seen->why & DB_WHY_PU_SOFT)) {
		seen->why |= DB_WHY_RULE_ALARM;
		return 1;
	}
	if ((rules & DB_RULE_KEY) && (seen->why & DB_WHY_BOOTARGS) && !(seen->why & DB_WHY_NORMAL) &&
	    (seen->why & DB_WHY_PU_COLDKEY)) {
		seen->why |= DB_WHY_RULE_KEY;
		return 1;
	}
	return 0;
}
