/* The two main-bundle results cached by QuartzCore 20F66. Only the initializer of a fresh
 * dispatch_once may set an answer. Never replace a result or modify a bundle dictionary. */
#ifndef HAKIOS_APP_120_H
#define HAKIOS_APP_120_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static unsigned
app120_mode(const char *args)
{
	unsigned mode = 0;
	for (const char *p = args; p && *p;) {
		p += strspn(p, " \t");
		size_t n = strcspn(p, " \t");
		if (n >= 8 && !memcmp(p, "app_120=", 8)) {
			if (mode || n != 9 || (p[8] != '1' && p[8] != '2')) return 0;
			mode = p[8] - '0';
		}
		p += n;
	}
	return mode;
}

/* Match the UI library's .app/.appex directory suffixes in the image and
 * installed bundles, including nested UI. Exclude Apple identifiers in either. */
static bool
app120_target(const char *path, bool apple)
{
	if (apple || !path) return false;
	if (!strncmp(path, "/private/", 9)) path += 8;
	if (strncmp(path, "/Applications/", 14) &&
	    strncmp(path, "/var/containers/Bundle/Application/", 35) &&
	    strncmp(path, "/var/mobile/Containers/Bundle/Application/", 42)) return false;
	const char *end = strrchr(path, '/');
	return end && end[1] && (!memcmp(end - 4, ".app", 4) || !memcmp(end - 6, ".appex", 6));
}

static bool
app120_layout(const uint8_t uuid[16], uintptr_t section, size_t bytes, uintptr_t first)
{
	static const uint8_t expected[16] = {
		0xdc, 0x2d, 0xd4, 0xc1, 0x78, 0x66, 0x34, 0x43, 0x80, 0x50, 0xfc, 0x91, 0x5a, 0x02, 0x04, 0xc1
	};
	return uuid && !memcmp(uuid, expected, sizeof(expected)) && section && first >= section &&
	    !(first & 7) && bytes >= 25 && first - section <= bytes - 25;
}

static void
app120_yes(void *value)
{
	*(uint8_t *)value = 1;
}

/* The 20F66 block stores one byte 8 bytes after its predicate. -1 means there is no
 * published result. Skip predicates already in use by QuartzCore. */
static int
app120_read(dispatch_once_t *once)
{
	return __atomic_load_n(once, __ATOMIC_ACQUIRE) == -1L ? ((uint8_t *)once)[8] : -1;
}

/* Observe published data only. The APT flag and its once token are not
 * adjacent. Never call into an image by treating an address as an IMP. */
static int
app120_flag(uintptr_t start, size_t n, uintptr_t token, uintptr_t value)
{
	if (!start || token < start || value < start || n < sizeof(dispatch_once_t) ||
	    token - start > n - sizeof(dispatch_once_t) || value - start >= n ||
	    token % _Alignof(dispatch_once_t)) return -1;
	if (__atomic_load_n((dispatch_once_t *)token, __ATOMIC_ACQUIRE) != -1L) return -1;
	return *(const uint8_t *)value != 0;
}

static int
app120_prefers(int apt, int phone)
{
	return apt == 1 ? phone : apt;
}

static int
app120_disable(uint32_t sdk, int cached)
{
	return sdk >= 0xb0000 || cached == 1 ? 1 : sdk ? cached : -1;
}

static unsigned
app120_apply(unsigned mode, dispatch_once_t *first)
{
	unsigned fresh = 0;
	for (unsigned i = 0; mode == 1 && i < 2; i++) {
		dispatch_once_t *once = (dispatch_once_t *)((uint8_t *)first + i * 16);
		if (__atomic_load_n(once, __ATOMIC_ACQUIRE) != 0) continue;
		dispatch_once_f(once, (uint8_t *)once + 8, app120_yes);
		if (app120_read(once) == 1) fresh |= 1u << i;
	}
	return fresh;
}
#endif
