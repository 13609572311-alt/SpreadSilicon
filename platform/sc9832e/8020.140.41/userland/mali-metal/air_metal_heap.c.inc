// SPDX-License-Identifier: MIT
uint64_t
rwa_device_allocated_size(struct rwa_device *device)
{
   return device && !device->software ? panfrost_screen_allocated_size(device->screen) : 0;
}

size_t
rwa_buffer_allocated_size(struct rwa_buffer *buffer)
{
   return buffer && !buffer->device->software ? panfrost_resource_allocated_size(buffer->res) : 0;
}

size_t
rwa_texture_allocated_size(struct rwa_texture *texture)
{
   return texture && !texture->device->software ? panfrost_resource_allocated_size(texture->res) : 0;
}

struct rwa_buffer *
rwa_buffer_alias(struct rwa_buffer *backing, size_t offset, size_t size, char *why, size_t why_size)
{
   if (!backing || !size || offset > backing->size || size > backing->size - offset) {
      say(why, why_size, "heap buffer range exceeds its backing allocation");
      return NULL;
   }
   struct rwa_buffer *buffer = calloc(1, sizeof(*buffer));
   if (!buffer) {
      say(why, why_size, "out of memory creating heap buffer alias");
      return NULL;
   }
   buffer->device = backing->device;
   buffer->size = size;
   buffer->resource_offset = backing->resource_offset + offset;
   buffer->map = (uint8_t *)backing->map + offset;
   buffer->surface_handle = backing->surface_handle;
   buffer->read_only = backing->read_only;
   buffer->backing = backing;
   buffer->references = 1;
   backing->references++;
   pipe_resource_reference(&buffer->res, backing->res);
   return buffer;
}

static bool
heap_texture_template(struct rwa_device *device, const struct rwa_texture_shape *shape,
                      struct pipe_resource *resource, char *why, size_t why_size)
{
   if (!device || device->software || !shape || !shape->width) {
      say(why, why_size, "heap textures require a GPU and nonempty dimensions");
      return false;
   }
   const struct rwa_pixel_format *format = pixel_format(rwa_texture_format_is_xr(shape->pixel_format) ?
                                                         xr_raw_format(shape->pixel_format) : shape->pixel_format);
   unsigned height = MAX2(shape->height, 1), depth = MAX2(shape->depth, 1);
   unsigned layers = MAX2(shape->array_length, 1), levels = MAX2(shape->mip_levels, 1);
   unsigned samples = MAX2(shape->sample_count, 1);
   if (!format || format->pipe == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT || levels > 16 ||
       shape->usage & ~(RWA_USAGE_SHADER_READ | RWA_USAGE_SHADER_WRITE |
                         RWA_USAGE_RENDER_TARGET | RWA_USAGE_PIXEL_FORMAT_VIEW)) {
      say(why, why_size, "unsupported heap texture format, mip count or usage");
      return false;
   }
   enum pipe_texture_target target;
   switch (shape->type) {
   case RWA_TYPE_1D: case RWA_TYPE_1D_ARRAY:
      if (height != 1 || depth != 1) goto bad_shape;
      target = shape->type == RWA_TYPE_1D ? PIPE_TEXTURE_1D : PIPE_TEXTURE_1D_ARRAY;
      break;
   case RWA_TYPE_2D: case RWA_TYPE_2D_ARRAY:
   case RWA_TYPE_2D_MULTISAMPLE: case RWA_TYPE_2D_MULTISAMPLE_ARRAY:
      if (depth != 1) goto bad_shape;
      target = shape->type == RWA_TYPE_2D || shape->type == RWA_TYPE_2D_MULTISAMPLE ?
               PIPE_TEXTURE_2D : PIPE_TEXTURE_2D_ARRAY;
      break;
   case RWA_TYPE_CUBE: case RWA_TYPE_CUBE_ARRAY:
      if (shape->width != height || depth != 1 || layers > UINT32_MAX / 6) goto bad_shape;
      target = shape->type == RWA_TYPE_CUBE ? PIPE_TEXTURE_CUBE : PIPE_TEXTURE_CUBE_ARRAY;
      break;
   case RWA_TYPE_3D:
      if (layers != 1) goto bad_shape;
      target = PIPE_TEXTURE_3D;
      break;
   default: goto bad_shape;
   }
   bool multisample = shape->type == RWA_TYPE_2D_MULTISAMPLE ||
                       shape->type == RWA_TYPE_2D_MULTISAMPLE_ARRAY;
   unsigned max_levels = util_logbase2(MAX3(shape->width, height, depth)) + 1;
   if ((multisample && (samples < 2 || levels != 1)) ||
       (!multisample && samples != 1) || levels > max_levels)
      goto bad_shape;
   unsigned max_dimension = device->screen->caps.max_texture_2d_size;
   if (target == PIPE_TEXTURE_3D)
      max_dimension = 1u << (device->screen->caps.max_texture_3d_levels - 1);
   if (target == PIPE_TEXTURE_CUBE || target == PIPE_TEXTURE_CUBE_ARRAY)
      max_dimension = 1u << (device->screen->caps.max_texture_cube_levels - 1);
   uint64_t array_size = target == PIPE_TEXTURE_CUBE ? 6 :
      target == PIPE_TEXTURE_CUBE_ARRAY ? (uint64_t)layers * 6 :
      target == PIPE_TEXTURE_1D_ARRAY || target == PIPE_TEXTURE_2D_ARRAY ? layers : 1;
   if (MAX3(shape->width, height, depth) > max_dimension ||
       array_size > MAX2(device->screen->caps.max_texture_array_layers, 6))
      goto bad_shape;
   bool depth_stencil = format_is_depth_stencil(format->pipe);
   bool read = !shape->usage || shape->usage & RWA_USAGE_SHADER_READ;
   bool write = !shape->usage || shape->usage & RWA_USAGE_SHADER_WRITE;
   if ((multisample || depth_stencil) && shape->usage & RWA_USAGE_SHADER_WRITE)
      goto bad_shape;
   if (multisample || depth_stencil) write = false;
   unsigned bind = (read ? PIPE_BIND_SAMPLER_VIEW : 0) |
      (write ? PIPE_BIND_SHADER_IMAGE : 0) |
      ((shape->usage & RWA_USAGE_RENDER_TARGET || (!shape->usage && depth_stencil)) ?
       (depth_stencil ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET) : 0);
   if (rwa_texture_format_is_xr(shape->pixel_format)) bind |= PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
   if (!bind) bind = PIPE_BIND_SAMPLER_VIEW;
   if (!device->screen->is_format_supported(device->screen, format->pipe, target,
                                           samples > 1 ? samples : 0,
                                           samples > 1 ? samples : 0, bind))
      goto bad_shape;
   *resource = (struct pipe_resource){
      .target = target, .format = format->pipe,
      .width0 = shape->width, .height0 = height, .depth0 = depth,
      .array_size = array_size,
      .last_level = levels - 1, .nr_samples = samples > 1 ? samples : 0,
      .bind = bind | PIPE_BIND_LINEAR, .usage = PIPE_USAGE_DEFAULT,
   };
   return true;
bad_shape:
   say(why, why_size, "heap texture dimensions, format or sample layout are unsupported");
   return false;
}

int
rwa_heap_texture_size(struct rwa_device *device, const struct rwa_texture_shape *shape,
                      size_t *size, size_t *alignment, char *why, size_t why_size)
{
   struct pipe_resource resource;
   uint64_t bytes, align;
   if (!size || !alignment || !heap_texture_template(device, shape, &resource, why, why_size))
      return -1;
   if (!panfrost_resource_heap_layout(device->screen, &resource, &bytes, &align) ||
       bytes > SIZE_MAX || bytes > device->limits.buffer_length) {
      say(why, why_size, "heap texture layout exceeds the allocation limit");
      return -1;
   }
   *size = bytes;
   *alignment = align;
   return 0;
}

struct rwa_texture *
rwa_texture_from_heap(struct rwa_buffer *backing, size_t offset, size_t size,
                      const struct rwa_texture_shape *shape, char *why, size_t why_size)
{
   struct pipe_resource resource;
   if (!backing || offset > backing->size || size > backing->size - offset ||
       !heap_texture_template(backing->device, shape, &resource, why, why_size))
      return NULL;
   struct rwa_texture *texture = calloc(1, sizeof(*texture));
   if (!texture) { say(why, why_size, "out of memory creating heap texture alias"); return NULL; }
   texture->res = panfrost_resource_heap_alias(backing->device->screen, &resource, backing->res,
                                               backing->resource_offset + offset, size);
   if (!texture->res) {
      say(why, why_size, "heap texture range does not fit its backing allocation");
      free(texture);
      return NULL;
   }
   texture->device = backing->device;
   texture->shape = *shape;
   texture->layers = resource.array_size;
   texture->format_name = pixel_format(shape->pixel_format)->name;
   texture->shader_read = resource.bind & PIPE_BIND_SAMPLER_VIEW;
   texture->shader_write = resource.bind & PIPE_BIND_SHADER_IMAGE;
   texture->read_only_memory = backing->read_only;
   texture->surface_handle = backing->surface_handle;
   texture->heap_backing = backing;
   backing->references++;
   if (!texture_init_pvrtc(texture, why, why_size)) {
      rwa_texture_destroy(texture);
      return NULL;
   }
   if (rwa_texture_format_is_xr(shape->pixel_format)) {
      texture->shape.pixel_format = xr_raw_format(shape->pixel_format);
      return xr_wrap_storage(texture, shape, why, why_size);
   }
   return texture;
}

struct rwa_texture *
rwa_texture_from_buffer(struct rwa_buffer *backing, size_t offset, size_t row_stride,
                        const struct rwa_texture_shape *shape, char *why, size_t why_size)
{
   struct pipe_resource resource;
   if (!backing || offset >= backing->size || row_stride > UINT32_MAX ||
       !heap_texture_template(backing->device, shape, &resource, why, why_size))
      return NULL;
   uint64_t row_bytes = util_format_get_stride(resource.format, resource.width0);
   uint64_t rows = util_format_get_nblocksy(resource.format, resource.height0);
   if (resource.target != PIPE_TEXTURE_2D || resource.last_level || resource.array_size != 1 ||
       resource.nr_samples || row_stride < row_bytes || !rows ||
       (rows - 1) * row_stride + row_bytes > backing->size - offset) {
      say(why, why_size, "buffer texture layout exceeds its backing buffer or is unsupported");
      return NULL;
   }
   struct rwa_texture *texture = calloc(1, sizeof(*texture));
   if (!texture) { say(why, why_size, "out of memory creating buffer texture alias"); return NULL; }
   texture->res = panfrost_resource_buffer_alias(backing->device->screen, &resource,
      backing->res, backing->resource_offset + offset, row_stride);
   if (!texture->res) {
      say(why, why_size, "GPU rejected the buffer texture offset or row stride");
      free(texture);
      return NULL;
   }
   texture->device = backing->device;
   texture->shape = *shape;
   texture->layers = 1;
   texture->format_name = pixel_format(shape->pixel_format)->name;
   texture->shader_read = resource.bind & PIPE_BIND_SAMPLER_VIEW;
   texture->shader_write = resource.bind & PIPE_BIND_SHADER_IMAGE;
   texture->read_only_memory = backing->read_only;
   texture->heap_backing = backing;
   backing->references++;
   if (rwa_texture_format_is_xr(shape->pixel_format)) {
      texture->shape.pixel_format = xr_raw_format(shape->pixel_format);
      return xr_wrap_storage(texture, shape, why, why_size);
   }
   return texture;
}
