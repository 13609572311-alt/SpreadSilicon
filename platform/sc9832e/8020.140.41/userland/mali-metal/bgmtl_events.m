// SPDX-License-Identifier: MIT
#import "bgmtl_events.h"
#import <IOSurface/IOSurfaceRef.h>
#include <time.h>
#include <errno.h>
#include <string.h>
#include <dispatch/dispatch.h>

struct __attribute__((aligned(8))) BGEventTimeline {
   uint64_t signature;
   uint64_t value;
};
static const uint64_t BGEventSignature = UINT64_C(0x42474556454e5401);

@interface BGMTLEvent : NSObject <MTLEvent> {
 @protected
   id _device;
   NSString *_label;
   IOSurfaceRef _surface;
   struct BGEventTimeline _localTimeline;
   struct BGEventTimeline *_timeline;
}
- (instancetype)initWithDevice:(id)device surface:(IOSurfaceRef)surface;
- (uint64_t)bgValue;
- (void)bgSignal:(uint64_t)value;
@end

@interface BGMTLSharedEvent : BGMTLEvent <MTLSharedEvent>
@end

@interface BGMTLSharedEventHandle : MTLSharedEventHandle {
   IOSurfaceRef _surface;
   NSString *_eventLabel;
}
- (instancetype)initWithSurface:(IOSurfaceRef)surface label:(NSString *)label;
- (IOSurfaceRef)bgSurface;
@end

@implementation BGMTLSharedEventHandle
+ (BOOL)supportsSecureCoding { return YES; }
- (Class)classForCoder { return [BGMTLSharedEventHandle class]; }
- (Class)classForKeyedArchiver { return [BGMTLSharedEventHandle class]; }
- (instancetype)initWithSurface:(IOSurfaceRef)surface label:(NSString *)label
{
   self = [super init];
   if (!self) return nil;
   _surface = (IOSurfaceRef)CFRetain(surface);
   _eventLabel = [label copy];
   return self;
}
- (instancetype)initWithCoder:(NSCoder *)coder
{
   Class surfaceClass = NSClassFromString(@"IOSurface");
   id surface = surfaceClass ? [coder decodeObjectOfClass:surfaceClass forKey:@"surface"] : nil;
   NSString *label = [coder decodeObjectOfClass:[NSString class] forKey:@"label"];
   if (!surface || IOSurfaceGetAllocSize((IOSurfaceRef)surface) < sizeof(struct BGEventTimeline)) {
      [self release];
      return nil;
   }
   return [self initWithSurface:(IOSurfaceRef)surface label:label];
}
- (void)encodeWithCoder:(NSCoder *)coder
{
   // IOSurface's secure coder transfers the underlying memory right through XPC.
   [coder encodeObject:(id)_surface forKey:@"surface"];
   [coder encodeObject:_eventLabel forKey:@"label"];
}
- (NSString *)label { return _eventLabel; }
- (IOSurfaceRef)bgSurface { return _surface; }
- (void)dealloc
{
   if (_surface) CFRelease(_surface);
   [_eventLabel release];
   [super dealloc];
}
@end

@implementation BGMTLEvent
- (instancetype)initWithDevice:(id)device surface:(IOSurfaceRef)surface
{
   self = [super init];
   if (!self) return nil;
   if (surface) {
      void *bytes = IOSurfaceGetBaseAddress(surface);
      if (!bytes || ((uintptr_t)bytes & 7) || IOSurfaceGetAllocSize(surface) < sizeof(*_timeline) ||
          __atomic_load_n(&((struct BGEventTimeline *)bytes)->signature, __ATOMIC_ACQUIRE) != BGEventSignature) {
         [self release];
         return nil;
      }
      _surface = (IOSurfaceRef)CFRetain(surface);
      _timeline = bytes;
   } else {
      _device = [device retain];
      _localTimeline.signature = BGEventSignature;
      _timeline = &_localTimeline;
   }
   return self;
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { @synchronized(self) { return [[_label retain] autorelease]; } }
- (void)setLabel:(NSString *)label
{
   NSString *copy = [label copy];
   @synchronized(self) { [_label release]; _label = copy; }
}
- (uint64_t)bgValue { return __atomic_load_n(&_timeline->value, __ATOMIC_ACQUIRE); }
- (void)bgSignal:(uint64_t)value
{
   uint64_t previous = [self bgValue];
   while (previous < value && !__atomic_compare_exchange_n(&_timeline->value, &previous, value,
           false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {}
}
- (void)dealloc
{
   if (_surface) CFRelease(_surface);
   [_device release];
   [_label release];
   [super dealloc];
}
@end

@implementation BGMTLSharedEvent
- (uint64_t)signaledValue { return [self bgValue]; }
- (void)setSignaledValue:(uint64_t)value { [self bgSignal:value]; }
- (MTLSharedEventHandle *)newSharedEventHandle
{
   return [[BGMTLSharedEventHandle alloc] initWithSurface:_surface label:self.label];
}
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value
                 block:(MTLSharedEventNotificationBlock)block
{
   if (!listener || !block) {
      [NSException raise:NSInvalidArgumentException format:@"An event notification requires a listener and block"];
   }
   dispatch_queue_t queue = listener.dispatchQueue;
   if ([self bgValue] >= value) {
      dispatch_async(queue, ^{ block(self, [self bgValue]); });
      return;
   }
   dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
   if (!timer) { [NSException raise:NSMallocException format:@"Could not create the event notification source"]; }
   dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, NSEC_PER_MSEC, NSEC_PER_MSEC / 4);
   __block BOOL delivered = NO;
   dispatch_source_set_event_handler(timer, ^{
      uint64_t observed = [self bgValue];
      if (!delivered && observed >= value) {
         delivered = YES;
         dispatch_source_cancel(timer);
         block(self, observed);
      }
   });
   dispatch_source_set_cancel_handler(timer, ^{ dispatch_release(timer); });
   dispatch_resume(timer);
}
@end

static id BGMTLNewEvent(id device, BOOL shared, MTLSharedEventHandle *handle)
{
   if (!shared) return [[BGMTLEvent alloc] initWithDevice:device surface:NULL];
   IOSurfaceRef surface = NULL;
   if (handle) {
      if (![handle isKindOfClass:[BGMTLSharedEventHandle class]]) return nil;
      surface = (IOSurfaceRef)CFRetain([(BGMTLSharedEventHandle *)handle bgSurface]);
   } else {
      NSDictionary *properties = @{(id)kIOSurfaceAllocSize : @(sizeof(struct BGEventTimeline))};
      surface = IOSurfaceCreate((CFDictionaryRef)properties);
      if (!surface) return nil;
      struct BGEventTimeline *timeline = IOSurfaceGetBaseAddress(surface);
      if (!timeline || ((uintptr_t)timeline & 7)) { CFRelease(surface); return nil; }
      __atomic_store_n(&timeline->value, 0, __ATOMIC_RELAXED);
      __atomic_store_n(&timeline->signature, BGEventSignature, __ATOMIC_RELEASE);
   }
   BGMTLSharedEvent *event = [[BGMTLSharedEvent alloc] initWithDevice:nil surface:surface];
   if (handle) event.label = handle.label;
   CFRelease(surface);
   return event;
}

static BOOL BGMTLEventCompatible(id event, id device)
{
   return [event isKindOfClass:[BGMTLEvent class]] && (![event device] || [event device] == device);
}

static void BGMTLEventSignal(id event, uint64_t value)
{
   [(BGMTLEvent *)event bgSignal:value];
}

static void BGMTLEventWait(id event, uint64_t value)
{
   struct timespec interval = {.tv_nsec = NSEC_PER_MSEC};
   while ([(BGMTLEvent *)event bgValue] < value) {
      if (nanosleep(&interval, NULL) && errno != EINTR) {
         [NSException raise:NSInternalInconsistencyException format:@"The event timeline wait failed: %s", strerror(errno)];
      }
   }
}
