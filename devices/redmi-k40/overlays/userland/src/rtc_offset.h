/* The PMIC runs in its own time base. Keep a calibration pair so a counter
 * reset is distinguishable from an offset. Only init restores the calendar.
 * This file is private to the retained HFS volume on the K40. */
#ifndef HAKIOS_RTC_OFFSET_H
#define HAKIOS_RTC_OFFSET_H

#ifndef RTC_DB
#define RTC_DB "/private/var/db"
#define RTC_OWNER 0
#endif
#define RTC_FILE RTC_DB "/rtc-offset"
#define RTC_TEMP RTC_FILE ".new"
#ifdef MINI_H
#define RTC_RESET_ERROR 34 /* ERANGE */
#define RTC_FLAGS (0x0100 | 0x0004) /* Darwin O_NOFOLLOW | O_NONBLOCK */
#else
#define RTC_RESET_ERROR ERANGE
#define RTC_FLAGS (O_NOFOLLOW | O_NONBLOCK)
#endif
#define RTC_FIRST 1704067200ULL /* 2024 */
#define RTC_LIMIT 4102444800ULL /* 2100 */
struct rtc_record {
	uint32_t version, count, utc, check;
};

static inline int
rtc_sane(uint64_t utc)
{
	return utc >= RTC_FIRST && utc < RTC_LIMIT;
}

static inline int
rtc_count_now(uint32_t *count)
{
	size_t len = sizeof(*count);
	return sysctlbyname("kern.hakios.rtc_seconds", count, &len, NULL, 0) == 0 &&
	    len == sizeof(*count) && *count != 0 && *count != UINT32_MAX;
}

static inline int
rtc_safe_dir(void)
{
	struct stat st;
	return lstat(RTC_DB, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR &&
	    st.st_uid == RTC_OWNER && !(st.st_mode & 0022);
}

static inline int
rtc_private(const struct stat *st)
{
	return (st->st_mode & (S_IFMT | 07777)) == (S_IFREG | 0600) &&
	    st->st_nlink == 1 && st->st_uid == RTC_OWNER;
}

static inline uint32_t
rtc_check(const struct rtc_record *r)
{
	return ~(r->version ^ r->count ^ ((r->utc << 13) | (r->utc >> 19)));
}

static inline int
rtc_load(struct rtc_record *r)
{
	struct stat st;
	if (!rtc_safe_dir() || lstat(RTC_FILE, &st) || !rtc_private(&st)) return 0;
	int fd = open(RTC_FILE, O_RDONLY | RTC_FLAGS, 0);
	if (fd < 0) return 0;
	int ok = fstat(fd, &st) == 0 && rtc_private(&st) && st.st_size == sizeof(*r) &&
	    read(fd, r, sizeof(*r)) == sizeof(*r);
	close(fd);
	return ok && r->version == 1 && r->count && r->count != UINT32_MAX &&
	    rtc_sane(r->utc) && r->check == rtc_check(r);
}

/* The directory entry has already changed. Warn when its persistence
 * cannot be confirmed, including on volumes without directory fsync. */
static inline void
rtc_sync_dir(void)
{
	int fd = open(RTC_DB, O_RDONLY | O_DIRECTORY | RTC_FLAGS, 0);
	if (fd < 0 || fsync(fd) != 0)
		printf("rtc-offset: warning: directory sync failed (errno %d)\n", errno);
	if (fd >= 0) close(fd);
}

/* PID 1 only, after rtc_load has checked the directory and private file.
 * Do not let an obsolete pair become valid again as the count catches up. */
static inline void
rtc_discard_reset(void)
{
	if (unlink(RTC_FILE) != 0) {
		printf("rtc-offset: counter reset, unlink failed (errno %d)\n", errno);
		return;
	}
	rtc_sync_dir();
}

static inline int
rtc_save(uint32_t count, uint64_t utc)
{
	struct stat st;
	if (!rtc_sane(utc) || !count || count == UINT32_MAX || !rtc_safe_dir()) return 0;
	if (lstat(RTC_FILE, &st) == 0 ? !rtc_private(&st) : errno != 2 /* ENOENT */) return 0;
	struct rtc_record r = { 1, count, (uint32_t)utc, 0 };
	r.check = rtc_check(&r);
	int fd = open(RTC_TEMP, O_WRONLY | O_CREAT | O_EXCL | RTC_FLAGS, 0600);
	if (fd < 0) return 0;
	int ok = fstat(fd, &st) == 0 && rtc_private(&st) &&
	    write(fd, &r, sizeof(r)) == sizeof(r) && fsync(fd) == 0;
	if (close(fd) || !ok || rename(RTC_TEMP, RTC_FILE)) {
		unlink(RTC_TEMP);
		return 0;
	}
	rtc_sync_dir();
	return 1;
}

static inline uint64_t
rtc_predict(const struct rtc_record *r, uint32_t count)
{
	if (count < r->count || count == UINT32_MAX) return 0;
	uint64_t utc = (uint64_t)r->utc + (count - r->count);
	return rtc_sane(utc) ? utc : 0;
}

/* Do not persist the build date, firmware guess or a manual time change. */
static inline int
rtc_host_sample(const char *arg, uint64_t wall)
{
	uint64_t seconds = 0;
	if (!arg || !rtc_sane(wall)) return 0;
	for (; *arg; ++arg) {
		if (*arg < '0' || *arg > '9' || seconds >= RTC_LIMIT) return 0;
		seconds = seconds * 10 + (*arg - '0');
	}
	return rtc_sane(seconds) && wall >= seconds && wall - seconds <= 300;
}

enum rtc_result {
	RTC_NONE, RTC_NO_COUNT, RTC_BAD_DIR, RTC_NO_FILE, RTC_BACKWARDS, RTC_RANGE,
	RTC_NEWER, RTC_SAVED, RTC_BAD_HOST, RTC_WRITE_ERROR, RTC_RESTORED, RTC_SET_ERROR
};

/* Only PID 1 calls this, before launchd. No concurrent network writer yet. */
static inline int
rtc_boot(int kept, const char *enabled, const char *epoch, int (*set_clock)(uint64_t))
{
	struct rtc_record r;
	struct timeval now;
	struct stat st;
	uint32_t count;
	if (!kept || !enabled || strcmp(enabled, "1") != 0) return RTC_NONE;
	errno = 0;
	if (!rtc_count_now(&count)) {
		if (errno != RTC_RESET_ERROR) return RTC_NO_COUNT;
		if (rtc_load(&r)) rtc_discard_reset();
		return RTC_BACKWARDS;
	}
	if (!rtc_safe_dir()) return RTC_BAD_DIR;
	if (!lstat(RTC_TEMP, &st) && rtc_private(&st)) unlink(RTC_TEMP);
	int valid = rtc_load(&r);
	int reset = valid && count < r.count;
	if (gettimeofday(&now, NULL)) {
		if (reset) rtc_discard_reset();
		return RTC_NO_COUNT;
	}
	/* Replace even a stale record by rename, without unlinking it first.
	 * If replacement fails, a reset still invalidates the previous pair. */
	int host = rtc_host_sample(epoch, now.tv_sec);
	if (host && rtc_save(count, now.tv_sec)) return RTC_SAVED;
	if (reset) rtc_discard_reset();
	if (epoch) return host ? RTC_WRITE_ERROR : RTC_BAD_HOST;
	if (reset) return RTC_BACKWARDS;
	if (!valid) return RTC_NO_FILE;
	uint64_t guess = rtc_predict(&r, count);
	if (!guess) return RTC_RANGE;
	if (now.tv_sec >= (int64_t)guess) return RTC_NEWER;
	return set_clock(guess) == 0 ? RTC_RESTORED : RTC_SET_ERROR;
}

static inline int
rtc_agrees(uint64_t network, uint64_t wall)
{
	return rtc_sane(network) && rtc_sane(wall) && network <= wall + 2 && wall <= network + 2;
}

enum rtc_sync { RTC_REJECT, RTC_CONFIRMED, RTC_NETWORK, RTC_FAILED };

static inline int
rtc_confirm(uint64_t utc, uint64_t wall, uint32_t count)
{
	struct rtc_record old;
	if (!rtc_agrees(utc, wall) || count == 0 || count == UINT32_MAX) return RTC_REJECT;
	if (rtc_load(&old) && rtc_agrees(utc, rtc_predict(&old, count))) return RTC_CONFIRMED;
	return rtc_save(count, utc) ? RTC_NETWORK : RTC_FAILED;
}

static inline int
rtc_reply(const uint8_t *pkt, size_t bytes, const uint8_t *tag)
{
	if (bytes != 48 || (pkt[0] >> 6) == 3 || (pkt[0] & 7) != 4 ||
	    !pkt[1] || pkt[1] > 15 || memcmp(pkt + 24, tag, 8) != 0) return 0;
	unsigned version = (pkt[0] >> 3) & 7;
	return (version == 3 || version == 4) && (pkt[40] || pkt[41] || pkt[42] || pkt[43]);
}
#endif
