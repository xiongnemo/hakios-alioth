/*
 * The tail's decision (../decide.c, the same file the tail is built from) on the PC: on made-up device trees in
 * run.sh, and on the ones dumped from the phone (/sys/firmware/fdt: work/notes/untethered-signals-1214.md 3.3 D).
 *
 *   decide_host [--rules alarm|key|alarm,key|force] [--expect ios|android] [--misalign N] FILE.dtb
 *
 * Prints the verdict and what was seen; with --expect, exits 1 when the verdict differs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dualboot.h"

static unsigned
parse_rules(const char *s)
{
	unsigned r = 0;

	if (strstr(s, "alarm")) r |= DB_RULE_ALARM;
	if (strstr(s, "key")) r |= DB_RULE_KEY;
	if (strstr(s, "force")) r |= DB_RULE_FORCE_IOS;
	return r;
}

int
main(int argc, char **argv)
{
	unsigned rules = DB_RULE_ALARM, misalign = 0;
	const char *expect = NULL, *path = NULL;
	static const struct { unsigned bit; const char *name; } whys[] = {
		{ DB_WHY_FDT, "fdt" }, { DB_WHY_CHOSEN, "chosen" }, { DB_WHY_BOOTARGS, "bootargs" },
		{ DB_WHY_PUREASON, "pureason" }, { DB_WHY_ALARMBOOT, "alarmboot" }, { DB_WHY_NORMAL, "force_normal_boot" },
		{ DB_WHY_PU_SOFT, "pu-soft" }, { DB_WHY_PU_COLDKEY, "pu-coldkey" }, { DB_WHY_RULE_ALARM, "RULE-ALARM" },
		{ DB_WHY_RULE_KEY, "RULE-KEY" }, { DB_WHY_FORCED, "FORCED" }, { DB_WHY_BAD, "BAD-FDT" },
	};

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--rules") && i + 1 < argc) rules = parse_rules(argv[++i]);
		else if (!strcmp(argv[i], "--expect") && i + 1 < argc) expect = argv[++i];
		else if (!strcmp(argv[i], "--misalign") && i + 1 < argc) misalign = (unsigned)atoi(argv[++i]);
		else path = argv[i];
	}
	if (path == NULL) {
		fprintf(stderr, "usage: decide_host [--rules R] [--expect ios|android] [--misalign N] FILE.dtb\n");
		return 2;
	}
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		perror(path);
		return 2;
	}
	/* 8-aligned like ABL's (page-aligned) FDT, then moved by --misalign bytes */
	static unsigned long long store[(DB_FDT_MAX + 64) / 8];
	unsigned char *buf = (unsigned char *)store + misalign;
	size_t n = fread(buf, 1, DB_FDT_MAX, f);
	fclose(f);
	memset(buf + n, 0, 8);

	struct db_seen seen;
	int ios = db_decide(buf, rules, &seen);
	printf("%-7s pureason=%08x fdt=%u suffix=%s why=", ios ? "iOS" : "Android", seen.pureason, seen.fdt_size,
	    seen.slot_suffix[0] ? seen.slot_suffix : "-");
	const char *sep = "";
	for (unsigned i = 0; i < sizeof(whys) / sizeof(whys[0]); i++) {
		if (seen.why & whys[i].bit) {
			printf("%s%s", sep, whys[i].name);
			sep = ",";
		}
	}
	printf("  (%s)\n", path);
	if (expect != NULL && strcmp(expect, ios ? "ios" : "android") != 0) {
		printf("  UNEXPECTED: wanted %s\n", expect);
		return 1;
	}
	return 0;
}
