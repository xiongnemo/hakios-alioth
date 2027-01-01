/*
 * The software H.264 encoder (src/avc_encoder.c, openh264) made known to VideoToolbox in the process this is included in.
 *
 * Two processes need it for one recording. mediaserverd makes the encoder, for every other process's sessions. And the one that
 * writes the file asks its own VideoToolbox first: -[AVAVVideoSettingsVideoOutputSettings encoderIsAvailableOnCurrentSystem...]
 * looks for the codec in VTCopyVideoEncoderList() of its own process, where an iPhone's hardware is registered in each, and
 * answers AVErrorEncoderNotFound (-11834, "Cannot Encode") without asking mediaserverd. In replayd that was every picture of a
 * screen recording (813 of them, 2027-01-02; issue #15). Every application that writes a movie is in the same place:
 * src/inject_ui.c does it there, once VideoToolbox is in the process.
 */
#ifndef HAKIOS_AVC_REGISTER_H
#define HAKIOS_AVC_REGISTER_H

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

static bool
avc_boot_word(const char *word)
{
	char args[2048] = " ";
	size_t bytes = sizeof(args) - 2;

	return sysctlbyname("kern.bootargs", args + 1, &bytes, NULL, 0) == 0 && strstr(args, word) != NULL;
}

/* On by default since 2027-01-02, when the first recording was saved and seen in Photos. Boot-arg avc_sw=0: none of it. */
static bool
avc_wanted(void)
{
	return !avc_boot_word(" avc_sw=0");
}

static int
avc_make(uint32_t codec, CFAllocatorRef allocator, void **out)
{
	static int (*create)(uint32_t, CFAllocatorRef, void **);
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	int status;

	pthread_mutex_lock(&lock);
	if (create == NULL) {
		void *library = dlopen("/redwood/lib/libhakios.avc.dylib", RTLD_NOW | RTLD_LOCAL);

		create = library != NULL ? dlsym(library, "hakios_avc_create_instance") : NULL;
		fprintf(stderr, "hakios: %s: the H.264 encoder %s%s\n", getprogname(), create != NULL ? "is loaded" : "cannot be loaded: ",
		    create != NULL ? "" : dlerror());
	}
	pthread_mutex_unlock(&lock);
	status = create != NULL ? create(codec, allocator, out) : -12908;       /* kVTCouldNotFindVideoEncoderErr */
	if (status != 0) fprintf(stderr, "hakios: %s: no H.264 encoder made (%d)\n", getprogname(), status);
	return status;
}

static void
avc_register(void)
{
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
	int status;

	if (register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		fprintf(stderr, "hakios: %s: no H.264 encoder registered: VideoToolbox without VTRegisterVideoEncoderWithInfo\n", getprogname());
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.hakios.videoencoder.avc"), CFSTR("H.264 (openh264, software)"), kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

	status = register_encoder('avc1', info, (void *)avc_make);
	CFRelease(info);
	fprintf(stderr, "hakios: %s: the software H.264 encoder (openh264) registered for 'avc1' (%d)\n", getprogname(), status);
}

#endif /* HAKIOS_AVC_REGISTER_H */
