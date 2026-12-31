/* Standalone. No device, network or actual clock changes. Run in an empty temporary directory. */
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#define RTC_DB "."
#define RTC_OWNER getuid()
static int failed, n, unavailable, partial, setting_failed;
static uint64_t wall, changed, calls;
static uint32_t tick = 500;
static int
sysctlbyname(const char *key, void *bytes, size_t *nbytes, void *unused, size_t zero)
{
	if (unavailable || strcmp(key, "kern.hakios.rtc_seconds") || *nbytes != 4 || unused || zero) return -1;
	if (!tick) { errno = ERANGE; return -1; }
	memcpy(bytes, &tick, 4);
	return 0;
}
static int
get_tv(struct timeval *tv, void *tz)
{
	tv->tv_sec = wall;
	return tz ? -1 : 0;
}
static int
set_tv(uint64_t new_time)
{
	++calls;
	if (!setting_failed) changed = new_time;
	return setting_failed ? -1 : 0;
}
static ssize_t
maybe_short(int fd, const void *bytes, size_t length)
{
	return write(fd, bytes, partial ? length / 2 : length);
}
#define gettimeofday get_tv
#define write maybe_short
#include "../overlays/userland/src/rtc_offset.h"
#undef gettimeofday
#undef write
#define CHECK(x) do { ++n; if (!(x)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); ++failed; } } while (0)
#define BOOT(epoch) rtc_boot(1, "1", (epoch), set_tv)
int
main(void)
{
	char scratch[] = "/tmp/hakios-rtc-XXXXXX";
	if (!mkdtemp(scratch) || chdir(scratch)) return 2;
	umask(0077);
	struct rtc_record r;
	struct stat st;
	uint64_t start = 1798761599; /* 2026-12-31 23:59:59 UTC */
	wall = start;
	CHECK(rtc_boot(0, "1", "1798761599", set_tv) == RTC_NONE);
	CHECK(rtc_boot(1, NULL, "1798761599", set_tv) == RTC_NONE);
	CHECK(rtc_boot(1, "0", "1798761599", set_tv) == RTC_NONE);
	CHECK(rtc_boot(1, "1x", "1798761599", set_tv) == RTC_NONE);
	CHECK(BOOT(NULL) == RTC_NO_FILE && !calls);
	unavailable = 1;
	CHECK(BOOT("1798761599") == RTC_NO_COUNT);
	unavailable = 0;
	CHECK(BOOT("1798761599x") == RTC_BAD_HOST);
	CHECK(BOOT("1798761199") == RTC_BAD_HOST);
	CHECK(BOOT("1798761601") == RTC_BAD_HOST);
	CHECK(BOOT("99999999999999999999") == RTC_BAD_HOST);
	CHECK(BOOT("1798761599") == RTC_SAVED && !calls);
	CHECK(stat(RTC_FILE, &st) == 0 && (st.st_mode & 07777) == 0600 && st.st_nlink == 1);
	CHECK(rtc_load(&r) && r.utc == start && r.count == 500);
	tick += 2;
	wall = 0;
	CHECK(BOOT(NULL) == RTC_RESTORED && calls == 1 && changed == 1798761601);
	setting_failed = 1;
	CHECK(BOOT(NULL) == RTC_SET_ERROR);
	setting_failed = 0;
	wall = start + 86400;
	CHECK(BOOT(NULL) == RTC_NEWER && calls == 2);
	CHECK(rtc_confirm(start + 2, wall, tick) == RTC_REJECT);
	CHECK(rtc_confirm(start + 2, start - 3600, tick) == RTC_REJECT);
	CHECK(rtc_confirm(start + 2, start, tick) == RTC_CONFIRMED);
	CHECK(rtc_load(&r) && r.count == 500);
	partial = 1;
	CHECK(rtc_confirm(start + 50, start + 51, tick) == RTC_FAILED);
	partial = 0;
	CHECK(rtc_load(&r) && r.count == 500);
	CHECK(rtc_confirm(start + 50, start + 51, tick) == RTC_NETWORK);
	CHECK(rtc_load(&r) && r.count == tick && r.utc == start + 50);
	int fd = open(RTC_TEMP, O_CREAT | O_WRONLY | O_EXCL, 0600);
	CHECK(fd >= 0 && write(fd, "cut", 3) == 3 && !close(fd));
	wall = 1;
	CHECK(BOOT(NULL) == RTC_RESTORED && changed == start + 50 && access(RTC_TEMP, F_OK));
	tick = 80;
	CHECK(BOOT(NULL) == RTC_BACKWARDS && !rtc_load(&r));
	CHECK(rtc_save(500, start));
	tick = 0;
	CHECK(BOOT(NULL) == RTC_BACKWARDS && !rtc_load(&r));
	tick = 601;
	CHECK(BOOT(NULL) == RTC_NO_FILE);
	CHECK(!rtc_save(0, start) && !rtc_save(UINT32_MAX, start) && !rtc_save(1, RTC_LIMIT));
	CHECK(rtc_save(1, RTC_LIMIT - 1) && BOOT(NULL) == RTC_RANGE);
	CHECK(rtc_save(2000000000, start) && rtc_load(&r) && rtc_predict(&r, 2000000001) == start + 1);
	CHECK(!chmod(RTC_FILE, 0644) && !rtc_load(&r) && !rtc_save(2, start));
	CHECK(!chmod(RTC_FILE, 0600) && !link(RTC_FILE, "other") && !rtc_load(&r) && !rtc_save(2, start));
	CHECK(!unlink(RTC_FILE) && !symlink("other", RTC_FILE) && !rtc_load(&r) && !rtc_save(2, start));
	CHECK(!unlink(RTC_FILE) && !symlink("other", RTC_TEMP) && !rtc_save(2, start));
	CHECK(!unlink(RTC_TEMP) && !rename("other", RTC_FILE) && rtc_load(&r));
	fd = open(RTC_FILE, O_WRONLY);
	++r.utc;
	CHECK(fd >= 0 && write(fd, &r, sizeof(r)) == sizeof(r) && !close(fd) && !rtc_load(&r));
	CHECK(!truncate(RTC_FILE, 5) && !rtc_load(&r));
	CHECK(!chmod(".", 0777) && !rtc_save(2, start) && !chmod(".", 0700));
	uint8_t tag[8] = { 5, 1, 8 }, pkt[48] = { 0x24, 2 };
	memcpy(pkt + 24, tag, 8);
	pkt[40] = 1;
	CHECK(rtc_reply(pkt, 48, tag) && !rtc_reply(pkt, 47, tag));
	pkt[24] ^= 1;
	CHECK(!rtc_reply(pkt, 48, tag));
	pkt[24] ^= 1;
	pkt[0] = 0xe4;
	CHECK(!rtc_reply(pkt, 48, tag));
	pkt[0] = 0x23;
	CHECK(!rtc_reply(pkt, 48, tag));
	pkt[0] = 0x14;
	CHECK(!rtc_reply(pkt, 48, tag));
	pkt[0] = 0x1c;
	pkt[1] = 16;
	CHECK(!rtc_reply(pkt, 48, tag));
	pkt[1] = 0;
	CHECK(!rtc_reply(pkt, 48, tag));
	CHECK(!unlink(RTC_FILE) && !chdir("/") && !rmdir(scratch));
	printf("rtc offset: %d checks, %d failed\n", n, failed);
	return failed != 0;
}
