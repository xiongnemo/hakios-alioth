/*
 * libhakios.media.dylib: code of ours inside mediaserverd (see inject.c for how it gets there).
 *
 * mediaserverd is the audio server, and also the camera's: the capture stack of CMCapture lives
 * in the same process. Soon after it starts, that stack "prewarms" the Core Image filters of the
 * portrait mode, for which Core Image wants an OpenGL ES context; there is no GPU, the context
 * has no functions behind it, and the daemon jumps to address 0 -- every time launchd restarts
 * it. Nobody is going to take a portrait here: the prewarming is skipped.
 *
 * What the daemon is wanted for meanwhile is neither sound nor the camera: it is where
 * VideoToolbox decodes for everybody else (the service com.apple.coremedia.decompressionsession),
 * and a HEIC picture is HEVC inside. Without the daemon ImageIO has "no way to decode a HEIC",
 * and the stock wallpaper of iOS 16, whose layers are four such pictures, is its gradient alone.
 * There is no hardware decoder here; VideoToolbox takes its software one (VCPHEVC.videocodec).
 *
 * The flashlight (only where the kernel has one: torch=3, /dev/hakios-torch): Control Center's
 * button and AVFlashlight reach FigFlashlight in here, which asks the capture stack's device vendor
 * (+[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor]) for the camera device and its back
 * camera's stream, and sets the stream's "TorchLevel" (0 to 1). Without a camera there is no
 * vendor (it is nil), every message to it does nothing, and FigFlashlight says it has set the level
 * when nothing has been. So where there is no vendor, FigFlashlight -- and only FigFlashlight,
 * by where it calls from -- is given one of ours, with a device and a stream whose torch level goes
 * to the kernel (see flashlight_*() below). Everybody else still gets none, as before.
 *
 * The camera (only where the kernel has one: cam=5, /dev/hakios-camera): the vendor is made for
 * everybody, with the create function of our capture device (camera_device.c) in place of the
 * one H10ISP.mediacapture would give for the iPhone's ISP; the capture graph is built around it and
 * its frames reach Camera.app's preview (see camera_device.c). Its stream takes the torch level too,
 * so FigFlashlight would need nothing of its own then (not tried yet).
 *
 * What the capture stack asks of hardware this phone has none of is refused here: there is no ISP
 * processing session, so there can be no video stabilization (see video_stabilization_method below).
 *
 * CMCapture is not loaded yet when this library is: the methods are replaced when its image
 * arrives.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */

static uintptr_t slide;

/* +[BWCoreImageFilterRenderer prewarmPortraitFilterVersion:semanticStyleFilters:] */
static void
prewarm_portrait_filter(__unused id self, __unused SEL selector, __unused int version, __unused BOOL styles)
{
}

/* ---- the flashlight ------------------------------------------------------------------------------- */

static int torch = -1;                  /* /dev/hakios-torch */
static bool camera;                     /* /dev/hakios-camera is there */
extern int hakios_camera_device_create(const void *allocator, const void *options, void **out);
static Class vendor_class, device_class, stream_class;
static IMP original_shared_vendor;
static unsigned torch_said;

/*
 * FigFlashlight's functions that ask for the vendor, unslid (20F66): flashlight_IsAvailable,
 * _NotifyForCurrentState and _setupDevice lie together, _teardownDevice apart.
 */
static const struct { uintptr_t from, to; } flashlight_code[] = {
	{ 0x1a1fb0830UL, 0x1a1fb0c5cUL }, { 0x1a1eee5c0UL, 0x1a1eee6e8UL },
};

/* +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor] */
static id
shared_vendor(id self, SEL selector)
{
	uintptr_t caller = (uintptr_t)__builtin_return_address(0) - slide;
	id vendor = ((id (*)(id, SEL))original_shared_vendor)(self, selector);
	static id ours, camera_vendor;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

	if (vendor != NULL) {
		return vendor;
	}
	if (!camera && access("/dev/hakios-camera", F_OK) == 0) {
		camera = true;          /* (should the kernel have made it after mediaserverd started) */
		say("hakios: mediaserverd: the kernel has a camera (/dev/hakios-camera)\n");
	}
	if (camera) {
		pthread_mutex_lock(&lock);
		if (camera_vendor == NULL) {
			id made = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("BWFigCaptureDeviceVendor"), sel_registerName("alloc"));

			camera_vendor = ((id (*)(id, SEL, void *))objc_msgSend)(made, sel_registerName("initWithDeviceCreateFunction:"),
			    (void *)hakios_camera_device_create);
			say("hakios: mediaserverd: the camera's device vendor %s\n", camera_vendor ? "made (camera_device.c)" :
			    "CANNOT BE MADE");
		}
		pthread_mutex_unlock(&lock);
		return camera_vendor;
	}
	for (size_t i = 0; torch >= 0 && i < sizeof(flashlight_code) / sizeof(flashlight_code[0]); i++) {
		if (caller >= flashlight_code[i].from && caller < flashlight_code[i].to) {
			if (ours == NULL) {
				ours = class_createInstance(vendor_class, 0);
				say("hakios: mediaserverd: no camera, so no device vendor: FigFlashlight gets the flashlight's own\n");
			}
			return ours;
		}
	}
	return NULL;
}

static void
flashlight_set(uint32_t level)
{
	ssize_t written = write(torch, &level, sizeof(level));

	if (written != (ssize_t)sizeof(level) || torch_said < 40) {
		torch_said++;
		say("hakios: mediaserverd: the flashlight at %u of 1000%s\n", level, written == (ssize_t)sizeof(level) ? "" :
		    " (NOT TAKEN by /dev/hakios-torch)");
	}
}

/* the vendor's: one client, one device, always available to it */
static int
flashlight_register(__unused id self, __unused SEL selector, __unused int pid, __unused id description, __unused int priority,
    __unused BOOL steal, __unused BOOL share, __unused id handler)
{
	return 1;
}

static id
flashlight_copy_device(__unused id self, __unused SEL selector, __unused int client, __unused BOOL inform, int *error)
{
	if (error != NULL) {
		*error = 0;
	}
	return class_createInstance(device_class, 0);
}

static id
flashlight_copy_stream(__unused id self, __unused SEL selector, __unused int position, __unused int type, id device)
{
	return device != NULL && object_getClass(device) == device_class ? class_createInstance(stream_class, 0) : NULL;
}

static void
flashlight_take_back(__unused id self, __unused SEL selector, __unused id device, __unused int client, __unused BOOL inform)
{
	flashlight_set(0);
}

static BOOL
flashlight_active_equals(__unused id self, __unused SEL selector, id device)
{
	return device == NULL || object_getClass(device) == device_class;
}

/* the stream's -supportedProperties: none that FigFlashlight looks for ("HighCurrentTorchEnabled") */
static id
flashlight_stream_properties(__unused id self, __unused SEL selector)
{
	static CFDictionaryRef none;

	if (none == NULL) {
		none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	return (id)none;
}

/* the stream's -setProperty:value: -- "TorchLevel", 0 to 1, as thousandths to the kernel */
static int
flashlight_stream_set(__unused id self, __unused SEL selector, id key, id value)
{
	float level = 0;

	if (key != NULL && CFEqual((CFTypeRef)key, CFSTR("TorchLevel"))) {
		if (value != NULL && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &level);
		}
		level = level < 0 ? 0 : level > 1 ? 1 : level;
		flashlight_set((uint32_t)(level * 1000 + 0.5f));
	}
	return 0;
}

/*
 * Video stabilization, of which this hardware has none: the capture graph's VIS node
 * (-[FigCaptureVISPipeline _newVISNodeWithUpstreamOutput:...]) is made with the ISP's processing
 * session, and this device has no such session, so the node comes back nil, the VIS pipeline with
 * it, the movie file sink's tail pipeline with that, and captureSession_buildGraphWithConfiguration
 * tears the whole graph down -- the preview too, for all that the preview has nothing to do with
 * stabilizing a recording. The connection's stabilization method is where the whole stack reads the
 * wish from (+[FigVideoCaptureConnectionConfiguration videoStabilizationMethods:includeIris:] ->
 * cspc_getVideoStabilizationType -> the connections' FigCaptureVideoStabilizationType), and 0 there
 * means none: the graph is then built without a VIS pipeline anywhere
 * (+[FigCaptureVISPipeline visPipelineIsRequiredForFigCaptureVideoStabilizationType:] says no to
 * every type but 2 and 3), and recordings are as steady as the hand that holds the phone.
 */
static int
video_stabilization_method(id self, SEL selector)
{
	(void)self;
	(void)selector;
	return 0;
}

/*
 * The type the stack acts on. The connection configuration arrives from the application's
 * AVFoundation with the type in it, which is read straight out of the object and not computed from
 * the method above (-[FigCaptureSessionParsedConfiguration _computeVideoStabilizationTypes] only
 * fills in what the client left out), so the wish has to be refused here as well.
 */
static int
video_stabilization_type(id self, SEL selector)
{
	(void)self;
	(void)selector;
	return 0;                       /* kFigCaptureVideoStabilizationType_None */
}

/*
 * The microphone, which the capture stack has none of here. A capture session's sound comes through
 * CoreMedia's own capture audio session -- BWAudioSourceNode's start sets its properties and reads
 * its pull format, all of it through a brokered plug-in of the audio HAL -- and that plug-in is not
 * on this phone: the node's start comes back with 'nope', the HAL's word for "no such thing".
 *
 * Camera.app's session has an audio input in it, because it is a session for photographs and for
 * video both. The graph starts its source nodes late (startDeferredSourceNodesIfNeeded) and takes
 * the first error it gets for the whole graph's, so the session reported AVCaptureSessionRuntimeError
 * to the application, which took the session down and built it again, two seconds later, for ever:
 * the camera's preview came in bursts of five frames with the sensor powering down in between.
 *
 * The node is told that it started. It then produces no sound -- which is all a phone with no
 * capture audio has to offer -- and the rest of the graph, the preview and the photograph, runs.
 * Only that one error is swallowed: a microphone that is there and fails for another reason still
 * takes the session down, as it should. (The kernel's own microphone, adsp=1 mic=4, is a different
 * path: AVAudioRecorder and Voice Memos record through it, and nothing here touches it.)
 */
#define ERROR_NO_SUCH_THING     1852797029      /* 'nope' */

static IMP original_audio_source_start;

static BOOL
audio_source_start(id self, SEL selector, id *error)
{
	BOOL started = ((BOOL (*)(id, SEL, id *))original_audio_source_start)(self, selector, error);
	id made = error != NULL ? *error : NULL;
	static bool said;

	if (started || made == NULL || ((long (*)(id, SEL))objc_msgSend)(made, sel_registerName("code")) != ERROR_NO_SUCH_THING) {
		return started;
	}
	*error = NULL;                  /* (autoreleased by the capture stack: not ours to give back) */
	if (!said) {
		said = true;
		say("hakios: mediaserverd: there is no capture audio on this phone: the session's audio source gives nothing, "
		    "and the camera runs without it\n");
	}
	return true;
}

/*
 * A photograph's quality prioritization, "speed" at the most. Asked for "balanced" (Camera.app's) or
 * "quality", the capture device takes a scene for a low-light one whenever a frame was exposed at
 * least as long as the sensor's still image stabilization threshold
 * (-[BWFigVideoCaptureDevice _isLowLightSceneUsingFrameStatisticsByPortType:]) -- a threshold from
 * the sensor's tuning in CameraSetup.plist, 0 for a sensor it has no tuning for, as ours -- and
 * then asks the stream for a bracket of four frames for SIS fusion (captureType 4, BWSISNode), which
 * this port has nothing to fuse with: the photograph never came. With "speed" it asks for one frame
 * (-_resolveStillImageCaptureTypeFromStatisticsByPortType:..., captureType 1), which the stream
 * gives (camera_device.c, StillImageCaptureNow).
 */
static IMP original_quality_prioritization;

static int
quality_prioritization(id self, SEL selector)
{
	int asked = ((int (*)(id, SEL))original_quality_prioritization)(self, selector);
	static bool said;

	if (asked > 1 && !said) {
		said = true;
		say("hakios: mediaserverd: a photograph's quality prioritization %d taken as 1 (speed): one frame, no SIS bracket\n",
		    asked);
	}
	return asked > 1 ? 1 : asked;
}

/*
 * A photograph's noise reduction (BWGNRNode, between the still image coordinator and the photo
 * encoder) is a FigSampleBufferProcessor of the iPhone's, which is handed the picture and never
 * hands one back here: the photograph stopped there, with no error, and the request with it (the
 * shutter's second press asked for nothing more). The picture goes past it to the node's output as
 * it came, as with no noise reduction to do.
 */
static void
gnr_render(id self, SEL selector, void *sample_buffer, id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	static bool said;

	(void)selector, (void)input;
	if (!said) {
		said = true;
		say("hakios: mediaserverd: a photograph goes past the noise reduction, which has nothing to do it with here\n");
	}
	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

static bool
is_node(id node, const char *name)
{
	return node != nil && strcmp(object_getClassName(node), name) == 0;
}

/*
 * How long a photograph's encoding took, from the picture handed to the photo encoder node to the one
 * it hands on (HEVC in software, see register_hevc_encoder below: the slowest step of a photograph).
 */
static void
time_photo_encoder(id output, CMSampleBufferRef sample_buffer)
{
	CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample_buffer);
	static uint64_t began;
	static mach_timebase_info_data_t timebase;
	id connection, input;

	if (image == NULL || CVPixelBufferGetWidth(image) < 2000) {
		return;                 /* not a photograph */
	}
	if (is_node(((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("node")), "BWPhotoEncoderNode")) {
		if (began != 0) {
			if (timebase.denom == 0) {
				mach_timebase_info(&timebase);
			}
			say("hakios: mediaserverd: a photograph of %zux%zu encoded in %.0f ms\n", CVPixelBufferGetWidth(image),
			    CVPixelBufferGetHeight(image), (double)(mach_absolute_time() - began) * timebase.numer / timebase.denom / 1e6);
		}
		began = 0;
		return;
	}
	connection = ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("connection"));
	input = connection != nil ? ((id (*)(id, SEL))objc_msgSend)(connection, sel_registerName("input")) : nil;
	if (input != nil && is_node(((id (*)(id, SEL))objc_msgSend)(input, sel_registerName("node")), "BWPhotoEncoderNode")) {
		began = mach_absolute_time();
	}
}

/*
 * A node's output given no sample buffer at all, which no node takes: the session's audio source
 * (-[BWAudioSourceNode _generateSamples]), whose audio unit never started here (see audio_source_start
 * above), fills the silence by a timer with buffers it fails to make and emits them all the same --
 * NULL. Live Photo's staging node added that to an array (-[BWIrisStagingNode renderSampleBuffer:forInput:])
 * and mediaserverd died of the NSInvalidArgumentException, every half a minute with Live Photo on, the
 * preview black for a second each time. A NULL is not passed on.
 */
static IMP original_emit_sample_buffer;
static bool graph_log;                  /* cam_graphlog=1 (see graph_log_buffer below) */
static void graph_log_buffer(id output, CMSampleBufferRef sample_buffer);

static void
emit_sample_buffer(id self, SEL selector, CMSampleBufferRef sample_buffer)
{
	static bool said;

	if (sample_buffer == NULL) {
		if (!said) {
			said = true;
			say("hakios: mediaserverd: a node's output was given no sample buffer (the silent audio source's): not passed on\n");
		}
		return;
	}
	if (graph_log) {
		graph_log_buffer(self, sample_buffer);
	}
	time_photo_encoder(self, sample_buffer);
	((void (*)(id, SEL, CMSampleBufferRef))original_emit_sample_buffer)(self, selector, sample_buffer);
}

/*
 * The photograph's encoder. Camera.app asks for HEIC -- HEVC inside a HEIF file, which CMPhoto makes
 * through VideoToolbox -- and VideoToolbox here has no HEVC encoder but the iPhone's hardware ones
 * (com.apple.videotoolbox.videoencoder.hevc and .hevc.gva, behind its AVE): the photo encoder node
 * failed with kVTCouldNotFindVideoEncoderErr (-12908). Apple's software HEVC codec is in the system
 * all the same, VCPHEVC.videocodec, whose decoder VideoToolbox takes here for every HEIC picture (see
 * the top), and there is an encoder in it, HEVCVideoEncoder_CreateInstance, that iOS never registers:
 * the codec's VCPHEVCRegisterEncoder is an empty function. It is registered here, as the codec
 * registers its decoder (VTRegisterVideoDecoderWithInfo, not hardware accelerated).
 */
static void
register_hevc_encoder(void)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
	int status;

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("hakios: mediaserverd: no software HEVC encoder to register (%s)\n", codec == NULL ? "no VCPHEVC.videocodec" :
		    create == NULL ? "no HEVCVideoEncoder_CreateInstance" : "VideoToolbox without VTRegisterVideoEncoderWithInfo");
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);

	status = register_encoder('hvc1', info, create);
	CFRelease(info);
	say("hakios: mediaserverd: the software HEVC encoder of VCPHEVC.videocodec registered for 'hvc1' (%d)\n", status);
}

/*
 * (2027-01-02) boot-arg avc_sw=1 (off by default; replay_display=1 asks for it too): an encoder for 'avc1'. VTLoadVideoEncoders
 * looks for the iPhone's hardware's only, and H264SW.videocodec's VCPAVCRegisterEncoder is an empty function like VCPHEVC's --
 * with no encoder behind it, this time. So every H.264 file failed at its first picture: screen recording (issue #15) ended with
 * "failure to process first sample buffer" after 922 pictures had reached it. Ours is openh264's (src/avc_encoder.c), loaded when
 * the first session is made.
 */
static int
make_avc_encoder(uint32_t codec, CFAllocatorRef allocator, void **out)
{
	static int (*create)(uint32_t, CFAllocatorRef, void **);
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	int status;

	pthread_mutex_lock(&lock);
	if (create == NULL) {
		void *library = dlopen("/redwood/lib/libhakios.avc.dylib", RTLD_NOW | RTLD_LOCAL);

		create = library != NULL ? dlsym(library, "hakios_avc_create_instance") : NULL;
		say("hakios: mediaserverd: the H.264 encoder %s%s\n", create != NULL ? "is loaded" : "cannot be loaded: ",
		    create != NULL ? "" : dlerror());
	}
	pthread_mutex_unlock(&lock);
	status = create != NULL ? create(codec, allocator, out) : -12908;       /* kVTCouldNotFindVideoEncoderErr */
	if (status != 0) say("hakios: mediaserverd: no H.264 encoder made (%d)\n", status);
	return status;
}

static void
register_avc_encoder(void)
{
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
	int status;

	if (register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("hakios: mediaserverd: no H.264 encoder registered: VideoToolbox without VTRegisterVideoEncoderWithInfo\n");
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.hakios.videoencoder.avc"), CFSTR("H.264 (openh264, software)"), kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);

	status = register_encoder('avc1', info, (void *)make_avc_encoder);
	CFRelease(info);
	say("hakios: mediaserverd: the software H.264 encoder (openh264) registered for 'avc1' (%d)\n", status);
}

/*
 * (2026-12-14) boot-arg cam_nofence=1 (off by default): a preview sink's fence support is left off. Magnifier's
 * viewfinder is an AVSpatialOverCaptureVideoPreviewLayer; for that layer class AVFoundation asks for a primary capture
 * rect, and here -[FigCapturePreviewSinkPipeline _buildImageQueuePreviewSinkPipeline:...] turns that into
 * -[BWImageQueueSinkNode setFenceSupportEnabled:YES]: every frame then goes out inside a CATransaction of this process
 * tied to a fence port Magnifier made. Camera.app (no spatial layer on an iPhone X) never takes that road, and its
 * viewfinder works; Magnifier's stays black and backboardd never makes a texture from its frames although the camera
 * delivers them (work notes magnifier-black-1213). Whether the fenced road is what is lost is what this tries: with it
 * off, the frames take Camera's road.
 */
static void (*original_set_fence_support)(id, SEL, BOOL);

static void
image_queue_no_fence(id self, SEL selector, BOOL enabled)
{
	static unsigned said;

	if (enabled && said++ < 4) {
		say("hakios: mediaserverd: cam_nofence=1: a preview sink asked for fence support (a spatial preview layer: "
		    "Magnifier); left off\n");
	}
	original_set_fence_support(self, selector, NO);
}

/*
 * (2026-12-14) boot-arg cam_noprimary (ON by default since 2026-12-17, the owner's word; `cam_noprimary=0` turns it off;
 * until then cam_noprimary=1, off): a preview connection's "primary capture rect" is answered NO
 * here, so mediaserverd builds Magnifier's preview as it builds Camera's. Magnifier's AVSpatialOverCaptureVideoPreviewLayer
 * makes AVFoundation set primaryCaptureRectModificationEnabled on the connection's FigCaptureVideoPreviewSinkConfiguration,
 * and every use of that flag in CMCapture asks this getter (the two direct ivar reads are -description and the XPC
 * decoder). With it YES (run 11:32, cam_sinklog=1):
 *  - _captureSession_SetConfiguration (0x1a1ef0838) sizes the preview connection by MGGetSInt32Answer("main-screen-height"
 *    / "main-screen-width") instead of its previewDimensions;
 *  - _captureSession_buildGraphWithConfiguration (0x1a1ec3c8c) copies it into the preview sink pipeline's configuration,
 *    and -[FigCapturePreviewSinkPipeline _buildVideoPreviewSinkPipeline:...] (0x1a1f4b140) then puts a
 *    BWPreviewStitcherNode (-initWithStitchingDisabled, no over-capture here) between the camera's preview output and
 *    the scaler, which gets no size of its own -- so the image queue handed to Magnifier is 0x0 (the payload's size is
 *    the scaler's, 0x1a210551c) and not one frame reached the sink although the camera gave 103. The stitcher renders
 *    with Core Image, which has no GPU in mediaserverd on this phone (likely why it gives nothing; not traced);
 *  - _buildImageQueuePreviewSinkPipeline turns it into the sink's fence support (cam_nofence=1 above);
 *  - _captureSession_setPreviewSinkProperty and _cs_updateConfigurationsWithPreviewSinkProperties take the layer's
 *    rect (aspect, centre, unique ID) only when it is YES; with NO they skip it, no error.
 * With NO the preview gets Camera's road: its previewDimensions, a plain scaler, no stitcher, no fence. Magnifier loses
 * only the primary-capture-rect crop, which the layer's own video gravity makes up for.
 */
static BOOL (*original_primary_rect_enabled)(id, SEL);

static BOOL
no_primary_rect(id self, SEL selector)
{
	static unsigned said;

	if (original_primary_rect_enabled(self, selector) && said++ < 4) {
		say("hakios: mediaserverd: cam_noprimary=1: a preview connection asks for a primary capture rect (a spatial "
		    "preview layer: Magnifier); answered NO, a plain preview\n");
	}
	return NO;
}

/*
 * (2026-12-14) boot-arg cam_sinklog=1 (off by default): what a camera preview's image queue sink does with its frames,
 * for Magnifier's black viewfinder (work notes magnifier-black-1214). With cam_nofence=1 Magnifier's sink took Camera's
 * road and the viewfinder stayed black, and backboardd still made no texture of its preview's surfaces. This says on
 * which side of the image queue the frames are lost; the applications' side is cam_layerlog=1 (src/inject_ui.c).
 *  - -[BWImageQueueSinkNode renderSampleBuffer:forInput:] (sent by the graph for every frame): the first 3 frames of
 *    each sink and every 30th after, with the surface, its time stamp against the host clock now, and what the sink
 *    holds after it -- its image queue slot; the queue's free slots against those it needs (a queue whose images the
 *    window server never takes runs out of free slots, and the sink then takes them back unshown, every frame); the
 *    display time it chose against CACurrentMediaTime(); whether it has seen its first frame shown.
 *  - the capture session's -imageQueueSinkNode:didAttemptToEnqueuePreviewSampleBuffer:withSuccess: and
 *    -imageQueueSinkNodeDidDisplayFirstFrame: (see enqueue_attempt below): each frame taken by the queue or not, and
 *    whether the window server ever reported a frame displayed.
 *  - -[FigCapturePreviewSinkPipeline imageQueueUpdatedPayloadToBeSentAfterCommitConfiguration]: the slot, rotation
 *    and size handed to the application, once per payload.
 *  - -[FigCapturePreviewSinkPipeline setPrimaryCaptureRectAspectRatio:center:fencePortSendRight:uniqueID:]: a spatial
 *    preview layer's (Magnifier's) primary capture rect reaching the sink.
 * In 16.5 the sink's _collectUnconsumedBuffersWithReason: and _displayTimeSyncedWithFramePTS:, and the pipeline's
 * _stashPreviewImageQueueUpdatedNotificationPayload:..., are called directly (bl), not sent, so they cannot be
 * replaced; the sink's ivars say what they did.
 */
struct sl_point {
	double x, y;                    /* (a CGPoint: passed in d1, d2) */
};

static void (*original_sink_render)(id, SEL, CMSampleBufferRef, id);
static id (*original_payload_getter)(id, SEL);
static void (*original_set_primary_rect)(id, SEL, double, struct sl_point, id, long long);
static double (*sl_media_time)(void);

static struct {
	id sink;
	unsigned long frames;
} sl_sinks[8];
static pthread_mutex_t sl_lock = PTHREAD_MUTEX_INITIALIZER;

/* an ivar of OBJECT as a number (-1 where there is none, or it is not a number) */
static long long
sl_ivar(id object, const char *name)
{
	Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
	const char *type = ivar != NULL ? ivar_getTypeEncoding(ivar) : NULL;
	const char *at;

	if (type == NULL) {
		return -1;
	}
	at = (const char *)object + ivar_getOffset(ivar);
	switch (type[0]) {
	case 'c': case 'C': case 'B': return *(const unsigned char *)at;
	case 's': return *(const short *)at;
	case 'S': return *(const unsigned short *)at;
	case 'i': return *(const int *)at;
	case 'I': return *(const unsigned int *)at;
	case 'l': case 'q': case 'L': case 'Q': return *(const long long *)at;
	default: return -1;
	}
}

static double
sl_ivar_double(id object, const char *name)
{
	Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
	const char *type = ivar != NULL ? ivar_getTypeEncoding(ivar) : NULL;

	return type != NULL && type[0] == 'd' ? *(const double *)((const char *)object + ivar_getOffset(ivar)) : -1;
}

/* an NSString of OBJECT's (SELECTOR) as C text, "-" where there is none */
static const char *
sl_text(id object, const char *selector, char *buffer, size_t size)
{
	SEL sel = sel_registerName(selector);
	CFStringRef s = object != nil && class_respondsToSelector(object_getClass(object), sel) ?
	    ((CFStringRef (*)(id, SEL))objc_msgSend)(object, sel) : NULL;

	if (s == NULL || CFGetTypeID(s) != CFStringGetTypeID() || !CFStringGetCString(s, buffer, (CFIndex)size,
	    kCFStringEncodingUTF8)) {
		snprintf(buffer, size, "-");
	}
	return buffer;
}

static void
sink_render(id self, SEL selector, CMSampleBufferRef sample_buffer, id input)
{
	CVImageBufferRef image = sample_buffer != NULL ? CMSampleBufferGetImageBuffer(sample_buffer) : NULL;
	IOSurfaceRef surface = image != NULL && CFGetTypeID(image) == CVPixelBufferGetTypeID() ?
	    CVPixelBufferGetIOSurface(image) : NULL;
	CMTime pts = sample_buffer != NULL ? CMSampleBufferGetPresentationTimeStamp(sample_buffer) : kCMTimeInvalid;
	double now = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
	unsigned long n = 0;
	bool first = false;
	uint32_t format;

	original_sink_render(self, selector, sample_buffer, input);
	pthread_mutex_lock(&sl_lock);
	for (unsigned i = 0; i < sizeof(sl_sinks) / sizeof(sl_sinks[0]); i++) {
		if (sl_sinks[i].sink == self || sl_sinks[i].sink == nil) {
			first = sl_sinks[i].sink == nil;
			sl_sinks[i].sink = self;
			n = ++sl_sinks[i].frames;
			break;
		}
	}
	pthread_mutex_unlock(&sl_lock);
	if (first) {
		char id_text[64], name[64];

		say("hakios: mediaserverd: cam_sinklog: sink %p is %s, sink ID %s; fence support %lld, sync strategy %lld\n",
		    (void *)self, sl_text(self, "name", name, sizeof(name)), sl_text(self, "sinkID", id_text, sizeof(id_text)),
		    sl_ivar(self, "_fenceSupportEnabled"), sl_ivar(self, "_syncStrategy"));
	}
	if (n == 0 || (n > 3 && n % 30 != 0)) {
		return;
	}
	format = surface != NULL ? IOSurfaceGetPixelFormat(surface) : 0;
	say("hakios: mediaserverd: cam_sinklog: sink %p frame %lu: surface %u %zux%zu '%c%c%c%c', pts %+.3f s from now\n",
	    (void *)self, n, surface != NULL ? IOSurfaceGetID(surface) : 0, surface != NULL ? IOSurfaceGetWidth(surface) : 0,
	    surface != NULL ? IOSurfaceGetHeight(surface) : 0, format >> 24 & 255, format >> 16 & 255, format >> 8 & 255,
	    format & 255, CMTIME_IS_NUMERIC(pts) ? CMTimeGetSeconds(pts) - now : 0.0);
	if (sl_media_time == NULL) {
		*(void **)&sl_media_time = dlsym(RTLD_DEFAULT, "CACurrentMediaTime");
	}
	double display = sl_ivar_double(self, "_lastDisplayTime"), media = sl_media_time != NULL ? sl_media_time() : 0;
	say("hakios: mediaserverd: cam_sinklog: sink %p frame %lu: slot %lld, free slots %lld (needs more than %lld), "
	    "frames in %lld, first frame told %lld, shown at %lld (0: never), last display time %+.3f s from now\n", (void *)self,
	    n, sl_ivar(self, "_imageQueueSlot"), sl_ivar(self, "_imageQueueCurrentFreeSlots"),
	    sl_ivar(self, "_imageQueueRequiredFreeSlots"), sl_ivar(self, "_numFramesReceived"),
	    sl_ivar(self, "_didCallFirstFrameCallback"), sl_ivar(self, "_firstFrameHostTime"),
	    display > 0 ? display - media : 0.0);
}

/*
 * The capture session is the sink's preview tap delegate (-[BWFigCaptureSession ...], both sent): whether each frame
 * went into the image queue (it does not when the queue has no free slot, even after the sink took back the images
 * the window server left unconsumed), and the first frame told -- "shown" when the queue's release callback gave a
 * time it was displayed (_firstFrameHostTime), else after the sink stopped waiting (its timeout: so many frames in).
 */
static void (*original_enqueue_attempt)(id, SEL, id, CMSampleBufferRef, BOOL);
static void (*original_first_frame)(id, SEL, id);

static void
enqueue_attempt(id self, SEL selector, id sink, CMSampleBufferRef sample_buffer, BOOL success)
{
	static unsigned long tried, refused;
	unsigned long t = __atomic_add_fetch(&tried, 1, __ATOMIC_RELAXED);
	unsigned long r = success ? __atomic_load_n(&refused, __ATOMIC_RELAXED) : __atomic_add_fetch(&refused, 1,
	    __ATOMIC_RELAXED);

	if (t <= 3 || t % 30 == 0 || (!success && r <= 5)) {
		say("hakios: mediaserverd: cam_sinklog: sink %p: a frame %s the image queue (%lu tried here, %lu not taken)\n",
		    (void *)sink, success ? "went into" : "did NOT go into (no free slot)", t, r);
	}
	original_enqueue_attempt(self, selector, sink, sample_buffer, success);
}

static void
first_frame(id self, SEL selector, id sink)
{
	long long shown = sl_ivar(sink, "_firstFrameHostTime");

	say("hakios: mediaserverd: cam_sinklog: sink %p: first frame told: %s (frames in %lld)\n", (void *)sink,
	    shown > 0 ? "the window server displayed it" : "NOT displayed -- the sink stopped waiting", sl_ivar(sink,
	    "_numFramesReceived"));
	original_first_frame(self, selector, sink);
}

static id
payload_getter(id self, SEL selector)
{
	static const void *last;
	id payload = original_payload_getter(self, selector);

	if (payload != nil && (const void *)payload != last && CFGetTypeID((CFTypeRef)payload) == CFDictionaryGetTypeID()) {
		CFDictionaryRef d = (CFDictionaryRef)payload;
		CFIndex count = CFDictionaryGetCount(d);
		const void *keys[8], *values[8];
		char line[176];                 /* (say() takes 256 bytes a line) */
		size_t k = 0;

		last = payload;
		if (count > 8) {
			say("hakios: mediaserverd: cam_sinklog: pipeline %p hands over %ld keys\n", (void *)self, (long)count);
			return payload;
		}
		CFDictionaryGetKeysAndValues(d, keys, values);        /* (a payload has 5 or 6 keys) */
		line[0] = '\0';
		for (CFIndex i = 0; i < count && k < sizeof(line) - 1; i++) {
			char key[40] = "?", value[64] = "?";
			double number;

			if (CFGetTypeID(keys[i]) == CFStringGetTypeID()) {
				CFStringGetCString(keys[i], key, sizeof(key), kCFStringEncodingUTF8);
			}
			if (CFGetTypeID(values[i]) == CFNumberGetTypeID() && CFNumberGetValue(values[i], kCFNumberDoubleType, &number)) {
				snprintf(value, sizeof(value), number == (double)(long long)number ? "%.0f" : "%g", number);
			} else if (CFGetTypeID(values[i]) == CFStringGetTypeID()) {
				if (!CFStringGetCString(values[i], value, sizeof(value), kCFStringEncodingUTF8)) {
					snprintf(value, sizeof(value), "(a string of %ld)", (long)CFStringGetLength(values[i]));
				}
			} else {
				snprintf(value, sizeof(value), "(%s)", object_getClassName((id)values[i]));
			}
			k += (size_t)snprintf(line + k, sizeof(line) - k, " %s=%s", key, value);
		}
		say("hakios: mediaserverd: cam_sinklog: pipeline %p hands over:%s\n", (void *)self, line);
	}
	return payload;
}

static void
set_primary_rect(id self, SEL selector, double aspect, struct sl_point center, id port, long long unique)
{
	static unsigned said;

	if (said++ < 6) {
		say("hakios: mediaserverd: cam_sinklog: pipeline %p: primary capture rect aspect %.3f centre %.3f,%.3f, fence port "
		    "%s, ID %lld (sink fence support %lld)\n", (void *)self, aspect, center.x, center.y, port != nil ? "given" : "none",
		    unique, sl_ivar(((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("imageQueueSinkNode")),
		    "_fenceSupportEnabled"));
	}
	original_set_primary_rect(self, selector, aspect, center, port, unique);
}

/*
 * (2026-12-15) boot-arg cam_graphlog=1 (off by default): where the camera's pictures go in the capture graph and how
 * late each step hands them on. Every node output that emits a picture (a pixel buffer; not audio, not metadata) is
 * said at its 1st and 2nd picture and every 100th: the node's class and the output's name -- for the camera's source
 * node which of its outputs it is (video capture, preview, still image) --, the node it goes to, the picture's size and
 * pixel format, and how long after the frame's time (the camera's time stamp) it was handed on. For Magnifier's
 * session (camera_device.c's cam_bigout): what is done with the camera's 4032x3024 video capture output, and whether
 * turning those pictures into the video data output's BGRA costs more down the graph. Through the emitSampleBuffer:
 * hook that is always there (emit_sample_buffer above); off, it costs one test a buffer.
 */
static struct {
	id output, node;
	unsigned long pictures;
} gl_outputs[128];
static pthread_mutex_t gl_lock = PTHREAD_MUTEX_INITIALIZER;

static id
gl_send(id object, const char *selector)
{
	SEL sel = sel_registerName(selector);

	return object != nil && class_respondsToSelector(object_getClass(object), sel) ? ((id (*)(id, SEL))objc_msgSend)(object, sel) :
	    nil;
}

static void
graph_log_buffer(id output, CMSampleBufferRef sample_buffer)
{
	CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample_buffer);
	id node, next, input;
	unsigned long n = 0;
	const char *role = "";
	char name[48];
	uint32_t format;

	if (image == NULL || CFGetTypeID(image) != CVPixelBufferGetTypeID()) {
		return;
	}
	node = gl_send(output, "node");
	pthread_mutex_lock(&gl_lock);
	for (unsigned i = 0; i < sizeof(gl_outputs) / sizeof(gl_outputs[0]); i++) {
		if (gl_outputs[i].output == output && gl_outputs[i].node == node) {
			n = ++gl_outputs[i].pictures;
			break;
		}
		if (gl_outputs[i].output == nil || (gl_outputs[i].output == output && gl_outputs[i].node != node)) {
			/* (new, or an output's address used again by another graph's) */
			gl_outputs[i].output = output;
			gl_outputs[i].node = node;
			n = gl_outputs[i].pictures = 1;
			break;
		}
	}
	pthread_mutex_unlock(&gl_lock);
	if (n == 0 || (n > 2 && n % 100 != 0)) {
		return;                 /* (n 0: more outputs than the table holds; not said) */
	}
	if (node != nil && strcmp(object_getClassName(node), "BWMultiStreamCameraSourceNode") == 0) {
		role = output == gl_send(node, "videoCaptureOutput") ? " (video capture)" : output == gl_send(node, "previewOutput") ?
		    " (preview)" : output == gl_send(node, "stillImageOutput") ? " (still image)" : "";
	}
	input = gl_send(gl_send(output, "connection"), "input");
	next = gl_send(input, "node");

	CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample_buffer);
	double now = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));

	format = CVPixelBufferGetPixelFormatType(image);
	say("hakios: mediaserverd: cam_graphlog: %s '%s'%s -> %s: %zux%zu '%c%c%c%c', picture %lu, %.0f ms after the frame\n",
	    node != nil ? object_getClassName(node) : "?", sl_text(output, "name", name, sizeof(name)), role,
	    next != nil ? object_getClassName(next) : "(nothing)", CVPixelBufferGetWidth(image), CVPixelBufferGetHeight(image),
	    format >> 24 & 255, format >> 16 & 255, format >> 8 & 255, format & 255, n,
	    CMTIME_IS_NUMERIC(pts) ? (now - CMTimeGetSeconds(pts)) * 1000 : 0.0);
}

static char bootargs[1024];

/* the boot line has WORD as a word of its own */
static bool
boot_word(const char *word)
{
	size_t n = strlen(word);

	for (const char *at = bootargs; (at = strstr(at, word)) != NULL; at += n) {
		if ((at == bootargs || at[-1] == ' ') && (at[n] == '\0' || at[n] == ' ')) {
			return true;
		}
	}
	return false;
}

struct method_spec {
	const char *selector, *types;
	IMP imp;
};

static Class
make_class(const char *name, const struct method_spec *methods, size_t count)
{
	Class cls = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);

	for (size_t i = 0; i < count; i++) {
		class_addMethod(cls, sel_registerName(methods[i].selector), methods[i].imp, methods[i].types);
	}
	objc_registerClassPair(cls);
	return cls;
}

static void
flashlight_classes(void)
{
	static const struct method_spec vendor[] = {
		{ "registerClientWithPID:clientDescription:clientPriority:canStealFromClientsWithSamePriority:"
		  "deviceSharingWithOtherClientsAllowed:deviceAvailabilityChangedHandler:", "i@:i@iBB@", (IMP)flashlight_register },
		{ "copyDeviceForClient:informClientWhenDeviceAvailableAgain:error:", "@@:iB^i", (IMP)flashlight_copy_device },
		{ "copyStreamForFlashlightWithPosition:deviceType:forDevice:", "@@:ii@", (IMP)flashlight_copy_stream },
		{ "takeBackDevice:forClient:informClientWhenDeviceAvailableAgain:", "v@:@iB", (IMP)flashlight_take_back },
		{ "activeDeviceEquals:", "B@:@", (IMP)flashlight_active_equals },
	}, stream[] = {
		{ "supportedProperties", "@@:", (IMP)flashlight_stream_properties },
		{ "setProperty:value:", "i@:@@", (IMP)flashlight_stream_set },
	};

	vendor_class = make_class("HakiosFlashlightVendor", vendor, sizeof(vendor) / sizeof(vendor[0]));
	device_class = make_class("HakiosFlashlightDevice", NULL, 0);
	stream_class = make_class("HakiosFlashlightStream", stream, sizeof(stream) / sizeof(stream[0]));
}

/*
 * The class methods replaced, each as soon as its class exists. `expected` is the unslid address
 * of the code in iOS 16.5 (20F66): a method that is not what it was is left alone. `original`, where
 * there is one, keeps what was there (the vendor's: given as it is wherever there is one, and where
 * there is none, ours only with the kernel's camera or flashlight).
 */
static struct replacement {
	const char *class_name, *selector;
	uintptr_t expected;
	IMP replacement, *original;
	bool instance;                  /* an instance method, not a class method */
	bool done;
	const char *only_with;          /* (12-14) replaced only with this boot-arg; NULL: always */
	const char *off_with;           /* (12-17) on by default: NOT replaced when this word is on the boot line */
} replacements[] = {
	{ "BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", 0x1a2115c0cUL,
	  (IMP)prewarm_portrait_filter, NULL, false, false },
	{ "BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendor", 0x1a1ef0d04UL,
	  (IMP)shared_vendor, &original_shared_vendor, false, false },
	{ "BWAudioSourceNode", "start:", 0x1a1eefa18UL, (IMP)audio_source_start, &original_audio_source_start, true, false },
	{ "FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", 0x1a1e99ef8UL,
	  (IMP)video_stabilization_method, NULL, true, false },
	{ "FigVideoCaptureConnectionConfiguration", "videoStabilizationType", 0x1a20d8f48UL,
	  (IMP)video_stabilization_type, NULL, true, false },
	{ "FigCaptureStillImageSettings", "qualityPrioritization", 0x1a1f533dcUL,
	  (IMP)quality_prioritization, &original_quality_prioritization, true, false },
	{ "BWGNRNode", "renderSampleBuffer:forInput:", 0x1a1ec83b8UL, (IMP)gnr_render, NULL, true, false },
	{ "BWNodeOutput", "emitSampleBuffer:", 0x1a1ea37e0UL, (IMP)emit_sample_buffer, &original_emit_sample_buffer, true, false },
	{ "BWImageQueueSinkNode", "setFenceSupportEnabled:", 0x1a1f83430UL, (IMP)image_queue_no_fence,
	  (IMP *)&original_set_fence_support, true, false, "cam_nofence=1" },
	{ "FigCaptureVideoPreviewSinkConfiguration", "primaryCaptureRectModificationEnabled", 0x1a1e9db20UL,
	  (IMP)no_primary_rect, (IMP *)&original_primary_rect_enabled, true, false, NULL, "cam_noprimary=0" },
	{ "BWImageQueueSinkNode", "renderSampleBuffer:forInput:", 0x1a1eb16e0UL, (IMP)sink_render,
	  (IMP *)&original_sink_render, true, false, "cam_sinklog=1" },
	{ "FigCapturePreviewSinkPipeline", "imageQueueUpdatedPayloadToBeSentAfterCommitConfiguration", 0x1a1f8632cUL,
	  (IMP)payload_getter, (IMP *)&original_payload_getter, true, false, "cam_sinklog=1" },
	{ "FigCapturePreviewSinkPipeline", "setPrimaryCaptureRectAspectRatio:center:fencePortSendRight:uniqueID:", 0x1a2105050UL,
	  (IMP)set_primary_rect, (IMP *)&original_set_primary_rect, true, false, "cam_sinklog=1" },
	{ "BWFigCaptureSession", "imageQueueSinkNode:didAttemptToEnqueuePreviewSampleBuffer:withSuccess:", 0x1a1ef6d08UL,
	  (IMP)enqueue_attempt, (IMP *)&original_enqueue_attempt, true, false, "cam_sinklog=1" },
	{ "BWFigCaptureSession", "imageQueueSinkNodeDidDisplayFirstFrame:", 0x1a1efe224UL,
	  (IMP)first_frame, (IMP *)&original_first_frame, true, false, "cam_sinklog=1" },
};

static void
image_added(__unused const struct mach_header *header, __unused intptr_t image_slide)
{
	for (size_t i = 0; i < sizeof(replacements) / sizeof(replacements[0]); i++) {
		struct replacement *r = &replacements[i];
		Class cls;
		Method method;
		IMP original;

		if (r->done || (cls = objc_getClass(r->class_name)) == NULL) {
			continue;
		}
		r->done = true;
		if (r->only_with != NULL && !boot_word(r->only_with)) {
			continue;               /* (off: its boot-arg is not given) */
		}
		if (r->off_with != NULL && boot_word(r->off_with)) {
			continue;               /* (12-17: on by default, its =0 given) */
		}
		method = r->instance ? class_getInstanceMethod(cls, sel_registerName(r->selector)) :
		    class_getClassMethod(cls, sel_registerName(r->selector));
		original = method ? method_getImplementation(method) : NULL;
		if (original == NULL || (uintptr_t)original != r->expected + slide) {
			say("hakios: %c[%s %s]: found %#lx, expected %#lx; left alone\n", r->instance ? '-' : '+', r->class_name,
			    r->selector,
			    original ? (uintptr_t)original - slide : 0, r->expected);
			continue;
		}
		if (r->original != NULL) {
			*r->original = original;
		}
		method_setImplementation(method, r->replacement);
		say("hakios: mediaserverd: %c[%s %s] replaced\n", r->instance ? '-' : '+', r->class_name, r->selector);
	}
}

__attribute__((constructor))
static void
hakios_media_init(void)
{
	const char *name = getprogname();
	size_t length = 0;

	if (name == NULL || strcmp(name, "mediaserverd") != 0) {
		return;
	}
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	length = sizeof(bootargs) - 1;
	if (sysctlbyname("kern.bootargs", bootargs, &length, NULL, 0) != 0) {
		bootargs[0] = '\0';
	}
	torch = open("/dev/hakios-torch", O_WRONLY);
	camera = access("/dev/hakios-camera", F_OK) == 0;
	graph_log = camera && boot_word("cam_graphlog=1");
	if (graph_log) {
		say("hakios: mediaserverd: cam_graphlog=1: the capture graph's pictures said at each node output\n");
	}
	if (torch >= 0) {
		flashlight_classes();
		say("hakios: mediaserverd: the kernel has a flashlight (/dev/hakios-torch)\n");
	}
	if (camera) {
		say("hakios: mediaserverd: the kernel has a camera (/dev/hakios-camera)\n");
		register_hevc_encoder();
	}
	if (!boot_word("avc_sw=0") && (boot_word("avc_sw=1") || boot_word("replay_display=1"))) register_avc_encoder();
	_dyld_register_func_for_add_image(image_added);         /* also called for every image already there */
}
