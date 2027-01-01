// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#include <libkern/OSByteOrder.h>
#include <os/lock.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <Block.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <time.h>
#import <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "air_metal.h"
#include "bgmtl_events.h"
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/vm_page_size.h>

static NSUInteger
bgMemoryPageSize(void)
{
   return (NSUInteger)(vm_kernel_page_size < vm_page_size ? vm_kernel_page_size : vm_page_size);
}

extern CFStringRef const kIOSurfaceCreationProperties;
extern NSString *const kMetalRegistryID;

@interface MTLSharedTextureHandle (BGIOSurface)
- (instancetype)initWithIOSurface:(IOSurfaceRef)surface label:(NSString *)label;
@end

@interface MTLTextureDescriptor (BGRotation)
- (NSUInteger)rotation;
- (BOOL)framebufferOnly;
@end

extern kern_return_t IORegistryEntryGetRegistryEntryID(mach_port_t entry, uint64_t *identifier);

struct MTLTargetDeviceArch {
   uint64_t architecture;
   uint32_t version;
   const char *name;
};

@interface _MTLDevice : NSObject
- (instancetype)init;
- (const struct MTLTargetDeviceArch *)targetDeviceInfo;
- (id)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError **)error;
- (id)newRenderPipelineDescriptorWithSerializedData:(dispatch_data_t)data deserializationContext:(id)context;
- (id)newComputePipelineDescriptorWithSerializedData:(dispatch_data_t)data deserializationContext:(id)context;
@end
@interface _MTLObjectWithLabel : NSObject
- (instancetype)init;
- (NSString *)label;
@end
@interface _MTLResource : _MTLObjectWithLabel
@end
@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor;
- (dispatch_queue_t)completionQueue;
@end
@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id)queue retainedReferences:(BOOL)retained synchronousDebugMode:(BOOL)synchronous;
- (void)signalCommandBufferAvailable;
@end
@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id)commandBuffer;
- (void)endEncoding;
@end
@interface _MTLComputePipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end
@interface _MTLRenderPipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end
@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id)device samplerDescriptor:(id)descriptor;
@end
@interface _MTLDepthStencilState : NSObject
- (instancetype)initWithDevice:(id)device depthStencilDescriptor:(id)descriptor;
@end

static void bg_log_error(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void
bg_log_error(const char *format, ...)
{
   char message[1024];
   va_list args;
   va_start(args, format);
   vsnprintf(message, sizeof(message), format, args);
   va_end(args);
   os_log_error(OS_LOG_DEFAULT, "MaliMetal: %{public}s", message);
}

static void
bgPipelineFailure(const char *operation, NSString *name, NSError *error)
{
   const char *target = name.UTF8String ?: "(unnamed)";
   const char *reason = error.localizedDescription.UTF8String ?: "no error detail";
   os_log_error(OS_LOG_DEFAULT, "MaliMetal: %{public}s %{public}s: %{public}s",
                operation, target, reason);
}

// QuartzCore shares one Gallium context across concurrent submissions.
static pthread_mutex_t bg_ctx_mutex;
static void
bg_ctx_init(void)
{
   pthread_mutexattr_t a;
   pthread_mutexattr_init(&a);
   pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
   pthread_mutex_init(&bg_ctx_mutex, &a);
   pthread_mutexattr_destroy(&a);
}
static void bg_lock(void) { static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, bg_ctx_init); pthread_mutex_lock(&bg_ctx_mutex); }
static void bg_unlock(void) { pthread_mutex_unlock(&bg_ctx_mutex); }

static void bg_replace_object(id *slot, id object)
{
   id retained = [object retain];
   [*slot release];
   *slot = retained;
}

#define BG_MAX_BINDINGS 31

__attribute__((weak)) void bgmtl_note_failure(const char *why) { (void)why; }   // overridden by the injection dylib
__attribute__((weak)) void bgmtl_note_unimplemented(const char *sel) { (void)sel; }
__attribute__((weak)) void bgmtl_note_completed(void) {}   // a command buffer finished without error (the injection's dead-man reset)
__attribute__((weak)) void bgmtl_note_committed(void) {}   // a command buffer was committed (starts the injection's dead-man clock)

@class BGMTLDevice;
@class BGMTLComputePipeline;
@class BGMTLRenderPipeline;

enum { BG_WORK_DISPATCH, BG_WORK_COPY, BG_WORK_FILL, BG_WORK_DRAW, BG_WORK_TEXCOPY, BG_WORK_BUF2TEX, BG_WORK_TEX2BUF, BG_WORK_CLEAR, BG_WORK_MIPMAPS, BG_WORK_EVENT_SIGNAL, BG_WORK_EVENT_WAIT, BG_WORK_RESOLVE, BG_WORK_BARRIER, BG_WORK_VISIBILITY_RESET, BG_WORK_ASPECT_COPY, BG_WORK_ROTATION_LOAD, BG_WORK_ROTATION_STORE, BG_WORK_TEXTURE_STORE };
#define BG_MAX_TEX RWA_MAX_TEXTURE_BINDINGS
@interface BGWork : NSObject {
 @public
   int kind;
   BGMTLComputePipeline *pipeline;
   id buffers[BG_MAX_BINDINGS];
   NSUInteger offsets[BG_MAX_BINDINGS];
   unsigned count;
   unsigned groups[3], group_size[3], shared_lengths[31];
   id indirect_buffer;
   NSUInteger indirect_offset;
   id src, dst;                    // blit
   NSUInteger src_off, dst_off, size;
   uint8_t fill;
   uint64_t event_value;
   id textures[BG_MAX_TEX];
   id samplers[BG_MAX_TEX];
   unsigned texture_count, sampler_count;
   id render;                      // BGMTLRenderPipeline
   id vbuffers[BG_MAX_BINDINGS];   // vertex stage buffers (streams and arguments share Metal's one table)
   NSUInteger voffsets[BG_MAX_BINDINGS];
   unsigned vcount;
   id vertex_textures[BG_MAX_TEX], vertex_samplers[BG_MAX_TEX];
   unsigned vertex_texture_count, vertex_sampler_count;
   float blend_color[4];
   id visibility_buffer;
   NSUInteger visibility_offset, visibility_mode;
   id color[8];
   unsigned color_count;
   BOOL clear;
   float clear_color[4];
   NSUInteger primitive, vstart, vcount_verts;
   unsigned primitive_restart_mode, primitive_restart_index;
   NSUInteger instances, base_instance;
   id index_buffer;
   NSUInteger index_type, index_offset;
   NSInteger base_vertex;
   id depth, depth_state;          // depth/stencil attachment texture and state object
   BOOL clear_depth_set, clear_stencil_set;
   float clear_depth;
   unsigned clear_stencil, stencil_ref[2];
   BOOL have_range;
   float depth_range[2];
   BOOL have_viewport;
   double viewport[4];
   struct rwa_raster_state raster;
   BOOL have_scissor;
   unsigned scissor[4];
   unsigned clear_mask;            // BG_WORK_CLEAR: bit i = colour attachment i is MTLLoadActionClear to clear_vals[i]
   float clear_vals[8][4];
   NSUInteger t_sslice, t_slevel, t_dslice, t_dlevel, t_sorg[3], t_dorg[3], t_size[3], t_bpr, t_bpi;
}
@end
// Protocol signatures preserve argument decoding for explicit unsupported-selector errors.
static NSMethodSignature *
bg_proto_signature(SEL sel)
{
   unsigned n = 0;
   Protocol *__unsafe_unretained *all = objc_copyProtocolList(&n);
   NSMethodSignature *sig = nil;
   for (unsigned i = 0; i < n && !sig; i++) {
      if (strncmp(protocol_getName(all[i]), "MTL", 3) != 0) continue;
      for (int req = 0; req < 2 && !sig; req++) {
         struct objc_method_description d = protocol_getMethodDescription(all[i], sel, req, YES);
         if (d.name && d.types) sig = [NSMethodSignature signatureWithObjCTypes:d.types];
      }
   }
   free(all);
   return sig;
}

static NSMethodSignature *
bg_fwd_sig(id self, SEL _cmd, SEL sel)
{
   (void)_cmd;
   Method m = class_getInstanceMethod(object_getClass(self), sel);     // implemented somewhere up the chain
   if (m) return [NSMethodSignature signatureWithObjCTypes:method_getTypeEncoding(m)];
   return bg_proto_signature(sel);   // the base classes' own -methodSignatureForSelector: is not asked: it may throw
}

static void
bg_fwd_inv(id self, SEL _cmd, NSInvocation *inv)
{
   (void)_cmd;
   bgmtl_note_unimplemented(sel_getName([inv selector]));
   [self doesNotRecognizeSelector:[inv selector]];
}

static void
bg_install_fallback(Class c)
{
   class_addMethod(c, @selector(methodSignatureForSelector:), (IMP)bg_fwd_sig, "@@::");
   class_addMethod(c, @selector(forwardInvocation:), (IMP)bg_fwd_inv, "v@:@");
}

@implementation BGWork
- (void)dealloc
{
   [pipeline release];
   [indirect_buffer release];
   [visibility_buffer release];
   for (unsigned i = 0; i < BG_MAX_BINDINGS; i++) [buffers[i] release];
   [src release]; [dst release]; [render release]; [index_buffer release]; [depth release]; [depth_state release];
   for (unsigned i = 0; i < BG_MAX_TEX; i++) { [textures[i] release]; [samplers[i] release]; }
   for (unsigned i = 0; i < BG_MAX_BINDINGS; i++) [vbuffers[i] release];
   for (unsigned i = 0; i < BG_MAX_TEX; i++) { [vertex_textures[i] release]; [vertex_samplers[i] release]; }
   for (unsigned i = 0; i < 8; i++) [color[i] release];
   [super dealloc];
}
@end

@interface BGMTLDevice : _MTLDevice {
   struct rwa_device *_rwa;
   struct MTLTargetDeviceArch _targetDeviceInfo;
   uint64_t _registry_id;
   char _why[512];
   BOOL _assertions;
}
- (struct rwa_device *)rwa;
- (id)bgNewInlineBufferWithBytes:(const void *)bytes length:(NSUInteger)length;
- (NSString *)bgWhy;
- (id)bgFail:(NSError **)error with:(NSString *)reason;
@end

@interface BGMTLResource : _MTLResource {
   dispatch_group_t _gpuUses;
}
- (void)bgBeginGPUUse;
- (void)bgEndGPUUse;
@end

@implementation BGMTLResource
- (instancetype)init
{
   self = [super init];
   if (self) _gpuUses = dispatch_group_create();
   return self;
}
- (void)dealloc { if (_gpuUses) dispatch_release(_gpuUses); [super dealloc]; }
- (void)bgBeginGPUUse { dispatch_group_enter(_gpuUses); }
- (void)bgEndGPUUse { dispatch_group_leave(_gpuUses); }
- (BOOL)isComplete { return dispatch_group_wait(_gpuUses, DISPATCH_TIME_NOW) == 0; }
- (void)waitUntilComplete { dispatch_group_wait(_gpuUses, DISPATCH_TIME_FOREVER); }
@end

@interface BGMTLBuffer : BGMTLResource {
   BGMTLDevice *_owner;
   struct rwa_buffer *_buf;
   void *_contents;
   NSUInteger _length;
   NSUInteger _options;
   void (^_deallocator)(void *, NSUInteger);
   CFTypeRef _surface;
}
- (instancetype)initWithBGDevice:(BGMTLDevice *)device length:(NSUInteger)length options:(NSUInteger)options;
- (instancetype)initWithBGDevice:(BGMTLDevice *)device bytesNoCopy:(void *)p length:(NSUInteger)length options:(NSUInteger)options deallocator:(void (^)(void *, NSUInteger))dealloc;
- (void)retainIOSurface:(IOSurfaceRef)surface;
- (struct rwa_buffer *)rwaBuffer;
- (id)device;
- (NSUInteger)length;
- (void *)contents;
- (void *)bgContents;
@end

static void
bgValidateIndirectBuffer(BGMTLBuffer *buffer, id device, NSUInteger offset, NSUInteger size)
{
   if (![buffer isKindOfClass:[BGMTLBuffer class]] || [buffer device] != device ||
       offset % sizeof(uint32_t) || offset > [buffer length] || size > [buffer length] - offset)
      [NSException raise:NSInvalidArgumentException format:@"Invalid indirect argument buffer or offset"];
}

@interface BGMTLComputePipeline : _MTLComputePipelineState {
 @public
   BGMTLDevice *_owner;
   struct rwa_compute *_compute;
   struct rwa_compute_info _info;
}
@end

@interface BGMTLCommandQueue : _MTLCommandQueue {
   BGMTLDevice *_owner;
   dispatch_queue_t _submissionQueue;
   dispatch_queue_t _completionQueue;
}
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(id)descriptor;
- (dispatch_queue_t)bgSubmissionQueue;
@end

@interface BGMTLCommandBuffer : _MTLCommandBuffer {
   BGMTLCommandQueue *_queue;
   NSMutableArray *_work;
   NSError *_error;
   _Atomic(NSInteger) _status;
   BOOL _scheduledDelivered, _completedDelivered;
   NSMutableArray *_completed, *_scheduled, *_presents;   // handlers; drawables to present once the work has completed
   NSMutableSet *_residency;
   dispatch_group_t _done;                                 // left when the completion (fence) has run: waitUntilCompleted
   dispatch_group_t _submitted;
   CFTimeInterval _gpuStartTime, _gpuEndTime;
}
- (instancetype)initWithBGQueue:(BGMTLCommandQueue *)queue;
- (void)bgRecord:(BGWork *)work;
- (void)bgUseResource:(id)resource;
- (void)bgExecute;
- (void)bgCompleteWithFence:(struct rwa_fence *)fence;
@end

@interface BGMTLComputeEncoder : _MTLCommandEncoder {
   BGMTLCommandBuffer *_cb;
   BGMTLComputePipeline *_pipeline;
   id _buffers[BG_MAX_BINDINGS];
   NSUInteger _offsets[BG_MAX_BINDINGS];
   NSMutableArray *_scratch;       // setBytes copies, kept alive until commit
   unsigned _highest;
   unsigned _sharedLengths[31];
   id _textures[BG_MAX_TEX], _samplers[BG_MAX_TEX];
   unsigned _thigh, _shigh;
}
- (instancetype)initWithBGCommandBuffer:(BGMTLCommandBuffer *)cb;
@end

@interface BGMTLBlitEncoder : _MTLCommandEncoder {
   BGMTLCommandBuffer *_cb;
}
- (instancetype)initWithBGCommandBuffer:(BGMTLCommandBuffer *)cb;
@end

@interface BGMTLTexture : BGMTLResource {
   BGMTLDevice *_owner;
   struct rwa_texture *_tex;
   struct rwa_texture *_physicalTexture;
   struct rwa_texture_shape _shape;
   NSUInteger _rotation;
   BOOL _framebufferOnly;
   BGMTLTexture *_parent;
   NSUInteger _parentLevel, _parentSlice;
   CFTypeRef _surface;   // retained IOSurface, when the memory is one
   NSUInteger _plane;
   uint32_t _surfaceSeed;
   BOOL _surfaceSeedValid;
   BOOL _shareable;
   @public
   id _linSrc;           // newLinearTextureWithDescriptor: the buffer whose bytes this texture shows (retained)
   NSUInteger _linOff, _linBpr;
   const void *_ncBytes;
   NSUInteger _ncLength;
   NSUInteger _options;
   void (^_ncDealloc)(void *, NSUInteger);
}
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLTextureDescriptor *)d;
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLTextureDescriptor *)d
                         buffer:(BGMTLBuffer *)buffer offset:(NSUInteger)offset rowBytes:(NSUInteger)rowBytes;
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLTextureDescriptor *)d iosurface:(void *)surface plane:(NSUInteger)plane;
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLTextureDescriptor *)d iosurface:(void *)surface plane:(NSUInteger)plane memory:(void *)memory length:(NSUInteger)length;
- (struct rwa_texture *)rwaTexture;
- (struct rwa_texture *)rwaTextureSampled;   // also cleans the CPU cache of a surface another process wrote since
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)pixelFormat;
- (void *)iosurface;
- (NSUInteger)rotation;
- (int)bgRotateSurface:(BOOL)load reason:(char *)why size:(size_t)whySize;
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)stride fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level;
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)stride bytesPerImage:(NSUInteger)imageStride
     fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice;
- (instancetype)initWithParent:(BGMTLTexture *)parent format:(NSUInteger)format type:(NSUInteger)type levels:(NSRange)levels slices:(NSRange)slices;
- (instancetype)initWithParent:(BGMTLTexture *)parent format:(NSUInteger)format type:(NSUInteger)type levels:(NSRange)levels slices:(NSRange)slices compressed:(BOOL)compressed;
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
     withBytes:(const void *)bytes bytesPerRow:(NSUInteger)stride bytesPerImage:(NSUInteger)imageStride;
@end

@interface BGMTLSampler : _MTLSamplerState {
   BGMTLDevice *_owner;
   struct rwa_sampler *_smp;
   MTLSamplerDescriptor *_descriptor;
}
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLSamplerDescriptor *)d;
- (struct rwa_sampler *)rwaSampler;
- (id)bgSamplerWithLodMin:(float)minimum max:(float)maximum;
@end

@interface BGMTLDepthStencil : _MTLDepthStencilState {
   BGMTLDevice *_owner;
   struct rwa_depth_stencil *_ds;
   BOOL _readsDepth, _writesDepth, _readsStencil, _writesStencil;
}
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLDepthStencilDescriptor *)d;
- (struct rwa_depth_stencil *)rwaState;
- (BOOL)writesDepth;
- (BOOL)writesStencil;
@end

@interface BGMTLRenderPipeline : _MTLRenderPipelineState {
 @public
   BGMTLDevice *_owner;
   struct rwa_render *_render;
   struct rwa_render_info _info;
}
@end

@interface BGMTLRenderEncoder : _MTLCommandEncoder {
   BGMTLCommandBuffer *_cb;
   BGMTLRenderPipeline *_pipeline;
   id _vbuf[BG_MAX_BINDINGS], _fbuf[BG_MAX_BINDINGS];
   NSUInteger _voff[BG_MAX_BINDINGS], _foff[BG_MAX_BINDINGS];
   unsigned _vhigh, _fhigh;
   id _tex[BG_MAX_TEX], _smp[BG_MAX_TEX];
   unsigned _thigh, _shigh;
   id _vertexTextures[BG_MAX_TEX], _vertexSamplers[BG_MAX_TEX];
   unsigned _vertexTextureCount, _vertexSamplerCount;
   unsigned _primitiveRestartMode, _primitiveRestartIndex;
   float _blendColor[4];
   id _visibilityBuffer;
   NSUInteger _visibilityOffset, _visibilityMode;
   id _color[8], _resolve[8];
   NSUInteger _storeActions[8], _depthStoreAction, _stencilStoreAction;
   id _depthSource, _stencilSource;
   unsigned _ncolor;
   unsigned _clear_mask;           // colour attachments cleared at the start of the pass
   float _clear_vals[8][4];
   NSMutableArray *_scratch;
   id _depth, _depth_state;
   BOOL _clear_depth_pending, _clear_stencil_pending;
   float _clear_depth_v;
   unsigned _clear_stencil_v, _stencil_ref[2];
   BOOL _have_range;
   float _range[2];
   BOOL _have_viewport;
   double _viewport[4];
   struct rwa_raster_state _raster;
   BOOL _have_scissor;
   unsigned _scissor[4];
}
- (instancetype)initWithBGCommandBuffer:(BGMTLCommandBuffer *)cb descriptor:(MTLRenderPassDescriptor *)d;
@end

static void
ensure_protocol(Class cls, const char *proto)
{
   Protocol *p = objc_getProtocol(proto);
   if (!p) {
      bg_log_error("protocol %s is not in this process", proto);
      return;
   }
   if (!class_conformsToProtocol(cls, p) && !class_addProtocol(cls, p))
      bg_log_error("class_addProtocol(%s) refused for %s", proto, class_getName(cls));
}

#include "bgmtl_reflection.m"
#include "bgmtl_pipeline_library.m"

@implementation BGMTLDevice

+ (void)load
{
   // Metal's registration checks both public and private device protocols.
   ensure_protocol(self, "MTLDeviceSPI");
   ensure_protocol(self, "MTLDevice");
   // Class objects select this runtime's classes when multiple plugins coexist.
   Class fb[] = { [BGMTLCommandQueue class], [BGMTLCommandBuffer class], [BGMTLRenderEncoder class], [BGMTLComputeEncoder class],
                  [BGMTLBlitEncoder class], [BGMTLBuffer class], [BGMTLTexture class], [BGMTLRenderPipeline class],
                  [BGMTLComputePipeline class], [BGMTLSampler class], [BGMTLDepthStencil class] };
   for (unsigned i = 0; i < sizeof(fb) / sizeof(fb[0]); i++) {
      if (fb[i]) bg_install_fallback(fb[i]);
   }
}

- (instancetype)initWithAcceleratorPort:(uint32_t)port
{
   self = [super init];
   if (!self) return nil;
   if (port && IORegistryEntryGetRegistryEntryID(port, &_registry_id) != KERN_SUCCESS) {
      [self release];
      return nil;
   }
   _rwa = rwa_device_open(_why, sizeof(_why));
   if (!_rwa) { bg_log_error("Could not open GPU device: %s", _why); [self release]; return nil; }
   // Metal's generic target uses zero architecture/version and a device-specific cache name.
   _targetDeviceInfo.name = rwa_device_name(_rwa);
   return self;
}

- (void)dealloc
{
   bg_lock();
   if (_rwa) rwa_device_close(_rwa);
   bg_unlock();
   [super dealloc];
}

- (struct rwa_device *)rwa { return _rwa; }
- (const struct MTLTargetDeviceArch *)targetDeviceInfo { return &_targetDeviceInfo; }

- (NSString *)bgWhy { return [NSString stringWithUTF8String:_why]; }
- (id)bgFail:(NSError **)error with:(NSString *)reason
{
   bg_log_error("refusing: %s", [reason UTF8String]);
   if (error) *error = [NSError errorWithDomain:@"BGMTL" code:1 userInfo:@{ NSLocalizedDescriptionKey : reason }];
   return nil;
}

// watchOS 8 uses profile 20000 for its baseline device limit table.
- (NSUInteger)featureProfile { return 20000; }
- (uint64_t)maxBufferLength { return _rwa ? rwa_device_get_limits(_rwa)->buffer_length : 0; }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count <= 1; }

- (NSString *)name { return _rwa ? [NSString stringWithUTF8String:rwa_device_name(_rwa)] : @"Mali"; }
- (BOOL)hasUnifiedMemory { return YES; }
- (BOOL)isLowPower { return YES; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
- (uint64_t)recommendedMaxWorkingSetSize { return _rwa ? rwa_device_get_limits(_rwa)->working_set : 0; }
- (uint64_t)currentAllocatedSize
{
   bg_lock();
   uint64_t bytes = rwa_device_allocated_size(_rwa);
   bg_unlock();
   return bytes;
}
- (MTLSize)maxThreadsPerThreadgroup
{
   if (!_rwa) return MTLSizeMake(0, 0, 0);
   const struct rwa_device_limits *limits = rwa_device_get_limits(_rwa);
   return MTLSizeMake(limits->threads[0], limits->threads[1], limits->threads[2]);
}
- (NSUInteger)maxThreadgroupMemoryLength { return _rwa ? rwa_device_get_limits(_rwa)->threadgroup_memory : 0; }

- (uint64_t)registryID { return _registry_id; }
- (void)sampleTimestamps:(uint64_t *)cpuTimestamp gpuTimestamp:(uint64_t *)gpuTimestamp
{
   bg_lock();
   uint64_t before = mach_absolute_time();
   uint64_t gpu = rwa_device_timestamp(_rwa);
   uint64_t after = mach_absolute_time();
   bg_unlock();
   *cpuTimestamp = before + (after - before) / 2;
   *gpuTimestamp = gpu;
}
- (BOOL)supportsSampleCount:(NSUInteger)count
{
   return _rwa && count <= 8 && (rwa_device_get_limits(_rwa)->sample_counts & (1U << count));
}
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format { (void)format; return 64; }
// CoreGraphics requires a 64-byte row alignment for linear textures.
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(NSUInteger)format { (void)format; return 64; }
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
   (void)options;
   if (!length || length > NSUIntegerMax - 4095 || length > [self maxBufferLength])
      return (MTLSizeAndAlign){0, 4096};
   return (MTLSizeAndAlign){ (length + 4095) & ~(NSUInteger)4095, 4096 };
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d
{
   if (!d || !_rwa) return (MTLSizeAndAlign){0, 4096};
   struct rwa_texture_shape shape = {
      .pixel_format = d.pixelFormat, .type = d.textureType, .width = d.width,
      .height = d.height, .depth = d.depth, .array_length = d.arrayLength,
      .mip_levels = d.mipmapLevelCount, .sample_count = d.sampleCount, .usage = d.usage,
   };
   size_t size = 0, alignment = 4096;
   char why[256] = {0};
   bg_lock();
   int result = rwa_heap_texture_size(_rwa, &shape, &size, &alignment, why, sizeof(why));
   bg_unlock();
   if (result) bg_log_error("heap texture layout: %s", why);
   return (MTLSizeAndAlign){size, alignment};
}
- (uint64_t)sharedMemorySize { return [self recommendedMaxWorkingSetSize]; }
- (uint64_t)dedicatedMemorySize { return 0; }

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
   NSMethodSignature *sig = [super methodSignatureForSelector:sel];
   if (sig) return sig;
   const char *names[] = { "MTLDevice", "MTLDeviceSPI" };
   for (unsigned i = 0; i < 2; i++) {
      Protocol *pr = objc_getProtocol(names[i]);
      if (!pr) continue;
      for (int req = 0; req < 2; req++) {
         struct objc_method_description d = protocol_getMethodDescription(pr, sel, req, YES);
         if (d.name && d.types) return [NSMethodSignature signatureWithObjCTypes:d.types];
      }
   }
   return nil;
}

- (void)forwardInvocation:(NSInvocation *)inv
{
   SEL sel = [inv selector];
   bgmtl_note_unimplemented(sel_getName(sel));
   [self doesNotRecognizeSelector:sel];
}

- (BOOL)supportsFamily:(NSInteger)family
{
   return family == MTLGPUFamilyApple1 || family == MTLGPUFamilyCommon1;
}
- (BOOL)supportsFeatureSet:(NSUInteger)set
{
   (void)set;
   return NO;
}

// Extended-range working textures do not imply an HDR scanout.
- (BOOL)supportsExtendedXR10Formats { return YES; }
- (BOOL)supportsExtendedColors { return YES; }

- (BOOL)metalAssertionsEnabled { return _assertions; }
- (void)setMetalAssertionsEnabled:(BOOL)enabled { _assertions = enabled; }

- (id)newCommandQueueWithDescriptor:(id)descriptor
{
   Class descriptorClass = NSClassFromString(@"MTLCommandQueueDescriptor");
   id use = descriptor ? [[descriptor retain] autorelease] :
      descriptorClass ? [[[descriptorClass alloc] init] autorelease] : nil;
   return [[BGMTLCommandQueue alloc] initWithBGDevice:self descriptor:use];
}

// System fat metallibs contain AIR and precompiled Apple GPU code; Mali compiles the AIR slice.
static NSData *
bg_air_slice(NSData *d)
{
   const uint8_t *b = d.bytes;
   NSUInteger n = d.length;
   if (n >= 4 && memcmp(b, "MTLB", 4) == 0) return d;
   if (n < 8 || OSReadBigInt32(b, 0) != 0xcafebabeu) return nil;
   uint32_t count = OSReadBigInt32(b, 4);
   for (uint32_t i = 0; i < count && 8 + 20 * (NSUInteger)(i + 1) <= n; i++) {
      uint32_t off = OSReadBigInt32(b, 8 + 20 * i + 8), size = OSReadBigInt32(b, 8 + 20 * i + 12);
      if ((NSUInteger)off + size <= n && size >= 4 && memcmp(b + off, "MTLB", 4) == 0)
         return [d subdataWithRange:NSMakeRange(off, size)];
   }
   return nil;
}

- (id)newLibraryWithURL:(NSURL *)url error:(NSError **)error
{
   NSData *d = [NSData dataWithContentsOfURL:url options:NSDataReadingMappedIfSafe error:error];
   NSData *air = d ? bg_air_slice(d) : nil;
   if (!air) {
      bg_log_error("library %s: %s", url.path.UTF8String, d ? "no AIR (MTLB) slice" : "unreadable");
      if (error && d)
         *error = [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:1
                                  userInfo:@{ NSLocalizedDescriptionKey : @"no AIR slice in the metallib" }];
      return nil;
   }
   [air retain];
   dispatch_data_t dd = dispatch_data_create(air.bytes, air.length, NULL, ^{ [air release]; });
   id lib = ((id (*)(id, SEL, dispatch_data_t, NSError **))objc_msgSend)(self, @selector(newLibraryWithData:error:), dd, error);
   dispatch_release(dd);
   if (!lib) bg_log_error("Could not load AIR library %s", url.path.UTF8String);
   return lib;
}

- (id)newLibraryWithFile:(NSString *)path error:(NSError **)error
{
   return [self newLibraryWithURL:[NSURL fileURLWithPath:path] error:error];
}

- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error
{
   NSError *failure = nil;
   id library = [[BGMTLPipelineLibrary alloc] initWithDevice:self path:path error:&failure];
   if (!library) {
      if (error) *error = failure;
      bgPipelineFailure("open pipeline library", path.lastPathComponent, failure);
   }
   return library;
}

- (id)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error
{
   NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
   if (!url) {
      if (error)
         *error = [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:1
                                  userInfo:@{ NSLocalizedDescriptionKey : @"no default.metallib in the bundle" }];
      return nil;
   }
   return [self newLibraryWithURL:url error:error];
}

// Apple GPU binary archives cannot execute on Mali; pipeline compilation uses AIR.
- (id)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError **)error
{
   MTLBinaryArchiveDescriptor *d = [[descriptor copy] autorelease];
   d.url = nil;
   return [super newBinaryArchiveWithDescriptor:d error:error];
}

- (id)newDefaultLibrary
{
   return [self newDefaultLibraryWithBundle:[NSBundle mainBundle] error:NULL];
}

- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
   return [[BGMTLBuffer alloc] initWithBGDevice:self length:length options:options];
}

- (id)newBufferWithBytesNoCopy:(void *)p length:(NSUInteger)length options:(NSUInteger)options deallocator:(void (^)(void *, NSUInteger))dealloc
{
   return [[BGMTLBuffer alloc] initWithBGDevice:self bytesNoCopy:p length:length options:options deallocator:dealloc];
}
- (id<MTLEvent>)newEvent { return BGMTLNewEvent(self, NO, nil); }
- (id<MTLSharedEvent>)newSharedEvent { return BGMTLNewEvent(self, YES, nil); }
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)handle
{
   return handle ? BGMTLNewEvent(self, YES, handle) : nil;
}

- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(NSUInteger)options
{
   BGMTLBuffer *b = [self newBufferWithLength:length options:options];
   if (b && bytes && [b bgContents]) memcpy([b bgContents], bytes, length);
   return b;
}

- (id)bgNewInlineBufferWithBytes:(const void *)bytes length:(NSUInteger)length
{
   if (length > 4096 || (length && !bytes)) {
      return [self bgFail:NULL with:@"Inline Metal data must fit in 4096 bytes and have a valid source"];
   }
   id buffer = [self newBufferWithLength:length < 16 ? 16 : length options:0];
   if (buffer && length) memcpy([buffer contents], bytes, length);
   return buffer;
}

- (id)newBufferWithIOSurface:(IOSurfaceRef)surface
{
   BGMTLBuffer *buffer = [[BGMTLBuffer alloc] initWithBGDevice:self
      bytesNoCopy:IOSurfaceGetBaseAddress(surface) length:IOSurfaceGetAllocSize(surface)
      options:MTLResourceStorageModeShared deallocator:nil];
   [buffer retainIOSurface:surface];
   return buffer;
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d
{
   return [[BGMTLTexture alloc] initWithBGDevice:self descriptor:d];
}

- (id)newTextureWithBytesNoCopy:(void *)p length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)d deallocator:(void (^)(void *, NSUInteger))dealloc
{
   NSUInteger pageSize = bgMemoryPageSize();
   if (!p || !length || ((uintptr_t)p % pageSize) || (length % pageSize) ||
       !d || d.storageMode != MTLStorageModeShared || !d.height)
      return [self bgFail:NULL with:@"bytesNoCopy textures require page-aligned shared memory"];
   BGMTLTexture *t = [[BGMTLTexture alloc] initWithBGDevice:self descriptor:d iosurface:NULL plane:0 memory:p length:length];
   if (!t) return nil;
   t->_ncBytes = p;
   t->_ncLength = length;
   t->_ncDealloc = dealloc ? Block_copy(dealloc) : NULL;
   return t;
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(void *)surface plane:(NSUInteger)plane
{
   return [[BGMTLTexture alloc] initWithBGDevice:self descriptor:d iosurface:surface plane:plane];
}

- (id)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)d
{
   return [[BGMTLDepthStencil alloc] initWithBGDevice:self descriptor:d];
}

- (id)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)d
{
   return [[BGMTLSampler alloc] initWithBGDevice:self descriptor:d];
}

- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
   static SEL bitcode;
   if (!bitcode) bitcode = sel_getUid("bitcodeData");
   if (!_rwa) return [self bgFail:error with:[NSString stringWithFormat:@"no GPU: %s", _why]];
   id vertex = [descriptor vertexFunction], fragment = [descriptor fragmentFunction];
   /* no vertex function: libbgair supplies a pass-through stage over the whole attachment (a quad, 4 vertices as a strip) --
    * the road the fragment shaders of a library are exercised by, as air_run did */
   NSData *vair = vertex ? ((NSData * (*)(id, SEL))objc_msgSend)(vertex, bitcode) : nil;
   NSData *fair = ((NSData * (*)(id, SEL))objc_msgSend)(fragment, bitcode);
   if ((fragment && !fair.length) || (vertex && !vair.length)) return [self bgFail:error with:@"a function has no bitcode"];
   struct rwa_render_shape shape;
   memset(&shape, 0, sizeof(shape));
   shape.sample_count = (unsigned)[descriptor sampleCount];
   for (unsigned i = 0; i < 8; i++) {
      MTLRenderPipelineColorAttachmentDescriptor *a = [[descriptor colorAttachments] objectAtIndexedSubscript:i];
      shape.color_format[i] = a ? (unsigned)[a pixelFormat] : 0;
      if (shape.color_format[i]) shape.color_count = i + 1;
      if (!a) { shape.color_blend[i].write_mask = 0xf; continue; }
      shape.color_blend[i].blending_enabled = [a isBlendingEnabled];
      shape.color_blend[i].rgb_blend_operation = (unsigned)[a rgbBlendOperation];
      shape.color_blend[i].alpha_blend_operation = (unsigned)[a alphaBlendOperation];
      shape.color_blend[i].source_rgb_blend_factor = (unsigned)[a sourceRGBBlendFactor];
      shape.color_blend[i].destination_rgb_blend_factor = (unsigned)[a destinationRGBBlendFactor];
      shape.color_blend[i].source_alpha_blend_factor = (unsigned)[a sourceAlphaBlendFactor];
      shape.color_blend[i].destination_alpha_blend_factor = (unsigned)[a destinationAlphaBlendFactor];
      shape.color_blend[i].write_mask = (unsigned)[a writeMask];
   }
   shape.color_blend_count = 8;
   shape.alpha_to_coverage = descriptor.alphaToCoverageEnabled;
   shape.alpha_to_one = descriptor.alphaToOneEnabled;
   shape.rasterization_disabled = !descriptor.rasterizationEnabled;
   shape.depth_format = (unsigned)[descriptor depthAttachmentPixelFormat];
   shape.stencil_format = (unsigned)[descriptor stencilAttachmentPixelFormat];
   MTLVertexDescriptor *vd = [descriptor vertexDescriptor];
   if (vd) {
      for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
         MTLVertexAttributeDescriptor *a = [[vd attributes] objectAtIndexedSubscript:i];
         if (!a || ![a format]) continue;
         shape.vertex_attribute[i].format = (unsigned)[a format];
         shape.vertex_attribute[i].offset = (unsigned)[a offset];
         shape.vertex_attribute[i].buffer_index = (unsigned)[a bufferIndex];
      }
      for (unsigned k = 0; k < RWA_MAX_VERTEX_BUFFERS; k++) {
         MTLVertexBufferLayoutDescriptor *l = [[vd layouts] objectAtIndexedSubscript:k];
         if (!l) continue;
         shape.vertex_layout[k].stride = (unsigned)[l stride];
         shape.vertex_layout[k].step_function = (unsigned)[l stepFunction];
         shape.vertex_layout[k].step_rate = (unsigned)[l stepRate];
      }
   }
   char why[512] = { 0 };
   struct rwa_render_info info;
   memset(&info, 0, sizeof(info));
   bg_lock();
   struct rwa_render *r = rwa_render_create(_rwa, vair ? vair.bytes : NULL, vair ? vair.length : 0, vertex ? [[vertex name] UTF8String] : NULL, fair.bytes, fair.length,
                                            [[fragment name] UTF8String], &shape, &info, why, sizeof(why));
   bg_unlock();
   if (!r) return [self bgFail:error with:[NSString stringWithUTF8String:why]];
   BGMTLRenderPipeline *p = [[BGMTLRenderPipeline alloc] initWithDevice:self pipelineStateDescriptor:descriptor];
   if (!p) { bg_lock(); rwa_render_destroy(r); bg_unlock(); return [self bgFail:error with:@"_MTLRenderPipelineState refused to initialise"]; }
   p->_owner = self; p->_render = r; p->_info = info;
   return p;
}

- (id)bgPipelineForFunction:(id)function descriptor:(id)descriptor error:(NSError **)error
{
   static SEL bitcode;
   if (!bitcode) bitcode = sel_getUid("bitcodeData");
   if (!function) return [self bgFail:error with:@"no compute function"];
   if (!_rwa) return [self bgFail:error with:[NSString stringWithFormat:@"no GPU: %s", _why]];
   if (![function respondsToSelector:bitcode]) return [self bgFail:error with:@"function has no bitcodeData selector"];
   NSData *air = ((NSData * (*)(id, SEL))objc_msgSend)(function, bitcode);
   if (!air.length) return [self bgFail:error with:@"function has no bitcode"];
   char why[512] = { 0 };
   struct rwa_compute_info info = { 0 };
   bg_lock();
   struct rwa_compute *c = rwa_compute_create(_rwa, air.bytes, air.length, [[function name] UTF8String], &info, why, sizeof(why));
   bg_unlock();
   if (!c) return [self bgFail:error with:[NSString stringWithUTF8String:why]];
   BGMTLComputePipeline *p = [[BGMTLComputePipeline alloc] initWithDevice:self pipelineStateDescriptor:descriptor];
   if (!p) { bg_lock(); rwa_compute_destroy(c); bg_unlock(); return [self bgFail:error with:@"_MTLComputePipelineState refused to initialise"]; }
   p->_owner = self;
   p->_compute = c;
   p->_info = info;
   return p;
}

- (id)newComputePipelineStateWithDescriptor:(id)descriptor options:(NSUInteger)options reflection:(id *)reflection error:(NSError **)error
{
   if (reflection) *reflection = nil;
   id pipeline = [self bgPipelineForFunction:[descriptor computeFunction] descriptor:descriptor error:error];
   if (pipeline && reflection && (options & (MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo))) {
      BGMTLComputeReflection *result = [[[BGMTLComputeReflection alloc] init] autorelease];
      result->_arguments = [bg_function_arguments([descriptor computeFunction]) retain];
      *reflection = result;
   }
   return pipeline;
}

- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(NSUInteger)options
   reflection:(id *)reflection error:(NSError **)error
{
   if (reflection) *reflection = nil;
   id pipeline = [self newRenderPipelineStateWithDescriptor:descriptor error:error];
   if (pipeline && reflection && (options & (MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo))) {
      BGMTLRenderReflection *result = [[[BGMTLRenderReflection alloc] init] autorelease];
      result->_vertexArguments = [bg_function_arguments(descriptor.vertexFunction) retain];
      result->_fragmentArguments = [bg_function_arguments(descriptor.fragmentFunction) retain];
      *reflection = result;
   }
   return pipeline;
}

- (id)newComputePipelineStateWithFunction:(id)function options:(NSUInteger)options reflection:(id *)reflection error:(NSError **)error
{
   MTLComputePipelineDescriptor *descriptor = [[[MTLComputePipelineDescriptor alloc] init] autorelease];
   descriptor.computeFunction = function;
   return [self newComputePipelineStateWithDescriptor:descriptor options:options reflection:reflection error:error];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
   options:(NSUInteger)options completionHandler:(void (^)(id, id, NSError *))handler
{
   MTLRenderPipelineDescriptor *snapshot = [descriptor copy];
   dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      @autoreleasepool {
         NSError *error = nil;
         id reflection = nil;
         id pipeline = [self newRenderPipelineStateWithDescriptor:snapshot options:options reflection:&reflection error:&error];
         handler(pipeline, reflection, error);
         [pipeline release];
      }
   });
   [snapshot release];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor completionHandler:(void (^)(id, NSError *))handler
{
   [self newRenderPipelineStateWithDescriptor:descriptor options:0 completionHandler:^(id pipeline, id reflection, NSError *error) {
      handler(pipeline, error);
   }];
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
   options:(NSUInteger)options completionHandler:(void (^)(id, id, NSError *))handler
{
   MTLComputePipelineDescriptor *snapshot = [descriptor copy];
   dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      @autoreleasepool {
         NSError *error = nil;
         id reflection = nil;
         id pipeline = [self newComputePipelineStateWithDescriptor:snapshot options:options reflection:&reflection error:&error];
         handler(pipeline, reflection, error);
         [pipeline release];
      }
   });
   [snapshot release];
}

- (void)newComputePipelineStateWithFunction:(id)function options:(NSUInteger)options completionHandler:(void (^)(id, id, NSError *))handler
{
   MTLComputePipelineDescriptor *descriptor = [[[MTLComputePipelineDescriptor alloc] init] autorelease];
   descriptor.computeFunction = function;
   [self newComputePipelineStateWithDescriptor:descriptor options:options completionHandler:handler];
}

- (void)newComputePipelineStateWithFunction:(id)function completionHandler:(void (^)(id, NSError *))handler
{
   [self newComputePipelineStateWithFunction:function options:0 completionHandler:^(id pipeline, id reflection, NSError *error) {
      handler(pipeline, error);
   }];
}

- (id)newComputePipelineStateWithDescriptor:(id)descriptor error:(NSError **)error
{
   return [self bgPipelineForFunction:[descriptor computeFunction] descriptor:descriptor error:error];
}

- (id)newComputePipelineStateWithFunction:(id)function error:(NSError **)error
{
   MTLComputePipelineDescriptor *d = [[MTLComputePipelineDescriptor alloc] init];
   [d setComputeFunction:function];
   id s = [self bgPipelineForFunction:function descriptor:d error:error];
   [d release];
   return s;
}

@end

@implementation BGMTLBuffer
+ (void)load { ensure_protocol(self, "MTLBuffer"); }

- (instancetype)initWithBGDevice:(BGMTLDevice *)device length:(NSUInteger)length options:(NSUInteger)options
{
   self = [super init];
   if (!self) return nil;
   char why[256] = { 0 };
   NSUInteger storage = (options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift;
   if (![device rwa] || !length || (storage != MTLStorageModeShared && storage != MTLStorageModePrivate) ||
       (options & MTLResourceCPUCacheModeMask) > MTLCPUCacheModeWriteCombined) {
      [self release]; return nil;
   }
   bg_lock();
   _buf = rwa_buffer_create([device rwa], length, why, sizeof(why));
   bg_unlock();
   if (!_buf) { bg_log_error("rwa_buffer_create(%lu): %s", (unsigned long)length, why); [self release]; return nil; }
   _owner = [device retain];
   _length = length;
   _options = options;
   _contents = rwa_buffer_map(_buf);
   return self;
}
- (instancetype)initWithBGDevice:(BGMTLDevice *)device bytesNoCopy:(void *)p length:(NSUInteger)length options:(NSUInteger)options deallocator:(void (^)(void *, NSUInteger))dealloc
{
   self = [super init];
   if (!self) return nil;
   NSUInteger pageSize = bgMemoryPageSize();
   if (!p || !length || ((uintptr_t)p % pageSize) || (length % pageSize) ||
       (options & MTLResourceStorageModeMask) != MTLResourceStorageModeShared ||
       (options & MTLResourceCPUCacheModeMask) > MTLCPUCacheModeWriteCombined) {
      bg_log_error("bytesNoCopy requires page-aligned shared memory");
      [self release];
      return nil;
   }
   char why[256] = {0};
   bg_lock();
   _buf = rwa_buffer_from_memory([device rwa], p, length, why, sizeof(why));
   bg_unlock();
   if (!_buf) {
      bg_log_error("bytesNoCopy import failed: %s", why);
      [self release];
      return nil;
   }
   _owner = [device retain];
   _length = length;
   _options = options;
   _contents = p;
   _deallocator = dealloc ? Block_copy(dealloc) : NULL;
   return self;
}
- (void)dealloc
{
   if (_buf) { bg_lock(); rwa_buffer_destroy(_buf); bg_unlock(); }
   if (_deallocator) { _deallocator(_contents, _length); Block_release(_deallocator); }
   if (_surface) CFRelease(_surface);
   [_owner release];
   [super dealloc];
}
- (void)retainIOSurface:(IOSurfaceRef)surface { _surface = CFRetain(surface); }
- (IOSurfaceRef)iosurface { return (IOSurfaceRef)_surface; }
- (struct rwa_buffer *)rwaBuffer { return _buf; }
- (void *)contents { return self.storageMode == MTLStorageModePrivate ? NULL : _contents; }
- (void *)bgContents { return _contents; }
- (NSUInteger)length { return _length; }
- (id)device { return _owner; }
- (NSUInteger)allocatedSize { return rwa_buffer_allocated_size(_buf); }
- (void)didModifyRange:(NSRange)range { (void)range; }
- (NSUInteger)storageMode { return (_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift; }
- (NSUInteger)cpuCacheMode { return _options & MTLResourceCPUCacheModeMask; }
- (NSUInteger)resourceOptions { return _options; }
- (NSUInteger)hazardTrackingMode { return (_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift; }
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
- (id)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (BOOL)doesAliasResource:(id)r { (void)r; return NO; }
- (BOOL)isPurgeable { return NO; }
- (NSUInteger)protectionOptions { return 0; }
- (id)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi
{
   (void)bpi;
   if (!d || d.storageMode != self.storageMode) return nil;
   return [[BGMTLTexture alloc] initWithBGDevice:_owner descriptor:d buffer:self offset:offset rowBytes:bpr];
}
@end

@implementation BGMTLComputePipeline
+ (void)load { ensure_protocol(self, "MTLComputePipelineState"); }
- (void)dealloc { bg_lock(); if (_compute) rwa_compute_destroy(_compute); bg_unlock(); [super dealloc]; }
- (id)device { return _owner; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _info.max_threads_per_group; }
- (NSUInteger)threadExecutionWidth { return _info.thread_execution_width; }
- (NSUInteger)staticThreadgroupMemoryLength { return _info.static_shared_bytes; }
@end

@implementation BGMTLCommandQueue
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(id)descriptor
{
   self = [super initWithDevice:device descriptor:descriptor];
   if (!self) return nil;
   _owner = device;
   _submissionQueue = dispatch_queue_create("org.edk2sprd.metal.submit", DISPATCH_QUEUE_SERIAL);
   if (!_submissionQueue) { [self release]; return nil; }
   _completionQueue = [super completionQueue];
   if (_completionQueue) dispatch_retain(_completionQueue);
   else _completionQueue = dispatch_queue_create("org.edk2sprd.metal.complete", DISPATCH_QUEUE_SERIAL);
   return self;
}
- (void)dealloc
{
   if (_submissionQueue) dispatch_release(_submissionQueue);
   if (_completionQueue) dispatch_release(_completionQueue);
   [super dealloc];
}
- (dispatch_queue_t)bgSubmissionQueue { return _submissionQueue; }
- (void)setSubmissionQueue:(dispatch_queue_t)queue
{
   dispatch_retain(queue);
   dispatch_release(_submissionQueue);
   _submissionQueue = queue;
}
- (dispatch_queue_t)completionQueue { return _completionQueue; }
- (void)setCompletionQueue:(dispatch_queue_t)queue
{
   dispatch_retain(queue);
   dispatch_release(_completionQueue);
   _completionQueue = queue;
}
- (id)device { return _owner; }
- (id)commandBuffer { return [[[BGMTLCommandBuffer alloc] initWithBGQueue:self] autorelease]; }
- (id)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
// Descriptor-based submissions require the Gallium command buffer.
- (id)commandBufferWithDescriptor:(id)d { (void)d; return [self commandBuffer]; }
- (void)insertDebugCaptureBoundary {}
- (NSUInteger)getGPUPriority { return 1; }
- (NSUInteger)getBackgroundGPUPriority { return 3; }
// Panfrost's JM transport exposes one fixed hardware priority.
- (BOOL)setGPUPriority:(NSUInteger)priority { (void)priority; return NO; }
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(NSUInteger)offset { (void)priority; (void)offset; return NO; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority { (void)priority; return NO; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(NSUInteger)offset { (void)priority; (void)offset; return NO; }
@end

@implementation BGMTLCommandBuffer
- (instancetype)initWithBGQueue:(BGMTLCommandQueue *)queue
{
   self = [super initWithQueue:queue retainedReferences:YES synchronousDebugMode:NO];
   if (!self) return nil;
   _queue = [queue retain];
   _work = [[NSMutableArray alloc] init];
   _completed = [[NSMutableArray alloc] init];
   _scheduled = [[NSMutableArray alloc] init];
   _presents = [[NSMutableArray alloc] init];
   _residency = [[NSMutableSet alloc] init];
   _done = dispatch_group_create();
   _submitted = dispatch_group_create();
   _status = 1;   // MTLCommandBufferStatusEnqueued
   return self;
}
- (void)dealloc
{
   [_queue release]; [_work release]; [_error release]; [_completed release]; [_scheduled release]; [_presents release];
   [_residency release];
   if (_done) dispatch_release(_done);
   if (_submitted) dispatch_release(_submitted);
   [super dealloc];
}
- (id)device { return [_queue device]; }
- (void)bgUseResource:(id)resource
{
   if (![resource respondsToSelector:@selector(device)] || [resource device] != [self device])
      [NSException raise:NSInvalidArgumentException format:@"Indirect resource belongs to another device"];
   [_residency addObject:resource];
}
- (void)bgRecord:(BGWork *)w
{
   [_work addObject:w];
   for (id resource in @[w->src ?: [NSNull null], w->dst ?: [NSNull null],
                          w->depth ?: [NSNull null], w->index_buffer ?: [NSNull null],
                          w->visibility_buffer ?: [NSNull null], w->indirect_buffer ?: [NSNull null]])
      if ([resource isKindOfClass:[BGMTLResource class]]) [_residency addObject:resource];
   for (unsigned i = 0; i < BG_MAX_BINDINGS; i++) {
      if (w->buffers[i]) [_residency addObject:w->buffers[i]];
      if (w->vbuffers[i]) [_residency addObject:w->vbuffers[i]];
   }
   for (unsigned i = 0; i < BG_MAX_TEX; i++) {
      if (w->textures[i]) [_residency addObject:w->textures[i]];
      if (w->vertex_textures[i]) [_residency addObject:w->vertex_textures[i]];
   }
   for (unsigned i = 0; i < w->color_count; i++)
      if (w->color[i]) [_residency addObject:w->color[i]];
}
- (CFTimeInterval)GPUStartTime { return _gpuStartTime; }
- (CFTimeInterval)GPUEndTime { return _gpuEndTime; }
- (NSInteger)status { return _status; }
- (NSError *)error { @synchronized (self) { return [[_error retain] autorelease]; } }
- (void)enqueue {}
- (void)addScheduledHandler:(void (^)(id))block
{
   if (!block) return;
   @synchronized (self) {
      if (!_scheduledDelivered) {
         [_scheduled addObject:[[block copy] autorelease]];
         return;
      }
   }
   block(self);
}
- (void)presentDrawable:(id)drawable { if (drawable) [_presents addObject:@[ drawable, @0.0, @0.0 ]]; }
- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)t { if (drawable) [_presents addObject:@[ drawable, @(t), @0.0 ]]; }
- (void)presentDrawable:(id)drawable afterMinimumDuration:(CFTimeInterval)d { if (drawable) [_presents addObject:@[ drawable, @0.0, @(d) ]]; }
- (void)addCompletedHandler:(void (^)(id))block
{
   if (!block) return;
   @synchronized (self) {
      if (!_completedDelivered) {
         [_completed addObject:[[block copy] autorelease]];
         return;
      }
   }
   block(self);
}
- (void)waitUntilScheduled
{
   if (_status >= 2 && dispatch_group_wait(_submitted, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) {
      [self bgFailWith:@"The GPU did not schedule the command buffer within five seconds" code:3];
   }
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value
{
   if (_status >= 2 || !BGMTLEventCompatible(event, [self device])) {
      [NSException raise:NSInvalidArgumentException format:@"The signal event must belong to this command buffer's device"];
   }
   BGWork *work = [[[BGWork alloc] init] autorelease];
   work->kind = BG_WORK_EVENT_SIGNAL;
   work->src = [event retain];
   work->event_value = value;
   [self bgRecord:work];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value
{
   if (_status >= 2 || !BGMTLEventCompatible(event, [self device])) {
      [NSException raise:NSInvalidArgumentException format:@"The wait event must belong to this command buffer's device"];
   }
   BGWork *work = [[[BGWork alloc] init] autorelease];
   work->kind = BG_WORK_EVENT_WAIT;
   work->src = [event retain];
   work->event_value = value;
   [self bgRecord:work];
}

static int
bg_fence_wait(BGMTLDevice *dev, struct rwa_fence *fence, char *why, size_t why_size)
{
   return rwa_fence_wait([dev rwa], fence, why, why_size);
}

- (void)bgFailWith:(NSString *)why code:(NSInteger)code
{
   bg_log_error("Command buffer failed (%ld): %s", (long)code, why.UTF8String);
   bgmtl_note_failure([why UTF8String]);   // the injection dylib counts these (its dead-man)
   @synchronized (self) {
      [_error release];
      _error = [[NSError errorWithDomain:@"BGMTL" code:code userInfo:@{ NSLocalizedDescriptionKey : why }] retain];
      _status = 5;
   }
}

- (void)bgApplyTextureBlit:(BGWork *)w
{
   if (w->t_size[0] > NSUIntegerMax / 16 ||
       (w->t_size[1] && w->t_size[0] * 16 > NSUIntegerMax / w->t_size[1])) {
      [self bgFailWith:@"Texture blit size overflows the address space" code:3]; return;
   }
   NSUInteger bpr = w->t_size[0] * 16, bpi = bpr * w->t_size[1];
   if (w->kind == BG_WORK_TEXCOPY) {
      if (w->t_size[2] && bpi > NSUIntegerMax / w->t_size[2]) {
         [self bgFailWith:@"Texture blit size overflows the address space" code:3]; return;
      }
      void *tmp = malloc(bpi * w->t_size[2]);
      if (!tmp) { [self bgFailWith:@"Could not allocate texture blit memory" code:3]; return; }
      MTLRegion sr = { { w->t_sorg[0], w->t_sorg[1], w->t_sorg[2] }, { w->t_size[0], w->t_size[1], w->t_size[2] } };
      MTLRegion dr = { { w->t_dorg[0], w->t_dorg[1], w->t_dorg[2] }, { w->t_size[0], w->t_size[1], w->t_size[2] } };
      @try {
         [(BGMTLTexture *)w->src getBytes:tmp bytesPerRow:bpr bytesPerImage:bpi fromRegion:sr mipmapLevel:w->t_slevel slice:w->t_sslice];
         [(BGMTLTexture *)w->dst replaceRegion:dr mipmapLevel:w->t_dlevel slice:w->t_dslice withBytes:tmp bytesPerRow:bpr bytesPerImage:bpi];
      } @finally { free(tmp); }
   } else if (w->kind == BG_WORK_BUF2TEX) {
      MTLRegion dr = { { w->t_dorg[0], w->t_dorg[1], w->t_dorg[2] }, { w->t_size[0], w->t_size[1], w->t_size[2] } };
      [(BGMTLTexture *)w->dst replaceRegion:dr mipmapLevel:w->t_dlevel slice:w->t_dslice
                                  withBytes:(uint8_t *)[(BGMTLBuffer *)w->src bgContents] + w->src_off bytesPerRow:w->t_bpr bytesPerImage:w->t_bpi];
   } else {
      MTLRegion sr = { { w->t_sorg[0], w->t_sorg[1], w->t_sorg[2] }, { w->t_size[0], w->t_size[1], w->t_size[2] } };
      [(BGMTLTexture *)w->src getBytes:(uint8_t *)[(BGMTLBuffer *)w->dst bgContents] + w->dst_off bytesPerRow:w->t_bpr bytesPerImage:w->t_bpi
                            fromRegion:sr mipmapLevel:w->t_slevel slice:w->t_sslice];
   }
}

- (void)commit
{
   if (_status >= 2) { [NSException raise:NSInvalidArgumentException format:@"A command buffer can be committed once"]; }
   _status = 2;
   for (BGMTLResource *resource in _residency) [resource bgBeginGPUUse];
   dispatch_group_enter(_done);
   dispatch_group_enter(_submitted);
   [self retain];
   dispatch_async([_queue bgSubmissionQueue], ^{
      @autoreleasepool { [self bgExecute]; [self release]; }
   });
}

- (BOOL)commitAndWaitUntilSubmitted
{
   [self commit];
   [self waitUntilScheduled];
   return _status == 3 || _status == 4;
}

- (void)bgExecute
{
   bgmtl_note_committed();
   BGMTLDevice *dev = (BGMTLDevice *)[_queue device];
   char why[512] = { 0 };
   bg_lock();
   BOOL contextLocked = YES;
   @try {
   for (BGWork *w in _work) {
      if (_status == 5) break;
      why[0] = 0;
      const uint8_t *indirect = NULL;
      if (w->indirect_buffer) {
         // The argument buffer may be written by an earlier GPU command.
         if (rwa_finish([dev rwa], why, sizeof(why)) != 0) {
            [self bgFailWith:[NSString stringWithUTF8String:why] code:3]; break;
         }
         indirect = (const uint8_t *)[(BGMTLBuffer *)w->indirect_buffer bgContents] + w->indirect_offset;
      }
      if (w->kind == BG_WORK_VISIBILITY_RESET) {
         memset((uint8_t *)[(BGMTLBuffer *)w->visibility_buffer bgContents] + w->visibility_offset, 0, sizeof(uint64_t));
      } else if (w->kind == BG_WORK_BARRIER) {
         rwa_memory_barrier([dev rwa]);
      } else if (w->kind == BG_WORK_EVENT_SIGNAL || w->kind == BG_WORK_EVENT_WAIT) {
         struct rwa_fence *eventFence = rwa_flush([dev rwa]);
         bg_unlock();
         contextLocked = NO;
         int result = eventFence ? bg_fence_wait(dev, eventFence, why, sizeof(why)) : -1;
         rwa_fence_release([dev rwa], eventFence);
         if (result == 0) {
            if (w->kind == BG_WORK_EVENT_SIGNAL) BGMTLEventSignal(w->src, w->event_value);
            else BGMTLEventWait(w->src, w->event_value);
         }
         bg_lock();
         contextLocked = YES;
         if (result != 0) {
            [self bgFailWith:[NSString stringWithUTF8String:eventFence ? why : "The GPU did not provide an event fence"] code:3];
            break;
         }
      } else if (w->kind == BG_WORK_DISPATCH) {
         struct rwa_buffer *bufs[BG_MAX_BINDINGS] = { NULL };
         struct rwa_buffer_bind table[BG_MAX_BINDINGS] = { { NULL, 0 } };
         for (unsigned i = 0; i < w->count; i++) {
            bufs[i] = [(BGMTLBuffer *)w->buffers[i] rwaBuffer];
            table[i].buffer = bufs[i];
            table[i].offset = w->offsets[i];
         }
         struct rwa_texture *texs[BG_MAX_TEX] = { NULL };
         struct rwa_sampler *smps[BG_MAX_TEX] = { NULL };
         for (unsigned i = 0; i < w->texture_count; i++) texs[i] = [(BGMTLTexture *)w->textures[i] rwaTextureSampled];
         for (unsigned i = 0; i < w->sampler_count; i++) smps[i] = [(BGMTLSampler *)w->samplers[i] rwaSampler];
         struct rwa_bindings b = { .buffers = bufs, .buffer_count = w->count, .textures = texs, .texture_count = w->texture_count,
                                   .samplers = smps, .sampler_count = w->sampler_count };
         unsigned groups[3];
         memcpy(groups, indirect ? (const void *)indirect : w->groups, sizeof(groups));
         if (!groups[0] || !groups[1] || !groups[2]) continue;
         if (rwa_dispatch_threadgroup_memory(w->pipeline->_compute, &b, table, w->count,
             groups, w->group_size, w->shared_lengths, why, sizeof(why)) != 0) {
            [self bgFailWith:[NSString stringWithUTF8String:why] code:2];
            break;
         }
      } else if (w->kind == BG_WORK_CLEAR) {
         struct rwa_texture *colors[8] = { NULL };
         for (unsigned i = 0; i < w->color_count; i++) colors[i] = [(BGMTLTexture *)w->color[i] rwaTexture];
         struct rwa_clear cl;
         memset(&cl, 0, sizeof(cl));
         cl.color = colors; cl.color_count = w->color_count; cl.color_mask = w->clear_mask;
         memcpy(cl.color_value, w->clear_vals, sizeof(cl.color_value));
         if (w->depth) cl.depth = [(BGMTLTexture *)w->depth rwaTexture];
         if (w->clear_depth_set) cl.clear_depth = &w->clear_depth;
         if (w->clear_stencil_set) cl.clear_stencil = &w->clear_stencil;
         if (rwa_render_clear([dev rwa], &cl, why, sizeof(why)) != 0) {
            [self bgFailWith:[NSString stringWithUTF8String:why] code:3]; break;
         }
      } else if (w->kind == BG_WORK_DRAW) {
         NSUInteger indexOffset = w->index_offset;
         unsigned start = (unsigned)w->vstart, count = (unsigned)w->vcount_verts;
         unsigned instances = (unsigned)w->instances, baseInstance = (unsigned)w->base_instance;
         int baseVertex = (int)w->base_vertex;
         if (indirect && w->index_buffer) {
            MTLDrawIndexedPrimitivesIndirectArguments args;
            memcpy(&args, indirect, sizeof(args));
            count = args.indexCount;
            instances = args.instanceCount;
            if (!count || !instances) continue;
            NSUInteger indexSize = w->index_type == MTLIndexTypeUInt16 ? 2 : 4;
            NSUInteger length = [w->index_buffer length];
            if (indexOffset > length || args.indexStart > (length - indexOffset) / indexSize ||
                count > (length - indexOffset) / indexSize - args.indexStart) {
               [self bgFailWith:@"Indirect draw exceeds the index buffer range" code:3]; break;
            }
            indexOffset += (NSUInteger)args.indexStart * indexSize;
            baseVertex = args.baseVertex;
            baseInstance = args.baseInstance;
         } else if (indirect) {
            MTLDrawPrimitivesIndirectArguments args;
            memcpy(&args, indirect, sizeof(args));
            start = args.vertexStart;
            count = args.vertexCount;
            instances = args.instanceCount;
            baseInstance = args.baseInstance;
            if (!count || !instances) continue;
         }
         BGMTLRenderPipeline *rp = (BGMTLRenderPipeline *)w->render;
         struct rwa_buffer *vb[BG_MAX_BINDINGS] = { NULL }, *fb[BG_MAX_BINDINGS] = { NULL };
         struct rwa_buffer_bind vt[BG_MAX_BINDINGS] = { { NULL, 0 } }, ft[BG_MAX_BINDINGS] = { { NULL, 0 } };
         struct rwa_vertex_stream streams[BG_MAX_BINDINGS] = { { NULL, 0 } };
         for (unsigned i = 0; i < w->vcount; i++) {
            vb[i] = [(BGMTLBuffer *)w->vbuffers[i] rwaBuffer];
            vt[i].buffer = vb[i]; vt[i].offset = w->voffsets[i];
            streams[i].buffer = vb[i]; streams[i].offset = w->voffsets[i];
         }
         for (unsigned i = 0; i < w->count; i++) {
            fb[i] = [(BGMTLBuffer *)w->buffers[i] rwaBuffer];
            ft[i].buffer = fb[i]; ft[i].offset = w->offsets[i];
         }
         struct rwa_texture *texs[BG_MAX_TEX] = { NULL }, *colors[8] = { NULL };
         struct rwa_sampler *smps[BG_MAX_TEX] = { NULL };
         for (unsigned i = 0; i < w->texture_count; i++) texs[i] = [(BGMTLTexture *)w->textures[i] rwaTextureSampled];
         for (unsigned i = 0; i < w->sampler_count; i++) smps[i] = [(BGMTLSampler *)w->samplers[i] rwaSampler];
         struct rwa_texture *vertexTextures[BG_MAX_TEX] = {0};
         struct rwa_sampler *vertexSamplers[BG_MAX_TEX] = {0};
         for (unsigned i = 0; i < w->vertex_texture_count; i++) vertexTextures[i] = [(BGMTLTexture *)w->vertex_textures[i] rwaTextureSampled];
         for (unsigned i = 0; i < w->vertex_sampler_count; i++) vertexSamplers[i] = [(BGMTLSampler *)w->vertex_samplers[i] rwaSampler];
         for (unsigned i = 0; i < w->color_count; i++) colors[i] = [(BGMTLTexture *)w->color[i] rwaTexture];
         struct rwa_draw dr;
         memset(&dr, 0, sizeof(dr));
         dr.color = colors; dr.color_count = w->color_count;
         dr.clear_color = w->clear ? w->clear_color : NULL;
         if (w->depth) dr.depth = [(BGMTLTexture *)w->depth rwaTexture];
         if (w->clear_depth_set) dr.clear_depth = &w->clear_depth;
         if (w->clear_stencil_set) dr.clear_stencil = &w->clear_stencil;
         if (w->depth_state) dr.depth_stencil = [(BGMTLDepthStencil *)w->depth_state rwaState];
         dr.stencil_reference[0] = w->stencil_ref[0]; dr.stencil_reference[1] = w->stencil_ref[1];
         if (w->have_range) dr.depth_range = w->depth_range;
         if (w->have_viewport) dr.viewport = w->viewport;
         dr.raster = &w->raster;
         dr.blend_color = w->blend_color;
         dr.visibility_buffer = [(BGMTLBuffer *)w->visibility_buffer rwaBuffer];
         dr.visibility_offset = w->visibility_offset;
         dr.visibility_mode = (unsigned)w->visibility_mode;
         if (w->have_scissor) dr.scissor = w->scissor;
         dr.vertex = (struct rwa_bindings){ .buffers = vb, .buffer_count = w->vcount,
            .textures = vertexTextures, .texture_count = w->vertex_texture_count,
            .samplers = vertexSamplers, .sampler_count = w->vertex_sampler_count };
         dr.fragment = (struct rwa_bindings){ .buffers = fb, .buffer_count = w->count, .textures = texs, .texture_count = w->texture_count,
                                              .samplers = smps, .sampler_count = w->sampler_count };
         dr.primitive = (unsigned)w->primitive; dr.vertex_start = start; dr.vertex_count = count;
         dr.primitive_restart_mode = w->primitive_restart_mode;
         dr.primitive_restart_index = w->primitive_restart_index;
         dr.index_buffer = w->index_buffer ? [(BGMTLBuffer *)w->index_buffer rwaBuffer] : NULL;
         dr.index_type = (unsigned)w->index_type; dr.index_buffer_offset = indexOffset;
         dr.base_vertex = baseVertex; dr.instance_count = instances; dr.base_instance = baseInstance;
         dr.vertex_streams = streams; dr.vertex_stream_count = rp->_info.vertex_streams;
         dr.vertex_buffer_table = vt; dr.vertex_buffer_table_count = w->vcount;
         dr.fragment_buffer_table = ft; dr.fragment_buffer_table_count = w->count;
         if (rwa_render_draw(rp->_render, &dr, why, sizeof(why)) != 0) {
            [self bgFailWith:[NSString stringWithUTF8String:why] code:3]; break;
         }
      } else if (w->kind == BG_WORK_ROTATION_LOAD || w->kind == BG_WORK_ROTATION_STORE) {
         if ([(BGMTLTexture *)w->src bgRotateSurface:w->kind == BG_WORK_ROTATION_LOAD
               reason:why size:sizeof(why)] != 0) {
            [self bgFailWith:[NSString stringWithUTF8String:why] code:3]; break;
         }
      } else if (w->kind == BG_WORK_TEXTURE_STORE) {
         if (rwa_texture_store([(BGMTLTexture *)w->src rwaTexture], why, sizeof(why)) != 0) {
            [self bgFailWith:[NSString stringWithUTF8String:why] code:3]; break;
         }
      } else if (w->kind == BG_WORK_ASPECT_COPY) {
         if (rwa_texture_blit_aspects([(BGMTLTexture *)w->src rwaTexture],
                                      [(BGMTLTexture *)w->dst rwaTexture], w->clear_mask,
                                      why, sizeof(why)) != 0) {
            [self bgFailWith:[NSString stringWithUTF8String:why] code:3]; break;
         }
      } else if (w->kind == BG_WORK_RESOLVE) {
         if (rwa_texture_resolve([(BGMTLTexture *)w->src rwaTexture],
                                 [(BGMTLTexture *)w->dst rwaTexture]) != 0) {
            [self bgFailWith:@"Could not resolve multisample attachment" code:3]; break;
         }
      } else if (w->kind == BG_WORK_MIPMAPS) {
         if (rwa_texture_generate_mipmaps([(BGMTLTexture *)w->dst rwaTexture]) != 0) {
            [self bgFailWith:@"Could not generate the requested mip chain" code:3]; break;
         }
      } else if (w->kind == BG_WORK_TEXCOPY &&
                 rwa_texture_copy([(BGMTLTexture *)w->src rwaTexture], (unsigned)w->t_slevel, (unsigned)w->t_sslice,
                                  (const unsigned[3]){ (unsigned)w->t_sorg[0], (unsigned)w->t_sorg[1], (unsigned)w->t_sorg[2] },
                                  [(BGMTLTexture *)w->dst rwaTexture], (unsigned)w->t_dlevel, (unsigned)w->t_dslice,
                                  (const unsigned[3]){ (unsigned)w->t_dorg[0], (unsigned)w->t_dorg[1], (unsigned)w->t_dorg[2] },
                                  (const unsigned[3]){ (unsigned)w->t_size[0], (unsigned)w->t_size[1], (unsigned)w->t_size[2] }) == 0) {
      } else {
         // CPU blit on shared memory: everything dispatched so far must be done first
         if (rwa_finish([dev rwa], why, sizeof(why)) != 0) {
            [self bgFailWith:[NSString stringWithUTF8String:why] code:3]; break;
         }
         if (w->kind == BG_WORK_TEXCOPY || w->kind == BG_WORK_BUF2TEX || w->kind == BG_WORK_TEX2BUF) {
            [self bgApplyTextureBlit:w];
            if (_status == 5) break;
         } else if (w->kind == BG_WORK_COPY || w->kind == BG_WORK_FILL) {
            if (!w->dst || w->dst_off > [w->dst length] || w->size > [w->dst length] - w->dst_off ||
                (w->kind == BG_WORK_COPY && (!w->src || w->src_off > [w->src length] ||
                                            w->size > [w->src length] - w->src_off))) {
               [self bgFailWith:@"Buffer blit exceeds the resource range" code:3]; break;
            }
            if (w->kind == BG_WORK_COPY)
               memmove((uint8_t *)[(BGMTLBuffer *)w->dst bgContents] + w->dst_off, (uint8_t *)[(BGMTLBuffer *)w->src bgContents] + w->src_off, w->size);
            else
               memset((uint8_t *)[(BGMTLBuffer *)w->dst bgContents] + w->dst_off, w->fill, w->size);
         } else {
            [self bgFailWith:@"Unsupported recorded GPU operation" code:3]; break;
         }
      }
   }
   } @catch (NSException *exception) {
      if (!contextLocked) bg_lock();
      [self bgFailWith:exception.reason ?: exception.name code:3];
   }
   _gpuStartTime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / (double)NSEC_PER_SEC;
   struct rwa_fence *fence = rwa_flush([dev rwa]);
   if (_status != 5 && !fence)
      [self bgFailWith:@"The GPU did not provide a command completion fence" code:3];
   bg_unlock();
   NSInteger committed = 2;
   atomic_compare_exchange_strong(&_status, &committed, 3);
   NSArray *scheduledHandlers;
   @synchronized (self) {
      _scheduledDelivered = YES;
      scheduledHandlers = [_scheduled copy];
      [_scheduled removeAllObjects];
   }
   for (void (^handler)(id) in scheduledHandlers) handler(self);
   [scheduledHandlers release];
   dispatch_group_leave(_submitted);
   static int syncCommit = -1;
   if (syncCommit < 0)
      syncCommit = (getenv("BGMTL_SYNC") && getenv("BGMTL_SYNC")[0] == '1') ||
         access("/private/var/tmp/bgmtl.sync", F_OK) == 0;
   if (syncCommit || _status == 5) {
      [self bgCompleteWithFence:fence];
      return;
   }
   [self retain];
   dispatch_async([_queue completionQueue], ^{
      @autoreleasepool {
         [self bgCompleteWithFence:fence];
         [self release];
      }
   });
}

- (void)bgCompleteWithFence:(struct rwa_fence *)fence
{
   BGMTLDevice *dev = (BGMTLDevice *)[_queue device];
   char why[512] = { 0 };
   if (bg_fence_wait(dev, fence, why, sizeof(why))) {
      [self bgFailWith:[NSString stringWithUTF8String:why] code:3];
   } else {
      _gpuEndTime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / (double)NSEC_PER_SEC;
      NSInteger scheduled = 3;
      atomic_compare_exchange_strong(&_status, &scheduled, 4);
   }
   rwa_fence_release([dev rwa], fence);
   [self signalCommandBufferAvailable];

   if (_status == 4) {
      NSHashTable *textures = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
      for (BGWork *work in _work) {
         switch (work->kind) {
         case BG_WORK_DRAW:
         case BG_WORK_CLEAR: {
            unsigned mask = work->kind == BG_WORK_CLEAR ? work->clear_mask :
               ((BGMTLRenderPipeline *)work->render)->_info.color_write_masks;
            for (unsigned i = 0; i < work->color_count; i++) {
               unsigned bit = work->kind == BG_WORK_CLEAR ? (1u << i) : (0xfu << (4 * i));
               if (work->color[i] && (mask & bit)) [textures addObject:work->color[i]];
            }
            BGMTLDepthStencil *state = work->depth_state;
            if (work->depth && (work->clear_depth_set || work->clear_stencil_set ||
                                [state writesDepth] || [state writesStencil]))
               [textures addObject:work->depth];
            break;
         }
         case BG_WORK_RESOLVE:
         case BG_WORK_ASPECT_COPY:
         case BG_WORK_TEXCOPY:
         case BG_WORK_BUF2TEX:
         case BG_WORK_MIPMAPS:
            [textures addObject:work->dst];
            break;
         case BG_WORK_ROTATION_STORE:
            [textures addObject:work->src];
            break;
         }
      }

      NSMutableDictionary *surfaces = [NSMutableDictionary dictionary];
      bg_lock();
      for (BGMTLTexture *texture in textures) {
         if (rwa_texture_store([texture rwaTexture], why, sizeof(why))) {
            [self bgFailWith:[NSString stringWithUTF8String:why] code:3];
            break;
         }
         IOSurfaceRef surface = [texture iosurface];
         if (surface) surfaces[@(IOSurfaceGetID(surface))] = (id)surface;
      }
      bg_unlock();

      // Consumers use the seed to detect GPU writes to shared surfaces.
      for (id surface in [surfaces objectEnumerator]) {
         kern_return_t result = IOSurfaceLock((IOSurfaceRef)surface, 0, NULL);
         if (result == KERN_SUCCESS)
            result = IOSurfaceUnlock((IOSurfaceRef)surface, 0, NULL);
         if (result != KERN_SUCCESS)
            bg_log_error("Could not update IOSurface seed (0x%x)", result);
      }
   }

   // Presentation handlers may wait for the drawable's GPU use.
   for (BGMTLResource *resource in _residency) [resource bgEndGPUUse];
   if (_status == 4) {
      bgmtl_note_completed();
      for (NSArray *p in _presents) {
         id dr = p[0];
         double at = [p[1] doubleValue], after = [p[2] doubleValue];
         if (at > 0 && [dr respondsToSelector:@selector(presentAtTime:)]) [dr presentAtTime:at];
         else if (after > 0 && [dr respondsToSelector:@selector(presentAfterMinimumDuration:)]) [dr presentAfterMinimumDuration:after];
         else [dr present];
      }
   }
   [_presents removeAllObjects];
   [_work removeAllObjects];
   [_residency removeAllObjects];
   NSArray *completedHandlers;
   @synchronized (self) {
      _completedDelivered = YES;
      completedHandlers = [_completed copy];
      [_completed removeAllObjects];
   }
   for (void (^handler)(id) in completedHandlers) handler(self);
   [completedHandlers release];
   dispatch_group_leave(_done);
}

- (void)waitUntilCompleted
{
   if (_status >= 2 && dispatch_group_wait(_done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) {
      [self bgFailWith:@"The GPU did not complete the command buffer within five seconds" code:3];
   }
}

- (id)computeCommandEncoder { return [[[BGMTLComputeEncoder alloc] initWithBGCommandBuffer:self] autorelease]; }
- (id)computeCommandEncoderWithDescriptor:(id)d { (void)d; return [self computeCommandEncoder]; }
- (id)computeCommandEncoderWithDispatchType:(NSUInteger)t { (void)t; return [self computeCommandEncoder]; }
// QuartzCore requires both command buffer SPI selectors.
- (void)setResponsibleTaskIDs:(const int *)ids count:(NSUInteger)count { (void)ids; (void)count; }
- (void)setProtectionOptions:(uint64_t)options { (void)options; }
- (uint64_t)protectionOptions { return 0; }

- (id)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d
{
   return [[[BGMTLRenderEncoder alloc] initWithBGCommandBuffer:self descriptor:d] autorelease];
}
- (id)blitCommandEncoder { return [[[BGMTLBlitEncoder alloc] initWithBGCommandBuffer:self] autorelease]; }
- (id)blitCommandEncoderWithDescriptor:(id)d { (void)d; return [self blitCommandEncoder]; }
@end

@implementation BGMTLComputeEncoder
- (instancetype)initWithBGCommandBuffer:(BGMTLCommandBuffer *)cb
{
   self = [super initWithCommandBuffer:cb];
   if (!self) return nil;
   _cb = cb;
   _scratch = [[NSMutableArray alloc] init];
   return self;
}
- (void)dealloc
{
   [_pipeline release];
   for (unsigned i = 0; i < BG_MAX_BINDINGS; i++) [_buffers[i] release];
   for (unsigned i = 0; i < BG_MAX_TEX; i++) { [_textures[i] release]; [_samplers[i] release]; }
   [_scratch release];
   [super dealloc];
}
- (id)device { return [_cb device]; }
- (void)setComputePipelineState:(id)state { bg_replace_object((id *)&_pipeline, state); }
- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
   if (index >= BG_MAX_BINDINGS) [NSException raise:NSInvalidArgumentException format:@"Buffer index is out of range"];
   bg_replace_object(&_buffers[index], buffer);
   _offsets[index] = offset;
   if (index + 1 > _highest) _highest = (unsigned)index + 1;
}
- (void)setTexture:(id)t atIndex:(NSUInteger)i { if (i < BG_MAX_TEX) { bg_replace_object(&_textures[i], t); if (i + 1 > _thigh) _thigh = (unsigned)i + 1; } }
- (void)setSamplerState:(BGMTLSampler *)sampler lodMinClamp:(float)minimum lodMaxClamp:(float)maximum atIndex:(NSUInteger)index
{ [self setSamplerState:[sampler bgSamplerWithLodMin:minimum max:maximum] atIndex:index]; }
- (void)setSamplerStates:(const id *)samplers lodMinClamps:(const float *)minimum lodMaxClamps:(const float *)maximum withRange:(NSRange)range
{ for (NSUInteger i = 0; i < range.length; i++) [self setSamplerState:samplers[i] lodMinClamp:minimum[i] lodMaxClamp:maximum[i] atIndex:range.location + i]; }
- (void)setSamplerState:(id)s atIndex:(NSUInteger)i { if (i < BG_MAX_TEX) { bg_replace_object(&_samplers[i], s); if (i + 1 > _shigh) _shigh = (unsigned)i + 1; } }
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index { _offsets[index] = offset; }
- (void)setBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{ for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i]; }
- (void)setTextures:(const id *)textures withRange:(NSRange)range
{ for (NSUInteger i = 0; i < range.length; i++) [self setTexture:textures[i] atIndex:range.location + i]; }
- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{ for (NSUInteger i = 0; i < range.length; i++) [self setSamplerState:samplers[i] atIndex:range.location + i]; }
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
   id b = [[(BGMTLDevice *)[self device] bgNewInlineBufferWithBytes:bytes length:length] autorelease];
   if (!b) [NSException raise:NSMallocException format:@"Could not allocate inline buffer"];
   [_scratch addObject:b];
   [self setBuffer:b offset:0 atIndex:index];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index { _sharedLengths[index] = (unsigned)length; }
- (void)bgRecordDispatch:(MTLSize)groups threadsPerThreadgroup:(MTLSize)size
          indirectBuffer:(BGMTLBuffer *)indirect indirectOffset:(NSUInteger)offset
{
   if (!indirect && (!groups.width || !groups.height || !groups.depth)) return;
   if (!_pipeline) [NSException raise:NSInvalidArgumentException format:@"Dispatch requires a compute pipeline"];
   BGWork *w = [[[BGWork alloc] init] autorelease];
   w->kind = BG_WORK_DISPATCH;
   w->indirect_buffer = [indirect retain];
   w->indirect_offset = offset;
   memcpy(w->shared_lengths, _sharedLengths, sizeof(w->shared_lengths));
   w->pipeline = [_pipeline retain];
   w->count = _highest;
   for (unsigned i = 0; i < _highest; i++) { w->buffers[i] = [_buffers[i] retain]; w->offsets[i] = _offsets[i]; }
   for (unsigned i = 0; i < BG_MAX_TEX; i++) { w->textures[i] = [_textures[i] retain]; w->samplers[i] = [_samplers[i] retain]; }
   w->texture_count = _thigh; w->sampler_count = _shigh;
   w->groups[0] = (unsigned)groups.width; w->groups[1] = (unsigned)groups.height; w->groups[2] = (unsigned)groups.depth;
   w->group_size[0] = (unsigned)size.width; w->group_size[1] = (unsigned)size.height; w->group_size[2] = (unsigned)size.depth;
   [_cb bgRecord:w];
}
- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)size
{
   [self bgRecordDispatch:groups threadsPerThreadgroup:size indirectBuffer:nil indirectOffset:0];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(BGMTLBuffer *)buffer indirectBufferOffset:(NSUInteger)offset
                           threadsPerThreadgroup:(MTLSize)size
{
   bgValidateIndirectBuffer(buffer, [self device], offset, sizeof(MTLDispatchThreadgroupsIndirectArguments));
   [self bgRecordDispatch:MTLSizeMake(0, 0, 0) threadsPerThreadgroup:size indirectBuffer:buffer indirectOffset:offset];
}
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)size
{
   MTLSize g = MTLSizeMake((threads.width + size.width - 1) / size.width, (threads.height + size.height - 1) / size.height,
                           (threads.depth + size.depth - 1) / size.depth);
   [self dispatchThreadgroups:g threadsPerThreadgroup:size];   // non-uniform tail threads run too; kernels guard with gid < n
}
- (void)memoryBarrierWithScope:(NSUInteger)scope
{
   (void)scope;
   BGWork *work = [[[BGWork alloc] init] autorelease];
   work->kind = BG_WORK_BARRIER;
   [_cb bgRecord:work];
}
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count
{
   for (NSUInteger i = 0; i < count; i++) [_cb bgUseResource:resources[i]];
   [self memoryBarrierWithScope:0];
}
- (void)endEncoding { [super endEncoding]; }
@end

@implementation BGMTLBlitEncoder
- (instancetype)initWithBGCommandBuffer:(BGMTLCommandBuffer *)cb
{
   self = [super initWithCommandBuffer:cb];
   if (!self) return nil;
   _cb = cb;
   return self;
}
- (id)device { return [_cb device]; }
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so toBuffer:(id)dst destinationOffset:(NSUInteger)doff size:(NSUInteger)size
{
   BGWork *w = [[[BGWork alloc] init] autorelease];
   w->kind = BG_WORK_COPY; w->src = [src retain]; w->dst = [dst retain]; w->src_off = so; w->dst_off = doff; w->size = size;
   [_cb bgRecord:w];
}
- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value
{
   BGWork *w = [[[BGWork alloc] init] autorelease];
   w->kind = BG_WORK_FILL; w->dst = [buffer retain]; w->dst_off = range.location; w->size = range.length; w->fill = value;
   [_cb bgRecord:w];
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size
             toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg
{
   BGWork *w = [[[BGWork alloc] init] autorelease];
   w->kind = BG_WORK_TEXCOPY; w->src = [src retain]; w->dst = [dst retain];
   w->t_sslice = ss; w->t_slevel = sl; w->t_dslice = ds; w->t_dlevel = dl;
   w->t_sorg[0] = so.x; w->t_sorg[1] = so.y; w->t_sorg[2] = so.z; w->t_dorg[0] = dorg.x; w->t_dorg[1] = dorg.y; w->t_dorg[2] = dorg.z;
   w->t_size[0] = size.width; w->t_size[1] = size.height; w->t_size[2] = size.depth;
   [_cb bgRecord:w];
}
- (void)copyFromTexture:(id)src toTexture:(id)dst
{
   NSUInteger levels = [(id<MTLTexture>)src mipmapLevelCount], slices = [(id<MTLTexture>)src arrayLength];
   if (slices < 1) slices = 1;
   for (NSUInteger l = 0; l < levels; l++) {
      MTLSize sz = MTLSizeMake(MAX(1, [(id<MTLTexture>)src width] >> l), MAX(1, [(id<MTLTexture>)src height] >> l), MAX(1, [(id<MTLTexture>)src depth] >> l));
      for (NSUInteger s = 0; s < slices; s++)
         [self copyFromTexture:src sourceSlice:s sourceLevel:l sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:sz
                     toTexture:dst destinationSlice:s destinationLevel:l destinationOrigin:MTLOriginMake(0, 0, 0)];
   }
}
- (void)copyFromBuffer:(id)buf sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)size
             toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg
{
   BGWork *w = [[[BGWork alloc] init] autorelease];
   w->kind = BG_WORK_BUF2TEX; w->src = [buf retain]; w->dst = [dst retain]; w->src_off = so; w->t_bpr = bpr; w->t_bpi = bpi;
   w->t_dslice = ds; w->t_dlevel = dl; w->t_dorg[0] = dorg.x; w->t_dorg[1] = dorg.y; w->t_dorg[2] = dorg.z;
   w->t_size[0] = size.width; w->t_size[1] = size.height; w->t_size[2] = size.depth;
   [_cb bgRecord:w];
}
- (void)copyFromBuffer:(id)buf sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)size
             toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg options:(NSUInteger)opt
{
   (void)opt;
   [self copyFromBuffer:buf sourceOffset:so sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:size toTexture:dst destinationSlice:ds destinationLevel:dl destinationOrigin:dorg];
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size
               toBuffer:(id)buf destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi
{
   BGWork *w = [[[BGWork alloc] init] autorelease];
   w->kind = BG_WORK_TEX2BUF; w->src = [src retain]; w->dst = [buf retain]; w->dst_off = doff; w->t_bpr = bpr; w->t_bpi = bpi;
   w->t_sslice = ss; w->t_slevel = sl; w->t_sorg[0] = so.x; w->t_sorg[1] = so.y; w->t_sorg[2] = so.z;
   w->t_size[0] = size.width; w->t_size[1] = size.height; w->t_size[2] = size.depth;
   [_cb bgRecord:w];
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size
               toBuffer:(id)buf destinationOffset:(NSUInteger)doff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi options:(NSUInteger)opt
{
   (void)opt;
   [self copyFromTexture:src sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:size toBuffer:buf destinationOffset:doff destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
}
- (void)synchronizeResource:(id)r { (void)r; }
- (void)synchronizeTexture:(id)t slice:(NSUInteger)s level:(NSUInteger)l { (void)t; (void)s; (void)l; }
- (void)generateMipmapsForTexture:(id)t
{
   BGWork *w = [[[BGWork alloc] init] autorelease];
   w->kind = BG_WORK_MIPMAPS; w->dst = [t retain];
   [_cb bgRecord:w];
}
- (void)optimizeContentsForGPUAccess:(id)t { (void)t; }
- (void)optimizeContentsForCPUAccess:(id)t { (void)t; }
- (void)endEncoding { [super endEncoding]; }
@end

@implementation BGMTLTexture
+ (void)load { ensure_protocol(self, "MTLTexture"); ensure_protocol(self, "MTLTextureImplementation"); }
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLTextureDescriptor *)d
                         buffer:(BGMTLBuffer *)buffer offset:(NSUInteger)offset rowBytes:(NSUInteger)rowBytes
{
   self = [super init];
   if (!self) return nil;
   if (!d || !buffer || [buffer device] != device || d.cpuCacheMode > MTLCPUCacheModeWriteCombined) {
      [self release]; return nil;
   }
   _shape = (struct rwa_texture_shape){
      .pixel_format = d.pixelFormat, .type = d.textureType, .width = d.width,
      .height = d.height, .depth = d.depth, .array_length = d.arrayLength,
      .mip_levels = d.mipmapLevelCount, .sample_count = d.sampleCount, .usage = d.usage,
   };
   char why[256] = {0};
   bg_lock();
   _tex = rwa_texture_from_buffer([buffer rwaBuffer], offset, rowBytes, &_shape, why, sizeof(why));
   bg_unlock();
   if (!_tex) { bg_log_error("buffer texture alias: %s", why); [self release]; return nil; }
   _owner = [device retain];
   _linSrc = [buffer retain];
   _linOff = offset;
   _linBpr = rowBytes;
   _options = d.resourceOptions;
   return self;
}
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLTextureDescriptor *)d
{
   return [self initWithBGDevice:device descriptor:d iosurface:NULL plane:0];
}
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLTextureDescriptor *)d iosurface:(void *)surface plane:(NSUInteger)plane
{
   return [self initWithBGDevice:device descriptor:d iosurface:surface plane:plane memory:NULL length:0];
}
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLTextureDescriptor *)d iosurface:(void *)surface plane:(NSUInteger)plane memory:(void *)memory length:(NSUInteger)length
{
   self = [super init];
   if (!self) return nil;
   if (![device rwa] || !d) { [self release]; return nil; }
   _shape.pixel_format = (unsigned)[d pixelFormat];
   _shape.type = (unsigned)[d textureType];
   _shape.width = (unsigned)[d width];
   _shape.height = (unsigned)[d height];
   _shape.depth = (unsigned)[d depth];
   _shape.array_length = (unsigned)[d arrayLength];
   _shape.mip_levels = (unsigned)[d mipmapLevelCount];
   _shape.sample_count = (unsigned)[d sampleCount];
   _shape.usage = (unsigned)[d usage];
   _rotation = [d rotation];
   _framebufferOnly = d.framebufferOnly;
   _options = d.resourceOptions;
   if ((d.storageMode != MTLStorageModeShared && d.storageMode != MTLStorageModePrivate && d.storageMode != MTLStorageModeMemoryless) ||
       (d.cpuCacheMode != MTLCPUCacheModeDefaultCache && d.cpuCacheMode != MTLCPUCacheModeWriteCombined)) {
      [self release]; return nil;
   }
   char why[512] = { 0 };
   if (surface) {
      IOSurfaceRef ioSurface = (IOSurfaceRef)surface;
      struct rwa_texture_shape physicalShape = _shape;
      if (_rotation & 1) {
         physicalShape.width = _shape.height;
         physicalShape.height = _shape.width;
      }
      CFDictionaryRef properties = IOSurfaceCopyValue(ioSurface, kIOSurfaceCreationProperties);
      _shareable = properties && CFDictionaryContainsKey(properties, kMetalRegistryID);
      if (properties) CFRelease(properties);
      bg_lock();
      if (_shareable) {
         NSUInteger allocationSize = IOSurfaceGetAllocSize(ioSurface);
         struct rwa_buffer *backing = rwa_buffer_from_memory([device rwa],
            IOSurfaceGetBaseAddress(ioSurface), allocationSize, why, sizeof(why));
         if (backing) {
            _tex = rwa_texture_from_heap(backing, 0, allocationSize, &physicalShape, why, sizeof(why));
            rwa_buffer_destroy(backing);
         }
      } else {
         _shape.usage |= MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
         physicalShape.usage = _shape.usage;
         unsigned offset = 0, rowBytes = 0;
         if (IOSurfaceGetPlaneCount(ioSurface)) {
            offset = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(ioSurface, plane) - (uint8_t *)IOSurfaceGetBaseAddress(ioSurface);
            rowBytes = IOSurfaceGetBytesPerRowOfPlane(ioSurface, plane);
         }
         _tex = rwa_texture_from_surface([device rwa], &physicalShape, (int)IOSurfaceGetID(ioSurface), offset, rowBytes, why, sizeof(why));
      }
      if (_tex && _rotation) {
         _physicalTexture = _tex;
         _tex = rwa_texture_create([device rwa], &_shape, why, sizeof(why));
      }
      bg_unlock();
      _surface = CFRetain(surface);
      _plane = plane;
   } else if (memory) {
      bg_lock();
      _tex = rwa_texture_from_memory([device rwa], &_shape, memory, length,
                                    0, why, sizeof(why));
      bg_unlock();
   } else {
      bg_lock();
      _tex = rwa_texture_create([device rwa], &_shape, why, sizeof(why));
      bg_unlock();
   }
   if (!_tex) { bg_log_error("texture refused: %s", why); [self release]; return nil; }
   _owner = [device retain];
   return self;
}
- (void)dealloc
{
   bg_lock();
   if (_tex) rwa_texture_destroy(_tex);
   if (_physicalTexture) rwa_texture_destroy(_physicalTexture);
   bg_unlock();
   if (_surface) CFRelease(_surface);
   [_linSrc release];
   [_parent release];
   if (_ncDealloc) { _ncDealloc((void *)_ncBytes, _ncLength); Block_release(_ncDealloc); }
   [_owner release];
   [super dealloc];
}
- (void *)iosurface { return (void *)_surface; }
- (NSUInteger)iosurfacePlane { return _plane; }
- (id)newSharedTextureHandle
{
   return _shareable ? [[MTLSharedTextureHandle alloc] initWithIOSurface:(IOSurfaceRef)_surface label:[self label]] : nil;
}
- (BOOL)isDrawable { return _surface != NULL; }
- (struct rwa_texture *)rwaTextureSampled
{
   bg_lock();
   @try { return [self rwaTextureSampledLocked]; }
   @finally { bg_unlock(); }
}

- (struct rwa_texture *)rwaTextureSampledLocked
{
   // Decoded working textures belong to each import, so every import tracks its own seed.
   if (_parent) [_parent rwaTextureSampledLocked];
   if (_surface && _tex) {
      uint32_t seed = IOSurfaceGetSeed((IOSurfaceRef)_surface);
      if (!_surfaceSeedValid || _surfaceSeed != seed) {
         if (rwa_texture_invalidate_surface(_tex) != 0)
            [NSException raise:NSInternalInconsistencyException format:@"Could not synchronize IOSurface texture"];
         _surfaceSeed = seed;
         _surfaceSeedValid = YES;
      }
   }
   return [self rwaTexture];
}

- (struct rwa_texture *)rwaTexture
{
   return _tex;
}
- (id)device { return _owner; }
- (NSUInteger)width { return _shape.width; }
- (NSUInteger)height { return _shape.height; }
- (NSUInteger)depth { return _shape.depth; }
- (NSUInteger)mipmapLevelCount { return _shape.mip_levels; }
- (NSUInteger)arrayLength { return _shape.array_length; }
- (NSUInteger)sampleCount { return _shape.sample_count; }
- (NSUInteger)pixelFormat { return _shape.pixel_format; }
- (NSUInteger)textureType { return _shape.type; }
- (NSUInteger)usage { return _shape.usage; }
- (BOOL)isFramebufferOnly { return _parent ? [_parent isFramebufferOnly] : _framebufferOnly; }
- (NSUInteger)rotation { return _parent ? [_parent rotation] : _rotation; }
- (int)bgRotateSurface:(BOOL)load reason:(char *)why size:(size_t)whySize
{
   if (_parent) return [_parent bgRotateSurface:load reason:why size:whySize];
   return rwa_texture_rotate_surface(_tex, _physicalTexture, _rotation, load, why, whySize);
}
- (void)bgBeginGPUUse { [super bgBeginGPUUse]; [_parent bgBeginGPUUse]; [_linSrc bgBeginGPUUse]; }
- (void)bgEndGPUUse { [super bgEndGPUUse]; [_parent bgEndGPUUse]; [_linSrc bgEndGPUUse]; }
- (BOOL)isComplete { return [super isComplete] && (!_parent || [_parent isComplete]) && (!_linSrc || [_linSrc isComplete]); }
- (void)waitUntilComplete { [super waitUntilComplete]; [_parent waitUntilComplete]; [_linSrc waitUntilComplete]; }
- (id)parentTexture { return _parent; }
- (NSUInteger)parentRelativeLevel { return _parentLevel; }
- (NSUInteger)parentRelativeSlice { return _parentSlice; }
- (instancetype)initWithParent:(BGMTLTexture *)parent format:(NSUInteger)format type:(NSUInteger)type levels:(NSRange)levels slices:(NSRange)slices
{
   return [self initWithParent:parent format:format type:type levels:levels slices:slices compressed:NO];
}
- (instancetype)initWithParent:(BGMTLTexture *)parent format:(NSUInteger)format type:(NSUInteger)type levels:(NSRange)levels slices:(NSRange)slices compressed:(BOOL)compressed
{
   self = [super init];
   if (!self) return nil;
   char why[256] = {0};
   bg_lock();
   _tex = compressed ? rwa_texture_compressed_view(parent->_tex, format, type, levels.location,
                                                  slices.location, why, sizeof(why)) :
      rwa_texture_view(parent->_tex, format, type, levels.location, levels.length,
                        slices.location, slices.length, why, sizeof(why));
   bg_unlock();
   if (!_tex) { bg_log_error("texture view: %s", why); [self release]; return nil; }
   _owner = [parent->_owner retain];
   _parent = [parent retain];
   _parentLevel = levels.location;
   _parentSlice = slices.location;
   _shape = *rwa_texture_get_shape(_tex);
   _options = parent->_options;
   _surface = parent->_surface ? CFRetain(parent->_surface) : NULL;
   _plane = parent->_plane;
   return self;
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)format
{
   NSUInteger slices = _shape.array_length * (_shape.type == MTLTextureTypeCube || _shape.type == MTLTextureTypeCubeArray ? 6 : 1);
   return [self newTextureViewWithPixelFormat:format textureType:_shape.type
      levels:NSMakeRange(0, _shape.mip_levels) slices:NSMakeRange(0, slices)];
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)format textureType:(NSUInteger)type levels:(NSRange)levels slices:(NSRange)slices
{
   return [[BGMTLTexture alloc] initWithParent:self format:format type:type levels:levels slices:slices];
}
- (id)newCompressedTextureViewWithPixelFormat:(NSUInteger)format textureType:(NSUInteger)type level:(NSUInteger)level slice:(NSUInteger)slice
{
   return [[BGMTLTexture alloc] initWithParent:self format:format type:type
      levels:NSMakeRange(level, 1) slices:NSMakeRange(slice, 1) compressed:YES];
}
- (id)buffer { return _linSrc; }
- (NSUInteger)bufferOffset { return _linOff; }
- (NSUInteger)bufferBytesPerRow { return _linBpr; }
- (NSUInteger)storageMode { return (_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift; }
- (NSUInteger)cpuCacheMode { return _options & MTLResourceCPUCacheModeMask; }
- (NSUInteger)resourceOptions { return _options; }
- (NSUInteger)hazardTrackingMode { return (_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift; }
- (NSUInteger)allocatedSize { return rwa_texture_allocated_size(_tex); }
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
- (id)heap { return nil; }
- (BOOL)isAliasable { return NO; }
- (NSUInteger)protectionOptions { return 0; }
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes
          bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi
{
   unsigned o[3] = { (unsigned)r.origin.x, (unsigned)r.origin.y, (unsigned)r.origin.z };
   unsigned sz[3] = { (unsigned)r.size.width, (unsigned)r.size.height, (unsigned)r.size.depth };
   char why[256] = { 0 };
   bg_lock();
   int result = rwa_texture_write_strided(_tex, (unsigned)level, (unsigned)slice, o, sz, bytes, bpr, bpi, why, sizeof(why));
   bg_unlock();
   if (result) [NSException raise:NSInvalidArgumentException format:@"Texture upload failed: %s", why];
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr
{
   [self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bpr bytesPerImage:0];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi fromRegion:(MTLRegion)r
     mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
   unsigned o[3] = { (unsigned)r.origin.x, (unsigned)r.origin.y, (unsigned)r.origin.z };
   unsigned sz[3] = { (unsigned)r.size.width, (unsigned)r.size.height, (unsigned)r.size.depth };
   char why[256] = { 0 };
   bg_lock();
   int result = rwa_texture_read_strided(_tex, (unsigned)level, (unsigned)slice, o, sz, bytes, bpr, bpi, why, sizeof(why));
   bg_unlock();
   if (result) [NSException raise:NSInvalidArgumentException format:@"Texture readback failed: %s", why];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level
{
   [self getBytes:bytes bytesPerRow:bpr bytesPerImage:0 fromRegion:r mipmapLevel:level slice:0];
}
@end

@implementation BGMTLSampler
+ (void)load { ensure_protocol(self, "MTLSamplerState"); }
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLSamplerDescriptor *)d
{
   self = [super initWithDevice:device samplerDescriptor:d];
   if (!self) return nil;
   struct rwa_sampler_state st;
   memset(&st, 0, sizeof(st));
   st.address[0] = (unsigned)[d sAddressMode]; st.address[1] = (unsigned)[d tAddressMode]; st.address[2] = (unsigned)[d rAddressMode];
   st.min_filter = (unsigned)[d minFilter]; st.mag_filter = (unsigned)[d magFilter]; st.mip_filter = (unsigned)[d mipFilter];
   st.compare_function = (unsigned)[d compareFunction];
   st.max_anisotropy = (unsigned)[d maxAnisotropy];
   st.normalized_coordinates = [d normalizedCoordinates];
   st.lod_min = [d lodMinClamp]; st.lod_max = [d lodMaxClamp];
   char why[256] = { 0 };
   bg_lock();
   _smp = rwa_sampler_create([device rwa], &st, why, sizeof(why));
   bg_unlock();
   if (!_smp) { bg_log_error("sampler refused: %s", why); [self release]; return nil; }
   _owner = device;
   _descriptor = [d copy];
   return self;
}
- (void)dealloc { [_descriptor release]; bg_lock(); if (_smp) rwa_sampler_destroy(_smp); bg_unlock(); [super dealloc]; }
- (struct rwa_sampler *)rwaSampler { return _smp; }
- (id)bgSamplerWithLodMin:(float)minimum max:(float)maximum
{
   MTLSamplerDescriptor *descriptor = [[_descriptor copy] autorelease];
   descriptor.lodMinClamp = minimum;
   descriptor.lodMaxClamp = maximum;
   return [[[BGMTLSampler alloc] initWithBGDevice:_owner descriptor:descriptor] autorelease];
}
- (id)device { return _owner; }
@end

@implementation BGMTLDepthStencil
+ (void)load { ensure_protocol(self, "MTLDepthStencilState"); }
- (instancetype)initWithBGDevice:(BGMTLDevice *)device descriptor:(MTLDepthStencilDescriptor *)d
{
   self = [super initWithDevice:device depthStencilDescriptor:d];
   if (!self) return nil;
   struct rwa_depth_stencil_state st;
   memset(&st, 0, sizeof(st));
   st.depth_compare_function = (unsigned)[d depthCompareFunction];
   st.depth_write_enabled = [d isDepthWriteEnabled];
   MTLStencilDescriptor *f = [d frontFaceStencil], *b = [d backFaceStencil];
   st.front = (struct rwa_stencil_face){ (unsigned)[f stencilCompareFunction], (unsigned)[f stencilFailureOperation], (unsigned)[f depthFailureOperation],
                                         (unsigned)[f depthStencilPassOperation], (unsigned)[f readMask], (unsigned)[f writeMask] };
   st.back = (struct rwa_stencil_face){ (unsigned)[b stencilCompareFunction], (unsigned)[b stencilFailureOperation], (unsigned)[b depthFailureOperation],
                                        (unsigned)[b depthStencilPassOperation], (unsigned)[b readMask], (unsigned)[b writeMask] };
   char why[256] = { 0 };
   bg_lock();
   _ds = rwa_depth_stencil_create([device rwa], &st, why, sizeof(why));
   bg_unlock();
   if (!_ds) { bg_log_error("depth/stencil state refused: %s", why); [self release]; return nil; }
   _owner = device;
   _readsDepth = st.depth_compare_function != MTLCompareFunctionAlways;
   _writesDepth = st.depth_write_enabled;
   _readsStencil = f.stencilCompareFunction != MTLCompareFunctionAlways || b.stencilCompareFunction != MTLCompareFunctionAlways;
   _writesStencil = f.writeMask || b.writeMask;
   return self;
}
- (void)dealloc { bg_lock(); if (_ds) rwa_depth_stencil_destroy(_ds); bg_unlock(); [super dealloc]; }
- (struct rwa_depth_stencil *)rwaState { return _ds; }
- (id)device { return _owner; }
- (BOOL)readsDepth { return _readsDepth; }
- (BOOL)writesDepth { return _writesDepth; }
- (BOOL)readsStencil { return _readsStencil; }
- (BOOL)writesStencil { return _writesStencil; }
@end

@implementation BGMTLRenderPipeline
+ (void)load { ensure_protocol(self, "MTLRenderPipelineState"); }
- (void)dealloc { bg_lock(); if (_render) rwa_render_destroy(_render); bg_unlock(); [super dealloc]; }
- (id)device { return _owner; }
@end

@implementation BGMTLRenderEncoder
- (instancetype)initWithBGCommandBuffer:(BGMTLCommandBuffer *)cb descriptor:(MTLRenderPassDescriptor *)d
{
   self = [super initWithCommandBuffer:cb];
   if (!self) return nil;
   _cb = cb;
   _visibilityBuffer = [d.visibilityResultBuffer retain];
   _scratch = [[NSMutableArray alloc] init];
   for (unsigned i = 0; i < 8; i++) {
      MTLRenderPassColorAttachmentDescriptor *a = [[d colorAttachments] objectAtIndexedSubscript:i];
      if (!a || ![a texture]) continue;
      MTLTextureType attachmentType = [[a texture] sampleCount] > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
      NSUInteger slice = [a slice] + [a depthPlane];
      _color[i] = [[BGMTLTexture alloc] initWithParent:[a texture] format:[[a texture] pixelFormat]
         type:attachmentType levels:NSMakeRange([a level], 1) slices:NSMakeRange(slice, 1)];
      _storeActions[i] = [a storeAction];
      if ([a resolveTexture])
         _resolve[i] = [[BGMTLTexture alloc] initWithParent:[a resolveTexture] format:[[a resolveTexture] pixelFormat]
            type:MTLTextureType2D levels:NSMakeRange([a resolveLevel], 1) slices:NSMakeRange([a resolveSlice] + [a resolveDepthPlane], 1)];
      _ncolor = i + 1;
      if ([(BGMTLTexture *)[a texture] rotation] && [a loadAction] == MTLLoadActionLoad) {
         BGWork *work = [[[BGWork alloc] init] autorelease];
         work->kind = BG_WORK_ROTATION_LOAD;
         work->src = [[a texture] retain];
         [_cb bgRecord:work];
      }
      if ([a loadAction] == MTLLoadActionClear) {
         MTLClearColor c = [a clearColor];
         _clear_mask |= 1u << i;
         _clear_vals[i][0] = (float)c.red; _clear_vals[i][1] = (float)c.green; _clear_vals[i][2] = (float)c.blue; _clear_vals[i][3] = (float)c.alpha;
      } else if ([a loadAction] == MTLLoadActionDontCare && ![(BGMTLTexture *)[a texture] iosurface]) {
         // CoreAnimation blends rounded masks against zeroed private tiles.
         _clear_mask |= 1u << i;
         _clear_vals[i][0] = _clear_vals[i][1] = _clear_vals[i][2] = _clear_vals[i][3] = 0.0f;
      }
   }
   MTLRenderPassDepthAttachmentDescriptor *da = [d depthAttachment];
   _depthStoreAction = da.storeAction;
   if (da && [da texture]) {
      _depth = [[BGMTLTexture alloc] initWithParent:[da texture] format:[[da texture] pixelFormat]
         type:[[da texture] sampleCount] > 1 ? MTLTextureType2DMultisample : MTLTextureType2D
         levels:NSMakeRange([da level], 1) slices:NSMakeRange([da slice] + [da depthPlane], 1)];
      if ([da loadAction] == MTLLoadActionClear) { _clear_depth_v = (float)[da clearDepth]; _clear_depth_pending = YES; }
   }
   MTLRenderPassStencilAttachmentDescriptor *sa = [d stencilAttachment];
   _stencilStoreAction = sa.storeAction;
   if (sa && [sa texture]) {
      if (!_depth) _depth = [[BGMTLTexture alloc] initWithParent:[sa texture] format:[[sa texture] pixelFormat]
         type:[[sa texture] sampleCount] > 1 ? MTLTextureType2DMultisample : MTLTextureType2D
         levels:NSMakeRange([sa level], 1) slices:NSMakeRange([sa slice] + [sa depthPlane], 1)];
      if ([sa loadAction] == MTLLoadActionClear) { _clear_stencil_v = (unsigned)[sa clearStencil]; _clear_stencil_pending = YES; }
   }
   if (da.texture && sa.texture && (da.texture != sa.texture || da.level != sa.level || da.slice != sa.slice || da.depthPlane != sa.depthPlane)) {
      _depthSource = _depth;
      _stencilSource = [[BGMTLTexture alloc] initWithParent:sa.texture format:sa.texture.pixelFormat
         type:sa.texture.sampleCount > 1 ? MTLTextureType2DMultisample : MTLTextureType2D
         levels:NSMakeRange(sa.level, 1) slices:NSMakeRange(sa.slice + sa.depthPlane, 1)];
      MTLTextureDescriptor *combined = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
         width:[_depthSource width] height:[_depthSource height] mipmapped:NO];
      combined.textureType = [_depthSource textureType];
      combined.sampleCount = [(id<MTLTexture>)_depthSource sampleCount];
      combined.storageMode = MTLStorageModePrivate;
      combined.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
      _depth = [[_cb device] newTextureWithDescriptor:combined];
      if (!_depth) { [self release]; return nil; }
      if (da.loadAction == MTLLoadActionLoad) {
         BGWork *work = [[[BGWork alloc] init] autorelease];
         work->kind = BG_WORK_ASPECT_COPY; work->clear_mask = 1;
         work->src = [_depthSource retain]; work->dst = [_depth retain];
         [_cb bgRecord:work];
      }
      if (sa.loadAction == MTLLoadActionLoad) {
         BGWork *work = [[[BGWork alloc] init] autorelease];
         work->kind = BG_WORK_ASPECT_COPY; work->clear_mask = 2;
         work->src = [_stencilSource retain]; work->dst = [_depth retain];
         [_cb bgRecord:work];
      }
   }
   // Empty passes still apply attachment clears.
   if (_clear_mask || _clear_depth_pending || _clear_stencil_pending) {
      BGWork *w = [[[BGWork alloc] init] autorelease];
      w->kind = BG_WORK_CLEAR;
      w->color_count = _ncolor;
      for (unsigned i = 0; i < _ncolor; i++) w->color[i] = [_color[i] retain];
      w->clear_mask = _clear_mask;
      memcpy(w->clear_vals, _clear_vals, sizeof(_clear_vals));
      w->depth = [_depth retain];
      if (_clear_depth_pending) { w->clear_depth_set = YES; w->clear_depth = _clear_depth_v; }
      if (_clear_stencil_pending) { w->clear_stencil_set = YES; w->clear_stencil = _clear_stencil_v; }
      _clear_depth_pending = _clear_stencil_pending = NO;
      _clear_mask = 0;
      [_cb bgRecord:w];
   }
   return self;
}
- (void)dealloc
{
   [_visibilityBuffer release];
   [_pipeline release];
   for (unsigned i = 0; i < BG_MAX_BINDINGS; i++) { [_vbuf[i] release]; [_fbuf[i] release]; }
   for (unsigned i = 0; i < BG_MAX_TEX; i++) { [_tex[i] release]; [_smp[i] release]; }
   for (unsigned i = 0; i < 8; i++) { [_color[i] release]; [_resolve[i] release]; }
   for (unsigned i = 0; i < BG_MAX_TEX; i++) { [_vertexTextures[i] release]; [_vertexSamplers[i] release]; }
   [_scratch release]; [_depth release]; [_depth_state release];
   [_depthSource release]; [_stencilSource release];
   [super dealloc];
}
- (id)device { return [_cb device]; }
- (void)setRenderPipelineState:(id)s
{
   bg_replace_object((id *)&_pipeline, s);
}
- (void)setVertexBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i
{ if (i < BG_MAX_BINDINGS) { bg_replace_object(&_vbuf[i], b); _voff[i] = o; if (i + 1 > _vhigh) _vhigh = (unsigned)i + 1; } }
- (void)setFragmentBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i
{ if (i < BG_MAX_BINDINGS) { bg_replace_object(&_fbuf[i], b); _foff[i] = o; if (i + 1 > _fhigh) _fhigh = (unsigned)i + 1; } }
// CoreAnimation binds a buffer once per pass and then only moves the offset between draws
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { if (i < BG_MAX_BINDINGS) _voff[i] = o; }
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { if (i < BG_MAX_BINDINGS) _foff[i] = o; }
- (void)setVertexBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r
{ for (NSUInteger k = 0; k < r.length; k++) [self setVertexBuffer:b[k] offset:o[k] atIndex:r.location + k]; }
- (void)setFragmentBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r
{ for (NSUInteger k = 0; k < r.length; k++) [self setFragmentBuffer:b[k] offset:o[k] atIndex:r.location + k]; }
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)l atIndex:(NSUInteger)i
{
   id b = [[(BGMTLDevice *)[self device] bgNewInlineBufferWithBytes:bytes length:l] autorelease];
   if (b) { [_scratch addObject:b]; [self setVertexBuffer:b offset:0 atIndex:i]; }
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)l atIndex:(NSUInteger)i
{
   id b = [[(BGMTLDevice *)[self device] bgNewInlineBufferWithBytes:bytes length:l] autorelease];
   if (b) { [_scratch addObject:b]; [self setFragmentBuffer:b offset:0 atIndex:i]; }
}
- (void)setFragmentTexture:(id)t atIndex:(NSUInteger)i { if (i < BG_MAX_TEX) { bg_replace_object(&_tex[i], t); if (i + 1 > _thigh) _thigh = (unsigned)i + 1; } }
- (void)setFragmentSamplerState:(BGMTLSampler *)sampler lodMinClamp:(float)minimum lodMaxClamp:(float)maximum atIndex:(NSUInteger)index
{ [self setFragmentSamplerState:[sampler bgSamplerWithLodMin:minimum max:maximum] atIndex:index]; }
- (void)setFragmentSamplerStates:(const id *)samplers lodMinClamps:(const float *)minimum lodMaxClamps:(const float *)maximum withRange:(NSRange)range
{ for (NSUInteger i = 0; i < range.length; i++) [self setFragmentSamplerState:samplers[i] lodMinClamp:minimum[i] lodMaxClamp:maximum[i] atIndex:range.location + i]; }
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)i { if (i < BG_MAX_TEX) { bg_replace_object(&_smp[i], s); if (i + 1 > _shigh) _shigh = (unsigned)i + 1; } }
- (void)setFragmentTexture:(id)texture atTextureIndex:(NSUInteger)textureIndex samplerState:(id)sampler atSamplerIndex:(NSUInteger)samplerIndex
{
   [self setFragmentTexture:texture atIndex:textureIndex];
   [self setFragmentSamplerState:sampler atIndex:samplerIndex];
}
- (void)setVertexTexture:(id)texture atIndex:(NSUInteger)index
{
   bg_replace_object(&_vertexTextures[index], texture);
   _vertexTextureCount = MAX(_vertexTextureCount, (unsigned)index + 1);
}
- (void)setVertexSamplerState:(BGMTLSampler *)sampler lodMinClamp:(float)minimum lodMaxClamp:(float)maximum atIndex:(NSUInteger)index
{ [self setVertexSamplerState:[sampler bgSamplerWithLodMin:minimum max:maximum] atIndex:index]; }
- (void)setVertexSamplerStates:(const id *)samplers lodMinClamps:(const float *)minimum lodMaxClamps:(const float *)maximum withRange:(NSRange)range
{ for (NSUInteger i = 0; i < range.length; i++) [self setVertexSamplerState:samplers[i] lodMinClamp:minimum[i] lodMaxClamp:maximum[i] atIndex:range.location + i]; }
- (void)setVertexSamplerState:(id)sampler atIndex:(NSUInteger)index
{
   bg_replace_object(&_vertexSamplers[index], sampler);
   _vertexSamplerCount = MAX(_vertexSamplerCount, (unsigned)index + 1);
}
- (void)setVertexTextures:(const id *)textures withRange:(NSRange)range
{ for (NSUInteger i = 0; i < range.length; i++) [self setVertexTexture:textures[i] atIndex:range.location + i]; }
- (void)setFragmentTextures:(const id *)textures withRange:(NSRange)range
{ for (NSUInteger i = 0; i < range.length; i++) [self setFragmentTexture:textures[i] atIndex:range.location + i]; }
- (void)setVertexSamplerStates:(const id *)samplers withRange:(NSRange)range
{ for (NSUInteger i = 0; i < range.length; i++) [self setVertexSamplerState:samplers[i] atIndex:range.location + i]; }
- (void)setFragmentSamplerStates:(const id *)samplers withRange:(NSRange)range
{ for (NSUInteger i = 0; i < range.length; i++) [self setFragmentSamplerState:samplers[i] atIndex:range.location + i]; }
- (void)setVisibilityResultMode:(NSUInteger)mode offset:(NSUInteger)offset
{
   _visibilityMode = mode;
   _visibilityOffset = offset;
   if (mode == MTLVisibilityResultModeDisabled) return;
   BGWork *work = [[[BGWork alloc] init] autorelease];
   work->kind = BG_WORK_VISIBILITY_RESET;
   work->visibility_buffer = [_visibilityBuffer retain];
   work->visibility_offset = offset;
   [_cb bgRecord:work];
}
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha
{ _blendColor[0] = red; _blendColor[1] = green; _blendColor[2] = blue; _blendColor[3] = alpha; }
- (void)setViewport:(MTLViewport)v
{
   _range[0] = (float)v.znear; _range[1] = (float)v.zfar; _have_range = YES;
   _viewport[0] = v.originX; _viewport[1] = v.originY;
   _viewport[2] = v.width; _viewport[3] = v.height; _have_viewport = YES;
}
- (void)setDepthStencilState:(id)state { bg_replace_object(&_depth_state, state); }
- (void)setStencilReferenceValue:(uint32_t)v { _stencil_ref[0] = _stencil_ref[1] = v; }
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b { _stencil_ref[0] = f; _stencil_ref[1] = b; }
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp
{ _raster.depth_bias = bias; _raster.slope_scale = slope; _raster.depth_bias_clamp = clamp; }
- (void)setDepthClipMode:(NSUInteger)m { _raster.depth_clip_mode = m <= 1 ? (unsigned)m : UINT_MAX; }
- (void)setScissorRect:(MTLScissorRect)r { _scissor[0] = (unsigned)r.x; _scissor[1] = (unsigned)r.y; _scissor[2] = (unsigned)r.width; _scissor[3] = (unsigned)r.height; _have_scissor = YES; }
- (void)setCullMode:(NSUInteger)m { _raster.cull_mode = m <= 2 ? (unsigned)m : UINT_MAX; }
- (void)setFrontFacingWinding:(NSUInteger)w { _raster.front_winding = w <= 1 ? (unsigned)w : UINT_MAX; }
- (void)setTriangleFillMode:(NSUInteger)m { _raster.fill_mode = m <= 1 ? (unsigned)m : UINT_MAX; }
- (void)setPrimitiveRestartEnabled:(BOOL)enabled
{ [self setPrimitiveRestartEnabled:enabled index:UINT32_MAX]; }
- (void)setPrimitiveRestartEnabled:(BOOL)enabled index:(NSUInteger)index
{ _primitiveRestartMode = enabled ? 2 : 1; _primitiveRestartIndex = (unsigned)index; }

- (void)bgRecordDraw:(NSUInteger)prim start:(NSUInteger)start count:(NSUInteger)count instances:(NSUInteger)inst
        indexBuffer:(id)ib indexType:(NSUInteger)it indexOffset:(NSUInteger)io baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi
     indirectBuffer:(BGMTLBuffer *)indirect indirectOffset:(NSUInteger)offset
{
   if (!indirect && (!count || !inst)) return;
   if (!_pipeline) {
      os_log_error(OS_LOG_DEFAULT, "MaliMetal: draw requires a render pipeline");
      [NSException raise:NSInvalidArgumentException format:@"Draw requires a render pipeline"];
   }
   BGWork *w = [[[BGWork alloc] init] autorelease];
   w->kind = BG_WORK_DRAW;
   w->indirect_buffer = [indirect retain];
   w->indirect_offset = offset;
   w->visibility_buffer = [_visibilityBuffer retain];
   w->visibility_mode = _visibilityMode;
   w->visibility_offset = _visibilityOffset;
   w->render = [_pipeline retain];
   w->vcount = _vhigh > _fhigh ? _vhigh : _fhigh;
   w->count = _fhigh;
   for (unsigned i = 0; i < BG_MAX_BINDINGS; i++) {
      w->vbuffers[i] = [_vbuf[i] retain]; w->voffsets[i] = _voff[i];
      w->buffers[i] = [_fbuf[i] retain]; w->offsets[i] = _foff[i];
   }
   w->vcount = _vhigh;
   for (unsigned i = 0; i < BG_MAX_TEX; i++) {
      w->vertex_textures[i] = [_vertexTextures[i] retain];
      w->vertex_samplers[i] = [_vertexSamplers[i] retain];
   }
   w->vertex_texture_count = _vertexTextureCount;
   w->vertex_sampler_count = _vertexSamplerCount;
   memcpy(w->blend_color, _blendColor, sizeof(_blendColor));
   for (unsigned i = 0; i < BG_MAX_TEX; i++) { w->textures[i] = [_tex[i] retain]; w->samplers[i] = [_smp[i] retain]; }
   w->texture_count = _thigh; w->sampler_count = _shigh;
   w->color_count = _ncolor;
   for (unsigned i = 0; i < _ncolor; i++) w->color[i] = [_color[i] retain];
   w->depth = [_depth retain]; w->depth_state = [_depth_state retain];
   if (_clear_depth_pending) { w->clear_depth_set = YES; w->clear_depth = _clear_depth_v; _clear_depth_pending = NO; }
   if (_clear_stencil_pending) { w->clear_stencil_set = YES; w->clear_stencil = _clear_stencil_v; _clear_stencil_pending = NO; }
   w->stencil_ref[0] = _stencil_ref[0]; w->stencil_ref[1] = _stencil_ref[1];
   if (_have_scissor) { w->have_scissor = YES; memcpy(w->scissor, _scissor, sizeof(_scissor)); }
   if (_have_range) { w->have_range = YES; w->depth_range[0] = _range[0]; w->depth_range[1] = _range[1]; }
   if (_have_viewport) { w->have_viewport = YES; memcpy(w->viewport, _viewport, sizeof(_viewport)); }
   w->raster = _raster;
   w->primitive = prim; w->vstart = start; w->vcount_verts = count; w->instances = inst; w->base_instance = bi;
   w->primitive_restart_mode = _primitiveRestartMode;
   w->primitive_restart_index = _primitiveRestartIndex;
   w->index_buffer = [ib retain]; w->index_type = it; w->index_offset = io; w->base_vertex = bv;
   [_cb bgRecord:w];
}
- (void)drawPrimitives:(NSUInteger)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c
{ [self bgRecordDraw:p start:s count:c instances:1 indexBuffer:nil indexType:0 indexOffset:0 baseVertex:0 baseInstance:0 indirectBuffer:nil indirectOffset:0]; }
- (void)drawPrimitives:(NSUInteger)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)n
{ [self bgRecordDraw:p start:s count:c instances:n indexBuffer:nil indexType:0 indexOffset:0 baseVertex:0 baseInstance:0 indirectBuffer:nil indirectOffset:0]; }
- (void)drawPrimitives:(NSUInteger)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)n baseInstance:(NSUInteger)b
{ [self bgRecordDraw:p start:s count:c instances:n indexBuffer:nil indexType:0 indexOffset:0 baseVertex:0 baseInstance:b indirectBuffer:nil indirectOffset:0]; }
- (void)drawPrimitives:(NSUInteger)primitive indirectBuffer:(BGMTLBuffer *)buffer indirectBufferOffset:(NSUInteger)offset
{
   bgValidateIndirectBuffer(buffer, [self device], offset, sizeof(MTLDrawPrimitivesIndirectArguments));
   [self bgRecordDraw:primitive start:0 count:0 instances:0 indexBuffer:nil indexType:0 indexOffset:0
           baseVertex:0 baseInstance:0 indirectBuffer:buffer indirectOffset:offset];
}
- (void)drawIndexedPrimitives:(NSUInteger)p indexCount:(NSUInteger)c indexType:(NSUInteger)t indexBuffer:(id)b indexBufferOffset:(NSUInteger)o
{ [self bgRecordDraw:p start:0 count:c instances:1 indexBuffer:b indexType:t indexOffset:o baseVertex:0 baseInstance:0 indirectBuffer:nil indirectOffset:0]; }
- (void)drawIndexedPrimitives:(NSUInteger)p indexCount:(NSUInteger)c indexType:(NSUInteger)t indexBuffer:(id)b indexBufferOffset:(NSUInteger)o
                instanceCount:(NSUInteger)n
{ [self bgRecordDraw:p start:0 count:c instances:n indexBuffer:b indexType:t indexOffset:o baseVertex:0 baseInstance:0 indirectBuffer:nil indirectOffset:0]; }
- (void)drawIndexedPrimitives:(NSUInteger)p indexCount:(NSUInteger)c indexType:(NSUInteger)t indexBuffer:(id)b indexBufferOffset:(NSUInteger)o
                instanceCount:(NSUInteger)n baseVertex:(NSInteger)v baseInstance:(NSUInteger)bi
{ [self bgRecordDraw:p start:0 count:c instances:n indexBuffer:b indexType:t indexOffset:o baseVertex:v baseInstance:bi indirectBuffer:nil indirectOffset:0]; }
- (void)drawIndexedPrimitives:(NSUInteger)primitive indexType:(NSUInteger)type indexBuffer:(BGMTLBuffer *)indices
           indexBufferOffset:(NSUInteger)indexOffset indirectBuffer:(BGMTLBuffer *)buffer indirectBufferOffset:(NSUInteger)offset
{
   bgValidateIndirectBuffer(buffer, [self device], offset, sizeof(MTLDrawIndexedPrimitivesIndirectArguments));
   if (![indices isKindOfClass:[BGMTLBuffer class]] || [indices device] != [self device] ||
       (type != MTLIndexTypeUInt16 && type != MTLIndexTypeUInt32))
      [NSException raise:NSInvalidArgumentException format:@"Invalid indirect draw index buffer or type"];
   [self bgRecordDraw:primitive start:0 count:0 instances:0 indexBuffer:indices indexType:type indexOffset:indexOffset
           baseVertex:0 baseInstance:0 indirectBuffer:buffer indirectOffset:offset];
}
- (void)memoryBarrierWithScope:(NSUInteger)scope
{
   (void)scope;
   BGWork *work = [[[BGWork alloc] init] autorelease];
   work->kind = BG_WORK_BARRIER;
   [_cb bgRecord:work];
}
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count
{
   for (NSUInteger i = 0; i < count; i++) [_cb bgUseResource:resources[i]];
   [self memoryBarrierWithScope:0];
}
- (void)memoryBarrierWithScope:(NSUInteger)scope afterStages:(NSUInteger)after beforeStages:(NSUInteger)before
{
   (void)after; (void)before;
   [self memoryBarrierWithScope:scope];
}
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count afterStages:(NSUInteger)after beforeStages:(NSUInteger)before
{
   (void)after; (void)before;
   [self memoryBarrierWithResources:resources count:count];
}
- (void)endEncoding
{
   for (unsigned i = 0; i < _ncolor; i++) {
      if (!_resolve[i] || (_storeActions[i] != MTLStoreActionMultisampleResolve && _storeActions[i] != MTLStoreActionStoreAndMultisampleResolve)) continue;
      BGWork *work = [[[BGWork alloc] init] autorelease];
      work->kind = BG_WORK_RESOLVE;
      work->src = [_color[i] retain];
      work->dst = [_resolve[i] retain];
      [_cb bgRecord:work];
   }
   if (_depthSource && (_depthStoreAction == MTLStoreActionStore || _depthStoreAction == MTLStoreActionStoreAndMultisampleResolve)) {
      BGWork *work = [[[BGWork alloc] init] autorelease];
      work->kind = BG_WORK_ASPECT_COPY; work->clear_mask = 1;
      work->src = [_depth retain]; work->dst = [_depthSource retain];
      [_cb bgRecord:work];
   }
   if (_stencilSource && (_stencilStoreAction == MTLStoreActionStore || _stencilStoreAction == MTLStoreActionStoreAndMultisampleResolve)) {
      BGWork *work = [[[BGWork alloc] init] autorelease];
      work->kind = BG_WORK_ASPECT_COPY; work->clear_mask = 2;
      work->src = [_depth retain]; work->dst = [_stencilSource retain];
      [_cb bgRecord:work];
   }
   for (unsigned i = 0; i < _ncolor; i++) {
      BOOL resolve = _storeActions[i] == MTLStoreActionMultisampleResolve ||
                     _storeActions[i] == MTLStoreActionStoreAndMultisampleResolve;
      BGMTLTexture *targets[] = {resolve ? _resolve[i] : _color[i],
         _storeActions[i] == MTLStoreActionStoreAndMultisampleResolve ? _color[i] : nil};
      for (unsigned t = 0; t < 2; t++) {
         BGMTLTexture *target = targets[t];
         if (!target || _storeActions[i] == MTLStoreActionDontCare) continue;
         BOOL rotated = [target rotation] != 0;
         // Shared packed XR storage and rotated IOSurfaces have render-pass Store conversions.
         if (!rotated && !rwa_texture_format_is_xr((unsigned)[target pixelFormat])) continue;
         BGWork *work = [[[BGWork alloc] init] autorelease];
         work->kind = rotated ? BG_WORK_ROTATION_STORE : BG_WORK_TEXTURE_STORE;
         work->src = [target retain];
         [_cb bgRecord:work];
      }
   }
   [super endEncoding];
}
- (void)setColorStoreAction:(NSUInteger)action atIndex:(NSUInteger)index { _storeActions[index] = action; }
- (void)setDepthStoreAction:(NSUInteger)action { _depthStoreAction = action; }
- (void)setStencilStoreAction:(NSUInteger)action { _stencilStoreAction = action; }
@end

#include "PanfrostConnection.h"

int
bgmtl_gpu_state(unsigned *abi_minor)
{
   struct panfrost_connection connection = {0};
   if (panfrost_connection_open(&connection) != KERN_SUCCESS)
      return -1;
   uint64_t product = 0;
   kern_return_t status = panfrost_connection_parameter(&connection, 0, &product);
   kern_return_t closed = panfrost_connection_close(&connection);
   if (abi_minor) *abi_minor = 1;
   return status == KERN_SUCCESS && closed == KERN_SUCCESS && product == 0x820 ? 1 : -1;
}

id
bgmtl_create_device(void)
{
   if (!getenv("RWA_SOFTWARE") && bgmtl_gpu_state(NULL) != 1) return nil;
   BGMTLDevice *d = [[BGMTLDevice alloc] initWithAcceleratorPort:0];
   if (d && !getenv("RWA_SOFTWARE") && ![d rwa]) {   // a device that cannot reach the GPU (sandbox, no service) is not a device
      bg_log_error("no GPU behind the device: none is made");
      [d release];
      return nil;
   }
   return d;
}

void
bgmtl_render_info(id pipeline, unsigned *vertex_buffers, unsigned *fragment_buffers, unsigned *fragment_textures, unsigned *fragment_samplers)
{
   BGMTLRenderPipeline *p = (BGMTLRenderPipeline *)pipeline;
   *vertex_buffers = p->_info.vertex_buffers; *fragment_buffers = p->_info.fragment_buffers;
   *fragment_textures = p->_info.fragment_textures; *fragment_samplers = p->_info.fragment_samplers;
}
struct rwa_device *
bgmtl_rwa(id device)
{
   return [(BGMTLDevice *)device rwa];
}

#include "bgmtl_arguments.m"

#include "bgmtl_events.m"

#include "bgmtl_heap.m"
