/*
 * mapple-nanoregistry: the paired-watch registry nanoregistryd keeps on an iPhone, which an iPadOS root lacks
 * (root-tweaks.py gives this daemon its names). Presented as an iPhone, donotdisturbd asks for the registry while it
 * starts and waits for it with no timeout, and everything that asks donotdisturbd (PosterBoard) waits behind it.
 * The answer is always "no paired watch": an empty device collection, and no change since any token. Nothing else
 * is answered; every request is logged on stderr with its caller, so others who ask show up.
 * NanoRegistry's protocol and classes are looked up at run time. Started by launchd on the first request.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>

int proc_name(int pid, void *buffer, uint32_t buffersize);     /* libproc, not in the iOS SDK */

#define NANOREGISTRY "/System/Library/PrivateFrameworks/NanoRegistry.framework/NanoRegistry"
#define TOKEN 1ULL
/* its state is the registry's update counter; a client whose last token differs fetches the registry again */
#define DEVICES_COUNTER "com.apple.nanoregistry.NRDevicesUpdateCounterNotifyNotification"

static void
say(NSString *line)
{
	fprintf(stderr, "nanoregistry: %s\n", line.UTF8String);
}

static NSString *
caller(void)
{
	NSXPCConnection *c = [NSXPCConnection currentConnection];
	char name[64] = "?";
	if (c != nil) {
		proc_name(c.processIdentifier, name, sizeof(name));
	}
	return [NSString stringWithFormat:@"%s[%d]", name, c != nil ? c.processIdentifier : -1];
}

/* Answers what the protocol declares through forwarding, so one object serves each service's protocol. */
@interface MNRService : NSObject <NSXPCListenerDelegate>
@property (nonatomic) Protocol *protocol;
@property (nonatomic, copy) NSString *name;
@end

@implementation MNRService

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
	char name[64] = "?";
	proc_name(connection.processIdentifier, name, sizeof(name));
	say([NSString stringWithFormat:@"%@: connection from %s[%d]", self.name, name, connection.processIdentifier]);
	connection.exportedInterface = [NSXPCInterface interfaceWithProtocol:self.protocol];
	connection.exportedObject = self;
	[connection resume];
	return YES;
}

- (struct objc_method_description)method:(SEL)sel
{
	return protocol_getMethodDescription(self.protocol, sel, YES, YES);
}

- (BOOL)respondsToSelector:(SEL)sel
{
	return [self method:sel].name != NULL || [super respondsToSelector:sel];
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
	struct objc_method_description m = [self method:sel];
	return m.types != NULL ? [NSMethodSignature signatureWithObjCTypes:m.types] : [super methodSignatureForSelector:sel];
}

- (void)forwardInvocation:(NSInvocation *)inv
{
	SEL sel = inv.selector;
	__unsafe_unretained id block = nil;

	if (sel == NSSelectorFromString(@"xpcGetDeviceCollectionWithBlock:")) {
		/* (collection, secure properties, token, the caller holds the entitlement) */
		[inv getArgument:&block atIndex:2];
		id collection = [NSClassFromString(@"NRMutableDeviceCollection") new];
		id secure = [NSClassFromString(@"NRSecureDevicePropertyStore") new];
		((void (^)(id, id, unsigned long long, BOOL))block)(collection, secure, TOKEN, YES);
		say([NSString stringWithFormat:@"%@ asked %@ answered: no devices", caller(), NSStringFromSelector(sel)]);
	} else if (sel == NSSelectorFromString(@"xpcGetDiffSinceTokenValue:getSecureProperties:withBlock:")) {
		/* (diff, secure properties, the caller holds the entitlement, token): nothing changed */
		[inv getArgument:&block atIndex:4];
		((void (^)(id, NSDictionary *, BOOL, unsigned long long))block)(nil, @{}, YES, TOKEN);
		say([NSString stringWithFormat:@"%@ asked %@ answered: no change", caller(), NSStringFromSelector(sel)]);
	} else if (sel == NSSelectorFromString(@"xpcLongForInternalPreference:withBlock:")) {
		/* (the preference is set, its value): none set. Unanswered, callservicesd's RegistryCrux.refresh waits for good
		 * and every incoming call's report behind it */
		[inv getArgument:&block atIndex:3];
		((void (^)(BOOL, long long))block)(NO, 0);
		say([NSString stringWithFormat:@"%@ asked %@ answered: not set", caller(), NSStringFromSelector(sel)]);
	} else {
		say([NSString stringWithFormat:@"%@ asked %@ not answered", caller(), NSStringFromSelector(sel)]);
	}
}

@end

static NSXPCListener *
serve(NSString *service, const char *protocol)
{
	Protocol *p = objc_getProtocol(protocol);
	if (p == nil) {
		say([NSString stringWithFormat:@"%s: no such protocol, %@ not served", protocol, service]);
		return nil;
	}
	MNRService *s = [MNRService new];
	s.protocol = p;
	s.name = service;
	/* in the runtime, not in the iOS SDK's headers */
	typedef id (*init_service)(id __attribute__((ns_consumed)), SEL, NSString *) __attribute__((ns_returns_retained));
	NSXPCListener *l = ((init_service)objc_msgSend)([NSXPCListener alloc], NSSelectorFromString(@"initWithMachServiceName:"),
	    service);
	l.delegate = s;
	[l resume];
	objc_setAssociatedObject(l, "service", s, OBJC_ASSOCIATION_RETAIN);
	return l;
}

int
main(void)
{
	@autoreleasepool {
		if (dlopen(NANOREGISTRY, RTLD_NOW) == NULL) {
			say([NSString stringWithFormat:@"%s", dlerror()]);
			return 1;
		}
		NSMutableArray *listeners = [NSMutableArray array];
		NSXPCListener *l;
		if ((l = serve(@"com.apple.nano.nanoregistry.paireddeviceregistry", "NRPairedDeviceRegistryXPCDaemonDelegate")) != nil) {
			[listeners addObject:l];
		}
		if ((l = serve(@"com.apple.nanoregistry.versionrequest", "NRSystemVersionRequest")) != nil) {
			[listeners addObject:l];
		}
		if ((l = serve(@"com.apple.nanoregistry.termsacknowledgementregistry", "NRTermsAcknowledgementRegistry")) != nil) {
			[listeners addObject:l];
		}
		int counter;
		if (notify_register_check(DEVICES_COUNTER, &counter) != NOTIFY_STATUS_OK ||
		    notify_set_state(counter, TOKEN) != NOTIFY_STATUS_OK || notify_post(DEVICES_COUNTER) != NOTIFY_STATUS_OK) {
			say(@"the update counter's notify state not set: clients will keep fetching");
		}
		say([NSString stringWithFormat:@"up, %lu of 3 services", (unsigned long)listeners.count]);
		[[NSRunLoop mainRunLoop] run];
	}
	return 0;
}
