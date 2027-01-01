/*
 * The phone's cameras as iOS's capture stack wants them: a FigCaptureDevice with two FigCaptureStreams,
 * the wide camera as the back camera and the front one as the front camera, made for mediaserverd's
 * BWFigCaptureDeviceVendor in place of the device Apple's H10ISP.mediacapture makes of the iPhone's ISP
 * (part of libhakios.media.dylib; inject_media.c gives the vendor our device's create function when
 * the kernel has a camera: cam=5).
 *
 * Both are CoreMedia "derived objects" (CMDerivedObjectCreate): a table of functions for the base
 * class (properties) and one for the device or stream class, as H10ISP's are laid out in iOS 16.5:
 *   device  RequestStreams, RelinquishStreams (and a processing session and Pearl calibration, not here)
 *   stream  Start, Stop, AddAttachmentsToSampleBuffer
 * A stream's frames go to the capture graph through the blocks it is given in its property
 * "VideoOutputHandlers" ({ output: { PixelBufferHandler: ^(CVPixelBufferRef, CMTime) } }), for the
 * outputs "VideoOutputConfigurations" describes (the graph's own buffer pools) and "VideoOutputsEnabled"
 * switches on. A frame: read from the kernel's /dev/hakios-camera (RAW10), made into a picture by
 * camera_isp.c (exposure, white balance kept to the sensor's reference lights, the colour matrix and
 * lens shading of the camera's own tuning, gamma, zoom), one pixel buffer for each output, with the
 * metadata the graph keeps its frame statistics and its zoom by. The kernel gives one sensor's frames
 * at a time: a stream that starts stops the other's frames and has the kernel change sensors.
 *
 * The formats the streams offer are named as the iPhone X's cameras' are in CMCapture's
 * D22/AVCaptureSession.plist (FigCaptureStreamFormats, by the sensor sizes and frame rates the plist
 * matches them by), so that their AVCaptureDevice formats and session presets resolve: the pictures
 * are scaled from the sensor's frames to whatever size is asked for.
 *
 * The shutter: StillImageCaptureNow asks for one frame of the whole sensor on the StillImage output
 * (the time machine's TimeMachineSuspendNow/ResumeNow are taken and ignored). Focus, where there is
 * a lens motor (the wide camera's): by contrast, continuous, and on the window a tap gives (af_frame()).
 *
 * Everything asked of the device and the streams that is not answered here is said in mediaserverd's
 * log ("hakios: camera: ..."), once per property.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "camera_isp.h"

/* boot-arg NAME=N (N at the start of the words or after a space), or otherwise */
static unsigned
boot_arg_number(const char *name, unsigned otherwise)
{
	char args[1100] = "";
	size_t n = sizeof(args) - 1, len = strlen(name);

	if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) != 0) {
		return otherwise;
	}
	for (char *p = strstr(args, name); p != NULL; p = strstr(p + 1, name)) {
		if ((p == args || p[-1] == ' ') && p[len] == '=') {
			return (unsigned)strtoul(p + len + 1, NULL, 10);
		}
	}
	return otherwise;
}

static bool
continuous_ae_requested(void)
{
	char args[1100] = "";
	size_t n = sizeof(args) - 1;

	return sysctlbyname("kern.bootargs", args, &n, NULL, 0) == 0 && isp_ae30_requested(args);
}

void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

void
hakios_camera_say(const char *format, ...)
{
	char line[400];
	va_list ap;
	int n = snprintf(line, sizeof(line), "hakios: camera: ");

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	write(2, line, (size_t)n);
	/*
	 * (and into /var/tmp/hakios-camera.log, with the time: the console's lines reach the computer only with the loader's
	 * log at the run's end, of which the middle of a long run is not kept -- 11-15's camera timings were lost so --
	 * while this file can be read over usbsh at any time; RAM, gone with the run; cut back past 1 MB)
	 */
	static int file = -1;
	static bool tried;

	if (!tried) {
		tried = true;
		file = open("/var/tmp/hakios-camera.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
	}
	if (file >= 0) {
		char stamp[32];
		struct timespec t;

		if (lseek(file, 0, SEEK_END) > 1024 * 1024) {
			ftruncate(file, 0);
		}
		clock_gettime(CLOCK_MONOTONIC, &t);
		int m = snprintf(stamp, sizeof(stamp), "[%ld.%03ld] ", (long)t.tv_sec, t.tv_nsec / 1000000);

		write(file, stamp, (size_t)m);
		write(file, line, (size_t)n);
	}
}
#define say hakios_camera_say

/* ---- CoreMedia's derived objects, as iOS 16.5 lays them out ---------------------------------------- */

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const void *CMBaseClassID;

struct base_class {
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
struct device_class {
	uint64_t        version;                /* 3 */
	void *          processing_session_create;
	OSStatus        (*request_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	OSStatus        (*relinquish_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	void *          pearl_calibration;
};
struct stream_class {
	uint64_t        version;                /* 2 */
	OSStatus        (*start)(CMBaseObjectRef);
	OSStatus        (*stop)(CMBaseObjectRef);
	OSStatus        (*add_attachments)(CMBaseObjectRef, CMSampleBufferRef, CFDictionaryRef);
};
struct vtable {
	const void *    reserved;
	const struct base_class *base;
	const void *    derived;
};

#define ERR_PARAM               (-12780)
#define ERR_NOT_AVAILABLE       (-12783)
#define ERR_UNSUPPORTED         (-12782)

static OSStatus (*derived_create)(CFAllocatorRef, const struct vtable *, CMBaseClassID, CMBaseObjectRef *);
static void *(*derived_storage)(CMBaseObjectRef);
static CMBaseClassID (*device_class_id)(void);
static CMBaseClassID (*stream_class_id)(void);
static CFStringRef port_back;           /* kFigCapturePortType_BackFacingCamera */
static CFStringRef port_front;          /* kFigCapturePortType_FrontFacingCamera */

/*
 * The frames' metadata: what H10ISP's stream attaches to every frame (a dictionary under
 * kFigCaptureSampleBufferAttachmentKey_MetadataDictionary, through the stream's
 * AddAttachmentsToSampleBuffer when the graph defers it), and what the capture device keeps its frame
 * statistics of. -[BWFrameStatisticsByPortType updateWithFrameMetadata:updateFocusDistance:] counts
 * a frame only for a buffer that has it, and -[BWFigVideoCaptureDevice
 * _stillImageCaptureInProgressSubstateForFrameStatisticsByPortType:...] puts a standard photograph
 * off until more than four frames have been counted (then only while AFStatus is 2, a coarse focus
 * scan): without it the shutter's capture was put off on every frame (the retry in
 * _updateStateUsingVideoSampleBuffer:fromCaptureStream:), for ever, and StillImageCaptureNow never
 * came. The dictionary goes on the pixel buffer too, and mutable, as the ISP's does: FigImageControl_Focus
 * (the device's camera controls, on every frame once the sample buffer has metadata) reads it from
 * the pixel buffer with no check that it is there -- CFDictionaryGetValue(NULL, ...): mediaserverd
 * died of SIGSEGV -- and adds its own keys to it. The keys are CoreMedia's; the values come from the
 * frame's header and our ISP's levels, in Apple's units where they are known (the exposure in seconds,
 * gains with 256 for 1x); lux and SNR are rough.
 */
enum {
	MD_PORT, MD_PTS, MD_EXPOSURE, MD_AGC, MD_ISP_DGAIN, MD_SENSOR_DGAIN, MD_ISO_BASE, MD_FRAME_RATE, MD_LUX, MD_SNR,
	MD_AF_STATUS, MD_FOCUSING, MD_AE_STABLE, MD_AE_LOCKED, MD_AWB_STABLE, MD_AWB_LOCKED, MD_AF_LOCKED, MD_ZOOM,
	MD_AF_STABLE, MD_FOCUS_PEAKS, MD_FOCUS_POSITION, MD_KEYS
};
static const char *const md_names[MD_KEYS] = {
	"kFigCaptureStreamMetadata_PortType", "kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp",
	"kFigCaptureStreamMetadata_ExposureTime", "kFigCaptureStreamMetadata_AGC", "kFigCaptureStreamMetadata_ispDGain",
	"kFigCaptureStreamMetadata_sensorDGain", "kFigCaptureStreamMetadata_ISOBase", "kFigCaptureStreamMetadata_CurrentFrameRate",
	"kFigCaptureStreamMetadata_LuxLevel", "kFigCaptureStreamMetadata_NormalizedSNR", "kFigCaptureStreamMetadata_AFStatus",
	"kFigCaptureStreamMetadata_FocusingMethod", "kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AELocked",
	"kFigCaptureStreamMetadata_AWBStable", "kFigCaptureStreamMetadata_AWBLocked", "kFigCaptureStreamMetadata_AFLocked",
	"kFigCaptureStreamMetadata_ZoomFactor",
	/* (af_status=2 only: what FigImageControl_Focus needs to call a tap's focus done -- see af_status_report) */
	"kFigCaptureStreamMetadata_AFStable", "kFigCaptureStreamMetadata_FocusPeakSumArray",
	"kFigCaptureStreamMetadata_CurrentFocusPosition",
};
static CFStringRef md_key[MD_KEYS];
static CFStringRef md_attachment;       /* kFigCaptureSampleBufferAttachmentKey_MetadataDictionary */

static bool
find_functions(void)
{
	CFStringRef *port;

	derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
	derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	device_class_id = dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID");
	stream_class_id = dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID");
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingCamera");
	port_back = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_FrontFacingCamera");
	port_front = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	md_attachment = port != NULL ? *port : NULL;
	for (int i = 0; i < MD_KEYS; i++) {
		port = dlsym(RTLD_DEFAULT, md_names[i]);
		md_key[i] = port != NULL ? *port : NULL;
		if (md_key[i] == NULL) {
			say("%s is not there: the frames' metadata go without it", md_names[i]);
		}
	}
	if (md_attachment == NULL || md_key[MD_PORT] == NULL) {
		say("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary or the port's key is not there: frames without "
		    "metadata, and the shutter will wait for ever");
		md_attachment = NULL;
	}
	if (derived_create == NULL || derived_storage == NULL || device_class_id == NULL || stream_class_id == NULL || port_back == NULL ||
	    port_front == NULL) {
		say("CoreMedia's or CMCapture's functions are not there: no camera");
		return false;
	}
	return true;
}

/* ---- what is asked and not answered: said once per name ------------------------------------------- */

static CFMutableSetRef said_names;
static pthread_mutex_t said_lock = PTHREAD_MUTEX_INITIALIZER;

static void
say_value(const char *what, CFStringRef key, CFTypeRef value)
{
	char name[160] = "?", text[300] = "";

	CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
	if (value != NULL) {
		CFStringRef d = CFCopyDescription(value);

		CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8);
		CFRelease(d);
		for (char *c = text; *c; c++) {
			*c = *c == '\n' ? ' ' : *c;
		}
	}
	say("%s %s%s%s", what, name, value ? " = " : "", text);
}

static void
say_once(const char *what, CFStringRef key, CFTypeRef value)
{
	CFStringRef tag = CFStringCreateWithFormat(NULL, NULL, CFSTR("%s %@"), what, key);

	pthread_mutex_lock(&said_lock);
	if (said_names == NULL) {
		said_names = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	bool first = !CFSetContainsValue(said_names, tag);

	CFSetAddValue(said_names, tag);
	pthread_mutex_unlock(&said_lock);
	CFRelease(tag);
	if (first) {
		say_value(what, key, value);
	}
}

/* ---- numbers and dictionaries ---------------------------------------------------------------------- */

static CFNumberRef
number_i(int64_t v)
{
	return CFNumberCreate(NULL, kCFNumberSInt64Type, &v);
}

static CFNumberRef
number_f(double v)
{
	return CFNumberCreate(NULL, kCFNumberDoubleType, &v);
}

static void
put(CFMutableDictionaryRef d, const char *key, CFTypeRef value)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);

	CFDictionarySetValue(d, k, value);
	CFRelease(k);
	CFRelease(value);
}

static CFDictionaryRef
new_dict(void)
{
	return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static bool
key_is(CFStringRef key, const char *name)
{
	char buffer[128];

	return CFStringGetCString(key, buffer, sizeof(buffer), kCFStringEncodingUTF8) && strcmp(buffer, name) == 0;
}

/* ---- what the device and the stream say they have ---------------------------------------------------- */

/*
 * The capture stack asks only for the properties an object lists in its "SupportedPropertiesDictionary"
 * ({ name: { PropertyType, ReadWriteStatus } }). Listed here: what is answered, and what is taken
 * (and, for now, mostly not acted on) without failing the graph that sets it.
 */
struct prop {
	const char *name, *type, *access;
};

static const struct prop stream_props[] = {
	{ "PortType", "String", "ReadOnly" }, { "UniqueID", "String", "ReadOnly" }, { "NonLocalizedName", "String", "ReadOnly" },
	{ "SupportedFormatsArray", "Collection", "ReadOnly" }, { "FocalLength", "Number", "ReadOnly" },
	{ "LensFNumber", "Number", "ReadOnly" }, { "PixelSize", "Number", "ReadOnly" },
	{ "MaxZoomFactor", "Number", "ReadOnly" }, { "SupportedColorSpaces", "Collection", "ReadOnly" },
	{ "HasAutoFocusPositionSensor", "Boolean", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" },
	{ "FormatIndex", "Number", "ReadWrite" }, { "MinimumFrameRate", "Number", "ReadWrite" }, { "MaximumFrameRate", "Number", "ReadWrite" },
	{ "MaximumAllowedFrameRate", "Number", "ReadWrite" }, { "VideoOutputConfigurations", "Collection", "ReadWrite" },
	{ "VideoOutputsEnabled", "Collection", "ReadWrite" }, { "VideoOutputHandlers", "Collection", "WriteOnly" },
	{ "DeferAdditionOfAttachments", "Boolean", "ReadWrite" }, { "TorchLevel", "Number", "ReadWrite" },
	{ "HighCurrentTorchEnabled", "Boolean", "ReadWrite" }, { "ColorSpace", "Number", "ReadWrite" }, { "ZoomFactor", "Number", "ReadWrite" },
	{ "ExposureBias", "Number", "ReadWrite" }, { "DeviceOrientation", "Number", "ReadWrite" }, { "FlashMode", "Number", "ReadWrite" },
	{ "StillImageCaptureNow", "Collection", "WriteOnly" }, { "LockAENow", "Boolean", "WriteOnly" }, { "UnlockAENow", "Boolean", "WriteOnly" },
	{ "LockAWBNow", "Boolean", "WriteOnly" }, { "UnlockAWBNow", "Boolean", "WriteOnly" }, { "MaxIntegrationTime", "Number", "ReadWrite" },
	{ "AEMaxGain", "Number", "ReadWrite" }, { "AEMinGain", "Number", "ReadWrite" }, { "FaceDetectionEnabled", "Boolean", "ReadWrite" },
	{ "VideoRecordingInProgress", "Boolean", "ReadWrite" }, { "MemoryPoolID", "Number", "ReadWrite" },
	{ "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite" }, { "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite" },
	{ "MultipleOutputSupportEnabled", "Boolean", "ReadWrite" }, { "VideoOutputsColorInfo", "Collection", "ReadWrite" },
	{ "RegionOfInterestForCameraControls", "Collection", "ReadWrite" }, { "AEMeteringMode", "Number", "ReadWrite" },
	{ "MaxFrameCoalescingDuration", "Number", "ReadWrite" }, { "LimitAERange", "Boolean", "ReadWrite" },
	{ "TimeMachineSuspendNow", "Boolean", "WriteOnly" }, { "TimeMachineResumeNow", "Boolean", "WriteOnly" },
	/* focus (the wide camera's lens motor; see af_frame()) */
	{ "AutoFocusNow", "Collection", "WriteOnly" }, { "ContinuousAutoFocusNow", "Collection", "WriteOnly" },
	{ "FocusNow", "Collection", "WriteOnly" }, { "PeakTrackingFocusNow", "Collection", "WriteOnly" },
	{ "LockAFNow", "Boolean", "WriteOnly" }, { "ManualFocusNow", "Collection", "WriteOnly" },
	{ "AFWindowParams", "Collection", "ReadWrite" }, { "AutoFocusMode", "Number", "ReadWrite" },
}, device_props[] = {
	{ "StreamArray", "Collection", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" }, { "ClientIsActive", "Boolean", "ReadWrite" },
	{ "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly" }, { "MemoryPoolID", "Number", "ReadWrite" },
};

static CFDictionaryRef
supported(const struct prop *p, size_t n)
{
	CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict();

	for (size_t i = 0; i < n; i++) {
		CFMutableDictionaryRef one = (CFMutableDictionaryRef)new_dict();

		put(one, "PropertyType", CFStringCreateWithCString(NULL, p[i].type, kCFStringEncodingUTF8));
		put(one, "ReadWriteStatus", CFStringCreateWithCString(NULL, p[i].access, kCFStringEncodingUTF8));
		put(all, p[i].name, one);
	}
	return all;
}

/* ---- the formats ----------------------------------------------------------------------------------- */

#define PF_420F         0x34323066      /* '420f' */
#define PF_420V         0x34323076      /* '420v' */
#define PF_BGRA         0x42475241      /* 'BGRA' */

static CFDictionaryRef
output_info(int width, int height)
{
	CFMutableDictionaryRef o = (CFMutableDictionaryRef)new_dict();
	CFNumberRef pf[3] = { number_i(PF_420F), number_i(PF_420V), number_i(PF_BGRA) };
	CFArrayRef pfs = CFArrayCreate(NULL, (const void **)pf, 3, &kCFTypeArrayCallBacks);

	for (int i = 0; i < 3; i++) {
		CFRelease(pf[i]);
	}
	put(o, "SupportedPixelFormats", pfs);
	put(o, "NativeWidth", number_i(width));
	put(o, "NativeHeight", number_i(height));
	put(o, "MaxDownscaleFactor", number_f(32));
	put(o, "MaxScaleFactor", number_f(1));
	put(o, "MinScaleFactor", number_f(1.0 / 32));
	put(o, "OutputWidthAlignmentRequirement", number_i(16));
	return o;
}

static CFDictionaryRef
format(int sensor_width, int sensor_height, int max_fps, bool binned, double fov)
{
	CFMutableDictionaryRef f = (CFMutableDictionaryRef)new_dict(), outputs = (CFMutableDictionaryRef)new_dict();
	CMVideoFormatDescriptionRef fd = NULL;

	CMVideoFormatDescriptionCreate(NULL, PF_420F, sensor_width, sensor_height, NULL, &fd);
	if (fd != NULL) {
		put(f, "FormatDescription", fd);
	}
	put(f, "VideoMinFrameRate", number_f(2));
	put(f, "VideoMaxFrameRate", number_f(max_fps));
	put(f, "VideoIsBinned", CFRetain(binned ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "VideoBinningFactorHorizontal", number_i(binned ? 2 : 1));
	put(f, "VideoBinningFactorVertical", number_i(binned ? 2 : 1));
	put(f, "VideoFieldOfView", number_f(fov));
	put(f, "VideoMinIntegrationTime", number_i(100));
	put(f, "VideoMaxIntegrationTime", number_i(1000000 / 15));
	put(f, "VideoRawBitDepth", number_i(10));
	put(f, "VideoMaxWidth", number_i(sensor_width));
	put(f, "VideoMaxHeight", number_i(sensor_height));
	put(f, "Experimental", CFRetain(kCFBooleanFalse));
	put(f, "SensorWidth", number_i(sensor_width));
	put(f, "SensorHeight", number_i(sensor_height));
	put(f, "ISOBase", number_f(32));
	put(f, "DefaultAEMaxGain", number_f(64));

	/*
	 * The sensor crop geometry the capture-graph builder reads off this format to resolve non-zero
	 * output dimensions (confirmed by a hook: -[FigCaptureSourceVideoFormat sensorCropDimensions] /
	 * postGDCCropDimensions] return these). Everything spans the full sensor: no GDC crop.
	 */
	put(f, "SensorCropWidth", number_i(sensor_width));
	put(f, "SensorCropHeight", number_i(sensor_height));
	put(f, "PreGDCSensorCropWidth", number_i(sensor_width));
	put(f, "PreGDCSensorCropHeight", number_i(sensor_height));
	put(f, "PostGDCCropWidth", number_i(sensor_width));
	put(f, "PostGDCCropHeight", number_i(sensor_height));
	put(f, "GeometricDistortionCorrectedNativeWidth", number_i(sensor_width));
	put(f, "GeometricDistortionCorrectedNativeHeight", number_i(sensor_height));

	put(outputs, "PrimaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "SecondaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "StillImage", output_info(sensor_width, sensor_height));
	put(f, "SupportedOutputs", outputs);
	return f;
}

/* ---- the stream ------------------------------------------------------------------------------------- */

#define HELD    3               /* the moving pictures kept from the pool after they are given (see give) */

struct output {
	const char *    name;
	CFDictionaryRef config;                 /* from VideoOutputConfigurations */
	bool            enabled;
	void *          handler;                /* a block: ^(CVPixelBufferRef, CMTime) */
	bool            said_shape;
	uint64_t        delivered, refused;
	CVPixelBufferRef held[HELD];            /* the pictures given last, kept from the pool (see give) */
	unsigned        held_next;
	bool            said_pool;
	uint64_t        session;                /* pictures given since the graph last started the stream */
	/* (the "time a frame, by output" line's, over the same frames: see give_frame) */
	uint32_t        width, height, format;  /* the last picture's */
	uint32_t        win_given, win_scaled, win_skipped;
	uint64_t        win_time;               /* making and giving them, in mach time */
};

static void let_go(struct output *out);

#define OUTPUTS 3
static const char *const output_names[OUTPUTS] = { "PrimaryScaler", "SecondaryScaler", "StillImage" };

#define MAX_ZOOM        16              /* (the most the iPhone X's wide camera zooms digitally) */

/*
 * The device's cameras, a stream each, as the iPhone X's are in CMCapture's D22/AVCaptureSession.plist
 * (its devices' uniqueIDs, and the stream formats its formats and presets are matched to by sensor size
 * and frame rate): the wide camera as the back camera, the front one as the front camera. The kernel
 * gives one sensor's frames at a time; a stream's frames start with its own sensor's (see worker()).
 */
static const struct camera {
	uint32_t        sensor;         /* the kernel's (the frames' sensor, HAKIOS_CAMERA_SENSOR) */
	const char      *name, *unique_id;
	bool            turned;         /* its sensor the other way up from the iPhone's: the pictures turned half round */
	double          focal_length, f_number, pixel_size, fov;
	int             formats[2][3];  /* sensor width, height, frames a second of "Photo" and of a video format */
} cameras[2] = {
	{ 1, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", false, 4.0, 1.8, 1.22, 65.0,
	  { { 4032, 3024, 30 }, { 4224, 2376, 60 } } },        /* "Photo", "Video-60" */
	{ 2, "Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1", true, 2.87, 2.2, 1.0, 70.0,
	  { { 3088, 2320, 30 }, { 3840, 2160, 30 } } },        /* "Photo", "Video-30" */
};

struct stream {
	CFArrayRef      formats;
	CFDictionaryRef supported;
	CFDictionaryRef colour_info;    /* from VideoOutputsColorInfo */
	CFDictionaryRef metadata;       /* the last frame's (frame_metadata()), for a buffer that has none of its own */
	pthread_mutex_t metadata_lock;  /* (not `lock': AddAttachmentsToSampleBuffer may come while a frame is given out) */
	unsigned        stills_wanted;  /* photographs asked for by StillImageCaptureNow, not yet given */
	int             format_index;
	_Atomic double  min_fps, max_fps;       /* the worker also reads MaximumFrameRate */
	float           zoom;           /* ZoomFactor: the picture is the middle 1/zoom of the sensor each way */
	const struct camera *camera;
	CFStringRef     port;
	bool            af_now;         /* a focus asked for (AutoFocusNow and the like): a search at the next frame */
	bool            af_locked;      /* LockAFNow: no search but one asked for */
	float           af_window[4];   /* AFWindowParams: where to focus, as fractions of the frame (x0, y0, x1, y1) */
	struct output   out[OUTPUTS];
	pthread_mutex_t lock;
	pthread_t       worker;
	volatile bool   running;
	volatile bool   graph_running;  /* the capture graph has started this stream: frames may be given out */
	bool            worker_started;
	int             torch;
	uint64_t        frames, stills_given;
};

static struct stream *
stream_of(CMBaseObjectRef o)
{
	return derived_storage(o);
}

static int
output_index(CFStringRef name)
{
	for (int i = 0; i < OUTPUTS; i++) {
		if (key_is(name, output_names[i])) {
			return i;
		}
	}
	return -1;
}

static OSStatus
stream_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct stream *s = stream_of(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "PortType")) {
		value = CFRetain(s->port);
	} else if (key_is(key, "UniqueID") || key_is(key, "ModelID")) {
		value = CFStringCreateWithCString(NULL, s->camera->unique_id, kCFStringEncodingUTF8);
	} else if (key_is(key, "NonLocalizedName") || key_is(key, "LocalizedName")) {
		value = CFStringCreateWithCString(NULL, s->camera->name, kCFStringEncodingUTF8);
	} else if (key_is(key, "Manufacturer")) {
		value = CFRetain(CFSTR("Apple Inc."));
	} else if (key_is(key, "SupportedFormatsArray")) {
		value = CFRetain(s->formats);
	} else if (key_is(key, "FormatIndex")) {
		value = number_i(s->format_index);
	} else if (key_is(key, "MinimumFrameRate")) {
		value = number_f(s->min_fps);
	} else if (key_is(key, "MaximumFrameRate")) {
		value = number_f(s->max_fps);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "TorchLevel") || key_is(key, "ExposureBias")) {
		value = number_f(0);
	} else if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled")) {
		/*
		 * ReadWrite, but the capture-graph builder READS these back while it builds the graph
		 * (BWMultiStreamCameraSourceNode's _updateOutputsStorage does a getProperty: for
		 * VideoOutputConfigurations, not IfSupported:), and a failed read tears the graph down. Return
		 * what each output holds now.
		 */
		bool configs = key_is(key, "VideoOutputConfigurations");
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)new_dict();

		pthread_mutex_lock(&s->lock);
		for (int i = 0; i < OUTPUTS; i++) {
			CFStringRef name = CFStringCreateWithCString(NULL, output_names[i], kCFStringEncodingUTF8);

			if (configs) {
				if (s->out[i].config != NULL) {
					CFDictionarySetValue(d, name, s->out[i].config);
				}
			} else {
				CFDictionarySetValue(d, name, s->out[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
			}
			CFRelease(name);
		}
		pthread_mutex_unlock(&s->lock);
		value = d;
	} else if (key_is(key, "VideoOutputsColorInfo")) {
		/*
		 * ReadWrite, and the capture graph READS it before it starts the session:
		 * -[BWMultiStreamCameraSourceNode _verifyColorSpacePropertiesForAllOutputs] does a
		 * getProperty:error: for it, and an error there fails the session's transition to running
		 * and tears the whole graph down again. What it holds matters only for an output whose
		 * colour space is not sRGB (_verifyColorSpacePropertiesForOutputID: returns at once when
		 * the output's colour space is 0), and sRGB is the only one this stream offers, so what
		 * the graph set is given back as it is.
		 */
		pthread_mutex_lock(&s->lock);
		value = s->colour_info != NULL ? CFRetain(s->colour_info) : new_dict();
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(s->supported);
	} else if (key_is(key, "FocalLength")) {
		value = number_f(s->camera->focal_length);     /* (the iPhone X's cameras', in millimetres) */
	} else if (key_is(key, "LensFNumber")) {
		value = number_f(s->camera->f_number);
	} else if (key_is(key, "PixelSize")) {
		/*
		 * The capture-graph builder REQUIRES this of the stream: -[BWFigVideoCaptureStream
		 * initWithCaptureStream:...] does a getProperty: (not IfSupported:) for it, and without it the
		 * init fails, so FigVideoCaptureSourcesActivateAndCreateDevices errors and the graph is never
		 * built. The sensor's pixel pitch in micrometres (the iPhone X cameras'); any value in
		 * (0, 100) is accepted.
		 */
		value = number_f(s->camera->pixel_size);
	} else if (key_is(key, "MaxZoomFactor")) {
		value = number_f(MAX_ZOOM);
	} else if (key_is(key, "ZoomFactor")) {
		value = number_f(s->zoom);
	} else if (key_is(key, "SupportedColorSpaces")) {
		CFNumberRef srgb = number_i(0);

		value = CFArrayCreate(NULL, (const void **)&srgb, 1, &kCFTypeArrayCallBacks);
		CFRelease(srgb);
	} else if (key_is(key, "ColorSpace") || key_is(key, "DeviceOrientation") || key_is(key, "FlashMode")) {
		value = number_i(0);
	} else if (key_is(key, "HasAutoFocusPositionSensor") || key_is(key, "HighCurrentTorchEnabled") ||
	    key_is(key, "DeferAdditionOfAttachments")) {
		value = CFRetain(kCFBooleanFalse);
	} else {
		say_once("stream: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static void torch_set(struct stream *s, CFTypeRef value);

static double
dict_number(CFDictionaryRef d, const char *name, double otherwise)
{
	CFStringRef k = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	double n = otherwise;

	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberDoubleType, &n);
	}
	return n;
}

/* AFWindowParams: the first window, as fractions of the frame; none (or not one) is the middle */
static void
af_window(struct stream *s, CFTypeRef value)
{
	CFDictionaryRef w = NULL;
	double x0, y0, width, height;

	if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() && CFArrayGetCount(value) > 0) {
		w = CFArrayGetValueAtIndex(value, 0);
	}
	if (w == NULL || CFGetTypeID(w) != CFDictionaryGetTypeID() || (width = dict_number(w, "width", 0)) <= 0 ||
	    (height = dict_number(w, "height", 0)) <= 0) {
		s->af_window[0] = s->af_window[1] = 0.3f;
		s->af_window[2] = s->af_window[3] = 0.7f;
		return;
	}
	x0 = dict_number(w, "hStart", 0) / 1000;
	y0 = dict_number(w, "vStart", 0) / 1000;
	width /= 1000;
	height /= 1000;
	/* (at least a tenth of the frame each way, about the middle of what was asked) */
	if (width < 0.1) {
		x0 -= (0.1 - width) / 2;
		width = 0.1;
	}
	if (height < 0.1) {
		y0 -= (0.1 - height) / 2;
		height = 0.1;
	}
	x0 = x0 < 0 ? 0 : x0 + width > 1 ? 1 - width : x0;
	y0 = y0 < 0 ? 0 : y0 + height > 1 ? 1 - height : y0;
	s->af_window[0] = (float)x0;
	s->af_window[1] = (float)y0;
	s->af_window[2] = (float)(x0 + width);
	s->af_window[3] = (float)(y0 + height);
}

static OSStatus
stream_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct stream *s = stream_of(o);

	if (key_is(key, "FormatIndex")) {
		int64_t i = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberSInt64Type, &i);
		}
		if (i < 0 || i >= CFArrayGetCount(s->formats)) {
			return ERR_PARAM;
		}
		s->format_index = (int)i;
		say("stream: format %lld", (long long)i);
		return 0;
	}
	if (key_is(key, "ZoomFactor")) {
		/*
		 * The zoom: the camera's pictures -- moving and still alike -- made of the middle of the sensor
		 * (src/camera_isp.c, crop()), as the iPhone's ISP crops for it. Digital: no more detail than
		 * that part of the sensor has.
		 */
		double zoom = 1;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &zoom);
		}
		zoom = zoom < 1 ? 1 : zoom > MAX_ZOOM ? MAX_ZOOM : zoom;
		if (fabs(zoom - s->zoom) >= 0.25 || (zoom == 1) != (s->zoom == 1)) {
			say("stream: zoom %.2fx", zoom);
		}
		s->zoom = (float)zoom;
		return 0;
	}
	if (key_is(key, "MinimumFrameRate") || key_is(key, "MaximumFrameRate")) {
		double fps = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &fps);
		}
		*(key_is(key, "MinimumFrameRate") ? &s->min_fps : &s->max_fps) = fps;
		say_once("stream: set", key, value);
		return 0;
	}
	if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled") || key_is(key, "VideoOutputHandlers")) {
		bool configs = key_is(key, "VideoOutputConfigurations"), enabled = key_is(key, "VideoOutputsEnabled");

		say_once("stream: set", key, value);
		if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
			return 0;
		}
		pthread_mutex_lock(&s->lock);
		CFIndex n = CFDictionaryGetCount(value);
		const void **keys = calloc((size_t)n + 1, sizeof(void *)), **values = calloc((size_t)n + 1, sizeof(void *));

		CFDictionaryGetKeysAndValues(value, keys, values);
		for (CFIndex i = 0; i < n; i++) {
			int k = CFGetTypeID(keys[i]) == CFStringGetTypeID() ? output_index(keys[i]) : -1;
			struct output *out;

			if (k < 0) {
				say_once("stream: an output not here:", keys[i], NULL);
				continue;
			}
			out = &s->out[k];
			if (configs) {
				if (out->config != NULL) {
					CFRelease(out->config);
				}
				let_go(out);
				out->config = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ? CFRetain(values[i]) : NULL;
			} else if (enabled) {
				int64_t on = 1;

				if (CFGetTypeID(values[i]) == CFBooleanGetTypeID()) {
					on = CFBooleanGetValue(values[i]);
				} else if (CFGetTypeID(values[i]) == CFNumberGetTypeID()) {
					CFNumberGetValue(values[i], kCFNumberSInt64Type, &on);
				}
				out->enabled = on != 0;
			} else {
				CFTypeRef h = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ?
				    CFDictionaryGetValue(values[i], CFSTR("PixelBufferHandler")) : NULL;

				if (out->handler != NULL) {
					CFRelease(out->handler);
				}
				out->handler = h != NULL ? (void *)CFRetain(h) : NULL;
			}
		}
		free(keys);
		free(values);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "StillImageCaptureNow")) {
		/*
		 * The shutter: the capture graph's still image coordinator asks for a photograph by writing
		 * this, with what it wants of it (how many pictures, the flash, the settings' number by which
		 * it will know the frames again). One frame of the sensor goes to the StillImage output for
		 * each ask.
		 */
		pthread_mutex_lock(&s->lock);
		s->stills_wanted++;
		pthread_mutex_unlock(&s->lock);
		say_once("stream: a photograph asked for", key, value);
		return 0;
	}
	if (key_is(key, "VideoOutputsColorInfo")) {
		pthread_mutex_lock(&s->lock);
		if (s->colour_info != NULL) {
			CFRelease(s->colour_info);
		}
		s->colour_info = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "TorchLevel")) {
		torch_set(s, value);
		return 0;
	}
	if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
	    key_is(key, "PeakTrackingFocusNow") || key_is(key, "LockAFNow") || key_is(key, "ManualFocusNow") ||
	    key_is(key, "AFWindowParams") || key_is(key, "AutoFocusMode")) {
		/*
		 * Camera.app's tap: AutoFocusMode "AutoFocusModeWeightedSum", AFWindowParams an array of
		 * { hStart, vStart, width, height, weight } in thousandths of the frame (the first window is
		 * the one taken here; an empty value is the middle), then AutoFocusNow (true). LockAFNow
		 * keeps the lens where it is until focus is asked for again.
		 */
		if (!key_is(key, "AFWindowParams") || (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() &&
		    CFArrayGetCount(value) > 0)) {
			say_value("stream: focus:", key, value);        /* (an empty window, the middle: often, unsaid) */
		}
		if (key_is(key, "AFWindowParams")) {
			af_window(s, value);
		} else if (key_is(key, "LockAFNow")) {
			s->af_locked = true;
		} else if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
		    key_is(key, "PeakTrackingFocusNow")) {
			s->af_locked = false;
			s->af_now = true;
		}
		return 0;
	}
	say_once("stream: set (not used)", key, value);
	return 0;
}

/* the flashlight: TorchLevel (0 to 1) as thousandths to the kernel's /dev/hakios-torch (torch=3) */
static void
torch_set(struct stream *s, CFTypeRef value)
{
	float level = 0;
	uint32_t thousandths;

	if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
		CFNumberGetValue(value, kCFNumberFloatType, &level);
	}
	level = level < 0 ? 0 : level > 1 ? 1 : level;
	thousandths = (uint32_t)(level * 1000 + 0.5f);
	if (s->torch < 0) {
		s->torch = open("/dev/hakios-torch", O_WRONLY);
	}
	if (s->torch < 0 || write(s->torch, &thousandths, sizeof(thousandths)) != (ssize_t)sizeof(thousandths)) {
		say("the flashlight at %u of 1000 NOT TAKEN (no /dev/hakios-torch)", thousandths);
	} else {
		say("the flashlight at %u of 1000", thousandths);
	}
}

/* ---- the frames ------------------------------------------------------------------------------------- */

struct render_job {
	const struct isp *isp;
	const struct hakios_camera_frame *f;
	const uint8_t *raw;
	CVPixelBufferRef pb;
	uint32_t format, width, height, pieces;
	bool still;                     /* the photograph: every pixel of the sensor (isp_render_still_nv12) */
};

static void
render_piece(void *context, size_t i)
{
	struct render_job *j = context;
	uint32_t rows = (j->height + j->pieces - 1) / j->pieces, first = (uint32_t)i * rows, end = first + rows;

	first &= ~1u;
	end = i + 1 == j->pieces ? j->height : end & ~1u;
	if (j->format == PF_BGRA) {
		isp_render_bgra(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddress(j->pb), CVPixelBufferGetBytesPerRow(j->pb), j->width,
		    j->height, first, end);
	} else if (j->still) {
		isp_render_still_nv12(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), CVPixelBufferGetBaseAddressOfPlane(j->pb, 1),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end, j->format == PF_420V);
	} else {
		isp_render_nv12(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0),
		    CVPixelBufferGetBaseAddressOfPlane(j->pb, 1), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end,
		    j->format == PF_420V);
	}
}

static CVPixelBufferRef
output_buffer(struct output *out)
{
	CVPixelBufferPoolRef pool = NULL;
	CVPixelBufferRef pb = NULL;
	CFTypeRef value = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;

	/*
	 * The graph makes the pool itself and hands it over in the output's configuration
	 * (kFigCaptureStreamVideoOutputConfigurationKey_BufferPool), sized and laid out as the node
	 * behind the output wants it (an IOSurface each, extra rows at the bottom where a scaler wants
	 * them, as few buffers as the node holds at once) -- there is nothing for this side to choose,
	 * and a buffer of our own making is not one the graph would take. The configuration carries no
	 * width or height: the pool's buffers have them.
	 */
	if (value != NULL && CFGetTypeID(value) == CVPixelBufferPoolGetTypeID()) {
		pool = (CVPixelBufferPoolRef)value;
	}
	if (pool == NULL) {
		if (!out->said_shape) {
			out->said_shape = true;
			say("%s: no pool of the graph's in the configuration: no pictures", out->name);
		}
		return NULL;
	}
	for (unsigned i = 0; CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) != kCVReturnSuccess && i < HELD; i++) {
		/* a pool that will not grow that far: the oldest picture kept is the one to have */
		unsigned oldest = (out->held_next + i) % HELD;

		if (out->held[oldest] != NULL) {
			CVPixelBufferRelease(out->held[oldest]);
			out->held[oldest] = NULL;
		}
		if (!out->said_pool) {
			out->said_pool = true;
			say("%s: the graph's pool will not grow by %u: fewer pictures kept", out->name, HELD);
		}
	}
	if (pb == NULL) {
		/*
		 * The preview pool holds one buffer (MinimumBufferCount 1): while the graph still has it,
		 * there is none to be had, and this frame is not given out. Said at most every 300th frame.
		 */
		if (out->refused++ % 300 == 0) {
			say("%s: the graph's pool has no buffer to spare (%llu frames so)", out->name,
			    (unsigned long long)out->refused);
		}
		return NULL;
	}
	return pb;
}

typedef void (^pixel_buffer_handler)(CVPixelBufferRef, CMTime);

static void
let_go(struct output *out)
{
	for (unsigned i = 0; i < HELD; i++) {
		if (out->held[i] != NULL) {
			CVPixelBufferRelease(out->held[i]);
			out->held[i] = NULL;
		}
	}
}

static void
md_put(CFMutableDictionaryRef m, int key, CFTypeRef value)
{
	if (md_key[key] != NULL && value != NULL) {
		CFDictionarySetValue(m, md_key[key], value);
	}
	if (value != NULL) {
		CFRelease(value);
	}
}

/*
 * (2026-11-29, WEEK-1121 N44) boot-arg af_status=1: the frames' AFStatus says where a tap's focus is -- 2 from the
 * tap (AutoFocusNow) until the lens has settled, then 4 -- as Apple's ISP does (CMCapture's -[BWSceneStabilityMonitor
 * _updateAFStatusFromMetadata:] takes 2 followed by 4 for "AF completed"; BWFigVideoCaptureDevice puts a photograph
 * off while it is 2). (Camera.app's later taps were lost for another reason: af_notify below.)
 */
static bool af_status_report;
static int af_status_now;               /* (the camera thread's: written by focus, read by frame_metadata) */
/*
 * (2026-11-30) af_status=2: and AFStable, FocusPeakSumArray and CurrentFocusPosition, which CMCapture's
 * -[BWSceneStabilityMonitor ...] and FigImageControl_Focus read (af_probe, run 093515). FigImageControl_Focus's own
 * "focus done" test from them runs only where the AF is done in software (its storage word 0x28c set); here the ISP
 * does it (0x28c is 0) and that test is skipped -- so these keys did NOT bring taps 2-5 back (run 091744); af_notify
 * did. Our values: stable = the focus is watching (settled), not searching; the peak sums: the AF window's sharpness
 * x 1e6, one window; the position: the lens's DAC code.
 */
static bool af_done_keys;
static int af_stable_now;
static int64_t af_peak_now;

/*
 * Boot-arg af_probe=1 (N44, 11-30 morning): side F (af_status=2) still gave 1 tap of 5 (run 091744). Read again,
 * FigImageControl_Focus (0x1a1ee0a84-0x1a1ee2948 unslid) skips the completion test those keys feed when its storage's
 * word 0x28c is 0, and goes instead by a switch on the word 0x1dc0 (or 0x1dbc if that is 0) that reads other keys
 * (AFStatus and the slots 0x908, 0x8f0, 0x9d0, 0xb20, 0x920). Which path runs here, and what it waits for: the frames'
 * metadata dictionaries get key callbacks whose hash logs each key looked up, once per key and call chain (the return
 * addresses, unslid if in the shared cache); when the chain goes through FigImageControl_Focus, its storage (the
 * pointer at x29 - 0x228 in its frame: [sp, #0x48] after its 0x200 of locals) is read with vm_read_overwrite (a wrong
 * pointer is an error, not a crash) and its fields said when they change: 0x28 (a mode), 0x50/0x51 (0x51 = a focus
 * under way), 0x54, 0x28c, 0x1dbc, 0x1dc0, 0x1d9f, 0x1da1, 0x1da2, 0x1da4 (ID asked), 0x1da8 (ID done), 0x1de8.
 * Off: the dictionaries as before. Lines capped (400 lookups, 300 field changes). Run 093515: 0x28c 0, mode 1; after
 * a tap 0x51 1 and 0x1de8 1 for ever (one AFOperationCompleted awaited) -> af_notify; run 094639: back to 0 each tap.
 * (A diagnostic: the addresses are 16.5 20F66's CMCapture.)
 */
#include <mach/mach.h>
extern const void *_dyld_get_shared_cache_range(size_t *length);
#define PROBE_FOCUS_START 0x1a1ee0a84UL
#define PROBE_FOCUS_END   0x1a1ee2948UL
static bool af_probe;
static CFDictionaryKeyCallBacks probe_key_callbacks;
static uintptr_t probe_base, probe_length, probe_slide;
static __thread int probe_quiet;        /* (our own inserts are not lookups) */
static pthread_mutex_t probe_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t probe_seen[1024];
static int probe_lines, probe_field_lines;
static char probe_fields_last[256];

static bool
probe_read(uintptr_t at, void *out, size_t size)
{
	vm_size_t got = 0;

	return vm_read_overwrite(mach_task_self(), (vm_address_t)at, size, (vm_address_t)out, &got) == KERN_SUCCESS &&
	    got == size;
}

static void
probe_storage(uintptr_t focus_fp)
{
	uintptr_t storage = 0;
	uint8_t a[8], b[8], c[8], d[0x58];
	char line[256];

	if (!probe_read(focus_fp - 0x228, &storage, sizeof(storage)) || storage == 0 || !probe_read(storage + 0x28, a, 8) ||
	    !probe_read(storage + 0x50, b, 8) || !probe_read(storage + 0x288, c, 8) || !probe_read(storage + 0x1d98, d, 0x58)) {
		return;
	}
#define W(p, o) (*(const uint32_t *)((p) + (o)))
	snprintf(line, sizeof(line), "storage %#lx: 0x28 %u, 0x50 %u 0x51 %u, 0x54 %u, 0x28c %u, 0x1dbc %u 0x1dc0 %u, "
	    "0x1d9f %u 0x1da1 %u 0x1da2 %u, 0x1da4 %u 0x1da8 %u, 0x1de8 %d", (unsigned long)storage, W(a, 0), b[0], b[1],
	    W(b, 4), W(c, 4), W(d, 0x1dbc - 0x1d98), W(d, 0x1dc0 - 0x1d98), d[0x1d9f - 0x1d98], d[0x1da1 - 0x1d98],
	    d[0x1da2 - 0x1d98], W(d, 0x1da4 - 0x1d98), W(d, 0x1da8 - 0x1d98), (int)W(d, 0x1de8 - 0x1d98));
#undef W
	pthread_mutex_lock(&probe_lock);
	if (strcmp(line, probe_fields_last) != 0 && probe_field_lines < 300) {
		probe_field_lines++;
		strlcpy(probe_fields_last, line, sizeof(probe_fields_last));
		pthread_mutex_unlock(&probe_lock);
		say("af_probe: FigImageControl %s", line);
		return;
	}
	pthread_mutex_unlock(&probe_lock);
}

static void
probe_lookup(const void *key)
{
	uintptr_t ret[8] = { 0 }, fp = (uintptr_t)__builtin_frame_address(0), focus_fp = 0;
	uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
	uintptr_t bottom = top - pthread_get_stacksize_np(pthread_self());
	uint64_t sig = (uint64_t)(uintptr_t)key * 0x9e3779b97f4a7c15ULL;
	int n = 0;
	bool fresh = false;

	for (int i = 0; i < 14 && n < 8; i++) {
		uintptr_t next, r;

		if (fp < bottom || fp + 16 > top || (fp & 7) != 0) {
			break;
		}
		next = ((const uintptr_t *)fp)[0];
		r = ((const uintptr_t *)fp)[1] & 0x0000007fffffffffUL;
		if (r == 0) {
			break;
		}
		if (r >= probe_base && r < probe_base + probe_length) {
			r -= probe_slide;
		}
		ret[n++] = r;
		sig = (sig ^ r) * 0x100000001b3ULL;
		if (focus_fp == 0 && r >= PROBE_FOCUS_START && r < PROBE_FOCUS_END) {
			focus_fp = next;
		}
		if (next <= fp) {
			break;
		}
		fp = next;
	}
	if (sig == 0) {
		sig = 1;
	}
	pthread_mutex_lock(&probe_lock);
	for (unsigned i = (unsigned)(sig % 1024), tries = 0; tries < 1024; i = (i + 1) % 1024, tries++) {
		if (probe_seen[i] == sig) {
			break;
		}
		if (probe_seen[i] == 0) {
			probe_seen[i] = sig;
			fresh = probe_lines < 400;
			probe_lines += fresh;
			break;
		}
	}
	pthread_mutex_unlock(&probe_lock);
	if (fresh) {
		char name[96] = "?";

		if (CFGetTypeID((CFTypeRef)key) == CFStringGetTypeID()) {
			CFStringGetCString((CFStringRef)key, name, sizeof(name), kCFStringEncodingUTF8);
		}
		say("af_probe: \"%s\" looked up from %lx %lx %lx %lx %lx %lx %lx %lx", name, (unsigned long)ret[0],
		    (unsigned long)ret[1], (unsigned long)ret[2], (unsigned long)ret[3], (unsigned long)ret[4],
		    (unsigned long)ret[5], (unsigned long)ret[6], (unsigned long)ret[7]);
	}
	if (focus_fp != 0) {
		probe_storage(focus_fp);
	}
}

static CFHashCode
probe_hash(const void *key)
{
	if (probe_quiet == 0) {
		probe_lookup(key);
	}
	return CFHash(key);
}

static void
probe_init(void)
{
	size_t length = 0;

	af_probe = boot_arg_number("af_probe", 0) == 1;
	if (!af_probe) {
		return;
	}
	probe_base = (uintptr_t)_dyld_get_shared_cache_range(&length);
	probe_length = length;
	probe_slide = probe_base != 0 ? probe_base - 0x180000000UL : 0;
	probe_key_callbacks = kCFTypeDictionaryKeyCallBacks;
	probe_key_callbacks.hash = probe_hash;
	say("af_probe=1: the frames' metadata log their lookups (the shared cache's slide %#lx)", (unsigned long)probe_slide);
}

static void
probe_add(const void *key, const void *value, void *context)
{
	CFDictionarySetValue((CFMutableDictionaryRef)context, key, value);
}

/*
 * Boot-arg af_notify=1 (N44, 11-30): when a tap's focus has settled, the stream posts
 * kFigCaptureStreamNotification_AFOperationCompleted (CMCaptureCore's "AFOperationCompleted"), as Apple's ISP stream
 * does. Where the ISP does the AF (FigImageControl's storage word 0x28c is 0), CMCapture's
 * FigSampleBufferProcessorCreateForAutofocus registers _captureStreamListener for that name on the stream
 * (-[BWFigCaptureStream registerForNotification:listener:callback:] = CMNotificationCenterAddListener on the default
 * local center, the stream as the object), and FigImageControl_Focus skips its own completion test from the metadata
 * (what af_status=2 fed). The listener clears FigImageControl's "focus under way" byte 0x51 and posts
 * kFigAutofocusSampleBufferProcessorNotification_DidCompleteFocusOperation. Without it the byte stayed set after a
 * session's first tap and _doAutofocusNow returned at once for every later one (1 tap of 5: runs 144001 ... 091744).
 * No payload (the listener makes its own: one given would be written into). Posted from a serial queue, not the
 * camera thread; a camera without a lens motor posts at once.
 */
static bool af_notify;
static CFStringRef af_done_name;
static void *(*cm_local_center)(void);
static OSStatus (*cm_post)(void *center, CFTypeRef name, CFTypeRef object, CFTypeRef payload, uint32_t flags);
static dispatch_queue_t af_notify_queue;
static unsigned af_notify_count;

static void
af_notify_init(void)
{
	CFStringRef *name;

	af_notify = boot_arg_number("af_notify", 0) == 1;
	if (!af_notify) {
		return;
	}
	name = dlsym(RTLD_DEFAULT, "kFigCaptureStreamNotification_AFOperationCompleted");
	af_done_name = name != NULL ? *name : NULL;
	cm_local_center = dlsym(RTLD_DEFAULT, "CMNotificationCenterGetDefaultLocalCenter");
	cm_post = dlsym(RTLD_DEFAULT, "CMNotificationCenterPostNotification");
	if (af_done_name == NULL || cm_local_center == NULL || cm_post == NULL) {
		say("af_notify=1: AFOperationCompleted (%p), CMNotificationCenterGetDefaultLocalCenter (%p) or "
		    "CMNotificationCenterPostNotification (%p) is not there: no completions posted", (void *)af_done_name,
		    (void *)cm_local_center, (void *)cm_post);
		af_notify = false;
		return;
	}
	if (af_notify_queue == NULL) {
		af_notify_queue = dispatch_queue_create("hakios.camera.af-done", NULL);
	}
	say("af_notify=1: a tap's focus done is posted on the stream as AFOperationCompleted");
}

static void
af_post_done_now(void *context)
{
	CMBaseObjectRef o = context;
	OSStatus e = cm_post(cm_local_center(), af_done_name, o, NULL, 0);

	if (e != 0) {
		say("focus: AFOperationCompleted not posted: error %d", (int)e);
	} else if (++af_notify_count <= 20) {
		say("focus: AFOperationCompleted posted (%u so far)", af_notify_count);
	}
	CFRelease(o);
}

static void
af_post_done(CMBaseObjectRef o)
{
	CFRetain(o);
	dispatch_async_f(af_notify_queue, (void *)o, af_post_done_now);
}

/* (af_probe) a dictionary with the logging callbacks, with what from has */
static CFMutableDictionaryRef
probe_dict(CFDictionaryRef from)
{
	CFMutableDictionaryRef m = CFDictionaryCreateMutable(NULL, 0, &probe_key_callbacks, &kCFTypeDictionaryValueCallBacks);

	if (from != NULL) {
		probe_quiet++;
		CFDictionaryApplyFunction(from, probe_add, m);
		probe_quiet--;
	}
	return m;
}

/* the frame's metadata, as H10ISP's stream gives them (see md_names) */
static CFDictionaryRef
frame_metadata(const struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *st, CFStringRef port)
{
	CFMutableDictionaryRef m;
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9, analog = f->gain_unity ? (double)f->gain / f->gain_unity : 1;
	double total = analog * isp->digital, fps = f->frame_lines && f->line_ns ? 1e9 / ((double)f->frame_lines * f->line_ns) : 30;
	/* (green's level for a second at 1x, a quarter of it: a room's 70 or so, daylight's tens of thousands) */
	double lux = exposure > 0 && total > 0 ? st->mean[1] / (exposure * total) / 4 : 0;

	if (md_attachment == NULL) {
		return NULL;
	}
	m = af_probe ? probe_dict(NULL) : (CFMutableDictionaryRef)new_dict();
	probe_quiet++;                          /* (af_probe: our own inserts) */
	md_put(m, MD_PORT, CFRetain(port));
	md_put(m, MD_PTS, CMTimeCopyAsDictionary(CMClockMakeHostTimeFromSystemUnits(f->time), NULL));
	md_put(m, MD_EXPOSURE, number_f(exposure));
	md_put(m, MD_AGC, number_i((int64_t)(analog * 256 + 0.5)));
	md_put(m, MD_ISP_DGAIN, number_i((int64_t)(isp->digital * 256 + 0.5)));
	md_put(m, MD_SENSOR_DGAIN, number_i(256));
	md_put(m, MD_ISO_BASE, number_f(32));
	md_put(m, MD_FRAME_RATE, number_f(fps));
	md_put(m, MD_LUX, number_i((int64_t)(lux + 0.5)));
	md_put(m, MD_SNR, number_f(40 - 10 * log10(total < 1 ? 1 : total)));
	md_put(m, MD_AF_STATUS, number_i(af_status_report ? af_status_now : 0));
	md_put(m, MD_FOCUSING, number_i(0));
	md_put(m, MD_AE_STABLE, CFRetain(kCFBooleanTrue));
	md_put(m, MD_AE_LOCKED, CFRetain(kCFBooleanFalse));
	md_put(m, MD_AWB_STABLE, CFRetain(kCFBooleanTrue));
	md_put(m, MD_AWB_LOCKED, CFRetain(kCFBooleanFalse));
	md_put(m, MD_AF_LOCKED, CFRetain(kCFBooleanFalse));
	/*
	 * The zoom the picture was made with: the source node takes it for what the ISP applied
	 * (-[BWMultiStreamCameraSourceNode _ispAppliedZoomFactorFromSampleBufferMetadataDictionary:outputIndex:])
	 * and would make up the rest of what was asked for itself; without it, a zoomed preview stood still.
	 */
	md_put(m, MD_ZOOM, number_f(isp->zoom));
	if (af_done_keys && f->focus != HAKIOS_CAMERA_NO_FOCUS) {
		CFNumberRef peak = CFNumberCreate(NULL, kCFNumberSInt64Type, &af_peak_now);

		md_put(m, MD_AF_STABLE, number_i(af_stable_now));
		md_put(m, MD_FOCUS_PEAKS, CFArrayCreate(NULL, (const void **)&peak, 1, &kCFTypeArrayCallBacks));
		CFRelease(peak);
		md_put(m, MD_FOCUS_POSITION, number_i((int64_t)f->focus));
	}
	probe_quiet--;
	return m;
}

/*
 * The pieces' class of service: USER_INITIATED, under the user interface's (11-15: at USER_INTERACTIVE, the class of
 * an application's main thread, eight render workers took the big cores in turn with Nagram's main thread right when
 * its photo picker opened -- the picker that opens our camera). The scheduler now runs the interface's threads first;
 * a busy moment costs the preview a late frame, not the screen. While /var/tmp/hakios-isp-urgent is there (usbsh
 * "fill /var/tmp/hakios-isp-urgent 1"; looked at every 30 frames) it is USER_INTERACTIVE again, to compare.
 */
static qos_class_t render_qos = QOS_CLASS_USER_INITIATED;

/*
 * Boot-arg cam_pieces=N (11-21, WEEK-1121 E4): a picture made in N pieces of rows (8, the old way, by default). With four
 * big cores and three small ones, eight equal pieces wait for the slowest -- a small core still at its bottom clock
 * (cpugov: the small group 99 % of an idle minute at 300 MHz) -- so a frame's wall time is set by it; more, smaller
 * pieces let the fast cores take the most. The work is the same; the frame is ready sooner.
 */
static uint32_t render_pieces = 8;

/*
 * (2026-12-15) Boot-arg cam_bigout=N (1 by default since 2026-12-17, the owner's word; cam_bigout=0 off; N 1-30): a moving-picture output as big as the photograph is made
 * from the preview's picture, scaled up, instead of from the sensor, and given every Nth frame (1: every frame).
 * Magnifier's session (Photo preset, a high-resolution photo output, a BGRA video data output) has the graph enable
 * PrimaryScaler at 4032x3024 420f beside the 1504x1128 preview (SecondaryScaler) and StillImage, and this process made
 * both moving pictures from the sensor every frame: 524 ms a frame, 1.9 frames a second (12-14). That big output is not
 * the photograph -- StillImage is, and it is made only when the shutter asks (StillImageCaptureNow) -- but the capture
 * graph's video capture output: in CMCapture (16.5 20F66) _csp_videoCaptureDimensionsFromConnectionConfigurations
 * (0x1a1f7b1cc) sizes it as the biggest of the session's video data and movie connections (no smaller than the
 * preview), still image connections not counted, and the 12MP format has no CaptureStillsFromVideoStream (D22's
 * AVCaptureSession.plist), so its 4032x3024 is the video data output's -- Magnifier's frames for its own analysis
 * (luminance, detection), every frame. Those pictures had little more in them than the preview's: a moving picture is
 * made of the sensor's 2x2 cells, a pixel each (2000x1500 here), so 4032x3024 was already scaled up 2x from them, and
 * the preview's 1504x1128 is three quarters of them each way. Made from the preview's picture (bilinear) instead: a
 * few ms. Only in the Photo format, for an output of the photograph's size given
 * beside a preview of at most half its area, the same proportions and the same pixel format (420f/420v); otherwise,
 * or when the preview's pool has no buffer to spare, it is made from the sensor as before. Movies (the video formats)
 * never take it; the photograph (StillImage, isp_render_still_nv12) is untouched.
 */
static uint32_t bigout_every;

/* a picture made for an output this frame, not given yet (make(), give()) */
struct made {
	CVPixelBufferRef pb;
	uint32_t format, width, height;
	bool from_preview;
};

/* the scaling of the preview's picture onto the big one: bilinear, Y and CbCr planes alike, in pieces of rows */
struct scale_job {
	const uint8_t *from_y, *from_c;
	size_t from_y_stride, from_c_stride;
	uint32_t from_width, from_height;
	uint8_t *y, *c;
	size_t y_stride, c_stride;
	uint32_t width, height, pieces;
	uint32_t *xy, *xc;              /* each column's source: scale_at() */
};

/*
 * Where picture element I of TO falls in a line of FROM (centres matched): the element left of it (bits 0-15), how far
 * past it in 256ths (16-23), and 1 in bit 24 if there is one to its right.
 */
static uint32_t
scale_at(uint32_t i, uint32_t to, uint32_t from)
{
	int64_t p = (int64_t)(2 * i + 1) * from * 256 / (2 * (int64_t)to) - 128;
	uint32_t at;

	p = p < 0 ? 0 : p > (int64_t)(from - 1) * 256 ? (int64_t)(from - 1) * 256 : p;
	at = (uint32_t)(p >> 8);
	return at | (uint32_t)(p & 255) << 16 | (at + 1 < from ? 1u << 24 : 0);
}

static inline uint8_t
blend(const uint8_t *r0, const uint8_t *r1, uint32_t x0, uint32_t x1, uint32_t fx, uint32_t fy)
{
	uint32_t top = r0[x0] * (256 - fx) + r0[x1] * fx, bottom = r1[x0] * (256 - fx) + r1[x1] * fx;

	return (uint8_t)((top * (256 - fy) + bottom * fy + 32768) >> 16);
}

static void
scale_piece(void *context, size_t i)
{
	const struct scale_job *j = context;
	uint32_t rows = (j->height + j->pieces - 1) / j->pieces, first = (uint32_t)i * rows & ~1u, end = (uint32_t)(i + 1) * rows & ~1u;
	uint32_t cw = (j->width + 1) / 2, ch = (j->height + 1) / 2, from_ch = (j->from_height + 1) / 2;

	end = i + 1 == j->pieces || end > j->height ? j->height : end;
	for (uint32_t y = first; y < end; y++) {
		uint32_t m = scale_at(y, j->height, j->from_height), fy = m >> 16 & 255;
		const uint8_t *r0 = j->from_y + (size_t)(m & 0xffff) * j->from_y_stride, *r1 = r0 + (m >> 24 ? j->from_y_stride : 0);
		uint8_t *o = j->y + (size_t)y * j->y_stride;

		for (uint32_t x = 0; x < j->width; x++) {
			uint32_t t = j->xy[x], x0 = t & 0xffff;

			o[x] = blend(r0, r1, x0, x0 + (t >> 24), t >> 16 & 255, fy);
		}
		if ((y & 1) != 0 || y / 2 >= ch) {
			continue;
		}
		/* (the CbCr row of this pair of rows: pieces begin on an even row, so each piece has its own) */
		m = scale_at(y / 2, ch, from_ch);
		fy = m >> 16 & 255;
		r0 = j->from_c + (size_t)(m & 0xffff) * j->from_c_stride;
		r1 = r0 + (m >> 24 ? j->from_c_stride : 0);
		o = j->c + (size_t)(y / 2) * j->c_stride;
		for (uint32_t x = 0; x < cw; x++) {
			uint32_t t = j->xc[x], x0 = 2 * (t & 0xffff), x1 = x0 + 2 * (t >> 24), fx = t >> 16 & 255;

			o[2 * x] = blend(r0, r1, x0, x1, fx, fy);
			o[2 * x + 1] = blend(r0, r1, x0 + 1, x1 + 1, fx, fy);
		}
	}
}

/* PB (locked) filled from the preview's picture FROM, scaled; false if FROM cannot be read */
static bool
scale_from(CVPixelBufferRef from, CVPixelBufferRef pb, uint32_t width, uint32_t height)
{
	struct scale_job j = { 0 };
	bool done = false;

	if (CVPixelBufferLockBaseAddress(from, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return false;
	}
	j.from_y = CVPixelBufferGetBaseAddressOfPlane(from, 0);
	j.from_c = CVPixelBufferGetBaseAddressOfPlane(from, 1);
	j.from_y_stride = CVPixelBufferGetBytesPerRowOfPlane(from, 0);
	j.from_c_stride = CVPixelBufferGetBytesPerRowOfPlane(from, 1);
	j.from_width = (uint32_t)CVPixelBufferGetWidth(from);
	j.from_height = (uint32_t)CVPixelBufferGetHeight(from);
	j.y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
	j.c = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
	j.y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
	j.c_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
	j.width = width;
	j.height = height;
	j.pieces = render_pieces;
	j.xy = malloc(sizeof(uint32_t) * (width + (width + 1) / 2));
	if (j.from_y != NULL && j.from_c != NULL && j.y != NULL && j.c != NULL && j.xy != NULL && j.from_width >= 2 &&
	    j.from_height >= 2 && j.from_width <= 0xffff && j.from_height <= 0xffff) {
		j.xc = j.xy + width;
		for (uint32_t x = 0; x < width; x++) {
			j.xy[x] = scale_at(x, width, j.from_width);
		}
		for (uint32_t x = 0; x < (width + 1) / 2; x++) {
			j.xc[x] = scale_at(x, (width + 1) / 2, (j.from_width + 1) / 2);
		}
		dispatch_apply_f(j.pieces, dispatch_get_global_queue(render_qos, 0), &j, scale_piece);
		done = true;
	}
	free(j.xy);
	CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
	return done;
}

/*
 * The output's picture of this frame, into M: made from the sensor, or (cam_bigout, PREVIEW given) scaled from the
 * preview's picture. False: no buffer to be had, or none this ISP makes.
 */
static bool
make(struct output *out, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, CFDictionaryRef metadata,
    const struct made *preview, struct made *m)
{
	CVPixelBufferRef pb = output_buffer(out);
	uint32_t pf, width, height;

	if (pb == NULL) {
		return false;
	}
	pf = CVPixelBufferGetPixelFormatType(pb);
	width = (uint32_t)CVPixelBufferGetWidth(pb);
	height = (uint32_t)CVPixelBufferGetHeight(pb);
	if (width == 0 || height == 0 || (pf != PF_420F && pf != PF_420V && pf != PF_BGRA)) {
		if (out->delivered == 0 && out->said_shape == false) {
			out->said_shape = true;
			say("%s: %ux%u %c%c%c%c buffers are not for this ISP", out->name, width, height, pf >> 24, pf >> 16 & 255,
			    pf >> 8 & 255, pf & 255);
		}
		CVPixelBufferRelease(pb);
		return false;
	}
	CVPixelBufferLockBaseAddress(pb, 0);

	struct render_job job = { isp, f, raw, pb, pf, width, height, render_pieces,
		strcmp(out->name, "StillImage") == 0 && pf != PF_BGRA };
	uint64_t began = mach_absolute_time();

	m->from_preview = preview != NULL && preview->format == pf && pf != PF_BGRA && scale_from(preview->pb, pb, width, height);
	if (!m->from_preview) {
		dispatch_apply_f(job.pieces, dispatch_get_global_queue(render_qos, 0), &job, render_piece);
	}
	if (job.still) {
		static mach_timebase_info_data_t tb;

		if (tb.denom == 0) {
			mach_timebase_info(&tb);
		}
		say("%s: %ux%u made of every pixel in %.0f ms", out->name, width, height,
		    (double)(mach_absolute_time() - began) * tb.numer / tb.denom / 1e6);
	}
	CVPixelBufferUnlockBaseAddress(pb, 0);
	CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
	    kCVAttachmentMode_ShouldPropagate);

	if (metadata != NULL) {
		CFMutableDictionaryRef md = CFDictionaryCreateMutableCopy(NULL, 0, metadata);

		CVBufferSetAttachment(pb, md_attachment, md, kCVAttachmentMode_ShouldPropagate);
		CFRelease(md);
	}
	m->pb = pb;
	m->format = pf;
	m->width = width;
	m->height = height;
	return true;
}

/* M's picture to the graph, through the output's handler */
static void
give(struct output *out, const struct made *m, const struct hakios_camera_frame *f)
{
	CVPixelBufferRef pb = m->pb;
	uint32_t width = m->width, height = m->height, pf = m->format;
	CMTime pts = CMClockMakeHostTimeFromSystemUnits(f->time);

	((pixel_buffer_handler)out->handler)(pb, pts);
	/*
	 * The moving picture's buffers are kept for HELD frames after they are given. The preview's pool
	 * would otherwise hand a buffer straight back -- the graph lets go of it as soon as it has passed
	 * it on -- while it is still on its way to the screen (the preview sink, Camera.app's image queue,
	 * the window server copying it), and the next frame drawn into it showed as bands of two frames,
	 * torn across. Kept, they make the pool take others. (One kept was not enough.)
	 */
	if (strcmp(out->name, "StillImage") != 0) {
		if (out->held[out->held_next] != NULL) {
			CVPixelBufferRelease(out->held[out->held_next]);
		}
		out->held[out->held_next] = pb;
		out->held_next = (out->held_next + 1) % HELD;
	} else {
		CVPixelBufferRelease(pb);
	}
	out->delivered++;
	out->width = width;
	out->height = height;
	out->format = pf;
	/* (12-15: once each time the graph starts the stream, not once a process: Magnifier's after Camera's said too) */
	if (out->session++ == 0) {
		say("%s: the first picture given (%ux%u %c%c%c%c)%s", out->name, width, height, pf >> 24, pf >> 16 & 255,
		    pf >> 8 & 255, pf & 255, m->from_preview ? ", made from the preview's (cam_bigout)" : "");
	}
}

/* the size and pixel format of the buffers in the output's pool (from the pool's attributes); false: none known */
static bool
pool_shape(const struct output *out, uint32_t *width, uint32_t *height, uint32_t *format)
{
	CFTypeRef pool = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;
	CFDictionaryRef a = pool != NULL && CFGetTypeID(pool) == CVPixelBufferPoolGetTypeID() ?
	    CVPixelBufferPoolGetPixelBufferAttributes((CVPixelBufferPoolRef)pool) : NULL;
	CFTypeRef w = a != NULL ? CFDictionaryGetValue(a, kCVPixelBufferWidthKey) : NULL;
	CFTypeRef h = a != NULL ? CFDictionaryGetValue(a, kCVPixelBufferHeightKey) : NULL;
	CFTypeRef pf = a != NULL ? CFDictionaryGetValue(a, kCVPixelBufferPixelFormatTypeKey) : NULL;
	int32_t n[3] = { 0, 0, 0 };

	if (pf != NULL && CFGetTypeID(pf) == CFArrayGetTypeID()) {
		pf = CFArrayGetCount(pf) > 0 ? CFArrayGetValueAtIndex(pf, 0) : NULL;
	}
	CFTypeRef v[3] = { w, h, pf };

	for (int i = 0; i < 3; i++) {
		if (v[i] == NULL || CFGetTypeID(v[i]) != CFNumberGetTypeID() || !CFNumberGetValue(v[i], kCFNumberSInt32Type, &n[i])) {
			return false;
		}
	}
	*width = (uint32_t)n[0];
	*height = (uint32_t)n[1];
	*format = (uint32_t)n[2];
	return n[0] > 0 && n[1] > 0;
}

/* the output's pictures' size and pixel format: its pool's, else its last picture's; false: not known */
static bool
output_shape(const struct output *out, uint32_t *width, uint32_t *height, uint32_t *format)
{
	if (pool_shape(out, width, height, format)) {
		return true;
	}
	*width = out->width;
	*height = out->height;
	*format = out->format;
	return out->width != 0 && out->height != 0;
}

/*
 * cam_bigout: of the two moving-picture outputs given this frame, the one to make from the other (the preview's)
 * picture: -1 for none. See bigout_every.
 */
static int
big_output(const struct stream *s, const bool giving[OUTPUTS])
{
	uint32_t w[2], h[2], pf[2];
	const int *photo = s->camera->formats[0];

	if (bigout_every == 0 || s->format_index != 0 || !giving[0] || !giving[1] || !output_shape(&s->out[0], &w[0], &h[0], &pf[0]) ||
	    !output_shape(&s->out[1], &w[1], &h[1], &pf[1]) || pf[0] != pf[1] || (pf[0] != PF_420F && pf[0] != PF_420V)) {
		return -1;
	}
	for (int big = 0; big < 2; big++) {
		int small = 1 - big;
		uint64_t a = (uint64_t)w[big] * h[small], b = (uint64_t)h[big] * w[small];

		if (((w[big] == (uint32_t)photo[0] && h[big] == (uint32_t)photo[1]) || (w[big] == (uint32_t)photo[1] &&
		    h[big] == (uint32_t)photo[0])) && (uint64_t)w[big] * h[big] >= 2 * (uint64_t)w[small] * h[small] &&
		    (a > b ? a - b : b - a) * 100 <= a) {
			return big;
		}
	}
	return -1;
}

/*
 * The frame's pictures to the graph (s->lock held, the graph running). The scalers' outputs are the moving picture and
 * are given every frame -- PrimaryScaler even when it is not switched on, as always. The still image output is the
 * whole sensor (4032x3024) and is the photograph: a frame goes to it only when the graph has asked for one, which is
 * not something to make thirty times a second. With cam_bigout (bigout_every), a moving output as big as the photograph
 * is made from the preview's picture (made first) and given every Nth frame; the outputs are still given in their order.
 */
static void
give_frame(struct stream *s, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, CFDictionaryRef metadata)
{
	bool giving[OUTPUTS], ready[OUTPUTS] = { false };
	struct made m[OUTPUTS];
	int big;

	for (int i = 0; i < OUTPUTS; i++) {
		struct output *out = &s->out[i];

		giving[i] = out->handler != NULL && out->config != NULL && (out->enabled || i == 0) &&
		    (strcmp(out->name, "StillImage") != 0 || s->stills_wanted > 0);
	}
	big = big_output(s, giving);
	if (big >= 0) {
		int small = 1 - big;
		uint64_t t0 = mach_absolute_time(), t1, t2;

		ready[small] = make(&s->out[small], isp, f, raw, metadata, NULL, &m[small]);
		t1 = mach_absolute_time();
		if (s->frames % bigout_every != 0) {
			s->out[big].win_skipped++;
		} else {
			ready[big] = make(&s->out[big], isp, f, raw, metadata, ready[small] ? &m[small] : NULL, &m[big]);
		}
		t2 = mach_absolute_time();
		s->out[small].win_time += t1 - t0;
		s->out[big].win_time += t2 - t1;
		for (int i = 0; i < 2; i++) {
			uint64_t t = mach_absolute_time();

			if (ready[i]) {
				give(&s->out[i], &m[i], f);
				s->out[i].win_given++;
				s->out[i].win_scaled += m[i].from_preview ? 1 : 0;
			}
			s->out[i].win_time += mach_absolute_time() - t;
		}
	}
	for (int i = 0; i < OUTPUTS; i++) {
		struct output *out = &s->out[i];
		bool still = strcmp(out->name, "StillImage") == 0;
		uint64_t t = mach_absolute_time();

		if (!giving[i] || (big >= 0 && i < 2)) {
			continue;
		}
		if (make(out, isp, f, raw, metadata, NULL, &m[i])) {
			give(out, &m[i], f);
			out->win_given++;
			if (still && isp->ae30) {
				say("IMX582 ae30 still active=3 exposure_ms=%.2f gain256=%u digital=%.3f frame=%u pending=%u",
				    f->exposure_lines * (double)f->line_ns / 1e6, f->gain, isp->digital,
				    f->frame_lines, isp->pending_digital != 0);
			}
		}
		out->win_time += mach_absolute_time() - t;
		if (still) {
			s->stills_wanted--;
			say("the photograph is given (%llu so far)", (unsigned long long)++s->stills_given);
		}
	}
}

static void
outputs_count_afresh(struct stream *s)
{
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].win_given = s->out[i].win_scaled = s->out[i].win_skipped = 0;
		s->out[i].win_time = 0;
	}
}

/*
 * The "time a frame" line's second (12-15): each output's pictures over the same FRAMES -- its size, how many were
 * given (and with cam_bigout how many of them made from the preview's picture, how many not made), and its share of
 * "pictures" in ms a frame -- then counted afresh. (MS: milliseconds a mach time unit.)
 */
static void
say_outputs(struct stream *s, uint32_t frames, double ms)
{
	char line[340];
	size_t n = 0;

	for (int i = 0; i < OUTPUTS && n < sizeof(line) - 1; i++) {
		struct output *out = &s->out[i];
		uint32_t pf = out->format;

		if (out->win_given == 0 && out->win_skipped == 0) {
			n += (size_t)snprintf(line + n, sizeof(line) - n, "%s%s none", i ? "; " : "", out->name);
			continue;
		}
		n += (size_t)snprintf(line + n, sizeof(line) - n, "%s%s %ux%u %c%c%c%c %u given", i ? "; " : "", out->name, out->width,
		    out->height, pf >> 24 & 255, pf >> 16 & 255, pf >> 8 & 255, pf & 255, out->win_given);
		if (n < sizeof(line) - 1 && (out->win_scaled != 0 || out->win_skipped != 0)) {
			n += (size_t)snprintf(line + n, sizeof(line) - n, " (%u from the preview, %u skipped)", out->win_scaled,
			    out->win_skipped);
		}
		if (n < sizeof(line) - 1) {
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %.2f ms", frames ? out->win_time * ms / frames : 0);
		}
	}
	outputs_count_afresh(s);
	say("time a frame, by output (last %u): %s", frames, line);
}

/*
 * The scene's light as the cameras' tuning measures it (Qualcomm's lux index, higher is darker): about
 * 46 a doubling of exposure times gain, 197 at a 33 ms exposure and 1x -- the black level's ranges in
 * the tuning of the wide camera pair lux indexes with gains, 195-200 with 1-1.1x and 380-385 with
 * 15.9-16x, at the longest exposure a frame at 30 a second allows.
 */
static float
lux_index(const struct isp *isp, const struct hakios_camera_frame *f)
{
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9 * f->gain / f->gain_unity * isp->digital;

	return (float)(197 + 46 * log2(exposure > 1e-6 ? exposure / 0.0333 : 1e-6 / 0.0333));
}

/*
 * The light's colour temperature: where the white balance is on the line of the tuning's reference
 * lights; without them, guessed from how much more the blue is raised than the red, by what is typical of a phone's sensor --
 * blue's gain over red's about 0.8 in daylight (6500 K), 1.3 under a fluorescent tube (4000 K), 2 under
 * a filament lamp (2850 K) -- between those on the logarithm of the ratio, and no further.
 */
static float
colour_temperature(const struct isp *isp)
{
	static const float ratio[3] = { 0.8f, 1.3f, 2.0f }, kelvin[3] = { 6500, 4000, 2850 };
	float r = isp->wb[0] > 0 ? isp->wb[2] / isp->wb[0] : 1, cct = isp_cct(isp);

	if (cct > 0) {
		return cct;     /* (by the tuning's reference lights) */
	}

	if (r <= ratio[0]) {
		return kelvin[0];
	}
	for (int i = 1; i < 3; i++) {
		if (r <= ratio[i]) {
			float t = logf(r / ratio[i - 1]) / logf(ratio[i] / ratio[i - 1]);

			return kelvin[i - 1] + t * (kelvin[i] - kelvin[i - 1]);
		}
	}
	return kelvin[2];
}

/*
 * Focus, where the camera has a lens motor (the frames' focus is a position, not HAKIOS_CAMERA_NO_FOCUS:
 * the wide camera's): by contrast, as there is nothing else to go by -- the sensor's phase-detection
 * pixels are not read. A search climbs from where the lens is: a step of AF_STEP one way, on that way
 * while the middle of the picture gets sharper, back the other way if the first step was not, until
 * two steps in a row are less sharp than the sharpest (or the travel, AF_NEAR to AF_FAR, ends); then
 * around the sharpest in steps of AF_FINE, and there it stays. Each place is measured two frames after
 * the lens was told to go there (it settles in less than one). The lens is only ever moved a step at a
 * time: thrown across its travel it knocked, audibly, against its stop at 0. In focus, it stays until
 * the middle has been a good deal less sharp or quite differently lit for a second, and then until
 * the picture has kept still for a third of one: no searching while the phone is being moved.
 * A focus asked for (a tap: AutoFocusNow, on the window AFWindowParams gave) sweeps instead: the
 * lens is walked to the nearer end of its travel, then measured towards the other in steps of
 * AF_STEP until it is past the sharpest (two steps in a row well under it), then around the sharpest
 * -- it finds what was tapped however far out of focus it was, where the climb gave up on the flat
 * of the curve.
 */
enum { AF_WATCH, AF_STEADY, AF_CLIMB, AF_SWEEP, AF_FINE_SEARCH, AF_SETTLE };
#define AF_NEAR         16              /* (off the stop at 0) */
#define AF_FAR          768             /* (its module file's actuator region goes to 700; near 1023 the PM8008i's LDO5 said over-current) */
#define AF_STEP         48
#define AF_FINE         12

struct af {
	int             state;
	uint32_t        at, target;     /* where the lens was told to go; where it is going a step at a time */
	unsigned        wait;           /* frames before the next measurement */
	int             way;            /* +1 nearer, -1 further */
	bool            turned;
	unsigned        worse;          /* steps in a row less sharp than the sharpest */
	uint32_t        start, best, fine_to;
	float           best_sharpness;
	float           sharpness, level;       /* in focus: the middle's, to watch */
	float           last_sharpness, last_level;
	unsigned        unlike, steady, steps;
	bool            now;            /* asked for: no waiting for the picture to keep still */
	bool            sweep;          /* ... and the whole travel measured */
	float           sum_sharpness, sum_level;
	unsigned        measured;
	unsigned        watch_skip;     /* in focus: frames since the last look */
	/*
	 * (2026-11-29, WEEK-1121 N44) boot-arg af_fast=1: a tap's sweep measures each place on one frame even in the dark
	 * (two before), and then goes straight to the top of a parabola through the sharpest place and its two neighbours
	 * instead of the fine search around it (5 more places). The owner: focus works but "not that fast" -- session A at
	 * night, 15 frames a second, 3 frames a place: 15 places of the sweep + 5 fine + the settle = 29 moves, ~4-5 s.
	 */
	bool            fast;
	unsigned        samples;        /* the sweep's places and their sharpness, in the order measured */
	uint32_t        sample_at[24];
	float           sample_sharpness[24];
	uint64_t        asked;          /* mach_absolute_time() of the tap (AutoFocusNow), 0 when none is under way */
	unsigned        frames;         /* frames since the tap */
};

/* where a tap's sweep had its sharpest place, the top of a parabola through it and the places either side (af_fast) */
static uint32_t
af_peak(const struct af *af)
{
	unsigned i, top = 0;

	for (i = 1; i < af->samples; i++) {
		if (af->sample_sharpness[i] > af->sample_sharpness[top]) {
			top = i;
		}
	}
	if (af->samples == 0) {
		return af->best;
	}
	if (top == 0 || top + 1 >= af->samples) {
		return af->sample_at[top];              /* (an end of what was measured: no neighbour on one side) */
	}
	int h = (int)af->sample_at[top] - (int)af->sample_at[top - 1];
	float a = af->sample_sharpness[top - 1], b = af->sample_sharpness[top], c = af->sample_sharpness[top + 1];
	float d = a - 2 * b + c;

	if ((int)af->sample_at[top + 1] - (int)af->sample_at[top] != h || d >= 0) {
		return af->sample_at[top];              /* (not evenly spaced, or no top to the curve) */
	}
	float offset = (float)h * (a - c) / (2 * d);

	if (offset > fabsf((float)h) / 2) {
		offset = fabsf((float)h) / 2;
	} else if (offset < -fabsf((float)h) / 2) {
		offset = -fabsf((float)h) / 2;
	}
	return (uint32_t)((int)af->sample_at[top] + (int)lroundf(offset));
}

static double
af_ms_since(uint64_t t)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return (double)(mach_absolute_time() - t) * tb.numer / tb.denom / 1e6;
}

static void
af_go(int device, struct af *af, uint32_t target)
{
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FOCUS };

	af->target = target < AF_NEAR ? AF_NEAR : target > AF_FAR ? AF_FAR : target;
	c.a = af->at < af->target ? (af->target - af->at > AF_STEP ? af->at + AF_STEP : af->target) :
	    (af->at - af->target > AF_STEP ? af->at - AF_STEP : af->target);
	af->at = c.a;
	/*
	 * The lens settles in a few milliseconds; what is spoilt is the frame being exposed while it moved
	 * (written at a frame's end, the next one's exposure has begun): one frame let go by before a
	 * measurement, none on the way.
	 */
	af->wait = af->at == af->target ? 1 : 0;
	af->steps++;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	(void)write(device, &c, sizeof(c));
}

static void
af_frame(int device, struct af *af, const struct hakios_camera_frame *f, const uint8_t *raw, const float window[4], bool locked)
{
	float level, sharpness;
	unsigned needed = f->gain >= 16 * f->gain_unity ? 2 : 1;      /* (in the dark, two frames to a measurement) */

	if (f->focus == HAKIOS_CAMERA_NO_FOCUS) {
		return;
	}
	af_stable_now = af->state == AF_WATCH;  /* (af_status=2's AFStable: settled, not searching) */
	if (af->fast && af->state == AF_SWEEP) {
		needed = 1;                             /* (af_fast: the sweep's curve is smooth in the dark too, 11-28) */
	}
	if (af->asked != 0) {
		af->frames++;
	}
	if (af->at == 0 && af->target == 0) {
		af->at = af->target = f->focus;         /* (where the kernel put it) */
	}
	if (af->wait > 0) {
		af->wait--;
		return;
	}
	if (af->at != af->target) {
		af_go(device, af, af->target);          /* (the next step of a longer way) */
		return;
	}
	/*
	 * In focus and watching, only every third frame is looked at (the sharpness took ~3.4 ms of every frame, 11-15),
	 * and none while the focus is locked -- watching then changes nothing. "A second unlike" is 10 looks, as it was
	 * 30 frames.
	 */
	if (af->state == AF_WATCH && af->sharpness > 0) {
		if (locked) {
			af->unlike = 0;
			return;
		}
		if (++af->watch_skip % 3 != 0) {
			return;
		}
	}
	sharpness = isp_sharpness(f, raw, window[0], window[1], window[2], window[3], &level);
	af->sum_sharpness += sharpness;
	af->sum_level += level;
	if (++af->measured < needed) {
		return;
	}
	sharpness = af->sum_sharpness / af->measured;
	level = af->sum_level / af->measured;
	af_peak_now = (int64_t)(sharpness * 1e6f);     /* (af_status=2's FocusPeakSumArray) */
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	switch (af->state) {
	case AF_WATCH:
		if (locked || (af->sharpness > 0 && sharpness > af->sharpness * 0.6f && level > af->level * 0.7f &&
		    level < af->level * 1.4f)) {
			af->unlike = 0;
			return;
		}
		if (af->sharpness > 0 && ++af->unlike < 10) {
			return;
		}
		af->state = AF_STEADY;
		af->steady = 0;
		af->last_sharpness = sharpness;
		af->last_level = level;
		return;
	case AF_STEADY:
		if (fabsf(sharpness - af->last_sharpness) < 0.15f * af->last_sharpness && fabsf(level - af->last_level) < 0.1f * af->last_level) {
			af->steady++;
		} else {
			af->steady = 0;
		}
		af->last_sharpness = sharpness;
		af->last_level = level;
		if (af->steady < 10 && !af->now) {
			return;
		}
		af->now = false;
		if (af->sweep) {
			af->sweep = false;
			af->state = AF_SWEEP;
			af->best_sharpness = -1;
			af->worse = 0;
			af->steps = 0;
			af->samples = 0;
			af->way = af->at - AF_NEAR < AF_FAR - af->at ? 1 : -1;
			af_go(device, af, af->way > 0 ? AF_NEAR : AF_FAR);     /* (walked there a step at a time) */
			return;
		}
		af->state = AF_CLIMB;
		af->best = af->start = af->at;
		af->best_sharpness = sharpness;
		af->way = af->at + AF_STEP > AF_FAR ? -1 : 1;
		af->turned = false;
		af->worse = 0;
		af->steps = 0;
		af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
		return;
	case AF_CLIMB: {
		int next = (int)af->at + af->way * AF_STEP;
		bool end = next < AF_NEAR || next > AF_FAR;

		if (sharpness > af->best_sharpness * 1.02f) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else {
			af->worse++;
		}
		if (af->worse < 2 && !end) {
			af_go(device, af, (uint32_t)next);
			return;
		}
		next = (int)af->best - af->way * AF_STEP;
		if (!af->turned && af->best == af->start && next >= AF_NEAR && next <= AF_FAR) {
			/* not sharper that way at all: the other way, from where it started */
			af->turned = true;
			af->way = -af->way;
			af->worse = 0;
			af_go(device, af, (uint32_t)next);
			return;
		}
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + 2 * AF_FINE > AF_FAR ? AF_FAR : af->best + 2 * AF_FINE;
		af_go(device, af, af->best > 2 * AF_FINE + AF_NEAR ? af->best - 2 * AF_FINE : AF_NEAR);
		return;
	}
	case AF_SWEEP:
		say("focus: sweep: %u %.4f", af->at, sharpness);
		if (af->samples < sizeof(af->sample_at) / sizeof(af->sample_at[0])) {
			af->sample_at[af->samples] = af->at;
			af->sample_sharpness[af->samples++] = sharpness;
		}
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else if (sharpness < af->best_sharpness * 0.85f) {
			af->worse++;
		}
		if (af->worse < 2 && (int)af->at + af->way * AF_STEP >= AF_NEAR && (int)af->at + af->way * AF_STEP <= AF_FAR) {
			af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
			return;
		}
		if (af->fast) {
			uint32_t peak = af_peak(af);

			say("focus: sweep: the sharpest %u, the parabola's top %u (af_fast)", af->best, peak);
			af->state = AF_SETTLE;
			af_go(device, af, peak);
			return;
		}
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + 2 * AF_FINE > AF_FAR ? AF_FAR : af->best + 2 * AF_FINE;
		af_go(device, af, af->best > 2 * AF_FINE + AF_NEAR ? af->best - 2 * AF_FINE : AF_NEAR);
		return;
	case AF_FINE_SEARCH:
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
		}
		if (af->at + AF_FINE <= af->fine_to) {
			af_go(device, af, af->at + AF_FINE);
			return;
		}
		af->state = AF_SETTLE;
		af_go(device, af, af->best);
		return;
	case AF_SETTLE:
		af->state = AF_WATCH;
		af->sharpness = sharpness;
		af->level = level;
		af->unlike = 0;
		if (af->asked != 0) {
			/* (N44's measure: the tap to the lens settled, in frames and ms) */
			say("focus: the lens at %u after %u moves (sharpness %.3f), %u frames and %.0f ms after the tap%s", af->at,
			    af->steps, sharpness, af->frames, af_ms_since(af->asked), af->fast ? " (af_fast)" : "");
			af->asked = 0;
			af_status_now = 4;              /* (af_status: the tap's focus done) */
		} else {
			say("focus: the lens at %u after %u moves (sharpness %.3f)", af->at, af->steps, sharpness);
		}
		return;
	}
}

/* the sensor's colour tuning, when the image has one (fw/camera-<sensor>.isp, tools/camtuning.py) */
static void
load_tuning(struct isp *isp, uint32_t sensor)
{
	/* (redmi-k40: the kernel's indexes, bsd/dev/hakios.camera.c sensors[]) */
	static const char *const names[] = { "s5k5e9", "imx582", "s5k3t2", "imx355" };
	char path[96];

	if (sensor >= sizeof(names) / sizeof(names[0])) {
		return;
	}
	snprintf(path, sizeof(path), "/redwood/fw/camera-%s.isp", names[sensor]);
	if (isp_load_tuning(isp, path)) {
		say("the %s's colour tuning from %s: %u colour matrices' lights, %u lens shadings'", names[sensor], path,
		    isp->tuning->ccm.lights, isp->tuning->lsc.lights);
	} else {
		say("no colour tuning for the %s (%s): no colour matrix, no lens shading", names[sensor], path);
		isp_set_ccm(isp, (const float[9]){ 1, 0, 0, 0, 1, 0, 0, 0, 1 });
		isp->lsc.on = false;
	}
}

static void *
worker(void *context)
{
	CMBaseObjectRef o = context;
	struct stream *s = stream_of(o);
	struct hakios_camera_frame head;
	struct isp isp;
	struct isp_stats st;
	uint8_t *buffer = NULL;
	size_t bytes = 0;
	uint32_t tuned_for = ~0u;
	bool switched = false, af_notify_due = false;
	float lux = -1, cct = -1;
	struct af af = { 0 };
	int device = open(HAKIOS_CAMERA_DEVICE, O_RDWR), failures = 0;
	/*
	 * Where a frame's time goes in this process (11-15: mediaserverd at 35-146% of a core whenever an application
	 * shows the camera): the read (the kernel's cache maintenance and copy of the whole frame), the statistics
	 * (measure, white balance, tuning, exposure), focus, and the pictures given to the graph -- summed over 300
	 * frames and said with the frame rate seen.
	 */
	struct { uint64_t read, stats, focus, give, began; uint32_t frames, given; } took = { 0 };
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	pthread_setname_np("hakios-camera");
	if (device < 0) {
		say("no %s (%s): no frames", HAKIOS_CAMERA_DEVICE, strerror(errno));
		return NULL;
	}
	isp_init(&isp);
	const bool ae30 = s->camera->sensor == 1 && continuous_ae_requested();
	/* boot-arg cam_stats=N: the exposure's and white balance's statistics from every Nth cell each way (4, the old
	   way, by default; 8 reads a quarter as many: WEEK-1121 E1) */
	isp.stats_step = boot_arg_number("cam_stats", 8);
	if (isp.stats_step < 1 || isp.stats_step > 32) {
		isp.stats_step = 4;
	}
	if (isp.stats_step != 4) {
		say("statistics from every %u%s cell each way (cam_stats)", isp.stats_step, isp.stats_step == 1 ? "" : "th");
	}
	/* boot-arg cam_gather=1: the preview's cells only where the picture takes them (the same picture); 2: and the
	   cells' road for narrower pictures (WEEK-1121 E4); 0 / absent: the old way */
	isp.gather = boot_arg_number("cam_gather", 1);
	if (isp.gather > 2) {
		isp.gather = 0;
	}
	if (isp.gather != 0) {
		say("the preview's cells: only those the picture takes%s (cam_gather=%u)", isp.gather == 2 ?
		    ", and for pictures to a quarter of the crop" : "", isp.gather);
	}
	render_pieces = boot_arg_number("cam_pieces", 32);
	if (render_pieces < 1 || render_pieces > 64) {
		render_pieces = 8;
	}
	if (render_pieces != 8) {
		say("pictures made in %u pieces (cam_pieces)", render_pieces);
	}
	/* boot-arg cam_bigout=N: a moving output of the photograph's size made from the preview's picture, every Nth frame */
	bigout_every = boot_arg_number("cam_bigout", 1);       /* (12-17: on by default, the owner's word; =0 off) */
	bigout_every = bigout_every > 30 ? 30 : bigout_every;
	if (bigout_every == 1) {
		say("cam_bigout=1: a moving-picture output of the photograph's size beside a smaller preview is made from the "
		    "preview's picture, scaled up, every frame");
	} else if (bigout_every != 0) {
		say("cam_bigout=%u: a moving-picture output of the photograph's size beside a smaller preview is made from the "
		    "preview's picture, scaled up, and given one frame in %u", bigout_every, bigout_every);
	}
	outputs_count_afresh(s);
	/* boot-args cam_tone=0..100 (a contrast S-curve on top of sRGB's) and cam_sat=N % (saturation): the look (N48) */
	{
		unsigned tone = boot_arg_number("cam_tone", 0), sat = boot_arg_number("cam_sat", 100);

		isp_set_look(&isp, tone, sat);
		if (tone != 0 || sat != 100) {
			say("the look: contrast curve %u, saturation %u%% (cam_tone, cam_sat)", tone > 100 ? 100 : tone, sat);
		}
	}
	/* boot-arg af_fast=1: a tap's focus sweep on one frame a place and a parabola instead of the fine search (N44) */
	af.fast = boot_arg_number("af_fast", 0) == 1;
	if (af.fast) {
		say("focus: a tap's sweep one frame a place, then the parabola's top (af_fast)");
	}
	/* boot-arg af_status=1: the frames' AFStatus 2 while a tap's focus is under way, then 4 (N44) */
	af_status_report = boot_arg_number("af_status", 0) >= 1;
	af_done_keys = boot_arg_number("af_status", 0) == 2;
	probe_init();                           /* (af_probe=1, N44) */
	af_notify_init();                       /* (af_notify=1, N44) */
	af_status_now = 0;
	af_stable_now = 1;
	af_peak_now = 0;
	if (af_status_report) {
		say("focus: the frames' AFStatus follows a tap's focus, 2 then 4 (af_status)%s",
		    af_done_keys ? "; with AFStable, FocusPeakSumArray and CurrentFocusPosition (af_status=2)" : "");
	}
	while (s->running && failures < 5) {
		ssize_t n;

		if (buffer == NULL) {
			n = read(device, &head, sizeof(head));
			if (n != (ssize_t)sizeof(head)) {
				failures += n < 0 && errno == EAGAIN ? 0 : 1;
				if (n < 0 && errno == EIO) {
					say("the kernel's camera has had a fault: no frames");
					break;
				}
				continue;
			}
			if (head.sensor != s->camera->sensor) {
				/* another camera's frames (the kernel's last sensor): changed, and the next ones are this one's */
				if (!switched) {
					struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = s->camera->sensor, .b = ~0u };

					switched = true;
					say("the kernel's frames are camera %u's: to %u, the %s", head.sensor, s->camera->sensor, s->camera->name);
					(void)write(device, &c, sizeof(c));
				}
				continue;
			}
			bytes = sizeof(head) + (size_t)head.stride * head.height;
			buffer = malloc(bytes);
			say("frames of %ux%u from the kernel (the %s)", head.width, head.height, s->camera->name);
			continue;
		}
		uint64_t t_read = mach_absolute_time();

		/*
		 * (to compare: the preview's pixels the old way while /var/tmp/hakios-isp-old is there -- usbsh "fill
		 * /var/tmp/hakios-isp-old 1" makes it, "... 0" takes it away; looked at every 30 frames)
		 */
		if (s->frames % 30 == 0) {
			bool plain = access("/var/tmp/hakios-isp-old", F_OK) == 0;

			if (plain != isp.plain_preview) {
				isp.plain_preview = plain;
				say("the preview's pixels: %s", plain ? "the old way (one at a time)" : "in runs (the new way)");
			}

			qos_class_t qos = access("/var/tmp/hakios-isp-urgent", F_OK) == 0 ? QOS_CLASS_USER_INTERACTIVE :
			    QOS_CLASS_USER_INITIATED;
			static bool said_qos;

			if (qos != render_qos || !said_qos) {
				render_qos = qos;
				said_qos = true;
				say("the preview's render workers: %s", qos == QOS_CLASS_USER_INTERACTIVE ?
				    "USER_INTERACTIVE (as urgent as the interface: /var/tmp/hakios-isp-urgent)" :
				    "USER_INITIATED (under the interface)");
			}
		}
		n = read(device, buffer, bytes);
		if (n != (ssize_t)bytes) {
			if (n < 0 && errno == EIO) {
				say("the kernel's camera has had a fault: no more frames");
				break;
			}
			failures += n < 0 && errno == EAGAIN ? 0 : 1;
			continue;
		}
		failures = 0;

		const struct hakios_camera_frame *f = (const void *)buffer;
		const uint8_t *raw = buffer + f->header_bytes;
		struct hakios_camera_command c;
		uint64_t t_stats = mach_absolute_time(), t_focus, t_give;

		if (took.frames == 0) {
			took.began = t_read;
		}
		took.read += t_stats - t_read;
		if (ae30) {
			isp_ae_feedback(&isp, f, s->max_fps);
			if (s->frames % 60 == 0 && f->reserved[0] == 2) {
				say("IMX582 ae30 mode=3 active=%u lines=%u frame=%u gain256=%u digital=%.3f pending=%u",
				    isp.ae30 ? 3u : 0u, f->exposure_lines, f->frame_lines, f->gain, isp.digital,
				    isp.pending_digital != 0);
			}
		}
		isp_measure(&isp, f, raw, &st);
		isp_awb(&isp, &st);
		/* (redmi-k40: the sensor itself, which iOS's back camera may be any of: reserved[0], its index + 1) */
		uint32_t physical = f->reserved[0] ? f->reserved[0] - 1 : f->sensor;
		if (physical != tuned_for) {
			tuned_for = physical;
			load_tuning(&isp, physical);
		}
		/*
		 * Slowly, a second or so: the colour temperature is guessed from the white balance, the tuning it
		 * picks changes what the white balance sees, and the colour matrix makes every swing of it plain.
		 */
		lux = lux < 0 ? lux_index(&isp, f) : lux * 0.9f + lux_index(&isp, f) * 0.1f;
		cct = cct < 0 ? colour_temperature(&isp) : cct * 0.97f + colour_temperature(&isp) * 0.03f;
		isp_tune(&isp, lux, cct);
		isp.zoom = s->zoom;
		isp.turned = s->camera->turned;
		if (isp_ae(&isp, f, &st, &c)) {
			if (write(device, &c, sizeof(c)) != (ssize_t)sizeof(c) && isp.ae30) {
				isp_ae_refused(&isp);
				if (s->frames % 60 == 0) {
					say("IMX582 ae30 request refused, retry from current frame");
				}
			}
		}
		if (s->af_now) {
			s->af_now = false;
			/* (whatever it was doing: at once, from the next frame) */
			af.state = AF_STEADY;
			af.now = true;
			af.sweep = true;
			af.asked = mach_absolute_time();
			af.frames = 0;
			/* (af_status: a tap's focus under way -- only where there is a lens motor to settle: a camera without one
			   would keep a 2, and with it the shutter, for ever) */
			af_status_now = f->focus != HAKIOS_CAMERA_NO_FOCUS ? 2 : 0;
			af_notify_due = af_notify;      /* (af_notify: AFOperationCompleted once it has settled) */
		}
		t_focus = mach_absolute_time();
		took.stats += t_focus - t_stats;
		af_frame(device, &af, f, raw, s->af_window, s->af_locked);
		if (af_notify_due && (af.asked == 0 || f->focus == HAKIOS_CAMERA_NO_FOCUS)) {
			af_notify_due = false;
			af_post_done(o);
		}
		t_give = mach_absolute_time();
		took.focus += t_give - t_focus;
		s->frames++;

		CFDictionaryRef metadata = frame_metadata(&isp, f, &st, s->port);

		/*
		 * Only once the graph has started the stream. Its PixelBufferHandler blocks hand the buffer
		 * to multiStreamCameraSourceNode_sendBufferToBufferServicingThread, which reaches into the
		 * source node's innards: called before the graph is started (or after it has been torn down)
		 * it walks a pointer that is not there yet and mediaserverd dies of SIGSEGV. The frames
		 * before that are read and thrown away, which is also what settles the exposure.
		 */
		if (metadata != NULL) {
			pthread_mutex_lock(&s->metadata_lock);
			if (s->metadata != NULL) {
				CFRelease(s->metadata);
			}
			s->metadata = CFRetain(metadata);
			pthread_mutex_unlock(&s->metadata_lock);
		}
		pthread_mutex_lock(&s->lock);
		if (s->graph_running) {
			give_frame(s, &isp, f, raw, metadata);
		}
		took.given += s->graph_running ? 1 : 0;
		pthread_mutex_unlock(&s->lock);
		if (metadata != NULL) {
			CFRelease(metadata);
		}
		took.give += mach_absolute_time() - t_give;
		if (++took.frames == 300) {
			double ms = (double)tb.numer / tb.denom / 1e6, n300 = took.frames;
			double wall = (double)(mach_absolute_time() - took.began) * ms;

			say("time a frame (last %u, %.1f a second, %u given to the graph): read %.2f ms, statistics %.2f, focus "
			    "%.2f, pictures %.2f", took.frames, wall > 0 ? n300 * 1000 / wall : 0, took.given, took.read * ms / n300,
			    took.stats * ms / n300, took.focus * ms / n300, took.give * ms / n300);
			say_outputs(s, took.frames, ms);
			memset(&took, 0, sizeof(took));
		}
		if (s->frames == 1 || s->frames % 300 == 0) {
			say("frame %llu: exposure %.1f ms, gain %.1fx, digital %.2fx, green %.0f above black; white balance R %.2f "
			    "B %.2f, lux index %.0f, about %.0f K", f->sequence, f->exposure_lines * (double)f->line_ns / 1e6,
			    (double)f->gain / f->gain_unity, isp.digital, st.mean[1], isp.wb[0], isp.wb[2], lux, cct);
		}
	}
	/* (a short session -- an application's camera cell opened for seconds -- said too, if it had 30 frames) */
	if (took.frames >= 30) {
		double ms = (double)tb.numer / tb.denom / 1e6, nf = took.frames;
		double wall = (double)(mach_absolute_time() - took.began) * ms;

		say("time a frame (last %u, %.1f a second, %u given to the graph): read %.2f ms, statistics %.2f, focus %.2f, "
		    "pictures %.2f", took.frames, wall > 0 ? nf * 1000 / wall : 0, took.given, took.read * ms / nf,
		    took.stats * ms / nf, took.focus * ms / nf, took.give * ms / nf);
		say_outputs(s, took.frames, ms);
	}
	outputs_count_afresh(s);
	free(buffer);
	close(device);
	say("the frames stopped (%llu)", s->frames);
	return NULL;
}

/*
 * Reading frames from the kernel and giving them to the graph are two things: the first begins when
 * the capture graph reserves the stream (`graph` false, from the device's RequestStreams: the sensor
 * takes a moment to settle and the exposure longer), the second only when the graph starts the
 * stream itself (`graph` true, the FigCaptureStream start method).
 */
static CMBaseObjectRef all_streams[2];  /* the device's, back and front */
static OSStatus stream_stop(CMBaseObjectRef o);

static OSStatus
stream_begin(CMBaseObjectRef o, bool graph)
{
	struct stream *s = stream_of(o);

	if (graph) {
		/* (12-15: and what each output is asked for this time -- VideoOutputsEnabled is said once a process) */
		char outputs[200];
		size_t n = 0;

		outputs[0] = '\0';
		pthread_mutex_lock(&s->lock);
		s->graph_running = true;
		for (int i = 0; i < OUTPUTS && n < sizeof(outputs) - 1; i++) {
			uint32_t w, h, pf;

			s->out[i].session = 0;
			if (pool_shape(&s->out[i], &w, &h, &pf)) {
				n += (size_t)snprintf(outputs + n, sizeof(outputs) - n, "%s %s %s %ux%u %c%c%c%c", i ? "," : ";", s->out[i].name,
				    s->out[i].enabled ? "on" : "off", w, h, pf >> 24 & 255, pf >> 16 & 255, pf >> 8 & 255, pf & 255);
			} else {
				n += (size_t)snprintf(outputs + n, sizeof(outputs) - n, "%s %s %s, no pool", i ? "," : ";", s->out[i].name,
				    s->out[i].enabled ? "on" : "off");
			}
		}
		pthread_mutex_unlock(&s->lock);
		say("stream: the graph starts the stream (format %d)%s", s->format_index, outputs);
	}
	if (s->running) {
		return 0;
	}
	/* one camera at a time: the kernel gives one sensor's frames (the other stream's worker stopped first) */
	for (int i = 0; i < 2; i++) {
		if (all_streams[i] != NULL && all_streams[i] != o && stream_of(all_streams[i])->running) {
			say("stream: the %s's frames stop for the %s's", stream_of(all_streams[i])->camera->name, s->camera->name);
			(void)stream_stop(all_streams[i]);
		}
	}
	s->running = true;
	s->frames = 0;
	say("stream: frames begin (format %d)", s->format_index);
	if (pthread_create(&s->worker, NULL, worker, o) != 0) {
		s->running = false;
		return ERR_UNSUPPORTED;
	}
	s->worker_started = true;
	return 0;
}

static OSStatus
stream_start(CMBaseObjectRef o)
{
	return stream_begin(o, true);
}

static OSStatus
stream_stop(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	say("stream: stop (%llu frames, %llu pictures given)", (unsigned long long)s->frames,
	    (unsigned long long)s->out[0].delivered);
	pthread_mutex_lock(&s->lock);
	s->graph_running = false;
	for (int i = 0; i < OUTPUTS; i++) {
		let_go(&s->out[i]);
	}
	pthread_mutex_unlock(&s->lock);
	s->running = false;
	if (s->worker_started) {
		pthread_join(s->worker, NULL);
		s->worker_started = false;
	}
	return 0;
}

static void
add_absent(const void *key, const void *value, void *context)
{
	if (!CFDictionaryContainsKey(context, key)) {
		CFDictionarySetValue(context, key, value);
	}
}

/*
 * The frame's metadata into the sample buffer the graph made of our pixel buffer: the pixel buffer's
 * own dictionary (make()), the same object, else the last frame's; whatever the graph has put in a
 * dictionary of the sample buffer's already stays as it is.
 */
static OSStatus
stream_add_attachments(CMBaseObjectRef o, CMSampleBufferRef sbuf, CFDictionaryRef options)
{
	struct stream *s = stream_of(o);
	static bool said;
	CVImageBufferRef image = sbuf != NULL ? CMSampleBufferGetImageBuffer(sbuf) : NULL;
	CFTypeRef ours = image != NULL && md_attachment != NULL ? CVBufferGetAttachment(image, md_attachment, NULL) : NULL, theirs;
	CFMutableDictionaryRef m;

	if (!said) {
		said = true;
		say("stream: AddAttachmentsToSampleBuffer (options %s): the frames' metadata %s", options ? "given" : "none",
		    md_attachment != NULL ? "attached" : "NOT THERE");
	}
	if (md_attachment == NULL || sbuf == NULL) {
		return 0;
	}
	if (ours != NULL && CFGetTypeID(ours) == CFDictionaryGetTypeID()) {
		CFRetain(ours);
	} else {
		pthread_mutex_lock(&s->metadata_lock);
		ours = s->metadata == NULL ? NULL : af_probe ? probe_dict(s->metadata) :
		    CFDictionaryCreateMutableCopy(NULL, 0, s->metadata);
		pthread_mutex_unlock(&s->metadata_lock);
	}
	if (ours == NULL) {
		return 0;
	}
	theirs = CMGetAttachment(sbuf, md_attachment, NULL);
	if (theirs == ours) {
		CFRelease(ours);
		return 0;
	}
	probe_quiet++;
	if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID()) {
		/* (af_probe: the merged dictionary has the logging callbacks too) */
		m = af_probe ? probe_dict(theirs) : CFDictionaryCreateMutableCopy(NULL, 0, theirs);
		CFDictionaryApplyFunction(ours, add_absent, m);
	} else {
		m = (CFMutableDictionaryRef)CFRetain(ours);
	}
	probe_quiet--;
	CMSetAttachment(sbuf, md_attachment, m, kCMAttachmentMode_ShouldPropagate);
	CFRelease(m);
	CFRelease(ours);
	return 0;
}

static OSStatus
stream_invalidate(CMBaseObjectRef o)
{
	(void)stream_stop(o);
	return 0;
}

static void
stream_finalize(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	(void)stream_stop(o);
	for (int i = 0; i < OUTPUTS; i++) {
		if (s->out[i].config) {
			CFRelease(s->out[i].config);
		}
		if (s->out[i].handler) {
			CFRelease(s->out[i].handler);
		}
	}
	if (s->formats) {
		CFRelease(s->formats);
	}
	if (s->supported) {
		CFRelease(s->supported);
	}
	if (s->colour_info) {
		CFRelease(s->colour_info);
	}
	if (s->metadata) {
		CFRelease(s->metadata);
	}
	if (s->torch >= 0) {
		close(s->torch);
	}
}

static CFStringRef
stream_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<HakiosCaptureStream: the wide camera>"));
}

static const struct base_class stream_base = {
	1, sizeof(struct stream), NULL, stream_invalidate, stream_finalize, stream_description, stream_copy_property, stream_set_property,
	NULL, NULL, NULL
};
static const struct stream_class stream_derived = { 2, stream_start, stream_stop, stream_add_attachments };
static const struct vtable stream_vtable = { NULL, &stream_base, &stream_derived };

static CMBaseObjectRef
stream_create(CFAllocatorRef allocator, const struct camera *camera, CFStringRef port)
{
	CMBaseObjectRef o = NULL;
	struct stream *s;

	if (derived_create(allocator, &stream_vtable, stream_class_id(), &o) != 0 || o == NULL) {
		say("the stream cannot be made");
		return NULL;
	}
	s = stream_of(o);
	memset(s, 0, sizeof(*s));
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->metadata_lock, NULL);
	s->torch = -1;
	s->min_fps = 2;
	s->zoom = 1;
	s->af_window[0] = s->af_window[1] = 0.3f;
	s->af_window[2] = s->af_window[3] = 0.7f;
	s->max_fps = 30;
	s->camera = camera;
	s->port = port;
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].name = output_names[i];
	}

	CFDictionaryRef f[2] = { format(camera->formats[0][0], camera->formats[0][1], camera->formats[0][2], false, camera->fov),
		format(camera->formats[1][0], camera->formats[1][1], camera->formats[1][2], false, camera->fov) };

	s->formats = CFArrayCreate(NULL, (const void **)f, 2, &kCFTypeArrayCallBacks);
	s->supported = supported(stream_props, sizeof(stream_props) / sizeof(stream_props[0]));
	CFRelease(f[0]);
	CFRelease(f[1]);
	return o;
}

/* ---- the device ------------------------------------------------------------------------------------- */

struct device {
	CFArrayRef      streams;
	CFDictionaryRef supported;
};

static OSStatus
device_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct device *d = derived_storage(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "StreamArray")) {
		value = CFRetain(d->streams);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(d->supported);
	} else if (key_is(key, "SupportedSynchronizedStreamsGroups")) {
		value = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	} else {
		say_once("device: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus
device_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	(void)o;
	say_once("device: set (not used)", key, value);
	return 0;
}

static unsigned requests, relinquishes;

static OSStatus
device_request_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	if (requests++ < 3) {
		say("device: streams asked for (%ld)%s", streams ? (long)CFArrayGetCount(streams) : 0L, options ? ", with options" : "");
		if (options != NULL) {
			say_once("device: the request's options", CFSTR("RequestStreams"), options);
		}
	}
	/*
	 * Requesting a stream is this device's cue to begin producing: mediaserverd's capture graph
	 * configures the stream (it installs the PrimaryScaler PixelBufferHandler) and then reserves the
	 * streams through here, but it never calls the FigCaptureStream start method, so start the stream's
	 * frame worker from the reservation. stream_start is idempotent (it no-ops when already running),
	 * and relinquish does not stop the worker, so the reservation thrash does not tear it down.
	 */
	if (streams != NULL) {
		CFIndex n = CFArrayGetCount(streams);

		for (CFIndex i = 0; i < n; i++) {
			CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams, i);

			if (st != NULL) {
				(void)stream_begin(st, false);
			}
		}
	}
	return 0;
}

static OSStatus
device_relinquish_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	(void)options;
	if (relinquishes++ < 3) {
		say("device: streams given back (%ld)", streams ? (long)CFArrayGetCount(streams) : 0L);
	} else if (relinquishes % 1000 == 0) {
		say("device: streams given back %u times", relinquishes);
	}
	return 0;
}

static OSStatus
device_invalidate(CMBaseObjectRef o)
{
	(void)o;
	return 0;
}

static void
device_finalize(CMBaseObjectRef o)
{
	struct device *d = derived_storage(o);

	if (d->streams) {
		CFRelease(d->streams);
	}
	if (d->supported) {
		CFRelease(d->supported);
	}
}

static CFStringRef
device_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<HakiosCaptureDevice: the Redmi K40's wide camera>"));
}

static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, device_description, device_copy_property, device_set_property,
	NULL, NULL, NULL
};
static const struct device_class device_derived = { 3, NULL, device_request_streams, device_relinquish_streams, NULL };
static const struct vtable device_vtable = { NULL, &device_base, &device_derived };

/* The vendor's device create function (as H10ISPCaptureDeviceCreate is called). */
OSStatus hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out);

OSStatus
hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out)
{
	static bool found, usable;
	CMBaseObjectRef device = NULL, stream[2];
	struct device *d;

	(void)options;
	if (!found) {
		found = true;
		usable = find_functions();
	}
	if (!usable || out == NULL) {
		return ERR_UNSUPPORTED;
	}
	if ((stream[0] = stream_create(allocator, &cameras[0], port_back)) == NULL) {
		return ERR_UNSUPPORTED;
	}
	if ((stream[1] = stream_create(allocator, &cameras[1], port_front)) == NULL) {
		CFRelease(stream[0]);
		return ERR_UNSUPPORTED;
	}
	if (derived_create(allocator, &device_vtable, device_class_id(), &device) != 0 || device == NULL) {
		CFRelease(stream[0]);
		CFRelease(stream[1]);
		say("the device cannot be made");
		return ERR_UNSUPPORTED;
	}
	d = derived_storage(device);
	memset(d, 0, sizeof(*d));
	d->streams = CFArrayCreate(NULL, (const void **)stream, 2, &kCFTypeArrayCallBacks);
	all_streams[0] = stream[0];             /* (kept by the device's array) */
	all_streams[1] = stream[1];
	d->supported = supported(device_props, sizeof(device_props) / sizeof(device_props[0]));
	CFRelease(stream[0]);
	CFRelease(stream[1]);
	*out = device;
	say("the device made: two streams, the back camera and the front one");
	return 0;
}
