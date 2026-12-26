// ipainstall: put an application on the phone the way the original release had its extra one (RedwoodTriangle.app,
// unsigned, in /Applications of its system image, which LaunchServices registers at every boot): unpack the IPA
// into a bundle directory of its own, make its data container, and register it with LaunchServices as a system
// application. installd is not asked: it refuses whatever Apple has not signed ("No code signature found",
// MICodeSigningVerifier), and the kernel runs such programs as they are (miniamfi: no signature policy).
// But an application's entitlements live in its signature, and an unsigned or decrypted IPA has none the kernel
// reads: so every Mach-O of the bundle is signed here, ad hoc (src/adhoc_sign.c) -- the application's and its
// extensions' executables with their own entitlements, or with what an app expects of its signature when they have
// none (its app group, keychain group, iCloud), everything else without (boot-arg ipa_sign=0: left as it comes).
//   ipainstall PATH.ipa        install (again: the old bundle goes, the data container stays)
//   ipainstall URL             the same with an IPA downloaded first (https://, or http:// from the computer)
//   ipainstall -r PATH.app     register an application directory where it is (read-only images: /redwood/apps)
//   ipainstall -a DIR          every DIR/*.ipa and DIR/*.app, as above
//   ipainstall -u BUNDLE-ID    uninstall
//   ipainstall -l              the applications that are not the image's own
//   ipainstall -d APPS SPOOL   the service (job com.hakios.apps, root): APPS as -a at boot; with boot-arg
//                              apps_token= the IPAs the computer pushes (start.ps1, the release's apps\ folder:
//                              listen_for_computer() below); and the requests the application IPA Installer
//                              (src/installer) leaves in SPOOL/queue, forever
//   ipainstall -s BUNDLE-ID STATE.zip   put an application's saved state back (below)
//   ipainstall -S BUNDLE-ID OUT.zip     save it
//   ipainstall -R              register the system image's own applications (/Applications) again, now (what boot-arg
//                              sysapps_rescan= does at boot when /Applications has changed: sysapps_rescan() below)
// /private/var is a RAM file system here: what is installed lasts until the phone restarts -- and what an application
// keeps there too (a messenger's login, say). Its STATE -- its data container and its app group containers, as a zip
// (data/..., group/<GROUP-ID>/...) -- can go to the computer (SAVE over the computer's connection, or -S) and come
// back with the IPA at the next boot (STATE, or -s): the computer keeps it (start.ps1's apps\state\BUNDLE-ID.zip).
#include <limits.h>
#include <stdlib.h>
#import <Foundation/Foundation.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <zlib.h>
#include "adhoc_sign.h"

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplicationDictionary:(NSDictionary *)dictionary;
- (BOOL)unregisterApplication:(NSURL *)url;
- (NSArray *)allInstalledApplications;
@end

@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
@property (readonly) NSString *applicationIdentifier;
@property (readonly) NSString *applicationType;
@property (readonly) NSURL *bundleURL;
@property (readonly) NSString *localizedName;
@property (readonly) NSString *shortVersionString;
@end

@interface MCMContainer : NSObject
+ (instancetype)containerWithIdentifier:(NSString *)identifier createIfNecessary:(BOOL)create existed:(BOOL *)existed
    error:(NSError **)error;
@property (readonly) NSURL *url;
@end

// (libproc: not in this SDK's headers)
extern int proc_listallpids(void *buffer, int buffersize);
extern int proc_pidpath(int pid, void *buffer, uint32_t buffersize);

#define BUNDLES "/private/var/containers/Bundle/Application"
#define DATA "/private/var/mobile/Containers/Data/Application"
#define GROUPS "/private/var/mobile/Containers/Shared/AppGroup"
#define CONTAINER_META ".com.apple.mobile_container_manager.metadata.plist"
#define MOBILE 501

// what is said goes to standard output, and into the log of the request being served, if any
static NSMutableString *request_log;
static void (^request_progress)(void);

static void say(const char *fmt, ...) __printflike(1, 2);

static void
say(const char *fmt, ...)
{
	va_list ap;
	char *line = NULL;

	va_start(ap, fmt);
	vasprintf(&line, fmt, ap);
	va_end(ap);
	if (line == NULL) {
		return;
	}
	fputs(line, stdout);
	fflush(stdout);
	if (request_log != nil) {
		NSString *text = @(line);

		[request_log appendString:[text hasPrefix:@"ipainstall: "] ? [text substringFromIndex:12] : text];
		if (request_progress != nil) {
			request_progress();
		}
	}
	free(line);
}

// ---------------------------------------------------------------- the IPA (a zip file)

static uint16_t
le16(const uint8_t *p)
{
	return p[0] | p[1] << 8;
}

static uint32_t
le32(const uint8_t *p)
{
	return le16(p) | (uint32_t)le16(p + 2) << 16;
}

static uint64_t
le64(const uint8_t *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

// the directories above PATH, made as they are needed
static int
make_parents(const char *path)
{
	char buf[PATH_MAX];

	strlcpy(buf, path, sizeof(buf));
	for (char *p = buf + 1; *p; p++) {
		if (*p == '/') {
			*p = 0;
			if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
				return -1;
			}
			*p = '/';
		}
	}
	return 0;
}

static int
write_entry(const char *path, const uint8_t *data, uint64_t csize, uint64_t size, int method, mode_t mode)
{
	if (method != 0 && method != 8) {
		say("ipainstall: %s: compression method %d, which this does not unpack\n", path, method);
		return -1;
	}
	if (S_ISLNK(mode)) {
		char target[PATH_MAX];

		if (method != 0 || size >= sizeof(target)) {
			return -1;
		}
		memcpy(target, data, size);
		target[size] = 0;
		unlink(path);
		return symlink(target, path);
	}
	/*
	 * (the K40's) Every file readable by the application, as installd leaves a bundle: the zip's mode says who could
	 * read a file on the computer that made it, and here a bundle belongs to root while the application runs as
	 * mobile. Flutter's engine ships its ICU data at 0600 (Flutter.framework/icudtl.dat) and stopped at launch for
	 * want of reading it (Flutter Check, 2026-11-10). Executable stays executable.
	 */
	mode_t perm = (mode & 0111) ? 0755 : 0644;
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, perm);

	if (fd < 0) {
		return -1;
	}
	(void)fchmod(fd, perm);         /* (a file there before keeps its old mode through O_TRUNC) */
	int ret = 0;

	if (method == 0) {
		ret = write(fd, data, size) == (ssize_t)size ? 0 : -1;
	} else {
		static uint8_t out[1 << 20];
		z_stream z = { .next_in = (Bytef *)data, .avail_in = (uInt)csize };
		uint64_t total = 0;
		int zr = Z_OK;

		inflateInit2(&z, -MAX_WBITS);
		while (zr == Z_OK) {
			z.next_out = out;
			z.avail_out = sizeof(out);
			zr = inflate(&z, Z_NO_FLUSH);
			if (zr != Z_OK && zr != Z_STREAM_END) {
				break;
			}
			size_t n = sizeof(out) - z.avail_out;

			if (write(fd, out, n) != (ssize_t)n) {
				zr = Z_ERRNO;
				break;
			}
			total += n;
		}
		inflateEnd(&z);
		if (zr != Z_STREAM_END || total != size) {
			say("ipainstall: %s: inflate %d, %llu of %llu bytes\n", path, zr, total, size);
			ret = -1;
		}
	}
	close(fd);
	return ret;
}

// Every entry of the zip file IPA (an IPA, or an application's state) that MAP gives a path for, written there (nil:
// left out; names with ".." never get there); NO when one could not be
static BOOL
unzip_each(NSString *ipa, NSString *(^map)(NSArray<NSString *> *parts), unsigned *files_out, uint64_t *bytes_out)
{
	int fd = open(ipa.fileSystemRepresentation, O_RDONLY);
	struct stat st;

	if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < 22) {
		say("ipainstall: %s: %s\n", ipa.UTF8String, strerror(errno));
		if (fd >= 0) {
			close(fd);
		}
		return NO;
	}
	const uint8_t *zip = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	size_t len = st.st_size;

	close(fd);
	if (zip == MAP_FAILED) {
		return NO;
	}
	// the end of the central directory, and its 64-bit form when the counts do not fit
	const uint8_t *eocd = NULL;

	for (size_t i = len - 22; i + 65557 >= len && i > 0; i--) {
		if (le32(zip + i) == 0x06054b50) {
			eocd = zip + i;
			break;
		}
	}
	if (eocd == NULL) {
		say("ipainstall: %s: not a zip file\n", ipa.UTF8String);
		munmap((void *)zip, len);
		return NO;
	}
	uint64_t entries = le16(eocd + 10), cd = le32(eocd + 16);

	if ((entries == 0xffff || cd == 0xffffffff) && eocd - zip >= 20 && le32(eocd - 20) == 0x07064b50) {
		uint64_t at = le64(eocd - 20 + 8);

		if (at + 56 <= len && le32(zip + at) == 0x06064b50) {
			entries = le64(zip + at + 32);
			cd = le64(zip + at + 48);
		}
	}
	const uint8_t *p = zip + cd;
	unsigned files = 0;
	uint64_t bytes = 0;
	BOOL failed = NO;

	for (uint64_t i = 0; i < entries; i++) {
		if (p + 46 > zip + len || le32(p) != 0x02014b50) {
			say("ipainstall: %s: central directory entry %llu is damaged\n", ipa.UTF8String, i);
			failed = YES;
			break;
		}
		int made_by = le16(p + 4) >> 8, method = le16(p + 10);
		uint64_t csize = le32(p + 20), size = le32(p + 24), local = le32(p + 42);
		unsigned name_len = le16(p + 28), extra_len = le16(p + 30), comment_len = le16(p + 32);
		mode_t mode = made_by == 3 ? le32(p + 38) >> 16 : 0;
		NSString *name = [[NSString alloc] initWithBytes:p + 46 length:name_len encoding:NSUTF8StringEncoding];

		// (the zip64 extra field: the sizes and the offset that did not fit, in this order)
		for (const uint8_t *x = p + 46 + name_len; x + 4 <= p + 46 + name_len + extra_len; x += 4 + le16(x + 2)) {
			if (le16(x) == 1) {
				const uint8_t *v = x + 4;

				if (size == 0xffffffff) {
					size = le64(v), v += 8;
				}
				if (csize == 0xffffffff) {
					csize = le64(v), v += 8;
				}
				if (local == 0xffffffff) {
					local = le64(v);
				}
			}
		}
		p += 46 + name_len + extra_len + comment_len;
		NSArray *parts = name.pathComponents;

		if (name == nil || [parts containsObject:@".."]) {
			continue;
		}
		NSString *out = map(parts);

		if (out == nil) {
			continue;
		}
		if ([name hasSuffix:@"/"]) {
			make_parents([out stringByAppendingString:@"/"].fileSystemRepresentation);
			continue;
		}
		if (local + 30 > len || le32(zip + local) != 0x04034b50) {
			say("ipainstall: %s: no local header\n", name.UTF8String);
			failed = YES;
			break;
		}
		const uint8_t *data = zip + local + 30 + le16(zip + local + 26) + le16(zip + local + 28);

		if (data + csize > zip + len || make_parents(out.fileSystemRepresentation) != 0 ||
		    write_entry(out.fileSystemRepresentation, data, csize, size, method, mode) != 0) {
			say("ipainstall: %s: not written (%s)\n", out.UTF8String, strerror(errno));
			failed = YES;
			break;
		}
		files++;
		bytes += size;
	}
	munmap((void *)zip, len);
	*files_out = files;
	*bytes_out = bytes;
	return !failed;
}

// Payload/NAME.app of the IPA into DEST/NAME.app; the application's directory, or nil
static NSString *
unpack(NSString *ipa, NSString *dest)
{
	__block NSString *app = nil;
	unsigned files = 0;
	uint64_t bytes = 0;
	BOOL ok = unzip_each(ipa, ^NSString *(NSArray<NSString *> *parts) {
		if (parts.count < 2 || ![parts[0] isEqualToString:@"Payload"] || ![parts[1] hasSuffix:@".app"]) {
			return nil;
		}
		if (app == nil) {
			app = [dest stringByAppendingPathComponent:parts[1]];
		}
		return [dest stringByAppendingPathComponent:
		    [NSString pathWithComponents:[parts subarrayWithRange:NSMakeRange(1, parts.count - 1)]]];
	}, &files, &bytes);

	if (!ok) {
		return nil;
	}
	if (app == nil) {
		say("ipainstall: %s: no Payload/NAME.app in it\n", ipa.UTF8String);
		return nil;
	}
	say("ipainstall: unpacked %u files, %llu bytes\n", files, bytes);
	return app;
}

// ---------------------------------------------------------------- the data container

// the applications whose data container was made by this process (a computer's saved state is put back only there)
static NSMutableSet<NSString *> *new_containers;
// the bundle identifier install_ipa_once() last registered (what a pushed IPA was, for the record below)
static NSString *last_installed_id;

// The application's bundle container (MCMAppContainer, what installd installs into), or nil: then the bundle stays in a
// directory of ours as before. Kept across installs of the same application, as on an iPhone.
static NSString *
bundle_container(NSString *bundle_id)
{
	Class mcm = nil;
	NSError *error = nil;
	BOOL existed = NO;

	if (dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW)) {
		mcm = NSClassFromString(@"MCMAppContainer");
	}
	if (mcm == nil) {
		return nil;
	}
	MCMContainer *c = [mcm containerWithIdentifier:bundle_id createIfNecessary:YES existed:&existed error:&error];

	if (c.url == nil) {
		say("ipainstall: containermanagerd made no bundle container: %s\n", error.description.UTF8String);
		return nil;
	}
	say("ipainstall: bundle container %s (containermanagerd, %s)\n", c.url.path.UTF8String, existed ? "kept" : "new");
	return c.url.path;
}

// The application's home: containermanagerd's own when it makes one, else a directory laid out as it would
static NSString *
data_container(NSString *bundle_id)
{
	Class mcm = nil;

	if (dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW)) {
		mcm = NSClassFromString(@"MCMAppDataContainer");
	}
	if (mcm != nil) {
		NSError *error = nil;
		BOOL existed = NO;
		MCMContainer *c = [mcm containerWithIdentifier:bundle_id createIfNecessary:YES existed:&existed error:&error];

		if (c.url != nil) {
			say("ipainstall: data container %s (containermanagerd, %s)\n", c.url.path.UTF8String,
			    existed ? "kept" : "new");
			if (!existed) {
				if (new_containers == nil) {
					new_containers = [NSMutableSet set];
				}
				[new_containers addObject:bundle_id];
			}
			return c.url.path;
		}
		say("ipainstall: containermanagerd made no container: %s\n", error.description.UTF8String);
	}
	NSFileManager *fm = NSFileManager.defaultManager;

	// (one made before for this application: its metadata names it)
	for (NSString *uuid in [fm contentsOfDirectoryAtPath:@DATA error:NULL]) {
		NSString *dir = [@DATA stringByAppendingPathComponent:uuid];
		NSDictionary *meta = [NSDictionary dictionaryWithContentsOfFile:
		    [dir stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"]];

		if ([meta[@"MCMMetadataIdentifier"] isEqualToString:bundle_id]) {
			say("ipainstall: data container %s (kept)\n", dir.UTF8String);
			return dir;
		}
	}
	NSString *uuid = NSUUID.UUID.UUIDString;
	NSString *dir = [@DATA stringByAppendingPathComponent:uuid];

	if (new_containers == nil) {
		new_containers = [NSMutableSet set];
	}
	[new_containers addObject:bundle_id];          /* (a saved state is for these: kept_push, below) */
	for (NSString *sub in @[ @"", @"Documents", @"Library", @"Library/Caches", @"Library/Preferences", @"tmp" ]) {
		NSString *d = [dir stringByAppendingPathComponent:sub];

		[fm createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:NULL];
		chown(d.fileSystemRepresentation, MOBILE, MOBILE);
	}
	[@{ @"MCMMetadataIdentifier": bundle_id, @"MCMMetadataContentClass": @2, @"MCMMetadataUUID": uuid }
	    writeToFile:[dir stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"]
	     atomically:YES];
	say("ipainstall: data container %s (new)\n", dir.UTF8String);
	return dir;
}

// ---------------------------------------------------------------- LaunchServices

static BOOL
register_app(NSString *app)
{
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]];
	NSString *bundle_id = info[@"CFBundleIdentifier"], *exe = info[@"CFBundleExecutable"];

	if (bundle_id == nil || exe == nil) {
		say("ipainstall: %s: no Info.plist with CFBundleIdentifier and CFBundleExecutable\n", app.UTF8String);
		return NO;
	}
	// (a zip made without Unix modes leaves the program not executable)
	chmod([app stringByAppendingPathComponent:exe].fileSystemRepresentation, 0755);

	NSString *home = data_container(bundle_id);
	NSDictionary *app_dict = @{
		@"ApplicationType": @"System",
		@"CFBundleIdentifier": bundle_id,
		@"CodeInfoIdentifier": bundle_id,
		@"CompatibilityState": @0,
		@"Path": app,
		@"Container": home,
		@"IsContainerized": @YES,
		@"EnvironmentVariables": @{
			@"CFFIXED_USER_HOME": home,
			@"HOME": home,
			@"TMPDIR": [home stringByAppendingPathComponent:@"tmp"],
		},
		@"IsDeletable": @NO,
		@"LSInstallType": @1,
	};
	BOOL ok = [[LSApplicationWorkspace defaultWorkspace] registerApplicationDictionary:app_dict];
	LSApplicationProxy *proxy = [LSApplicationProxy applicationProxyForIdentifier:bundle_id];

	say("ipainstall: %s %s (\"%s\"): %s\n", bundle_id.UTF8String,
	    [info[@"CFBundleShortVersionString"] ?: @"?" UTF8String],
	    [info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"] ?: @"?" UTF8String],
	    ok && proxy.bundleURL != nil ? "INSTALLED" : "NOT REGISTERED");
	return ok && proxy.bundleURL != nil;
}

// PATH with every symlink resolved, as the kernel has it (realpath keeps /private: NSString's
// stringByResolvingSymlinksInPath drops it -- one directory, two strings), or PATH if it is not there
static NSString *
real_path(NSString *path)
{
	char buf[PATH_MAX];

	return path != nil && realpath(path.fileSystemRepresentation, buf) != NULL ? @(buf) : path;
}

// the bundle directory of ours that BUNDLE-ID was installed into, if any
static NSString *
our_bundle_dir(NSString *bundle_id)
{
	NSString *path = [LSApplicationProxy applicationProxyForIdentifier:bundle_id].bundleURL.path;

	path = path.stringByResolvingSymlinksInPath;
	if ([path hasPrefix:@BUNDLES "/"] || [path hasPrefix:@"/var/containers/Bundle/Application/"]) {
		return path.stringByDeletingLastPathComponent;
	}
	return nil;
}

// an IPA from the network (https://, or http:// from the computer: this program's Info.plist lets it) into
// /private/var/tmp, its path or nil
static NSString *
download(NSString *url_string)
{
	NSURL *url = [NSURL URLWithString:url_string];
	NSString *path = [@"/private/var/tmp" stringByAppendingPathComponent:
	    [NSString stringWithFormat:@"ipainstall-%@.ipa", NSUUID.UUID.UUIDString]];
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	__block NSError *failure = nil;
	__block long status = 0;
	NSDate *start = NSDate.date;

	if (url == nil) {
		say("ipainstall: %s: not a URL\n", url_string.UTF8String);
		return nil;
	}
	say("ipainstall: downloading %s\n", url_string.UTF8String);
	[[NSURLSession.sharedSession downloadTaskWithURL:url
	    completionHandler:^(NSURL *location, NSURLResponse *response, NSError *error) {
		status = [response isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse *)response).statusCode : 0;
		failure = error;
		if (location != nil && status == 200) {
			[NSFileManager.defaultManager moveItemAtPath:location.path toPath:path error:&failure];
		}
		dispatch_semaphore_signal(done);
	}] resume];
	dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
	if (failure != nil || status != 200) {
		say("ipainstall: download failed: HTTP %ld %s\n", status, failure.localizedDescription.UTF8String ?: "");
		return nil;
	}
	unsigned long long size = [NSFileManager.defaultManager attributesOfItemAtPath:path error:NULL].fileSize;

	say("ipainstall: %.1f MB in %.1f s\n", size / 1e6, -start.timeIntervalSinceNow);
	return path;
}

// ---------------------------------------------------------------- signing (src/adhoc_sign.c)

static NSString *boot_arg(const char *name);

/*
 * What an application expects to find in its signature when it brings no entitlements of its own (an unsigned
 * build): its identifier, its app group group.<main bundle id> (Telegram clients keep everything there and show a
 * white window without it), a keychain group, iCloud's (CloudKit traps -- brk #1 -- in an app that makes a
 * CKContainer without them) and push's. The team is made up; nothing checks it here. (work/wsl/resign-ipa.sh made
 * the same set by hand, 2026-11-15.)
 */
static NSData *
made_entitlements(NSString *bundle_id, NSString *main_id)
{
	NSString *team = @"HAKIOSSIDE";
	NSDictionary *ents = @{
		@"application-identifier": [NSString stringWithFormat:@"%@.%@", team, bundle_id],
		@"com.apple.developer.team-identifier": team,
		@"com.apple.security.application-groups": @[ [@"group." stringByAppendingString:main_id] ],
		@"keychain-access-groups": @[ [NSString stringWithFormat:@"%@.%@", team, main_id] ],
		@"com.apple.developer.icloud-container-identifiers": @[ [@"iCloud." stringByAppendingString:main_id] ],
		@"com.apple.developer.icloud-services": @[ @"CloudKit", @"CloudDocuments" ],
		@"com.apple.developer.icloud-container-environment": @"Production",
		@"com.apple.developer.ubiquity-kvstore-identifier": [NSString stringWithFormat:@"%@.%@", team, main_id],
		@"aps-environment": @"production",
	};

	return [NSPropertyListSerialization dataWithPropertyList:ents format:NSPropertyListXMLFormat_v1_0 options:0
	    error:NULL];
}

/*
 * Every Mach-O of the bundle APP signed ad hoc: first the executables of the application and of its PlugIns/NAME.appex
 * with entitlements (their own signature's when they have one, else made_entitlements()), then every other Mach-O
 * file (frameworks, dylibs, helpers) without. A file that cannot be signed (still encrypted, not arm64) is said and
 * left as it is: the install goes on.
 */
static void
sign_bundle(NSString *app)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	NSString *sign = boot_arg("ipa_sign");

	if ([sign isEqualToString:@"0"]) {
		say("ipainstall: not signed (ipa_sign=0)\n");
		return;
	}
	/*
	 * ipa_sign=keep: a bundle signed on the computer already -- by this same signer, the same walk (work's
	 * wsl/presign-ipa.py, which mkrelease runs on the release's apps\) and marked .hakios-adhoc -- is left as it is:
	 * ~4 s of hashing in the boot's busiest minute (5 IPAs, 11-21). Without the boot-arg it is signed again here, as
	 * before (with the same entitlements: they are its own then).
	 */
	if ([sign isEqualToString:@"keep"] && [fm fileExistsAtPath:[app stringByAppendingPathComponent:@".hakios-adhoc"]]) {
		say("ipainstall: signed on the computer already (.hakios-adhoc; ipa_sign=keep)\n");
		return;
	}
	NSString *main_id = [NSDictionary dictionaryWithContentsOfFile:
	    [app stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleIdentifier"];
	NSMutableArray<NSString *> *bundles = [NSMutableArray arrayWithObject:app];
	NSMutableSet<NSString *> *done = [NSMutableSet set];
	unsigned signed_files = 0, failed = 0;
	const char *how = "none";
	char why[256];
	NSDate *start = NSDate.date;

	if (main_id == nil) {
		return;
	}
	for (NSString *name in [fm contentsOfDirectoryAtPath:[app stringByAppendingPathComponent:@"PlugIns"] error:NULL]) {
		if ([name.pathExtension isEqualToString:@"appex"]) {
			[bundles addObject:[[app stringByAppendingPathComponent:@"PlugIns"] stringByAppendingPathComponent:name]];
		}
	}
	for (NSString *bundle in bundles) {
		NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:
		    [bundle stringByAppendingPathComponent:@"Info.plist"]];
		NSString *bid = info[@"CFBundleIdentifier"], *exe = info[@"CFBundleExecutable"];
		NSString *path = exe ? [bundle stringByAppendingPathComponent:exe] : nil;
		size_t len = 0;
		char *own;
		NSData *ents;

		if (bid == nil || path == nil || !adhoc_is_macho(path.fileSystemRepresentation)) {
			continue;
		}
		own = adhoc_entitlements(path.fileSystemRepresentation, &len);
		ents = own ? [NSData dataWithBytesNoCopy:own length:len freeWhenDone:YES] : made_entitlements(bid, main_id);
		if (bundle == app) {
			how = own ? "its own" : "made";
		}
		if (adhoc_sign(path.fileSystemRepresentation, bid.UTF8String, ents.bytes, ents.length, why, sizeof(why)) == 0) {
			signed_files++;
		} else if (failed++ < 5) {
			say("ipainstall: %s not signed: %s\n", path.lastPathComponent.UTF8String, why);
		}
		[done addObject:path];
	}
	NSDirectoryEnumerator *e = [fm enumeratorAtPath:app];

	for (NSString *rel in e) {
		NSString *path = [app stringByAppendingPathComponent:rel];

		if ([done containsObject:path] || ![e.fileAttributes[NSFileType] isEqualToString:NSFileTypeRegular] ||
		    [e.fileAttributes[NSFileSize] unsignedLongLongValue] < 4096 || !adhoc_is_macho(path.fileSystemRepresentation)) {
			continue;
		}
		@autoreleasepool {
			NSString *ident = rel.lastPathComponent.stringByDeletingPathExtension;

			if (adhoc_sign(path.fileSystemRepresentation, ident.UTF8String, NULL, 0, why, sizeof(why)) == 0) {
				signed_files++;
			} else if (failed++ < 5) {
				say("ipainstall: %s not signed: %s\n", rel.UTF8String, why);
			}
		}
	}
	say("ipainstall: signed %u files in %.1f s (the application's entitlements: %s)%s\n", signed_files,
	    -start.timeIntervalSinceNow, how, failed ? [NSString stringWithFormat:@", %u not", failed].UTF8String : "");
}

// ---------------------------------------------------------------- what an IPA is, before it is installed (2026-12-02)
//
// The owner: "install like TrollStore: say the permissions, the libraries' versions or the architecture -- an arm32
// IPA would be the end of it". inspect_app() looks at every Mach-O of an unpacked bundle (adhoc_inspect): what it is
// built for, whether its code is still encrypted, whether its signature matches it, what it loads, and whether that is
// on this phone (the dyld shared cache, the file system, the bundle's own Frameworks); the main program's entitlements
// and the version of iOS it asks for. It refuses what cannot run at all (no arm64 slice in the main program: armv7
// only, say; code still FairPlay-encrypted) and warns of the rest. Signing is all or nothing: every signature matches
// its binary -- kept as it is (a .tipa's, a developer's) -- or the bundle is signed again ad hoc, all of it.

extern bool _dyld_shared_cache_contains_path(const char *path) __attribute__((weak_import));
#ifndef L
#define L(s) (s)                /* (the report's words: the installer app shows them as they are) */
#endif

static BOOL
library_here(NSString *lib, NSString *app)
{
	if ([lib hasPrefix:@"@"]) {
		/* @rpath/@executable_path/@loader_path: the bundle's own (its Frameworks, its PlugIns' too), by the path's tail */
		NSArray *parts = lib.pathComponents;
		NSString *tail = parts.count >= 3 ? [NSString pathWithComponents:[parts subarrayWithRange:
		    NSMakeRange(parts.count - 2, 2)]] : lib.lastPathComponent;

		for (NSString *rel in [NSFileManager.defaultManager enumeratorAtPath:app]) {
			if ([rel hasSuffix:tail]) {
				return YES;
			}
		}
		return NO;
	}
	if (_dyld_shared_cache_contains_path != NULL && _dyld_shared_cache_contains_path(lib.fileSystemRepresentation)) {
		return YES;
	}
	return access(lib.fileSystemRepresentation, F_OK) == 0;
}

static NSDictionary *
inspect_app(NSString *app)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]];
	NSString *exe = info[@"CFBundleExecutable"], *main = exe ? [app stringByAppendingPathComponent:exe] : nil;
	NSMutableArray *refuse = [NSMutableArray array], *warn = [NSMutableArray array], *missing = [NSMutableArray array];
	NSMutableSet *libs_seen = [NSMutableSet set];
	struct adhoc_report *r = malloc(sizeof(*r));
	unsigned binaries = 0, unsigned_n = 0, mismatched = 0, encrypted = 0, foreign = 0;
	NSString *archs = @"", *minos = @"";
	NSArray *ent_keys = @[];
	NSString *installed = nil;
	int runs = 0;

	if (r == NULL || main == nil) {
		free(r);
		return nil;
	}
	for (NSString *rel in [fm enumeratorAtPath:app]) {
		NSString *path = [app stringByAppendingPathComponent:rel];
		NSDictionary *attrs = [fm attributesOfItemAtPath:path error:NULL];
		BOOL is_main = [path isEqualToString:main];

		if (![attrs[NSFileType] isEqualToString:NSFileTypeRegular] || [attrs[NSFileSize] unsignedLongLongValue] < 4096 ||
		    !adhoc_is_macho(path.fileSystemRepresentation) || adhoc_inspect(path.fileSystemRepresentation, r) != 0) {
			continue;
		}
		binaries++;
		if (is_main) {
			archs = @(r->archs), minos = @(r->minos), runs = r->runs;
		}
		if (r->runs != 1) {
			if (!is_main) {
				foreign++;
				[warn addObject:[NSString stringWithFormat:@"%@: built for %s only", rel, r->archs]];
			}
			continue;
		}
		if (r->encrypted) {
			encrypted++;
		}
		if (r->signature == 0) {
			unsigned_n++;
		} else if (r->signature != 1) {
			mismatched++;
		}
		for (int i = 0; i < r->nlibs; i++) {
			NSString *lib = @(r->libs[i]);

			if ([libs_seen containsObject:lib]) {
				continue;
			}
			[libs_seen addObject:lib];
			if (!library_here(lib, app)) {
				[missing addObject:r->libs_weak[i] ? [lib stringByAppendingString:@" (weak)"] : lib];
			}
		}
	}
	free(r);
	if (runs == 0) {
		[refuse addObject:[NSString stringWithFormat:L(@"Built for %@ only: this phone runs 64-bit (arm64) code"),
		    archs.length ? archs : @"?"]];
	} else if (runs == 2) {
		[warn addObject:L(@"arm64e only: this phone has no pointer authentication, it may not start")];
	}
	if (encrypted > 0) {
		[refuse addObject:[NSString stringWithFormat:L(@"%u binaries are still encrypted (App Store): decrypt the IPA first"),
		    encrypted]];
	}
	NSString *ask = info[@"MinimumOSVersion"] ?: minos;

	if (ask.length && [ask compare:@"16.5" options:NSNumericSearch] == NSOrderedDescending) {
		[warn addObject:[NSString stringWithFormat:L(@"Asks for iOS %@ (this is 16.5): it may not run"), ask]];
	}
	for (NSString *lib in missing) {
		if (![lib hasSuffix:@" (weak)"]) {
			[warn addObject:[NSString stringWithFormat:L(@"Not on this phone: %@"), lib]];
		}
	}
	{
		size_t len = 0;
		char *xml = adhoc_entitlements(main.fileSystemRepresentation, &len);

		if (xml != NULL) {
			NSDictionary *e = [NSPropertyListSerialization propertyListWithData:[NSData dataWithBytesNoCopy:xml length:len
			    freeWhenDone:YES] options:0 format:NULL error:NULL];

			if ([e isKindOfClass:NSDictionary.class]) {
				ent_keys = [e.allKeys sortedArrayUsingSelector:@selector(compare:)];
			}
		}
	}
	if (info[@"CFBundleIdentifier"] != nil) {
		LSApplicationProxy *p = [LSApplicationProxy applicationProxyForIdentifier:info[@"CFBundleIdentifier"]];

		if (p.bundleURL != nil) {
			installed = [NSDictionary dictionaryWithContentsOfFile:[p.bundleURL.path
			    stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleShortVersionString"] ?: @"?";
		}
	}
	(void)foreign;
	return @{
		@"Name": info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"] ?: exe,
		@"BundleID": info[@"CFBundleIdentifier"] ?: @"?",
		@"Version": info[@"CFBundleShortVersionString"] ?: info[@"CFBundleVersion"] ?: @"?",
		@"MinimumOS": ask.length ? ask : @"?",
		@"Archs": archs.length ? archs : @"?",
		@"Binaries": @(binaries),
		@"NeedsSigning": @(unsigned_n + mismatched > 0),
		@"Signing": unsigned_n + mismatched == 0 ? [NSString stringWithFormat:L(@"All %u signatures match: kept"), binaries] :
		    [NSString stringWithFormat:L(@"Signed again ad hoc (%u unsigned, %u not matching their binary)"), unsigned_n, mismatched],
		@"Entitlements": ent_keys,
		@"MissingLibraries": missing,
		@"Refuse": refuse,
		@"Warnings": warn,
		@"Installed": installed ?: @"",
	};
}

/* the report of an IPA (a file or a URL, which is fetched and kept for the install: Report's File) */
static NSDictionary *
inspect_ipa(NSString *ipa)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	NSString *file = ipa, *dir = [@"/private/var/tmp/hakios-unpack" stringByAppendingPathComponent:
	    [@"inspect-" stringByAppendingString:NSUUID.UUID.UUIDString]];
	NSDictionary *report = nil;
	NSString *app;

	if ([ipa hasPrefix:@"https://"] || [ipa hasPrefix:@"http://"]) {
		file = download(ipa);
		if (file == nil) {
			return nil;
		}
	}
	[fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
	if ((app = unpack(file, dir)) != nil) {
		NSMutableDictionary *m = [inspect_app(app) mutableCopy];

		m[@"File"] = file;
		report = m;
		say("ipainstall: %s %s: %s; built for %s; %u binaries; %s%s\n", [m[@"BundleID"] UTF8String],
		    [m[@"Version"] UTF8String], [m[@"Refuse"] count] ? "WILL NOT RUN" : "can be installed", [m[@"Archs"] UTF8String],
		    [m[@"Binaries"] unsignedIntValue], [m[@"Signing"] UTF8String],
		    [m[@"Warnings"] count] ? [NSString stringWithFormat:@"; %lu warning(s)", (unsigned long)[m[@"Warnings"] count]].UTF8String : "");
	}
	[fm removeItemAtPath:dir error:NULL];
	if (report == nil && file != ipa) {
		[fm removeItemAtPath:file error:NULL];   /* (fetched, and not an app: nothing will install it) */
	}
	return report;
}

/* a file download() made: only those are removed for a request (the spool is the mobile user's) */
static BOOL
is_download(NSString *path)
{
	return [path.stringByDeletingLastPathComponent isEqualToString:@"/private/var/tmp"] &&
	    [path.lastPathComponent hasPrefix:@"ipainstall-"] && [path.pathExtension isEqualToString:@"ipa"];
}

static BOOL install_force;      /* the request said Force: install what the report refuses (it was shown) */

static BOOL
install_ipa_once(NSString *ipa)
{
	NSFileManager *fm = NSFileManager.defaultManager;

	if ([ipa hasPrefix:@"https://"] || [ipa hasPrefix:@"http://"]) {
		NSString *file = download(ipa);
		BOOL ok = file != nil && install_ipa_once(file);

		if (file != nil) {
			[fm removeItemAtPath:file error:NULL];
		}
		return ok;
	}
	/*
	 * Unpacked outside Bundle/Application (12-02, run 124713): containermanagerd removes from there what is not one of
	 * its containers -- a directory of ours in the middle of an install too, as soon as it made the first bundle
	 * container of the session. /private/var/tmp is the same volume, so moving the bundle on is a rename.
	 */
	NSString *dir = [@"/private/var/tmp/hakios-unpack" stringByAppendingPathComponent:NSUUID.UUID.UUIDString];

	[fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
	NSString *app = unpack(ipa, dir);

	if (app == nil) {
		[fm removeItemAtPath:dir error:NULL];
		return NO;
	}
	NSString *bundle_id = [NSDictionary dictionaryWithContentsOfFile:
	    [app stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleIdentifier"];
	NSDictionary *report = inspect_app(app);

	/* (12-02) what cannot run is not installed (unless the request said Force after its report was shown) */
	if (report != nil && [report[@"Refuse"] count] > 0) {
		for (NSString *why in report[@"Refuse"]) {
			say("ipainstall: %s: %s\n", bundle_id.UTF8String ?: "?", why.UTF8String);
		}
		if (!install_force) {
			say("ipainstall: not installed\n");
			[fm removeItemAtPath:dir error:NULL];
			return NO;
		}
	}
	for (NSString *why in report[@"Warnings"]) {
		say("ipainstall: warning: %s\n", why.UTF8String);
	}
	NSString *old = bundle_id ? our_bundle_dir(bundle_id) : nil;
	NSString *home = bundle_id ? bundle_container(bundle_id) : nil;

	/*
	 * (2026-12-02) Into containermanagerd's bundle container for it, the one iOS's own installs use: a directory
	 * made here with mkdir is not one of its containers, and on the kept data volume (var_hfs=) every such bundle
	 * was gone at the next boot -- the data containers, which are containermanagerd's, stayed (runs 123254, 123841).
	 * The earlier .app in that container goes first; the unpacked one is moved in (the same volume: a rename).
	 */
	if (home != nil) {
		NSError *error = nil;
		NSString *dest = [home stringByAppendingPathComponent:app.lastPathComponent];

		for (NSString *n in [fm contentsOfDirectoryAtPath:home error:NULL]) {
			if ([n.pathExtension isEqualToString:@"app"]) {
				[fm removeItemAtPath:[home stringByAppendingPathComponent:n] error:NULL];
			}
		}
		if ([fm moveItemAtPath:app toPath:dest error:&error]) {
			[fm removeItemAtPath:dir error:NULL];
			app = dest;
			dir = home;
		} else {
			say("ipainstall: into the bundle container %s: %s\n", home.UTF8String, error.localizedDescription.UTF8String);
			home = nil;
		}
	}
	if (home == nil) {
		/* the way before containers: a directory of ours in Bundle/Application (kept only by a memory filesystem) */
		NSString *plain = [@BUNDLES stringByAppendingPathComponent:dir.lastPathComponent];
		NSError *error = nil;

		[fm createDirectoryAtPath:@BUNDLES withIntermediateDirectories:YES attributes:nil error:NULL];
		if ([fm moveItemAtPath:dir toPath:plain error:&error]) {
			app = [plain stringByAppendingPathComponent:app.lastPathComponent];
			dir = plain;
		} else {
			say("ipainstall: to %s: %s\n", plain.UTF8String, error.localizedDescription.UTF8String);
			[fm removeItemAtPath:dir error:NULL];
			return NO;
		}
	}
	/* (12-02) signed again only if one of its signatures is missing or does not match (ipa_sign=all: always, as before) */
	if (report == nil || [report[@"NeedsSigning"] boolValue] || [boot_arg("ipa_sign") isEqualToString:@"all"]) {
		sign_bundle(app);
	} else {
		say("ipainstall: %s\n", [report[@"Signing"] UTF8String]);
	}
	if (!register_app(app)) {
		/* (in containermanagerd's container only the bundle goes; the container is its to keep or not) */
		[fm removeItemAtPath:(home != nil ? app : dir) error:NULL];
		return NO;
	}
	last_installed_id = bundle_id;
	/* (12-05, battery run 113330: `old` "/var/containers/..." and `dir` "/private/var/containers/..." were the
	   same container, and the new install went with "the earlier copy") real paths compared; the container just
	   installed into is never removed */
	if (old != nil && [fm fileExistsAtPath:old] && ![real_path(old) isEqualToString:real_path(dir)] &&
	    (home == nil || ![real_path(old) isEqualToString:real_path(home)])) {
		[fm removeItemAtPath:old error:NULL];
		say("ipainstall: the earlier copy removed (%s)\n", old.UTF8String);
	}
	return YES;
}

/*
 * An install that fails is tried once more, 5 s later (a download with it): The Sims failed twice at boot on a short
 * write ("inflate -1", 2026-11-01 20:29 and 20:39 -- the data volume briefly out of pages while everything else
 * started), then installed at the next three boots. A file that is not an IPA at all fails twice, said twice.
 */
static BOOL
install_ipa(NSString *ipa)
{
	if (install_ipa_once(ipa)) {
		return YES;
	}
	say("ipainstall: %s did not install: once more in 5 s\n", ipa.lastPathComponent.UTF8String);
	sleep(5);
	if (install_ipa_once(ipa)) {
		say("ipainstall: %s installed at the second try\n", ipa.lastPathComponent.UTF8String);
		return YES;
	}
	return NO;
}

static BOOL
uninstall(NSString *bundle_id)
{
	LSApplicationProxy *proxy = [LSApplicationProxy applicationProxyForIdentifier:bundle_id];
	NSString *dir = our_bundle_dir(bundle_id);
	BOOL ok = proxy.bundleURL != nil && ![proxy.bundleURL.path hasPrefix:@"/Applications/"] &&
	    [[LSApplicationWorkspace defaultWorkspace] unregisterApplication:proxy.bundleURL];

	if (ok && dir != nil) {
		[NSFileManager.defaultManager removeItemAtPath:dir error:NULL];
	}
	say("ipainstall: uninstall %s: %s\n", bundle_id.UTF8String, ok ? "done" : "FAILED");
	return ok;
}

// the applications that are not the image's own: {BundleID, Name, Version, Path}
static NSArray *
installed(void)
{
	NSMutableArray *list = [NSMutableArray array];

	for (LSApplicationProxy *app in [[LSApplicationWorkspace defaultWorkspace] allInstalledApplications]) {
		NSString *path = app.bundleURL.path;

		if (path != nil && ![path hasPrefix:@"/Applications/"] && ![path hasPrefix:@"/System/"]) {
			[list addObject:@{
				@"BundleID": app.applicationIdentifier ?: @"",
				@"Name": app.localizedName ?: app.applicationIdentifier ?: @"",
				@"Version": app.shortVersionString ?: @"",
				@"Path": path,
			}];
		}
	}
	[list sortUsingDescriptors:@[ [NSSortDescriptor sortDescriptorWithKey:@"Name" ascending:YES] ]];
	return list;
}

static int
install_dir(NSString *dir)
{
	int failed = 0, done = 0;

	for (NSString *name in [[NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:NULL]
	    sortedArrayUsingSelector:@selector(compare:)]) {
		NSString *path = [dir stringByAppendingPathComponent:name];

		if ([name.pathExtension isEqualToString:@"ipa"]) {
			install_ipa(path) ? done++ : failed++;
		} else if ([name.pathExtension isEqualToString:@"app"]) {
			register_app(path) ? done++ : failed++;
		}
	}
	say("ipainstall: %s: %d installed, %d failed\n", dir.UTF8String, done, failed);
	return failed;
}

// ---------------------------------------------------------------- an application's state

// the application's processes (its extensions too: everything run from its bundle) stopped; how many
static int
kill_app(NSString *bundle_id)
{
	NSString *bundle = [LSApplicationProxy applicationProxyForIdentifier:bundle_id].bundleURL.path;
	int n = proc_listallpids(NULL, 0), killed = 0;

	if (bundle == nil || n <= 0) {
		return 0;
	}
	bundle = [bundle.stringByResolvingSymlinksInPath stringByAppendingString:@"/"];
	pid_t *pids = calloc((size_t)n + 64, sizeof(pid_t));

	n = proc_listallpids(pids, (int)(((size_t)n + 64) * sizeof(pid_t)));
	for (int i = 0; i < n; i++) {
		char path[4 * PATH_MAX];

		if (pids[i] > 0 && proc_pidpath(pids[i], path, sizeof(path)) > 0 &&
		    [@(path).stringByResolvingSymlinksInPath hasPrefix:bundle] && kill(pids[i], SIGKILL) == 0) {
			killed++;
		}
	}
	free(pids);
	if (killed > 0) {
		usleep(500 * 1000);     /* (gone, its files closed) */
		say("ipainstall: %s: %d process%s stopped\n", bundle_id.UTF8String, killed, killed == 1 ? "" : "es");
	}
	return killed;
}

// containermanagerd's app group container GROUP-ID (made if need be: the application gets this one when it asks)
static NSString *
group_container(NSString *group_id)
{
	Class mcm = nil;

	if (dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW)) {
		mcm = NSClassFromString(@"MCMSharedDataContainer");
	}
	if (mcm != nil) {
		NSError *error = nil;
		BOOL existed = NO;
		MCMContainer *c = [mcm containerWithIdentifier:group_id createIfNecessary:YES existed:&existed error:&error];

		if (c.url != nil) {
			return c.url.path;
		}
		say("ipainstall: containermanagerd made no container %s: %s\n", group_id.UTF8String,
		    error.description.UTF8String);
	}
	for (NSString *uuid in [NSFileManager.defaultManager contentsOfDirectoryAtPath:@GROUPS error:NULL]) {
		NSString *dir = [@GROUPS stringByAppendingPathComponent:uuid];
		NSDictionary *meta = [NSDictionary dictionaryWithContentsOfFile:
		    [dir stringByAppendingPathComponent:@CONTAINER_META]];

		if ([meta[@"MCMMetadataIdentifier"] isEqualToString:group_id]) {
			return dir;
		}
	}
	return nil;
}

// The application's app groups: its signature's entitlements (com.apple.security.application-groups, the plist in
// the executable's code signature), else every group container named after it
static NSArray<NSString *> *
app_groups(NSString *bundle_id)
{
	NSString *bundle = [LSApplicationProxy applicationProxyForIdentifier:bundle_id].bundleURL.path;
	NSString *exe = [NSDictionary dictionaryWithContentsOfFile:
	    [bundle stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleExecutable"];
	NSData *bin = exe ? [NSData dataWithContentsOfFile:[bundle stringByAppendingPathComponent:exe]
	    options:NSDataReadingMappedIfSafe error:NULL] : nil;
	NSData *key = [@"<key>com.apple.security.application-groups</key>" dataUsingEncoding:NSUTF8StringEncoding];
	NSRange at = bin ? [bin rangeOfData:key options:0 range:NSMakeRange(0, bin.length)] : NSMakeRange(NSNotFound, 0);

	if (at.location != NSNotFound) {
		NSData *open = [@"<?xml" dataUsingEncoding:NSUTF8StringEncoding];
		NSData *close = [@"</plist>" dataUsingEncoding:NSUTF8StringEncoding];
		NSRange start = [bin rangeOfData:open options:NSDataSearchBackwards range:NSMakeRange(0, at.location)];
		NSRange end = [bin rangeOfData:close options:0 range:NSMakeRange(at.location, bin.length - at.location)];

		if (start.location != NSNotFound && end.location != NSNotFound) {
			NSData *xml = [bin subdataWithRange:NSMakeRange(start.location, NSMaxRange(end) - start.location)];
			NSDictionary *ents = [NSPropertyListSerialization propertyListWithData:xml options:0 format:NULL error:NULL];
			NSArray *groups = [ents isKindOfClass:NSDictionary.class] ? ents[@"com.apple.security.application-groups"] : nil;

			if ([groups isKindOfClass:NSArray.class]) {
				return groups;
			}
		}
	}
	NSMutableArray *groups = [NSMutableArray array];

	for (NSString *uuid in [NSFileManager.defaultManager contentsOfDirectoryAtPath:@GROUPS error:NULL]) {
		NSString *gid = [NSDictionary dictionaryWithContentsOfFile:[[@GROUPS stringByAppendingPathComponent:uuid]
		    stringByAppendingPathComponent:@CONTAINER_META]][@"MCMMetadataIdentifier"];

		if ([gid hasPrefix:@"group."] && [gid containsString:bundle_id]) {
			[groups addObject:gid];
		}
	}
	return groups;
}

// everything in a container but containermanagerd's metadata file, removed
static void
empty_container(NSString *dir)
{
	NSFileManager *fm = NSFileManager.defaultManager;

	for (NSString *name in [fm contentsOfDirectoryAtPath:dir error:NULL]) {
		if (![name isEqualToString:@CONTAINER_META]) {
			[fm removeItemAtPath:[dir stringByAppendingPathComponent:name] error:NULL];
		}
	}
}

// a container's files the application's own again (unpacked by root)
static void
give_to_mobile(NSString *dir)
{
	lchown(dir.fileSystemRepresentation, MOBILE, MOBILE);
	for (NSString *rel in [NSFileManager.defaultManager enumeratorAtPath:dir]) {
		lchown([dir stringByAppendingPathComponent:rel].fileSystemRepresentation, MOBILE, MOBILE);
	}
}

// The state saved before (ipainstall -S, SAVE) back in place of what the application has: its data container's
// files, and those of each app group container in the zip. The application is stopped first.
static BOOL
restore_state(NSString *bundle_id, NSString *zip)
{
	if ([LSApplicationProxy applicationProxyForIdentifier:bundle_id].bundleURL == nil) {
		say("ipainstall: %s is not installed: its state stays where it is\n", bundle_id.UTF8String);
		return NO;
	}
	kill_app(bundle_id);
	NSMutableDictionary<NSString *, NSString *> *roots = [NSMutableDictionary dictionary];
	unsigned files = 0;
	uint64_t bytes = 0;
	BOOL ok = unzip_each(zip, ^NSString *(NSArray<NSString *> *parts) {
		NSString *key = nil;
		NSUInteger skip = 0;

		if (parts.count >= 2 && [parts[0] isEqualToString:@"data"]) {
			key = @"data", skip = 1;
		} else if (parts.count >= 3 && [parts[0] isEqualToString:@"group"] && [parts[1] hasPrefix:@"group."]) {
			key = parts[1], skip = 2;
		} else {
			return nil;
		}
		NSString *root = roots[key];

		if (root == nil) {          /* (the first of its files: the container, emptied) */
			root = ([key isEqualToString:@"data"] ? data_container(bundle_id) : group_container(key)) ?: @"";
			if (root.length > 0) {
				empty_container(root);
			}
			roots[key] = root;
		}
		if (root.length == 0 || [parts.lastObject isEqualToString:@CONTAINER_META]) {
			return nil;
		}
		return [root stringByAppendingPathComponent:
		    [NSString pathWithComponents:[parts subarrayWithRange:NSMakeRange(skip, parts.count - skip)]]];
	}, &files, &bytes);

	// (what a data container always has, the saved state or not: tmp/ is the application's TMPDIR)
	for (NSString *sub in @[ @"Documents", @"Library", @"Library/Caches", @"Library/Preferences", @"tmp" ]) {
		if (roots[@"data"].length > 0) {
			[NSFileManager.defaultManager createDirectoryAtPath:[roots[@"data"] stringByAppendingPathComponent:sub]
			    withIntermediateDirectories:YES attributes:nil error:NULL];
		}
	}
	for (NSString *key in roots) {
		if (roots[key].length > 0) {
			give_to_mobile(roots[key]);
		}
	}
	say("ipainstall: %s: state put back (%s): %u files, %.1f MB -- %s\n", bundle_id.UTF8String,
	    [[roots.allKeys sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@", "].UTF8String,
	    files, bytes / 1e6, ok ? "done" : "FAILED");
	return ok;
}

// ---- a zip file, written as it goes (each file deflated when that makes it smaller -- a messenger's database to a
// quarter, owner 11-15: "之后也压缩吧" -- else stored; sizes and offsets below 4 GB)

static void
put16(NSMutableData *d, uint16_t v)
{
	uint8_t b[2] = { v & 0xff, v >> 8 };

	[d appendBytes:b length:2];
}

static void
put32(NSMutableData *d, uint32_t v)
{
	put16(d, v & 0xffff);
	put16(d, v >> 16);
}

static BOOL
zip_add(int fd, uint64_t *at, NSMutableData *cd, unsigned *count, NSString *name, NSData *data)
{
	NSData *n = [name dataUsingEncoding:NSUTF8StringEncoding];
	uint32_t crc = (uint32_t)crc32(0, data.bytes, (uInt)data.length);
	NSMutableData *h = [NSMutableData data];
	NSData *body = data;
	uint16_t method = 0;

	if (data.length > 64 && data.length < 0xffffffffULL) {
		z_stream z = { 0 };

		if (deflateInit2(&z, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
			NSMutableData *packed = [NSMutableData dataWithLength:deflateBound(&z, (uLong)data.length)];

			z.next_in = (Bytef *)data.bytes, z.avail_in = (uInt)data.length;
			z.next_out = packed.mutableBytes, z.avail_out = (uInt)packed.length;
			if (deflate(&z, Z_FINISH) == Z_STREAM_END && z.total_out < data.length) {
				packed.length = z.total_out;
				body = packed, method = 8;
			}
			deflateEnd(&z);
		}
	}
	if (*at + 30 + n.length + body.length >= 0xffffffffULL) {
		say("ipainstall: the state is 4 GB or more: not saved\n");
		return NO;
	}
	put32(h, 0x04034b50), put16(h, 20), put16(h, 0x0800), put16(h, method), put16(h, 0), put16(h, 0x21);
	put32(h, crc), put32(h, (uint32_t)body.length), put32(h, (uint32_t)data.length);
	put16(h, (uint16_t)n.length), put16(h, 0);
	[h appendData:n];
	if (write(fd, h.bytes, h.length) != (ssize_t)h.length ||
	    (body.length > 0 && write(fd, body.bytes, body.length) != (ssize_t)body.length)) {
		say("ipainstall: writing the state: %s\n", strerror(errno));
		return NO;
	}
	put32(cd, 0x02014b50), put16(cd, 3 << 8 | 20), put16(cd, 20), put16(cd, 0x0800), put16(cd, method);
	put16(cd, 0), put16(cd, 0x21), put32(cd, crc), put32(cd, (uint32_t)body.length);
	put32(cd, (uint32_t)data.length), put16(cd, (uint16_t)n.length), put16(cd, 0), put16(cd, 0), put16(cd, 0);
	put16(cd, 0), put32(cd, (uint32_t)(S_IFREG | 0644) << 16), put32(cd, (uint32_t)*at);
	[cd appendData:n];
	*at += h.length + body.length;
	(*count)++;
	return YES;
}

static NSString *boot_arg(const char *name);

/*
 * (2026-12-07, issue #5) The newest BOOTS boots' console logs, as logsave keeps them -- /private/var/log/hakios/
 * console-YYYYMMDD-HHMMSS.log, its segments (-pNNN) and their .gz -- into the zip file OUT: the whole console, kernel
 * and programs, where the log the loader brings back keeps the first 256 KB and the last 1 MB of a run. logsave writes
 * them on the kept data volume only (a keep-data boot with its logs kept); elsewhere there are none and this says so.
 * A .part (a .gz being made) is left out; the live file is read as it stands.
 */
static BOOL
save_logs(NSString *out, unsigned boots)
{
	NSString *dir = @"/private/var/log/hakios";
	NSArray<NSString *> *names = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:NULL]
	    sortedArrayUsingSelector:@selector(compare:)];
	NSMutableOrderedSet<NSString *> *stamps = [NSMutableOrderedSet orderedSet];
	NSMutableArray<NSString *> *files = [NSMutableArray array];

	for (NSString *n in names) {
		if ([n hasPrefix:@"console-"] && n.length >= 8 + 15 && ![n hasSuffix:@".part"]) {
			[stamps addObject:[n substringWithRange:NSMakeRange(8, 15)]];       /* YYYYMMDD-HHMMSS: one boot */
		}
	}
	if (stamps.count == 0) {
		say("ipainstall: no console logs in %s: logsave keeps them on the kept data volume only -- a keep-data "
		    "boot with its logs kept (start-keep-data.bat -KeepLogs, ./start.sh --keep-data --keep-logs)\n", dir.UTF8String);
		return NO;
	}
	NSArray<NSString *> *want = stamps.array;
	if (boots > 0 && want.count > boots) {
		want = [want subarrayWithRange:NSMakeRange(want.count - boots, boots)];
	}
	for (NSString *n in names) {
		for (NSString *s in want) {
			if ([n hasPrefix:[@"console-" stringByAppendingString:s]] && ![n hasSuffix:@".part"]) {
				[files addObject:n];
			}
		}
	}
	int fd = open(out.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	NSMutableData *cd = [NSMutableData data];
	uint64_t at = 0, bytes = 0;
	unsigned count = 0;
	BOOL ok = fd >= 0;

	for (NSString *n in files) {
		if (!ok) {
			break;
		}
		@autoreleasepool {
			NSData *data = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:n]
			    options:NSDataReadingMappedIfSafe error:NULL];

			ok = data != nil && zip_add(fd, &at, cd, &count, n, data);
			bytes += data.length;
		}
	}
	if (ok) {
		NSMutableData *end = [NSMutableData data];

		put32(end, 0x06054b50), put16(end, 0), put16(end, 0), put16(end, (uint16_t)MIN(count, 0xffffu));
		put16(end, (uint16_t)MIN(count, 0xffffu)), put32(end, (uint32_t)cd.length), put32(end, (uint32_t)at);
		put16(end, 0);
		ok = count < 0xffff && write(fd, cd.bytes, cd.length) == (ssize_t)cd.length &&
		    write(fd, end.bytes, end.length) == (ssize_t)end.length;
	}
	if (fd >= 0) {
		close(fd);
	}
	say("ipainstall: console logs of %lu boot(s) (%s): %u files, %.1f MB -- %s\n", (unsigned long)want.count,
	    [want componentsJoinedByString:@", "].UTF8String, count, bytes / 1e6, ok ? "done" : "FAILED");
	if (!ok) {
		unlink(out.fileSystemRepresentation);
	}
	return ok;
}

/*
 * The application's state into the zip file OUT: data/... (its data container) and group/<GROUP-ID>/... (each of its
 * app group containers), regular files only, none whose name in the zip has one of SKIP in it (caches: they come
 * back by themselves) -- and never data/Library/Caches/, data/Library/SplashBoard/ (the screenshots of its last
 * screen), data/tmp/. The application is stopped first: a database copied while it is written is torn.
 *
 * (11-22, WEEK-1121 E5) Boot-arg state_shaders=1: data/Library/Caches/hakios-mesa/ goes into the zip after all -- the
 * GPU's compiled shaders and the Metal translations (alioth_metal.m / gl_osmesa.c set MESA_SHADER_CACHE_DIR there),
 * which the RAM-booted data volume loses at every boot: Flutter's first launch made its pipelines in 150 ms against
 * 47-55 warm, first draws up to 42 ms. Put back with the rest of the state, they are found at the next launch; a new
 * build of the driver keys them differently (and the translations' directory carries the library's time), so stale
 * ones are only unused. Without it, the old way.
 */
static BOOL
save_state(NSString *bundle_id, NSString *out, NSArray<NSString *> *skip)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	BOOL shaders = ![boot_arg("state_shaders") isEqualToString:@"0"];   /* (2026-11-26, 精简) on unless =0 */

	if ([LSApplicationProxy applicationProxyForIdentifier:bundle_id].bundleURL == nil) {
		say("ipainstall: %s is not installed\n", bundle_id.UTF8String);
		return NO;
	}
	kill_app(bundle_id);
	NSMutableArray *never = [@[ @"data/Library/Caches/", @"data/Library/SplashBoard/", @"data/tmp/" ] mutableCopy];

	[never addObjectsFromArray:skip ?: @[]];
	NSMutableArray *roots = [NSMutableArray arrayWithObject:@[ @"data", data_container(bundle_id) ]];

	for (NSString *gid in app_groups(bundle_id)) {
		NSString *dir = group_container(gid);

		if (dir != nil) {
			[roots addObject:@[ [@"group/" stringByAppendingString:gid], dir ]];
		}
	}
	int fd = open(out.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	NSMutableData *cd = [NSMutableData data];
	uint64_t at = 0, bytes = 0;
	unsigned count = 0, left_out = 0;
	BOOL ok = fd >= 0;

	for (NSArray *r in roots) {
		NSString *label = r[0], *dir = r[1];
		NSDirectoryEnumerator *e = [fm enumeratorAtPath:dir];

		for (NSString *rel in e) {
			NSString *name = [NSString stringWithFormat:@"%@/%@", label, rel];
			BOOL skipped = [rel isEqualToString:@CONTAINER_META];

			if (!ok) {
				break;
			}
			if (![e.fileAttributes[NSFileType] isEqualToString:NSFileTypeRegular]) {
				continue;
			}
			for (NSString *s in never) {
				skipped = skipped || ([name containsString:s] &&
				    !(shaders && [name hasPrefix:@"data/Library/Caches/hakios-mesa/"]));
			}
			if (skipped) {
				left_out++;
				continue;
			}
			@autoreleasepool {
				NSData *data = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:rel]
				    options:NSDataReadingMappedIfSafe error:NULL];

				ok = data != nil && zip_add(fd, &at, cd, &count, name, data);
				bytes += data.length;
			}
		}
	}
	if (ok) {
		NSMutableData *end = [NSMutableData data];

		put32(end, 0x06054b50), put16(end, 0), put16(end, 0), put16(end, (uint16_t)MIN(count, 0xffffu));
		put16(end, (uint16_t)MIN(count, 0xffffu)), put32(end, (uint32_t)cd.length), put32(end, (uint32_t)at);
		put16(end, 0);
		ok = count < 0xffff && write(fd, cd.bytes, cd.length) == (ssize_t)cd.length &&
		    write(fd, end.bytes, end.length) == (ssize_t)end.length;
	}
	if (fd >= 0) {
		close(fd);
	}
	NSMutableArray *labels = [NSMutableArray array];

	for (NSArray *r in roots) {
		[labels addObject:r[0]];
	}
	say("ipainstall: %s: state saved (%s): %u files, %.1f MB, %u left out -- %s\n", bundle_id.UTF8String,
	    [labels componentsJoinedByString:@", "].UTF8String, count, bytes / 1e6, left_out, ok ? "done" : "FAILED");
	if (!ok) {
		unlink(out.fileSystemRepresentation);
	}
	return ok;
}

// ---------------------------------------------------------------- the service

static void
wait_for_launchservices(void)
{
	int waited = 0;

	// (at boot: not before LaunchServices has the image's own applications, its first scan of /Applications,
	// which would otherwise come after us)
	while ([LSApplicationProxy applicationProxyForIdentifier:@"com.apple.Preferences"].bundleURL == nil &&
	    waited < 300) {
		sleep(1);
		waited++;
	}
	say("ipainstall: LaunchServices ready after %d s\n", waited);
}

// the value of NAME= among the kernel's boot arguments
static NSString *
boot_arg(const char *name)
{
	char args[2048] = "";
	size_t len = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return nil;
	}
	for (NSString *arg in [@(args) componentsSeparatedByString:@" "]) {
		NSString *prefix = [NSString stringWithFormat:@"%s=", name];

		if ([arg hasPrefix:prefix]) {
			return [arg substringFromIndex:prefix.length];
		}
	}
	return nil;
}

static void
write_plist(id object, NSString *path)
{
	NSData *data = [NSPropertyListSerialization dataWithPropertyList:object format:NSPropertyListXMLFormat_v1_0
	    options:0 error:NULL];

	[data writeToFile:path atomically:YES];
	chmod(path.fileSystemRepresentation, 0644);
}

// one installation at a time, whoever asks (the application's spool, the computer); and where the list goes
static pthread_mutex_t work_lock = PTHREAD_MUTEX_INITIALIZER;
static NSString *installed_list;

// ---------------------------------------------------------------- IPAs from the computer
//
// boot-arg apps_token=HEX (start.ps1 makes one for every boot and puts it on the kernel's command line): the
// release's apps\ folder, pushed by the computer, which finds the phone on its network by this port. The
// computer only connects out, so its firewall has nothing to let in (serving the folder from the computer
// instead waited on a Windows Firewall question nobody was there to answer). One connection at a time:
//   phone: "hakios-apps 1"
//   computer: "TOKEN HEX"                       phone: "OK", or "NO" and it closes
//   computer: "FILE SIZE NAME", SIZE bytes      phone: what ipainstall says, a line "| ..." each, then "DONE 1|0"
//   computer: "STATE SIZE BUNDLE-ID", SIZE bytes (a zip: data/..., group/<GROUP-ID>/...)    phone: the same -- the
//             application's saved state put back (after its FILE: the application is there already)
//   computer: "SAVE BUNDLE-ID [SKIP ...]"       phone: "| ..." lines, then "ZIP SIZE" and SIZE bytes, or "DONE 0"
//             (SKIP: pieces of names in the zip to leave out -- a messenger's media cache, say: /postbox/media/)
//   computer: "LOGS [N]"                        phone: "| ..." lines, then "ZIP SIZE" and SIZE bytes (the newest N
//             boots' console logs logsave kept, default 2; fetch-phone-log.ps1 / .sh), or "DONE 0" (none here)
//   computer: "END"
#define APPS_PORT 48620
static NSString *apps_token;

static BOOL
read_line(int fd, char *buf, size_t max)
{
	size_t n = 0;

	while (n + 1 < max) {
		char c;

		if (read(fd, &c, 1) != 1) {
			return NO;
		}
		if (c == '\n') {
			break;
		}
		buf[n++] = c;
	}
	buf[n] = 0;
	if (n > 0 && buf[n - 1] == '\r') {
		buf[n - 1] = 0;
	}
	return YES;
}

static void
send_text(int fd, const char *text)
{
	size_t len = strlen(text);

	while (len > 0) {
		ssize_t w = write(fd, text, len);

		if (w <= 0) {
			return;
		}
		text += w;
		len -= (size_t)w;
	}
}

// SIZE bytes of the connection into PATH; NO when it ended first
static BOOL
receive_file(int fd, unsigned long long size, NSString *path)
{
	static char buf[1 << 16];
	unsigned long long got = 0;
	int out = open(path.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);

	while (out >= 0 && got < size) {
		ssize_t r = read(fd, buf, (size_t)MIN((unsigned long long)sizeof(buf), size - got));

		if (r <= 0 || write(out, buf, (size_t)r) != r) {
			break;
		}
		got += (unsigned long long)r;
	}
	if (out >= 0) {
		close(out);
	}
	if (got != size) {
		unlink(path.fileSystemRepresentation);
		printf("ipainstall: from the computer: %llu of %llu bytes, the connection ended\n", got, size);
		return NO;
	}
	return YES;
}

static BOOL
send_file(int fd, NSString *path)
{
	static char buf[1 << 16];
	int in = open(path.fileSystemRepresentation, O_RDONLY);
	ssize_t r = -1;
	BOOL ok = in >= 0;

	while (ok && (r = read(in, buf, sizeof(buf))) > 0) {
		for (ssize_t done = 0; ok && done < r;) {
			ssize_t w = write(fd, buf + done, (size_t)(r - done));

			ok = w > 0;
			done += w;
		}
	}
	if (in >= 0) {
		close(in);
	}
	return ok && r == 0;
}

// WORK done (one piece of work at a time, whoever asks) with what ipainstall says to the computer, a "| ..." line each
static BOOL
said_to(int fd, BOOL (^work)(void))
{
	pthread_mutex_lock(&work_lock);
	request_log = [NSMutableString string];
	__block NSUInteger sent = 0;
	request_progress = ^{
		NSString *more = [request_log substringFromIndex:sent];

		sent = request_log.length;
		for (NSString *l in [more componentsSeparatedByString:@"\n"]) {
			if (l.length > 0) {
				send_text(fd, [NSString stringWithFormat:@"| %@\n", l].UTF8String);
			}
		}
	};
	BOOL ok = work();

	request_progress = nil;
	request_log = nil;
	if (installed_list != nil) {
		write_plist(installed(), installed_list);
	}
	pthread_mutex_unlock(&work_lock);
	return ok;
}

/*
 * (2026-12-02) The computer pushes the release's apps\ and their saved states at every boot, because /private/var was a
 * memory filesystem: new at every boot. With the data volume on the flash (init's var_hfs=: HFS Plus, kept) that
 * undid what the boot before had done -- every IPA unpacked and registered again (about a gigabyte written, the home
 * screen's icons coming and going for minutes, the owner's first var_hfs run), and worse, each saved state put back
 * over the application's own newer data. So while /private/var is kept:
 *   - an IPA the same as the one installed from that name (its SHA-256, in KEPT_PUSHED), with that application still
 *     there, is not installed again;
 *   - a saved state is put back only into a data container made by this push (a fresh install), never over a kept one.
 * Boot-arg ipa_push=all: everything as before, every boot. A memory filesystem (no var_hfs) is as before anyway.
 */
#include <CommonCrypto/CommonDigest.h>
#include <sys/mount.h>
#define KEPT_PUSHED "/private/var/db/hakios-pushed.plist"

static BOOL
kept_push(void)
{
	static int known = -1;
	struct statfs sf;

	if (known < 0) {
		NSString *all = boot_arg("ipa_push");

		known = !(all != nil && [all isEqualToString:@"all"]) && statfs("/private/var", &sf) == 0 &&
		    strcmp(sf.f_fstypename, "hfs") == 0;
		if (known) {
			printf("ipainstall: /private/var is kept (HFS Plus): an IPA installed already is not installed again, a "
			    "saved state goes only into a new container (ipa_push=all: every time, as before)\n");
		}
	}
	return known == 1;
}

static NSString *
file_sha256(NSString *path)
{
	static unsigned char buf[1 << 16];
	unsigned char md[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256_CTX ctx;
	int in = open(path.fileSystemRepresentation, O_RDONLY);
	ssize_t r;

	if (in < 0) {
		return nil;
	}
	CC_SHA256_Init(&ctx);
	while ((r = read(in, buf, sizeof(buf))) > 0) {
		CC_SHA256_Update(&ctx, buf, (CC_LONG)r);
	}
	close(in);
	if (r < 0) {
		return nil;
	}
	CC_SHA256_Final(md, &ctx);
	NSMutableString *hex = [NSMutableString string];

	for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
		[hex appendFormat:@"%02x", md[i]];
	}
	return hex;
}

/* FILE from the computer: installed, or (kept_push) the same as the one already installed and left as it is */
static BOOL
push_install(NSString *name, NSString *tmp)
{
	NSString *sha = kept_push() ? file_sha256(tmp) : nil;
	NSMutableDictionary *pushed = [NSMutableDictionary dictionaryWithContentsOfFile:@KEPT_PUSHED] ?:
	    [NSMutableDictionary dictionary];
	NSDictionary *was = pushed[name];

	NSString *at = was[@"id"] != nil ? [LSApplicationProxy applicationProxyForIdentifier:was[@"id"]].bundleURL.path : nil;

	/* (the bundle itself on the volume, too: LaunchServices may remember one that is gone) */
	if (sha != nil && [was[@"sha256"] isEqualToString:sha] && at != nil &&
	    [NSFileManager.defaultManager fileExistsAtPath:[at stringByAppendingPathComponent:@"Info.plist"]]) {
		say("ipainstall: %s: the same IPA as installed (%s), and /private/var is kept: not installed again\n",
		    name.UTF8String, [was[@"id"] UTF8String]);
		return YES;
	}
	last_installed_id = nil;
	if (!install_ipa(tmp)) {
		return NO;
	}
	if (sha != nil && last_installed_id != nil) {
		pushed[name] = @{ @"sha256": sha, @"id": last_installed_id };
		[pushed writeToFile:@KEPT_PUSHED atomically:YES];
	}
	return YES;
}

/* STATE from the computer: put back, or (kept_push) only into a container this push made */
static BOOL
push_state(NSString *bundle_id, NSString *tmp)
{
	if (kept_push() && ![new_containers containsObject:bundle_id]) {
		say("ipainstall: %s's saved state not put back: /private/var is kept and its own data there is newer "
		    "(ipa_push=all puts it back)\n", bundle_id.UTF8String);
		return YES;
	}
	return restore_state(bundle_id, tmp);
}

static void
push_session(int fd)
{
	char line[1024];

	send_text(fd, "hakios-apps 1\n");
	if (!read_line(fd, line, sizeof(line)) || strncmp(line, "TOKEN ", 6) != 0 || apps_token == nil ||
	    ![@(line + 6) isEqualToString:apps_token]) {
		send_text(fd, "NO\n");
		printf("ipainstall: a connection on port %d without the token: refused\n", APPS_PORT);
		return;
	}
	send_text(fd, "OK\n");
	while (read_line(fd, line, sizeof(line))) {
		NSString *tmp = [@"/private/var/tmp" stringByAppendingPathComponent:
		    [NSString stringWithFormat:@"push-%@.zip", NSUUID.UUID.UUIDString]];

		if (strncmp(line, "FILE ", 5) == 0 || strncmp(line, "STATE ", 6) == 0) {
			BOOL state = line[0] == 'S';
			char *end = NULL;
			unsigned long long size = strtoull(line + (state ? 6 : 5), &end, 10);
			NSString *name = end != NULL && *end == ' ' ? @(end + 1) : @"?";

			if (!receive_file(fd, size, tmp)) {
				return;
			}
			BOOL ok = said_to(fd, ^BOOL {
				if (state) {
					say("ipainstall: %s's state from the computer, %.1f MB\n", name.UTF8String, size / 1e6);
					return push_state(name, tmp);
				}
				say("ipainstall: %s from the computer, %.1f MB\n", name.UTF8String, size / 1e6);
				return push_install(name, tmp);
			});

			unlink(tmp.fileSystemRepresentation);
			send_text(fd, ok ? "DONE 1\n" : "DONE 0\n");
		} else if (strncmp(line, "LOGS", 4) == 0 && (line[4] == 0 || line[4] == ' ')) {
			/* (2026-12-07, issue #5) "LOGS [N]": the newest N boots' console logs (default 2), as SAVE sends a state */
			unsigned boots = line[4] == ' ' ? (unsigned)strtoul(line + 5, NULL, 10) : 2;
			BOOL ok = said_to(fd, ^BOOL {
				return save_logs(tmp, boots);
			});

			if (ok) {
				unsigned long long size = [NSFileManager.defaultManager attributesOfItemAtPath:tmp error:NULL].fileSize;

				send_text(fd, [NSString stringWithFormat:@"ZIP %llu\n", size].UTF8String);
				ok = send_file(fd, tmp);
				unlink(tmp.fileSystemRepresentation);
				if (!ok) {
					return;
				}
			} else {
				send_text(fd, "DONE 0\n");
			}
		} else if (strncmp(line, "SAVE ", 5) == 0) {
			NSArray<NSString *> *words = [[@(line + 5) componentsSeparatedByString:@" "]
			    filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"length > 0"]];
			NSString *bundle_id = words.firstObject ?: @"";
			NSArray *skip = words.count > 1 ? [words subarrayWithRange:NSMakeRange(1, words.count - 1)] : @[];
			BOOL ok = said_to(fd, ^BOOL {
				return save_state(bundle_id, tmp, skip);
			});

			if (ok) {
				unsigned long long size = [NSFileManager.defaultManager attributesOfItemAtPath:tmp error:NULL].fileSize;

				send_text(fd, [NSString stringWithFormat:@"ZIP %llu\n", size].UTF8String);
				ok = send_file(fd, tmp);
				unlink(tmp.fileSystemRepresentation);
				if (!ok) {
					return;
				}
			} else {
				send_text(fd, "DONE 0\n");
			}
		} else {
			break;      /* (END) */
		}
	}
}

static void *
listen_for_computer(__unused void *arg)
{
	int s = socket(AF_INET, SOCK_STREAM, 0), on = 1;
	struct sockaddr_in a = {
		.sin_len = sizeof(a), .sin_family = AF_INET, .sin_port = htons(APPS_PORT), .sin_addr.s_addr = htonl(INADDR_ANY),
	};

	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 4) != 0) {
		printf("ipainstall: port %d: %s\n", APPS_PORT, strerror(errno));
		return NULL;
	}
	printf("ipainstall: waiting for the computer on port %d\n", APPS_PORT);
	fflush(stdout);
	for (;;) {
		int c = accept(s, NULL, NULL);
		struct timeval patience = { .tv_sec = 60 };

		if (c < 0) {
			continue;
		}
		setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
		setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
		@autoreleasepool {
			push_session(c);
		}
		close(c);
	}
	return NULL;
}

// ---------------------------------------------------------------- the image's own applications (2026-12-25)
//
// LaunchServices keeps its records of the system image's applications (/Applications) in its database on the data
// volume and makes them again only when the build changes: DataMigration's LastSystemVersion against the build, then
// installd's system app migrator. The image's var/mobile/Library/Preferences/com.apple.migration.plist says 20F66 so
// that the migrators do not run at every boot -- so on the kept data volume (var_hfs=) a new system image of the same
// build goes unseen. 12-25, the owner's phone: the new image had Apple Maps again and the zh-Hans .lproj directories
// the 12-05 image had not, but the volume's records were the ones its first boot made under the 12-05 image: no Maps,
// and the applications' names stayed English after the switch to 简体中文 -- until every /Applications/*.app was
// registered again by hand (Procursus' `uicache -p`, from /var/jb, which a kit does not have). Forcing a migration
// instead would run every migrator over the owner's data.
//
// Boot-arg sysapps_rescan=1 (on by default since 2026-12-26, after a run on a kept volume; sysapps_rescan=0 turns it
// off; the key is read here from kern.bootargs, so the kernel's k40_defaults[] cannot hold it): at boot, before the IPAs, a fingerprint of
// /Applications -- the sorted names of its applications, each one's top-level entries (a new application, a new
// .lproj) and its Info.plist's size -- is held against the one the last rescan kept in SYSAPPS_STAMP; when they differ,
// every /Applications/*.app is registered again as a system application, its plug-ins with it, and the records of an
// /Applications/NAME.app that is no longer there are dropped. sysapps_rescan=2: whatever the stamp says (a test).
// `ipainstall -R` does it at once. mkapfs.py's volume UUIDs come from a fixed seed, the same in every build: they
// cannot tell one image from another.
//
// The stamp is /private/var/db/hakios-sysapps.plist, beside KEPT_PUSHED: on the data volume, because it says what
// THIS volume's records were made from (a new volume starts without one, a new image is held against it); root's, in
// no container (containermanagerd leaves /private/var/db alone), and not in mobile's Library.
//
// No stamp yet: on a data volume in memory, new at every boot, LaunchServices has just registered all of
// /Applications itself from this very image, so the stamp is written and nothing registered -- 150 registrations at
// every RAM boot would be waste. On the kept volume (HFS Plus: the same test as kept_push(), logsave and init's
// var_kept) the records may come from any earlier image -- the owner's first boot with this is the 12-25 case itself
// -- so they are made again, once. Comparing LaunchServices' records with /Applications instead would find a new
// application but not new .lproj directories (the English names), and at a RAM boot LaunchServices' own first scan
// may still be going on when we ask. (A memory data volume that var_store filled from an earlier boot counts as new:
// var_store is off by default since the kept volume.)
//
// The record: what Procursus' uicache registers (that is what put Maps and the Chinese names right on 12-25), except
// for whom a data container is made. iOS gives one of ITS applications a data container only when it asks for one --
// com.apple.private.security.container-required: YES, or the identifier of another application whose container it
// shares (SafariViewService and AuthenticationServicesUI: MobileSafari's) -- and runs the others in /var/mobile.
// uicache applies the rule for installed applications, a container unless com.apple.private.security.no-container:
// 100 of the IPSW's 173 applications have neither entitlement, Settings, Setup (whose com.apple.purplebuddy.plist is in
// /var/mobile/Library/Preferences on any iPhone), App Store and Files among them, and each got an empty home. Their
// plug-ins as uicache has them (a container unless no-container: Data/PluginKitPlugin holds Apple's own), all in the
// application's _LSBundlePlugins, so that its widgets and extensions stay registered; the app groups and system
// groups of the entitlements, with their containers (system groups as MCMSharedSystemDataContainer, Shared/SystemGroup:
// uicache asks MCMSystemDataContainer); IsDeletable where /System/Library/AppSignatures names the application (none
// in this image). Left out: IsAdHocSigned (Apple's signature is not ad hoc) and the App Store's fields.
#define SYSAPPS_DIR "/Applications"
#define SYSAPPS_STAMP "/private/var/db/hakios-sysapps.plist"

// the entitlements in the code signature of BUNDLE's executable (src/adhoc_sign.c), or nil
static NSDictionary *
bundle_entitlements(NSString *bundle, NSDictionary *info)
{
	NSString *exe = info[@"CFBundleExecutable"];
	size_t len = 0;
	char *xml = [exe isKindOfClass:NSString.class] ?
	    adhoc_entitlements([bundle stringByAppendingPathComponent:exe].fileSystemRepresentation, &len) : NULL;
	id ents;

	if (xml == NULL) {
		return nil;
	}
	ents = [NSPropertyListSerialization propertyListWithData:[NSData dataWithBytesNoCopy:xml length:len freeWhenDone:YES]
	    options:0 format:NULL error:NULL];
	return [ents isKindOfClass:NSDictionary.class] ? ents : nil;
}

// containermanagerd's container of the class CLASS_NAME for IDENT, made if need be: its path, or nil
static NSString *
mcm_path(NSString *class_name, NSString *ident)
{
	Class mcm = NSClassFromString(class_name);
	NSError *error = nil;
	BOOL existed = NO;

	if (mcm == nil || ![ident isKindOfClass:NSString.class] || ident.length == 0) {
		return nil;
	}
	MCMContainer *c = [mcm containerWithIdentifier:ident createIfNecessary:YES existed:&existed error:&error];

	return c.url.path;
}

// Whether a bundle with the entitlements ENTS gets a data container, and whose (*IDENT: its own identifier, or the
// one com.apple.private.security.container-required names). AN_APP: iOS's rule for its own applications, only when
// they ask; a plug-in's: unless it says it wants none.
static BOOL
gets_container(NSDictionary *ents, BOOL an_app, NSString **ident)
{
	id none = ents[@"com.apple.private.security.no-container"];
	id wants = ents[@"com.apple.private.security.container-required"];

	if ([none isKindOfClass:NSNumber.class] && [none boolValue]) {
		return NO;
	}
	if ([wants isKindOfClass:NSString.class] && [wants length] > 0) {
		*ident = wants;
		return YES;
	}
	if ([wants isKindOfClass:NSNumber.class]) {
		return [wants boolValue];
	}
	return !an_app;
}

// GroupContainers (and its two flags) into DICT: the app groups and system groups ENTS names, with their containers
static void
add_group_containers(NSMutableDictionary *dict, NSDictionary *ents)
{
	NSArray *kinds = @[ @[ @"com.apple.security.application-groups", @"MCMSharedDataContainer", @"HasAppGroupContainers" ],
	    @[ @"com.apple.security.system-groups", @"MCMSharedSystemDataContainer", @"HasSystemGroupContainers" ] ];
	NSMutableDictionary *groups = [NSMutableDictionary dictionary];

	for (NSArray *kind in kinds) {
		NSArray *ids = ents[kind[0]];

		if (![ids isKindOfClass:NSArray.class]) {
			continue;
		}
		for (NSString *gid in ids) {
			NSString *path = mcm_path(kind[1], gid);

			if (path != nil) {
				groups[gid] = path;
				dict[kind[2]] = @YES;
			}
		}
	}
	if (groups.count > 0) {
		dict[@"GroupContainers"] = groups;
	}
}

// LaunchServices' record of BUNDLE -- one of the image's applications, or (OWNER: its application's identifier) one of
// its plug-ins -- as described above; nil when its Info.plist names no identifier
static NSMutableDictionary *
system_bundle_record(NSString *bundle, NSString *owner)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[bundle stringByAppendingPathComponent:@"Info.plist"]];
	NSString *bid = info[@"CFBundleIdentifier"];

	if (![bid isKindOfClass:NSString.class] || bid.length == 0) {
		return nil;
	}
	NSDictionary *ents = bundle_entitlements(bundle, info) ?: @{};
	NSString *ident = bid, *home = nil;
	BOOL boxed = gets_container(ents, owner == nil, &ident);
	NSMutableDictionary *d = [NSMutableDictionary dictionary];
	id team = ents[@"com.apple.developer.team-identifier"];

	if (boxed) {
		home = mcm_path(owner == nil ? @"MCMAppDataContainer" : @"MCMPluginKitPluginDataContainer", ident);
		if (home == nil) {
			say("ipainstall: %s: containermanagerd made no data container (%s): registered without one\n",
			    bid.UTF8String, ident.UTF8String);
		}
	}
	if (ents.count > 0) {
		d[@"Entitlements"] = ents;
	}
	d[@"ApplicationType"] = owner == nil ? @"System" : @"PluginKitPlugin";
	d[@"CFBundleIdentifier"] = bid;
	d[@"CodeInfoIdentifier"] = bid;
	d[@"CompatibilityState"] = @0;
	d[@"IsContainerized"] = @(boxed);
	if (home != nil) {
		d[@"Container"] = home;
	}
	if (home != nil || !boxed) {
		d[@"EnvironmentVariables"] = @{
			@"CFFIXED_USER_HOME": home ?: @"/var/mobile",
			@"HOME": home ?: @"/var/mobile",
			@"TMPDIR": home != nil ? [home stringByAppendingPathComponent:@"tmp"] : @"/var/tmp",
		};
	}
	d[@"Path"] = bundle;
	d[@"SignerOrganization"] = @"Apple Inc.";
	d[@"SignerIdentity"] = @"Apple iPhone OS Application Signing";
	d[@"SignatureVersion"] = @132352;
	if ([team isKindOfClass:NSString.class]) {
		d[@"TeamIdentifier"] = team;
	}
	add_group_containers(d, ents);
	if (owner != nil) {
		d[@"PluginOwnerBundleID"] = owner;
		return d;
	}
	d[@"IsDeletable"] = @([fm fileExistsAtPath:[@"/System/Library/AppSignatures" stringByAppendingPathComponent:bid]]);
	d[@"LSInstallType"] = @1;

	NSString *dir = [bundle stringByAppendingPathComponent:@"PlugIns"];
	NSMutableDictionary *plugins = [NSMutableDictionary dictionary];

	for (NSString *name in [fm contentsOfDirectoryAtPath:dir error:NULL]) {
		NSMutableDictionary *p = [name.pathExtension isEqualToString:@"appex"] ?
		    system_bundle_record([dir stringByAppendingPathComponent:name], bid) : nil;

		if (p != nil) {
			plugins[p[@"CFBundleIdentifier"]] = p;
		}
	}
	d[@"_LSBundlePlugins"] = plugins;
	return d;
}

// APP (/Applications/NAME.app) registered again as a system application: 1 done, 0 failed, -1 not an application
static int
register_system_app(NSString *app)
{
	NSMutableDictionary *d = system_bundle_record(app, nil);

	if (d == nil) {
		say("ipainstall: system app %s: no Info.plist naming a CFBundleIdentifier: left as it is\n",
		    app.lastPathComponent.UTF8String);
		return -1;
	}
	NSString *bid = d[@"CFBundleIdentifier"];
	BOOL ok = [[LSApplicationWorkspace defaultWorkspace] registerApplicationDictionary:d];

	if (ok && [LSApplicationProxy applicationProxyForIdentifier:bid].bundleURL != nil) {
		return 1;
	}
	say("ipainstall: system app %s (%s): NOT REGISTERED (%s)\n", app.lastPathComponent.UTF8String, bid.UTF8String,
	    ok ? "LaunchServices took it, but has no record of it after" : "LaunchServices refused it");
	return 0;
}

// the records of applications in /Applications whose bundle is not there any more (an image without them), dropped
static unsigned
drop_gone_system_apps(void)
{
	unsigned dropped = 0;

	for (LSApplicationProxy *p in [[LSApplicationWorkspace defaultWorkspace] allInstalledApplications]) {
		NSString *path = p.bundleURL.path;

		if (![path hasPrefix:@SYSAPPS_DIR "/"] || [NSFileManager.defaultManager fileExistsAtPath:path]) {
			continue;
		}
		BOOL ok = [[LSApplicationWorkspace defaultWorkspace] unregisterApplication:p.bundleURL];

		say("ipainstall: system app %s is not in this image (%s): its record %s\n",
		    p.applicationIdentifier.UTF8String ?: "?", path.UTF8String, ok ? "dropped" : "NOT dropped");
		dropped += ok;
	}
	return dropped;
}

// the fingerprint of /Applications (SHA-256, hex), and in *APPS its applications' paths, sorted
static NSString *
sysapps_fingerprint(NSArray<NSString *> **apps_out)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	NSMutableArray<NSString *> *apps = [NSMutableArray array];
	unsigned char md[CC_SHA256_DIGEST_LENGTH];
	NSMutableString *hex = [NSMutableString string];
	CC_SHA256_CTX ctx;

	CC_SHA256_Init(&ctx);
	for (NSString *name in [[fm contentsOfDirectoryAtPath:@SYSAPPS_DIR error:NULL]
	    sortedArrayUsingSelector:@selector(compare:)]) {
		NSString *app = [@SYSAPPS_DIR stringByAppendingPathComponent:name];
		BOOL is_dir = NO;
		struct stat st;

		if (![name.pathExtension isEqualToString:@"app"] || ![fm fileExistsAtPath:app isDirectory:&is_dir] || !is_dir) {
			continue;
		}
		@autoreleasepool {
			NSArray *top = [[fm contentsOfDirectoryAtPath:app error:NULL] sortedArrayUsingSelector:@selector(compare:)];
			long long info_size = stat([app stringByAppendingPathComponent:@"Info.plist"].fileSystemRepresentation,
			    &st) == 0 ? (long long)st.st_size : -1;
			NSData *line = [[NSString stringWithFormat:@"%@\n%@\n%lld\n", name,
			    [top ?: @[] componentsJoinedByString:@"/"], info_size] dataUsingEncoding:NSUTF8StringEncoding];

			CC_SHA256_Update(&ctx, line.bytes, (CC_LONG)line.length);
		}
		[apps addObject:app];
	}
	CC_SHA256_Final(md, &ctx);
	for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
		[hex appendFormat:@"%02x", md[i]];
	}
	*apps_out = apps;
	return hex;
}

static void
write_sysapps_stamp(NSString *fingerprint, NSUInteger apps, unsigned registered)
{
	[NSFileManager.defaultManager createDirectoryAtPath:[@SYSAPPS_STAMP stringByDeletingLastPathComponent]
	    withIntermediateDirectories:YES attributes:nil error:NULL];
	write_plist(@{ @"Fingerprint": fingerprint, @"Applications": @(apps), @"Registered": @(registered),
	    @"Date": NSDate.date }, @SYSAPPS_STAMP);
}

// FORCE: whatever the stamp says (sysapps_rescan=2, ipainstall -R); else as described above. One line says what was
// done, and one each application that could not be registered.
static void
sysapps_rescan(BOOL force)
{
	NSDate *start = NSDate.date;
	NSArray<NSString *> *apps = nil;
	NSString *fingerprint = sysapps_fingerprint(&apps);
	NSDictionary *stamp = [NSDictionary dictionaryWithContentsOfFile:@SYSAPPS_STAMP];
	NSString *was = [stamp[@"Fingerprint"] isKindOfClass:NSString.class] ? stamp[@"Fingerprint"] : nil;
	struct statfs sf;
	const char *fs = statfs("/private/var", &sf) == 0 ? sf.f_fstypename : "?";
	BOOL kept = strcmp(fs, "hfs") == 0;
	unsigned registered = 0, failed = 0, skipped = 0, dropped;
	const char *why;

	if (apps.count == 0) {
		say("ipainstall: system apps: no application in %s: nothing done\n", SYSAPPS_DIR);
		return;
	}
	if (force) {
		why = "asked for (sysapps_rescan=2 or -R)";
	} else if ([was isEqualToString:fingerprint]) {
		say("ipainstall: system apps: %lu in %s, as at the last rescan: nothing to do\n", (unsigned long)apps.count,
		    SYSAPPS_DIR);
		return;
	} else if (was != nil) {
		why = SYSAPPS_DIR " changed since the last rescan";
	} else if (!kept) {
		write_sysapps_stamp(fingerprint, apps.count, 0);
		say("ipainstall: system apps: %lu in %s, no stamp yet and /private/var in memory (%s): LaunchServices "
		    "registered them itself at this boot -- nothing registered, the stamp written\n", (unsigned long)apps.count,
		    SYSAPPS_DIR, fs);
		return;
	} else {
		why = "no stamp yet on the kept data volume: its records may be an earlier image's";
	}
	dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
	for (NSString *app in apps) {
		@autoreleasepool {
			int r = register_system_app(app);

			if (r > 0) {
				registered++;
			} else if (r == 0) {
				failed++;
			} else {
				skipped++;
			}
		}
	}
	dropped = drop_gone_system_apps();
	/*
	 * The stamp, unless most registrations failed (LaunchServices not ready: again at the next boot); one application
	 * LaunchServices keeps refusing must not mean all of them again at every boot.
	 */
	BOOL stamped = failed == 0 || registered > failed;

	if (stamped) {
		write_sysapps_stamp(fingerprint, apps.count, registered);
	}
	say("ipainstall: system apps (%s): %lu in %s, %u registered again, %u failed, %u not applications, %u records "
	    "dropped, %.1f s%s\n", why, (unsigned long)apps.count, SYSAPPS_DIR, registered, failed, skipped, dropped,
	    -start.timeIntervalSinceNow, stamped ? "" : " -- the stamp not written: again at the next boot");
}

// SPOOL/queue/ID.plist {Action: install|uninstall, Source: path or URL, BundleID} from the application, served
// one at a time; the answer in SPOOL/results/ID.plist {Done, OK, Log} as it goes, and the list of what is
// installed in SPOOL/installed.plist after each
static void
serve(NSString *spool)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	NSString *queue = [spool stringByAppendingPathComponent:@"queue"];
	NSString *results = [spool stringByAppendingPathComponent:@"results"];
	NSString *list = [spool stringByAppendingPathComponent:@"installed.plist"];

	[fm createDirectoryAtPath:queue withIntermediateDirectories:YES attributes:nil error:NULL];
	[fm createDirectoryAtPath:results withIntermediateDirectories:YES attributes:nil error:NULL];
	chown(spool.fileSystemRepresentation, MOBILE, MOBILE);
	chown(queue.fileSystemRepresentation, MOBILE, MOBILE);
	chmod(spool.fileSystemRepresentation, 0755);
	chmod(queue.fileSystemRepresentation, 0755);
	chmod(results.fileSystemRepresentation, 0755);
	installed_list = list;
	write_plist(installed(), list);

	int kq = kqueue(), fd = open(queue.fileSystemRepresentation, O_EVTONLY);
	struct kevent change;

	EV_SET(&change, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE, 0, NULL);
	kevent(kq, &change, 1, NULL, 0, NULL);
	say("ipainstall: serving %s (uid %d)\n", queue.UTF8String, getuid());
	for (;;) {
		@autoreleasepool {
			NSArray *names = [[fm contentsOfDirectoryAtPath:queue error:NULL]
			    sortedArrayUsingSelector:@selector(compare:)];

			for (NSString *name in names) {
				if (![name.pathExtension isEqualToString:@"plist"] || [name hasPrefix:@"."]) {
					continue;
				}
				NSString *path = [queue stringByAppendingPathComponent:name];
				NSDictionary *req = [NSDictionary dictionaryWithContentsOfFile:path];
				NSString *result = [results stringByAppendingPathComponent:name];
				NSString *action = req[@"Action"];
				BOOL ok = NO;

				[fm removeItemAtPath:path error:NULL];
				pthread_mutex_lock(&work_lock);
				request_log = [NSMutableString string];
				__block NSDate *last = NSDate.distantPast;
				request_progress = ^{
					if (-last.timeIntervalSinceNow > 0.3) {
						write_plist(@{ @"Done": @NO, @"Log": request_log }, result);
						last = NSDate.date;
					}
				};
				NSDictionary *report = nil;

				if ([action isEqualToString:@"install"] && [req[@"Source"] length] > 0) {
					install_force = [req[@"Force"] boolValue];
					ok = install_ipa(req[@"Source"]);
					install_force = NO;
					/* (a file the inspect fetched from a URL, kept for this install: gone now) */
					if ([req[@"Downloaded"] boolValue] && is_download(req[@"Source"])) {
						[fm removeItemAtPath:req[@"Source"] error:NULL];
					}
				} else if ([action isEqualToString:@"discard"] && is_download(req[@"Source"])) {
					/* (an inspected download the user did not install) */
					ok = [fm removeItemAtPath:req[@"Source"] error:NULL];
				} else if ([action isEqualToString:@"inspect"] && [req[@"Source"] length] > 0) {
					/* (12-02) what the installer app shows before it installs: architectures, signatures, entitlements */
					report = inspect_ipa(req[@"Source"]);
					ok = report != nil;
				} else if ([action isEqualToString:@"uninstall"] && [req[@"BundleID"] length] > 0) {
					ok = uninstall(req[@"BundleID"]);
				} else if (![action isEqualToString:@"list"]) {
					say("ipainstall: %s: not a request\n", name.UTF8String);
				} else {
					ok = YES;
				}
				request_progress = nil;
				write_plist(installed(), list);
				/* (a discard has nobody waiting for its answer: none, to pile up in the spool) */
				if (![action isEqualToString:@"discard"]) {
					write_plist(report != nil ? @{ @"Done": @YES, @"OK": @(ok), @"Log": request_log, @"Report": report } :
					    @{ @"Done": @YES, @"OK": @(ok), @"Log": request_log }, result);
				}
				request_log = nil;
				pthread_mutex_unlock(&work_lock);
			}
		}
		struct kevent event;

		kevent(kq, NULL, 0, &event, 1, NULL);
	}
}

int
main(int argc, char *argv[])
{
	@autoreleasepool {
		if ([NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace] == nil) {
			say("ipainstall: no LSApplicationWorkspace\n");
			return 1;
		}
		if (argc >= 2 && strcmp(argv[1], "-l") == 0) {
			for (NSDictionary *app in installed()) {
				say("%s  %s  %s  %s\n", [app[@"BundleID"] UTF8String], [app[@"Version"] UTF8String],
				    [app[@"Name"] UTF8String], [app[@"Path"] UTF8String]);
			}
			return 0;
		}
		if (argc >= 3 && strcmp(argv[1], "-u") == 0) {
			return uninstall(@(argv[2])) ? 0 : 1;
		}
		if (argc >= 3 && strcmp(argv[1], "-r") == 0) {
			return register_app(@(argv[2])) ? 0 : 1;
		}
		if (argc == 4 && strcmp(argv[1], "-s") == 0) {
			return restore_state(@(argv[2]), @(argv[3])) ? 0 : 1;
		}
		if (argc >= 4 && strcmp(argv[1], "-S") == 0) {
			NSMutableArray *skip = [NSMutableArray array];

			for (int i = 4; i < argc; i++) {
				[skip addObject:@(argv[i])];
			}
			return save_state(@(argv[2]), @(argv[3]), skip) ? 0 : 1;
		}
		if (argc >= 3 && strcmp(argv[1], "-a") == 0) {
			wait_for_launchservices();
			return install_dir(@(argv[2])) ? 1 : 0;
		}
		if (argc == 2 && strcmp(argv[1], "-R") == 0) {
			sysapps_rescan(YES);
			return 0;
		}
		if (argc >= 4 && strcmp(argv[1], "-d") == 0) {
			pthread_t listener;
			NSString *rescan = boot_arg("sysapps_rescan");

			signal(SIGPIPE, SIG_IGN);
			wait_for_launchservices();
			/* (2026-12-25) the image's own applications first, when /Applications has changed.
			 * (2026-12-26) on by default after the kept-volume run (SYSKEPT: 152 registered, home screen whole, names in
			 * Chinese); without the key = 1; sysapps_rescan=0 turns it off, =2 forces it */
			if (rescan == nil || [rescan isEqualToString:@"1"] || [rescan isEqualToString:@"2"]) {
				sysapps_rescan([rescan isEqualToString:@"2"]);
			}
			install_dir(@(argv[2]));
			apps_token = boot_arg("apps_token");
			if (apps_token.length >= 16) {
				pthread_create(&listener, NULL, listen_for_computer, NULL);
			}
			serve(@(argv[3]));
			return 0;
		}
		if (argc != 2 || argv[1][0] == '-') {
			say("usage: ipainstall PATH.ipa | URL | -r PATH.app | -a DIR | -u BUNDLE-ID | -l | -d APPS SPOOL |\n"
			    "       -s BUNDLE-ID STATE.zip | -S BUNDLE-ID OUT.zip [SKIP ...] | -R\n");
			return 2;
		}
		return install_ipa(@(argv[1])) ? 0 : 1;
	}
}
