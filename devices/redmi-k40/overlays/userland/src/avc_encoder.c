/* SPDX-License-Identifier: MIT
 * libhakios.avc.dylib: a video encoder of VideoToolbox's for 'avc1', on openh264 (avc_core.h, tools/mk-openh264.sh).
 *
 * The iPhone's H.264 encoders are its hardware's (H264H9.videoencoder and the like), and iOS has none in software: the cache's
 * H264SW.videocodec is a decoder, its VCPAVCRegisterEncoder an empty function. So nothing here could write an H.264 file: screen
 * recording ended with "failure to process first sample buffer" (issue #15). src/inject_media.c registers this one in
 * mediaserverd (boot-arg avc_sw=1) and loads it when the first session asks for it.
 *
 * The plug-in's shape is Apple's own VCPHEVC.videocodec's on 20F66 (HEVCVideoEncoder_CreateInstance 0x1beb967a0, its tables at
 * 0x1e246edb0 and 0x1e246ee60): a CMBaseObject of VTVideoEncoder's class with four functions of its own.
 *
 * A picture stays where it is: openh264 reads its luma in place and takes its own padded copy, as every encoder does. Its chroma
 * is in pairs here and openh264 wants two planes, so avc_split() writes it once more: half a byte a pixel, said at the end.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/param.h>
#include <time.h>
#include <unistd.h>
#include "avc_core.h"

#define THREADS         4               /* slices of a picture, coded at once */
#define WAITING         3               /* pictures taken and not coded yet: the fourth waits with its caller */

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const void *CMBaseClassID;
typedef struct session *VTVideoEncoderSession;  /* VideoToolbox's */
typedef struct frame *VTVideoEncoderFrame;

struct base_class {                     /* as src/camera_device.c has it */
	uint64_t        version;
	uint64_t        storage_size;
	Boolean         (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus        (*invalidate)(CMBaseObjectRef);
	void            (*finalize)(CMBaseObjectRef);
	CFStringRef     (*copy_debug_description)(CMBaseObjectRef);
	OSStatus        (*copy_property)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus        (*set_property)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus        (*notification_barrier)(CMBaseObjectRef);
	const void *    protocols;
	const void *    reserved;
};
struct encoder_class {
	uint64_t        version;                /* 3 */
	OSStatus        (*start_session)(CMBaseObjectRef, VTVideoEncoderSession, CMVideoDimensions, CFDictionaryRef);
	OSStatus        (*encode_frame)(CMBaseObjectRef, VTVideoEncoderFrame, CVPixelBufferRef, CMTime, CMTime, CFDictionaryRef, uint32_t *);
	OSStatus        (*complete_frames)(CMBaseObjectRef, CMTime);
	OSStatus        (*copy_supported)(CMBaseObjectRef, CFDictionaryRef *);
	const void *    others[20];             /* tiles, passes, several pictures at once: none of it */
};
struct vtable {
	const void *    reserved;
	const struct base_class *base;
	const struct encoder_class *derived;
	const void *    more;
};

static OSStatus (*derived_create)(CFAllocatorRef, const struct vtable *, CMBaseClassID, CMBaseObjectRef *);
static void *(*derived_storage)(CMBaseObjectRef);
static CMBaseClassID (*class_id)(void);
static OSStatus (*set_attributes)(VTVideoEncoderSession, CFDictionaryRef);
static OSStatus (*create_description)(VTVideoEncoderSession, CMVideoCodecType, int32_t, int32_t, CFDictionaryRef, CMVideoFormatDescriptionRef *);
static OSStatus (*emit)(VTVideoEncoderSession, VTVideoEncoderFrame, OSStatus, uint32_t, CMSampleBufferRef);

struct encoder {
	VTVideoEncoderSession session;
	CMVideoDimensions size;
	dispatch_queue_t queue;                 /* the coding, one picture after another */
	dispatch_semaphore_t places;
	pthread_mutex_t lock;                   /* the properties */
	CFMutableDictionaryRef properties;
	bool            bitrate_changed;
	struct avc      avc;                    /* the queue's from here on */
	bool            open;
	CMVideoFormatDescriptionRef description;
	CMTime          first;
	uint64_t        pictures, keys, dropped, failed, bytes, busy_ns, longest_ns;
};

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;
	write(2, line, (size_t)n);
}

static struct encoder *
of(CMBaseObjectRef o)
{
	return derived_storage(o);
}

/* ---- the properties -------------------------------------------------------------------------------- */

enum kind { NUMBER, TRUTH, TEXT, LIST };
struct property {
	const CFStringRef *name;
	enum kind kind;
	bool    fixed;                          /* read only */
};
/* What a session may set. The rate, the distance of the key pictures, the profile and the colours are used; the others are taken
 * and kept, because a writer that is refused one of them gives the whole file up. Pictures are never reordered. */
static const struct property properties[] = {
	{ &kVTCompressionPropertyKey_AverageBitRate, NUMBER, false },
	{ &kVTCompressionPropertyKey_ExpectedFrameRate, NUMBER, false },
	{ &kVTCompressionPropertyKey_MaxKeyFrameInterval, NUMBER, false },
	{ &kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, NUMBER, false },
	{ &kVTCompressionPropertyKey_ProfileLevel, TEXT, false },
	{ &kVTCompressionPropertyKey_H264EntropyMode, TEXT, false },
	{ &kVTCompressionPropertyKey_RealTime, TRUTH, false },
	{ &kVTCompressionPropertyKey_AllowFrameReordering, TRUTH, false },
	{ &kVTCompressionPropertyKey_AllowTemporalCompression, TRUTH, false },
	{ &kVTCompressionPropertyKey_DataRateLimits, LIST, false },
	{ &kVTCompressionPropertyKey_Quality, NUMBER, false },
	{ &kVTCompressionPropertyKey_ExpectedDuration, NUMBER, false },
	{ &kVTCompressionPropertyKey_SourceFrameCount, NUMBER, false },
	{ &kVTCompressionPropertyKey_ColorPrimaries, TEXT, false },
	{ &kVTCompressionPropertyKey_TransferFunction, TEXT, false },
	{ &kVTCompressionPropertyKey_YCbCrMatrix, TEXT, false },
	{ &kVTCompressionPropertyKey_NumberOfPendingFrames, NUMBER, true },
};

static const struct property *
property_of(CFStringRef name)
{
	for (size_t i = 0; name != NULL && i < sizeof(properties) / sizeof(properties[0]); i++) {
		if (CFEqual(*properties[i].name, name)) return &properties[i];
	}
	return NULL;
}

/* A name that is not among them, asked for or set: said, the first thirty times, as the writer may give the file up over it. */
static OSStatus
unknown(const char *what, CFStringRef name, OSStatus status)
{
	static unsigned said;
	char text[96] = "-";

	if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 30) {
		if (name != NULL && CFGetTypeID(name) == CFStringGetTypeID()) CFStringGetCString(name, text, sizeof(text), kCFStringEncodingUTF8);
		say("hakios: avc: %s %s: %d\n", what, text, (int)status);
	}
	return status;
}

static bool
fits(enum kind kind, CFTypeRef value)
{
	const CFTypeID is = CFGetTypeID(value);

	return kind == LIST ? is == CFArrayGetTypeID() : kind == TEXT ? is == CFStringGetTypeID() :
	    kind == TRUTH ? is == CFBooleanGetTypeID() : is == CFNumberGetTypeID();
}

static OSStatus
set_property(CMBaseObjectRef o, CFStringRef name, CFTypeRef value)
{
	struct encoder *e = of(o);
	const struct property *p = property_of(name);
	OSStatus status = noErr;

	if (p == NULL) return unknown("no property to set:", name, kVTPropertyNotSupportedErr);
	if (p->fixed) return unknown("read only:", name, kVTPropertyReadOnlyErr);
	if (value != NULL && !fits(p->kind, value)) return unknown("another kind of value for", name, kVTParameterErr);
	pthread_mutex_lock(&e->lock);
	if (e->properties == NULL) {
		status = kVTInvalidSessionErr;
	} else if (value != NULL) {
		CFDictionarySetValue(e->properties, name, value);
	} else {
		CFDictionaryRemoveValue(e->properties, name);
	}
	if (p->name == &kVTCompressionPropertyKey_AverageBitRate) e->bitrate_changed = true;
	pthread_mutex_unlock(&e->lock);
	return status;
}

static OSStatus
copy_property(CMBaseObjectRef o, CFStringRef name, CFAllocatorRef allocator, void *out)
{
	struct encoder *e = of(o);
	CFTypeRef value = NULL;

	if (out == NULL) return kVTParameterErr;
	*(CFTypeRef *)out = NULL;
	if (property_of(name) == NULL) return unknown("no property to read:", name, kVTPropertyNotSupportedErr);
	if (CFEqual(name, kVTCompressionPropertyKey_NumberOfPendingFrames)) {
		const int none = 0;

		value = CFNumberCreate(allocator, kCFNumberIntType, &none);
	} else {
		pthread_mutex_lock(&e->lock);
		if (e->properties != NULL) value = CFDictionaryGetValue(e->properties, name);
		if (value != NULL) CFRetain(value);
		pthread_mutex_unlock(&e->lock);
	}
	*(CFTypeRef *)out = value;
	return noErr;
}

static CFDictionaryRef supported;

static void
supported_make(void *none)
{
	const CFStringRef profiles[] = { kVTProfileLevel_H264_Baseline_AutoLevel, kVTProfileLevel_H264_Baseline_3_0, kVTProfileLevel_H264_Baseline_3_1,
		kVTProfileLevel_H264_Baseline_4_1, kVTProfileLevel_H264_Main_AutoLevel, kVTProfileLevel_H264_Main_3_0, kVTProfileLevel_H264_Main_3_1,
		kVTProfileLevel_H264_Main_4_0, kVTProfileLevel_H264_Main_4_1, kVTProfileLevel_H264_High_AutoLevel, kVTProfileLevel_H264_High_3_1,
		kVTProfileLevel_H264_High_4_0, kVTProfileLevel_H264_High_4_1, kVTProfileLevel_H264_High_5_0, kVTProfileLevel_H264_High_5_1 };
	CFMutableDictionaryRef all = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

	(void)none;
	for (size_t i = 0; i < sizeof(properties) / sizeof(properties[0]); i++) {
		const struct property *p = &properties[i];
		CFMutableDictionaryRef one = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

		if (p->kind != LIST) {
			CFDictionarySetValue(one, kVTPropertyTypeKey, p->kind == TRUTH ? kVTPropertyType_Boolean :
			    p->kind == NUMBER ? kVTPropertyType_Number : kVTPropertyType_Enumeration);
		}
		CFDictionarySetValue(one, kVTPropertyReadWriteStatusKey, p->fixed ? kVTPropertyReadWriteStatus_ReadOnly : kVTPropertyReadWriteStatus_ReadWrite);
		if (!p->fixed) CFDictionarySetValue(one, kVTPropertyShouldBeSerializedKey, kCFBooleanTrue);
		if (p->name == &kVTCompressionPropertyKey_ProfileLevel) {
			CFArrayRef list = CFArrayCreate(NULL, (const void **)profiles, sizeof(profiles) / sizeof(profiles[0]), &kCFTypeArrayCallBacks);

			CFDictionarySetValue(one, kVTPropertySupportedValueListKey, list);
			CFRelease(list);
		}
		CFDictionarySetValue(all, *p->name, one);
		CFRelease(one);
	}
	supported = all;
}

static OSStatus
copy_supported(CMBaseObjectRef o, CFDictionaryRef *out)
{
	static dispatch_once_t once;

	(void)o;
	dispatch_once_f(&once, NULL, supported_make);
	if (out != NULL) *out = CFRetain(supported);
	return noErr;
}

/* (with the lock held) */
static double
number(const struct encoder *e, CFStringRef name)
{
	CFTypeRef v = e->properties != NULL ? CFDictionaryGetValue(e->properties, name) : NULL;
	double d = 0;

	return v != NULL && CFNumberGetValue(v, kCFNumberDoubleType, &d) && d > 0 ? d : 0;
}

static CFTypeRef
text_or(const struct encoder *e, CFStringRef name, CFTypeRef other)
{
	CFTypeRef v = e->properties != NULL ? CFDictionaryGetValue(e->properties, name) : NULL;

	return v != NULL ? v : other;
}

/* ---- a picture ------------------------------------------------------------------------------------- */

struct job {
	struct encoder *e;
	VTVideoEncoderFrame frame;
	CVPixelBufferRef picture;
	CMTime  at, duration;
	bool    key;
};

static OSStatus
coder_open(struct encoder *e, bool full_range)
{
	struct avc_settings as = { .width = e->size.width, .height = e->size.height, .full_range = full_range, .threads = THREADS };
	CFTypeRef profile;
	int why;

	pthread_mutex_lock(&e->lock);
	as.fps = number(e, kVTCompressionPropertyKey_ExpectedFrameRate);
	as.bitrate = (int64_t)number(e, kVTCompressionPropertyKey_AverageBitRate);
	as.key_frames = (int)MIN(number(e, kVTCompressionPropertyKey_MaxKeyFrameInterval), 100000);
	as.key_seconds = number(e, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration);
	profile = text_or(e, kVTCompressionPropertyKey_ProfileLevel, NULL);
	as.baseline = profile != NULL && CFStringFind(profile, CFSTR("Baseline"), 0).location != kCFNotFound;
	e->bitrate_changed = false;
	pthread_mutex_unlock(&e->lock);
	if (as.key_frames == 0 && as.key_seconds == 0) as.key_seconds = 2;
	why = avc_open(&e->avc, &as);
	say("hakios: avc: a session of %dx%d, %s, %lld bits a second, %.3g pictures, a key picture every %d or %.3g s: %d\n", as.width, as.height,
	    as.baseline ? "baseline" : "high", (long long)e->avc.as.bitrate, e->avc.as.fps, as.key_frames, as.key_seconds, why);
	return why == 0 ? noErr : kVTVideoEncoderMalfunctionErr;
}

/* The track's description: the two parameter sets, the colours, and what the session adds of its own. */
static OSStatus
describe(struct encoder *e)
{
	uint8_t record[sizeof(e->avc.sps) + sizeof(e->avc.pps) + 32];
	const size_t bytes = avc_record(&e->avc, record, sizeof(record));
	CFDataRef data = bytes != 0 ? CFDataCreate(NULL, record, (CFIndex)bytes) : NULL;
	OSStatus status;

	if (data == NULL) return kVTVideoEncoderMalfunctionErr;
	const void *atom = CFSTR("avcC"), *value = data;
	CFDictionaryRef atoms = CFDictionaryCreate(NULL, &atom, &value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

	pthread_mutex_lock(&e->lock);
	const void *names[] = { kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, kCMFormatDescriptionExtension_ColorPrimaries,
		kCMFormatDescriptionExtension_TransferFunction, kCMFormatDescriptionExtension_YCbCrMatrix, kCMFormatDescriptionExtension_FullRangeVideo };
	const void *values[] = { atoms, text_or(e, kVTCompressionPropertyKey_ColorPrimaries, kCMFormatDescriptionColorPrimaries_ITU_R_709_2),
		text_or(e, kVTCompressionPropertyKey_TransferFunction, kCMFormatDescriptionTransferFunction_ITU_R_709_2),
		text_or(e, kVTCompressionPropertyKey_YCbCrMatrix, kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2),
		e->avc.as.full_range ? kCFBooleanTrue : kCFBooleanFalse };
	CFDictionaryRef extensions = CFDictionaryCreate(NULL, names, values, sizeof(names) / sizeof(names[0]), &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	pthread_mutex_unlock(&e->lock);
	status = create_description(e->session, kCMVideoCodecType_H264, e->size.width, e->size.height, extensions, &e->description);
	CFRelease(extensions);
	CFRelease(atoms);
	CFRelease(data);
	return status;
}

static OSStatus
wrap(struct encoder *e, const struct avc_coded *coded, const struct job *j, CMSampleBufferRef *out)
{
	const CMSampleTimingInfo timing = { .duration = j->duration, .presentationTimeStamp = j->at, .decodeTimeStamp = kCMTimeInvalid };
	const size_t size = coded->bytes;
	CMBlockBufferRef block = NULL;
	OSStatus status = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, size, NULL, NULL, 0, size, kCMBlockBufferAssureMemoryNowFlag, &block);

	if (status == noErr) status = CMBlockBufferReplaceDataBytes(coded->data, block, 0, size);
	if (status == noErr) status = CMSampleBufferCreateReady(NULL, block, e->description, 1, 1, &timing, 1, &size, out);
	if (block != NULL) CFRelease(block);
	if (status != noErr) return status;
	CFArrayRef each = CMSampleBufferGetSampleAttachmentsArray(*out, true);
	if (each != NULL && CFArrayGetCount(each) == 1) {
		CFMutableDictionaryRef a = (CFMutableDictionaryRef)(uintptr_t)CFArrayGetValueAtIndex(each, 0);

		if (!coded->key) CFDictionarySetValue(a, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
		CFDictionarySetValue(a, kCMSampleAttachmentKey_DependsOnOthers, coded->key ? kCFBooleanFalse : kCFBooleanTrue);
	}
	return noErr;
}

static OSStatus
code(struct encoder *e, const struct job *j, struct avc_coded *coded, CMSampleBufferRef *sample)
{
	const OSType format = CVPixelBufferGetPixelFormatType(j->picture);
	struct avc_picture p;
	int why;

	if (!e->open) {
		const OSStatus status = coder_open(e, format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);

		if (status != noErr) return status;
		e->open = true;
		e->first = j->at;
	}
	pthread_mutex_lock(&e->lock);
	const double bitrate = e->bitrate_changed ? number(e, kVTCompressionPropertyKey_AverageBitRate) : 0;
	e->bitrate_changed = false;
	pthread_mutex_unlock(&e->lock);
	if (bitrate > 0) avc_set_bitrate(&e->avc, (int64_t)bitrate);
	if (CVPixelBufferLockBaseAddress(j->picture, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return kVTVideoEncoderMalfunctionErr;
	p = (struct avc_picture) { CVPixelBufferGetBaseAddressOfPlane(j->picture, 0), CVPixelBufferGetBaseAddressOfPlane(j->picture, 1),
		CVPixelBufferGetBytesPerRowOfPlane(j->picture, 0), CVPixelBufferGetBytesPerRowOfPlane(j->picture, 1) };
	const double seconds = CMTimeGetSeconds(CMTimeSubtract(j->at, e->first));
	why = avc_encode(&e->avc, &p, seconds >= 0 ? seconds : 0, j->key, coded);
	CVPixelBufferUnlockBaseAddress(j->picture, kCVPixelBufferLock_ReadOnly);
	if (why != 0) {
		if (e->failed++ == 0) say("hakios: avc: picture %llu is not coded: %d\n", (unsigned long long)e->pictures, why);
		return kVTVideoEncoderMalfunctionErr;
	}
	if (coded->dropped) return noErr;
	if (e->description == NULL) {
		const OSStatus status = describe(e);

		if (status != noErr) return status;
	}
	return wrap(e, coded, j, sample);
}

static void
work(void *job)
{
	struct job *j = job;
	struct encoder *e = j->e;
	struct avc_coded coded = { 0 };
	CMSampleBufferRef sample = NULL;
	const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	const OSStatus status = code(e, j, &coded, &sample);
	const uint64_t took = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from;
	const OSStatus given = emit(e->session, j->frame, status, status == noErr && coded.dropped ? kVTEncodeInfo_FrameDropped : 0, sample);

	e->busy_ns += took;
	e->longest_ns = MAX(e->longest_ns, took);
	e->keys += coded.key;
	e->dropped += coded.dropped;
	e->bytes += coded.bytes;
	if (e->pictures++ == 0) {
		say("hakios: avc: the first picture: %d, %zu bytes in %.1f ms, given on: %d\n", (int)status, coded.bytes, took / 1e6, (int)given);
	}
	if (sample != NULL) CFRelease(sample);
	CVPixelBufferRelease(j->picture);
	dispatch_semaphore_signal(e->places);
	free(j);
}

static OSStatus
encode_frame(CMBaseObjectRef o, VTVideoEncoderFrame frame, CVPixelBufferRef picture, CMTime at, CMTime duration, CFDictionaryRef options, uint32_t *flags)
{
	struct encoder *e = of(o);
	const OSType format = picture != NULL ? CVPixelBufferGetPixelFormatType(picture) : 0;
	CFTypeRef key = options != NULL ? CFDictionaryGetValue(options, kVTEncodeFrameOptionKey_ForceKeyFrame) : NULL;
	struct job *j;

	if (e->session == NULL || e->queue == NULL) return kVTInvalidSessionErr;
	if ((format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange && format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) ||
	    CVPixelBufferGetWidth(picture) != (size_t)e->size.width || CVPixelBufferGetHeight(picture) != (size_t)e->size.height ||
	    (j = calloc(1, sizeof(*j))) == NULL) {
		if (e->failed++ == 0) say("hakios: avc: a picture of %zux%zu %08x for a session of %dx%d: refused\n", picture != NULL ? CVPixelBufferGetWidth(picture) : 0,
		    picture != NULL ? CVPixelBufferGetHeight(picture) : 0, (unsigned)format, e->size.width, e->size.height);
		return kVTParameterErr;
	}
	*j = (struct job) { e, frame, CVPixelBufferRetain(picture), at, duration, key != NULL && CFEqual(key, kCFBooleanTrue) };
	dispatch_semaphore_wait(e->places, DISPATCH_TIME_FOREVER);
	dispatch_async_f(e->queue, j, work);
	if (flags != NULL) *flags |= kVTEncodeInfo_Asynchronous;
	return noErr;
}

static void
nothing(void *none)
{
	(void)none;
}

/* Pictures come out in their order, so whichever time is asked for, all that are in are finished. */
static OSStatus
complete_frames(CMBaseObjectRef o, CMTime until)
{
	struct encoder *e = of(o);

	(void)until;
	if (e->queue != NULL) dispatch_sync_f(e->queue, NULL, nothing);
	return noErr;
}

static OSStatus
start_session(CMBaseObjectRef o, VTVideoEncoderSession session, CMVideoDimensions size, CFDictionaryRef source)
{
	struct encoder *e = of(o);
	const int32_t formats[] = { kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange }, align = 64;
	OSStatus status;

	(void)source;
	if (size.width < 16 || size.height < 16 || size.width > 4096 || size.height > 4096 || ((size.width | size.height) & 1) != 0) {
		say("hakios: avc: no session of %dx%d: not a size openh264 takes\n", size.width, size.height);
		return kVTParameterErr;
	}
	e->session = session;
	e->size = size;
	CFNumberRef one[] = { CFNumberCreate(NULL, kCFNumberSInt32Type, &formats[0]), CFNumberCreate(NULL, kCFNumberSInt32Type, &formats[1]) };
	CFNumberRef w = CFNumberCreate(NULL, kCFNumberSInt32Type, &size.width), h = CFNumberCreate(NULL, kCFNumberSInt32Type, &size.height),
	    a = CFNumberCreate(NULL, kCFNumberSInt32Type, &align);
	CFArrayRef list = CFArrayCreate(NULL, (const void **)one, 2, &kCFTypeArrayCallBacks);
	CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	const void *names[] = { kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferBytesPerRowAlignmentKey,
		kCVPixelBufferIOSurfacePropertiesKey };
	const void *values[] = { list, w, h, a, empty };
	CFDictionaryRef wanted = CFDictionaryCreate(NULL, names, values, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

	status = set_attributes(session, wanted);
	CFRelease(wanted), CFRelease(empty), CFRelease(list), CFRelease(a), CFRelease(h), CFRelease(w), CFRelease(one[1]), CFRelease(one[0]);
	say("hakios: avc: a session of %dx%d begins: %d\n", size.width, size.height, (int)status);
	return status;
}

/* ---- the object ------------------------------------------------------------------------------------ */

static OSStatus
invalidate(CMBaseObjectRef o)
{
	struct encoder *e = of(o);

	if (e->queue != NULL) dispatch_sync_f(e->queue, NULL, nothing);
	if (e->session != NULL && !e->open) say("hakios: avc: the session of %dx%d ends without a picture\n", e->size.width, e->size.height);
	if (e->open) {
		say("hakios: avc: %llu pictures of %dx%d (%llu keys, %llu left out, %llu failed), %llu bytes, %.1f ms each, the longest %.1f; "
		    "chroma split %llu bytes each\n", (unsigned long long)e->pictures, e->size.width, e->size.height, (unsigned long long)e->keys,
		    (unsigned long long)e->dropped, (unsigned long long)e->failed, (unsigned long long)e->bytes,
		    e->pictures != 0 ? e->busy_ns / 1e6 / e->pictures : 0, e->longest_ns / 1e6,
		    (unsigned long long)(e->avc.pictures != 0 ? e->avc.split_bytes / e->avc.pictures : 0));
		avc_close(&e->avc);
		e->open = false;
	}
	e->session = NULL;
	if (e->description != NULL) {
		CFRelease(e->description);
		e->description = NULL;
	}
	return noErr;
}

static void
finalize(CMBaseObjectRef o)
{
	struct encoder *e = of(o);

	invalidate(o);
	if (e->queue != NULL) dispatch_release(e->queue);
	if (e->places != NULL) dispatch_release(e->places);
	if (e->properties != NULL) CFRelease(e->properties);
	e->properties = NULL;
	pthread_mutex_destroy(&e->lock);
}

static CFStringRef
describe_object(CMBaseObjectRef o)
{
	return CFStringCreateWithFormat(NULL, NULL, CFSTR("<libhakios.avc %p>"), (void *)o);
}

static const struct base_class base = {
	.version = 1, .storage_size = sizeof(struct encoder), .invalidate = invalidate, .finalize = finalize,
	.copy_debug_description = describe_object, .copy_property = copy_property, .set_property = set_property,
};
static const struct encoder_class derived = {
	.version = 3, .start_session = start_session, .encode_frame = encode_frame, .complete_frames = complete_frames, .copy_supported = copy_supported,
};
static const struct vtable table = { NULL, &base, &derived, NULL };

static void
find(void *none)
{
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);

	(void)none;
	derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
	derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	class_id = dlsym(vt, "VTVideoEncoderGetClassID");
	set_attributes = dlsym(vt, "VTEncoderSessionSetPixelBufferAttributes");
	create_description = dlsym(vt, "VTEncoderSessionCreateVideoFormatDescription");
	emit = dlsym(vt, "VTEncoderSessionEmitEncodedFrame");
}

__attribute__((visibility("default"))) OSStatus hakios_avc_create_instance(CMVideoCodecType, CFAllocatorRef, CMBaseObjectRef *);

/* What VideoToolbox calls for a session (VTRegisterVideoEncoderWithInfo). */
OSStatus
hakios_avc_create_instance(CMVideoCodecType codec, CFAllocatorRef allocator, CMBaseObjectRef *out)
{
	static dispatch_once_t once;
	CMBaseObjectRef o = NULL;
	struct encoder *e;
	OSStatus status;

	dispatch_once_f(&once, NULL, find);
	if (out == NULL || codec != kCMVideoCodecType_H264 || derived_create == NULL || derived_storage == NULL || class_id == NULL ||
	    set_attributes == NULL || create_description == NULL || emit == NULL) {
		return kVTCouldNotFindVideoEncoderErr;
	}
	*out = NULL;
	status = derived_create(allocator, &table, class_id(), &o);
	if (status != noErr || o == NULL) return status != noErr ? status : kVTAllocationFailedErr;
	e = of(o);
	memset(e, 0, sizeof(*e));
	pthread_mutex_init(&e->lock, NULL);
	e->queue = dispatch_queue_create("hakios.avc", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
	e->places = dispatch_semaphore_create(WAITING);
	e->properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (e->queue == NULL || e->places == NULL || e->properties == NULL) {
		CFRelease(o);
		return kVTAllocationFailedErr;
	}
	*out = o;
	return noErr;
}