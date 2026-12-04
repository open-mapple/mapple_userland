/*
 * capture.dylib: the phone's camera inside cameracaptured, iOS 18's capture daemon. The kernel puts this library into
 * cameracaptured alone, and only with mp_capd=1 (kern_exec.c, amfi_stub.c).
 *
 * CMCapture asks +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor] for its camera device. In iOS 18.7 that is
 * +sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction: with NULL, which makes the one vendor the first time it
 * is asked, with the create function it is given; only for NULL does it look for Apple's ISP driver
 * (FigCaptureGetCaptureDeviceCreateFunction: AppleH9CamIn and the like, none here). So this library asks first,
 * before cameracaptured's main, with our device's create function (camera_device.c), and every later caller gets
 * that vendor. No vendor method is replaced.
 *
 * What the capture stack asks of the iPhone's ISP is refused, as Jesvi-iOS's inject_media.c does on iOS 16.5: the
 * portrait filters are not prewarmed, there is no video stabilization, a photograph is one frame (no SIS bracket),
 * and its noise reduction is passed by. Each method is replaced only if it is still the code of iOS 18.7 22H374
 * (its unslid address below); otherwise it is left alone and said in the log.
 *
 * Recordings: there is no hardware encoder here, so the H.264 encoder of h264_encoder.c (OpenH264) is registered
 * with this process's VideoToolbox. It encodes here only with CoreMedia's SeparateCodecProcess_Encode off; on, as
 * shipped, videocodecd runs cameracaptured's encodes, with the same encoder from videoencoder.dylib (mp_vcd=1).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define CMCAPTURE       "/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture"
#define GET_CREATE      0x1a47b03e8UL   /* FigCaptureGetCaptureDeviceCreateFunction, to find the cache's slide */

void redwood_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));
#define say redwood_camera_say
extern OSStatus mapple_capture_device_create(CFAllocatorRef allocator, CFDictionaryRef options, void **out);
extern bool redwood_h264_register(void);

static uintptr_t slide;

/* +[BWCoreImageFilterRenderer prewarmPortraitFilterVersion:semanticStyleFilters:]: nobody takes a portrait here */
static void
prewarm_portrait_filter(id self, SEL selector, int version, BOOL styles)
{
	(void)self, (void)selector, (void)version, (void)styles;
}

/*
 * Video stabilization needs the ISP's processing session, which this device has none of: asked for, the graph's VIS
 * node comes back nil and the whole graph is torn down, the preview with it. 0 is none, in the method the stack reads
 * the wish from and in the type the client's configuration carries.
 */
static int
video_stabilization_none(id self, SEL selector)
{
	(void)self, (void)selector;
	return 0;
}

/*
 * A photograph's quality prioritization, "speed" at the most: with "balanced" or "quality" the device may ask the
 * stream for a bracket of frames for SIS fusion, which nothing here fuses; with "speed" it asks for one frame.
 */
static IMP original_quality_prioritization;

static int
quality_prioritization(id self, SEL selector)
{
	int asked = ((int (*)(id, SEL))original_quality_prioritization)(self, selector);

	return asked > 1 ? 1 : asked;
}

/* A photograph's noise reduction is the iPhone's and never hands the picture back: it goes past, as it came. */
static void
gnr_render(id self, SEL selector, void *sample_buffer, id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));

	(void)selector, (void)input;
	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

static const struct replacement {
	const char *class_name, *selector;
	uintptr_t expected;             /* unslid, iOS 18.7 22H374 */
	IMP replacement, *original;
	bool instance;
} replacements[] = {
	{ "BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", 0x1a4a7fdb0UL,
	  (IMP)prewarm_portrait_filter, NULL, false },
	{ "FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", 0x1a4678738UL,
	  (IMP)video_stabilization_none, NULL, true },
	{ "FigVideoCaptureConnectionConfiguration", "videoStabilizationType", 0x1a46784ecUL,
	  (IMP)video_stabilization_none, NULL, true },
	{ "FigCaptureStillImageSettings", "qualityPrioritization", 0x1a481b358UL,
	  (IMP)quality_prioritization, &original_quality_prioritization, true },
	{ "BWGNRNode", "renderSampleBuffer:forInput:", 0x1a49ad3a8UL, (IMP)gnr_render, NULL, true },
};

static void
replace(const struct replacement *r)
{
	Class c = objc_getClass(r->class_name);
	Method m = c == Nil ? NULL : r->instance ? class_getInstanceMethod(c, sel_registerName(r->selector)) :
	    class_getClassMethod(c, sel_registerName(r->selector));
	IMP now = m != NULL ? method_getImplementation(m) : NULL;

	if (now == NULL || (uintptr_t)now - slide != r->expected) {
		say("%c[%s %s] is not 22H374's (%#lx): left alone", r->instance ? '-' : '+', r->class_name, r->selector,
		    now != NULL ? (unsigned long)((uintptr_t)now - slide) : 0UL);
		return;
	}
	if (r->original != NULL) {
		*r->original = now;
	}
	method_setImplementation(m, r->replacement);
}

__attribute__((constructor))
static void
capture_start(void)
{
	void *cmcapture = dlopen(CMCAPTURE, RTLD_NOW);   /* its initializers run first: the vendor's lock is made there */
	void *get_create = cmcapture != NULL ? dlsym(cmcapture, "FigCaptureGetCaptureDeviceCreateFunction") : NULL;
	Class vendor_class = objc_getClass("BWFigCaptureDeviceVendor");
	SEL shared = sel_registerName("sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:");
	id vendor;

	if (get_create == NULL || vendor_class == Nil || !class_getClassMethod(vendor_class, shared)) {
		say("CMCapture is not iOS 18's (no FigCaptureGetCaptureDeviceCreateFunction or no "
		    "sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:): no camera");
		return;
	}
	slide = (uintptr_t)get_create - GET_CREATE;
	for (size_t i = 0; i < sizeof(replacements) / sizeof(replacements[0]); i++) {
		replace(&replacements[i]);
	}
	(void)redwood_h264_register();
	vendor = ((id (*)(Class, SEL, void *))objc_msgSend)(vendor_class, shared, (void *)mapple_capture_device_create);
	Ivar iv = class_getInstanceVariable(vendor_class, "_defaultDeviceCreateFunction");
	void *create = vendor != nil && iv != NULL ? *(void **)((char *)(void *)vendor + ivar_getOffset(iv)) : NULL;
	say("the capture device vendor %s", create == (void *)mapple_capture_device_create ? "has our device" :
	    vendor == nil ? "WAS NOT MADE" : "WAS MADE BEFORE US, WITHOUT OUR DEVICE");
}
