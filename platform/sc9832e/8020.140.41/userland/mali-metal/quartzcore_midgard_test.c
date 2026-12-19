// SPDX-License-Identifier: MIT

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define PANFROST_DARWIN_IMPLEMENTATION
#include "PanfrostDarwin.h"
#include "air_metal.h"
#include "nir_air.h"
#include "util/ralloc.h"

int
panfrost_darwin_import_memory(int fd, void *data, size_t size,
                             struct panfrost_client_memory *imported)
{
   abort();
}

int
panfrost_darwin_import_surface(int fd, uint32_t id,
                              struct panfrost_client_surface *imported)
{
   abort();
}

int
main(int argc, char **argv)
{
   if (argc != 2 && argc < 9) {
      fprintf(stderr, "usage: %s QuartzCore/default.metallib\n", argv[0]);
      return 1;
   }
   const bool specialized = argc > 2;

   int fd = open(argv[1], O_RDONLY);
   struct stat st;
   if (fd < 0 || fstat(fd, &st) < 0) {
      perror(argv[1]);
      return 1;
   }
   void *data = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
   close(fd);
   if (data == MAP_FAILED) {
      perror(argv[1]);
      return 1;
   }

   void *ctx = ralloc_context(NULL);
   struct air_metallib lib;
   const char *error;
   if (!air_metallib_parse(ctx, data, st.st_size, &lib, &error)) {
      fprintf(stderr, "%s\n", error);
      return 1;
   }
   const struct air_metallib_function *vs = NULL, *fs = NULL;
   for (unsigned i = 0; i < lib.num_functions; i++) {
      const struct air_metallib_function *function = &lib.functions[i];
      if (!strcmp(function->name, specialized ? "fixed_vert_lph_spc" : "fixed_vert_lph_gen"))
         vs = function;
      if (!strcmp(function->name, specialized ? "fixed_frag_lph_cph" : "fixed_frag_lph_cpf"))
         fs = function;
   }
   if (!vs || !fs) {
      fprintf(stderr, "QuartzCore shader pair missing\n");
      return 1;
   }

   char why[1024] = {0};
   struct rwa_device *device = rwa_device_open(why, sizeof(why));
   if (!device)
      goto fail;
   struct rwa_render_shape shape = {
      .color_format = {80, 80}, .color_count = 2, .sample_count = 1,
   };
   unsigned stream = 0;
   if (specialized) {
      shape.color_format[0] = strtoul(argv[2], NULL, 10);
      shape.color_format[1] = strtoul(argv[3], NULL, 10);
      shape.color_blend[0] = (struct rwa_color_blend){
         .blending_enabled = 1, .write_mask = 15,
         .source_rgb_blend_factor = 1, .source_alpha_blend_factor = 1,
         .destination_rgb_blend_factor = strtoul(argv[4], NULL, 10),
         .destination_alpha_blend_factor = strtoul(argv[5], NULL, 10),
      };
      shape.color_blend_count = 2;
      stream = strtoul(argv[6], NULL, 10);
      shape.vertex_layout[stream] = (struct rwa_vertex_layout){
         .stride = strtoul(argv[7], NULL, 10), .step_function = 1, .step_rate = 1,
      };
      unsigned attr_count = strtoul(argv[8], NULL, 10);
      if ((unsigned)argc != 9 + attr_count * 4)
         goto fail;
      for (unsigned i = 0; i < attr_count; i++) {
         char **attr = argv + 9 + 4 * i;
         shape.vertex_attribute[strtoul(attr[0], NULL, 10)] = (struct rwa_vertex_attribute){
            .format = strtoul(attr[1], NULL, 10), .offset = strtoul(attr[2], NULL, 10),
            .buffer_index = strtoul(attr[3], NULL, 10),
         };
      }
   }
   struct rwa_render_info info;
   struct rwa_render *render = rwa_render_create(
      device, vs->bitcode, vs->bitcode_size, vs->name,
      fs->bitcode, fs->bitcode_size, fs->name, &shape, &info, why, sizeof(why));
   if (!render)
      goto fail;
   if (specialized && (info.vertex_buffers != 4 || info.fragment_buffers != 3 ||
                      info.fragment_textures != 4 || info.color_write_masks != 0xf ||
                      info.blend_enabled_mask != 1)) {
      snprintf(why, sizeof(why), "Unexpected pipeline resources: vertex=%u fragment=%u textures=%u mask=%x blend=%x",
               info.vertex_buffers, info.fragment_buffers, info.fragment_textures,
               info.color_write_masks, info.blend_enabled_mask);
      goto fail;
   }

   struct rwa_buffer *vertex = rwa_buffer_create(device, 4096, why, sizeof(why));
   struct rwa_buffer *fragment = rwa_buffer_create(device, 196608, why, sizeof(why));
   if (!vertex || !fragment)
      goto fail;
   uint8_t *vertex_data = rwa_buffer_map(vertex);
   uint8_t *fragment_data = rwa_buffer_map(fragment);
   memset(vertex_data, 0, 4096);
   memset(fragment_data, 0, 196608);
   const uint8_t config[] = {1, 0, 0, 0, 0};
   const float positions[4][12] = {
      {152, 192, 0, 1, 0, 0}, {216, 192, 0, 1, 1, 0},
      {216, 256, 0, 1, 1, 1}, {152, 256, 0, 1, 0, 1},
   };
   const float mvp[] = {
      2.0f / 368, 0, 0, 0, 0, -2.0f / 448, 0, 0,
      0, 0, 0, 0, -1, 1, 0, 1,
   };
   const uint16_t indices[] = {0, 1, 2, 2, 3, 0};
   const uint32_t fragment_config[] = {0x1b, 0, 0x01010000, 0xff};
   memcpy(vertex_data, config, sizeof(config));
   memcpy(vertex_data + 1008, mvp, sizeof(mvp));
   memcpy(vertex_data + 1488, positions, sizeof(positions));
   if (specialized) {
      const float identity[] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
      memcpy(vertex_data + 64, identity, sizeof(identity));
      for (unsigned i = 0; i < 4; i++)
         memset(vertex_data + 1488 + i * 48 + 32, 255, 4);
   }
   memcpy(vertex_data + 1680, indices, sizeof(indices));
   memcpy(fragment_data, fragment_config, sizeof(fragment_config));

   const struct rwa_buffer_bind vertex_table[] = {
      {vertex, 0}, {vertex, 1488}, {vertex, 1008}, {vertex, 64},
      {vertex, 128}, {vertex, 192}, {vertex, 256},
   };
   const struct rwa_buffer_bind fragment_table[] = {
      {fragment, 0}, {fragment, 64}, {fragment, 256}, {fragment, 320},
      {fragment, 384}, {fragment, 448}, {fragment, 512}, {fragment, 576},
      {fragment, 1024}, {fragment, 135168}, {fragment, 139264},
   };
   struct rwa_buffer *vertex_buffers[7], *fragment_buffers[11];
   for (unsigned i = 0; i < 7; i++)
      vertex_buffers[i] = vertex;
   for (unsigned i = 0; i < 11; i++)
      fragment_buffers[i] = fragment;
   struct rwa_texture_shape texture_shape = {
      .pixel_format = 80, .type = 2, .width = 368, .height = 448,
      .depth = 1, .array_length = 1, .mip_levels = 1, .sample_count = 1,
      .usage = 5,
   };
   struct rwa_texture *color[2];
   for (unsigned i = 0; i < 2; i++) {
      color[i] = rwa_texture_create(device, &texture_shape, why, sizeof(why));
      if (!color[i])
         goto fail;
   }

   struct rwa_texture *textures[14] = {0};
   const unsigned texture_count = specialized ? 4 : 14;
   for (unsigned i = specialized ? 3 : 0; i < texture_count; i++) {
      texture_shape.type = i >= 12 ? 7 : 2;
      texture_shape.pixel_format = i == 3 ? (specialized ? 1 : 30) : 80;
      texture_shape.width = texture_shape.height = i == 3 ? 64 : i == 9 ? 32 : 1;
      texture_shape.usage = 1;
      textures[i] = rwa_texture_create(device, &texture_shape, why, sizeof(why));
      if (!textures[i])
         goto fail;
   }
   if (specialized) {
      uint8_t coverage[64 * 64];
      memset(coverage, 128, sizeof(coverage));
      if (rwa_texture_write(textures[3], 0, 0, (unsigned[]){0, 0, 0},
                            (unsigned[]){64, 64, 1}, coverage, 0, why, sizeof(why)))
         goto fail;
   }
   const struct rwa_sampler_state sampler_state = {
      .normalized_coordinates = 1, .max_anisotropy = 1,
   };
   struct rwa_sampler *sampler = rwa_sampler_create(device, &sampler_state, why, sizeof(why));
   if (!sampler)
      goto fail;
   struct rwa_sampler *samplers[] = {sampler, sampler};
   struct rwa_vertex_stream streams[RWA_MAX_VERTEX_BUFFERS + 1] = {0};
   streams[stream] = (struct rwa_vertex_stream){vertex, 1488};

   const float clear[] = {0, 0, 0, 0};
   const struct rwa_draw draw = {
      .color = color, .color_count = 2, .clear_color = clear,
      .vertex_buffer_table = vertex_table, .vertex_buffer_table_count = specialized ? 4 : 7,
      .fragment_buffer_table = fragment_table, .fragment_buffer_table_count = specialized ? 3 : 11,
      .vertex = {.buffers = vertex_buffers, .buffer_count = specialized ? 4 : 7},
      .fragment = {.buffers = fragment_buffers, .buffer_count = specialized ? 3 : 11,
                   .textures = textures, .texture_count = texture_count,
                   .samplers = samplers, .sampler_count = 2},
      .primitive = 3, .vertex_count = 6, .index_buffer = vertex,
      .index_buffer_offset = 1680, .instance_count = 1,
      .vertex_streams = specialized ? streams : NULL,
      .vertex_stream_count = specialized ? info.vertex_streams : 0,
   };
   if (rwa_render_draw(render, &draw, why, sizeof(why)) ||
       rwa_finish(device, why, sizeof(why)))
      goto fail;

   rwa_sampler_destroy(sampler);
   for (unsigned i = specialized ? 3 : 0; i < texture_count; i++)
      rwa_texture_destroy(textures[i]);
   for (unsigned i = 0; i < 2; i++)
      rwa_texture_destroy(color[i]);
   rwa_buffer_destroy(fragment);
   rwa_buffer_destroy(vertex);
   rwa_render_destroy(render);
   rwa_device_close(device);
   ralloc_free(ctx);
   munmap(data, st.st_size);
   return 0;

fail:
   fprintf(stderr, "%s\n", why);
   return 1;
}
