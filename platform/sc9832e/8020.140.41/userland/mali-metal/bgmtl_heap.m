// SPDX-License-Identifier: MIT
@class BGMTLHeap;

@interface BGHeapRange : NSObject {
@public
   NSUInteger offset, size;
}
@end
@implementation BGHeapRange
@end

@interface BGMTLHeap : _MTLObjectWithLabel {
   BGMTLDevice *_owner;
   struct rwa_buffer *_backing;
   NSMutableArray *_ranges;
   NSHashTable *_resources;
   os_unfair_lock _rangeLock;
   NSUInteger _size, _storageMode, _cacheMode, _hazardMode, _type;
}
- (instancetype)initWithDevice:(BGMTLDevice *)device descriptor:(MTLHeapDescriptor *)descriptor;
- (BGHeapRange *)reserveSize:(NSUInteger)size alignment:(NSUInteger)alignment offset:(NSUInteger)offset;
- (void)retireRange:(BGHeapRange *)range;
- (struct rwa_buffer *)backing;
- (void)addResource:(id)resource;
- (void)removeResource:(id)resource;
- (NSArray *)resourceSnapshot;
@end

@interface BGMTLHeapBuffer : BGMTLBuffer {
   BGMTLHeap *_heap;
   BGHeapRange *_range;
   BOOL _aliasable;
}
- (instancetype)initWithHeap:(BGMTLHeap *)heap range:(BGHeapRange *)range
                      length:(NSUInteger)length options:(MTLResourceOptions)options;
@end

@interface BGMTLHeapTexture : BGMTLTexture {
   BGMTLHeap *_heap;
   BGHeapRange *_range;
   NSUInteger _heapOptions;
   BOOL _aliasable;
}
- (instancetype)initWithHeap:(BGMTLHeap *)heap range:(BGHeapRange *)range
                  descriptor:(MTLTextureDescriptor *)descriptor;
@end

static struct rwa_texture_shape
bg_heap_shape(MTLTextureDescriptor *descriptor)
{
   return (struct rwa_texture_shape){
      .pixel_format = descriptor.pixelFormat, .type = descriptor.textureType,
      .width = descriptor.width, .height = descriptor.height, .depth = descriptor.depth,
      .array_length = descriptor.arrayLength, .mip_levels = descriptor.mipmapLevelCount,
      .sample_count = descriptor.sampleCount, .usage = descriptor.usage,
   };
}

static BOOL
bg_heap_align(NSUInteger value, NSUInteger alignment, NSUInteger *result)
{
   if (!alignment || (alignment & (alignment - 1)) || value > NSUIntegerMax - (alignment - 1)) return NO;
   *result = (value + alignment - 1) & ~(alignment - 1);
   return YES;
}

@implementation BGMTLHeap
+ (void)load { ensure_protocol(self, "MTLHeap"); }
- (instancetype)initWithDevice:(BGMTLDevice *)device descriptor:(MTLHeapDescriptor *)descriptor
{
   self = [super init];
   if (!self) return nil;
   _rangeLock = OS_UNFAIR_LOCK_INIT;
   if (!device || !descriptor || !descriptor.size ||
       (descriptor.storageMode != MTLStorageModeShared && descriptor.storageMode != MTLStorageModePrivate) ||
       descriptor.cpuCacheMode > MTLCPUCacheModeWriteCombined ||
       (descriptor.type != MTLHeapTypeAutomatic && descriptor.type != MTLHeapTypePlacement) ||
       !bg_heap_align(descriptor.size, 4096, &_size) || _size > [device maxBufferLength]) {
      [self release]; return nil;
   }
   char why[256] = {0};
   bg_lock();
   _backing = rwa_buffer_create([device rwa], _size, why, sizeof(why));
   bg_unlock();
   if (!_backing) { bg_log_error("heap allocation: %s", why); [self release]; return nil; }
   _owner = [device retain];
   _ranges = [[NSMutableArray alloc] init];
   _resources = [[NSHashTable weakObjectsHashTable] retain];
   _storageMode = descriptor.storageMode;
   _cacheMode = descriptor.cpuCacheMode;
   _hazardMode = descriptor.hazardTrackingMode;
   _type = descriptor.type;
   return self;
}
- (void)dealloc
{
   bg_lock();
   rwa_buffer_destroy(_backing);
   bg_unlock();
   [_ranges release];
   [_resources release];
   [_owner release];
   [super dealloc];
}
- (id)device { return _owner; }
- (NSUInteger)size { return _size; }
- (NSUInteger)storageMode { return _storageMode; }
- (NSUInteger)cpuCacheMode { return _cacheMode; }
- (NSUInteger)hazardTrackingMode { return _hazardMode; }
- (NSUInteger)type { return _type; }
- (struct rwa_buffer *)backing { return _backing; }
- (void)addResource:(id)resource { @synchronized(_resources) { [_resources addObject:resource]; } }
- (void)removeResource:(id)resource { @synchronized(_resources) { [_resources removeObject:resource]; } }
- (NSArray *)resourceSnapshot { @synchronized(_resources) { return [[[_resources allObjects] retain] autorelease]; } }
- (NSUInteger)usedSize
{
   os_unfair_lock_lock(&_rangeLock);
   NSUInteger used = 0, end = 0;
   for (BGHeapRange *range in _ranges) {
      NSUInteger start = MAX(end, range->offset);
      end = MAX(end, range->offset + range->size);
      used += end - start;
   }
   os_unfair_lock_unlock(&_rangeLock);
   return used;
}
- (NSUInteger)currentAllocatedSize { return _size; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
   if (!alignment || (alignment & (alignment - 1))) return 0;
   os_unfair_lock_lock(&_rangeLock);
   NSUInteger cursor = 0, largest = 0, aligned = 0;
   for (BGHeapRange *range in _ranges) {
      if (bg_heap_align(cursor, alignment, &aligned) && aligned <= range->offset)
         largest = MAX(largest, range->offset - aligned);
      cursor = MAX(cursor, range->offset + range->size);
   }
   if (bg_heap_align(cursor, alignment, &aligned) && aligned <= _size)
      largest = MAX(largest, _size - aligned);
   os_unfair_lock_unlock(&_rangeLock);
   return largest;
}
- (BGHeapRange *)reserveSize:(NSUInteger)size alignment:(NSUInteger)alignment offset:(NSUInteger)requested
{
   if (!size || size > _size || !alignment || (alignment & (alignment - 1)) ||
       (requested != NSUIntegerMax && (requested > _size || size > _size - requested))) return nil;
   os_unfair_lock_lock(&_rangeLock);
   NSUInteger offset = requested, insertion = 0;
   if (requested == NSUIntegerMax) {
      offset = 0;
      for (BGHeapRange *range in _ranges) {
         if (!bg_heap_align(offset, alignment, &offset)) { offset = NSUIntegerMax; break; }
         if (offset <= range->offset && size <= range->offset - offset) break;
         offset = range->offset + range->size;
         insertion++;
      }
      if (!bg_heap_align(offset, alignment, &offset)) offset = NSUIntegerMax;
   } else {
      for (BGHeapRange *range in _ranges) {
         if (_type != MTLHeapTypePlacement &&
             offset < range->offset + range->size && range->offset < offset + size) {
            os_unfair_lock_unlock(&_rangeLock); return nil;
         }
         if (range->offset < offset) insertion++;
      }
   }
   if (offset % alignment || offset > _size || size > _size - offset) {
      os_unfair_lock_unlock(&_rangeLock); return nil;
   }
   BGHeapRange *range = [[BGHeapRange alloc] init];
   range->offset = offset;
   range->size = size;
   [_ranges insertObject:range atIndex:insertion];
   os_unfair_lock_unlock(&_rangeLock);
   return range;
}
- (void)retireRange:(BGHeapRange *)range
{
   if (!range) return;
   // Reusing an alias range must follow completion of every submitted use of its BO.
   bg_lock();
   struct rwa_fence *fence = rwa_flush([_owner rwa]);
   bg_unlock();
   char why[256] = {0};
   int result = bg_fence_wait(_owner, fence, why, sizeof(why));
   rwa_fence_release([_owner rwa], fence);
   if (result) [NSException raise:NSInternalInconsistencyException
                           format:@"heap resource fence failed: %s", why];
   os_unfair_lock_lock(&_rangeLock);
   [_ranges removeObjectIdenticalTo:range];
   os_unfair_lock_unlock(&_rangeLock);
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
   if (_type != MTLHeapTypeAutomatic) return nil;
   return [self newBufferWithLength:length options:options offset:NSUIntegerMax];
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset
{
   if ((_type == MTLHeapTypePlacement) != (offset != NSUIntegerMax) ||
       ((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift) != _storageMode ||
       (options & MTLResourceCPUCacheModeMask) != _cacheMode) return nil;
   NSUInteger bytes;
   if (!bg_heap_align(length, 4096, &bytes)) return nil;
   BGHeapRange *range = [self reserveSize:bytes alignment:4096 offset:offset];
   if (!range) return nil;
   BGMTLHeapBuffer *buffer = [[BGMTLHeapBuffer alloc] initWithHeap:self range:range length:length options:options];
   if (!buffer) [self retireRange:range];
   [range release];
   return buffer;
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
   if (_type != MTLHeapTypeAutomatic) return nil;
   return [self newTextureWithDescriptor:descriptor offset:NSUIntegerMax];
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset
{
   if (!descriptor || (_type == MTLHeapTypePlacement) != (offset != NSUIntegerMax) ||
       descriptor.storageMode != _storageMode || descriptor.cpuCacheMode != _cacheMode) return nil;
   struct rwa_texture_shape shape = bg_heap_shape(descriptor);
   size_t bytes, alignment;
   char why[256] = {0};
   bg_lock();
   int result = rwa_heap_texture_size([_owner rwa], &shape, &bytes, &alignment, why, sizeof(why));
   bg_unlock();
   if (result) { bg_log_error("heap texture layout: %s", why); return nil; }
   BGHeapRange *range = [self reserveSize:bytes alignment:alignment offset:offset];
   if (!range) return nil;
   BGMTLHeapTexture *texture = [[BGMTLHeapTexture alloc] initWithHeap:self range:range descriptor:descriptor];
   if (!texture) [self retireRange:range];
   [range release];
   return texture;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
   (void)state;
   return MTLPurgeableStateNonVolatile;
}
@end

@implementation BGMTLHeapBuffer
- (instancetype)initWithHeap:(BGMTLHeap *)heap range:(BGHeapRange *)range
                      length:(NSUInteger)length options:(MTLResourceOptions)options
{
   self = [super init];
   if (!self) return nil;
   char why[256] = {0};
   bg_lock();
   _buf = rwa_buffer_alias([heap backing], range->offset, length, why, sizeof(why));
   bg_unlock();
   if (!_buf) { bg_log_error("heap buffer alias: %s", why); [self release]; return nil; }
   _owner = [[heap device] retain];
   _length = length;
   _options = options;
   _contents = rwa_buffer_map(_buf);
   _heap = [heap retain];
   _range = [range retain];
   [_heap addResource:self];
   return self;
}
- (void)dealloc
{
   [_heap removeResource:self];
   if (!_aliasable) [_heap retireRange:_range];
   [_range release];
   [_heap release];
   [super dealloc];
}
- (id)heap { return _heap; }
- (NSUInteger)heapOffset { return _range->offset; }
- (NSUInteger)allocatedSize { return _range->size; }
- (BOOL)isAliasable { return _aliasable; }
- (NSUInteger)hazardTrackingMode { return [_heap hazardTrackingMode]; }
- (void *)contents { return [_heap storageMode] == MTLStorageModePrivate || _aliasable ? NULL : _contents; }
- (void)makeAliasable
{
   @synchronized(self) {
      if (!_aliasable) { [_heap retireRange:_range]; _aliasable = YES; }
   }
}
- (BOOL)doesAliasResource:(id)other
{
   if (![other respondsToSelector:@selector(heap)] || [other heap] != _heap) return NO;
   NSUInteger offset = [other heapOffset], size = [other allocatedSize];
   return _range->offset < offset + size && offset < _range->offset + _range->size;
}
@end

@implementation BGMTLHeapTexture
- (instancetype)initWithHeap:(BGMTLHeap *)heap range:(BGHeapRange *)range
                  descriptor:(MTLTextureDescriptor *)descriptor
{
   self = [super init];
   if (!self) return nil;
   _shape = bg_heap_shape(descriptor);
   char why[256] = {0};
   bg_lock();
   _tex = rwa_texture_from_heap([heap backing], range->offset, range->size, &_shape, why, sizeof(why));
   bg_unlock();
   if (!_tex) { bg_log_error("heap texture alias: %s", why); [self release]; return nil; }
   _owner = [[heap device] retain];
   _heap = [heap retain];
   _range = [range retain];
   [_heap addResource:self];
   _heapOptions = descriptor.resourceOptions;
   return self;
}
- (void)dealloc
{
   [_heap removeResource:self];
   if (!_aliasable) [_heap retireRange:_range];
   [_range release];
   [_heap release];
   [super dealloc];
}
- (id)heap { return _heap; }
- (NSUInteger)heapOffset { return _range->offset; }
- (NSUInteger)allocatedSize { return _range->size; }
- (NSUInteger)resourceOptions { return _heapOptions; }
- (NSUInteger)storageMode { return [_heap storageMode]; }
- (NSUInteger)cpuCacheMode { return [_heap cpuCacheMode]; }
- (BOOL)isAliasable { return _aliasable; }
- (NSUInteger)hazardTrackingMode { return [_heap hazardTrackingMode]; }
- (void)makeAliasable
{
   @synchronized(self) {
      if (!_aliasable) { [_heap retireRange:_range]; _aliasable = YES; }
   }
}
- (BOOL)doesAliasResource:(id)other
{
   if (![other respondsToSelector:@selector(heap)] || [other heap] != _heap) return NO;
   NSUInteger offset = [other heapOffset], size = [other allocatedSize];
   return _range->offset < offset + size && offset < _range->offset + _range->size;
}
@end

@implementation BGMTLDevice (HeapAllocation)
- (NSMutableDictionary *)copyIOSurfaceSharedTextureProperties:(MTLTextureDescriptor *)descriptor
{
   NSMutableDictionary *properties = [[NSMutableDictionary alloc] init];
   if (descriptor.storageMode != MTLStorageModePrivate) return properties;
   struct rwa_texture_shape shape = bg_heap_shape(descriptor);
   size_t bytes, alignment;
   char why[256] = {0};
   bg_lock();
   int result = rwa_heap_texture_size([self rwa], &shape, &bytes, &alignment, why, sizeof(why));
   bg_unlock();
   if (result) bg_log_error("shared texture layout: %s", why);
   else properties[(id)kIOSurfaceAllocSize] = @(bytes);
   return properties;
}
- (id)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor
{
   return [[BGMTLHeap alloc] initWithDevice:self descriptor:descriptor];
}
@end

@implementation BGMTLComputeEncoder (HeapResidency)
- (void)useHeap:(id<MTLHeap>)heap
{
   if (![heap isKindOfClass:[BGMTLHeap class]] || [heap device] != [_cb device])
      [NSException raise:NSInvalidArgumentException format:@"Heap belongs to a different device"];
   for (id resource in [(BGMTLHeap *)heap resourceSnapshot]) [_cb bgUseResource:resource];
}
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count
{
   if (count && !heaps) [NSException raise:NSInvalidArgumentException format:@"Missing heaps"];
   for (NSUInteger i = 0; i < count; i++) [self useHeap:heaps[i]];
}
@end

@implementation BGMTLRenderEncoder (HeapResidency)
- (void)useHeap:(id<MTLHeap>)heap
{
   if (![heap isKindOfClass:[BGMTLHeap class]] || [heap device] != [_cb device])
      [NSException raise:NSInvalidArgumentException format:@"Heap belongs to a different device"];
   for (id resource in [(BGMTLHeap *)heap resourceSnapshot]) [_cb bgUseResource:resource];
}
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count
{
   if (count && !heaps) [NSException raise:NSInvalidArgumentException format:@"Missing heaps"];
   for (NSUInteger i = 0; i < count; i++) [self useHeap:heaps[i]];
}
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages
{
   (void)stages;
   [self useHeap:heap];
}
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count stages:(MTLRenderStages)stages
{
   (void)stages;
   [self useHeaps:heaps count:count];
}
@end
