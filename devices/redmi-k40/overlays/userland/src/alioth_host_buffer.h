/* Alioth Metal host storage. All list and active-count operations are
 * serialized by alioth_mirror_lock, including import and view fallback. */
#ifndef ALIOTH_HOST_BUFFER_H
#define ALIOTH_HOST_BUFFER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline bool
alioth_process_select(const char *args, const char *name, const char *key)
{
	const size_t prefix = strlen(key);
	const size_t n = name ? strlen(name) : 0;
	if (!n)
		return false;

	while (args && *args) {
		args += strspn(args, " \t");
		const char *end = args + strcspn(args, " \t");
		if ((size_t)(end - args) >= prefix && !memcmp(args, key, prefix)) {
			const char *v = args + prefix;
			if (end - v == 1 && (*v == '0' || *v == '1'))
				return *v == '1';
			while (n && v < end) {
				const char *comma = (const char *)memchr(v, ',', (size_t)(end - v));
				if ((size_t)((comma ? comma : end) - v) == n && !memcmp(v, name, n))
					return true;
				if (!comma)
					break;
				v = comma + 1;
			}
			return false;
		}
		args = end;
	}
	return false;
}

static inline bool
alioth_host_select(const char *args, const char *name)
{
	return alioth_process_select(args, name, "metal_nocopy=");
}

struct alioth_host_range {
	struct alioth_host_range *next;
	uintptr_t address;
	size_t bytes;
	unsigned active;
	bool direct;
};

enum { ALIOTH_HOST_DIRECT = 1, ALIOTH_HOST_MIRROR = 2 };

/* A second handle for a page would hide a dependency from the driver. A
 * mirror and a direct binding of the same pages would diverge on write. */
static inline unsigned
alioth_host_conflicts(const struct alioth_host_range *list, const struct alioth_host_range *self,
    uintptr_t address, size_t bytes)
{
	unsigned conflicts = 0;
	for (; list; list = list->next) {
		if (list == self)
			continue;
		if (list->address <= address ? address - list->address < list->bytes :
		    list->address - address < bytes)
			conflicts |= list->direct ? ALIOTH_HOST_DIRECT : ALIOTH_HOST_MIRROR;
	}
	return conflicts;
}

static inline bool
alioth_host_can_demote(const struct alioth_host_range *list, const struct alioth_host_range *self)
{
	return self->direct && !self->active &&
	    !alioth_host_conflicts(list, self, self->address, self->bytes);
}
#endif
