/*
 * Process 1 of the Darwin bring-up, until it hands over to the real launchd.
 *
 * It lives in the small image mounted on /redwood (see stage0.c) and
 *   - mounts a memory filesystem on /private/var and creates the directories
 *     a system expects there;
 *   - checks what the kernel can do for user space, one line per check;
 *   - runs the commands listed in etc/rc of its image: usually just
 *     "exec /sbin/launchd.ios", which turns process 1 into the iOS launchd;
 *   - halts the machine if it is still process 1 after that.
 *
 * Started with a file name by anything else, it is a command runner: that is
 * how a launchd job (LaunchDaemons/com.hakios.demo.plist) runs a list of
 * commands.
 */
#include "mini.h"
#include "kacl.h"               /* (devices/redmi-k40) extended ACLs through the kernel's calls: var_fix */

#define PATTERN_SIZE    300000
#define RB_HALT         0x08

static int checks, failures;

/* Where this program's own image is mounted ("" when it is the root itself). */
static const char *base = "";

/* A path inside our own image; the result is valid until the next call. */
static const char *
in_image(const char *path)
{
	static char buf[256];

	strcpy(buf, base);
	strcpy(buf + strlen(buf), path);
	return buf;
}

/* ---- the iOS root volume on the phone's flash as the root (boot-arg root_apfs=DEV) ---- */

/* the root is the iOS volume: its /sbin/launchd is Apple's, there is no launchd.ios */
static int flash_root_mode;

static void check(int ok, const char *what);

/* dst = a + b + c (each call's result only until the next) */
static const char *
join(const char *a, const char *b, const char *c)
{
	static char buf[1200];
	size_t la = strlen(a), lb = strlen(b), lc = strlen(c);

	if (la + lb + lc >= sizeof(buf)) {
		buf[0] = 0;
		return buf;
	}
	memcpy(buf, a, la);
	memcpy(buf + la, b, lb);
	memcpy(buf + la + lb, c, lc + 1);
	return buf;
}

/* The value of boot-arg NAME on the kernel's command line, or NULL. */
static const char *
boot_arg(const char *name)
{
	static char args[1024], value[128];
	size_t len = sizeof(args) - 1, n = strlen(name);

	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return NULL;
	}
	args[len < sizeof(args) ? len : sizeof(args) - 1] = 0;
	for (char *p = args; *p;) {
		while (*p == ' ') {
			p++;
		}
		if (strncmp(p, name, n) == 0 && p[n] == '=') {
			size_t i = 0;

			for (p += n + 1; *p && *p != ' ' && i < sizeof(value) - 1; p++) {
				value[i++] = *p;
			}
			value[i] = 0;
			return value;
		}
		while (*p && *p != ' ') {
			p++;
		}
	}
	return NULL;
}

/* A directory of this image (or anything else) shown in place of one of the volume's: bindfs. */
static int
bind_dir(const char *from, const char *to)
{
	int ok = mount("bindfs", to, MNT_RDONLY, (void *)from) == 0;

	if (!ok) {
		printf("  bindfs %s on %s: %s\n", from, to, strerror(errno));
	}
	return ok;
}

/* An empty directory that is not on the volume, for a mount point (sysctl kern.apfs_synthetic). */
static int
synthetic_dir(const char *path)
{
	int ok = sysctlbyname("kern.apfs_synthetic", NULL, NULL, (void *)path, strlen(path)) == 0;

	if (!ok) {
		printf("  synthetic directory %s: %s\n", path, strerror(errno));
	}
	return ok;
}

/*
 * root_apfs=DEV: the root is to be the iOS root volume on /dev/DEV -- the phone's flash, read
 * only.  The kernel has started off the boot volume of flashboot.apfs (the resident image, md0,
 * its first container: stage0, firmware, mount points; the OS cryptex with the dyld shared cache
 * is its second container) and stage0 has mounted this image on /redwood.  What the big system image changes in iOS (userland/build.sh) is put in place on
 * the volume instead, without writing to it:
 *   - our choice of launchd jobs instead of iOS's 500 (this image's LaunchDaemons, and
 *     nothing for NanoLaunchDaemons, LaunchAngels, nor xpc's launchd.plist, which launchd
 *     would read instead of the directory);
 *   - only our audio device among the audio server's plug-ins;
 *   - the applications iOS installs on its first boot (private/var/staged_system_apps)
 *     among the system's own in /Applications: another name for each there (a synthetic
 *     entry of the volume -- not a mount, which whatever registers the system's
 *     applications passed over), made before /private/var is covered by a memory
 *     filesystem.
 * Then the volume becomes the root (sysctl kern.hakios_switch_root) and the boot volume
 * goes to its /private/preboot, the cryptexes onto that volume's Cryptexes/OS and App: the iOS
 * volume's /System/Cryptexes/OS and App point to /private/preboot/Cryptexes/OS and App, and the
 * kernel takes a shared cache from the first.  This
 * image goes along with it, to /private/preboot/redwood, and is bound back on /redwood, a
 * synthetic directory of the volume.  The boot-args stay those of a RAM disk (rd=md0),
 * which is what launchd reads to leave out the boot tasks of a real device.
 */
#ifndef EINVAL
#define EINVAL 22
#endif
/*
 * Mount a cryptex on /private/preboot/Cryptexes/NAME: container C (",c=N") of md0, or, when md0 has
 * no such container (EINVAL: the RAM part of the boot is the boot volume alone), the same container
 * of the device the iOS volume came from.  Neither: said, and a check fails.
 */
static void
mount_cryptex(const char *name, const char *container, const char *flashdev)
{
	char at[64], spec[128], what[200];
	int err;

	strcpy(at, join("/private/preboot/Cryptexes/", name, ""));
	strcpy(spec, join("/dev/md0", container, ""));
	if (mount("apfs", at, MNT_RDONLY, (void *)spec) != 0) {
		err = errno;
		if (err != EINVAL) {
			printf("  the %s cryptex from %s: %s\n", name, spec, strerror(err));
		}
		strcpy(spec, join(flashdev, container, ""));
		if (mount("apfs", at, MNT_RDONLY, (void *)spec) != 0) {
			printf("  the %s cryptex from %s: %s\n", name, spec, strerror(errno));
			strcpy(what, join("the ", name, " cryptex: in neither md0 nor the flash"));
			check(0, what);
			return;
		}
	}
	strcpy(what, join("the ", name, " cryptex ("));
	strcpy(what, join(what, spec, ") on "));
	strcpy(what, join(what, at, ""));
	check(1, what);
}

static void
flash_root(const char *dev)
{
	static char buf[8192];
	char devpath[96], name[256], from[800], to[400];
	struct stat fw_st;
	off_t pos = 0;
	ssize_t n;
	int fd, ok, apps = 0, bound = 0;

	printf("\n-- the iOS root volume on /dev/%s as the root --\n", dev);
	strcpy(devpath, join("/dev/", dev, ""));
	ok = mount("apfs", "/flash", MNT_RDONLY, devpath) == 0;
	if (!ok) {
		printf("  mount %s: %s\n", devpath, strerror(errno));
	}
	check(ok, "mount the iOS volume read only");
	if (!ok) {
		return;
	}
	check(synthetic_dir("/flash/redwood"), "a synthetic /redwood on it, for this image");
	check(bind_dir(in_image("/LaunchDaemons"), "/flash/System/Library/LaunchDaemons") &&
	    bind_dir(in_image("/empty"), "/flash/System/Library/NanoLaunchDaemons") &&
	    bind_dir(in_image("/empty"), "/flash/System/Library/LaunchAngels") &&
	    bind_dir(in_image("/xpc"), "/flash/System/Library/xpc"), "our launchd jobs, not iOS's");
	check(bind_dir(in_image("/hal"), "/flash/System/Library/Audio/Plug-Ins/HAL"),
	    "our audio device, not Apple's plug-ins");
	if (stat("/fw", &fw_st) == 0) {
		/* the audio DSP's firmware and the speakers' configuration, from the RAM image as in a RAM boot */
		check(synthetic_dir("/flash/fw") && bind_dir("/fw", "/flash/fw"), "the firmware on /fw (adsp=1, sound=N)");
	}
	if (stat("/jb-bin", &fw_st) == 0) {
		/*
		 * The package manager's prefix is in the boot volume (/jb), and Sileo runs mv, cp, rm, mkdir
		 * and chmod from /bin, where iOS has df and ps alone (userland/build.sh, SILEO_BIN): the boot
		 * volume's jb-bin -- those five, links into the prefix -- over the volume's /bin as a union
		 * mount, through which what it does not have is found in the /bin below.
		 */
		ok = mount("bindfs", "/flash/bin", MNT_RDONLY | MNT_UNION, (void *)"/jb-bin") == 0;
		if (!ok) {
			printf("  bindfs /jb-bin on /flash/bin, union: %s\n", strerror(errno));
		}
		check(ok, "Sileo's programs in /bin, over the volume's own");
	}

	fd = open("/flash/private/var/staged_system_apps", O_RDONLY | O_DIRECTORY, 0);
	while (fd >= 0 && (n = getdirentries(fd, buf, sizeof(buf), &pos)) > 0) {
		for (char *p = buf; p < buf + n;) {
			struct dirent *de = (struct dirent *)(void *)p;
			size_t len = de->d_namlen;

			if (de->d_reclen == 0) {
				break;
			}
			p += de->d_reclen;
			if (len < 5 || len >= sizeof(name) || strncmp(de->d_name + len - 4, ".app", 4) != 0) {
				continue;
			}
			memcpy(name, de->d_name, len);
			name[len] = 0;
			apps++;
			/* another name for it in /Applications, on the same volume: no mount point to skip */
			strcpy(to, join("/flash/Applications/", name, "="));
			strcpy(from, join(to, "/flash/private/var/staged_system_apps/", name));
			if (synthetic_dir(from)) {
				bound++;
			}
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	printf("  %d applications waiting to be installed, %d of them in /Applications\n", apps, bound);
	check(apps > 0 && bound == apps, "the first boot's applications in /Applications");

	ok = sysctlbyname("kern.hakios_switch_root", NULL, NULL, "/flash private/preboot", 22) == 0;
	if (!ok) {
		printf("  switching the root: %s\n", strerror(errno));
	}
	check(ok, "the iOS volume is the root, the RAM part of the boot on /private/preboot");
	if (!ok) {
		return;
	}
	chdir("/");
	/*
	 * The cryptexes, where iOS grafts them: the boot volume's empty Cryptexes/OS and Cryptexes/App,
	 * now /private/preboot/Cryptexes/OS and App, where the iOS volume's /System/Cryptexes/OS and App
	 * point (and the kernel takes a shared cache from the first, bsd/vm/vm_unix.c).  Each from md0 when
	 * the RAM part of the boot has it (flashboot.apfs: the second and third containers), else from
	 * the flash -- darwin, where Apple's images lie as they are after the iOS volume (containers 1 and 2
	 * of the root's own device).
	 */
	mount_cryptex("OS", ",c=1", devpath);
	mount_cryptex("App", ",c=2", devpath);
	check(bind_dir("/private/preboot/redwood", "/redwood"), "this image back on /redwood");
	flash_root_mode = 1;
}

static void
check(int ok, const char *what)
{
	checks++;
	if (!ok) {
		failures++;
	}
	printf("[%s] %s\n", ok ? " ok " : "FAIL", what);
}

/* Same formula as build.sh uses to generate the file. */
static unsigned char
pattern(unsigned long i)
{
	return (unsigned char)(i * 31 + (i >> 8));
}

static void
show_system(void)
{
	char type[32] = "?", release[32] = "?", machine[32] = "?", version[256] = "?";
	unsigned long long memsize = 0, pagesize = 0;
	int ncpu = 0;
	size_t len;

	len = sizeof(type), sysctlbyname("kern.ostype", type, &len, NULL, 0);
	len = sizeof(release), sysctlbyname("kern.osrelease", release, &len, NULL, 0);
	len = sizeof(version), sysctlbyname("kern.version", version, &len, NULL, 0);
	len = sizeof(machine), sysctlbyname("hw.machine", machine, &len, NULL, 0);
	len = sizeof(memsize), sysctlbyname("hw.memsize", &memsize, &len, NULL, 0);
	len = sizeof(pagesize), sysctlbyname("hw.pagesize", &pagesize, &len, NULL, 0);
	len = sizeof(ncpu), sysctlbyname("hw.ncpu", &ncpu, &len, NULL, 0);

	printf("%s %s %s\n%s\n", type, release, machine, version);
	printf("memory %llu MB, page size %llu, %d cpu\n\n", memsize >> 20, pagesize, ncpu);
	check(strcmp(type, "Darwin") == 0 && memsize != 0, "sysctl: kernel identifies itself");
}

static void
mode_string(unsigned mode, char *out)
{
	static const char bits[] = "rwxrwxrwx";

	out[0] = (mode & S_IFMT) == S_IFDIR ? 'd' : (mode & S_IFMT) == S_IFLNK ? 'l' :
	    (mode & S_IFMT) == S_IFCHR ? 'c' : (mode & S_IFMT) == S_IFBLK ? 'b' : (mode & S_IFMT) == S_IFSOCK ? 's' : '-';
	for (int i = 0; i < 9; i++) {
		out[1 + i] = (mode & (0400 >> i)) ? bits[i] : '-';
	}
	out[10] = 0;
}

/* ls -lR; returns the number of entries seen, or -1 */
static int
list_tree(const char *path, int depth)
{
	static char buf[8192];          /* one directory at a time: the contents are copied out before recursing */
	char names[32][64];
	int count = 0, subdirs = 0, total = 0;
	off_t position = 0;
	ssize_t n;
	int fd = open(path, O_RDONLY | O_DIRECTORY, 0);

	if (fd < 0) {
		printf("  %s: %s\n", path, strerror(errno));
		return -1;
	}
	while ((n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; at < n;) {
			struct dirent *de = (struct dirent *)(buf + at);
			char full[256], mode[12], target[128];
			struct stat st;

			at += de->d_reclen;
			if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
				continue;
			}
			strcpy(full, path);
			if (full[strlen(full) - 1] != '/') {
				strcpy(full + strlen(full), "/");
			}
			strcpy(full + strlen(full), de->d_name);
			if (lstat(full, &st) != 0) {
				printf("  %s: %s\n", full, strerror(errno));
				close(fd);
				return -1;
			}
			mode_string(st.st_mode, mode);
			printf("  %s %2u %8lld %s", mode, st.st_nlink, st.st_size, full);
			if ((st.st_mode & S_IFMT) == S_IFLNK) {
				ssize_t t = readlink(full, target, sizeof(target) - 1);

				target[t > 0 ? t : 0] = 0;
				printf(" -> %s", target);
			}
			printf("\n");
			count++;
			if (de->d_type == DT_DIR && depth > 0 && subdirs < 32 && strlen(full) < 64) {
				strcpy(names[subdirs++], full);
			}
		}
	}
	close(fd);
	if (n < 0) {
		return -1;
	}
	total = count;
	for (int i = 0; i < subdirs; i++) {
		int sub = list_tree(names[i], depth - 1);

		if (sub < 0) {
			return -1;
		}
		total += sub;
	}
	return total;
}

static void
test_files(void)
{
	static unsigned char buf[65536];
	char text[128];
	struct stat st;
	int fd, good;
	ssize_t n;
	unsigned long done;
	unsigned char *map;

	printf("\n-- read-only filesystem --\n");
	check(list_tree(*base ? base : "/", 3) >= 8, "walk our image (readdir, lstat, readlink)");
	check(stat("/usr/lib/dyld", &st) != 0 || st.st_size > 100000, "the system image has the dynamic linker");

	fd = open(in_image("/etc/motd"), O_RDONLY, 0);
	n = fd >= 0 ? read(fd, text, sizeof(text) - 1) : -1;
	text[n > 0 ? n : 0] = 0;
	close(fd);
	printf("  etc/motd: %s", text);
	check(n > 0 && strncmp(text, "Darwin", 6) == 0, "read a small file");

	check(stat("/tmp", &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR, "follow a symlink to a directory");
	check(open("/nonexistent", O_RDONLY, 0) < 0 && errno == 2, "missing file gives ENOENT");
	check(open(in_image("/etc/newfile"), O_WRONLY | O_CREAT, 0644) < 0 && errno == 30, "creating a file gives EROFS");

	fd = open(in_image("/share/pattern.bin"), O_RDONLY, 0);
	good = fd >= 0 && fstat(fd, &st) == 0 && st.st_size == PATTERN_SIZE;
	for (done = 0; good && done < PATTERN_SIZE; done += (unsigned long)n) {
		n = read(fd, buf, sizeof(buf));
		if (n <= 0) {
			good = 0;
			break;
		}
		for (ssize_t i = 0; i < n; i++) {
			if (buf[i] != pattern(done + (unsigned long)i)) {
				good = 0;
			}
		}
	}
	check(good && done == PATTERN_SIZE, "read a 300 KB file and verify every byte");

	good = fd >= 0 && lseek(fd, 123457, SEEK_SET) == 123457 && read(fd, buf, 1000) == 1000;
	for (int i = 0; good && i < 1000; i++) {
		good = buf[i] == pattern(123457 + (unsigned long)i);
	}
	check(good, "seek into the middle and read");

	map = fd >= 0 ? mmap(NULL, PATTERN_SIZE, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
	good = map != MAP_FAILED;
	for (unsigned long i = 0; good && i < PATTERN_SIZE; i++) {
		good = map[i] == pattern(i);
	}
	check(good, "mmap the file and verify every byte (page-in)");
	if (map != MAP_FAILED) {
		munmap(map, PATTERN_SIZE);
	}
	close(fd);
}

static void
test_memory(void)
{
	const size_t size = 64u << 20, step = 4096;
	unsigned long *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	int good = mem != MAP_FAILED;

	printf("\n-- memory --\n");
	for (size_t off = 0; good && off < size; off += step) {
		mem[off / sizeof(*mem)] = off ^ 0x5a5a5a5a5a5a5a5aUL;
	}
	for (size_t off = 0; good && off < size; off += step) {
		good = mem[off / sizeof(*mem)] == (off ^ 0x5a5a5a5a5a5a5a5aUL);
	}
	check(good, "64 MB of anonymous memory: touch every page, read it back");
	check(good && munmap(mem, size) == 0, "unmap it");
}

static void
test_processes(void)
{
	char program[128];
	char *argv[] = { program, "one", "two", NULL };
	char *envp[] = { "GREETING=hello from init", NULL };
	int status = 0, fds[2];
	char text[16] = "";
	pid_t pid;

	strcpy(program, in_image("/bin/child"));
	printf("\n-- processes --\n");
	pid = fork();
	if (pid == 0) {
		execve(argv[0], argv, envp);
		printf("  execve: %s\n", strerror(errno));
		_exit(127);
	}
	check(pid > 1, "fork");
	check(pid > 0 && wait4(pid, &status, 0, NULL) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 42,
	    "exec a second program from the image, collect its exit status");

	if (pipe(fds) == 0) {
		pid = fork();
		if (pid == 0) {
			close(fds[0]);
			write(fds[1], "ping", 4);
			_exit(0);
		}
		close(fds[1]);
		read(fds[0], text, sizeof(text) - 1);
		close(fds[0]);
		wait4(pid, &status, 0, NULL);
	}
	check(strcmp(text, "ping") == 0, "pipe from a child process");
}

/*
 * Present only in the image that carries the iOS dyld and shared cache:
 * an ordinary dynamically linked program.
 */
static void
test_dynamic(void)
{
	char program[128];
	char *argv[] = { program, "from", "init", NULL };
	char *envp[] = { "PATH=/bin:/usr/bin", "HOME=/", NULL };
	struct stat st;
	int status = 0;
	pid_t pid;

	strcpy(program, in_image("/bin/hello_dyn"));
	if (stat(argv[0], &st) != 0 || stat("/usr/lib/dyld", &st) != 0) {
		return;
	}
	printf("\n-- dynamic linking --\n");
	pid = fork();
	if (pid == 0) {
		execve(argv[0], argv, envp);
		printf("  execve: %s\n", strerror(errno));
		_exit(127);
	}
	if (pid > 0 && wait4(pid, &status, 0, NULL) == pid) {
		if (WIFEXITED(status)) {
			printf("  %s exited with status %d\n", argv[0], WEXITSTATUS(status));
		} else {
			printf("  %s was killed by signal %d\n", argv[0], WTERMSIG(status));
		}
	}
	check(pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 7, "run a program through dyld and the shared cache");
}

/* One line of the skeleton list: fields are separated by tabs. Returns the number of fields found. */
static int
split_tabs(char *line, char **fields, int max)
{
	int n = 0;

	while (n < max) {
		fields[n++] = line;
		line = strchr(line, '\t');
		if (line == NULL) {
			break;
		}
		*line++ = 0;
	}
	return n;
}

static long
parse_number(const char *text, int radix)
{
	long value = 0;

	for (; *text >= '0' && *text < '0' + radix; text++) {
		value = value * radix + (*text - '0');
	}
	return value;
}

/*
 * /private/var is an empty directory of the read-only root: give it a
 * memory-backed filesystem and the directories a system expects there.
 * (/tmp is a symlink to /private/var/tmp, as on iOS.)
 */
static int
copy_file(const char *from, const char *to, int mode, int uid, int gid)
{
	static char buf[4096];
	int in = open(from, O_RDONLY, 0), out, ok = 0;
	ssize_t n;

	if (in < 0) {
		return 0;
	}
	out = open(to, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (out >= 0) {
		ok = 1;
		while ((n = read(in, buf, sizeof(buf))) > 0) {
			ok = ok && write(out, buf, (size_t)n) == n;
		}
		close(out);
		ok = ok && n == 0 && chmod(to, mode) == 0 && chown(to, uid, gid) == 0;
	}
	close(in);
	return ok;
}

/*
 * Everything under a directory to one owner: the user's corner of the prefix belongs to mobile, and
 * what an application of the prefix makes there later (caches, databases) must belong to it too.
 */
static int
own_tree(const char *path, int uid)
{
	char buf[4096], child[512];
	struct stat st;
	off_t position = 0;
	ssize_t n;
	int ok, fd;

	/*
	 * A link is left alone: there is no lchown here, and the only links in a grafted tree point
	 * into the image, which is read only (the user's corner is copied for real, GRAFT_COPY).
	 */
	if (lstat(path, &st) != 0 || (st.st_mode & S_IFMT) == S_IFLNK) {
		return 1;
	}
	ok = chown(path, uid, uid) == 0;
	if ((st.st_mode & S_IFMT) != S_IFDIR) {
		return ok;
	}
	if ((fd = open(path, O_RDONLY | O_DIRECTORY, 0)) < 0) {
		return ok;
	}
	while ((n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			const char *name = ((struct dirent *)(buf + at))->d_name;

			if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
				continue;
			}
			if (strlen(path) + strlen(name) + 2 > sizeof(child)) {
				continue;
			}
			strcpy(child, path);
			strcpy(child + strlen(child), "/");
			strcpy(child + strlen(child), name);
			ok = own_tree(child, uid) && ok;
		}
	}
	close(fd);
	return ok;
}

/*
 * The rootless prefix of a package manager, /var/jb: the Procursus bootstrap with Sileo in it
 * (tools/mk-jb.sh) rides in the system image as /jb (or in the boot volume, /private/preboot/jb,
 * with the root on the flash), an APFS image that cannot be written to, while dpkg and apt must be
 * able to write anywhere in their own prefix.
 *
 * Copying all 124 MB of it into the memory filesystem is more than this machine has to spare (the
 * system image is already 2.8 GB of its 4.3 GB), so the prefix is grafted instead: every directory
 * is made for real, and every file and link in it becomes a symbolic link to its twin in /jb. The
 * directories are then writable -- a package that puts a file in /var/jb/usr/bin puts it in memory,
 * next to the links -- while the 114 MB of programs and libraries stay where they are, read only
 * and shared. What dpkg and apt write over rather than beside (their databases and settings) is
 * copied for real: GRAFT_COPY below.
 */
static int
copy_tree(const char *from, const char *to, int *files)
{
	char buf[4096], f[512], t[512], target[512];
	struct stat st;
	off_t position = 0;
	ssize_t n;
	int ok = 1, fd, mode;

	/* The mode of this directory, kept aside: st is used for its entries below. */
	if (lstat(from, &st) != 0) {
		return 0;
	}
	mode = st.st_mode & 07777;
	if (mkdir(to, mode) != 0 || chown(to, 0, 0) != 0) {
		return 0;
	}
	if ((fd = open(from, O_RDONLY | O_DIRECTORY, 0)) < 0) {
		return 0;
	}
	while (ok && (n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; ok && at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			const char *name = ((struct dirent *)(buf + at))->d_name;

			if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
				continue;
			}
			if (strlen(from) + strlen(name) + 2 > sizeof(f) || strlen(to) + strlen(name) + 2 > sizeof(t)) {
				printf("  %s/%s: the path is too long\n", from, name);
				ok = 0;
				break;
			}
			strcpy(f, from);
			strcpy(f + strlen(f), "/");
			strcpy(f + strlen(f), name);
			strcpy(t, to);
			strcpy(t + strlen(t), "/");
			strcpy(t + strlen(t), name);
			if (lstat(f, &st) != 0) {
				ok = 0;
			} else if ((st.st_mode & S_IFMT) == S_IFDIR) {
				ok = copy_tree(f, t, files);
			} else if ((st.st_mode & S_IFMT) == S_IFLNK) {
				ssize_t length = readlink(f, target, sizeof(target) - 1);

				target[length > 0 ? length : 0] = 0;
				ok = length > 0 && symlink(target, t) == 0;
				(*files)++;
			} else {
				ok = copy_file(f, t, st.st_mode & 07777, 0, 0);
				(*files)++;
			}
			if (!ok) {
				printf("  %s: %s\n", f, strerror(errno));
			}
		}
	}
	close(fd);
	return ok && chmod(to, mode) == 0;
}

/* The parts of the prefix that are written over, not just added to, and so are copied for real. */
static const char *const graft_copy[] = { "Library", "etc", "var", "tmp" };

static int
graft_tree(const char *from, const char *to, int top, int *made, int *linked)
{
	char buf[4096], f[512], t[512];
	struct stat st;
	off_t position = 0;
	ssize_t n;
	int ok = 1, fd, mode;

	/* The mode of this directory, kept aside: st is used for its entries below. */
	if (lstat(from, &st) != 0) {
		return 0;
	}
	mode = st.st_mode & 07777;
	if (mkdir(to, mode) != 0 || chown(to, 0, 0) != 0) {
		return 0;
	}
	(*made)++;
	if ((fd = open(from, O_RDONLY | O_DIRECTORY, 0)) < 0) {
		return 0;
	}
	while (ok && (n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; ok && at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			const char *name = ((struct dirent *)(buf + at))->d_name;
			int copy_it = 0;

			if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
				continue;
			}
			if (strlen(from) + strlen(name) + 2 > sizeof(f) || strlen(to) + strlen(name) + 2 > sizeof(t)) {
				printf("  %s/%s: the path is too long\n", from, name);
				ok = 0;
				break;
			}
			strcpy(f, from);
			strcpy(f + strlen(f), "/");
			strcpy(f + strlen(f), name);
			strcpy(t, to);
			strcpy(t + strlen(t), "/");
			strcpy(t + strlen(t), name);
			for (unsigned i = 0; top && i < sizeof(graft_copy) / sizeof(graft_copy[0]); i++) {
				copy_it = copy_it || strcmp(name, graft_copy[i]) == 0;
			}
			if (lstat(f, &st) != 0) {
				ok = 0;
			} else if (copy_it) {
				ok = copy_tree(f, t, linked);
			} else if ((st.st_mode & S_IFMT) == S_IFDIR) {
				ok = graft_tree(f, t, 0, made, linked);
			} else {
				ok = symlink(f, t) == 0;
				(*linked)++;
			}
			if (!ok) {
				printf("  %s: %s\n", f, strerror(errno));
			}
		}
	}
	close(fd);
	return ok && chmod(to, mode) == 0;
}

/*
 * A configuration file read whole into a fixed buffer, and loudly when it does not fit.
 *
 * Three places here read a file of ours this way, and all three used to do it with one
 * read() and no check at all, so a file longer than its buffer simply lost its tail. What
 * that looks like is different every time and never looks like a short read: half a program
 * name handed to kern.exec_inject, which then matches nothing and the insertion quietly does
 * not happen; directories of /private/var that are merely absent, which is what cost the
 * package manager's work a long hunt for a missing /var/mobile/tmp; job lines that do not
 * run, which reads as a test that found nothing.
 *
 * The loop matters as much as the size: read() is allowed to return less than it was asked
 * for without being at the end of the file, so a single read() is not enough even when the
 * file does fit. The buffers are still fixed -- this is an init with no allocator worth the
 * name -- but a file that does not fit now says so instead of going quiet.
 *
 * The length, or -1 if there is no such file.
 */
static ssize_t
read_whole(const char *path, char *buf, size_t size)
{
	int fd = open(path, O_RDONLY, 0);
	size_t got = 0;
	ssize_t n;
	char over;

	if (fd < 0) {
		return -1;
	}
	while (got < size - 1 && (n = read(fd, buf + got, size - 1 - got)) > 0) {
		got += (size_t)n;
	}
	/* one byte left to read means the buffer ended, not the file */
	if (got == size - 1 && read(fd, &over, 1) > 0) {
		printf("init: %s does not fit in %zu bytes: the rest of it is not used\n", path, size - 1);
	}
	close(fd);
	buf[got] = 0;
	return (ssize_t)got;
}

/*
 * (2026-12-02, as the munch port has it) The data volume on the phone's flash: boot-arg var_hfs=DEV, DEV a node of
 * /dev -- ufs_darwin_data, darwin from its first writable block on (the kernel's hakios.ufs.c, ufs_write=1; on the
 * DSU's darwin nearly all of userdata_gsi). HFS Plus, which this kernel has built in, so that what iOS keeps in
 * /private/var is there at the next boot and the space is the volume's -- not a memory filesystem's share of the
 * RAM. Journaled: a phone reset in the middle of a write finds the volume whole at the next mount. With
 * var_hfs_new=1 a device with no HFS Plus volume on it gets one first (iOS's own newfs_hfs: case-sensitive, as the
 * data volume of an iPhone is, journaled, its root root's and 0755); a volume that is there is never made again.
 * If it does not mount, the memory filesystem as before.
 */
#define MNT_NOATIME_    0x10000000      /* as iOS mounts its data volume: a read is not a write */

static int var_kept;            /* /private/var is the volume on the flash: what is in it stays */
static int var_new;             /* and it was made this boot */

/* whether DEV (a character device) has an HFS Plus volume header: "H+" or "HX" 1024 bytes in */
static int
has_hfs(const char *dev)
{
	unsigned char vh[512];
	int fd = open(dev, O_RDONLY, 0), there;

	if (fd < 0) {
		return -1;
	}
	there = pread(fd, vh, sizeof(vh), 1024) == (ssize_t)sizeof(vh) && vh[0] == 'H' && (vh[1] == '+' || vh[1] == 'X');
	close(fd);
	return there;
}

static int
make_data_volume(const char *raw)
{
	char *argv[] = { (char *)"newfs_hfs", "-s", "-v", "Data", "-U", "0", "-G", "0", "-M", "755", "-J", (char *)raw, NULL };
	char tool[256];
	struct timeval t0, t1;
	int status = 0;
	pid_t pid;

	/* iOS's own, in the root (the system image, or the iOS volume with root_apfs=) -- not in this program's image */
	strcpy(tool, "/System/Library/Filesystems/hfs.fs/newfs_hfs");
	printf("  %s has no HFS Plus volume: var_hfs_new=1, making one (%s)\n", raw, tool);
	gettimeofday(&t0, NULL);
	pid = fork();
	if (pid == 0) {
		execve(tool, argv, environ);
		printf("  %s: %s\n", tool, strerror(errno));
		_exit(127);
	}
	if (pid < 0 || wait4(pid, &status, 0, NULL) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		printf("  newfs_hfs did not make it (status %d)\n", status);
		return 0;
	}
	gettimeofday(&t1, NULL);
	printf("  made in %ld ms\n", (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000));
	return has_hfs(raw) == 1;
}

static int
mount_data_volume(void)
{
	const char *name = boot_arg("var_hfs"), *fresh;
	static char dev[64], raw[64];
	/*
	 * (12-02, the owner: the defaults are the most complete boot's) no var_hfs= at all: ufs_darwin_data, which is there
	 * only with ufs=2 ufs_write=1 and the DSU's darwin -- without them the memory filesystem, said in one line;
	 * var_hfs= (empty): the memory filesystem
	 */
	int defaulted = name == NULL;
	/* struct hfs_mount_args (bsd/hfs/hfs_mount.h) */
	struct {
		const char *fspec;
		uint32_t uid, gid;
		uint16_t mask, pad;
		uint32_t encoding;
		int tz[2];
		int flags, journal_tbuffer_size, journal_flags, journal_disable;
	} args;
	int there;

	if (defaulted) {
		name = "ufs_darwin_data";
	}
	if (name[0] == 0 || strlen(name) + 7 > sizeof(dev) || strchr(name, '/') != NULL) {
		return 0;
	}
	strcpy(dev, "/dev/");
	strcpy(dev + 5, name);
	strcpy(raw, "/dev/r");
	strcpy(raw + 6, name);
	fresh = boot_arg("var_hfs_new");
	there = has_hfs(raw);
	if (there < 0) {
		if (defaulted) {
			printf("  no %s (the data volume needs ufs=2 ufs_write=1 and the DSU): a memory filesystem\n", raw);
		} else {
			printf("  %s: %s (ufs=2 ufs_write=1 on the command line?); a memory filesystem instead\n", raw, strerror(errno));
		}
		return 0;
	}
	/*
	 * (2026-12-06, work/notes/kit-hfs-1206.md 4.3) var_hfs_new=2 -- put on the line by the loader itself (dsu_newfs=1)
	 * only in the run that claimed a new, zeroed data area: the volume is made whatever block 1024 holds (an old
	 * volume's header after gsi_tool wipe-data zeroed only the marker is not to be taken for today's data). Never on a
	 * kept area: the loader does not say it then. var_hfs_new=1 as before: only where no volume is.
	 */
	if (there && fresh != NULL && strcmp(fresh, "2") == 0) {
		printf("  %s: the loader claimed this area as new this boot (var_hfs_new=2): a new volume over the old header\n",
		    raw);
		there = 0;
	}
	if (!there) {
		if (fresh == NULL || (strcmp(fresh, "1") != 0 && strcmp(fresh, "2") != 0)) {
			printf("  %s has no HFS Plus volume (var_hfs_new=1 makes one); a memory filesystem instead\n", raw);
			return 0;
		}
		if (!make_data_volume(raw)) {
			printf("  a memory filesystem instead\n");
			return 0;
		}
		var_new = 1;
	}
	memset(&args, 0, sizeof(args));
	args.fspec = dev;
	/*
	 * (2026-12-12, TODO A7) var_hfs_mask=1 (off by default): the mask for a catalog record that has no owner and mode
	 * of its own (no BSD information) is 0755 instead of 0000. The arguments above are all zeros, and HFS takes a mask
	 * of 0 as given -- only (mode_t)-1 means "none" (hfs_vfsops.c, hfs_mountfs) -- so such a record reads as mode 0000,
	 * owned by 0:0 (hfs_catalog.c, getbsdattr: S_IFDIR | hfs_dir_mask). Every record this kernel's HFS makes carries
	 * its own owner and mode and reads as before. It does not mend the directory measured on 12-12 either: that one's
	 * owner was 4294967294, which a record without BSD information cannot show here (it would read 0:0) -- var_fix=
	 * below is for that one.
	 */
	{
		const char *mask = boot_arg("var_hfs_mask");

		if (mask != NULL && strcmp(mask, "1") == 0) {
			args.mask = 0755;
			printf("  var_hfs_mask=1: a record with no owner and mode of its own reads 0755, not 0000\n");
		}
	}
	if (mount("hfs", "/private/var", MNT_NOATIME_, &args) != 0) {
		printf("  HFS Plus from %s: %s; a memory filesystem instead, empty at every boot\n", dev, strerror(errno));
		var_new = 0;
		return 0;
	}
	printf("  /private/var: HFS Plus from %s%s, kept between boots\n", dev, var_new ? ", made this boot" : "");
	return 1;
}

/* What is under PATH, gone; PATH itself stays (a kept volume's tmp, run and vm are each boot's own) */
static void
empty_tree(const char *path, int depth)
{
	char buf[4096], child[1100];
	off_t position = 0;
	ssize_t n;
	struct stat st;
	int fd = open(path, O_RDONLY | O_DIRECTORY, 0), passes = 0;

	if (fd < 0 || depth > 32) {
		if (fd >= 0) {
			close(fd);
		}
		return;
	}
	/* what is removed moves the rest, so the directory is read again from its start until it is empty (or stuck) */
	while (passes++ < 64 && (n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			const char *name = ((struct dirent *)(buf + at))->d_name;
			size_t lp = strlen(path), ln = strlen(name);

			if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || lp + ln + 2 > sizeof(child)) {
				continue;
			}
			memcpy(child, path, lp);
			child[lp] = '/';
			memcpy(child + lp + 1, name, ln + 1);
			if (lstat(child, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR) {
				empty_tree(child, depth + 1);
				rmdir(child);
			} else {
				unlink(child);
			}
		}
		position = 0;
		lseek(fd, 0, 0);
	}
	close(fd);
}

static void
mount_writable(void)
{
	static char skeleton[16384];
	static const char *const markers[] = { "/private/var/db/diagnostics/.migrated",
		                               "/private/var/db/diagnostics/timesync/.migrated", "/private/var/db/uuidtext/.migrated" };
	int ok, fd, made = 0, files = 0;
	const char *jb;
	struct stat st;

	printf("\n-- writable filesystem --\n");
	var_kept = mount_data_volume();
	if (var_kept) {
		static const char *const own[] = { "/private/var/tmp", "/private/var/run", "/private/var/vm" };

		for (unsigned i = 0; i < sizeof(own) / sizeof(own[0]); i++) {
			empty_tree(own[i], 0);
		}
		ok = 1;
		check(ok, "mount the data volume on /private/var");
	} else {
		ok = mount("ramfs", "/private/var", 0, NULL) == 0;
		if (!ok) {
			printf("  mount: %s\n", strerror(errno));
		}
		check(ok, "mount a memory filesystem on /private/var");
	}

	/* the directories of the data volume, as listed in the template that ships with iOS (sysimage/mkvarskel.py) */
	read_whole(in_image("/etc/var.skel"), skeleton, sizeof(skeleton));
	for (char *line = skeleton; ok && *line;) {
		char *end = strchr(line, '\n'), *f[6];
		int count;

		if (end) {
			*end = 0;
		}
		count = split_tabs(line, f, 6);
		if (count == 5 && f[0][0] == 'd') {
			int mode = (int)parse_number(f[1], 8);

			/* on the kept volume most of them are there from the boots before */
			ok = (mkdir(f[4], mode) == 0 || (var_kept && errno == 17 /* EEXIST */)) && chmod(f[4], mode) == 0 &&
			    chown(f[4], (int)parse_number(f[2], 10), (int)parse_number(f[3], 10)) == 0;
			if (!ok) {
				printf("  %s: %s\n", f[4], strerror(errno));
			}
			made++;
		} else if (count == 3 && f[0][0] == 'l') {
			symlink(f[1], f[2]);
		} else if (count == 6 && f[0][0] == 'f') {
			/* a file of ours to start with (build.sh: the var/ directory): mode, owner, group, path, source in the image;
			 * on the kept volume only if it is not there yet -- what iOS made of it since is what counts */
			if (var_kept && lstat(f[4], &st) == 0) {
				/* kept */
			} else if (!copy_file(in_image(f[5]), f[4], (int)parse_number(f[1], 8), (int)parse_number(f[2], 10),
			    (int)parse_number(f[3], 10))) {
				printf("  %s: %s\n", f[4], strerror(errno));
			}
			files++;
		}
		if (!end) {
			break;
		}
		line = end + 1;
	}
	/*
	 * logd takes a log directory without this marker for one left by an
	 * older system, to be converted by logd_helper; these are brand new.
	 */
	for (unsigned i = 0; ok && i < sizeof(markers) / sizeof(markers[0]); i++) {
		fd = open(markers[i], O_WRONLY | O_CREAT, 0644);
		ok = fd >= 0 && chown(markers[i], 272, 272) == 0;
		close(fd);
	}
	printf("  %d directories, %d files\n", made, files);
	check(ok && made > 50, "create the directories of the data volume");

	/*
	 * and the package manager's prefix, when the image was built with one (tools/mk-jb.sh): /jb of
	 * the system image in RAM, or, with the iOS volume on the flash as the root, /private/preboot/jb
	 * -- the boot volume, where a rootless jailbreak on an iPhone keeps its Procursus too
	 * (/var/jb leads into /private/preboot there)
	 */
	/* (12-02) or this program's own image's /jb (/redwood/jb): the system image on the DSU cannot be made again
	 * without the DSU's data going with it, the small image can */
	static char jb_own[256], jb_pack[256], jb_tool[256];
	int packed;

	strcpy(jb_own, in_image("/jb"));
	strcpy(jb_pack, in_image("/jb.tar.xz"));       /* (build.sh JB_ROOT=1: packed, for the RAM it sits in) */
	strcpy(jb_tool, in_image("/bin/jbunpack"));
	jb = stat("/jb", &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR ? "/jb" :
	    stat(jb_own, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR ? jb_own :
	    stat(jb_pack, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG && stat(jb_tool, &st) == 0 ? jb_pack :
	    stat("/private/preboot/jb", &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR ? "/private/preboot/jb" : NULL;
	packed = jb == jb_pack;
	if (ok && jb != NULL) {
		const char *to = "/private/var/jb", *again = boot_arg("jb_regraft");
		int dirs = 0, entries = 0, grafted, users = 0, keep = 0;

		/*
		 * (2026-12-02) On the kept data volume (var_hfs=) the prefix is put there once, every file of it a real one
		 * (copy_tree), and kept from then on -- what apt installs, what Sileo and the shell's user change, stays, as on
		 * an iPhone with a rootless jailbreak. A marker says it was put there whole; boot-arg jb_regraft=1 puts the
		 * image's prefix there again (everything installed since goes with the old one).
		 */
		if (var_kept && stat("/private/var/jb/.hakios-prefix", &st) == 0 && !(again != NULL && strcmp(again, "1") == 0)) {
			keep = 1;
		}

		/*
		 * With the root on the flash, the prefix's writable copy goes into a memory filesystem of its own
		 * on the boot volume's jb-rw, as procursus, and /var/jb is a link to it: where /var/jb leads on
		 * an iPhone with a rootless jailbreak, into /private/preboot. LaunchServices registers an
		 * application from there, and from /private/var not at all -- everything a package put in
		 * /var/jb/Applications was "Unable to register", with nothing on the files even looked at.
		 */
		/* on the kept volume, a prefix not marked whole (or jb_regraft=1) goes first */
		if (var_kept && !keep && lstat(to, &st) == 0) {
			if ((st.st_mode & S_IFMT) == S_IFDIR) {
				empty_tree(to, 0);
				rmdir(to);
			} else {
				unlink(to);
			}
		}
		if (!var_kept && strcmp(jb, "/private/preboot/jb") == 0 && stat("/private/preboot/jb-rw", &st) == 0) {
			if (mount("ramfs", "/private/preboot/jb-rw", 0, NULL) == 0 &&
			    symlink("/private/preboot/jb-rw/procursus", "/private/var/jb") == 0) {
				to = "/private/preboot/jb-rw/procursus";
			} else {
				printf("  the prefix on /private/preboot/jb-rw: %s\n", strerror(errno));
			}
		}
		if (keep) {
			grafted = 1;
		} else if (packed) {
			/* jbunpack ARCHIVE DIR: every file a real one, on the kept volume and in the memory filesystem alike */
			char *argv[] = { jb_tool, jb_pack, (char *)to, NULL };
			int status = 0;
			pid_t pid = fork();

			if (pid == 0) {
				execve(argv[0], argv, environ);
				_exit(127);
			}
			grafted = pid > 0 && wait4(pid, &status, 0, NULL) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
			if (grafted && var_kept) {
				int mark = open("/private/var/jb/.hakios-prefix", O_WRONLY | O_CREAT | O_TRUNC, 0644);

				if (mark >= 0) {
					write(mark, jb, strlen(jb));
					write(mark, "\n", 1);
					close(mark);
				}
			}
		} else if (var_kept) {
			grafted = copy_tree(jb, to, &entries);
			if (grafted) {
				int mark = open("/private/var/jb/.hakios-prefix", O_WRONLY | O_CREAT | O_TRUNC, 0644);

				if (mark >= 0) {
					write(mark, jb, strlen(jb));
					write(mark, "\n", 1);
					close(mark);
				}
			}
		} else {
			grafted = graft_tree(jb, to, 1, &dirs, &entries);
		}

		/*
		 * All of it belongs to root, as it does on a phone, but for the user's corner of it: an
		 * application of the prefix runs as mobile and keeps its data there (Sileo's database).
		 */
		static const char *const mobiles[] = { "/private/var/jb/var/mobile", "/private/var/jb/var/mobile/Library",
			                               "/private/var/jb/var/mobile/Library/Caches",
			                               "/private/var/jb/var/mobile/Library/Preferences",
			                               "/private/var/jb/var/mobile/Documents",
			                               /*
			                                * Sileo keeps the indexes of its repositories apart from
			                                * apt's own (it runs apt with -oDir::State::lists=
			                                * sileolists/), and it is mobile who writes them.
			                                */
			                               "/private/var/jb/var/lib/apt/sileolists",
			                               "/private/var/jb/var/lib/apt/sileolists/partial" };

		for (unsigned i = 0; i < sizeof(mobiles) / sizeof(mobiles[0]); i++) {
			mkdir(mobiles[i], 0755);
			grafted = chown(mobiles[i], 501, 501) == 0 && grafted;
		}
		grafted = own_tree("/private/var/jb/var/mobile", 501) && grafted;
		/*
		 * The prefix's own user database. Its programs do not ask iOS who a user is: they are
		 * built against libiosexec, which carries an ie_getpwnam of its own and reads
		 * /var/jb/etc/pwd.db -- a Berkeley database that pwd_mkdb makes from master.passwd and
		 * that the bootstrap does not ship, only the text it is made from. Without it every
		 * program of the prefix answers "no such user": an sshd from here refused every login
		 * with "Invalid user root" while iOS's own /bin/ps resolved users perfectly -- and the
		 * asymmetry is exactly this, not anything about iOS's own database or the launchd domain
		 * its server sits in, because a program of the prefix never asks iOS at all. The
		 * writable copy of the prefix is new at every boot, so the database is made at every
		 * boot; it takes milliseconds.
		 */
		if (stat("/private/var/jb/usr/sbin/pwd_mkdb", &st) == 0) {
			char *argv[] = { "/var/jb/usr/sbin/pwd_mkdb", "-p", "/var/jb/etc/master.passwd", NULL };
			char *envp[] = { "PATH=/var/jb/usr/sbin:/var/jb/usr/bin:/usr/bin:/bin", NULL };
			int status = 0;
			pid_t pid = fork();

			if (pid == 0) {
				execve(argv[0], argv, envp);
				_exit(127);
			}
			if (pid > 0 && wait4(pid, &status, 0, NULL) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
				users = 1;
			}
		}
		if (keep) {
			printf("  /var/jb kept on the data volume (put there whole before; jb_regraft=1 puts %s's there again)%s\n",
			    jb, users ? ", users resolvable" : "");
		} else {
			printf("  /var/jb from %s, in %s: %d directories, %d files and links%s%s\n", jb, to, dirs, entries,
			    var_kept ? " -- copied whole, kept from now on" : "", users ? ", users resolvable" : "");
		}
		check(grafted, "graft the package manager's prefix onto the data volume");
	}
}

/*
 * What the last boot left in /private/var, back out of the phone's flash (var_store=1): the
 * memory filesystem is empty at every boot, so everything iOS writes -- the home screen's layout,
 * the applications' own data, the snapshots and the baked wallpaper -- would otherwise be new
 * again every time. userland/src/var_store.c keeps a copy in the partition darwin, past the iOS
 * volume and the cryptexes, and puts it back here, over the skeleton: a name the skeleton has and
 * the store has too comes out as the store has it. A store that is not there or does not check
 * out leaves what the skeleton made, and the boot goes on either way -- so a bad store cannot
 * keep the phone from starting.
 */
static void
restore_var(void)
{
	const char *wanted = boot_arg("var_store");
	char *argv[3];
	int status = 0;
	pid_t pid;

	if (wanted == NULL || strcmp(wanted, "1") != 0) {
		return;
	}
	/*
	 * With the data volume on the flash (var_hfs=) the store is read only into a volume made this boot -- the way
	 * from the packed store to the file system, once: the store's slots are inside that volume's space, which nothing
	 * has used yet. On a kept volume what is there is newer than any store.
	 */
	if (var_kept && !var_new) {
		printf("\n  var_store=1: not loaded -- /private/var is the HFS Plus volume, kept\n");
		return;
	}
	printf("\n-- the data volume of the last boot --\n");
	argv[0] = (char *)in_image("/bin/var_store");
	argv[1] = (char *)"load";
	argv[2] = NULL;
	pid = fork();
	if (pid == 0) {
		execve(argv[0], argv, environ);
		printf("  %s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	if (pid < 0 || wait4(pid, &status, 0, NULL) != pid || !WIFEXITED(status)) {
		printf("  var_store did not run\n");
	}
}

static int
count_entries(const char *path)
{
	static char buf[4096];
	off_t position = 0;
	ssize_t n;
	int count = 0, fd = open(path, O_RDONLY | O_DIRECTORY, 0);

	if (fd < 0) {
		return -1;
	}
	while ((n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			const char *name = ((struct dirent *)(buf + at))->d_name;

			count += strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
		}
	}
	close(fd);
	return n < 0 ? -1 : count;
}

static void
test_writable(void)
{
	static unsigned char buf[65536];
	const unsigned long total = 100000;
	struct sockaddr_un sun = { .sun_len = sizeof(sun), .sun_family = AF_UNIX, .sun_path = "/tmp/t/socket" };
	struct stat st;
	char text[64];
	unsigned char *map;
	unsigned long done;
	int fd, fd2, good, s;
	ssize_t n;

	if (mkdir("/tmp/t", 0755) != 0) {
		return;         /* no writable filesystem in this configuration */
	}
	printf("\n-- writing files --\n");

	fd = open("/tmp/t/file", O_RDWR | O_CREAT | O_EXCL, 0644);
	good = fd >= 0;
	for (done = 0; good && done < total; done += (unsigned long)n) {
		unsigned long piece = total - done < 7777 ? total - done : 7777;

		for (unsigned long i = 0; i < piece; i++) {
			buf[i] = pattern(done + i);
		}
		n = write(fd, buf, piece);
		good = n == (ssize_t)piece;
	}
	good = good && fstat(fd, &st) == 0 && st.st_size == (off_t)total && lseek(fd, 0, SEEK_SET) == 0;
	for (done = 0; good && done < total; done += (unsigned long)n) {
		n = read(fd, buf, sizeof(buf));
		good = n > 0;
		for (ssize_t i = 0; good && i < n; i++) {
			good = buf[i] == pattern(done + (unsigned long)i);
		}
	}
	check(good && done == total, "create a file, write 100 KB, read it back");

	good = pwrite(fd, "0123456789", 10, 50000) == 10 && pread(fd, text, 12, 49999) == 12 &&
	    (unsigned char)text[0] == pattern(49999) && memcmp(text + 1, "0123456789", 10) == 0 &&
	    (unsigned char)text[11] == pattern(50010);
	check(good, "overwrite in the middle");

	fd2 = open("/tmp/t/file", O_WRONLY | O_APPEND, 0);
	good = fd2 >= 0 && write(fd2, "tail!", 5) == 5 && fstat(fd, &st) == 0 && st.st_size == (off_t)total + 5 &&
	    pread(fd, text, 5, (off_t)total) == 5 && memcmp(text, "tail!", 5) == 0;
	close(fd2);
	check(good, "append");

	good = ftruncate(fd, 1000) == 0 && fstat(fd, &st) == 0 && st.st_size == 1000 && ftruncate(fd, 40000) == 0 &&
	    pread(fd, buf, 2000, 0) == 2000;
	for (int i = 0; good && i < 2000; i++) {
		good = buf[i] == (i < 1000 ? pattern((unsigned long)i) : 0);
	}
	good = good && pread(fd, buf, 100, 30000) == 100 && buf[0] == 0 && buf[99] == 0 && pread(fd, buf, 10, 40000) == 0;
	check(good, "truncate, then extend: the new part reads as zeros");

	good = rename("/tmp/t/file", "/tmp/t/renamed") == 0 && stat("/tmp/t/file", &st) != 0 && errno == 2 &&
	    stat("/tmp/t/renamed", &st) == 0 && st.st_size == 40000;
	check(good, "rename");

	good = link("/tmp/t/renamed", "/tmp/t/hard") == 0 && fstat(fd, &st) == 0 && st.st_nlink == 2 &&
	    unlink("/tmp/t/renamed") == 0 && fstat(fd, &st) == 0 && st.st_nlink == 1;
	check(good, "hard link, remove the first name");

	good = unlink("/tmp/t/hard") == 0 && stat("/tmp/t/hard", &st) != 0 && fstat(fd, &st) == 0 && st.st_nlink == 0 &&
	    pread(fd, buf, 100, 0) == 100 && buf[5] == pattern(5) && pwrite(fd, "x", 1, 0) == 1;
	close(fd);
	check(good, "a removed file stays usable while it is open");

	n = symlink("some/where else", "/tmp/t/symlink") == 0 ? readlink("/tmp/t/symlink", text, sizeof(text) - 1) : -1;
	text[n > 0 ? n : 0] = 0;
	check(n == 15 && strcmp(text, "some/where else") == 0 && lstat("/tmp/t/symlink", &st) == 0 &&
	    (st.st_mode & S_IFMT) == S_IFLNK, "symbolic link");

	good = mkdir("/tmp/t/a", 0700) == 0 && mkdir("/tmp/t/a/b", 0700) == 0 && rmdir("/tmp/t/a") != 0 && errno == 66 &&
	    rename("/tmp/t/a", "/tmp/t/c") == 0 && stat("/tmp/t/c/b", &st) == 0 && stat("/tmp/t/c/b/..", &st) == 0 &&
	    rename("/tmp/t/c", "/tmp/t/c/b/inside") != 0 && rmdir("/tmp/t/c/b") == 0 && rmdir("/tmp/t/c") == 0 &&
	    stat("/tmp/t/c", &st) != 0;
	check(good, "directories: nest, refuse to remove a full one, rename, remove");

	fd = open("/tmp/t/mapped", O_RDWR | O_CREAT, 0600);
	map = fd >= 0 && ftruncate(fd, 65536) == 0 ? mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
	good = map != MAP_FAILED;
	if (good) {
		memset(map + 1000, 'M', 100);
		good = pread(fd, buf, 102, 999) == 102 && buf[0] == 0 && buf[1] == 'M' && buf[100] == 'M' && buf[101] == 0;
	}
	check(good, "shared mapping: what is stored through memory is seen by read()");
	good = good && pwrite(fd, "WWWW", 4, 40000) == 4 && map[40000] == 'W' && map[40003] == 'W' && map[1000] == 'M';
	check(good, "and what write() stores is seen through the mapping");
	if (map != MAP_FAILED) {
		munmap(map, 65536);
	}
	close(fd);

	s = socket(AF_UNIX, SOCK_STREAM, 0);
	good = s >= 0 && bind(s, &sun, sizeof(sun)) == 0 && stat(sun.sun_path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFSOCK;
	close(s);
	check(good, "bind a local socket to a name");

	good = mkdir("/tmp/t/many", 0755) == 0;
	for (int i = 0; good && i < 300; i++) {
		char name[32] = "/tmp/t/many/f000";

		name[13] = (char)('0' + i / 100), name[14] = (char)('0' + i / 10 % 10), name[15] = (char)('0' + i % 10);
		fd = open(name, O_WRONLY | O_CREAT, 0644);
		good = fd >= 0 && write(fd, name, 16) == 16;
		close(fd);
	}
	good = good && count_entries("/tmp/t/many") == 300;
	for (int i = 0; good && i < 300; i++) {
		char name[32] = "/tmp/t/many/f000";

		name[13] = (char)('0' + i / 100), name[14] = (char)('0' + i / 10 % 10), name[15] = (char)('0' + i % 10);
		good = unlink(name) == 0;
	}
	check(good && count_entries("/tmp/t/many") == 0 && rmdir("/tmp/t/many") == 0, "300 files in one directory: create, list, remove");

	list_tree("/tmp/t", 1);
}

/* Run one line of /etc/rc: words separated by blanks, no quoting; a last word "&" = do not wait. */
static void
run_command(char *line)
{
	char *argv[64];
	/* /var/jb/... first: a package manager's own programs call one another by name (dpkg, dpkg-query) */
	char *envp[] = { "PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/bin:/sbin:/usr/bin:/usr/sbin",
		         "HOME=/var/mobile", "TERM=dumb", NULL };
	const char *append_to = NULL;
	int argc = 0, status = 0, background = 0;
	struct stat st;
	pid_t pid;

	for (char *p = line; *p && argc < 63;) {
		while (*p == ' ' || *p == '\t') {
			*p++ = 0;
		}
		if (!*p) {
			break;
		}
		argv[argc++] = p;
		while (*p && *p != ' ' && *p != '\t') {
			p++;
		}
	}
	argv[argc] = NULL;
	if (argc == 0) {
		return;
	}

	printf("\n$");
	for (int i = 0; i < argc; i++) {
		printf(" %s", argv[i]);
	}
	printf("\n");
	if (argc > 1 && strcmp(argv[argc - 1], "&") == 0) {
		background = 1;
		argv[--argc] = NULL;
	}
	/* "... >> FILE": its output added to FILE (a list keeps results there and shows them at its end) */
	if (argc > 2 && strcmp(argv[argc - 2], ">>") == 0) {
		append_to = argv[argc - 1];
		argc -= 2;
		argv[argc] = NULL;
	}

	/* "sleep seconds": nothing for that long, without starting a program (a list's pause during a boot) */
	if (strcmp(argv[0], "sleep") == 0 && argc > 1) {
		int seconds = 0;

		for (const char *d = argv[1]; *d >= '0' && *d <= '9'; d++) {
			seconds = seconds * 10 + (*d - '0');
		}
		for (int left = seconds * 5; left > 0; left--) {
			usleep(200000);
		}
		return;
	}

	/* "exec program args": become that program, keeping process number 1 */
	if (strcmp(argv[0], "exec") == 0 && argc > 1) {
		/*
		 * With etc/quiet in our image (build.sh QUIET=1), what this program says on its
		 * standard error is dropped. It is meant for launchd, which says a few thousand lines
		 * about its own business in a couple of minutes and pushes everything else out of the
		 * kernel's log; the daemons it starts keep their own standard error on the console
		 * (mkjobs.py sets it), and so does everything the job runner runs.
		 */
		if (stat(in_image("/etc/quiet"), &st) == 0) {
			int null = open("/dev/null", O_WRONLY, 0);

			if (null >= 0) {
				dup2(null, 2);
				close(null);
			}
		}
		if (flash_root_mode && strcmp(argv[1], "/sbin/launchd.ios") == 0) {
			argv[1] = "/sbin/launchd";      /* the root is iOS's own volume: its launchd is that */
		}
		execve(argv[1], argv + 1, envp);
		printf("%s: %s\n", argv[1], strerror(errno));
		return;
	}

	pid = fork();
	if (pid == 0) {
		if (append_to != NULL) {
			int fd = open(append_to, O_WRONLY | O_CREAT | O_APPEND, 0644);

			if (fd >= 0) {
				dup2(fd, 1);
				dup2(fd, 2);
				close(fd);
			}
		}
		execve(argv[0], argv, envp);
		printf("%s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	if (background && pid > 0) {
		return;
	}
	if (pid < 0 || wait4(pid, &status, 0, NULL) != pid) {
		printf("[could not run: %s]\n", strerror(errno));
	} else if (!WIFEXITED(status)) {
		printf("[killed by signal %d]\n", WTERMSIG(status));
	} else if (WEXITSTATUS(status) != 0) {
		printf("[exit status %d]\n", WEXITSTATUS(status));
	}
}

static void
run_rc(const char *path)
{
	/*
	 * 64 KB and not 8 KB: a generated job list is one line per case, and
	 * tools/air/intrincheck.py --emit writes 226 of them, 21 KB. At 8 KB this read the
	 * first 94 lines and the rest was not there -- no error, no short line, simply jobs
	 * that did not run, which looks exactly like a test that found nothing.
	 */
	static char script[65536];

	if (read_whole(path, script, sizeof(script)) < 0) {
		return;
	}

	printf("\n=== %s ===\n", path);
	for (char *line = script; *line;) {
		char *end = strchr(line, '\n');

		if (end) {
			*end = 0;
		}
		if (*line != '#') {
			run_command(line);
		}
		if (!end) {
			break;
		}
		line = end + 1;
	}
}

static void
test_devices(void)
{
	unsigned char buf[16];
	unsigned sum = 0;
	int fd, good;

	printf("\n-- devices --\n");
	check(list_tree("/dev", 0) > 3, "devfs is mounted on /dev");

	fd = open("/dev/zero", O_RDONLY, 0);
	memset(buf, 0xff, sizeof(buf));
	good = fd >= 0 && read(fd, buf, sizeof(buf)) == (ssize_t)sizeof(buf);
	for (unsigned i = 0; i < sizeof(buf); i++) {
		sum += buf[i];
	}
	close(fd);
	check(good && sum == 0, "/dev/zero");

	fd = open("/dev/null", O_WRONLY, 0);
	check(fd >= 0 && write(fd, "x", 1) == 1, "/dev/null");
	close(fd);

	fd = open("/dev/random", O_RDONLY, 0);
	memset(buf, 0, sizeof(buf));
	good = fd >= 0 && read(fd, buf, sizeof(buf)) == (ssize_t)sizeof(buf);
	close(fd);
	printf("  /dev/random:");
	for (unsigned i = 0; i < sizeof(buf); i++) {
		printf(" %02x", buf[i]);
		sum += buf[i];
	}
	printf("\n");
	check(good && sum != 0, "/dev/random");
}

static void
test_time(void)
{
	struct timeval before = { 0 }, after = { 0 };
	long elapsed;

	printf("\n-- time --\n");
	gettimeofday(&before, NULL);
	usleep(200000);
	gettimeofday(&after, NULL);
	elapsed = (after.tv_sec - before.tv_sec) * 1000 + (after.tv_usec - before.tv_usec) / 1000;
	printf("  slept 200 ms, the clock advanced %ld ms\n", elapsed);
	check(elapsed >= 190 && elapsed < 1000, "sleep and wall clock agree");
}

/*
 * On 20F66 the window server and the local screen source in mediaserverd take
 * wirelessdisplay_max_count once, before replayd requests its first frame.
 * With zero slots scr_plugProcessor succeeds without setting the framebuffer
 * and scr_start returns -12070. Use one native port, not a second panel.
 *
 * Run after restoring /var, before launchd. Only switch between the two exact
 * image templates. In particular never overwrite a user's version, a binary
 * plist, a link, or even an unmarked copy with a 1 in it. The marked template
 * on a kept volume is reversible on the next boot of this init.
 */
#define REPLAY_PREF "/private/var/mobile/Library/Preferences/com.apple.coremedia.plist"
#define REPLAY_LIB "/lib/libhakios.replay.dylib"

static int
replay_display(const char *arg, const char *path, int room)
{
	char stock[1024], marked[1024], current[1024];
	struct stat st;
	const char *temp, *text;
	int want = arg == NULL || strcmp(arg, "1") == 0;        /* (on by default since 2027-01-02; replay_display=0: none) */
	int old, fd, ok;
	ssize_t n, off, on;

	if (want && (!room || lstat(in_image(REPLAY_LIB), &st) || (st.st_mode & S_IFMT) != S_IFREG)) {
		printf("replay: disabled, missing rate adapter or no room in inject list\n");
		want = 0;
	}
	if (lstat(path, &st) || (st.st_mode & S_IFMT) != S_IFREG || st.st_nlink != 1 ||
	    st.st_uid != 501 || st.st_gid != 501 || st.st_size <= 0 || st.st_size >= (off_t)sizeof(current)) {
		goto other;
	}
	off = read_whole(in_image("/etc/replay.off"), stock, sizeof(stock));
	on = read_whole(in_image("/etc/replay.on"), marked, sizeof(marked));
	n = read_whole(path, current, sizeof(current));
	if (off <= 0 || on <= off || n != st.st_size) {
		goto other;
	}
	if (n == off && !memcmp(current, stock, (size_t)n)) {
		old = 0;
	} else if (n == on && !memcmp(current, marked, (size_t)n)) {
		old = 1;
	} else {
		goto other;
	}
	if (want != old) {
		temp = want ? "/private/var/.replay-on.tmp" : "/private/var/.replay-off.tmp";
		text = want ? marked : stock;
		n = want ? on : off;
		fd = open(temp, O_WRONLY | O_CREAT | O_EXCL, 0600);
		if (fd < 0) {
			goto failed;
		}
		ok = write(fd, text, (size_t)n) == n && chmod(temp, st.st_mode & 0777) == 0 &&
		    chown(temp, 501, 501) == 0 && (!var_kept || fsync(fd) == 0);
		if (close(fd) || !ok || rename(temp, path)) {
			(void)unlink(temp);
			goto failed;
		}
	}
	if (want || old) {
		printf("replay: wireless slots=%d changed=%d (native virtual display)\n", want, want != old);
	}
	return want;
other:
	if (want) {
		printf("replay: preferences not the image template, left alone\n");
	}
	return 0;
failed:
	printf("replay: preference switch failed, previous slots=%d\n", old);
	return 0;
}

/*
 * etc/inject.conf is one line, "LIBRARY NAME NAME ...": the kernel starts the programs with
 * these file names with the library inserted (sysctl kern.exec_inject, see libhakios).
 */
static void
configure_inject(void)
{
	/*
	 * 4 KB and not 512 bytes: the file was already 267 bytes with three insertions in it,
	 * half the buffer, and what overflowing it does is the worst of the three places this
	 * pattern was in. The tail is not dropped -- it is handed to kern.exec_inject as half a
	 * program name, which then matches nothing, so the insertion simply never happens and
	 * nothing says why.
	 */
	char conf[4096];
	long n = (long)read_whole(in_image("/etc/inject.conf"), conf, sizeof(conf));
	static const char replay[] = ";/redwood" REPLAY_LIB " replayd backboardd mediaserverd";
	int record;

	while (n > 0 && (conf[n - 1] == '\n' || conf[n - 1] == ' ')) {
		n--;
	}
	record = replay_display(boot_arg("replay_display"), REPLAY_PREF,
	    n > 0 && (size_t)n <= sizeof(conf) - sizeof(replay));
	if (n <= 0) {
		return;
	}
	conf[n] = 0;
	/* one "LIBRARY NAME..." per line in the file; the kernel wants them separated by ";" */
	for (long i = 0; i < n; i++) {
		if (conf[i] == '\n') {
			conf[i] = ';';
		}
	}
	if (record) {
		memcpy(conf + n, replay, sizeof(replay));
		n += sizeof(replay) - 1;
	}
	if (sysctlbyname("kern.exec_inject", NULL, NULL, conf, (size_t)n + 1) == 0) {
		printf("init: library insertion: %s\n", conf);
	} else {
		printf("init: kern.exec_inject: error %d\n", errno);
		if (record) {
			(void)replay_display(NULL, REPLAY_PREF, 0);
		}
	}
}

/*
 * The kernel is configured for a very small machine (the size class "xsmall" of
 * config/MASTER.arm64.bcm2837) and so stops at 1024 vnodes, whatever the memory. An iOS system
 * with an application open needs more: the table fills ("vnode: table is full"), opens wait and
 * idle daemons are killed to free vnodes. Give it what the kernel's own rule gives a bigger
 * configuration -- one for every 64 KB of memory, and 1024 -- up to MAX_VNODES.
 */
#define MAX_VNODES      32768

static void
configure_vnodes(void)
{
	unsigned long long memsize = 0;
	size_t len = sizeof(memsize);
	int vnodes;

	if (sysctlbyname("hw.memsize", &memsize, &len, NULL, 0) != 0) {
		return;
	}
	vnodes = memsize / 65536 + 1024 > MAX_VNODES ? MAX_VNODES : (int)(memsize / 65536) + 1024;
	if (sysctlbyname("kern.maxvnodes", NULL, NULL, &vnodes, sizeof(vnodes)) == 0) {
		printf("init: up to %d vnodes\n", vnodes);
	} else {
		printf("init: kern.maxvnodes: error %d\n", errno);
	}
}

/*
 * (2026-12-05) MobileGestalt keeps its answers in a cache on the data volume and computes them again only when the
 * build changes. On the kept volume (var_hfs=) a changed device tree went unseen: after the loader's /buttons and
 * /arm-io/multi-touch, DeviceSupportsTapToWake stayed 0 until the cache was moved aside, then 1. The cache goes at
 * every boot on the kept volume, before anything asks; MobileGestalt makes it again from this boot's tree.
 */
#define GESTALT_CACHE "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/" \
	"Caches/com.apple.MobileGestalt.plist"

static void
fresh_gestalt_cache(void)
{
	/* (var_kept: the volume on the flash; a data volume in memory starts without one) */
	if (var_kept && unlink(GESTALT_CACHE) == 0) {
		printf("  MobileGestalt's answer cache removed: made again from this boot's device tree\n");
	}
}

/*
 * (2026-12-12, TODO A7) var_fix=N, var_fix_clean=1 (off by default): the system containers that var_store brought onto
 * the kept data volume without their ACL.
 *
 * containermanagerd (ContainerManagerCommon, "global" system containers, iOS's own default) gives each directory it
 * makes inside a container of Data/System or Shared/SystemGroup to nobody (-2:-2) with mode 0000, so by its mode nobody
 * but root may enter it. What opens it is an ACL on the container's root, set when the container is made
 * (-[MCMContainerFactory _createContainerForContainerIdentity:error:] -> -[MCMFileManager
 * setTopLevelSystemContainerACLAtURL:error:], built in _CopyTopLevelSystemContainerACLWithError:) after the metadata
 * plist and before the directories, so the kernel hands its inheritable entry down to each of them:
 *   group systemusers allow, file_inherit,directory_inherit,only_inherit: 0x3ffe (every right from list to chown) --
 *     not for the root, for everything made in it;
 *   group systemusers allow: 0x624 (add_file, add_subdirectory, readextattr, writeextattr) -- the root itself.
 * (systemusers is gid 299, mobile and the system daemons' users are its members.) The ACL lives in
 * com.apple.system.Security, a name listxattr and getxattr never show, so var_store never saved it: a container
 * restored from a store has its 0000 / -2 directories and nothing that opens them. Measured 12-12 on the DSU's kept
 * volume: mobileactivationd (501) got EACCES making Library/internal, crashed every 10 s, and lsd, eapolclient and
 * apsd hung behind it. (The first var_fix moved every container with such a directory aside -- healthy ones too:
 * every container containermanagerd makes has them.)
 *
 * Only a container whose ROOT has no extended ACL while a directory with mode 0000 owned by -2 sits in it (down to
 * VAR_FIX_DEPTH levels) is touched; every other one is left as it is.
 *   var_fix=1  the ACL is put back in place, the data kept. Every directory and file below the root with no ACL of
 *              its own is given what the kernel would have handed down (kauth_acl_inherit: the entry marked
 *              inherited, no longer inherit-only; on a file without the inheritance bits), then the root its own two
 *              entries -- last, so that a boot cut short in the middle does it all again. The metadata plist gets
 *              none, as in a container containermanagerd made. No owner or mode is changed.
 *   var_fix=2  the container is moved aside (.broken-NAME-SECONDS, beside it) and containermanagerd makes it again.
 *   var_fix_clean=1  each directory named .broken-* directly in those two folders is removed with all it holds --
 *              before var_fix, so that this boot's own moves stay to be looked at.
 * The root's ACL is built here as containermanagerd builds it, with the compatibility GUID of gid 299 -- what
 * mbr_identifier_to_uuid gives for "systemusers" without a directory service, and the only kind this kernel resolves.
 * The first container root that has an ACL is compared with it; should they differ, that root's ACL (containermanagerd's
 * own on this volume) is the one put back, and a line says so. Once, before launchd: no daemon has a container open.
 */
#define VAR_FIX_DEPTH   4               /* how deep below a root a 0000 / -2 directory is looked for */
#define VAR_FIX_WALK    32              /* how deep the inherited entry is given (and var_fix_clean removes) */
#define VAR_FIX_PATH    1100
#define VAR_FIX_LIST    128             /* containers acted on in one boot; more wait for the next */
#define VAR_FIX_SAID    8               /* failures said by name, per container */
#define VAR_FIX_GID     299             /* systemusers (/etc/group) */
#define MCM_METADATA    ".com.apple.mobile_container_manager.metadata.plist"

static const char *const var_fix_parents[] = { "/private/var/containers/Data/System",
	                                       "/private/var/containers/Shared/SystemGroup" };

static struct kacl var_fix_acl, var_fix_dir_acl, var_fix_file_acl, var_fix_probe;
static unsigned long var_fix_dirs, var_fix_files, var_fix_had, var_fix_failed;

/* containermanagerd's ACL for a container's root */
static void
var_fix_mcm_acl(struct kacl *acl)
{
	memset(acl, 0, sizeof(*acl));
	acl->magic = KACL_MAGIC;
	acl->count = 2;
	kacl_compat_guid(acl->ace[0].guid, 1, VAR_FIX_GID);
	acl->ace[0].flags = KACE_ALLOW | KACE_FILE_INHERIT | KACE_DIRECTORY_INHERIT | KACE_ONLY_INHERIT;
	acl->ace[0].rights = 0x3ffe;
	kacl_compat_guid(acl->ace[1].guid, 1, VAR_FIX_GID);
	acl->ace[1].flags = KACE_ALLOW;
	acl->ace[1].rights = 0x624;
}

/* an ACL on the console, one bracket an entry: [GUID flags 0x.. rights 0x..] */
static void
var_fix_say_acl(const struct kacl *acl)
{
	for (uint32_t i = 0; i < acl->count; i++) {
		const uint8_t *g = acl->ace[i].guid;

		printf(" [");
		for (int k = 0; k < 16; k++) {
			printf("%s%02X", k == 4 || k == 6 || k == 8 || k == 10 ? "-" : "", g[k]);
		}
		printf(" flags 0x%x rights 0x%x]", acl->ace[i].flags, acl->ace[i].rights);
	}
	printf("\n");
}

static void
var_fix_fail(const char *path, const char *why)
{
	if (var_fix_failed++ < VAR_FIX_SAID) {
		printf("  var_fix: %s: %s (%s)\n", path, why, strerror(errno));
	}
}

/* A directory with mode 0000 owned by -2: PATH (DEPTH levels below its container) or one below it. Said when found. */
static int
var_fix_locked(char *path, size_t len, int depth)
{
	char buf[2048];
	struct stat st;
	off_t position = 0;
	ssize_t n;
	int fd, found = 0;

	if (lstat(path, &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) {
		return 0;
	}
	if ((st.st_mode & 07777) == 0 && st.st_uid == (uint32_t)-2) {
		printf("  var_fix: %s: mode 0000, owner %u:%u\n", path, st.st_uid, st.st_gid);
		return 1;
	}
	if (depth >= VAR_FIX_DEPTH || (fd = open(path, O_RDONLY | O_DIRECTORY, 0)) < 0) {
		return 0;
	}
	while (!found && (n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; at < n && !found; at += ((struct dirent *)(buf + at))->d_reclen) {
			const struct dirent *d = (const struct dirent *)(buf + at);
			size_t ln = strlen(d->d_name);

			/* directories only: a file or a link is passed over by its type (0: no type given, looked at) */
			if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0 || (d->d_type != DT_DIR && d->d_type != 0) ||
			    len + ln + 2 > VAR_FIX_PATH) {
				continue;
			}
			path[len] = '/';
			memcpy(path + len + 1, d->d_name, ln + 1);
			found = var_fix_locked(path, len + 1 + ln, depth + 1);
			path[len] = 0;
		}
	}
	close(fd);
	return found;
}

/* Below a container's root (PATH, DEPTH levels down): the inherited entry on each directory and file without an ACL. */
static void
var_fix_walk(char *path, size_t len, int depth)
{
	char buf[2048];
	off_t position = 0;
	ssize_t n;
	int fd = open(path, O_RDONLY | O_DIRECTORY, 0);

	if (fd < 0) {
		var_fix_fail(path, "cannot be read");
		return;
	}
	while ((n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
		for (ssize_t at = 0; at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			const struct dirent *d = (const struct dirent *)(buf + at);
			size_t ln = strlen(d->d_name);
			struct stat st;
			int has, isdir;

			if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0 ||
			    (depth == 0 && strcmp(d->d_name, MCM_METADATA) == 0)) {
				continue;
			}
			if (len + ln + 2 > VAR_FIX_PATH) {
				errno = 63;     /* ENAMETOOLONG */
				var_fix_fail(d->d_name, "name too long here, passed over");
				continue;
			}
			path[len] = '/';
			memcpy(path + len + 1, d->d_name, ln + 1);
			/* directories and files: a link would be followed, a socket or a fifo has no use for it */
			if (lstat(path, &st) == 0 && ((st.st_mode & S_IFMT) == S_IFDIR || (st.st_mode & S_IFMT) == S_IFREG)) {
				isdir = (st.st_mode & S_IFMT) == S_IFDIR;
				has = kacl_get(path, &var_fix_probe);
				if (has > 0) {
					var_fix_had++;
				} else if (has < 0) {
					var_fix_fail(path, "its ACL cannot be read");
				} else if (kacl_set(path, isdir ? &var_fix_dir_acl : &var_fix_file_acl) != 0) {
					var_fix_fail(path, "the inherited entry NOT given");
				} else if (isdir) {
					var_fix_dirs++;
				} else {
					var_fix_files++;
				}
				if (isdir && depth + 1 < VAR_FIX_WALK) {
					var_fix_walk(path, len + 1 + ln, depth + 1);
				} else if (isdir) {
					var_fix_fail(path, "deeper than var_fix goes, not looked into");
				}
			}
			path[len] = 0;
		}
	}
	close(fd);
}

/*
 * PATH, a directory, removed with all it holds (DEPTH levels below the one var_fix_clean named); REMOVED counts what
 * went. A directory is read from its start again after each batch: removing names while reading on shifts the rest.
 * 1 when PATH itself went.
 */
static int
var_fix_remove(char *path, size_t len, int depth, unsigned long *removed)
{
	char buf[2048];

	for (;;) {
		off_t position = 0;
		ssize_t n;
		int fd = open(path, O_RDONLY | O_DIRECTORY, 0), seen = 0, gone = 0;

		if (fd < 0) {
			break;
		}
		n = getdirentries(fd, buf, sizeof(buf), &position);
		close(fd);
		for (ssize_t at = 0; at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
			const struct dirent *d = (const struct dirent *)(buf + at);
			size_t ln = strlen(d->d_name);
			struct stat st;

			if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) {
				continue;
			}
			seen++;
			if (len + ln + 2 > VAR_FIX_PATH) {
				continue;
			}
			path[len] = '/';
			memcpy(path + len + 1, d->d_name, ln + 1);
			if (lstat(path, &st) == 0) {
				if ((st.st_mode & S_IFMT) == S_IFDIR) {
					gone += depth + 1 < VAR_FIX_WALK && var_fix_remove(path, len + 1 + ln, depth + 1, removed);
				} else if (unlink(path) == 0 ||
				           /* a flag (immutable, append only) keeps it: cleared, unless it is a link (chflags follows) */
				           (errno == 1 && (st.st_mode & S_IFMT) != S_IFLNK && chflags(path, 0) == 0 && unlink(path) == 0)) {
					gone++;
					(*removed)++;
				}
			}
			path[len] = 0;
		}
		if (n <= 0 || seen == 0 || gone == 0) {
			break;
		}
	}
	if (rmdir(path) == 0 || (errno == 1 && chflags(path, 0) == 0 && rmdir(path) == 0)) {
		(*removed)++;
		return 1;
	}
	return 0;
}

static void
var_fix_clean(void)
{
	static char path[VAR_FIX_PATH], names[VAR_FIX_LIST][256];
	const char *wanted = boot_arg("var_fix_clean");
	unsigned long removed = 0;
	int count = 0, left = 0, later = 0;

	if (wanted == NULL || strcmp(wanted, "0") == 0) {
		return;
	}
	if (strcmp(wanted, "1") != 0) {
		printf("  var_fix_clean=%s: not 1: ignored\n", wanted);
		return;
	}
	if (!var_kept) {
		printf("  var_fix_clean=1: /private/var is a memory filesystem this boot: nothing moved aside to remove\n");
		return;
	}
	for (unsigned i = 0; i < sizeof(var_fix_parents) / sizeof(var_fix_parents[0]); i++) {
		static char buf[4096];
		size_t lp = strlen(var_fix_parents[i]);
		off_t position = 0;
		ssize_t n;
		int fd = open(var_fix_parents[i], O_RDONLY | O_DIRECTORY, 0), nnames = 0;

		if (fd < 0) {
			continue;
		}
		/* the names first, all of them: removing while the folder is read shifts the rest */
		while ((n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
			for (ssize_t at = 0; at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
				const char *name = ((struct dirent *)(buf + at))->d_name;
				size_t ln = strlen(name);

				if (strncmp(name, ".broken-", 8) != 0 || ln >= sizeof(names[0]) || lp + ln + 2 > sizeof(path)) {
					continue;
				}
				if (nnames < VAR_FIX_LIST) {
					strcpy(names[nnames++], name);
				} else {
					later++;
				}
			}
		}
		close(fd);
		for (int k = 0; k < nnames; k++) {
			struct stat st;
			size_t ln = strlen(names[k]);

			memcpy(path, var_fix_parents[i], lp);
			path[lp] = '/';
			memcpy(path + lp + 1, names[k], ln + 1);
			if (lstat(path, &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) {
				continue;       /* a directory only, never through a link */
			}
			if (var_fix_remove(path, lp + 1 + ln, 0, &removed)) {
				count++;
			} else {
				printf("  var_fix_clean: %s: NOT removed whole (%s)\n", path, strerror(errno));
				left++;
			}
		}
	}
	printf("  var_fix_clean: %d moved-aside containers removed (%lu files and directories)", count, removed);
	if (left || later) {
		printf(", %d not whole, %d for the next boot", left, later);
	}
	printf("\n");
}

static void
var_fix(void)
{
	static char path[VAR_FIX_PATH], aside[VAR_FIX_PATH], list[VAR_FIX_LIST][256];
	static uint8_t list_parent[VAR_FIX_LIST];
	static char compared[VAR_FIX_PATH];
	const char *wanted = boot_arg("var_fix");
	struct timeval now = { 0, 0 };
	int checked = 0, without = 0, done = 0, nlist = 0, later = 0, mode, seen_ok = 0, differs = 0;

	if (wanted == NULL || strcmp(wanted, "0") == 0) {
		return;
	}
	if (strcmp(wanted, "1") != 0 && strcmp(wanted, "2") != 0) {
		printf("  var_fix=%s: not 1 (ACL put back) or 2 (moved aside): ignored\n", wanted);
		return;
	}
	if (!var_kept) {
		printf("  var_fix=%s: /private/var is a memory filesystem this boot: nothing carried over to look at\n", wanted);
		return;
	}
	mode = wanted[0] - '0';
	var_fix_mcm_acl(&var_fix_acl);
	gettimeofday(&now, NULL);
	/* first every container is looked at, and those to act on are listed; nothing is changed while a folder is read */
	for (unsigned i = 0; i < sizeof(var_fix_parents) / sizeof(var_fix_parents[0]); i++) {
		static char buf[4096];
		size_t lp = strlen(var_fix_parents[i]);
		off_t position = 0;
		ssize_t n;
		int fd = open(var_fix_parents[i], O_RDONLY | O_DIRECTORY, 0);

		if (fd < 0) {
			continue;
		}
		while ((n = getdirentries(fd, buf, sizeof(buf), &position)) > 0) {
			for (ssize_t at = 0; at < n; at += ((struct dirent *)(buf + at))->d_reclen) {
				const char *name = ((struct dirent *)(buf + at))->d_name;
				size_t ln = strlen(name);
				struct stat st;
				int has;

				/* (one moved aside by an earlier boot is not a container any more) */
				if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strncmp(name, ".broken-", 8) == 0 ||
				    ln >= sizeof(list[0]) || lp + ln + 2 > sizeof(path)) {
					continue;
				}
				memcpy(path, var_fix_parents[i], lp);
				path[lp] = '/';
				memcpy(path + lp + 1, name, ln + 1);
				if (lstat(path, &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) {
					continue;
				}
				checked++;
				has = kacl_get(path, &var_fix_probe);
				if (has < 0) {
					printf("  var_fix: %s: its ACL cannot be read (%s): left as it is\n", path, strerror(errno));
					continue;
				}
				if (has > 0) {
					if (!seen_ok) {
						/* the first healthy root: containermanagerd's own ACL, to hold ours against */
						seen_ok = 1;
						strcpy(compared, path);
						if (!kacl_equal(&var_fix_probe, &var_fix_acl)) {
							printf("  var_fix: %s's ACL differs from the one built here -- it is the one put back:\n"
							       "  var_fix:   its: ", path);
							var_fix_say_acl(&var_fix_probe);
							printf("  var_fix:   built here:");
							var_fix_say_acl(&var_fix_acl);
							var_fix_acl = var_fix_probe;
							differs = 1;
						}
					}
					continue;
				}
				without++;
				if (!var_fix_locked(path, lp + 1 + ln, 0)) {
					printf("  var_fix: %s: no ACL on its root, nothing locked in it: left as it is\n", path);
					continue;
				}
				if (nlist < VAR_FIX_LIST) {
					list_parent[nlist] = (uint8_t)i;
					strcpy(list[nlist++], name);
				} else {
					later++;
				}
			}
		}
		close(fd);
	}
	if (!seen_ok) {
		printf("  var_fix: no container root here has an ACL to compare with; the one put back is built here:");
		var_fix_say_acl(&var_fix_acl);
	} else if (!differs) {
		printf("  var_fix: the root ACL built here matches %s's:", compared);
		var_fix_say_acl(&var_fix_acl);
	}
	kacl_inherit(&var_fix_acl, 1, &var_fix_dir_acl);
	kacl_inherit(&var_fix_acl, 0, &var_fix_file_acl);
	if (mode == 1) {
		printf("  var_fix: handed down to a directory:");
		var_fix_say_acl(&var_fix_dir_acl);
		printf("  var_fix: handed down to a file:");
		var_fix_say_acl(&var_fix_file_acl);
	}
	for (int k = 0; k < nlist; k++) {
		const char *parent = var_fix_parents[list_parent[k]];
		size_t lp = strlen(parent), ln = strlen(list[k]);

		memcpy(path, parent, lp);
		path[lp] = '/';
		memcpy(path + lp + 1, list[k], ln + 1);
		if (mode == 1) {
			var_fix_dirs = var_fix_files = var_fix_had = var_fix_failed = 0;
			var_fix_walk(path, lp + 1 + ln, 0);
			path[lp + 1 + ln] = 0;
			if (kacl_set(path, &var_fix_acl) != 0) {
				printf("  var_fix: %s: its root's ACL NOT put back (%s)\n", path, strerror(errno));
				continue;
			}
			printf("  var_fix: %s: ACL put back; the inherited entry given to %lu directories and %lu files"
			       " (%lu had an ACL already, %lu failed)\n", path, var_fix_dirs, var_fix_files, var_fix_had,
			       var_fix_failed);
			done++;
		} else {
			char digits[24];
			unsigned long long seconds = (unsigned long long)now.tv_sec;
			size_t la;
			int d = 0;

			do {
				digits[d++] = (char)('0' + seconds % 10);
				seconds /= 10;
			} while (seconds > 0);
			if (lp + 10 + ln + 1 + (size_t)d + 1 > sizeof(aside)) {
				printf("  var_fix: %s: the name to move it to is too long, left as it is\n", path);
				continue;
			}
			memcpy(aside, parent, lp);
			memcpy(aside + lp, "/.broken-", 9);
			memcpy(aside + lp + 9, list[k], ln);
			la = lp + 9 + ln;
			aside[la++] = '-';
			while (d-- > 0) {
				aside[la++] = digits[d];
			}
			aside[la] = 0;
			if (rename(path, aside) == 0) {
				printf("  var_fix: %s moved aside to %s: containermanagerd makes it again\n", path, aside);
				done++;
			} else {
				printf("  var_fix: %s: NOT moved aside (%s)\n", path, strerror(errno));
			}
		}
	}
	if (later) {
		printf("  var_fix: %d more containers without their ACL wait for the next boot (%d a boot)\n", later,
		       VAR_FIX_LIST);
	}
	printf("  var_fix: %d containers checked, %d without their ACL, %d %s\n", checked, without, done,
	       mode == 1 ? "repaired" : "moved aside");
}

/*
 * (2026-12-07) lang=LANG[-REGION] (off by default): the language iOS starts in, for a boot whose /private/var has no
 * .GlobalPreferences.plist yet -- every boot from memory starts without one, so a language chosen in Settings is gone
 * after a restart. The file is made here, before launchd, with AppleLanguages (LANG-REGION, then English) and
 * AppleLocale only; everything else in it (keyboards, ...) cfprefsd adds when it is set. An existing file -- the kept
 * data volume, a restored var -- holds the user's own choice and is never touched (O_EXCL; no merge: a replaced
 * preferences file lost the keyboards on 11-28). The system image has English and Chinese only
 * (sysimage/select-system.py KEEP_LANG): lang=zh-Hans (China) or lang=zh-Hant (Taiwan), lang=zh-Hant-HK, ...
 */
/*
 * (2026-12-08) airplane=1 (off by default): iOS starts in airplane mode with Wi-Fi kept on -- the cellular radio off
 * until the user turns airplane mode off in Control Center, which then is the radio's switch (the owner's wish for
 * cellular kits). The three settings iOS 16.5 itself writes for "airplane mode on, Wi-Fi on again" (12-08 run
 * airplane-134045: work/ios-tools/radios through RadiosPreferences and the Wi-Fi manager, the preference folders
 * before/after): SystemConfiguration's com.apple.radios.plist AirplaneMode (CommCenter: "requesting radio operating
 * mode kAirplaneMode", the radio Online -> Offline; off again: Offline -> Online), com.apple.wifi.plist
 * KeepWiFiPoweredAirplaneMode, and root's com.apple.preferences.network.plist (AirplaneModeEnabled,
 * original-network-state). None of them exists at this point of a boot from memory; each is made only when absent
 * (O_EXCL, as lang=), so a kept data volume keeps the user's own choice. Bluetooth: not part of it (not measured).
 */
static int
airplane_file(const char *path, const char *body, int uid, int gid, int mode)
{
	static const char head[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		"<plist version=\"1.0\">\n<dict>\n";
	static const char tail[] = "</dict>\n</plist>\n";
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode), ok;

	if (fd < 0) {
		printf("  airplane=1: %s (%s): left as it is\n", path, errno == 17 /* EEXIST */ ? "already there" : strerror(errno));
		return 0;
	}
	ok = write(fd, head, sizeof(head) - 1) == (ssize_t)(sizeof(head) - 1) &&
	     write(fd, body, strlen(body)) == (ssize_t)strlen(body) && write(fd, tail, sizeof(tail) - 1) == (ssize_t)(sizeof(tail) - 1);
	close(fd);
	ok = ok && chown(path, uid, gid) == 0 && chmod(path, mode) == 0;
	if (!ok) {
		unlink(path);
		printf("  airplane=1: %s: FAILED to write, nothing kept\n", path);
	}
	return ok;
}

static void
system_airplane(void)
{
	const char *on = boot_arg("airplane");
	int made = 0;

	if (on == NULL || strcmp(on, "1") != 0) {
		return;
	}
	(void)mkdir("/private/var/preferences", 0755);
	(void)mkdir("/private/var/preferences/SystemConfiguration", 0755);
	(void)mkdir("/private/var/root/Library", 0755);
	(void)mkdir("/private/var/root/Library/Preferences", 0755);
	made += airplane_file("/private/var/preferences/SystemConfiguration/com.apple.radios.plist",
	                      "\t<key>AirplaneMode</key>\n\t<true/>\n", 0, 0, 0644);
	made += airplane_file("/private/var/preferences/SystemConfiguration/com.apple.wifi.plist",
	                      "\t<key>KeepWiFiPoweredAirplaneMode</key>\n\t<true/>\n", 0, 0, 0644);
	made += airplane_file("/private/var/root/Library/Preferences/com.apple.preferences.network.plist",
	                      "\t<key>AirplaneModeEnabled</key>\n\t<true/>\n\t<key>original-network-state</key>\n\t<dict>\n"
	                      "\t\t<key>wifi-network</key>\n\t\t<integer>1</integer>\n\t</dict>\n", 0, 0, 0600);
	printf("  airplane=1: iOS starts in airplane mode with Wi-Fi kept on (%d of 3 settings made; Control Center's "
	       "airplane button switches the cellular radio)\n", made);
}

#define GLOBAL_PREFS "/private/var/mobile/Library/Preferences/.GlobalPreferences.plist"

static void
system_language(void)
{
	static const char head[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		"<plist version=\"1.0\">\n<dict>\n\t<key>AppleLanguages</key>\n\t<array>\n\t\t<string>";
	static char text[1024];
	const char *lang = boot_arg("lang");
	char tag[40], locale[40];
	const char *region = "";
	size_t n, cut;
	int fd, ok;

	if (lang == NULL || lang[0] == 0 || strcmp(lang, "0") == 0) {
		return;
	}
	n = strlen(lang);
	ok = n >= 2 && n < 24;
	for (size_t i = 0; ok && i < n; i++) {
		char c = lang[i];

		ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
	}
	if (!ok) {
		printf("  lang=%s: not a language tag (letters, digits, '-'): ignored\n", lang);
		return;
	}
	strcpy(tag, lang);
	for (char *p = tag; *p; p++) {
		if (*p == '_') {
			*p = '-';
		}
	}
	/* the region: a last part of two capitals or three digits, else the script's own (Hans: China, Hant: Taiwan) */
	cut = n;
	{
		size_t last = n, ln;
		int hans = 0, hant = 0;
		const char *l;

		for (size_t i = 0; i < n; i++) {
			if (tag[i] == '-') {
				last = i;
				hans = hans || strncmp(tag + i, "-Hans", 5) == 0;
				hant = hant || strncmp(tag + i, "-Hant", 5) == 0;
			}
		}
		ln = last < n ? n - last - 1 : 0;
		l = tag + last + 1;
		if (last < n && ((ln == 2 && l[0] >= 'A' && l[0] <= 'Z' && l[1] >= 'A' && l[1] <= 'Z') ||
		                 (ln == 3 && l[0] >= '0' && l[0] <= '9'))) {
			region = l;
			cut = last;
		} else if (hans) {
			region = "CN";
		} else if (hant) {
			region = "TW";
		}
	}
	/* AppleLocale: LANG_REGION (zh-Hans_CN), as Settings writes a language with a region */
	memcpy(locale, tag, cut);
	locale[cut] = 0;
	if (region[0]) {
		strcpy(locale + cut, "_");
		strcpy(locale + cut + 1, region);
		if (cut == n) {             /* the region was not in lang=: LANG-REGION for AppleLanguages too */
			strcpy(tag + n, "-");
			strcpy(tag + n + 1, region);
		}
	}
	strcpy(text, head);
	strcpy(text + strlen(text), tag);
	/* English after it (what an app without that language falls back to), unless it is English itself */
	strcpy(text + strlen(text), strncmp(tag, "en", 2) == 0 && (tag[2] == 0 || tag[2] == '-') ?
	       "</string>\n\t</array>\n\t<key>AppleLocale</key>\n\t<string>" :
	       "</string>\n\t\t<string>en</string>\n\t</array>\n\t<key>AppleLocale</key>\n\t<string>");
	strcpy(text + strlen(text), locale);
	strcpy(text + strlen(text), "</string>\n</dict>\n</plist>\n");

	fd = open(GLOBAL_PREFS, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (fd < 0) {
		printf("  lang=%s: %s (%s) -- left as it is: change the language in Settings\n", lang, GLOBAL_PREFS,
		       errno == 17 /* EEXIST */ ? "already there" : strerror(errno));
		return;
	}
	n = strlen(text);
	ok = write(fd, text, n) == (ssize_t)n;
	close(fd);
	ok = ok && chown(GLOBAL_PREFS, 501, 501) == 0 && chmod(GLOBAL_PREFS, 0600) == 0;
	if (!ok) {
		unlink(GLOBAL_PREFS);
	}
	printf("  lang=%s: iOS starts in %s (locale %s)%s\n", lang, tag, locale, ok ? "" : " -- FAILED to write, nothing kept");
}

int
main(int argc, char **argv, char **envp)
{
	int fd = open("/dev/console", O_RDWR, 0);

	dup2(fd, 0);
	dup2(fd, 1);
	dup2(fd, 2);
	if (fd > 2) {
		close(fd);
	}

	(void)envp;
	if (argc > 0 && strncmp(argv[0], "/redwood/", 9) == 0) {
		base = "/redwood";
	}
	/* Not process 1: a command runner, "init FILE" (this is how a launchd job runs a list of commands). */
	if (getpid() != 1) {
		if (argc > 1) {
			run_rc(argv[1]);
		}
		return 0;
	}

	printf("\n=== init: process %d, started as %s ===\n", getpid(), argc > 0 ? argv[0] : "?");
	{
		const char *dev = boot_arg("root_apfs");

		if (dev != NULL) {
			flash_root(dev);
		}
	}

	show_system();
	mount_writable();
	restore_var();
	var_fix_clean();
	var_fix();
	fresh_gestalt_cache();
	system_language();
	system_airplane();
	test_files();
	test_writable();
	test_memory();
	test_processes();
	test_dynamic();
	test_devices();
	test_time();

	printf("\n=== %d checks, %d failed ===\n", checks, failures);
	/* daemons that do not run as root get the console as their standard error too */
	chmod("/dev/console", 0666);
	configure_inject();
	configure_vnodes();
	run_rc(in_image("/etc/rc"));
	printf("\n=== init: done ===\n");
	reboot(RB_HALT);
	return failures != 0;
}
