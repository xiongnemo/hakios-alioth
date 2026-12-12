/*
 * (2026-12-12, TODO A7) aclinfo [-r DEPTH] PATH...: what a file or directory lets whom do -- mode, owner, file flags
 * and its extended ACL.
 *
 * containermanagerd makes the directories of a system container nobody's (-2) with mode 0000 and opens them with an
 * ACL on the container's root, which its directories inherit (init.c, var_fix). ls shows neither the ACL nor, on this
 * test root, anything at all, so this says per path:
 *   PATH: mode 0755, owner 0:0, flags 0x0, directory
 *     !#acl 1                                       <- acl_to_text(acl_get_link_np(PATH, ACL_TYPE_EXTENDED))
 *     group:ABCDEFAB-CDEF-ABCD-EFAB-CDEF0000012B:systemusers:299:allow,...:list,add_file,...
 *     [0] ABCDEFAB-CDEF-ABCD-EFAB-CDEF0000012B flags 0x161 rights 0x3ffe
 * or "no extended ACL". The bracketed lines are each entry as the kernel holds it (flags: 1 allow / 2 deny with the
 * inheritance bits, 0x10 inherited, 0x20 file_inherit, 0x40 directory_inherit, 0x80 limit_inherit, 0x100 only_inherit;
 * rights: acl_perm_t's bits) -- the form init's var_fix lines use, to hold them side by side. A symbolic link is not
 * followed. -r DEPTH: the directories' contents too, DEPTH levels down.
 */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/stat.h>
#include <uuid/uuid.h>

static const char *
kind(mode_t mode)
{
	switch (mode & S_IFMT) {
	case S_IFDIR:
		return "directory";
	case S_IFREG:
		return "file";
	case S_IFLNK:
		return "symbolic link";
	default:
		return "other";
	}
}

static void
show_acl(const char *path)
{
	static const acl_flag_t flags[] = { ACL_ENTRY_INHERITED, ACL_ENTRY_FILE_INHERIT, ACL_ENTRY_DIRECTORY_INHERIT,
		                            ACL_ENTRY_LIMIT_INHERIT, ACL_ENTRY_ONLY_INHERIT };
	acl_t acl = acl_get_link_np(path, ACL_TYPE_EXTENDED);
	acl_entry_t entry;
	char *text;
	int id = ACL_FIRST_ENTRY, i = 0;

	if (acl == NULL) {
		if (errno == ENOENT) {
			printf("  no extended ACL\n");
		} else {
			printf("  its ACL cannot be read: %s\n", strerror(errno));
		}
		return;
	}
	text = acl_to_text(acl, NULL);
	if (text != NULL) {
		for (char *line = text, *end; *line; line = *end ? end + 1 : end) {
			end = strchr(line, '\n');
			if (end == NULL) {
				end = line + strlen(line);
			}
			printf("  %.*s\n", (int)(end - line), line);
		}
		acl_free(text);
	} else {
		printf("  (acl_to_text: %s)\n", strerror(errno));
	}
	for (; acl_get_entry(acl, id, &entry) == 0; id = ACL_NEXT_ENTRY, i++) {
		acl_tag_t tag = ACL_UNDEFINED_TAG;
		acl_flagset_t flagset;
		acl_permset_t permset;
		unsigned f = 0, rights = 0;
		uuid_string_t who = "?";
		void *qualifier;

		acl_get_tag_type(entry, &tag);
		f = tag == ACL_EXTENDED_ALLOW ? 1 : tag == ACL_EXTENDED_DENY ? 2 : 0;
		if (acl_get_flagset_np(entry, &flagset) == 0) {
			for (size_t k = 0; k < sizeof(flags) / sizeof(flags[0]); k++) {
				if (acl_get_flag_np(flagset, flags[k]) == 1) {
					f |= (unsigned)flags[k];
				}
			}
		}
		if (acl_get_permset(entry, &permset) == 0) {
			for (unsigned bit = 1; bit <= 20; bit++) {
				if ((bit <= 13 || bit == 20) && acl_get_perm_np(permset, (acl_perm_t)(1u << bit)) == 1) {
					rights |= 1u << bit;
				}
			}
		}
		if ((qualifier = acl_get_qualifier(entry)) != NULL) {
			uuid_unparse_upper(*(const uuid_t *)qualifier, who);
			acl_free(qualifier);
		}
		printf("  [%d] %s flags 0x%x rights 0x%x\n", i, who, f, rights);
	}
	acl_free(acl);
}

static void
show(const char *path, int depth)
{
	struct stat st;

	if (lstat(path, &st) != 0) {
		printf("%s: %s\n", path, strerror(errno));
		return;
	}
	printf("%s: mode %04o, owner %u:%u, flags 0x%x, %s\n", path, (unsigned)(st.st_mode & 07777), st.st_uid,
	       st.st_gid, st.st_flags, kind(st.st_mode));
	show_acl(path);
	if (S_ISDIR(st.st_mode) && depth > 0) {
		DIR *dir = opendir(path);
		struct dirent *d;

		if (dir == NULL) {
			printf("  its contents cannot be read: %s\n", strerror(errno));
			return;
		}
		while ((d = readdir(dir)) != NULL) {
			char child[PATH_MAX];

			if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) {
				continue;
			}
			if (snprintf(child, sizeof(child), "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/",
			             d->d_name) >= (int)sizeof(child)) {
				printf("%s/%s: the path is too long\n", path, d->d_name);
				continue;
			}
			show(child, depth - 1);
		}
		closedir(dir);
	}
}

int
main(int argc, char **argv)
{
	int depth = 0, paths = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) {
			depth = atoi(argv[++i]);
		}
	}
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-r") == 0) {
			i++;
			continue;
		}
		show(argv[i], depth);
		paths++;
	}
	if (paths == 0) {
		fprintf(stderr, "usage: aclinfo [-r DEPTH] PATH...\n");
		return 2;
	}
	return 0;
}
