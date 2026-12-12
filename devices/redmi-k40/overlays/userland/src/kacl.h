/*
 * (2026-12-12, TODO A7) Extended ACLs for the programs built on libmini (init, var_store): the kernel's own
 * calls, without libSystem's acl_* layer.
 *
 * The ACL of a file is not an extended attribute one can list or set: the kernel keeps it in
 * com.apple.system.Security, and listxattr/getxattr/setxattr hide and refuse every com.apple.system.* name
 * (xattr_protected). It is read with lstat64_extended (342), which copies out a struct kauth_filesec, and
 * set with chmod_extended (282), which takes one -- both in host byte order (bsd/sys/kauth.h,
 * kern_authorization.c kauth_copyinfilesec; the kernel turns it to disk order itself). libSystem's
 * acl_get_file / acl_set_file are these two calls underneath.
 *
 * An ACE's flags are the kind (1 allow, 2 deny) and the inheritance bits together, exactly as acl_set_tag_type
 * and acl_add_flag_np put them; its rights are acl_perm_t's bits. Who it is for is a GUID: the kernel here has
 * no external resolver (CONFIG_EXT_RESOLVER is macOS only), so it understands only the compatibility GUIDs that
 * Libinfo's mbr_identifier_to_uuid makes for a uid or a gid -- FFFFEEEE-DDDD-CCCC-BBBB-AAAA + the uid,
 * ABCDEFAB-CDEF-ABCD-EFAB-CDEF + the gid (kern_credential.c, kauth_cred_cache_lookup).
 *
 * The text form is libSystem's acl_to_text form ("!#acl 1", then "user|group:GUID:name:id:allow[,flags]:perms"
 * a line), with an empty name (nothing here can look names up) and, for rights no name covers, one 0xHEX word.
 * kacl_from_text takes that, libSystem's own output among it.
 */
#ifndef KACL_H
#define KACL_H

#define SYS_chmod_extended_     282
#define SYS_lstat64_extended_   342

#define KACL_MAX                128             /* KAUTH_ACL_MAX_ENTRIES */
#define KACL_NOACL              0xffffffffu     /* KAUTH_FILESEC_NOACL */
#define KACL_MAGIC              0x012cc16du     /* KAUTH_FILESEC_MAGIC */
#define KACL_ID_NONE            (0xffffffffu - 100)     /* KAUTH_UID_NONE, KAUTH_GID_NONE */

#define KACE_ALLOW              1u
#define KACE_DENY               2u
#define KACE_KINDMASK           0xfu
#define KACE_INHERITED          (1u << 4)
#define KACE_FILE_INHERIT       (1u << 5)
#define KACE_DIRECTORY_INHERIT  (1u << 6)
#define KACE_LIMIT_INHERIT      (1u << 7)
#define KACE_ONLY_INHERIT       (1u << 8)
#define KACE_INHERIT_CONTROL    (KACE_FILE_INHERIT | KACE_DIRECTORY_INHERIT | KACE_LIMIT_INHERIT | KACE_ONLY_INHERIT)

struct kace {
	uint8_t         guid[16];
	uint32_t        flags;
	uint32_t        rights;
};

/* struct kauth_filesec: 44 bytes, then the entries */
struct kacl {
	uint32_t        magic;
	uint8_t         owner[16];
	uint8_t         group[16];
	uint32_t        count;
	uint32_t        acl_flags;
	struct kace     ace[KACL_MAX];
};

/*
 * PATH's ACL (not followed through a symbolic link) into ACL. Returns its number of entries, 0 for none (no
 * ACL, or an empty one), -1 when the kernel would not say (errno).
 */
static inline int
kacl_get(const char *path, struct kacl *acl)
{
	struct stat st;
	uint64_t size = sizeof(*acl);

	memset(acl, 0, sizeof(*acl));
	if (mini_syscall(SYS_lstat64_extended_, (long)path, (long)&st, (long)acl, (long)&size, 0, 0) != 0) {
		return -1;
	}
	if (size == 0 || acl->magic != KACL_MAGIC || acl->count == KACL_NOACL) {
		acl->count = 0;
		return 0;
	}
	if (acl->count > KACL_MAX || size < 44 + (uint64_t)acl->count * sizeof(struct kace)) {
		errno = 34;     /* ERANGE: more than the kernel itself allows, or cut short */
		acl->count = 0;
		return -1;
	}
	return (int)acl->count;
}

/* PATH's ACL replaced by ACL (followed through a symbolic link: call it on files and directories only). */
static inline int
kacl_set(const char *path, const struct kacl *acl)
{
	struct kacl copy;

	memcpy(&copy, acl, 44 + (size_t)acl->count * sizeof(struct kace));
	copy.magic = KACL_MAGIC;
	memset(copy.owner, 0, sizeof(copy.owner));
	memset(copy.group, 0, sizeof(copy.group));
	return (int)mini_syscall(SYS_chmod_extended_, (long)path, (long)KACL_ID_NONE, (long)KACL_ID_NONE, -1L,
	                         (long)&copy, 0);
}

/* the compatibility GUID of a gid (GROUP 1) or a uid */
static inline void
kacl_compat_guid(uint8_t *guid, int group, uint32_t id)
{
	static const uint8_t user_prefix[12] = { 0xff, 0xff, 0xee, 0xee, 0xdd, 0xdd, 0xcc, 0xcc, 0xbb, 0xbb, 0xaa, 0xaa };
	static const uint8_t group_prefix[12] = { 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef };

	memcpy(guid, group ? group_prefix : user_prefix, 12);
	guid[12] = (uint8_t)(id >> 24);
	guid[13] = (uint8_t)(id >> 16);
	guid[14] = (uint8_t)(id >> 8);
	guid[15] = (uint8_t)id;
}

/* 1 for a compatibility GUID (*GROUP and *ID say whose), 0 otherwise */
static inline int
kacl_guid_id(const uint8_t *guid, int *group, uint32_t *id)
{
	uint8_t probe[16];

	for (int g = 0; g < 2; g++) {
		kacl_compat_guid(probe, g, 0);
		if (memcmp(probe, guid, 12) == 0) {
			*group = g;
			*id = (uint32_t)guid[12] << 24 | (uint32_t)guid[13] << 16 | (uint32_t)guid[14] << 8 | guid[15];
			return 1;
		}
	}
	return 0;
}

/*
 * What a directory (ISDIR) or a file made inside a directory with ACL PARENT is given by the kernel itself:
 * kern_authorization.c kauth_acl_inherit -- each entry that is inherited by such an object, marked inherited,
 * no longer inherit-only, and without its inheritance bits on a file or where the entry limits inheritance.
 */
static inline void
kacl_inherit(const struct kacl *parent, int isdir, struct kacl *child)
{
	memset(child, 0, 44);
	child->magic = KACL_MAGIC;
	for (uint32_t i = 0; i < parent->count; i++) {
		struct kace e = parent->ace[i];

		if (!(e.flags & (isdir ? KACE_DIRECTORY_INHERIT : KACE_FILE_INHERIT))) {
			continue;
		}
		e.flags = (e.flags | KACE_INHERITED) & ~KACE_ONLY_INHERIT;
		if ((e.flags & KACE_LIMIT_INHERIT) || !isdir) {
			e.flags &= ~KACE_INHERIT_CONTROL;
		}
		child->ace[child->count++] = e;
	}
}

static inline int
kacl_equal(const struct kacl *a, const struct kacl *b)
{
	return a->count == b->count && memcmp(a->ace, b->ace, (size_t)a->count * sizeof(struct kace)) == 0;
}

/* ---- the text form ---- */

/* (unused: init does not print ACLs as text) */
static const struct {
	uint32_t        bit;
	const char     *file, *dir;
} kacl_perms[] __attribute__((unused)) = {
	{ 1u << 1, "read", "list" }, { 1u << 2, "write", "add_file" }, { 1u << 3, "execute", "search" },
	{ 1u << 4, "delete", "delete" }, { 1u << 5, "append", "add_subdirectory" },
	{ 1u << 6, "delete_child", "delete_child" }, { 1u << 7, "readattr", "readattr" },
	{ 1u << 8, "writeattr", "writeattr" }, { 1u << 9, "readextattr", "readextattr" },
	{ 1u << 10, "writeextattr", "writeextattr" }, { 1u << 11, "readsecurity", "readsecurity" },
	{ 1u << 12, "writesecurity", "writesecurity" }, { 1u << 13, "chown", "chown" },
	{ 1u << 20, "synchronize", "synchronize" },
};

static const struct {
	uint32_t        bit;
	const char     *name;
} kacl_flag_names[] __attribute__((unused)) = {
	{ KACE_INHERITED, "inherited" }, { KACE_FILE_INHERIT, "file_inherit" },
	{ KACE_DIRECTORY_INHERIT, "directory_inherit" }, { KACE_LIMIT_INHERIT, "limit_inherit" },
	{ KACE_ONLY_INHERIT, "only_inherit" },
};

struct kacl_out {
	char   *at;
	size_t  left;
	int     full;
};

static inline void
kacl_put(struct kacl_out *o, const char *s)
{
	size_t n = strlen(s);

	if (n >= o->left) {
		o->full = 1;
		return;
	}
	memcpy(o->at, s, n + 1);
	o->at += n;
	o->left -= n;
}

static inline void
kacl_put_hex(struct kacl_out *o, uint32_t v, int digits, int prefix)
{
	char text[16];
	int k = 0;

	if (prefix) {
		text[k++] = '0';
		text[k++] = 'x';
	}
	if (digits == 0) {
		for (digits = 1; digits < 8 && (v >> (4 * digits)) != 0; digits++) {
		}
	}
	for (int i = digits - 1; i >= 0; i--) {
		text[k++] = "0123456789ABCDEF"[(v >> (4 * i)) & 0xf];
	}
	text[k] = 0;
	kacl_put(o, text);
}

static inline void
kacl_put_guid(struct kacl_out *o, const uint8_t *g)
{
	for (int i = 0; i < 16; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10) {
			kacl_put(o, "-");
		}
		kacl_put_hex(o, g[i], 2, 0);
	}
}

/* ACL as text into BUF (SIZE bytes, NUL-terminated); its length, or 0 when it did not fit */
static inline size_t
kacl_to_text(const struct kacl *acl, int isdir, char *buf, size_t size)
{
	struct kacl_out o = { buf, size, 0 };

	if (size == 0) {
		return 0;
	}
	buf[0] = 0;
	kacl_put(&o, "!#acl 1\n");
	for (uint32_t i = 0; i < acl->count; i++) {
		const struct kace *e = &acl->ace[i];
		uint32_t id = 0, rights = e->rights, kind = e->flags & KACE_KINDMASK;
		int group = 1, known = kacl_guid_id(e->guid, &group, &id), first = 1;
		char digits[12];
		int k = 0;

		kacl_put(&o, group ? "group:" : "user:");
		kacl_put_guid(&o, e->guid);
		kacl_put(&o, "::");
		if (known) {
			do {
				digits[k++] = (char)('0' + id % 10);
				id /= 10;
			} while (id > 0);
			while (k > 0) {
				char c[2] = { digits[--k], 0 };

				kacl_put(&o, c);
			}
		}
		kacl_put(&o, kind == KACE_DENY ? ":deny" : ":allow");
		for (size_t f = 0; f < sizeof(kacl_flag_names) / sizeof(kacl_flag_names[0]); f++) {
			if (e->flags & kacl_flag_names[f].bit) {
				kacl_put(&o, ",");
				kacl_put(&o, kacl_flag_names[f].name);
			}
		}
		kacl_put(&o, ":");
		for (size_t p = 0; p < sizeof(kacl_perms) / sizeof(kacl_perms[0]); p++) {
			if (rights & kacl_perms[p].bit) {
				kacl_put(&o, first ? "" : ",");
				kacl_put(&o, isdir ? kacl_perms[p].dir : kacl_perms[p].file);
				rights &= ~kacl_perms[p].bit;
				first = 0;
			}
		}
		if (rights != 0) {
			kacl_put(&o, first ? "" : ",");
			kacl_put_hex(&o, rights, 0, 1);
		}
		kacl_put(&o, "\n");
	}
	return o.full ? 0 : size - o.left;
}

static inline int
kacl_hexval(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* the word [S, E) is NAME */
static inline int
kacl_word_is(const char *s, const char *e, const char *name)
{
	size_t n = strlen(name);

	return (size_t)(e - s) == n && strncmp(s, name, n) == 0;
}

/* TEXT (LEN bytes, not NUL-terminated) into ACL. 1 when every line was understood. */
static inline int
kacl_from_text(const char *text, size_t len, struct kacl *acl)
{
	const char *end = text + len, *line = text;

	memset(acl, 0, 44);
	acl->magic = KACL_MAGIC;
	if (len < 7 || strncmp(text, "!#acl 1", 7) != 0) {
		return 0;
	}
	while (line < end && *line != '\n') {
		line++;
	}
	while (line < end) {
		const char *field[6], *stop[6], *p;
		struct kace e;
		int nf = 0, group, have_guid = 0;
		uint32_t id = 0;

		line++;                                         /* past the '\n' */
		if (line >= end) {
			break;
		}
		for (p = line; p < end && *p != '\n'; p++) {
		}
		if (p == line) {
			continue;
		}
		/* tag:guid:name:id:kind[,flags]:perms */
		field[0] = line;
		for (const char *q = line; q < p && nf < 6; q++) {
			if (*q == ':') {
				stop[nf++] = q;
				if (nf < 6) {
					field[nf] = q + 1;
				}
			}
		}
		if (nf != 5) {
			return 0;
		}
		stop[5] = p;
		memset(&e, 0, sizeof(e));
		if (kacl_word_is(field[0], stop[0], "group")) {
			group = 1;
		} else if (kacl_word_is(field[0], stop[0], "user")) {
			group = 0;
		} else {
			return 0;
		}
		if (stop[1] > field[1]) {
			int k = 0, hi = -1;

			for (const char *q = field[1]; q < stop[1]; q++) {
				int v = kacl_hexval(*q);

				if (*q == '-') {
					continue;
				}
				if (v < 0 || k >= 16) {
					return 0;
				}
				if (hi < 0) {
					hi = v;
				} else {
					e.guid[k++] = (uint8_t)(hi << 4 | v);
					hi = -1;
				}
			}
			if (k != 16 || hi >= 0) {
				return 0;
			}
			have_guid = 1;
		}
		if (!have_guid) {
			if (stop[3] == field[3]) {
				return 0;               /* a name alone: nothing here can look it up */
			}
			for (const char *q = field[3]; q < stop[3]; q++) {
				if (*q < '0' || *q > '9') {
					return 0;
				}
				id = id * 10 + (uint32_t)(*q - '0');
			}
			kacl_compat_guid(e.guid, group, id);
		}
		/* kind and flags */
		for (const char *w = field[4]; w < stop[4];) {
			const char *we = w;
			int found = 0;

			while (we < stop[4] && *we != ',') {
				we++;
			}
			if (w == field[4]) {
				if (kacl_word_is(w, we, "allow")) {
					e.flags |= KACE_ALLOW;
				} else if (kacl_word_is(w, we, "deny")) {
					e.flags |= KACE_DENY;
				} else {
					return 0;
				}
				found = 1;
			}
			for (size_t f = 0; !found && f < sizeof(kacl_flag_names) / sizeof(kacl_flag_names[0]); f++) {
				if (kacl_word_is(w, we, kacl_flag_names[f].name)) {
					e.flags |= kacl_flag_names[f].bit;
					found = 1;
				}
			}
			if (!found) {
				return 0;
			}
			w = we < stop[4] ? we + 1 : we;
		}
		/* rights */
		for (const char *w = field[5]; w < stop[5];) {
			const char *we = w;
			int found = 0;

			while (we < stop[5] && *we != ',') {
				we++;
			}
			for (size_t q = 0; !found && q < sizeof(kacl_perms) / sizeof(kacl_perms[0]); q++) {
				if (kacl_word_is(w, we, kacl_perms[q].file) || kacl_word_is(w, we, kacl_perms[q].dir)) {
					e.rights |= kacl_perms[q].bit;
					found = 1;
				}
			}
			if (!found && we - w > 2 && w[0] == '0' && w[1] == 'x') {
				uint32_t v = 0;

				for (const char *q = w + 2; q < we; q++) {
					int h = kacl_hexval(*q);

					if (h < 0) {
						return 0;
					}
					v = v << 4 | (uint32_t)h;
				}
				e.rights |= v;
				found = 1;
			}
			if (!found) {
				return 0;
			}
			w = we < stop[5] ? we + 1 : we;
		}
		if (acl->count >= KACL_MAX) {
			return 0;
		}
		acl->ace[acl->count++] = e;
		line = p;
	}
	return 1;
}

#endif /* KACL_H */
