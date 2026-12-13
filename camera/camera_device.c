/*
 * The phone's camera as iOS's capture stack wants it: a FigCaptureDevice with one FigCaptureStream, the back
 * wide camera, made for cameracaptured's BWFigCaptureDeviceVendor in place of the device Apple's H9ISP.mediacapture
 * makes of the iPad's ISP (inject_media.c gives the vendor our device's create function when the kernel has a
 * camera).
 *
 * Both are CoreMedia "derived objects" (CMDerivedObjectCreate): a table of functions for the base
 * class (properties) and one for the device or stream class, as H9ISP's are laid out in iOS 18.7:
 *   device  a processing session (not here)
 *   stream  Start, Stop, AddAttachmentsToSampleBuffer
 * A stream's frames go to the capture graph through the blocks it is given in its property
 * "VideoOutputHandlers" ({ output: { PixelBufferHandler: ^(CVPixelBufferRef, CMTime) } }), for the
 * outputs "VideoOutputConfigurations" describes (the graph's own buffer pools) and "VideoOutputsEnabled"
 * switches on. A frame: read from the kernel's /dev/mapple-camera (RAW10), made into a picture by
 * camera_isp.c (exposure, white balance kept to the sensor's reference lights, the colour matrix and
 * lens shading of the camera's own tuning, gamma, zoom), one pixel buffer for each output, with the
 * metadata the graph keeps its frame statistics and its zoom by.
 *
 * The formats the stream offers are named as the A10 iPad's back camera's are in CMCapture's
 * J171/AVCaptureSession.plist (FigCaptureStreamFormats, by the sensor sizes and frame rates the plist
 * matches them by), so that their AVCaptureDevice formats and session presets resolve: the pictures
 * are scaled from the sensor's frames to whatever size is asked for.
 *
 * The shutter: StillImageCaptureNow asks for one frame of the whole sensor on the StillImage output
 * (the time machine's TimeMachineSuspendNow/ResumeNow are taken and ignored). Focus: by contrast,
 * continuous, and on the window a tap gives (af_frame()).
 *
 * Everything asked of the device and the stream that is not answered here is said in the daemon's
 * log ("redwood: camera: ..."), once per property.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <Block.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#include <sys/sysctl.h>
#include <errno.h>
#include <float.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "camera_isp.h"

#define MAPPLE_CAMERA_DEVICE "/dev/mapple-camera"

static const char *tuning_dir(void);
static const char *rw_path(const char *leaf, char *buf, size_t size);

void redwood_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

void
redwood_camera_say(const char *format, ...)
{
	char line[400];
	va_list ap;
	int n = snprintf(line, sizeof(line), "redwood: camera: ");

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	write(2, line, (size_t)n);
}
#define say redwood_camera_say

/* ---- CoreMedia's derived objects, as iOS 18.7 lays them out ---------------------------------------- */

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
	uint64_t        version;                /* 1 */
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

/*
 * The frames' metadata: what H9ISP's stream attaches to every frame (a dictionary under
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
 * the pixel buffer with no check that it is there -- CFDictionaryGetValue(NULL, ...): cameracaptured
 * died of SIGSEGV -- and adds its own keys to it. The keys are CoreMedia's; the values come from the
 * frame's header and our ISP's levels, in Apple's units where they are known (the exposure in seconds,
 * gains with 256 for 1x); lux and SNR are rough.
 */
enum {
	MD_PORT, MD_PTS, MD_EXPOSURE, MD_AGC, MD_ISP_DGAIN, MD_SENSOR_DGAIN, MD_ISO_BASE, MD_FRAME_RATE, MD_LUX, MD_SNR,
	MD_AF_STATUS, MD_FOCUSING, MD_AE_STABLE, MD_AE_LOCKED, MD_AWB_STABLE, MD_AWB_LOCKED, MD_AF_LOCKED, MD_ZOOM, MD_KEYS
};
static const char *const md_names[MD_KEYS] = {
	"kFigCaptureStreamMetadata_PortType", "kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp",
	"kFigCaptureStreamMetadata_ExposureTime", "kFigCaptureStreamMetadata_AGC", "kFigCaptureStreamMetadata_ispDGain",
	"kFigCaptureStreamMetadata_sensorDGain", "kFigCaptureStreamMetadata_ISOBase", "kFigCaptureStreamMetadata_CurrentFrameRate",
	"kFigCaptureStreamMetadata_LuxLevel", "kFigCaptureStreamMetadata_NormalizedSNR", "kFigCaptureStreamMetadata_AFStatus",
	"kFigCaptureStreamMetadata_FocusingMethod", "kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AELocked",
	"kFigCaptureStreamMetadata_AWBStable", "kFigCaptureStreamMetadata_AWBLocked", "kFigCaptureStreamMetadata_AFLocked",
	"kFigCaptureStreamMetadata_ZoomFactor",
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
	if (derived_create == NULL || derived_storage == NULL || device_class_id == NULL || stream_class_id == NULL || port_back == NULL) {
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
	{ "MinZoomFactor", "Number", "ReadOnly" }, { "MaxZoomFactor", "Number", "ReadOnly" }, { "SupportedColorSpaces", "Collection", "ReadOnly" },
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
format(int sensor_width, int sensor_height, int max_fps, int fes_width, int fes_height, bool binned, double fov)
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
	/* Live Photo: the movie around the photograph (BWIrisStagingNode) is only made for a format that says so */
	put(f, "IrisSupported", CFRetain(kCFBooleanTrue));
	put(f, "DefaultAEMaxGain", number_f(64));
	/*
	 * CMCapture gives a plist stream format with FES (J172's "Video", under 1080p30, 720p30 and 540p30) only a format
	 * with a front-end scaler output, and one without FES ("Photo") only a format without.
	 */
	if (fes_width > 0 && fes_height > 0) {
		put(f, "FrontEndScalerOutputWidth", number_i(fes_width));
		put(f, "FrontEndScalerOutputHeight", number_i(fes_height));
	}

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

#define HELD    3               /* the moving pictures kept from the pool after they are given (see deliver) */

struct output {
	const char *    name;
	CFDictionaryRef config;                 /* from VideoOutputConfigurations */
	bool            enabled;
	void *          handler;                /* a block: ^(CVPixelBufferRef, CMTime) */
	bool            said_shape;
	uint64_t        delivered, refused;
	CVPixelBufferRef held[HELD];            /* the pictures given last, kept from the pool (see deliver) */
	unsigned        held_next;
	bool            said_pool;
	uint32_t        width, height;          /* of the pictures given last */
	uint8_t         *luma;                  /* the luma before MAPPLE_CAM_SHARPEN */
	size_t          luma_size;
};

static void let_go(struct output *out);

/* an output's configuration as the graph set it: its pool's pictures, and the configuration's keys */
static void
say_config(const struct output *out)
{
	CFTypeRef pool = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;
	CFDictionaryRef a = pool != NULL && CFGetTypeID(pool) == CVPixelBufferPoolGetTypeID() ?
	    CVPixelBufferPoolGetPixelBufferAttributes((CVPixelBufferPoolRef)pool) : NULL;
	int32_t w = 0, h = 0;
	char keys[300] = "";

	if (a != NULL) {
		CFTypeRef v;

		if ((v = CFDictionaryGetValue(a, kCVPixelBufferWidthKey)) != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
			CFNumberGetValue(v, kCFNumberSInt32Type, &w);
		}
		if ((v = CFDictionaryGetValue(a, kCVPixelBufferHeightKey)) != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
			CFNumberGetValue(v, kCFNumberSInt32Type, &h);
		}
	}
	if (out->config != NULL) {
		CFIndex n = CFDictionaryGetCount(out->config);
		const void **k = calloc((size_t)n + 1, sizeof(void *));

		CFDictionaryGetKeysAndValues(out->config, k, NULL);
		for (CFIndex i = 0; i < n && k != NULL; i++) {
			char one[80];

			if (CFGetTypeID(k[i]) == CFStringGetTypeID() && CFStringGetCString(k[i], one, sizeof(one), kCFStringEncodingUTF8)) {
				strlcat(keys, i ? " " : "", sizeof(keys));
				strlcat(keys, one, sizeof(keys));
			}
		}
		free(k);
	}
	say("stream: %s configured: %s, pool pictures %dx%d; keys: %s", out->name, out->config ? "a configuration" : "none",
	    (int)w, (int)h, keys);
	static const char *const asked[] = { "Width", "Height", "CropRect", "VideoScaler_StabilizationEnabled" };

	for (unsigned i = 0; out->config != NULL && i < sizeof(asked) / sizeof(asked[0]); i++) {
		CFStringRef k = CFStringCreateWithCString(NULL, asked[i], kCFStringEncodingUTF8);
		CFTypeRef v = CFDictionaryGetValue(out->config, k);
		CFStringRef d = v != NULL ? CFCopyDescription(v) : NULL;
		char text[300] = "", *o = text;

		if (d != NULL && CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8)) {
			/* (a dictionary's description on one line) */
			for (const char *c = text; *c != '\0'; c++) {
				if ((*c != ' ' && *c != '\n') || (o > text && o[-1] != ' ')) {
					*o++ = *c == '\n' ? ' ' : *c;
				}
			}
			*o = '\0';
			say("stream: %s asks %s = %s", out->name, asked[i], text);
		}
		if (d != NULL) {
			CFRelease(d);
		}
		CFRelease(k);
	}
}

#define OUTPUTS 3
static const char *const output_names[OUTPUTS] = { "PrimaryScaler", "SecondaryScaler", "StillImage" };

#define MAX_ZOOM        16

/*
 * The device's camera, as the A10 iPad's back camera is in CMCapture's J171/AVCaptureSession.plist (its
 * device's uniqueID, and the stream formats its formats and presets are matched to by sensor size and
 * frame rate).
 */
static const struct camera {
	uint32_t        sensor;         /* the kernel's (the frames' sensor) */
	const char      *name, *unique_id;
	bool            turned;         /* its sensor the other way up from the iPhone's: the pictures turned half round */
	double          focal_length, f_number, pixel_size, fov;
	int             formats[2][5];  /* sensor width, height, frames a second, front-end scaler output width, height
	                                 * (0: none) of "Photo" and of a video format. CMCapture takes a format with
	                                 * VideoStabilizationSupported (1080p30) only from a scaler output larger than
	                                 * it both ways, so the video one is 1080p's with a tenth more. */
} cameras[1] = {
	{ 1, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", false, 4.0, 1.8, 1.22, 65.0,
	  { { 3272, 2456, 30, 0, 0 }, { 3272, 1844, 30, 2112, 1188 } } },     /* "Photo", "Video" */
};

struct stream {
	CFArrayRef      formats;
	CFDictionaryRef supported;
	CFDictionaryRef colour_info;    /* from VideoOutputsColorInfo */
	CFDictionaryRef metadata;       /* the last frame's (frame_metadata()), for a buffer that has none of its own */
	pthread_mutex_t metadata_lock;  /* (not `lock': AddAttachmentsToSampleBuffer may come while a frame is given out) */
	unsigned        stills_wanted;  /* photographs asked for by StillImageCaptureNow, not yet given */
	int             format_index;
	double          min_fps, max_fps;
	float           zoom;           /* ZoomFactor: the picture is the middle 1/zoom of the sensor each way */
	const struct camera *camera;
	uint64_t        render_ticks;   /* the moving pictures' ISP time since the last per-second line */
	uint64_t        read_ticks, stats_ticks; /* reading a frame from the kernel; measuring, AE/AWB/AF */
	CFStringRef     port;
	bool            af_now;         /* a focus asked for (AutoFocusNow and the like): a search at the next frame */
	bool            af_locked;      /* LockAFNow: no search but one asked for */
	float           af_window[4];   /* AFWindowParams: where to focus, as fractions of the frame (x0, y0, x1, y1) */
	float           ev_bias;        /* ExposureBias, in stops (Camera.app's sun slider) */
	bool            ae_locked;      /* LockAENow until UnlockAENow */
	struct output   out[OUTPUTS];
	pthread_mutex_t lock;
	pthread_t       worker;
	volatile bool   running;
	volatile bool   graph_running;  /* the capture graph has started this stream: frames may be given out */
	CVPixelBufferRef primary;       /* this frame's PrimaryScaler picture, for MAPPLE_CAM_DOWNSAMPLE */
	bool            worker_started;
	volatile bool   worker_busy;    /* the worker thread has not returned yet (it may outlive a stop: stream_stop) */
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
		value = number_f(s->camera->focal_length);     /* (in millimetres) */
	} else if (key_is(key, "LensFNumber")) {
		value = number_f(s->camera->f_number);
	} else if (key_is(key, "PixelSize")) {
		/*
		 * The capture-graph builder REQUIRES this of the stream: -[BWFigVideoCaptureStream
		 * initWithCaptureStream:...] does a getProperty: (not IfSupported:) for it, and without it the
		 * init fails, so FigVideoCaptureSourcesActivateAndCreateDevices errors and the graph is never
		 * built. The sensor's pixel pitch in micrometres; any value in
		 * (0, 100) is accepted.
		 */
		value = number_f(s->camera->pixel_size);
	} else if (key_is(key, "MinZoomFactor")) {
		value = number_f(1.0f);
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
				say_config(out);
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

				/* Only a block is a handler: the graph also sends other objects here (kCFNull when it takes one
				 * away), and one of those kept and later called as a block was cameracaptured's SIGBUS; copying it
				 * as a block was the next one's SIGSEGV. */
				const char *cls = h != NULL ? object_getClassName((id)h) : NULL;
				bool is_block = cls != NULL && strstr(cls, "Block") != NULL;

				if (h != NULL && !is_block) {
					say("stream: %s's PixelBufferHandler is a %s, not a block: no handler", out->name, cls ? cls : "?");
				}
				if (out->handler != NULL) {
					_Block_release(out->handler);
				}
				out->handler = is_block ? (void *)_Block_copy(h) : NULL;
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
		 * this, with what it wants of it (how many pictures, the settings' number by which
		 * it will know the frames again). One frame of the sensor goes to the StillImage output for
		 * each ask.
		 */
		pthread_mutex_lock(&s->lock);
		s->stills_wanted++;
		pthread_mutex_unlock(&s->lock);
		say_value("stream: a photograph asked for", key, value);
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
	if (key_is(key, "ExposureBias")) {
		/* a number, or { ExposureBiasValue, ExposureBiasCommandID }: 1/256 stop steps around 256? said, to learn */
		double v = 0;
		CFTypeRef n = value;

		if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
			n = CFDictionaryGetValue(value, CFSTR("ExposureBiasValue"));
		}
		if (n != NULL && CFGetTypeID(n) == CFNumberGetTypeID()) {
			CFNumberGetValue(n, kCFNumberDoubleType, &v);
			/* a multiplier, 256 being 1 (Camera.app's slider: 35 to 2715, about -2.9 to +3.4 stops) */
			s->ev_bias = v > 0 ? (float)log2(v / 256.0) : 0;
			s->ev_bias = s->ev_bias < -3.5f ? -3.5f : s->ev_bias > 3.5f ? 3.5f : s->ev_bias;
		}
		say_value("stream: exposure:", key, value);
		return 0;
	}
	if (key_is(key, "LockAENow") || key_is(key, "UnlockAENow")) {
		s->ae_locked = key_is(key, "LockAENow");
		say_value("stream: exposure:", key, value);
		return 0;
	}
	say_once("stream: set (not used)", key, value);
	return 0;
}

/* the flashlight: TorchLevel (0 to 1) to the kernel's kern.mapple_torch (0 off, 1 to 3: 25, 37.5, 50 mA) */
static void
torch_set(struct stream *s, CFTypeRef value)
{
	float level = 0;
	int step;

	(void)s;
	if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
		CFNumberGetValue(value, kCFNumberFloatType, &level);
	}
	if (level >= FLT_MAX) {
		level = 1;
	}
	step = level <= 0 ? 0 : level <= 0.25f + 1e-3f ? 1 : level <= 0.5f + 1e-3f ? 2 : 3;
	if (sysctlbyname("kern.mapple_torch", NULL, NULL, &step, sizeof(step)) != 0) {
		say("the flashlight at step %d NOT TAKEN (%s)", step, strerror(errno));
	} else {
		say("the flashlight at step %d", step);
	}
}

/* ---- the frames ------------------------------------------------------------------------------------- */

/* switches from cameracaptured's environment, for the drawing's speed; none changes anything unless set */
static struct {
	bool            qos;            /* MAPPLE_CAM_QOS=1: drawn at USER_INITIATED (else UTILITY), 4 pieces a CPU */
	bool            downsample;     /* MAPPLE_CAM_DOWNSAMPLE=1: SecondaryScaler's picture scaled from PrimaryScaler's */
	uint32_t        pieces;         /* MAPPLE_CAM_PIECES=n: the pieces a picture is drawn in */
	int             sharpen;        /* MAPPLE_CAM_SHARPEN=n: luma sharpened by n/16 (0 to 16) */
} sw;
static pthread_once_t sw_once = PTHREAD_ONCE_INIT;

/*
 * A switch: cameracaptured's environment, else the line NAME=value of the tuning directory's "switches" (launchd reads
 * the environment only at boot; the file is read once a process, so a restart of cameracaptured takes a new one).
 */
static char switch_file[2048];
static pthread_once_t switch_once = PTHREAD_ONCE_INIT;

static void
read_switch_file(void)
{
	FILE *sf = fopen(rw_path("switches", (char[160]){0}, 160), "r");

	if (sf != NULL) {
		switch_file[fread(switch_file, 1, sizeof(switch_file) - 1, sf)] = 0;
		fclose(sf);
	}
}

static const char *
cam_switch(const char *name)
{
	static __thread char value[64];
	const char *v = getenv(name), *p;
	size_t len = strlen(name);

	if (v != NULL) {
		return v;
	}
	pthread_once(&switch_once, read_switch_file);
	for (p = switch_file; *p != 0; p += strcspn(p, "\n"), p += *p == '\n') {
		if (strncmp(p, name, len) == 0 && p[len] == '=') {
			size_t n = strcspn(p + len + 1, "\r\n");

			n = n < sizeof(value) - 1 ? n : sizeof(value) - 1;
			memcpy(value, p + len + 1, n);
			value[n] = 0;
			return value;
		}
	}
	return NULL;
}

static bool
env_on(const char *name)
{
	const char *v = cam_switch(name);

	return v != NULL && strcmp(v, "1") == 0;
}

static void
read_switches(void)
{
	const char *v;
	int cpus = 8;
	size_t len = sizeof(cpus);

	sw.qos = env_on("MAPPLE_CAM_QOS");
	sw.downsample = env_on("MAPPLE_CAM_DOWNSAMPLE");
	(void)sysctlbyname("hw.activecpu", &cpus, &len, NULL, 0);
	sw.pieces = sw.qos ? 4 * (uint32_t)(cpus > 0 ? cpus : 8) : 48;
	if ((v = cam_switch("MAPPLE_CAM_PIECES")) != NULL && atoi(v) > 0 && atoi(v) <= 256) {
		sw.pieces = (uint32_t)atoi(v);
	}
	if ((v = cam_switch("MAPPLE_CAM_SHARPEN")) != NULL) {
		sw.sharpen = atoi(v) < 0 ? 0 : atoi(v) > 16 ? 16 : atoi(v);
	}
	say("drawing: %s, %u pieces, second scaler %s, sharpen %d/16", sw.qos ? "USER_INITIATED" : "UTILITY", sw.pieces,
	    sw.downsample ? "from the first" : "drawn", sw.sharpen);
}

struct render_job {
	const struct isp *isp;
	const struct redwood_camera_frame *f;
	const uint8_t *raw;
	CVPixelBufferRef pb;
	uint32_t format, width, height, pieces;
	bool still;                     /* the photograph: every pixel of the sensor (isp_render_still_nv12) */
	CVPixelBufferRef from;          /* a bigger picture to scale (isp_scale_nv12) instead */
	const uint8_t *luma;            /* the picture's luma to sharpen from (isp_sharpen_y), with its stride */
	size_t luma_stride;
};

static void
render_piece(void *context, size_t i)
{
	struct render_job *j = context;
	uint32_t rows = (j->height + j->pieces - 1) / j->pieces, first = (uint32_t)i * rows, end = first + rows;

	first &= ~1u;
	end = i + 1 == j->pieces ? j->height : end & ~1u;
	if (j->luma != NULL) {
		isp_sharpen_y(j->luma, j->luma_stride, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), j->width, j->height, first, end, sw.sharpen);
	} else if (j->from != NULL) {
		isp_scale_nv12(CVPixelBufferGetBaseAddressOfPlane(j->from, 0), CVPixelBufferGetBytesPerRowOfPlane(j->from, 0),
		    CVPixelBufferGetBaseAddressOfPlane(j->from, 1), CVPixelBufferGetBytesPerRowOfPlane(j->from, 1),
		    (uint32_t)CVPixelBufferGetWidth(j->from), (uint32_t)CVPixelBufferGetHeight(j->from),
		    CVPixelBufferGetBaseAddressOfPlane(j->pb, 0), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0),
		    CVPixelBufferGetBaseAddressOfPlane(j->pb, 1), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height,
		    first, end);
	} else if (j->format == PF_BGRA) {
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

/* the frame's metadata, as H9ISP's stream gives them (see md_names) */
static CFDictionaryRef
frame_metadata(const struct isp *isp, const struct redwood_camera_frame *f, const struct isp_stats *st, CFStringRef port)
{
	CFMutableDictionaryRef m;
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9, analog = f->gain_unity ? (double)f->gain / f->gain_unity : 1;
	double total = analog * isp->digital, fps = f->frame_lines && f->line_ns ? 1e9 / ((double)f->frame_lines * f->line_ns) : 30;
	/* (green's level for a second at 1x, a quarter of it: a room's 70 or so, daylight's tens of thousands) */
	double lux = exposure > 0 && total > 0 ? st->mean[1] / (exposure * total) / 4 : 0;

	if (md_attachment == NULL) {
		return NULL;
	}
	m = (CFMutableDictionaryRef)new_dict();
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
	md_put(m, MD_AF_STATUS, number_i(0));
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
	/* Overlay lens selection leaves the graph request at1x. Report the
     * crop applied within the selected physical lens, not its nominal UI label. */
	md_put(m, MD_ZOOM, number_f(isp->zoom));
	return m;
}

static void
deliver(struct stream *s, struct output *out, const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw,
    CFDictionaryRef metadata)
{
	CVPixelBufferRef pb = output_buffer(out);
	uint32_t pf, width, height;

	if (pb == NULL) {
		return;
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
		return;
	}
	if (width != out->width || height != out->height) {
		say("%s: pictures of %ux%u now (were %ux%u), zoom %.2f", out->name, width, height, out->width, out->height, isp->zoom);
		out->width = width;
		out->height = height;
	}
	CVPixelBufferLockBaseAddress(pb, 0);
	pthread_once(&sw_once, read_switches);

	struct render_job job = { isp, f, raw, pb, pf, width, height, sw.pieces, strcmp(out->name, "StillImage") == 0 && pf != PF_BGRA,
		NULL, NULL, 0 };
	uint64_t began = mach_absolute_time();
	/* (UTILITY: below the video encoder's priority, the picture being made on the CPU) */
	dispatch_queue_t q = dispatch_get_global_queue(sw.qos ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY, 0);

	/* the second scaler's picture from the first's when it is a smaller one of the same field (proportions within 1%) */
	if (sw.downsample && s->primary != NULL && pf != PF_BGRA && strcmp(out->name, "SecondaryScaler") == 0 &&
	    CVPixelBufferGetPixelFormatType(s->primary) == pf) {
		uint64_t pw = CVPixelBufferGetWidth(s->primary), ph = CVPixelBufferGetHeight(s->primary);
		uint64_t a = pw * height, b = ph * width;

		if (pw >= width && ph >= height && (a > b ? a - b : b - a) * 100 <= a &&
		    CVPixelBufferLockBaseAddress(s->primary, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
			job.from = s->primary;
		}
	}
	dispatch_apply_f(job.pieces, q, &job, render_piece);
	if (job.from != NULL) {
		CVPixelBufferUnlockBaseAddress(job.from, kCVPixelBufferLock_ReadOnly);
		job.from = NULL;
	}
	if (sw.sharpen > 0 && pf != PF_BGRA) {
		size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), size = stride * height;

		if (size > out->luma_size) {
			free(out->luma);
			out->luma = malloc(size);
			out->luma_size = out->luma != NULL ? size : 0;
		}
		if (out->luma != NULL) {
			memcpy(out->luma, CVPixelBufferGetBaseAddressOfPlane(pb, 0), size);
			job.luma = out->luma;
			job.luma_stride = stride;
			dispatch_apply_f(job.pieces, q, &job, render_piece);
		}
	}
	bool photograph = strcmp(out->name, "StillImage") == 0;

	if (!photograph) {
		s->render_ticks += mach_absolute_time() - began;
	}
	if (photograph) {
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
		CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, metadata);

		CVBufferSetAttachment(pb, md_attachment, m, kCVAttachmentMode_ShouldPropagate);
		CFRelease(m);
	}

	CMTime pts = CMClockMakeHostTimeFromSystemUnits(f->time);

	/*
	 * A photograph's time a little before its frame's: Live Photo's staging node builds the movie around the still's
	 * time and wants it inside the video it has already staged (an iPhone's still comes from its time machine);
	 * ours was the newest frame, at the very edge -- "still image host time is before earliest allowed host PTS,
	 * but it's later than last staged video buffer PTS", no movie.
	 */
	if (strcmp(out->name, "StillImage") == 0) {
		pts = CMTimeSubtract(pts, CMTimeMake(100, 1000));
	}

	((pixel_buffer_handler)out->handler)(pb, pts);
	if (sw.downsample && strcmp(out->name, "PrimaryScaler") == 0) {
		s->primary = CVPixelBufferRetain(pb);
	}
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
	if (out->delivered++ == 0) {
		say("%s: the first picture given (%ux%u %c%c%c%c)", out->name, width, height, pf >> 24, pf >> 16 & 255,
		    pf >> 8 & 255, pf & 255);
	}
}

/*
 * The scene's light as the cameras' tuning measures it (Qualcomm's lux index, higher is darker): about
 * 46 a doubling of exposure times gain, 197 at a 33 ms exposure and 1x -- the black level's ranges in
 * the tuning of the wide camera pair lux indexes with gains, 195-200 with 1-1.1x and 380-385 with
 * 15.9-16x, at the longest exposure a frame at 30 a second allows.
 */
static float
lux_index(const struct isp *isp, const struct redwood_camera_frame *f)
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
 * Focus, where the camera has a lens motor (the frames' focus is a position, not REDWOOD_CAMERA_NO_FOCUS:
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
};

static void
af_go(int device, struct af *af, uint32_t target)
{
	struct redwood_camera_command c = { .command = REDWOOD_CAMERA_FOCUS };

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
af_frame(int device, struct af *af, const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, const float window[4], bool locked)
{
	float level, sharpness;
	unsigned needed = f->gain >= 16 * f->gain_unity ? 2 : 1;      /* (in the dark, two frames to a measurement) */

	if (f->focus == REDWOOD_CAMERA_NO_FOCUS) {
		return;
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
	sharpness = isp_sharpness(isp, f, raw, window[0], window[1], window[2], window[3], &level);
	af->sum_sharpness += sharpness;
	af->sum_level += level;
	if (++af->measured < needed) {
		return;
	}
	sharpness = af->sum_sharpness / af->measured;
	level = af->sum_level / af->measured;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	switch (af->state) {
	case AF_WATCH:
		if (locked || (af->sharpness > 0 && sharpness > af->sharpness * 0.6f && level > af->level * 0.7f &&
		    level < af->level * 1.4f)) {
			af->unlike = 0;
			return;
		}
		if (af->sharpness > 0 && ++af->unlike < 30) {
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
		say("focus: the lens at %u after %u moves (sharpness %.3f)", af->at, af->steps, sharpness);
		return;
	}
}

/* the sensor's colour tuning, when there is a file for it (camera-<sensor>.isp in tuning_dir()) */
static void
load_tuning(struct isp *isp, uint32_t sensor)
{
	static const char *const names[] = { NULL, "jn1" };
	char path[96];

	if (sensor >= sizeof(names) / sizeof(names[0]) || names[sensor] == NULL) {
		return;
	}
	snprintf(path, sizeof(path), "%s/camera-%s.isp", tuning_dir(), names[sensor]);
	if (isp_load_tuning(isp, path)) {
		say("the %s's colour tuning from %s: %u colour matrices' lights, %u lens shadings'", names[sensor], path,
		    isp->tuning->ccm.lights, isp->tuning->lsc.lights);
	} else {
		say("no colour tuning for the %s (%s): no colour matrix, no lens shading", names[sensor], path);
		isp_set_ccm(isp, (const float[9]){ 1, 0, 0, 0, 1, 0, 0, 0, 1 });
		isp->lsc.on = false;
	}
}

static const char *
tuning_dir(void)
{
	return "/private/var/mobile/Library/Mapple/camera";
}

static const char *
rw_path(const char *leaf, char *buf, size_t size)
{
	snprintf(buf, size, "%s/%s", tuning_dir(), leaf);
	return buf;
}

static void *worker_body(void *context);

/*
 * A read that brought no frame (EAGAIN): whether to go on waiting. While its ring runs the kernel waits up to a second
 * for a frame; once the ring has stopped (no read for 2 s) it answers at once, so a quick answer gets a pause here
 * rather than another read straight away. No frame for NO_FRAME_S and the worker ends.
 */
#define NO_FRAME_S      10
static bool
no_frame_wait(uint64_t t_read, const uint64_t *frame_at)
{
	if (mach_absolute_time() - t_read < 50 * 24000ull) {
		usleep(100000);
	}
	return mach_absolute_time() - *frame_at < NO_FRAME_S * 1000 * 24000ull;
}

/* the worker, and a flag when it is over (stream_stop does not wait for ever for it) */
static void *
worker(void *context)
{
	struct stream *s = stream_of(context);
	void *r = worker_body(context);

	s->worker_busy = false;
	return r;
}

/*
 * The frames' drawing on a thread of its own: the worker reads frame n+1 from the kernel and measures
 * it while frame n is drawn into the graph's buffers and given -- one after the other the two were 36 ms a frame,
 * under the sensor's 30 a second.
 */
struct render_handoff {
	pthread_mutex_t lock;
	pthread_cond_t  cond;
	bool            has_job, quit;
	struct stream   *s;
	struct isp      isp;            /* the ISP's state as the frame was measured */
	const uint8_t   *buffer;        /* the frame (header first) */
	CFDictionaryRef metadata;
};

static void
give_frame(struct stream *s, const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw,
    CFDictionaryRef metadata)
{
	pthread_mutex_lock(&s->lock);
	for (int i = 0; s->graph_running && i < OUTPUTS; i++) {
		struct output *out = &s->out[i];

		/*
		 * The scalers' outputs are the moving picture and are given every frame. The still image
		 * output is the whole sensor (4080x3072) and is the photograph: a frame goes to it only
		 * when the graph has asked for one, which is not something to make thirty times a second.
		 */
		bool still = strcmp(out->name, "StillImage") == 0;

		if (out->handler == NULL || out->config == NULL || !(out->enabled || i == 0)) {
			continue;
		}
		if (still && s->stills_wanted == 0) {
			continue;
		}
		deliver(s, out, isp, f, raw, metadata);
		if (still) {
			s->stills_wanted--;
			say("the photograph is given (%llu so far)", (unsigned long long)++s->stills_given);
		}
	}
	if (s->primary != NULL) {
		CVPixelBufferRelease(s->primary);
		s->primary = NULL;
	}
	pthread_mutex_unlock(&s->lock);
}

static void *
render_body(void *context)
{
	struct render_handoff *h = context;

	pthread_setname_np("redwood-camera-draw");
	pthread_mutex_lock(&h->lock);
	for (;;) {
		while (!h->has_job && !h->quit) {
			pthread_cond_wait(&h->cond, &h->lock);
		}
		if (!h->has_job && h->quit) {
			break;
		}
		pthread_mutex_unlock(&h->lock);
		const struct redwood_camera_frame *f = (const void *)h->buffer;

		give_frame(h->s, &h->isp, f, h->buffer + f->header_bytes, h->metadata);
		if (h->metadata != NULL) {
			CFRelease(h->metadata);
		}
		pthread_mutex_lock(&h->lock);
		h->metadata = NULL;
		h->has_job = false;
		pthread_cond_broadcast(&h->cond);
	}
	pthread_mutex_unlock(&h->lock);
	return NULL;
}

/* until the drawing thread has given the frame before (its buffer free again) */
static void
render_wait(struct render_handoff *h)
{
	pthread_mutex_lock(&h->lock);
	while (h->has_job) {
		pthread_cond_wait(&h->cond, &h->lock);
	}
	pthread_mutex_unlock(&h->lock);
}

static void *
worker_body(void *context)
{
	CMBaseObjectRef o = context;
	struct stream *s = stream_of(o);
	struct redwood_camera_frame head;
	struct isp isp;
	struct isp_stats st;
	uint8_t *buffer = NULL, *buffers[2] = { NULL, NULL };
	size_t bytes = 0;
	int next_buffer = 0;
	struct render_handoff *h = calloc(1, sizeof(*h));
	pthread_t drawer;
	bool drawer_up = false;
	uint32_t tuned_for = ~0u;
	float lux = -1, cct = -1;
	struct af af = { 0 };
	int device = open(MAPPLE_CAMERA_DEVICE, O_RDWR), failures = 0;
	uint64_t frame_at = mach_absolute_time();

	pthread_setname_np("redwood-camera");
	if (device < 0) {
		say("no %s (%s): no frames", MAPPLE_CAMERA_DEVICE, strerror(errno));
		return NULL;
	}
	isp_init(&isp);
	bool par_16_9 = env_on("MAPPLE_CAM_PAR_16_9"), ae_held_said = false;

	/* MAPPLE_CAM_FIXED=1: the integer drawing; MAPPLE_CAM_AE_TARGET=t: AE holds green at t of white (0.05 to 0.5) */
	isp.fixed = env_on("MAPPLE_CAM_FIXED");
	isp.ae_ack = env_on("MAPPLE_CAM_AE_ACK");
	if (cam_switch("MAPPLE_CAM_AE_TARGET") != NULL) {
		float t = strtof(cam_switch("MAPPLE_CAM_AE_TARGET"), NULL);

		isp.ae_target = t >= 0.05f && t <= 0.5f ? t : 0;
	}
	say("isp: %s drawing, AE target %.2f of white, PAR_16_9 %d, AE_ACK %d", isp.fixed ? "integer" : "float",
	    isp.ae_target > 0 ? isp.ae_target : 0.15, par_16_9, isp.ae_ack);

	{
		/* the tone curve's contrast (redwood-contrast in the tuning directory, 0 to 1; 0.35 if absent) */
		FILE *cf = fopen(rw_path("redwood-contrast", (char[160]){0}, 160), "r");
		float contrast = 0.35f;

		if (cf != NULL) {
			if (fscanf(cf, "%f", &contrast) != 1) contrast = 0.35f;
			fclose(cf);
		}
		isp_set_tone(&isp, contrast);
		say("tone: contrast %.2f", contrast);
	}
	/*
	 * The white balance where the last stream left it, and a quick one for the first frames: from gains of 1 every
	 * start was green for a second or two (the raw frame's green is the strongest).
	 */
	static float last_wb[3];
	if (last_wb[0] > 0) {
		memcpy(isp.wb, last_wb, sizeof(last_wb));
		isp.awb_fast = 4;
	} else {
		isp.awb_fast = 12;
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
			bytes = sizeof(head) + (size_t)head.stride * head.height;
			buffers[0] = malloc(bytes);
			buffers[1] = malloc(bytes);
			buffer = buffers[0];
			if (h != NULL && buffers[1] != NULL && !drawer_up) {
				pthread_mutex_init(&h->lock, NULL);
				pthread_cond_init(&h->cond, NULL);
				h->s = s;
				drawer_up = pthread_create(&drawer, NULL, render_body, h) == 0;
			}
			say("frames of %ux%u from the kernel (the %s)", head.width, head.height, s->camera->name);
			continue;
		}
		uint64_t t_read = mach_absolute_time();
		n = read(device, buffer, bytes);
		s->read_ticks += mach_absolute_time() - t_read;
		if (n != (ssize_t)bytes) {
			if (n < 0 && errno == EIO) {
				say("the kernel's camera has had a fault: no more frames");
				break;
			}
			if (n > (ssize_t)sizeof(head)) {
				/* a whole frame of another size (the sensor changed under us): not a failure; the buffers go and
				 * the next header says the size (as for the frames of another size below) */
				const struct redwood_camera_frame *fh = (const void *)buffer;

				say("a frame of %zd bytes (%ux%u) where %zu were expected: the buffers are made again", n,
				    fh->width, fh->height, bytes);
				if (drawer_up) {
					render_wait(h);
				}
				free(buffers[0]);
				free(buffers[1]);
				buffers[0] = buffers[1] = NULL;
				buffer = NULL;
				next_buffer = 0;
				continue;
			}
			if (n < 0 && errno == EAGAIN) {
				if (!no_frame_wait(t_read, &frame_at)) {
					say("no frame from the kernel for %d s: the frames stop here", NO_FRAME_S);
					break;
				}
				continue;
			}
			failures++;
			continue;
		}
		failures = 0;
		frame_at = mach_absolute_time();
		{
			/*
			 * A frame of another size: its picture did not fit this buffer, and drawing it by its own header
			 * read past the end. The buffers go, and the next header says how big they must be.
			 */
			const struct redwood_camera_frame *fh = (const void *)buffer;

			if (sizeof(head) + (size_t)fh->stride * fh->height != bytes || fh->header_bytes > sizeof(head) + 64) {
				say("frames of %ux%u now, the buffers were for another size: made again", fh->width, fh->height);
				if (drawer_up) {
					render_wait(h);
				}
				free(buffers[0 == next_buffer ? 1 : 0]);
				free(buffers[next_buffer]);
				buffers[0] = buffers[1] = NULL;
				buffer = NULL;
				next_buffer = 0;
				continue;
			}
		}

		{
			const struct redwood_camera_frame *fb = (const void *)buffer;

			for (int k = 0; k < 4; k++) {
				isp.black.site[k] = isp.black.low[k] = (int)fb->black;
			}
			isp.black.band_row = 0;
		}
		const struct redwood_camera_frame *f = (const void *)buffer;
		const uint8_t *raw = buffer + f->header_bytes;
		struct redwood_camera_command c;

		uint64_t t_stats = mach_absolute_time();
		/* Stats (exposure, white balance) every other frame: AE and AWB settle in a quarter second either way. */
		bool stats_frame = (s->frames & 1) == 0;

		if (stats_frame) {
			isp_measure(&isp, f, raw, &st);
			isp_awb(&isp, &st);
		}
		memcpy(last_wb, isp.wb, sizeof(last_wb));
		if (f->sensor != tuned_for) {
			tuned_for = f->sensor;
			load_tuning(&isp, f->sensor);
		}
		/*
		 * Slowly, a second or so: the colour temperature is guessed from the white balance, the tuning it
		 * picks changes what the white balance sees, and the colour matrix makes every swing of it plain.
		 */
		lux = lux < 0 ? lux_index(&isp, f) : lux * 0.9f + lux_index(&isp, f) * 0.1f;
		cct = cct < 0 ? colour_temperature(&isp) : cct * 0.97f + colour_temperature(&isp) * 0.03f;
		isp_tune(&isp, lux, cct);
		isp.zoom = s->zoom;
		/* a frame camsv squeezed across (1200 samples of a 1920-pixel line): its cells widened back to 16:9 */
		isp.par = par_16_9 ? 16.0 * f->height / (9.0 * f->width) : 1;
		isp.turned = s->camera->turned;
		isp.mirror = false;
		{
			/*
			 * Where Camera.app was tapped (the focus window) counts most for the exposure, as on an iPhone; the
			 * sun slider (ExposureBias) moves the target. Both through the green mean that AE goes by.
			 */
			bool tapped = !(s->af_window[0] == 0.3f && s->af_window[1] == 0.3f && s->af_window[2] == 0.7f &&
			    s->af_window[3] == 0.7f);

			if (tapped) {
				double green;
				uint32_t cells = isp_window_green(&isp, f, raw, s->af_window[0], s->af_window[1],
				    s->af_window[2], s->af_window[3], &green);

				if (cells > 16) st.mean[1] = 0.75 * green + 0.25 * st.mean[1];
			}
			/* the sun slider: on the picture at once (Camera.app's own feel), not through AE (a second to follow) */
			isp.bias = exp2f(s->ev_bias);
		}
		/*
		 * The longest frame auto-exposure may stretch to: what the app's minimum frame rate allows (Camera.app's Video
		 * asks for 30: a dim room is then more gain at 30 a second, not 20 a second of 50 ms exposures), and never more than twice the mode's frame as before.
		 */
		if (f->frame_lines_min > 0 && f->line_ns > 0) {
			double mode_fps = 1e9 / ((double)f->frame_lines_min * f->line_ns);
			/* (Camera.app asks 15 in every mode: held at the mode's rate, as Samsung's camera does, unless an app asks 10 or less) */
			double floor_fps = s->min_fps > 1 && s->min_fps <= 10 ? s->min_fps : mode_fps;
			double k = mode_fps / floor_fps;

			k = k < 1 ? 1 : k > 2 ? 2 : k;
			isp.max_frame_lines = (uint32_t)(f->frame_lines_min * k);
		}
		if (stats_frame && !s->ae_locked && isp_ae(&isp, f, &st, &c)) {
			ssize_t n = write(device, &c, sizeof(c));

			if (isp.ae_ack) {
				isp_ae_sent(&isp, n == (ssize_t)sizeof(c));
				if (n != (ssize_t)sizeof(c)) {
					say("ae: exposure %u lines, gain %#x not written (%s)", c.a, c.b, n < 0 ? strerror(errno) : "short");
				}
			}
		}
		if (isp.ae_held && !ae_held_said) {
			ae_held_said = true;
			say("ae: %u asks in a row never showed in the frames (last %u lines, gain %#x; frames have %u, %#x): AE stopped",
			    isp.ae_misses, isp.asked_lines, isp.asked_gain, f->exposure_lines, f->gain);
		}
		if (s->af_now) {
			s->af_now = false;
			/* (whatever it was doing: at once, from the next frame) */
			af.state = AF_STEADY;
			af.now = true;
			af.sweep = true;
		}
		af_frame(device, &af, &isp, f, raw, s->af_window, s->af_locked);
		s->stats_ticks += mach_absolute_time() - t_stats;
		s->frames++;

		CFDictionaryRef metadata = frame_metadata(&isp, f, &st, s->port);

		/*
		 * Only once the graph has started the stream. Its PixelBufferHandler blocks hand the buffer
		 * to multiStreamCameraSourceNode_sendBufferToBufferServicingThread, which reaches into the
		 * source node's innards: called before the graph is started (or after it has been torn down)
		 * it walks a pointer that is not there yet and cameracaptured dies of SIGSEGV. The frames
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
		if (drawer_up) {
			/* to the drawing thread; this one reads the next frame into the other buffer meanwhile */
			render_wait(h);
			pthread_mutex_lock(&h->lock);
			h->isp = isp;
			h->buffer = buffer;
			h->metadata = metadata;         /* (released by the drawing thread) */
			h->has_job = true;
			pthread_cond_broadcast(&h->cond);
			pthread_mutex_unlock(&h->lock);
			next_buffer ^= 1;
			buffer = buffers[next_buffer];
		} else {
			give_frame(s, &isp, f, raw, metadata);
			if (metadata != NULL) {
				CFRelease(metadata);
			}
		}
		if (s->graph_running && s->frames % 30 == 0) {
			/* every second the graph has the frames: what each output took (given / no buffer in its pool) */
			char line[400];
			size_t at = 0;

			for (int i = 0; i < OUTPUTS && at < sizeof(line) - 80; i++) {
				struct output *out = &s->out[i];

				if (out->handler != NULL) {
					at += (size_t)snprintf(line + at, sizeof(line) - at, " %s %llu/%llu%s", out->name,
					    (unsigned long long)out->delivered, (unsigned long long)out->refused, out->enabled ? "" : " (off)");
				}
			}
			line[at] = 0;
			{
				static uint64_t t_last;
				uint64_t t_now = mach_absolute_time();
				double fps = t_last ? 30.0 * 24000000.0 / (double)(t_now - t_last) : 0;

				t_last = t_now;
				say("frame %llu (format %d): %.1f fps; a frame: read %.1f ms, stats %.1f, render %.1f; given/refused:%s",
				    s->frames, s->format_index, fps, s->read_ticks / 24000.0 / 30, s->stats_ticks / 24000.0 / 30,
				    s->render_ticks / 24000.0 / 30, line);
				s->render_ticks = s->read_ticks = s->stats_ticks = 0;
			}
		}
		if (s->frames == 1 || s->frames % 30 == 0) {
			say("frame %llu: exposure %.1f ms, gain %.1fx, digital %.2fx, green %.0f above black; white balance R %.2f "
			    "B %.2f, lux index %.0f, about %.0f K", f->sequence, f->exposure_lines * (double)f->line_ns / 1e6,
			    (double)f->gain / f->gain_unity, isp.digital, st.mean[1], isp.wb[0], isp.wb[2], lux, cct);
			if (s->ev_bias != 0 || s->ae_locked) {
				say("exposure bias %+.2f stops%s", s->ev_bias, s->ae_locked ? ", AE locked" : "");
			}
		}
	}
	if (drawer_up) {
		render_wait(h);
		pthread_mutex_lock(&h->lock);
		h->quit = true;
		pthread_cond_broadcast(&h->cond);
		pthread_mutex_unlock(&h->lock);
		pthread_join(drawer, NULL);
	}
	free(h);
	free(buffers[0]);
	free(buffers[1]);
	close(device);
	say("the frames stopped (%llu)", s->frames);
	return NULL;
}

/* Reading frames from the kernel begins with the graph's start of the stream; they are given to the graph from then on. */
static OSStatus
stream_begin(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	pthread_mutex_lock(&s->lock);
	s->graph_running = true;
	pthread_mutex_unlock(&s->lock);
	say("stream: the graph starts the stream (format %d)", s->format_index);
	if (s->running) {
		return 0;
	}
	/* a worker that a stop did not wait for: let it end first (it still has the kernel's camera open) */
	for (int w = 0; w < 200 && s->worker_busy; w++) {
		usleep(10000);
	}
	s->running = true;
	s->frames = 0;
	s->worker_busy = true;
	say("stream: frames begin (format %d)", s->format_index);
	if (pthread_create(&s->worker, NULL, worker, o) != 0) {
		s->running = false;
		s->worker_busy = false;
		return ERR_UNSUPPORTED;
	}
	s->worker_started = true;
	return 0;
}

/*
 * The stream's own notifications, as H9ISP's stream posts them (CoreMedia's notification center, the stream as the
 * object): "StreamStarting"/"StreamStarted" and "StreamStopping"/"StreamStopped". BWFigVideoCaptureDevice waits
 * for StreamStopped (captureStreamWillStopStreaming:, _deviceDidStopStreaming): without it every stop ended in
 * "Timed out waiting for the capture graph to stop" -- cameracaptured's SIGTRAP and a movie never finished.
 */
static void
post(CMBaseObjectRef o, CFStringRef name)
{
	static void *(*center)(void);
	static OSStatus (*post_notification)(void *, CFStringRef, const void *, CFTypeRef, uint32_t);
	static bool looked;

	if (!looked) {
		looked = true;
		center = dlsym(RTLD_DEFAULT, "CMNotificationCenterGetDefaultLocalCenter");
		post_notification = dlsym(RTLD_DEFAULT, "CMNotificationCenterPostNotification");
	}
	if (center != NULL && post_notification != NULL) {
		(void)post_notification(center(), name, o, NULL, 0);
	}
}

static OSStatus
stream_start(CMBaseObjectRef o)
{
	OSStatus st;

	post(o, CFSTR("StreamStarting"));
	st = stream_begin(o);
	if (st == 0) {
		post(o, CFSTR("StreamStarted"));
	}
	return st;
}

static OSStatus
stream_stop(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	say("stream: stop (%llu frames, %llu pictures given)", (unsigned long long)s->frames,
	    (unsigned long long)s->out[0].delivered);
	post(o, CFSTR("StreamStopping"));
	/* The flags first, without the lock: the worker holds it while it gives a frame to the graph, whose handler
	 * may wait for the graph that is stopping now -- waiting for the lock here was "Timed out waiting for the
	 * capture graph to stop" and cameracaptured's SIGTRAP. */
	s->graph_running = false;
	s->running = false;
	pthread_mutex_lock(&s->lock);
	s->graph_running = false;
	for (int i = 0; i < OUTPUTS; i++) {
		let_go(&s->out[i]);
		free(s->out[i].luma);
		s->out[i].luma = NULL;
		s->out[i].luma_size = 0;
	}
	pthread_mutex_unlock(&s->lock);
	s->running = false;
	if (s->worker_started) {
		/*
		 * At most 300 ms for the worker: it can be inside the graph's frame handler, and that can wait for the
		 * graph -- which is waiting for this Stop. Joined when it is done in time, else left to end by itself
		 * (it sees `running' false); the next start waits for it. (The wait for ever was cameracaptured's "Timed
		 * out waiting for the capture graph to stop".)
		 */
		uint64_t t0 = mach_absolute_time();
		int w;

		for (w = 0; w < 30 && s->worker_busy; w++) {
			usleep(10000);
		}
		if (!s->worker_busy) {
			pthread_join(s->worker, NULL);
		} else {
			pthread_detach(s->worker);
			say("stream: the worker is still in a frame after 300 ms: left to finish by itself");
		}
		s->worker_started = false;
		say("stream: stopped in %.0f ms", (double)(mach_absolute_time() - t0) / 24000.0);
	}
	post(o, CFSTR("StreamStopped"));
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
 * own dictionary (deliver()), the same object, else the last frame's; whatever the graph has put in a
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
		ours = s->metadata != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, s->metadata) : NULL;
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
	if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID()) {
		m = CFDictionaryCreateMutableCopy(NULL, 0, theirs);
		CFDictionaryApplyFunction(ours, add_absent, m);
	} else {
		m = (CFMutableDictionaryRef)CFRetain(ours);
	}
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
			_Block_release(s->out[i].handler);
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
}

static CFStringRef
stream_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<RedwoodCaptureStream: the back camera>"));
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

	/* The video format first: with the photo format first, Camera.app's video mode stayed on it. (format_index is
	 * only said, never used: the ISP draws whatever the graph's buffers are.) */
	const int *v = camera->formats[1], *p = camera->formats[0];
	CFDictionaryRef f[2] = { format(v[0], v[1], v[2], v[3], v[4], false, camera->fov),
		format(p[0], p[1], p[2], p[3], p[4], false, camera->fov) };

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
	return CFRetain(CFSTR("<RedwoodCaptureDevice: the wide camera>"));
}

static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, device_description, device_copy_property, device_set_property,
	NULL, NULL, NULL
};
static const struct device_class device_derived = { 1, NULL, NULL, NULL, NULL };
static const struct vtable device_vtable = { NULL, &device_base, &device_derived };

/* The vendor's device create function (as H9ISPCaptureDeviceCreate is called). */
OSStatus mapple_capture_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out);

OSStatus
mapple_capture_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out)
{
	static bool found, usable;
	CMBaseObjectRef device = NULL, stream;
	struct device *d;

	(void)options;
	if (!found) {
		found = true;
		usable = find_functions();
	}
	if (!usable || out == NULL) {
		return ERR_UNSUPPORTED;
	}
	if ((stream = stream_create(allocator, &cameras[0], port_back)) == NULL) {
		return ERR_UNSUPPORTED;
	}
	if (derived_create(allocator, &device_vtable, device_class_id(), &device) != 0 || device == NULL) {
		CFRelease(stream);
		say("the device cannot be made");
		return ERR_UNSUPPORTED;
	}
	d = derived_storage(device);
	memset(d, 0, sizeof(*d));
	d->streams = CFArrayCreate(NULL, (const void **)&stream, 1, &kCFTypeArrayCallBacks);
	d->supported = supported(device_props, sizeof(device_props) / sizeof(device_props[0]));
	CFRelease(stream);
	*out = device;
	say("the device made: one stream, the back camera");
	return 0;
}
