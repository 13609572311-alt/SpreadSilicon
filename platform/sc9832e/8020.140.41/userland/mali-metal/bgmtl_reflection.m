// SPDX-License-Identifier: MIT
#include "air_module.h"

@interface BGMTLStructMember : MTLStructMember {
@public
   NSString *_name;
   NSUInteger _offset;
   MTLDataType _dataType;
   id _details;
}
@end
@implementation BGMTLStructMember
- (void)dealloc { [_name release]; [_details release]; [super dealloc]; }
- (NSString *)name { return _name; }
- (NSUInteger)offset { return _offset; }
- (MTLDataType)dataType { return _dataType; }
- (MTLStructType *)structType { return _dataType == MTLDataTypeStruct ? _details : nil; }
- (MTLArrayType *)arrayType { return _dataType == MTLDataTypeArray ? _details : nil; }
@end

@interface BGMTLStructType : MTLStructType {
@public
   NSArray *_members;
}
@end
@implementation BGMTLStructType
- (void)dealloc { [_members release]; [super dealloc]; }
- (MTLDataType)dataType { return MTLDataTypeStruct; }
- (NSArray *)members { return _members; }
- (MTLStructMember *)memberByName:(NSString *)name
{
   for (MTLStructMember *member in _members) if ([member.name isEqualToString:name]) return member;
   return nil;
}
@end

@interface BGMTLArrayType : MTLArrayType {
@public
   NSUInteger _length, _stride;
   MTLDataType _elementType;
   id _details;
}
@end
@implementation BGMTLArrayType
- (void)dealloc { [_details release]; [super dealloc]; }
- (MTLDataType)dataType { return MTLDataTypeArray; }
- (NSUInteger)arrayLength { return _length; }
- (NSUInteger)stride { return _stride; }
- (MTLDataType)elementType { return _elementType; }
- (MTLStructType *)elementStructType { return _elementType == MTLDataTypeStruct ? _details : nil; }
- (MTLArrayType *)elementArrayType { return _elementType == MTLDataTypeArray ? _details : nil; }
@end

@interface BGMTLArgument : MTLArgument {
@public
   NSString *_name;
   MTLArgumentType _type;
   MTLArgumentAccess _access;
   NSUInteger _index, _alignment, _size, _arrayLength;
   BOOL _active, _depthTexture;
   MTLDataType _dataType;
   MTLTextureType _textureType;
   id _details;
}
@end
@implementation BGMTLArgument
- (void)dealloc { [_name release]; [_details release]; [super dealloc]; }
- (NSString *)name { return _name; }
- (MTLArgumentType)type { return _type; }
- (MTLArgumentAccess)access { return _access; }
- (NSUInteger)index { return _index; }
- (BOOL)isActive { return _active; }
- (NSUInteger)arrayLength { return _arrayLength; }
- (NSUInteger)bufferAlignment { return _alignment; }
- (NSUInteger)bufferDataSize { return _size; }
- (MTLDataType)bufferDataType { return _dataType; }
- (MTLStructType *)bufferStructType { return _dataType == MTLDataTypeStruct ? _details : nil; }
- (NSUInteger)threadgroupMemoryAlignment { return _alignment; }
- (NSUInteger)threadgroupMemoryDataSize { return _size; }
- (MTLTextureType)textureType { return _textureType; }
- (MTLDataType)textureDataType { return _dataType; }
- (BOOL)isDepthTexture { return _depthTexture; }
@end

@interface BGMTLRenderReflection : MTLRenderPipelineReflection {
@public
   NSArray *_vertexArguments, *_fragmentArguments;
}
@end
@implementation BGMTLRenderReflection
- (void)dealloc { [_vertexArguments release]; [_fragmentArguments release]; [super dealloc]; }
- (NSArray *)vertexArguments { return _vertexArguments; }
- (NSArray *)fragmentArguments { return _fragmentArguments; }
@end

@interface BGMTLComputeReflection : MTLComputePipelineReflection {
@public
   NSArray *_arguments;
}
@end
@implementation BGMTLComputeReflection
- (void)dealloc { [_arguments release]; [super dealloc]; }
- (NSArray *)arguments { return _arguments; }
@end

static const struct air_md *bg_md_key(const struct air_md *node, const char *key)
{
   for (unsigned i = 0; node && i < node->num_ops; i++) {
      const char *text = air_md_string(node->ops[i]);
      if (text && !strcmp(text, key)) return i + 1 < node->num_ops ? node->ops[i + 1] : node->ops[i];
   }
   return NULL;
}

static NSUInteger bg_md_integer(const struct air_md *node)
{
   uint64_t number = 0;
   if (node) air_const_uint(node->value, &number);
   return number;
}

static MTLDataType bg_data_type(const struct air_type *type, const char *name)
{
   if (type && type->kind == AIR_TYPE_STRUCT) return MTLDataTypeStruct;
   static const struct { const char *name; MTLDataType scalar; } scalars[] = {
      {"float", MTLDataTypeFloat}, {"half", MTLDataTypeHalf}, {"int", MTLDataTypeInt},
      {"uint", MTLDataTypeUInt}, {"short", MTLDataTypeShort}, {"ushort", MTLDataTypeUShort},
      {"char", MTLDataTypeChar}, {"uchar", MTLDataTypeUChar}, {"bool", MTLDataTypeBool},
   };
   for (unsigned i = 0; name && i < sizeof(scalars) / sizeof(scalars[0]); i++) {
      size_t length = strlen(scalars[i].name);
      if (strncmp(name, scalars[i].name, length)) continue;
      const char *suffix = name + length;
      BOOL matrix = suffix[0] >= '2' && suffix[0] <= '4' && suffix[1] == 'x';
      if (type && type->kind == AIR_TYPE_ARRAY && !matrix) return MTLDataTypeArray;
      if (!*suffix || *suffix == '*' || *suffix == ',' || *suffix == '>') return scalars[i].scalar;
      if (*suffix >= '2' && *suffix <= '4') {
         if (suffix[1] == 'x') {
            unsigned columns = suffix[0] - '2', rows = suffix[2] - '2';
            return (scalars[i].scalar == MTLDataTypeHalf ? MTLDataTypeHalf2x2 : MTLDataTypeFloat2x2) + columns * 3 + rows;
         }
         return scalars[i].scalar + *suffix - '1';
      }
   }
   if (!type) return MTLDataTypeNone;
   if (type->kind == AIR_TYPE_ARRAY) return MTLDataTypeArray;
   if (type->kind == AIR_TYPE_VECTOR) return bg_data_type(type->elem, name) + type->count - 1;
   if (type->kind == AIR_TYPE_FLOAT) return MTLDataTypeFloat;
   if (type->kind == AIR_TYPE_HALF) return MTLDataTypeHalf;
   if (type->kind == AIR_TYPE_INT) {
      switch (type->bits) {
      case 1: return MTLDataTypeBool;
      case 8: return MTLDataTypeChar;
      case 16: return MTLDataTypeShort;
      case 32: return MTLDataTypeInt;
      case 64: return MTLDataTypeLong;
      }
   }
   return MTLDataTypeNone;
}

static id bg_type_details(const struct air_module *module, const struct air_type *type,
   const struct air_md *metadata, const char *name)
{
   if (!type) return nil;
   if (type->kind == AIR_TYPE_ARRAY && bg_data_type(type, name) == MTLDataTypeArray) {
      BGMTLArrayType *array = [[[BGMTLArrayType alloc] init] autorelease];
      array->_length = type->count;
      array->_stride = air_type_alloc_size(module, type->elem);
      array->_elementType = bg_data_type(type->elem, name);
      array->_details = [bg_type_details(module, type->elem, metadata, name) retain];
      return array;
   }
   if (type->kind != AIR_TYPE_STRUCT) return nil;
   BGMTLStructType *structure = [[[BGMTLStructType alloc] init] autorelease];
   NSMutableArray *members = [NSMutableArray array];
   for (unsigned i = 0; metadata && i < metadata->num_ops;) {
      const struct air_md *nested = NULL;
      const char *key = air_md_string(metadata->ops[i]);
      if (key && !strcmp(key, "air.struct_type_info")) { nested = metadata->ops[i + 1]; i += 2; }
      BGMTLStructMember *member = [[[BGMTLStructMember alloc] init] autorelease];
      member->_offset = bg_md_integer(metadata->ops[i]);
      const char *memberType = air_md_string(metadata->ops[i + 3]);
      member->_name = [[NSString alloc] initWithUTF8String:air_md_string(metadata->ops[i + 4])];
      const struct air_type *llvmType = NULL;
      for (unsigned k = 0; k < type->num_members; k++)
         if (air_struct_member_offset(module, type, k) == member->_offset) { llvmType = type->members[k]; break; }
      member->_dataType = bg_data_type(llvmType, memberType);
      member->_details = [bg_type_details(module, llvmType, nested, memberType) retain];
      [members addObject:member];
      i += 5;
   }
   structure->_members = [members copy];
   return structure;
}

static NSArray *bg_function_arguments(id function)
{
   if (!function) return @[];
   NSData *bitcode = ((id (*)(id, SEL))objc_msgSend)(function, sel_getUid("bitcodeData"));
   char why[256];
   struct air_module *module = rwa_module_open(bitcode.bytes, bitcode.length, why, sizeof(why));
   if (!module) [NSException raise:NSInvalidArgumentException format:@"Cannot read pipeline reflection: %s", why];
   const struct air_function *entry = air_module_find_function(module, [[function name] UTF8String]);
   NSMutableArray *arguments = [NSMutableArray array];
   for (unsigned n = 0; n < module->num_named_md; n++) {
      const struct air_named_md *named = &module->named_md[n];
      if (strcmp(named->name, "air.vertex") && strcmp(named->name, "air.fragment") && strcmp(named->name, "air.kernel")) continue;
      for (unsigned e = 0; e < named->num_ops; e++) {
         const struct air_md *declaration = named->ops[e];
         if (declaration->ops[0]->value != &entry->base) continue;
         const struct air_md *inputs = declaration->ops[2];
         for (unsigned a = 0; a < inputs->num_ops; a++) {
            const struct air_md *node = inputs->ops[a];
            BOOL buffer = bg_md_key(node, "air.buffer") != NULL;
            BOOL texture = bg_md_key(node, "air.texture") != NULL;
            BOOL sampler = bg_md_key(node, "air.sampler") != NULL;
            if (!buffer && !texture && !sampler) continue;
            BGMTLArgument *argument = [[[BGMTLArgument alloc] init] autorelease];
            const char *argumentName = air_md_string(bg_md_key(node, "air.arg_name"));
            argument->_name = argumentName ? [[NSString alloc] initWithUTF8String:argumentName] : nil;
            argument->_index = bg_md_integer(bg_md_key(node, "air.location_index"));
            argument->_arrayLength = 1;
            argument->_active = bg_md_key(node, "air.arg_unused") == NULL;
            argument->_access = bg_md_key(node, "air.read_write") ? MTLArgumentAccessReadWrite :
               bg_md_key(node, "air.write") ? MTLArgumentAccessWriteOnly : MTLArgumentAccessReadOnly;
            const char *typeName = air_md_string(bg_md_key(node, "air.arg_type_name"));
            if (!typeName) typeName = "";
            const struct air_type *type = entry->args[bg_md_integer(node->ops[0])].type;
            if (buffer) {
               argument->_type = type->addrspace == 3 ? MTLArgumentTypeThreadgroupMemory : MTLArgumentTypeBuffer;
               argument->_size = bg_md_integer(bg_md_key(node, "air.arg_type_size"));
               argument->_alignment = bg_md_integer(bg_md_key(node, "air.arg_type_align_size"));
               if (!argument->_size) argument->_size = air_type_alloc_size(module, type->elem);
               if (!argument->_alignment) argument->_alignment = air_type_abi_align(module, type->elem);
               argument->_dataType = bg_data_type(type->elem, typeName);
               argument->_details = [bg_type_details(module, type->elem, bg_md_key(node, "air.struct_type_info"), typeName) retain];
            } else if (texture) {
               argument->_type = MTLArgumentTypeTexture;
               argument->_textureType = strstr(typeName, "1d_array") ? MTLTextureType1DArray :
                  strstr(typeName, "1d") ? MTLTextureType1D : strstr(typeName, "2d_ms_array") ? MTLTextureType2DMultisampleArray :
                  strstr(typeName, "2d_ms") ? MTLTextureType2DMultisample : strstr(typeName, "2d_array") ? MTLTextureType2DArray :
                  strstr(typeName, "3d") ? MTLTextureType3D : strstr(typeName, "cube_array") ? MTLTextureTypeCubeArray :
                  strstr(typeName, "cube") ? MTLTextureTypeCube : MTLTextureType2D;
               argument->_depthTexture = !strncmp(typeName, "depth", 5);
               const char *element = strchr(typeName, '<');
               argument->_dataType = bg_data_type(NULL, element ? element + 1 : NULL);
            } else argument->_type = MTLArgumentTypeSampler;
            [arguments addObject:argument];
         }
      }
   }
   rwa_module_close(module);
   return [[arguments copy] autorelease];
}
