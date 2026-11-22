/*
 * capture.c on the Mac, against stand-ins for CMCapture's classes: the shared vendor made with our device's create
 * function, the H.264 encoder registered, and a method replaced only where it is still 22H374's code (here: the
 * portrait prewarm placed at its 22H374 address by the cache's slide; the others are not, so they stay).
 *   clang -fobjc-arc -framework Foundation camera/capture_test.m camera/capture.c -o capture_test && ./capture_test
 */
#import <Foundation/Foundation.h>
#include <CoreMedia/CoreMedia.h>
#include <assert.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static char said[4096];
static int registered, prewarmed;

void redwood_camera_say(const char *format, ...);
void
redwood_camera_say(const char *format, ...)
{
	va_list ap;
	size_t n = strlen(said);

	va_start(ap, format);
	vsnprintf(said + n, sizeof(said) - n, format, ap);
	va_end(ap);
	strlcat(said, "\n", sizeof(said));
}

OSStatus mapple_capture_device_create(CFAllocatorRef allocator, CFDictionaryRef options, void **out);
OSStatus
mapple_capture_device_create(CFAllocatorRef allocator, CFDictionaryRef options, void **out)
{
	(void)allocator, (void)options, (void)out;
	return 0;
}

bool redwood_h264_register(void);
bool
redwood_h264_register(void)
{
	registered++;
	return true;
}

@interface BWFigCaptureDeviceVendor : NSObject {
@public
	void *_defaultDeviceCreateFunction;
}
@end
@implementation BWFigCaptureDeviceVendor
+ (id)sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:(void *)create
{
	static BWFigCaptureDeviceVendor *shared;

	if (shared == nil) {
		shared = [BWFigCaptureDeviceVendor new];
		shared->_defaultDeviceCreateFunction = create;
	}
	return shared;
}
@end

@interface BWCoreImageFilterRenderer : NSObject
@end
@implementation BWCoreImageFilterRenderer
+ (void)prewarmPortraitFilterVersion:(int)version semanticStyleFilters:(BOOL)styles
{
	(void)version, (void)styles;
	prewarmed++;
}
@end

@interface FigVideoCaptureConnectionConfiguration : NSObject
@end
@implementation FigVideoCaptureConnectionConfiguration
- (int)videoStabilizationMethod
{
	return 2;
}
@end

/* capture.c's dlopen and dlsym resolve to these in this executable: the slide puts the prewarm at 22H374's address */
void *
dlopen(const char *path, int mode)
{
	(void)mode;
	return strstr(path, "CMCapture") != NULL ? (void *)1 : NULL;
}

void *
dlsym(void *handle, const char *name)
{
	IMP prewarm = method_getImplementation(class_getClassMethod(objc_getClass("BWCoreImageFilterRenderer"),
	    sel_registerName("prewarmPortraitFilterVersion:semanticStyleFilters:")));

	(void)handle;
	return strcmp(name, "FigCaptureGetCaptureDeviceCreateFunction") == 0 ?
	       (void *)((uintptr_t)prewarm - 0x1a4a7fdb0UL + 0x1a47b03e8UL) : NULL;
}

int
main(void)
{
	/* capture.c's constructor ran before main */
	BWFigCaptureDeviceVendor *v = [BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:NULL];

	assert(v->_defaultDeviceCreateFunction == (void *)mapple_capture_device_create);
	assert(strstr(said, "the capture device vendor has our device") != NULL);
	assert(registered == 1);
	[BWCoreImageFilterRenderer prewarmPortraitFilterVersion:1 semanticStyleFilters:NO];
	assert(prewarmed == 0);
	assert([[FigVideoCaptureConnectionConfiguration new] videoStabilizationMethod] == 2);
	assert(strstr(said, "-[FigVideoCaptureConnectionConfiguration videoStabilizationMethod] is not 22H374's") != NULL);
	assert(strstr(said, "-[BWGNRNode renderSampleBuffer:forInput:] is not 22H374's (0)") != NULL);
	printf("capture_test: ok\n");
	return 0;
}
