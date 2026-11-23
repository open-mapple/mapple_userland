// mstat log: the unified log of one process (OSLogStore of the whole system, as `log show` does)
#import <Foundation/Foundation.h>
#import <OSLog/OSLog.h>
#include <dlfcn.h>

// LoggingSupport's store and stream (private, loaded at run time): what `log show` reads. On iOS, OSLog's public
// store opens only the calling process's log.
@protocol MappleLogStore
+ (id)localStore;
- (void)prepareWithCompletionHandler:(void (^)(id source, NSError *error))handler;
@end
@protocol MappleLogStream
- (id)initWithSource:(id)source;
- (void)setFilterPredicate:(NSPredicate *)predicate;
- (void)setEventHandler:(void (^)(id event))handler;
- (void)setInvalidationHandler:(void (^)(unsigned long long reason, void *position))handler;
- (void)activateStreamFromDate:(NSDate *)from toDate:(NSDate *)to;
@end
@protocol MappleLogEvent
- (NSDate *)date;
- (NSString *)subsystem;
- (NSString *)category;
- (NSString *)composedMessage;
- (unsigned long long)logType;
@end

static const char *log_type(unsigned long long t)
{
    return t == 0x10 ? "error" : t == 0x11 ? "fault" : t == 0x01 ? "info" : t == 0x02 ? "debug" : "";
}

// -1: no LoggingSupport here; otherwise the command's result
static int log_support(const char *process, unsigned seconds)
{
    if (!dlopen("/System/Library/PrivateFrameworks/LoggingSupport.framework/LoggingSupport", RTLD_NOW))
        return -1;
    Class storeClass = NSClassFromString(@"OSLogEventStore"), streamClass = NSClassFromString(@"OSLogEventStream");
    if (!storeClass || !streamClass)
        return -1;
    id<MappleLogStore> store = [(id<MappleLogStore>)storeClass localStore];
    if (!store) {
        printf("log: no local log store\n");
        return 1;
    }
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    NSDateFormatter *f = [NSDateFormatter new];
    f.dateFormat = @"HH:mm:ss.SSS";
    __block unsigned n = 0;
    __block int rc = 0;
    static id<MappleLogStream> stream;      // kept: the store's queue still delivers to it after the wait ends
    [store prepareWithCompletionHandler:^(id source, NSError *error) {
        if (!source) {
            printf("log: the store did not open: %s\n", error.description.UTF8String ?: "no reason given");
            rc = 1;
            dispatch_semaphore_signal(done);
            return;
        }
        stream = [(id<MappleLogStream>)[streamClass alloc] initWithSource:source];
        [stream setFilterPredicate:[NSPredicate predicateWithFormat:@"process == %@", @(process)]];
        [stream setEventHandler:^(id event) {
            id<MappleLogEvent> e = event;
            printf("%s %s/%s %s%s%s\n", [f stringFromDate:e.date].UTF8String, (e.subsystem ?: @"").UTF8String,
                   (e.category ?: @"").UTF8String, log_type(e.logType), *log_type(e.logType) ? ": " : "",
                   (e.composedMessage ?: @"").UTF8String);
            n++;
        }];
        [stream setInvalidationHandler:^(unsigned long long reason, void *position) {   // the reason, not the stream, first
            dispatch_semaphore_signal(done);
        }];
        [stream activateStreamFromDate:[NSDate dateWithTimeIntervalSinceNow:-(double)seconds] toDate:[NSDate date]];
    }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds + 120) * NSEC_PER_SEC))) {
        printf("log: the store gave no end within %u s\n", seconds + 120);
        rc = 1;
    }
    if (!rc)
        printf("log: %u entries of %s in the last %u s\n", n, process, seconds);
    fflush(stdout);
    return rc;
}

int mstat_log(const char *process, unsigned seconds)
{
    @autoreleasepool {
        int rc = log_support(process, seconds);
        if (rc >= 0)
            return rc;
        NSError *__autoreleasing e = nil;
        // +localStoreAndReturnError: is marked macOS only in the SDK; the class answers it on iOS too
        OSLogStore *store = nil;
        SEL sel = NSSelectorFromString(@"localStoreAndReturnError:");
        if ([OSLogStore respondsToSelector:sel]) {
            NSMethodSignature *sig = [OSLogStore methodSignatureForSelector:sel];
            NSInvocation *inv = [NSInvocation invocationWithMethodSignature:sig];
            inv.selector = sel;
            inv.target = [OSLogStore class];
            NSError *__autoreleasing *ep = &e;
            [inv setArgument:&ep atIndex:2];
            [inv invoke];
            __unsafe_unretained OSLogStore *s = nil;
            [inv getReturnValue:&s];
            store = s;
        }
        if (!store)   // iOS: the scope store (scope 0, the system, is marked macOS only too)
            store = [OSLogStore storeWithScope:(OSLogStoreScope)0 error:&e];
        if (!store) {
            printf("log: no system log store (%s)\n", e.description.UTF8String ?: "localStoreAndReturnError: missing");
            return 1;
        }
        OSLogPosition *from = [store positionWithDate:[NSDate dateWithTimeIntervalSinceNow:-(double)seconds]];
        NSPredicate *p = [NSPredicate predicateWithFormat:@"process == %@", @(process)];
        OSLogEnumerator *en = [store entriesEnumeratorWithOptions:0 position:from predicate:p error:&e];
        if (!en) { printf("log: %s\n", e.description.UTF8String); return 1; }
        NSDateFormatter *f = [NSDateFormatter new];
        f.dateFormat = @"HH:mm:ss.SSS";
        unsigned n = 0;
        for (OSLogEntry *entry in en) {
            NSString *sub = @"", *cat = @"";
            if ([entry isKindOfClass:[OSLogEntryLog class]]) {
                sub = ((OSLogEntryLog *)entry).subsystem ?: @"";
                cat = ((OSLogEntryLog *)entry).category ?: @"";
            }
            printf("%s %s/%s %s\n", [f stringFromDate:entry.date].UTF8String, sub.UTF8String, cat.UTF8String,
                   entry.composedMessage.UTF8String);
            n++;
        }
        printf("log: %u entries of %s in the last %u s\n", n, process, seconds);
        return 0;
    }
}
