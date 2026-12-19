// SPDX-License-Identifier: MIT

@interface BGMTLArgumentEncoder : NSObject {
   BGMTLDevice *_argumentDevice;
   BGMTLBuffer *_argumentBuffer;
   NSUInteger _argumentOffset;
   struct rwa_argbuf_layout _argumentLayout;
   NSString *_argumentLabel;
}
- (instancetype)initWithDevice:(BGMTLDevice *)device layout:(const struct rwa_argbuf_layout *)layout;
- (void)encodeObject:(id)object offset:(NSUInteger)offset index:(NSUInteger)index kind:(unsigned)kind;
@end

static id (*bg_function_encoder)(id, SEL, NSUInteger);
static id (*bg_function_encoder_reflection)(id, SEL, NSUInteger, id *);

static id
bg_new_function_encoder(id function, NSUInteger index)
{
   BGMTLDevice *device = [function device];
   NSData *bitcode = ((id (*)(id, SEL))objc_msgSend)(function, sel_getUid("bitcodeData"));
   struct rwa_argbuf_layout layouts[16];
   unsigned count = 0;
   char why[256] = {0};
   bg_lock();
   int result = rwa_module_argbufs([device rwa], bitcode.bytes, bitcode.length,
      [[function name] UTF8String], layouts, 16, &count, why, sizeof(why));
   bg_unlock();
   if (result) {
      bg_log_error("argument encoder refused: %s", why);
      return nil;
   }
   for (unsigned i = 0; i < count; i++) {
      if (layouts[i].metal_index == index)
         return [[BGMTLArgumentEncoder alloc] initWithDevice:device layout:&layouts[i]];
   }
   bg_log_error("function has no argument buffer at index %lu", (unsigned long)index);
   return nil;
}

static id
bg_function_new_encoder(id function, SEL selector, NSUInteger index)
{
   return [[function device] isKindOfClass:[BGMTLDevice class]]
      ? bg_new_function_encoder(function, index) : bg_function_encoder(function, selector, index);
}

static id
bg_function_new_encoder_reflection(id function, SEL selector, NSUInteger index, id *reflection)
{
   if (![[function device] isKindOfClass:[BGMTLDevice class]])
      return bg_function_encoder_reflection(function, selector, index, reflection);
   if (reflection) {
      *reflection = nil;
      bg_log_error("Metal argument reflection objects are unavailable");
      return nil;
   }
   return bg_new_function_encoder(function, index);
}

@implementation BGMTLArgumentEncoder
+ (void)load
{
   ensure_protocol(self, "MTLArgumentEncoder");
   Class functionClass = objc_getClass("_MTLFunction");
   SEL basic = sel_getUid("newArgumentEncoderWithBufferIndex:");
   SEL reflection = sel_getUid("newArgumentEncoderWithBufferIndex:reflection:");
   Method basicMethod = class_getInstanceMethod(functionClass, basic);
   Method reflectionMethod = class_getInstanceMethod(functionClass, reflection);
   if (basicMethod && reflectionMethod) {
      bg_function_encoder = (void *)method_getImplementation(basicMethod);
      bg_function_encoder_reflection = (void *)method_getImplementation(reflectionMethod);
      class_replaceMethod(functionClass, basic, (IMP)bg_function_new_encoder,
                          method_getTypeEncoding(basicMethod));
      class_replaceMethod(functionClass, reflection, (IMP)bg_function_new_encoder_reflection,
                          method_getTypeEncoding(reflectionMethod));
   }
}
- (instancetype)initWithDevice:(BGMTLDevice *)device layout:(const struct rwa_argbuf_layout *)layout
{
   self = [super init];
   if (!self) return nil;
   if (!device || !layout || !layout->member_count || !layout->alignment ||
       layout->member_count > RWA_MAX_ARGBUF_MEMBERS) { [self release]; return nil; }
   _argumentDevice = [device retain];
   _argumentLayout = *layout;
   return self;
}
- (void)dealloc
{
   [_argumentBuffer release];
   [_argumentDevice release];
   [_argumentLabel release];
   [super dealloc];
}
- (id)device { return _argumentDevice; }
- (NSString *)label { return _argumentLabel; }
- (void)setLabel:(NSString *)label
{
   NSString *copied = [label copy];
   [_argumentLabel release];
   _argumentLabel = copied;
}
- (NSUInteger)encodedLength { return _argumentLayout.encoded_length; }
- (NSUInteger)alignment { return _argumentLayout.alignment; }
- (void)setArgumentBuffer:(id)buffer offset:(NSUInteger)offset
{
   if (buffer && (![buffer isKindOfClass:[BGMTLBuffer class]] || [buffer device] != _argumentDevice ||
       offset % self.alignment || offset > [buffer length] || self.encodedLength > [buffer length] - offset))
      [NSException raise:NSInvalidArgumentException format:@"Argument buffer range or device is invalid"];
   bg_replace_object((id *)&_argumentBuffer, buffer);
   _argumentOffset = offset;
}
- (void)setArgumentBuffer:(id)buffer startOffset:(NSUInteger)offset arrayElement:(NSUInteger)element
{
   if (element > (NSUIntegerMax - offset) / self.encodedLength)
      [NSException raise:NSInvalidArgumentException format:@"Argument buffer array offset overflows"];
   [self setArgumentBuffer:buffer offset:offset + element * self.encodedLength];
}
- (void)encodeObject:(id)object offset:(NSUInteger)offset index:(NSUInteger)index kind:(unsigned)kind
{
   BOOL found = NO;
   for (unsigned i = 0; i < _argumentLayout.member_count; i++) {
      if (_argumentLayout.members[i].id == index && _argumentLayout.members[i].kind == kind) { found = YES; break; }
   }
   Class resourceClass = kind == RWA_ARGBUF_BUFFER ? [BGMTLBuffer class]
      : kind == RWA_ARGBUF_TEXTURE ? [BGMTLTexture class] : [BGMTLSampler class];
   if (!found || ![object isKindOfClass:resourceClass] || [object device] != _argumentDevice)
      [NSException raise:NSInvalidArgumentException format:@"Argument member %lu has an invalid resource or type", (unsigned long)index];
   char why[256] = {0};
   bg_lock();
   struct rwa_buffer *destination = [_argumentBuffer rwaBuffer];
   int result = kind == RWA_ARGBUF_BUFFER
      ? rwa_argbuf_encode_buffer(destination, _argumentOffset, (unsigned)index, [object rwaBuffer], offset, why, sizeof(why))
      : kind == RWA_ARGBUF_TEXTURE
         ? rwa_argbuf_encode_texture(destination, _argumentOffset, (unsigned)index, [object rwaTexture], why, sizeof(why))
         : rwa_argbuf_encode_sampler(destination, _argumentOffset, (unsigned)index, [object rwaSampler], why, sizeof(why));
   bg_unlock();
   if (result) [NSException raise:NSInvalidArgumentException format:@"%s", why];
}
- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{ [self encodeObject:buffer offset:offset index:index kind:RWA_ARGBUF_BUFFER]; }
- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{ [self encodeObject:texture offset:0 index:index kind:RWA_ARGBUF_TEXTURE]; }
- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{ [self encodeObject:sampler offset:0 index:index kind:RWA_ARGBUF_SAMPLER]; }
- (void)setBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{
   if (!buffers || !offsets || range.location > RWA_MAX_ARGBUF_MEMBERS || range.length > RWA_MAX_ARGBUF_MEMBERS - range.location)
      [NSException raise:NSInvalidArgumentException format:@"Argument buffer range is invalid"];
   for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
   if (!textures || range.location > RWA_MAX_ARGBUF_MEMBERS || range.length > RWA_MAX_ARGBUF_MEMBERS - range.location)
      [NSException raise:NSInvalidArgumentException format:@"Argument texture range is invalid"];
   for (NSUInteger i = 0; i < range.length; i++) [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
   if (!samplers || range.location > RWA_MAX_ARGBUF_MEMBERS || range.length > RWA_MAX_ARGBUF_MEMBERS - range.location)
      [NSException raise:NSInvalidArgumentException format:@"Argument sampler range is invalid"];
   for (NSUInteger i = 0; i < range.length; i++) [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void *)constantDataAtIndex:(NSUInteger)index
{
   [NSException raise:NSInvalidArgumentException format:@"Inline argument constant %lu is unsupported", (unsigned long)index];
   return NULL;
}
- (id)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
   bg_log_error("nested argument buffer %lu is unsupported", (unsigned long)index);
   return nil;
}
@end

@implementation BGMTLDevice (ArgumentEncoders)
- (id)newArgumentEncoderWithArguments:(NSArray *)arguments
{
   struct rwa_argbuf_layout layout = {.alignment = 8};
   BOOL used[RWA_MAX_ARGBUF_MEMBERS] = {NO};
   for (MTLArgumentDescriptor *argument in arguments) {
      NSUInteger index = argument.index, count = argument.arrayLength;
      unsigned kind;
      if (argument.dataType == MTLDataTypePointer) kind = RWA_ARGBUF_BUFFER;
      else if (argument.dataType == MTLDataTypeTexture) kind = RWA_ARGBUF_TEXTURE;
      else if (argument.dataType == MTLDataTypeSampler) kind = RWA_ARGBUF_SAMPLER;
      else return [self bgFail:NULL with:@"Only buffer, texture and sampler argument members are supported"];
      if (!count || index >= RWA_MAX_ARGBUF_MEMBERS || count > RWA_MAX_ARGBUF_MEMBERS - index)
         return [self bgFail:NULL with:@"Argument member indices exceed the supported range"];
      for (NSUInteger i = 0; i < count; i++) {
         if (used[index + i]) return [self bgFail:NULL with:@"Argument member indices overlap"];
         used[index + i] = YES;
         struct rwa_argbuf_member *member = &layout.members[layout.member_count++];
         member->id = (unsigned)(index + i);
         member->kind = kind;
         member->write = argument.access != MTLArgumentAccessReadOnly;
      }
      layout.encoded_length = MAX(layout.encoded_length, (unsigned)((index + count) * 8));
   }
   return [[BGMTLArgumentEncoder alloc] initWithDevice:self layout:&layout];
}
@end

@implementation BGMTLComputeEncoder (ArgumentResources)
- (void)useResource:(id)resource usage:(MTLResourceUsage)usage
{ (void)usage; [_cb bgUseResource:resource]; }
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage
{
   if (!resources && count) [NSException raise:NSInvalidArgumentException format:@"Indirect resources are missing"];
   for (NSUInteger i = 0; i < count; i++) [self useResource:resources[i] usage:usage];
}
@end

@implementation BGMTLRenderEncoder (ArgumentResources)
- (void)useResource:(id)resource usage:(MTLResourceUsage)usage
{ (void)usage; [_cb bgUseResource:resource]; }
- (void)useResource:(id)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages
{ (void)stages; [self useResource:resource usage:usage]; }
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage
{
   if (!resources && count) [NSException raise:NSInvalidArgumentException format:@"Indirect resources are missing"];
   for (NSUInteger i = 0; i < count; i++) [self useResource:resources[i] usage:usage];
}
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages
{ (void)stages; [self useResources:resources count:count usage:usage]; }
@end
