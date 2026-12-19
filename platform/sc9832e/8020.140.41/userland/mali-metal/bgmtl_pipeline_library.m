// SPDX-License-Identifier: MIT

@interface _MTLPipelineCache : NSObject
- (instancetype)initWithFilePath:(NSString *)path readOnly:(BOOL)readOnly deviceInfo:(const struct MTLTargetDeviceArch *)info;
- (void)setDisableRunTimeCompilation:(BOOL)disabled;
@end

@interface NSObject (BGPipelineLibrarySPI)
- (id)newLibraryWithFile:(NSString *)path error:(NSError **)error;
- (id)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values
           functionCache:(id)cache error:(NSError **)error;
- (void)setPipelineLibrary:(id)library;
@end

@interface BGMTLDevice (BGPipelineCreation)
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(NSUInteger)options
                               reflection:(id *)reflection error:(NSError **)error;
- (id)newComputePipelineStateWithDescriptor:(id)descriptor options:(NSUInteger)options
                                reflection:(id *)reflection error:(NSError **)error;
@end

typedef struct {
   const uint8_t *bytes;
   NSUInteger length;
} BGPipelineBytes;

static void
bgPipelineLibraryError(NSError **error, NSString *reason)
{
   if (!*error)
      *error = [NSError errorWithDomain:@"BGMTLPipelineLibraryErrorDomain" code:1
                              userInfo:@{NSLocalizedDescriptionKey: reason}];
}

static BGPipelineBytes
bgPipelineTail(BGPipelineBytes data, NSUInteger offset, NSError **error)
{
   if (offset > data.length) {
      bgPipelineLibraryError(error, @"Serialized pipeline offset exceeds its containing data");
      return (BGPipelineBytes){0};
   }
   return (BGPipelineBytes){data.bytes + offset, data.length - offset};
}

static uint32_t
bgPipelineInteger(BGPipelineBytes data, NSError **error)
{
   if (!data.bytes) return 0;
   if (data.length > sizeof(uint32_t)) {
      bgPipelineLibraryError(error, @"Serialized pipeline integer exceeds 32 bits");
      return 0;
   }
   uint32_t value = 0;
   for (NSUInteger i = 0; i < data.length; i++) value |= (uint32_t)data.bytes[i] << (8 * i);
   return value;
}

static uint32_t
bgPipelineCount(BGPipelineBytes data, NSError **error)
{
   if (!data.bytes) return 0;
   if (data.length < sizeof(uint32_t)) {
      bgPipelineLibraryError(error, @"Truncated serialized pipeline object list");
      return 0;
   }
   uint32_t count = OSReadLittleInt32(data.bytes, 0);
   if (count > (data.length - sizeof(uint32_t)) / sizeof(uint32_t)) {
      bgPipelineLibraryError(error, @"Truncated serialized pipeline object offsets");
      return 0;
   }
   return count;
}

static BGPipelineBytes
bgPipelineObject(BGPipelineBytes data, uint32_t index, NSError **error)
{
   uint32_t count = bgPipelineCount(data, error);
   if (index >= count) {
      bgPipelineLibraryError(error, @"Serialized pipeline object index is out of range");
      return (BGPipelineBytes){0};
   }
   uint32_t offset = OSReadLittleInt32(data.bytes, sizeof(uint32_t) * (index + 1));
   // Object references share the remaining backing store, including later nested objects.
   return offset ? bgPipelineTail(data, offset, error) : (BGPipelineBytes){0};
}

static NSString *
bgPipelineString(BGPipelineBytes data, NSError **error)
{
   const uint8_t *end = data.bytes ? memchr(data.bytes, 0, data.length) : NULL;
   if (!end) {
      bgPipelineLibraryError(error, @"Missing or unterminated serialized pipeline string");
      return nil;
   }
   NSString *value = [[[NSString alloc] initWithBytes:data.bytes length:end - data.bytes
                                           encoding:NSUTF8StringEncoding] autorelease];
   if (!value) bgPipelineLibraryError(error, @"Serialized pipeline string is not UTF-8");
   return value;
}

static BGPipelineBytes
bgPipelineProperty(BGPipelineBytes data, uint8_t key, NSError **error)
{
   if (!data.length) {
      bgPipelineLibraryError(error, @"Missing serialized pipeline properties");
      return (BGPipelineBytes){0};
   }
   BGPipelineBytes result = {0};
   NSUInteger cursor = 1;
   for (unsigned i = 0; i < data.bytes[0]; i++) {
      if (data.length - cursor < 2 || data.bytes[cursor + 1] > data.length - cursor - 2) {
         bgPipelineLibraryError(error, @"Truncated serialized pipeline property");
         return (BGPipelineBytes){0};
      }
      uint8_t property = data.bytes[cursor], length = data.bytes[cursor + 1];
      cursor += 2;
      if (property == key) result = (BGPipelineBytes){data.bytes + cursor, length};
      cursor += length;
   }
   return result;
}

static BGPipelineBytes
bgPipelineReference(BGPipelineBytes data, BGPipelineBytes property, NSError **error)
{
   uint32_t offset = bgPipelineInteger(property, error);
   return offset ? bgPipelineTail(data, offset, error) : (BGPipelineBytes){0};
}

@interface BGMTLPipelineLibrary : NSObject {
   BGMTLDevice *_device;
   NSData *_descriptions;
   NSString *_libraryDirectory;
   NSMutableDictionary *_libraries;
   NSDictionary *_functionDescriptors, *_renderDescriptors, *_computeDescriptors;
   _MTLPipelineCache *_pipelineCache, *_functionCache;
}
- (instancetype)initWithDevice:(BGMTLDevice *)device path:(NSString *)path error:(NSError **)error;
- (id)newFunctionWithReference:(BGPipelineBytes)reference error:(NSError **)error;
- (id)newRenderPipelineDescriptorWithName:(NSString *)name error:(NSError **)error;
- (id)newComputePipelineDescriptorWithName:(NSString *)name error:(NSError **)error;
@end

@interface BGMTLPipelineDeserializationContext : NSObject {
   BGMTLPipelineLibrary *_library;
   BGPipelineBytes _descriptor;
   NSError *_error;
}
- (instancetype)initWithLibrary:(BGMTLPipelineLibrary *)library descriptor:(BGPipelineBytes)descriptor;
- (id)functionWithFunctionRef:(uint32_t)reference;
- (NSError *)error;
@end

@implementation BGMTLPipelineDeserializationContext
- (instancetype)initWithLibrary:(BGMTLPipelineLibrary *)library descriptor:(BGPipelineBytes)descriptor
{
   self = [super init];
   if (self) { _library = [library retain]; _descriptor = descriptor; }
   return self;
}
- (void)dealloc { [_library release]; [_error release]; [super dealloc]; }
- (id)functionWithFunctionRef:(uint32_t)reference
{
   NSError *error = nil;
   BGPipelineBytes data = bgPipelineTail(_descriptor, reference, &error);
   id function = error ? nil : [_library newFunctionWithReference:data error:&error];
   if (error && !_error) _error = [error retain];
   return [function autorelease];
}
- (NSError *)error { return _error; }
@end

@implementation BGMTLPipelineLibrary
+ (void)load
{
   ensure_protocol(self, "MTLPipelineLibrary");
}

- (NSDictionary *)descriptorIndexForNames:(uint32_t)namesSlot descriptors:(uint32_t)descriptorsSlot error:(NSError **)error
{
   BGPipelineBytes root = {_descriptions.bytes, _descriptions.length};
   BGPipelineBytes names = bgPipelineObject(root, namesSlot, error);
   BGPipelineBytes descriptors = bgPipelineObject(root, descriptorsSlot, error);
   NSMutableDictionary *result = [NSMutableDictionary dictionary];
   uint32_t count = bgPipelineCount(names, error);
   for (uint32_t i = 0; i < count && !*error; i++) {
      BGPipelineBytes record = bgPipelineObject(names, i, error);
      BGPipelineBytes indexData = bgPipelineObject(record, 0, error);
      uint32_t index = indexData.length >= 4 ? OSReadLittleInt32(indexData.bytes, 0) : 0;
      if (indexData.length < 4) bgPipelineLibraryError(error, @"Missing serialized pipeline descriptor index");
      NSString *name = bgPipelineString(bgPipelineObject(record, 1, error), error);
      BGPipelineBytes descriptor = bgPipelineObject(descriptors, index, error);
      bgPipelineProperty(descriptor, 0, error);
      if (!*error) result[name] = @((NSUInteger)(descriptor.bytes - root.bytes));
   }
   return *error ? nil : result;
}

- (instancetype)initWithDevice:(BGMTLDevice *)device path:(NSString *)path error:(NSError **)error
{
   self = [super init];
   if (!self) return nil;
   _device = [device retain];
   _libraryDirectory = [[[path stringByStandardizingPath] stringByDeletingLastPathComponent] copy];
   _libraries = [[NSMutableDictionary alloc] init];
   NSError *failure = nil;
   _descriptions = [[NSData alloc] initWithContentsOfFile:[path stringByAppendingPathComponent:@"pipelines.desc"]
                                                options:NSDataReadingMappedIfSafe error:&failure];
   if (_descriptions) {
      _functionDescriptors = [[self descriptorIndexForNames:1 descriptors:5 error:&failure] copy];
      _computeDescriptors = [[self descriptorIndexForNames:2 descriptors:6 error:&failure] copy];
      _renderDescriptors = [[self descriptorIndexForNames:3 descriptors:7 error:&failure] copy];
   }
   if (failure) {
      if (error) *error = failure;
      [self release];
      return nil;
   }
   _pipelineCache = [[_MTLPipelineCache alloc] initWithFilePath:nil readOnly:NO deviceInfo:[device targetDeviceInfo]];
   _functionCache = [[_MTLPipelineCache alloc] initWithFilePath:nil readOnly:NO deviceInfo:[device targetDeviceInfo]];
   return self;
}

- (void)dealloc
{
   [_device release]; [_descriptions release]; [_libraryDirectory release]; [_libraries release];
   [_functionDescriptors release]; [_renderDescriptors release]; [_computeDescriptors release];
   [_pipelineCache release]; [_functionCache release];
   [super dealloc];
}

- (id)device { return _device; }
- (NSArray *)pipelineNames
{
   NSMutableSet *names = [NSMutableSet setWithArray:_renderDescriptors.allKeys];
   [names addObjectsFromArray:_computeDescriptors.allKeys];
   return [[names allObjects] sortedArrayUsingSelector:@selector(compare:)];
}
- (id)pipelineCache { return _pipelineCache; }
- (id)functionCache { return _functionCache; }
- (BOOL)disableRunTimeCompilation { return NO; }
- (void)setDisableRunTimeCompilation:(BOOL)disabled
{
   @synchronized(self) {
      // The serialized library's machine code targets Apple GPUs; Mali must compile its AIR slice locally.
      (void)disabled;
      [_pipelineCache setDisableRunTimeCompilation:NO];
      [_functionCache setDisableRunTimeCompilation:NO];
   }
}

- (id)libraryAtIndex:(uint32_t)index error:(NSError **)error
{
   @synchronized(self) {
      id library = _libraries[@(index)];
      if (library) return library;
      BGPipelineBytes root = {_descriptions.bytes, _descriptions.length};
      BGPipelineBytes libraries = bgPipelineObject(root, 0, error);
      BGPipelineBytes record = bgPipelineObject(libraries, index, error);
      NSString *relativePath = bgPipelineString(bgPipelineObject(record, 0, error), error);
      if (*error) return nil;
      NSString *path = [_libraryDirectory stringByAppendingPathComponent:relativePath];
      library = [_device newLibraryWithFile:path error:error];
      if (library) { _libraries[@(index)] = library; [library release]; }
      return library;
   }
}

- (id)newFunctionWithReference:(BGPipelineBytes)reference error:(NSError **)error
{
   NSString *name = bgPipelineString(bgPipelineObject(reference, 0, error), error);
   BGPipelineBytes indexData = bgPipelineObject(reference, 1, error);
   uint32_t index = indexData.length >= 4 ? OSReadLittleInt32(indexData.bytes, 0) : 0;
   if (indexData.length < 4) bgPipelineLibraryError(error, @"Missing serialized shader library index");
   if (*error) return nil;
   if (index) {
      id library = [self libraryAtIndex:index - 1 error:error];
      id function = [library newFunctionWithName:name];
      if (!function && !*error)
         bgPipelineLibraryError(error, [NSString stringWithFormat:@"Shader function %@ was not found", name]);
      return function;
   }
   NSNumber *offset = _functionDescriptors[name];
   if (!offset) {
      bgPipelineLibraryError(error, [NSString stringWithFormat:@"Specialized shader function %@ was not found", name]);
      return nil;
   }
   BGPipelineBytes root = {_descriptions.bytes, _descriptions.length};
   BGPipelineBytes descriptor = bgPipelineTail(root, offset.unsignedIntegerValue, error);
   BGPipelineBytes base = bgPipelineReference(descriptor, bgPipelineProperty(descriptor, 0, error), error);
   NSString *baseName = bgPipelineString(bgPipelineObject(base, 0, error), error);
   BGPipelineBytes libraryIndex = bgPipelineObject(base, 1, error);
   uint32_t baseIndex = libraryIndex.length >= 4 ? OSReadLittleInt32(libraryIndex.bytes, 0) : 0;
   if (!baseIndex) bgPipelineLibraryError(error, @"Specialized shader has no base library");
   BGPipelineBytes constants = bgPipelineReference(descriptor, bgPipelineProperty(descriptor, 1, error), error);
   uint32_t count = bgPipelineCount(constants, error);
   MTLFunctionConstantValues *values = [[[MTLFunctionConstantValues alloc] init] autorelease];
   for (uint32_t i = 0; i < count && !*error; i++) {
      BGPipelineBytes constant = bgPipelineObject(constants, i, error);
      uint32_t constantIndex = bgPipelineInteger(bgPipelineProperty(constant, 0, error), error);
      BGPipelineBytes constantName = bgPipelineReference(constant, bgPipelineProperty(constant, 1, error), error);
      MTLDataType type = bgPipelineInteger(bgPipelineProperty(constant, 2, error), error);
      BGPipelineBytes value = bgPipelineProperty(constant, 3, error);
      if (*error) return nil;
      if (constantName.bytes) {
         NSString *key = bgPipelineString(constantName, error);
         if (*error) return nil;
         [values setConstantValue:value.bytes type:type withName:key];
      } else {
         [values setConstantValue:value.bytes type:type atIndex:constantIndex];
      }
   }
   if (*error) return nil;
   id library = [self libraryAtIndex:baseIndex - 1 error:error];
   return [library newFunctionWithName:baseName constantValues:values functionCache:_functionCache error:error];
}

- (id)newDescriptorWithName:(NSString *)name compute:(BOOL)compute error:(NSError **)error
{
   NSNumber *offset = (compute ? _computeDescriptors : _renderDescriptors)[name];
   NSError *failure = nil;
   if (!offset) {
      bgPipelineLibraryError(&failure, [NSString stringWithFormat:@"%@ pipeline %@ was not found", compute ? @"Compute" : @"Render", name]);
      if (error) *error = failure;
      return nil;
   }
   BGPipelineBytes root = {_descriptions.bytes, _descriptions.length};
   BGPipelineBytes data = bgPipelineTail(root, offset.unsignedIntegerValue, &failure);
   BGMTLPipelineDeserializationContext *context = [[BGMTLPipelineDeserializationContext alloc] initWithLibrary:self descriptor:data];
   dispatch_data_t serialized = dispatch_data_create(data.bytes, data.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
   // Metal restores every descriptor field; the context supplies portable AIR functions.
   id descriptor = compute ? [_device newComputePipelineDescriptorWithSerializedData:serialized deserializationContext:context]
                           : [_device newRenderPipelineDescriptorWithSerializedData:serialized deserializationContext:context];
   dispatch_release(serialized);
   failure = [context error];
   if (!descriptor && !failure) bgPipelineLibraryError(&failure, @"Metal could not deserialize the pipeline descriptor");
   if (failure) {
      if (error) *error = [[failure retain] autorelease];
      [descriptor release];
      descriptor = nil;
   } else {
      [descriptor setPipelineLibrary:self];
   }
   [context release];
   return descriptor;
}

- (id)newRenderPipelineDescriptorWithName:(NSString *)name error:(NSError **)error
{
   return [self newDescriptorWithName:name compute:NO error:error];
}
- (id)newComputePipelineDescriptorWithName:(NSString *)name error:(NSError **)error
{
   return [self newDescriptorWithName:name compute:YES error:error];
}
- (id)newRenderPipelineStateWithName:(NSString *)name options:(MTLPipelineOption)options
                        reflection:(id *)reflection error:(NSError **)error
{
   if (reflection) *reflection = nil;
   NSError *failure = nil;
   id descriptor = [self newRenderPipelineDescriptorWithName:name error:&failure];
   if (!descriptor) {
      if (error) *error = failure;
      bgPipelineFailure("deserialize render pipeline", name, failure);
      return nil;
   }
   id state = [_device newRenderPipelineStateWithDescriptor:descriptor options:options reflection:reflection error:&failure];
   [descriptor release];
   if (!state) {
      if (error) *error = failure;
      bgPipelineFailure("create render pipeline", name, failure);
   }
   return state;
}
- (id)newComputePipelineStateWithName:(NSString *)name options:(MTLPipelineOption)options
                         reflection:(id *)reflection error:(NSError **)error
{
   if (reflection) *reflection = nil;
   NSError *failure = nil;
   id descriptor = [self newComputePipelineDescriptorWithName:name error:&failure];
   if (!descriptor) {
      if (error) *error = failure;
      bgPipelineFailure("deserialize compute pipeline", name, failure);
      return nil;
   }
   id state = [_device newComputePipelineStateWithDescriptor:descriptor options:options reflection:reflection error:&failure];
   [descriptor release];
   if (!state) {
      if (error) *error = failure;
      bgPipelineFailure("create compute pipeline", name, failure);
   }
   return state;
}
@end
