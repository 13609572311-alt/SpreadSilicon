// SPDX-License-Identifier: MIT
#include "bgmtl.m"

@interface MaliMetalDevice : BGMTLDevice
@end

@implementation MaliMetalDevice
+ (instancetype)allocWithZone:(struct _NSZone *)zone
{
   if (bgmtl_gpu_state(NULL) != 1) return nil;
   return [super allocWithZone:zone];
}

+ (instancetype)alloc
{
   return [self allocWithZone:NULL];
}

- (instancetype)initWithAcceleratorPort:(uint32_t)port
{
   self = [super initWithAcceleratorPort:port];
   if (self && ![self rwa]) {
      [self release];
      return nil;
   }
   return self;
}
@end
