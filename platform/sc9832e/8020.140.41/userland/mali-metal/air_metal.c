/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <float.h>
#include <math.h>

#include "air_metal.h"
#include "PanfrostDarwin.h"

#include "nir.h"
#include "nir_builder.h"
#include "nir_air.h"
#include "air_module.h"

#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/blend.h"
#include "target-helpers/inline_sw_helper.h"
#include "null/null_sw_winsys.h"
#ifdef GALLIUM_PANFROST
#include "panfrost/pan_public.h"

#include "frontend/winsys_handle.h"
#include "drm-uapi/drm_fourcc.h"
#include "drm-uapi/panfrost_drm.h"
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include <xf86drm.h>
#endif
#include "util/format/u_format.h"
#include "util/half_float.h"
#include "util/u_inlines.h"
#include "util/u_sampler.h"
#include "util/u_debug.h"
#include "util/u_gen_mipmap.h"
#include "util/simple_mtx.h"
#include "util/os_time.h"
#include "util/hash_table.h"

#define RWA_FENCE_TIMEOUT_NS 5000000000ull

#define RWA_MAX_TEXTURES RWA_MAX_TEXTURE_BINDINGS

void rwa_pvrtc_decode(const void *, unsigned, unsigned, unsigned, void *);

struct air_module *
rwa_module_open(const void *bytes, size_t size, char *why, size_t why_size)
{
   const char *error = NULL;
   struct air_module *module = air_module_read(NULL, bytes, size, &error);
   if (!module) {
      snprintf(why, why_size, "%s", error);
      ralloc_free((void *)error);
   }
   return module;
}

void
rwa_module_close(struct air_module *module)
{
   ralloc_free(module);
}

enum { RWA_SURFACE_CACHE = 24 };
struct rwa_surface_cache {
   int id;
   unsigned w, h;
   enum pipe_format f;
   struct panfrost_client_surface sb;
   struct pipe_resource *res;
   uint64_t used;
};

struct rwa_device {
   struct pipe_screen *screen;
   struct rwa_device_limits limits;
   int render_fd;
   struct rwa_surface_cache surface_cache[RWA_SURFACE_CACHE];
   uint64_t surface_clock;
   struct pipe_context *pipe;
   void *xr_msaa_shaders[2][2][2][2];
   struct rwa_xr_storage *xr_storages;

   /* NIR's options for this screen, asked once: the translator needs them to know what
    * the consumer can be handed (what it may leave for the backend to lower).
    */
   const struct nir_shader_compiler_options *nir_options;

   unsigned max_threads_per_group;
   unsigned thread_execution_width;

   /* One sampler for the slots nothing was bound to, made when a dispatch first needs
    * it. See rwa_dispatch: a kernel's read() is a texture fetch and ignores the
    * sampler, but softpipe dereferences the state of every unit a shader touches.
    */
   void *default_sampler;

   bool software;

   unsigned ubo_offset_align, ssbo_offset_align;

   /* Every buffer that holds an argument-buffer encoding, so that destroying a texture,
    * a sampler or a buffer can scrub it out of the records that name it. Short by
    * construction: a buffer joins only when something is encoded into it.
    */
   struct rwa_buffer *encoded;

   struct rwa_texture *fb_color[PIPE_MAX_COLOR_BUFS], *fb_depth;

   struct pipe_sampler_view *bound_views[PIPE_SHADER_TYPES][RWA_MAX_TEXTURES];
   void *bound_samplers[PIPE_SHADER_TYPES][RWA_MAX_TEXTURES];
   unsigned n_bound_views[PIPE_SHADER_TYPES], n_bound_samplers[PIPE_SHADER_TYPES];
};

/* Unbind every stage's views and samplers if `p` (a sampler view or a sampler state) is among them, before it is freed. */
static void
unbind_tex_state(struct rwa_device *device, const void *p)
{
   if (!device || !p)
      return;
   for (unsigned st = 0; st < PIPE_SHADER_TYPES; st++) {
      bool hit = false;
      for (unsigned i = 0; i < device->n_bound_views[st] && !hit; i++)
         hit = device->bound_views[st][i] == p;
      for (unsigned i = 0; i < device->n_bound_samplers[st] && !hit; i++)
         hit = device->bound_samplers[st][i] == p;
      if (!hit)
         continue;
      if (device->n_bound_views[st])
         device->pipe->set_sampler_views(device->pipe, st, 0, 0, device->n_bound_views[st], false, NULL);
      if (device->n_bound_samplers[st]) {
         void *none[RWA_MAX_TEXTURES] = { 0 };
         device->pipe->bind_sampler_states(device->pipe, st, 0, device->n_bound_samplers[st], none);
      }
      memset(device->bound_views[st], 0, sizeof(device->bound_views[st]));
      memset(device->bound_samplers[st], 0, sizeof(device->bound_samplers[st]));
      device->n_bound_views[st] = device->n_bound_samplers[st] = 0;
   }
}

struct rwa_argbuf_slot {
   bool set;                      /* this member was encoded at all */
   bool destroyed;                /* ... and the resource it named has been destroyed */
   unsigned kind;                 /* enum rwa_argbuf_kind: which call set it */
   struct rwa_buffer *buffer;     /* RWA_ARGBUF_BUFFER, with Metal's own offset */
   size_t offset;
   struct rwa_texture *texture;   /* RWA_ARGBUF_TEXTURE */
   struct rwa_sampler *sampler;   /* RWA_ARGBUF_SAMPLER */
};

/* One encoding: everything -setArgumentBuffer:offset: named as a destination, until the
 * buffer is destroyed. The slot array grows to the highest id encoded rather than being
 * RWA_MAX_ARGBUF_MEMBERS long, because an application re-encodes a two-member set
 * thousands of times in a frame and sixty-four slots of each would be memory nothing
 * reads. The list is walked linearly: a draw looks an offset up once per set, which is
 * cheap beside the draw itself, and an application with thousands of encodings in one
 * buffer would be the thing to measure before making this a table.
 */
struct rwa_argbuf_encoding {
   struct rwa_argbuf_encoding *next;
   size_t offset;
   unsigned slots;                /* how many the array holds */
   unsigned members;              /* how many of them have been set */
   struct rwa_argbuf_slot *slot;
};

struct rwa_buffer {
   struct rwa_device *device;
   struct pipe_resource *res;
   struct pipe_transfer *xfer;
   void *map;
   size_t size;
   size_t resource_offset;
   unsigned references;
   unsigned surface_handle;
   bool read_only;
   struct rwa_buffer *backing;

   /* The encodings an MTLArgumentEncoder recorded into this buffer, and this buffer's
    * place in the device's list of buffers that hold any -- joined when the first member
    * is encoded, so a buffer that is only ever a buffer costs nothing.
    */
   struct rwa_argbuf_encoding *encodings;
   struct rwa_buffer *next_encoded;
   bool listed;
};

/* A texture, with the shape Metal asked for kept as it was given rather than as it was
 * translated: every sentence this file writes about a texture has to be one a Metal
 * programmer recognises, so a refusal names MTLPixelFormatRGBA32Float and not
 * R32G32B32A32_FLOAT.
 */
struct rwa_pvrtc_storage {
   unsigned references;
   struct pipe_resource *levels[16];
};

struct rwa_xr_storage {
   struct rwa_xr_storage *next;
   unsigned references;
   struct rwa_texture *backing;
   struct pipe_resource *linear[2];
   bool valid[2];
   bool alpha;
   int dirty;
};

struct rwa_texture {
   struct rwa_device *device;
   struct pipe_resource *res;
   struct pipe_sampler_view *view;  /* made when a dispatch first samples it, then kept */
   struct rwa_texture_shape shape;
   const char *format_name;         /* the MTLPixelFormat, spelled out */
   unsigned layers;                 /* array slices, or the six faces of a cube */
   unsigned first_level, first_layer;
   enum pipe_format view_format;
   bool is_view;
   struct rwa_pvrtc_storage *pvrtc;
   unsigned pvrtc_bits, pvrtc_level, pvrtc_layer;
   struct rwa_xr_storage *xr;
   bool xr_packed_view;
   bool external_memory;
   bool read_only_memory;

   bool shader_read, shader_write;

   unsigned surface_handle;

   /* Chlorophyll: its render surface (level 0, layer 0, its own format: the only one a pass makes), made when it is
    * first an attachment and kept, so consecutive draws into it give the same pointer (see rwa_device.fb_color) */
   struct pipe_surface *surface;
   struct rwa_buffer *heap_backing;
};

static enum pipe_format
texture_format(const struct rwa_texture *texture)
{
   return texture->view_format ? texture->view_format : texture->res->format;
}

/* A sampler is a Gallium state object and nothing more. The state it was built from is
 * not kept: a refusal about a sampler happens while it is being created, where the
 * caller's struct is still in hand.
 *
 * TWO state objects, because Metal and Gallium disagree about who decides that a
 * comparison happens. In Metal the INSTRUCTION decides -- sample() and sample_compare()
 * read the same MTLSamplerState, and the sampler only says WHICH comparison -- while in
 * Gallium the sampler decides, through pipe_sampler_state.compare_mode, and softpipe
 * compares on every sample of a sampler that has it set. One state object cannot serve
 * both, so each sampler carries the pair and a stage binds `cso_compare` into exactly
 * the slots a shadow texture instruction reads (compare_sampled_slots below). Both are
 * built at create time: a sampler state is cheap, and building the second one lazily
 * would mean keeping the caller's struct alive for it, which is the thing the comment
 * above says this does not do.
 *
 * This struct is private to this file -- air_metal.h declares `struct rwa_sampler`
 * without a body -- so growing it is not an ABI change and no driver reads it.
 */
struct rwa_sampler {
   struct rwa_device *device;
   void *cso;           /* no comparison: what a plain sample() wants */
   void *cso_compare;   /* the same state with the comparison switched on */
};

struct rwa_slot {
   bool sampled;                 /* AIR_RESOURCE_TEXTURE: wants a sampler view */
   bool stored;                  /* AIR_RESOURCE_IMAGE: wants an image view */
   bool read, write;
   bool shape_known;             /* an instruction with a constant binding was found */
   bool shadow;                  /* a shadow instruction reads it, so Metal's depth2d */
   nir_alu_type type;            /* its base type: float, int or uint */
   bool type_known;              /* ... and whether that type means anything: see below */
   enum glsl_sampler_dim dim;
   bool is_array;

   /* The element type Apple's own metadata declares, out of air.arg_type_name, and the
    * word it wrote it in. This is what a binding is checked against where it exists,
    * because it is the only statement of the element type that did not come through our
    * translation -- and the translation does not always carry one (declared_element).
    */
   nir_alu_type declared_type;
   const char *declared_element;   /* "half", "uint", ...; NULL when none was read */
   unsigned declared_bits;         /* 16 for half/short/ushort, 32 for the rest */
};

struct rwa_compute {
   struct rwa_device *device;
   void *mem_ctx;                 /* the translation: NIR, info, and the strings in it */
   nir_shader *nir;               /* untouched; a dispatch compiles a clone */
   struct air_shader_info info;
   struct rwa_compute_info caps;


   /* the texture slots, as above, and the states built for the samplers the shader
    * declares for itself: those are nothing for a driver to create (rwa_compute_info
    * does not count them), so this library creates them, once, and keeps them with the
    * pipeline whose shader asked for them.
    */
   struct rwa_slot slots[RWA_MAX_TEXTURES];
   void *own_sampler[RWA_MAX_TEXTURES];

   /* and which sampler slots a shadow instruction reads, so a stage binds the
    * comparing state object into those and the plain one everywhere else: struct
    * rwa_sampler says why there are two of each. Read off the NIR by slot_shapes,
    * once, with everything else that comes from the instructions.
    */
   bool compare_sampler[RWA_MAX_TEXTURES];

   /* One compiled state, not a cache. The threadgroup size is a dispatch argument in
    * Metal and a shader constant to both Gallium drivers here, so the state belongs to
    * a size; a caller that alternates two sizes recompiles each time, which is a cost
    * no caller here pays and cheaper than an eviction policy a library cannot choose.
    */
   void *cso;
   unsigned cso_block[3];
   unsigned cso_shared_offsets[31];
   unsigned cso_shared_bytes;
};

/* The argument-buffer recorder, whose own block is further down beside the encode calls
 * but which the three destroy functions above it have to reach: a resource destroyed
 * after it was encoded has to be scrubbed out of the records that name it.
 */
static void argbuf_scrub(struct rwa_device *device, const struct rwa_buffer *buffer,
                         const struct rwa_texture *texture,
                         const struct rwa_sampler *sampler);
static void argbuf_forget_all(struct rwa_buffer *dest);
/* and the mask of Metal buffer indices a module's sets are bound at, which both
 * pipeline-creating calls report and whose definition sits beside check_bindings */
static int argbuf_mask_of(const struct air_shader_info *info, const char *name,
                          unsigned *mask, char *why, size_t why_size);

/* PRINTFLIKE, so that a sentence whose arguments do not match it is a build error.
 * These strings are edited often -- they are the product -- and nothing else checks them.
 */
static void say(char *why, size_t why_size, const char *fmt, ...) PRINTFLIKE(3, 4);

static void
say(char *why, size_t why_size, const char *fmt, ...)
{
   if (!why || !why_size)
      return;
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(why, why_size, fmt, ap);
   va_end(ap);
}

static bool
texture_write_allowed(const struct rwa_texture *texture, const char *operation,
                      char *why, size_t why_size)
{
   if (!texture->read_only_memory)
      return true;

   say(why, why_size, "%s targets a texture backed by read-only client memory", operation);
   return false;
}

static bool
compute_cap(struct pipe_screen *screen, enum pipe_compute_cap cap, uint64_t *out)
{
   uint64_t v[4] = { 0 };

   if (!screen->get_compute_param)
      return false;

   int bytes = screen->get_compute_param(screen, PIPE_SHADER_IR_NIR, cap, v);
   if (bytes == sizeof(uint64_t)) {
      *out = v[0];
   } else if (bytes == sizeof(uint32_t)) {
      /* memcpy and not a cast: some of these caps are 32 bits wide and some 64, and
       * reading a word of one through a pointer to the other is what the compiler is
       * allowed to assume never happens.
       */
      uint32_t narrow;
      memcpy(&narrow, v, sizeof(narrow));
      *out = narrow;
   } else {
      return false;
   }
   return true;
}

static int
type_size_vec4(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

static bool
lower_tex_unit_cb(nir_builder *b, nir_instr *instr, void *data)
{
   (void)b; (void)data;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (tex->sampler_index == tex->texture_index)
      return false;
   tex->sampler_index = tex->texture_index;
   return true;
}

static void
finalize_for_gallium(nir_shader *nir, const struct rwa_device *device)
{
   struct pipe_screen *screen = device->screen;
   // Softpipe's sampler binding aliases each sampler to its texture unit.
   if (device->software) {
      nir_shader_instructions_pass(nir, lower_tex_unit_cb, nir_metadata_all, NULL);
   }

   NIR_PASS(_, nir, nir_lower_system_values);
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      const struct nir_lower_sysvals_to_varyings_options pos_opts = {
         .frag_coord = !screen->caps.fs_position_is_sysval,
         .front_face = !screen->caps.fs_face_is_integer_sysval,
         .point_coord = !screen->caps.fs_point_is_sysval,
      };
      nir_foreach_function_impl(impl, nir) {
         nir_builder builder = nir_builder_create(impl);
         nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
               if (instr->type != nir_instr_type_intrinsic) continue;
               nir_intrinsic_instr *intrinsic = nir_instr_as_intrinsic(instr);
               gl_varying_slot location;
               const struct glsl_type *type;
               switch (intrinsic->intrinsic) {
               case nir_intrinsic_load_frag_coord:
                  if (!pos_opts.frag_coord) continue;
                  location = VARYING_SLOT_POS; type = glsl_vec4_type(); break;
               case nir_intrinsic_load_point_coord:
                  if (!pos_opts.point_coord) continue;
                  location = VARYING_SLOT_PNTC; type = glsl_vec2_type(); break;
               case nir_intrinsic_load_front_face:
                  if (!pos_opts.front_face) continue;
                  location = VARYING_SLOT_FACE; type = glsl_bool_type(); break;
               default: continue;
               }
               nir_variable *input = NULL;
               nir_foreach_shader_in_variable(var, nir)
                  if (var->data.location == location) { input = var; break; }
               if (!input) {
                  input = nir_variable_create(nir, nir_var_shader_in, type, NULL);
                  input->data.location = location;
                  input->data.driver_location = nir->num_inputs++;
               }
               if (location == VARYING_SLOT_FACE)
                  input->data.interpolation = INTERP_MODE_FLAT;
               builder.cursor = nir_before_instr(instr);
               nir_def_rewrite_uses(&intrinsic->def, nir_load_var(&builder, input));
               nir_instr_remove(instr);
            }
         }
         nir_metadata_preserve(impl, nir_metadata_control_flow);
      }
   }
   /* An options struct of all-false and not NULL, which are not the same thing here and
    * the difference is a trap. nir_lower_system_values *introduces*
    * load_base_workgroup_id when it lowers SYSTEM_VALUE_WORKGROUP_ID, and the only
    * thing that removes it again is
    *
    *     if (options && !options->has_base_workgroup_id)
    *        return nir_imm_zero(...);
    *
    * so NULL reads as "the driver has base workgroup ids" -- the opposite of what is
    * wanted -- and the intrinsic survives into the backend. With softpipe that is an
    * assertion in nir_to_tgsi rather than a message, and it stopped every kernel that
    * asks for its workgroup id. Zero is also the right answer here: rwa_dispatch
    * launches its grid from the origin, as Metal's own dispatch does.
    */
   static const nir_lower_compute_system_values_options cs_options = { 0 };
   NIR_PASS(_, nir, nir_lower_compute_system_values, &cs_options);

   // Panfrost lowers the viewport transform on vertex output derefs before lowering I/O.
   if (device->software || nir->info.stage != MESA_SHADER_VERTEX)
      NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
               type_size_vec4, nir_lower_io_use_interpolated_input_intrinsics);
}

struct rwa_device *
rwa_device_open(char *why, size_t why_size)
{
   struct rwa_device *device = calloc(1, sizeof(*device));
   if (!device) {
      say(why, why_size, "out of memory making a device");
      return NULL;
   }

   /* NIR's type system is a process-wide singleton with a reference count; the
    * translator builds types, so it has to be up before air_to_nir and may go down
    * again when the last device closes.
    */
   glsl_type_singleton_init_or_ref();

   bool software = debug_get_bool_option("RWA_SOFTWARE", false);
   device->software = software;

#ifdef GALLIUM_PANFROST
   if (!software) {
      int fd = drmOpenWithType("panfrost", NULL, DRM_NODE_RENDER);
      if (fd < 0) {
         say(why, why_size, "the Panfrost IOKit connection could not be opened");
         goto fail;
      }
      device->render_fd = fd;
      static const driOptionDescription options[] = {
#include "panfrost/driinfo_panfrost.h"
      };
      static driOptionCache option_info, option_cache;
      static bool initialized = false;
      static simple_mtx_t option_lock = SIMPLE_MTX_INITIALIZER;
      simple_mtx_lock(&option_lock);
      if (!initialized) {
         driParseOptionInfo(&option_info, options, ARRAY_SIZE(options));
         initialized = true;
      }
      const struct pipe_screen_config config = {.options = &option_cache, .options_info = &option_info};
      device->screen = panfrost_create_screen(fd, &config, NULL);
      simple_mtx_unlock(&option_lock);
      if (!device->screen) {
         say(why, why_size, "Panfrost could not initialize a Gallium screen");
         goto fail;
      }
   }
#else
   if (!software) {
      say(why, why_size, "this build of the library has no GPU driver in it, only "
                         "software rasterisation");
      goto fail;
   }
#endif

   if (!device->screen)
      device->screen = sw_screen_create(null_sw_create());
   if (!device->screen) {
      say(why, why_size, "no Gallium screen could be created at all");
      goto fail;
   }

   device->nir_options =
      device->screen->get_compiler_options(device->screen, PIPE_SHADER_IR_NIR,
                                           PIPE_SHADER_COMPUTE);
   if (!device->nir_options) {
      say(why, why_size, "%s takes no NIR, so no Metal shader can be given to it",
          device->screen->get_name(device->screen));
      goto fail;
   }

   /* The context, one per device: it is what compiles a shader, binds buffers, launches
    * a grid and hands out fences. Flags zero on purpose -- not PIPE_CONTEXT_PREFER_THREADED,
    * so there is no Gallium worker thread between this library and the driver. A map held
    * across a dispatch (rwa_buffer_map) is a direct mapping of the kernel's buffer only
    * while that is true.
    */
   device->pipe = device->screen->context_create(device->screen, NULL, 0);
   if (!device->pipe) {
      say(why, why_size, "%s gave no context, so nothing can be dispatched on it",
          device->screen->get_name(device->screen));
      goto fail;
   }

   uint64_t v;
   device->max_threads_per_group =
      compute_cap(device->screen, PIPE_COMPUTE_CAP_MAX_THREADS_PER_BLOCK, &v) ? v : 0;
   device->thread_execution_width =
      compute_cap(device->screen, PIPE_COMPUTE_CAP_SUBGROUP_SIZES, &v) ? v : 1;
   if (!device->max_threads_per_group || !device->thread_execution_width) {
      say(why, why_size, "Panfrost reported incomplete compute capabilities");
      goto fail;
   }

   uint64_t block[3] = {0};
   if (!device->screen->get_compute_param ||
       device->screen->get_compute_param(device->screen, PIPE_SHADER_IR_NIR,
           PIPE_COMPUTE_CAP_MAX_BLOCK_SIZE, block) != sizeof(block) ||
       !compute_cap(device->screen, PIPE_COMPUTE_CAP_MAX_LOCAL_SIZE, &v) || !v || v > UINT32_MAX) {
      say(why, why_size, "Panfrost did not report compute limits");
      goto fail;
   }
   device->limits.threadgroup_memory = v;
   if (device->screen->get_compute_param(device->screen, PIPE_SHADER_IR_NIR,
       PIPE_COMPUTE_CAP_MAX_GRID_SIZE, device->limits.groups) != sizeof(device->limits.groups)) {
      say(why, why_size, "Panfrost did not report grid limits");
      goto fail;
   }
   for (unsigned i = 0; i < 3; i++) {
      if (!block[i] || block[i] > UINT16_MAX || !device->limits.groups[i]) {
         say(why, why_size, "Panfrost reported an invalid compute block dimension");
         goto fail;
      }
      device->limits.threads[i] = block[i];
   }
   if (!compute_cap(device->screen, PIPE_COMPUTE_CAP_MAX_MEM_ALLOC_SIZE, &v) || !v) {
      say(why, why_size, "Panfrost did not report its allocation limit");
      goto fail;
   }
   device->limits.buffer_length = MIN2(v, UINT32_MAX - 4095U);
   if (!compute_cap(device->screen, PIPE_COMPUTE_CAP_MAX_GLOBAL_SIZE, &v) || !v) {
      say(why, why_size, "Panfrost did not report its working set limit");
      goto fail;
   }
   device->limits.working_set = v;
   for (unsigned count = 1; count <= 8; count *= 2) {
      if (device->screen->is_format_supported(device->screen, PIPE_FORMAT_B8G8R8A8_UNORM,
          PIPE_TEXTURE_2D, count, count, PIPE_BIND_RENDER_TARGET)) {
         device->limits.sample_counts |= 1U << count;
      }
   }

   device->ubo_offset_align = MAX2(device->screen->caps.constant_buffer_offset_alignment, 1);
   device->ssbo_offset_align = MAX2(device->screen->caps.shader_buffer_offset_alignment, 1);

   return device;

fail:
   if (device->pipe)
      device->pipe->destroy(device->pipe);
   if (device->screen)
      device->screen->destroy(device->screen);
   free(device);
   glsl_type_singleton_decref();
   return NULL;
}

const char *
rwa_device_name(struct rwa_device *device)
{

   const char *name = device->screen->get_name(device->screen);
   return name ? name : "unknown GPU";
}

const struct rwa_device_limits *
rwa_device_get_limits(const struct rwa_device *device)
{
   return &device->limits;
}

struct rwa_buffer *
rwa_buffer_create(struct rwa_device *device, size_t size, char *why, size_t why_size)
{
   if (size == 0 || size > device->limits.buffer_length) {
      say(why, why_size, "buffer size %zu exceeds the GPU allocation limit or is zero", size);
      return NULL;
   }

   struct rwa_buffer *buffer = calloc(1, sizeof(*buffer));
   if (!buffer) {
      say(why, why_size, "out of memory making a buffer");
      return NULL;
   }
   buffer->device = device;
   buffer->size = size;
   buffer->references = 1;

   buffer->res = pipe_buffer_create(device->screen,
                                    PIPE_BIND_SHADER_BUFFER | PIPE_BIND_CONSTANT_BUFFER |
                                    PIPE_BIND_INDEX_BUFFER,
                                    PIPE_USAGE_STAGING, size);
   if (!buffer->res) {
      say(why, why_size, "Panfrost could not allocate %zu buffer bytes", size);
      free(buffer);
      return NULL;
   }

   buffer->map = pipe_buffer_map(device->pipe, buffer->res,
                                 PIPE_MAP_READ | PIPE_MAP_WRITE, &buffer->xfer);
   if (!buffer->map) {
      say(why, why_size, "%zu bytes were allocated but could not be mapped for the "
                         "processor", size);
      pipe_resource_reference(&buffer->res, NULL);
      free(buffer);
      return NULL;
   }
   return buffer;
}

void *
rwa_buffer_map(struct rwa_buffer *buffer)
{
   return buffer->map;
}

struct rwa_buffer *
rwa_buffer_from_memory(struct rwa_device *device, void *memory, size_t size,
                       char *why, size_t why_size)
{
   if (!device || !memory || !size || size > device->limits.buffer_length ||
       size > UINT32_MAX || ((uintptr_t)memory & 4095) || (size & 4095) ||
       size > UINTPTR_MAX - (uintptr_t)memory) {
      say(why, why_size, "shared buffer memory must cover a valid page-aligned range within the GPU allocation limit");
      return NULL;
   }
   if (device->software || !device->screen->resource_from_handle) {
      say(why, why_size, "this GPU cannot import caller-owned buffer memory");
      return NULL;
   }
   struct rwa_buffer *buffer = calloc(1, sizeof(*buffer));
   if (!buffer) {
      say(why, why_size, "out of memory importing a shared buffer");
      return NULL;
   }
   struct panfrost_client_memory imported = {0};
   int status = panfrost_darwin_import_memory(device->render_fd, memory, size, &imported);
   if (status) {
      say(why, why_size, "shared buffer import failed: IOReturn=0x%08x size=%zu", (unsigned)status, size);
      free(buffer);
      return NULL;
   }
   struct pipe_resource templ = {
      .target = PIPE_BUFFER, .format = PIPE_FORMAT_R8_UNORM,
      .width0 = size, .height0 = 1, .depth0 = 1, .array_size = 1,
      .bind = PIPE_BIND_SHADER_BUFFER | PIPE_BIND_CONSTANT_BUFFER | PIPE_BIND_INDEX_BUFFER,
      .usage = PIPE_USAGE_STAGING, .flags = PIPE_RESOURCE_FLAG_MAP_PERSISTENT,
   };
   struct winsys_handle handle = {
      .type = WINSYS_HANDLE_TYPE_KMS, .handle = imported.handle,
      .size = imported.size, .modifier = DRM_FORMAT_MOD_LINEAR,
   };
   buffer->res = device->screen->resource_from_handle(device->screen, &templ, &handle,
                                                     PIPE_HANDLE_USAGE_SHADER_WRITE);
   if (!buffer->res) {
      if (drmCloseBufferHandle(device->render_fd, imported.handle)) {
         say(why, why_size, "shared buffer import rollback failed: %s", strerror(errno));
      } else {
         say(why, why_size, "Panfrost rejected the shared buffer layout");
      }
      free(buffer);
      return NULL;
   }
   buffer->device = device;
   buffer->size = size;
   buffer->map = memory;
   buffer->surface_handle = imported.handle;
   buffer->read_only = (imported.flags & PANFROST_CLIENT_MEMORY_READ_ONLY) != 0;
   buffer->references = 1;
   return buffer;
}

size_t
rwa_buffer_size(struct rwa_buffer *buffer)
{
   return buffer->size;
}

void
rwa_buffer_destroy(struct rwa_buffer *buffer)
{
   if (!buffer)
      return;
   if (--buffer->references)
      return;
   /* Out of every argument-buffer record that named it, and then its own records go:
    * see argbuf_scrub -- a pointer left in a record is memory this library would
    * dereference at the next draw, where Metal's own stale handle would at worst be
    * read by the GPU.
    */
   argbuf_scrub(buffer->device, buffer, NULL, NULL);
   argbuf_forget_all(buffer);
   if (buffer->xfer)
      pipe_buffer_unmap(buffer->device->pipe, buffer->xfer);
   pipe_resource_reference(&buffer->res, NULL);
   rwa_buffer_destroy(buffer->backing);
   free(buffer);
}

/* Metal's own numbers, which the contract hands over raw (air_metal.h) and which this
 * file is the only one to have to know. Spelled out rather than compared as literals,
 * because a refusal that says "type 9" helps nobody and the names are the vocabulary
 * the caller used.
 */
enum {
   RWA_TYPE_1D = 0, RWA_TYPE_1D_ARRAY = 1,
   RWA_TYPE_2D = 2, RWA_TYPE_2D_ARRAY = 3, RWA_TYPE_2D_MULTISAMPLE = 4,
   RWA_TYPE_CUBE = 5, RWA_TYPE_CUBE_ARRAY = 6,
   RWA_TYPE_3D = 7, RWA_TYPE_2D_MULTISAMPLE_ARRAY = 8, RWA_TYPE_TEXTURE_BUFFER = 9,
};

enum {   /* MTLTextureUsage, a mask */
   RWA_USAGE_SHADER_READ = 0x1, RWA_USAGE_SHADER_WRITE = 0x2,
   RWA_USAGE_RENDER_TARGET = 0x4, RWA_USAGE_PIXEL_FORMAT_VIEW = 0x10,
};

enum {   /* MTLSamplerAddressMode -- and see sampler_state_from_air about its numbering */
   RWA_ADDRESS_CLAMP_TO_EDGE = 0, RWA_ADDRESS_MIRROR_CLAMP_TO_EDGE = 1,
   RWA_ADDRESS_REPEAT = 2, RWA_ADDRESS_MIRROR_REPEAT = 3,
   RWA_ADDRESS_CLAMP_TO_ZERO = 4, RWA_ADDRESS_CLAMP_TO_BORDER = 5,
};

enum {   /* MTLSamplerMinMagFilter, MTLSamplerMipFilter */
   RWA_FILTER_NEAREST = 0, RWA_FILTER_LINEAR = 1,
   RWA_MIP_NOT_MIPMAPPED = 0, RWA_MIP_NEAREST = 1, RWA_MIP_LINEAR = 2,
};

static const char *
texture_type_name(unsigned type)
{
   static const char *const names[] = {
      "MTLTextureType1D", "MTLTextureType1DArray", "MTLTextureType2D",
      "MTLTextureType2DArray", "MTLTextureType2DMultisample", "MTLTextureTypeCube",
      "MTLTextureTypeCubeArray", "MTLTextureType3D", "MTLTextureType2DMultisampleArray",
      "MTLTextureTypeTextureBuffer",
   };
   return type < ARRAY_SIZE(names) ? names[type] : NULL;
}

struct rwa_pixel_format {
   unsigned mtl;
   const char *name;
   enum pipe_format pipe;
};

static const struct rwa_pixel_format rwa_pixel_formats[] = {
   {   1, "MTLPixelFormatA8Unorm",         PIPE_FORMAT_A8_UNORM },
   {  10, "MTLPixelFormatR8Unorm",         PIPE_FORMAT_R8_UNORM },
   {  11, "MTLPixelFormatR8Unorm_sRGB",    PIPE_FORMAT_R8_SRGB },
   {  12, "MTLPixelFormatR8Snorm",         PIPE_FORMAT_R8_SNORM },
   {  13, "MTLPixelFormatR8Uint",          PIPE_FORMAT_R8_UINT },
   {  14, "MTLPixelFormatR8Sint",          PIPE_FORMAT_R8_SINT },
   {  20, "MTLPixelFormatR16Unorm",        PIPE_FORMAT_R16_UNORM },
   {  22, "MTLPixelFormatR16Snorm",        PIPE_FORMAT_R16_SNORM },
   {  23, "MTLPixelFormatR16Uint",         PIPE_FORMAT_R16_UINT },
   {  24, "MTLPixelFormatR16Sint",         PIPE_FORMAT_R16_SINT },
   {  25, "MTLPixelFormatR16Float",        PIPE_FORMAT_R16_FLOAT },
   {  30, "MTLPixelFormatRG8Unorm",        PIPE_FORMAT_R8G8_UNORM },
   {  31, "MTLPixelFormatRG8Unorm_sRGB",   PIPE_FORMAT_R8G8_SRGB },
   {  32, "MTLPixelFormatRG8Snorm",        PIPE_FORMAT_R8G8_SNORM },
   {  33, "MTLPixelFormatRG8Uint",         PIPE_FORMAT_R8G8_UINT },
   {  34, "MTLPixelFormatRG8Sint",         PIPE_FORMAT_R8G8_SINT },

   /* The packed 16-bit four, by the reading argued above: the first channel of the
    * Metal name is at the least significant bits, which is also Gallium's rule, so the
    * two names are the same letters in the same order.
    */
   {  40, "MTLPixelFormatB5G6R5Unorm",     PIPE_FORMAT_R5G6B5_UNORM },
   {  41, "MTLPixelFormatA1BGR5Unorm",     PIPE_FORMAT_A1R5G5B5_UNORM },
   {  42, "MTLPixelFormatABGR4Unorm",      PIPE_FORMAT_A4R4G4B4_UNORM },
   {  43, "MTLPixelFormatBGR5A1Unorm",     PIPE_FORMAT_R5G5B5A1_UNORM },
   {  53, "MTLPixelFormatR32Uint",         PIPE_FORMAT_R32_UINT },
   {  54, "MTLPixelFormatR32Sint",         PIPE_FORMAT_R32_SINT },
   {  55, "MTLPixelFormatR32Float",        PIPE_FORMAT_R32_FLOAT },
   {  60, "MTLPixelFormatRG16Unorm",       PIPE_FORMAT_R16G16_UNORM },
   {  62, "MTLPixelFormatRG16Snorm",       PIPE_FORMAT_R16G16_SNORM },
   {  63, "MTLPixelFormatRG16Uint",        PIPE_FORMAT_R16G16_UINT },
   {  64, "MTLPixelFormatRG16Sint",        PIPE_FORMAT_R16G16_SINT },
   {  65, "MTLPixelFormatRG16Float",       PIPE_FORMAT_R16G16_FLOAT },
   {  70, "MTLPixelFormatRGBA8Unorm",      PIPE_FORMAT_R8G8B8A8_UNORM },
   {  71, "MTLPixelFormatRGBA8Unorm_sRGB", PIPE_FORMAT_R8G8B8A8_SRGB },
   {  72, "MTLPixelFormatRGBA8Snorm",      PIPE_FORMAT_R8G8B8A8_SNORM },
   {  73, "MTLPixelFormatRGBA8Uint",       PIPE_FORMAT_R8G8B8A8_UINT },
   {  74, "MTLPixelFormatRGBA8Sint",       PIPE_FORMAT_R8G8B8A8_SINT },
   {  80, "MTLPixelFormatBGRA8Unorm",      PIPE_FORMAT_B8G8R8A8_UNORM },
   {  81, "MTLPixelFormatBGRA8Unorm_sRGB", PIPE_FORMAT_B8G8R8A8_SRGB },
   { 550, "MTLPixelFormatRGB10A8_2P_XR10 (as BGRA8)",  PIPE_FORMAT_B8G8R8A8_UNORM },
   { 552, "MTLPixelFormatBGRA10_XR",       PIPE_FORMAT_R16G16B16A16_FLOAT },
   { 553, "MTLPixelFormatBGRA10_XR_sRGB",  PIPE_FORMAT_R16G16B16A16_FLOAT },
   { 554, "MTLPixelFormatBGR10_XR",        PIPE_FORMAT_R16G16B16X16_FLOAT },
   { 555, "MTLPixelFormatBGR10_XR_sRGB",   PIPE_FORMAT_R16G16B16X16_FLOAT },
   { 90, "MTLPixelFormatRGB10A2Unorm", PIPE_FORMAT_R10G10B10A2_UNORM },
   { 91, "MTLPixelFormatRGB10A2Uint", PIPE_FORMAT_R10G10B10A2_UINT },
   { 92, "MTLPixelFormatRG11B10Float", PIPE_FORMAT_R11G11B10_FLOAT },
   { 93, "MTLPixelFormatRGB9E5Float", PIPE_FORMAT_R9G9B9E5_FLOAT },
   { 94, "MTLPixelFormatBGR10A2Unorm", PIPE_FORMAT_B10G10R10A2_UNORM },
   { 160, "MTLPixelFormatPVRTC_RGB_2BPP", PIPE_FORMAT_R8G8B8A8_UNORM },
   { 161, "MTLPixelFormatPVRTC_RGB_2BPP_sRGB", PIPE_FORMAT_R8G8B8A8_SRGB },
   { 162, "MTLPixelFormatPVRTC_RGB_4BPP", PIPE_FORMAT_R8G8B8A8_UNORM },
   { 163, "MTLPixelFormatPVRTC_RGB_4BPP_sRGB", PIPE_FORMAT_R8G8B8A8_SRGB },
   { 164, "MTLPixelFormatPVRTC_RGBA_2BPP", PIPE_FORMAT_R8G8B8A8_UNORM },
   { 165, "MTLPixelFormatPVRTC_RGBA_2BPP_sRGB", PIPE_FORMAT_R8G8B8A8_SRGB },
   { 166, "MTLPixelFormatPVRTC_RGBA_4BPP", PIPE_FORMAT_R8G8B8A8_UNORM },
   { 167, "MTLPixelFormatPVRTC_RGBA_4BPP_sRGB", PIPE_FORMAT_R8G8B8A8_SRGB },
   { 170, "MTLPixelFormatEAC_R11Unorm", PIPE_FORMAT_ETC2_R11_UNORM },
   { 172, "MTLPixelFormatEAC_R11Snorm", PIPE_FORMAT_ETC2_R11_SNORM },
   { 174, "MTLPixelFormatEAC_RG11Unorm", PIPE_FORMAT_ETC2_RG11_UNORM },
   { 176, "MTLPixelFormatEAC_RG11Snorm", PIPE_FORMAT_ETC2_RG11_SNORM },
   { 178, "MTLPixelFormatEAC_RGBA8", PIPE_FORMAT_ETC2_RGBA8 },
   { 179, "MTLPixelFormatEAC_RGBA8_sRGB", PIPE_FORMAT_ETC2_SRGBA8 },
   { 180, "MTLPixelFormatETC2_RGB8", PIPE_FORMAT_ETC2_RGB8 },
   { 181, "MTLPixelFormatETC2_RGB8_sRGB", PIPE_FORMAT_ETC2_SRGB8 },
   { 182, "MTLPixelFormatETC2_RGB8A1", PIPE_FORMAT_ETC2_RGB8A1 },
   { 183, "MTLPixelFormatETC2_RGB8A1_sRGB", PIPE_FORMAT_ETC2_SRGB8A1 },
   { 240, "MTLPixelFormatGBGR422", PIPE_FORMAT_G8R8_G8B8_UNORM },
   { 241, "MTLPixelFormatBGRG422", PIPE_FORMAT_R8G8_B8G8_UNORM },
   { 261, "MTLPixelFormatX32_Stencil8", PIPE_FORMAT_X32_S8X24_UINT },
   { 103, "MTLPixelFormatRG32Uint",        PIPE_FORMAT_R32G32_UINT },
   { 104, "MTLPixelFormatRG32Sint",        PIPE_FORMAT_R32G32_SINT },
   { 105, "MTLPixelFormatRG32Float",       PIPE_FORMAT_R32G32_FLOAT },
   { 110, "MTLPixelFormatRGBA16Unorm",     PIPE_FORMAT_R16G16B16A16_UNORM },
   { 112, "MTLPixelFormatRGBA16Snorm",     PIPE_FORMAT_R16G16B16A16_SNORM },
   { 113, "MTLPixelFormatRGBA16Uint",      PIPE_FORMAT_R16G16B16A16_UINT },
   { 114, "MTLPixelFormatRGBA16Sint",      PIPE_FORMAT_R16G16B16A16_SINT },
   { 115, "MTLPixelFormatRGBA16Float",     PIPE_FORMAT_R16G16B16A16_FLOAT },
   { 123, "MTLPixelFormatRGBA32Uint",      PIPE_FORMAT_R32G32B32A32_UINT },
   { 124, "MTLPixelFormatRGBA32Sint",      PIPE_FORMAT_R32G32B32A32_SINT },
   { 125, "MTLPixelFormatRGBA32Float",     PIPE_FORMAT_R32G32B32A32_FLOAT },

   { 186, "MTLPixelFormatASTC_4x4_sRGB", PIPE_FORMAT_ASTC_4x4_SRGB },
   { 187, "MTLPixelFormatASTC_5x4_sRGB", PIPE_FORMAT_ASTC_5x4_SRGB },
   { 188, "MTLPixelFormatASTC_5x5_sRGB", PIPE_FORMAT_ASTC_5x5_SRGB },
   { 189, "MTLPixelFormatASTC_6x5_sRGB", PIPE_FORMAT_ASTC_6x5_SRGB },
   { 190, "MTLPixelFormatASTC_6x6_sRGB", PIPE_FORMAT_ASTC_6x6_SRGB },
   { 191, "MTLPixelFormatASTC_8x5_sRGB", PIPE_FORMAT_ASTC_8x5_SRGB },
   { 192, "MTLPixelFormatASTC_8x6_sRGB", PIPE_FORMAT_ASTC_8x6_SRGB },
   { 193, "MTLPixelFormatASTC_8x8_sRGB", PIPE_FORMAT_ASTC_8x8_SRGB },
   { 194, "MTLPixelFormatASTC_10x5_sRGB", PIPE_FORMAT_ASTC_10x5_SRGB },
   { 195, "MTLPixelFormatASTC_10x6_sRGB", PIPE_FORMAT_ASTC_10x6_SRGB },
   { 196, "MTLPixelFormatASTC_10x8_sRGB", PIPE_FORMAT_ASTC_10x8_SRGB },
   { 197, "MTLPixelFormatASTC_10x10_sRGB", PIPE_FORMAT_ASTC_10x10_SRGB },
   { 198, "MTLPixelFormatASTC_12x10_sRGB", PIPE_FORMAT_ASTC_12x10_SRGB },
   { 199, "MTLPixelFormatASTC_12x12_sRGB", PIPE_FORMAT_ASTC_12x12_SRGB },
   { 204, "MTLPixelFormatASTC_4x4_LDR", PIPE_FORMAT_ASTC_4x4 },
   { 205, "MTLPixelFormatASTC_5x4_LDR", PIPE_FORMAT_ASTC_5x4 },
   { 206, "MTLPixelFormatASTC_5x5_LDR", PIPE_FORMAT_ASTC_5x5 },
   { 207, "MTLPixelFormatASTC_6x5_LDR", PIPE_FORMAT_ASTC_6x5 },
   { 208, "MTLPixelFormatASTC_6x6_LDR", PIPE_FORMAT_ASTC_6x6 },
   { 209, "MTLPixelFormatASTC_8x5_LDR", PIPE_FORMAT_ASTC_8x5 },
   { 210, "MTLPixelFormatASTC_8x6_LDR", PIPE_FORMAT_ASTC_8x6 },
   { 211, "MTLPixelFormatASTC_8x8_LDR", PIPE_FORMAT_ASTC_8x8 },
   { 212, "MTLPixelFormatASTC_10x5_LDR", PIPE_FORMAT_ASTC_10x5 },
   { 213, "MTLPixelFormatASTC_10x6_LDR", PIPE_FORMAT_ASTC_10x6 },
   { 214, "MTLPixelFormatASTC_10x8_LDR", PIPE_FORMAT_ASTC_10x8 },
   { 215, "MTLPixelFormatASTC_10x10_LDR", PIPE_FORMAT_ASTC_10x10 },
   { 216, "MTLPixelFormatASTC_12x10_LDR", PIPE_FORMAT_ASTC_12x10 },
   { 217, "MTLPixelFormatASTC_12x12_LDR", PIPE_FORMAT_ASTC_12x12 },

   /* Depth and stencil. These are in the same table because a depth texture is a
    * texture (air_metal.h) and every caller asks for one the same way; what the format
    * changes is which binding it can have and how its texels are read, and both of
    * those are decided from the format itself below, never from a second list.
    *
    * The four are the ones iOS has and Gallium names the same bytes for. The depth
    * aspect of each is the identity on memory -- 16-bit normalised, 32-bit float -- and
    * Z32_FLOAT_S8X24_UINT is Gallium's spelling of "32-bit depth, 8-bit stencil, the
    * rest padding", which is Metal's Depth32Float_Stencil8 exactly. What this library
    * never does is pack or unpack those by hand: rwa_depth_read goes through
    * util_format's own unpackers, because the one thing worse than declining a depth
    * format is returning a depth that is nearly right.
    */
   { 250, "MTLPixelFormatDepth16Unorm",    PIPE_FORMAT_Z16_UNORM },
   { 252, "MTLPixelFormatDepth32Float",    PIPE_FORMAT_Z32_FLOAT },
   { 253, "MTLPixelFormatStencil8",        PIPE_FORMAT_S8_UINT },
   { 260, "MTLPixelFormatDepth32Float_Stencil8", PIPE_FORMAT_Z32_FLOAT_S8X24_UINT },
};

static bool
format_has_depth(enum pipe_format f)
{
   return util_format_has_depth(util_format_description(f));
}

static bool
format_has_stencil(enum pipe_format f)
{
   return util_format_has_stencil(util_format_description(f));
}

static bool
format_is_depth_stencil(enum pipe_format f)
{
   return format_has_depth(f) || format_has_stencil(f);
}

/*
 * THE FOUR PACKED 16-BIT FORMATS ARE OFF BY DEFAULT, and that is not timidity: the
 * table above says which pipe_format each Metal name means under the reading taken,
 * and `air_metal_test --pixel-formats` measures that THIS LIBRARY implements that
 * reading exactly -- 15 probes, a word with one field set, a real draw, 15 in the
 * channel the reading claims. What no measurement on this machine can reach is whether
 * the reading is APPLE's. Nothing here states the bit positions: Apple's own
 * MTLPixelFormat.h carries no comment on them and Metal.framework's binary carries the
 * names and the values and no layout. The remaining support is an inference from the
 * packed 32-bit formats whose layouts other standards fix -- RGB9E5Float, RG11B10Float,
 * RGB10A2Unorm, all of which put the FIRST-NAMED channel in the LOW bits -- and an
 * inference is not a measurement.
 *
 * The experiment that settles it needs Apple's own code to display a word this library
 * wrote, which is a boot and not a test here: under the other reading red and blue are
 * exchanged, so a surface this port draws cyan would be yellow and the other way round.
 * SERVED BY DEFAULT NOW, and the order is the MIRROR of what it was. The boot that
 * served them under the first reading drew the home screen's wallpaper layer -- flat,
 * unblended, the bottom of the stack and 8 004 sampled pixels of it -- as exactly
 * (255, 12, 12) where the wallpaper is blue. That is the sign this file wrote down in
 * advance: under the other reading red and blue are exchanged. Inverting that pixel
 * through our own packing and back out through each candidate layout, the only
 * readings that make it a blue are the ones with red and blue exchanged, and of those
 * only the PURE EXCHANGE -- same field offsets, same widths -- leaves the rest of the
 * picture clean: moving the one-bit alpha as well misaligns the five-bit fields and
 * shows as visible striping across the icons, which the real screen does not have.
 * Re-rendered through the exchange, the whole page reads as iOS: a solid blue ground,
 * white labels, a blue-to-violet Weather icon with a white cloud (logs/packed.png).
 *
 * So Gallium's names and Metal's run in OPPOSITE directions over the colour channels,
 * with the alpha where the name puts it -- Metal's B5G6R5 is Gallium's R5G6B5, Metal's
 * BGR5A1 is Gallium's R5G5B5A1. All four of the first mappings were made by one rule
 * and one measurement falsified the rule, so all four move together.
 *
 * `RWA_PACKED16=0` declines them again, which is how the boot before this one ran and
 * is what to set if they ever need taking out of the picture; nothing else is a knob
 * here.
 *
 * Read once, because a texture is created per frame and getenv is not free.
 */
static bool
packed16_served(void)
{
   static int on = -1;
   if (on < 0) {
      const char *v = getenv("RWA_PACKED16");
      on = !(v && *v == '0');
   }
   return on != 0;
}

static const struct rwa_pixel_format *
pixel_format(unsigned mtl)
{
   if (mtl >= 40 && mtl <= 43 && !packed16_served())
      return NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(rwa_pixel_formats); i++)
      if (rwa_pixel_formats[i].mtl == mtl)
         return &rwa_pixel_formats[i];
   return NULL;
}

static const char *
pixel_format_refusal(unsigned f)
{
   if (f == 0)
      return "MTLPixelFormatInvalid, which is what a descriptor nobody filled in holds";
   if (f >= 40 && f <= 43)
      return "one of Metal's 16-bit packed colour formats (B5G6R5, A1BGR5, ABGR4, BGR5A1), "
             "which this library serves by default and RWA_PACKED16=0 has taken out of the "
             "picture. Declining them costs the home screen its icons, so this is a "
             "measurement switch and not a setting";
   if (f == 44)
      return "MTLPixelFormatBGRA4Unorm, which Metal.framework's own enumeration carries at "
             "44 and this device's MTLPixelFormat.h does not declare at all: a format no "
             "public header names is one whose layout nothing here can read";
   if (f >= 90 && f <= 94)
      return "one of Metal's formats packed into a 32-bit word (RGB10A2, RG11B10, RGB9E5, "
             "BGR10A2), whose field order and bias this library will not guess: an error of "
             "two bits in a channel is a picture, not a failure";
   if (f >= 130 && f <= 153)
      return "one of the BC compressed formats, whose texels come in blocks this library "
             "cannot make and whose rows are not rows of pixels";
   if (f >= 160 && f <= 167)
      return "one of the PVRTC compressed formats, whose texels come in blocks this library "
             "cannot make";
   if (f >= 170 && f <= 183)
      return "one of the EAC or ETC2 compressed formats, whose texels come in blocks this "
             "library cannot make";
   if (f >= 186 && f <= 236)
      return "one of the ASTC HDR formats (the LDR ones are served), which this GPU does not "
             "decode";
   if (f == 240 || f == 241)
      return "one of Metal's packed 4:2:2 video formats (GBGR422, BGRG422), where one block "
             "holds two texels and a region in texels is not a region in bytes";
   /* The four depth and stencil formats iOS has are in the table above; these are the
    * rest of Metal's enumeration between them, and each is declined for its own reason
    * rather than for being a depth format.
    */
   if (f == 255)
      return "MTLPixelFormatDepth24Unorm_Stencil8, which Metal's own header marks "
             "API_UNAVAILABLE(ios) -- this device answers NO to "
             "-isDepth24Stencil8PixelFormatSupported, and a format the device says it "
             "does not have must not be allocatable through it";
   if (f == 261 || f == 262)
      return "one of the X*_Stencil8 formats, which is not a texture but a view of the "
             "stencil aspect of one made as Depth32Float_Stencil8: it comes from "
             "-newTextureViewWithPixelFormat:, which this library does not do, and "
             "rwa_depth_read asks for an aspect of the texture itself instead";
   if (f >= 250 && f <= 262)
      return "a depth or stencil format of Metal's enumeration that this library has no "
             "Gallium equivalent for by name";
   return "not a value of MTLPixelFormat this library knows: either a format newer than the "
          "iOS 16.5 SDK's or none at all";
}

/* Where an imported texture's memory comes from: an IOSurface by its ID, with the offset
 * and the row length the kernel reported about it. NULL everywhere below means "allocate",
 * which is rwa_texture_create's whole difference from rwa_texture_from_surface.
 */
struct rwa_surface_import {
   int id;
   unsigned offset, row_bytes;
   void *memory;
   size_t length;
};

#define TEX_POOL_N 24
#define TEX_POOL_BYTES (48ull << 20)
#define TEX_POOL_AGE_NS 2000000000ll
static struct {
   struct rwa_device *dev;
   struct pipe_resource *res;
   struct pipe_sampler_view *view;
   uint64_t bytes;
   int64_t t;
} tex_pool[TEX_POOL_N];
static uint64_t tex_pool_total;
static simple_mtx_t tex_pool_mtx = SIMPLE_MTX_INITIALIZER;

static bool
tex_pool_on(void)
{
   static int on = -1;
   if (on < 0)
      on = !(getenv("RWA_TEX_POOL") && getenv("RWA_TEX_POOL")[0] == '0');
   return on;
}

static uint64_t
tex_pool_size(const struct pipe_resource *r)
{
   uint64_t b = (uint64_t)util_format_get_stride(r->format, r->width0) *
                util_format_get_nblocksy(r->format, r->height0) * r->depth0 * r->array_size * MAX2(r->nr_samples, 1);
   return r->last_level ? b + b / 3 : b;
}

/* Called with tex_pool_mtx held: drop slot k (its view on the device's context, then the resource). */
static void
tex_pool_drop(unsigned k)
{
   if (tex_pool[k].view) {
      unbind_tex_state(tex_pool[k].dev, tex_pool[k].view);
      tex_pool[k].dev->pipe->sampler_view_destroy(tex_pool[k].dev->pipe, tex_pool[k].view);
   }
   pipe_resource_reference(&tex_pool[k].res, NULL);
   tex_pool_total -= tex_pool[k].bytes;
   memset(&tex_pool[k], 0, sizeof(tex_pool[k]));
}

static void
tex_pool_expire(int64_t now)
{
   for (unsigned k = 0; k < TEX_POOL_N; k++)
      if (tex_pool[k].res && now - tex_pool[k].t > TEX_POOL_AGE_NS)
         tex_pool_drop(k);
}

/* A pooled resource made from this template, with its view (NULL when it had none), or NULL. */
static struct pipe_resource *
tex_pool_take(struct rwa_device *device, const struct pipe_resource *t, struct pipe_sampler_view **view)
{
   if (!tex_pool_on())
      return NULL;
   struct pipe_resource *res = NULL;
   simple_mtx_lock(&tex_pool_mtx);
   tex_pool_expire(os_time_get_nano());
   for (unsigned k = 0; k < TEX_POOL_N; k++) {
      const struct pipe_resource *r = tex_pool[k].res;
      if (r && tex_pool[k].dev == device && r->target == t->target && r->format == t->format &&
          r->width0 == t->width0 && r->height0 == t->height0 && r->depth0 == t->depth0 &&
          r->array_size == t->array_size && r->last_level == t->last_level && r->nr_samples == t->nr_samples &&
          r->bind == t->bind && r->usage == t->usage) {
         res = tex_pool[k].res;
         *view = tex_pool[k].view;
         tex_pool_total -= tex_pool[k].bytes;
         memset(&tex_pool[k], 0, sizeof(tex_pool[k]));
         break;
      }
   }
   simple_mtx_unlock(&tex_pool_mtx);
   return res;
}

/* Keep a destroyed texture's resource and view (the reference is the pool's now); false: the caller frees them. */
static bool
tex_pool_put(struct rwa_device *device, struct pipe_resource *res, struct pipe_sampler_view *view)
{
   uint64_t bytes = tex_pool_size(res);
   if (!tex_pool_on() || bytes > TEX_POOL_BYTES / 4)
      return false;
   int64_t now = os_time_get_nano();
   simple_mtx_lock(&tex_pool_mtx);
   tex_pool_expire(now);
   int free_k = -1, old_k = -1;
   for (unsigned k = 0; k < TEX_POOL_N; k++) {
      if (!tex_pool[k].res) {
         if (free_k < 0)
            free_k = k;
      } else if (old_k < 0 || tex_pool[k].t < tex_pool[old_k].t) {
         old_k = k;
      }
   }
   while (tex_pool_total + bytes > TEX_POOL_BYTES || free_k < 0) {
      if (old_k < 0)
         break;
      tex_pool_drop(old_k);
      free_k = free_k < 0 ? old_k : free_k;
      old_k = -1;
      for (unsigned k = 0; k < TEX_POOL_N; k++)
         if (tex_pool[k].res && (old_k < 0 || tex_pool[k].t < tex_pool[old_k].t))
            old_k = k;
   }
   bool kept = free_k >= 0 && tex_pool_total + bytes <= TEX_POOL_BYTES;
   if (kept) {
      tex_pool[free_k].dev = device;
      tex_pool[free_k].res = res;
      tex_pool[free_k].view = view;
      tex_pool[free_k].bytes = bytes;
      tex_pool[free_k].t = now;
      tex_pool_total += bytes;
   }
   simple_mtx_unlock(&tex_pool_mtx);
   return kept;
}

void
rwa_device_close(struct rwa_device *device)
{
   if (!device)
      return;
   simple_mtx_lock(&tex_pool_mtx);
   for (unsigned i = 0; i < TEX_POOL_N; i++) {
      if (tex_pool[i].res && tex_pool[i].dev == device)
         tex_pool_drop(i);
   }
   simple_mtx_unlock(&tex_pool_mtx);
   for (unsigned i = 0; i < RWA_SURFACE_CACHE; i++)
      pipe_resource_reference(&device->surface_cache[i].res, NULL);
   if (device->default_sampler)
      device->pipe->delete_sampler_state(device->pipe, device->default_sampler);
   for (unsigned a = 0; a < 2; a++)
      for (unsigned s = 0; s < 2; s++)
         for (unsigned w = 0; w < 2; w++)
            for (unsigned array = 0; array < 2; array++)
               if (device->xr_msaa_shaders[a][s][w][array])
                  device->pipe->delete_fs_state(device->pipe, device->xr_msaa_shaders[a][s][w][array]);
   device->pipe->destroy(device->pipe);
   device->screen->destroy(device->screen);
   free(device);
   glsl_type_singleton_decref();
}

static struct rwa_texture *
create_storage_texture(struct rwa_device *device, const struct rwa_texture_shape *shape,
                 const struct rwa_surface_import *import, char *why, size_t why_size)
{
   if (!shape) {
      say(why, why_size, "a texture with no descriptor");
      return NULL;
   }

   const struct rwa_pixel_format *fmt = pixel_format(shape->pixel_format);
   if (!fmt) {
      say(why, why_size, "pixel format %u is %s", shape->pixel_format,
          pixel_format_refusal(shape->pixel_format));
      return NULL;
   }

   /* Metal's descriptor defaults these to 1 and never to 0, so a zero is a caller's
    * struct that was filled in only as far as it cared about. Taken as one rather than
    * refused: a texture with no texels at all is still refused below, on the width,
    * which is the field no descriptor leaves out.
    */
   unsigned width = shape->width;
   unsigned height = shape->height ? shape->height : 1;
   unsigned depth = shape->depth ? shape->depth : 1;
   unsigned layers = shape->array_length ? shape->array_length : 1;
   unsigned mips = shape->mip_levels ? shape->mip_levels : 1;
   unsigned samples = shape->sample_count ? shape->sample_count : 1;

   const char *type_name = texture_type_name(shape->type);
   if (!type_name) {
      say(why, why_size, "texture type %u is not one of MTLTextureType's ten", shape->type);
      return NULL;
   }
   /* Multisample is a property of the TYPE in Metal and of the sample count in Gallium,
    * and the two have to be made to agree in both directions (below, and in
    * attachment_shape_fits for a pass). This is the Metal side of that.
    */
   bool multisample = shape->type == RWA_TYPE_2D_MULTISAMPLE ||
                      shape->type == RWA_TYPE_2D_MULTISAMPLE_ARRAY;

   if (import) {
      if (shape->type != RWA_TYPE_2D) {
         say(why, why_size, "a %s over an IOSurface: an imported surface is row-major "
                            "memory with one pitch, and only a MTLTextureType2D can be laid "
                            "over it without an agreement about where further levels live",
             type_name);
         return NULL;
      }
      if (mips != 1) {
         say(why, why_size, "%u mip levels over an IOSurface: the import is told one pitch "
                            "and nothing about smaller levels, so there is nowhere for them "
                            "to be", mips);
         return NULL;
      }
      if (layers != 1 || depth != 1) {
         say(why, why_size, "%u slices and a depth of %u over an IOSurface: the import is "
                            "one plane of one image", layers, depth);
         return NULL;
      }

   }

   enum pipe_texture_target target;
   unsigned array_size = 1;
   switch (shape->type) {
   case RWA_TYPE_1D:
   case RWA_TYPE_1D_ARRAY:
      if (height != 1 || depth != 1) {
         say(why, why_size, "a %s of %ux%ux%u: a 1D texture has one row and one slice",
             type_name, width, height, depth);
         return NULL;
      }
      target = shape->type == RWA_TYPE_1D ? PIPE_TEXTURE_1D : PIPE_TEXTURE_1D_ARRAY;
      array_size = shape->type == RWA_TYPE_1D ? 1 : layers;
      break;
   case RWA_TYPE_2D:
   case RWA_TYPE_2D_ARRAY:
      if (depth != 1) {
         say(why, why_size, "a %s with a depth of %u: a 2D texture has one slice, and an "
                            "array of them is arrayLength and not depth", type_name, depth);
         return NULL;
      }
      target = shape->type == RWA_TYPE_2D ? PIPE_TEXTURE_2D : PIPE_TEXTURE_2D_ARRAY;
      array_size = shape->type == RWA_TYPE_2D ? 1 : layers;
      break;
   case RWA_TYPE_CUBE:
   case RWA_TYPE_CUBE_ARRAY:
      if (width != height || depth != 1) {
         say(why, why_size, "a %s of %ux%ux%u: a cube's faces are square", type_name, width,
             height, depth);
         return NULL;
      }
      /* Gallium counts the six faces in array_size, so a cube array is six slices per
       * cube. Metal counts them in the type instead, which is why this is a
       * translation and not a copy.
       */
      target = shape->type == RWA_TYPE_CUBE ? PIPE_TEXTURE_CUBE : PIPE_TEXTURE_CUBE_ARRAY;
      array_size = 6 * (shape->type == RWA_TYPE_CUBE ? 1 : layers);
      break;
   case RWA_TYPE_3D:
      if (shape->array_length > 1) {
         say(why, why_size, "a %s with an arrayLength of %u: Metal has no array of 3D "
                            "textures", type_name, shape->array_length);
         return NULL;
      }
      target = PIPE_TEXTURE_3D;
      break;
   case RWA_TYPE_2D_MULTISAMPLE:
   case RWA_TYPE_2D_MULTISAMPLE_ARRAY:

      if (depth != 1) {
         say(why, why_size, "a %s with a depth of %u: a 2D texture has one slice, and an "
                            "array of them is arrayLength and not depth", type_name, depth);
         return NULL;
      }
      target = shape->type == RWA_TYPE_2D_MULTISAMPLE ? PIPE_TEXTURE_2D
                                                      : PIPE_TEXTURE_2D_ARRAY;
      array_size = shape->type == RWA_TYPE_2D_MULTISAMPLE ? 1 : layers;
      break;
   case RWA_TYPE_TEXTURE_BUFFER:

      say(why, why_size, "a %s: this is a buffer behind a texture's interface, which the "
                         "frontend refuses on the shader side too", type_name);
      return NULL;
   default:
      unreachable("texture_type_name admitted a type this switch does not");
   }

   if (width == 0) {
      say(why, why_size, "a %s that is no texels wide", type_name);
      return NULL;
   }
   /*
    * The sample count, by Metal's own rules about it -- and these are quoted rather than
    * deduced. The sentences are in Metal itself, in the __cstring of
    * /System/Library/Frameworks/Metal.framework/Metal (0x181b6915f and 0x181b690c5 in
    * this device's shared cache), not in MetalTools: they are what every device enforces
    * and not what the validation layer adds.
    *
    *   "MTLTextureDescriptor sampleCount must be > 1 for multisample textures."
    *   "MTLTextureDescriptor mipmapLevelCount must equal 1 for multisample textures."
    *
    * A one-sample multisample texture is the tempting thing to allow, because Gallium
    * would make one happily -- nr_samples 0 and 1 are the same resource -- and it would
    * let the six multisample fragment shaders of AppleMetalGLRenderer run with their
    * loop over samples executing once. It is refused because that is exactly a pass for
    * the wrong reason: with one sample the sample index can only ever be 0, so a shader
    * reading sample i and a shader ignoring i entirely print the same pixel, and the
    * descriptor is one Metal would have refused.
    */
   if (!multisample && samples != 1) {
      say(why, why_size, "a %s with a sampleCount of %u: only a multisample type has more "
                         "than one sample per texel", type_name, samples);
      return NULL;
   }
   if (multisample && samples < 2) {
      say(why, why_size, "a %s with a sampleCount of %u: Metal's own rule is "
                         "\"MTLTextureDescriptor sampleCount must be > 1 for multisample "
                         "textures\", and a texture of one sample is a MTLTextureType2D",
          type_name, shape->sample_count);
      return NULL;
   }
   if (multisample && mips != 1) {
      say(why, why_size, "a %s with a mipmapLevelCount of %u: Metal's own rule is "
                         "\"MTLTextureDescriptor mipmapLevelCount must equal 1 for "
                         "multisample textures\", and there is no filtered fetch from a "
                         "multisample texture for a smaller level to serve", type_name,
          mips);
      return NULL;
   }

   /* A mip chain no larger than the texture: with more levels than halvings the extra
    * ones are 1x1 of nothing, and a shader asking for level 7 of a 4x4 texture is a
    * shader that believes something else about the image it was given.
    */
   unsigned halvings = 1;
   for (unsigned e = MAX3(width, height, depth); e > 1; e >>= 1)
      halvings++;
   if (mips > halvings) {
      say(why, why_size, "%u mip levels of a %ux%ux%u texture, which has %u", mips, width,
          height, depth, halvings);
      return NULL;
   }

   /* MTLTextureUsage, which decides one thing here: whether the GPU is told this
    * texture can be stored to. MTLTextureUsageUnknown (zero) is Metal's "assume
    * anything", so it means both; a usage with neither read nor write in it
    * (PixelFormatView alone) still has to be allocatable and readable back, so it is
    * given the sampled binding.
    */
   unsigned known = RWA_USAGE_SHADER_READ | RWA_USAGE_SHADER_WRITE |
                    RWA_USAGE_RENDER_TARGET | RWA_USAGE_PIXEL_FORMAT_VIEW;
   if (shape->usage & ~known) {
      say(why, why_size, "usage bits 0x%x are not MTLTextureUsage's, and this library will "
                         "not guess what they allow", shape->usage & ~known);
      return NULL;
   }
   bool read = shape->usage == 0 || (shape->usage & RWA_USAGE_SHADER_READ);
   bool write = shape->usage == 0 || (shape->usage & RWA_USAGE_SHADER_WRITE);

   if (multisample && (shape->usage & RWA_USAGE_SHADER_WRITE)) {
      say(why, why_size, "a %s with MTLTextureUsageShaderWrite: Metal has no multisample "
                         "texture a shader stores to (texture2d_ms takes access::read and "
                         "nothing else) and neither has this GPU, which declines an image "
                         "binding for any sample count above one, so there is no binding "
                         "this could be given", type_name);
      return NULL;
   }
   if (multisample)
      write = false;

   bool depth_stencil = format_is_depth_stencil(fmt->pipe);
   if (depth_stencil && (shape->usage & RWA_USAGE_SHADER_WRITE)) {
      say(why, why_size, "a %s of %s with MTLTextureUsageShaderWrite: no shader stores to "
                         "a depth or stencil texture, in Metal or on this GPU, so there is "
                         "no binding this could be given", type_name, fmt->name);
      return NULL;
   }
   if (depth_stencil)
      write = false;

   unsigned bind = (read ? PIPE_BIND_SAMPLER_VIEW : 0) |
                   (write ? PIPE_BIND_SHADER_IMAGE : 0) |
                   ((shape->usage & RWA_USAGE_RENDER_TARGET) || (depth_stencil && !shape->usage)
                       ? (depth_stencil ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET)
                       : 0);
   if (!bind) {
      bind = PIPE_BIND_SAMPLER_VIEW;
      read = true;
   }

   if (shape->pixel_format >= 552 && shape->pixel_format <= 555)
      bind |= PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;

   bool linear = false;
   if (!import) {
      static int lin = -1;
      if (lin < 0)
         lin = !(getenv("RWA_LINEAR_SAMPLED") && getenv("RWA_LINEAR_SAMPLED")[0] == '0');
      linear = lin && bind == PIPE_BIND_SAMPLER_VIEW && target == PIPE_TEXTURE_2D && mips == 1 && array_size == 1 &&
               !depth_stencil && !multisample && !util_format_is_compressed(fmt->pipe) &&
               util_format_get_blocksize(fmt->pipe) == 4;
   }

   unsigned query_samples = samples > 1 ? samples : 0;

   if (!device->screen->is_format_supported(device->screen, fmt->pipe, target,
                                            query_samples, query_samples, bind)) {
      char ms[48] = "";
      if (query_samples)
         snprintf(ms, sizeof(ms), " of %u samples per texel", query_samples);
      say(why, why_size, "%s cannot give %s as a %s%s%s%s", rwa_device_name(device),
          fmt->name, type_name, ms,
          write ? " the shader writes" : " the shader samples",
          !(bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DEPTH_STENCIL)) ? ""
             : depth_stencil ? " and tests depth in" : " and renders to");
      return NULL;
   }

   struct rwa_texture *texture = calloc(1, sizeof(*texture));
   if (!texture) {
      say(why, why_size, "out of memory making a texture");
      return NULL;
   }
   texture->device = device;
   texture->shape = *shape;
   texture->format_name = fmt->name;
   texture->layers = array_size;
   texture->shader_read = read;
   texture->shader_write = write;

   struct pipe_resource templ = {
      .target = target, .format = fmt->pipe,
      .width0 = width, .height0 = height, .depth0 = depth,
      .array_size = array_size, .last_level = mips - 1, .nr_samples = query_samples,
      .bind = bind, .usage = PIPE_USAGE_DEFAULT };

   if (import) {
      if (device->software || !device->screen->resource_from_handle) {
         say(why, why_size, "%s has no IOSurface import path", rwa_device_name(device));
         free(texture);
         return NULL;
      }
      if (import->memory) {
         struct panfrost_client_memory memory = {0};
         unsigned texel = util_format_get_blocksize(fmt->pipe);
         unsigned row_bytes = import->row_bytes;
         if (!row_bytes && width <= (UINT_MAX - 63) / texel)
            row_bytes = (width * texel + 63) & ~63u;
         if (target != PIPE_TEXTURE_2D || mips != 1 || array_size != 1 || samples != 1 ||
             util_format_is_compressed(fmt->pipe) || width > UINT_MAX / texel ||
             row_bytes < width * texel ||
             (uint64_t)row_bytes * height > import->length) {
            say(why, why_size, "caller-owned textures require a valid single-level linear 2D layout");
            free(texture);
            return NULL;
         }
         int status = panfrost_darwin_import_memory(device->render_fd, import->memory, import->length, &memory);
         if (status) {
            say(why, why_size, "shared texture import failed: IOReturn=0x%08x size=%zu", (unsigned)status, import->length);
            free(texture);
            return NULL;
         }
         texture->read_only_memory = (memory.flags & PANFROST_CLIENT_MEMORY_READ_ONLY) != 0;
         struct winsys_handle handle = {
            .type = WINSYS_HANDLE_TYPE_KMS, .handle = memory.handle,
            .stride = row_bytes, .size = memory.size, .modifier = DRM_FORMAT_MOD_LINEAR,
         };
         texture->res = device->screen->resource_from_handle(device->screen, &templ, &handle,
                                                            PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
         if (!texture->res) {
            if (drmCloseBufferHandle(device->render_fd, memory.handle))
               say(why, why_size, "shared texture import rollback failed: %s", strerror(errno));
            else
               say(why, why_size, "Panfrost rejected the shared texture layout");
            free(texture);
            return NULL;
         }
         texture->external_memory = true;
         texture->surface_handle = memory.handle;
         return texture;
      }
      struct rwa_surface_cache *cache = device->surface_cache;
      int slot = -1, victim = 0;
      for (int i = 0; i < RWA_SURFACE_CACHE; i++) {
         if (cache[i].res && cache[i].id == import->id && cache[i].w == width &&
             cache[i].h == height && cache[i].f == fmt->pipe) { slot = i; break; }
         if (!cache[i].res || cache[i].used < cache[victim].used) victim = i;
      }
      struct panfrost_client_surface surface = {.surface_id = import->id};
      if (slot >= 0) {
         surface = cache[slot].sb;
         cache[slot].used = ++device->surface_clock;
      } else if (panfrost_darwin_import_surface(device->render_fd, surface.surface_id, &surface)) {
         say(why, why_size, "IOSurface %d import failed: %s", import->id, strerror(errno));
         free(texture);
         return NULL;
      }
      texture->read_only_memory = (surface.flags & PANFROST_CLIENT_SURFACE_READ_ONLY) != 0;
      unsigned texel = util_format_get_blocksize(fmt->pipe);
      unsigned stride = import->row_bytes ? import->row_bytes : surface.stride;
      uint64_t data_offset = surface.data_offset + (uint64_t)import->offset;
      if ((!surface.planes && (surface.width < width || surface.height < height)) ||
          stride < width * texel || data_offset + (uint64_t)stride * height > surface.size) {
         say(why, why_size, "IOSurface %d layout does not fit %ux%u %s", import->id, width, height, fmt->name);
         if (slot < 0) drmCloseBufferHandle(device->render_fd, surface.handle);
         free(texture);
         return NULL;
      }
      struct winsys_handle handle = {
         .type = WINSYS_HANDLE_TYPE_KMS, .handle = surface.handle,
         .stride = stride, .offset = data_offset,
         .size = surface.size, .modifier = DRM_FORMAT_MOD_LINEAR,
      };
      texture->res = device->screen->resource_from_handle(device->screen, &templ, &handle,
                                                          PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
      if (!texture->res) {
         say(why, why_size, "Panfrost rejected IOSurface %d layout: stride %u offset %u size %llu",
             import->id, surface.stride, surface.data_offset, (unsigned long long)surface.size);
         if (slot < 0) drmCloseBufferHandle(device->render_fd, surface.handle);
         free(texture);
         return NULL;
      }
      texture->surface_handle = surface.handle;
      if (slot < 0) {
         // The cached resource owns the imported handle; failed imports close only their fresh handle.
         pipe_resource_reference(&cache[victim].res, NULL);
         cache[victim].id = import->id; cache[victim].w = width; cache[victim].h = height;
         cache[victim].f = fmt->pipe; cache[victim].sb = surface;
         cache[victim].used = ++device->surface_clock;
         pipe_resource_reference(&cache[victim].res, texture->res);
      }
      return texture;
   }

   /* The layout is the allocation's business only: is_format_supported (above) refuses SAMPLER_VIEW | LINEAR, so the
    * flag asked there made every such texture a creation failure -- a nil MTLTexture, drawn black (c679731). A linear
    * allocation that is refused falls back to the tiled one. */
   if (linear) {
      templ.bind |= PIPE_BIND_LINEAR;
      texture->res = tex_pool_take(device, &templ, &texture->view);
      if (!texture->res)
         texture->res = device->screen->resource_create(device->screen, &templ);
      if (!texture->res)
         templ.bind &= ~PIPE_BIND_LINEAR;
   }
   if (!texture->res)
      texture->res = tex_pool_take(device, &templ, &texture->view);
   if (!texture->res)
      texture->res = device->screen->resource_create(device->screen, &templ);
   if (!texture->res) {
      say(why, why_size, "the GPU driver would not allocate a %ux%ux%u %s of %s. After a few "
                         "dozen allocations in one boot this driver starts refusing outright "
                         "(docs/air.md section 4)", width, height, depth, type_name,
          fmt->name);
      free(texture);
      return NULL;
   }
   return texture;
}

bool
rwa_texture_format_is_xr(unsigned format)
{
   return format >= 552 && format <= 555;
}

static unsigned
xr_raw_format(unsigned format)
{
   return format < 554 ? 113 : 53;
}

// XR storage is biased by 384 codes, with 510 codes between black and white.
static float
xr_decode(unsigned code, bool srgb)
{
   float value = ((float)code - 384.0f) / 510.0f;
   if (!srgb) return value;
   float magnitude = fabsf(value);
   return copysignf(magnitude <= 0.04045f ? magnitude / 12.92f :
                    powf((magnitude + 0.055f) / 1.055f, 2.4f), value);
}

static unsigned
xr_encode(float value, bool srgb)
{
   if (srgb) {
      float magnitude = fabsf(value);
      value = copysignf(magnitude <= 0.0031308f ? magnitude * 12.92f :
                       1.055f * powf(magnitude, 1.0f / 2.4f) - 0.055f, value);
   }
   return (unsigned)lrintf(fminf(fmaxf(value * 510.0f + 384.0f, 0.0f), 1023.0f));
}

static nir_def *
xr_srgb_transfer(nir_builder *b, nir_def *value, bool encode)
{
   nir_def *magnitude = nir_fabs(b, value);
   nir_def *linear = nir_fmul_imm(b, magnitude, encode ? 12.92f : 1.0f / 12.92f);
   nir_def *power = encode ?
      nir_fadd_imm(b, nir_fmul_imm(b, nir_fpow(b, magnitude, nir_imm_float(b, 1.0f / 2.4f)), 1.055f), -0.055f) :
      nir_fpow(b, nir_fmul_imm(b, nir_fadd_imm(b, magnitude, 0.055f), 1.0f / 1.055f), nir_imm_float(b, 2.4f));
   return nir_fmul(b, nir_bcsel(b, nir_fle_imm(b, magnitude, encode ? 0.0031308f : 0.04045f), linear, power),
                   nir_fsign(b, value));
}

static int
xr_transfer_msaa(struct rwa_texture *texture, unsigned variant, bool store, char *why, size_t why_size)
{
   struct rwa_device *device = texture->device;
   struct rwa_xr_storage *xr = texture->xr;
   struct pipe_resource *source = store ? xr->linear[variant] : xr->backing->res;
   struct pipe_resource *destination = store ? xr->backing->res : xr->linear[variant];
   bool array = source->target == PIPE_TEXTURE_2D_ARRAY;
   void **shader = &device->xr_msaa_shaders[xr->alpha][variant][store][array];
   if (!*shader) {
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
         device->screen->get_compiler_options(device->screen, PIPE_SHADER_IR_NIR, PIPE_SHADER_FRAGMENT), "XR sample transfer");
      nir_variable *input = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "coord");
      input->data.location = VARYING_SLOT_VAR0;
      input->data.interpolation = INTERP_MODE_SMOOTH;
      nir_def *coord = nir_load_var(&b, input);
      nir_tex_instr *fetch = nir_tex_instr_create(b.shader, 2);
      fetch->op = nir_texop_txf_ms;
      fetch->sampler_dim = GLSL_SAMPLER_DIM_MS;
      fetch->is_array = array;
      fetch->coord_components = array ? 3 : 2;
      fetch->dest_type = store ? nir_type_float32 : nir_type_uint32;
      fetch->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord,
         nir_f2i32(&b, nir_trim_vector(&b, coord, fetch->coord_components)));
      fetch->src[1] = nir_tex_src_for_ssa(nir_tex_src_ms_index,
         device->screen->caps.sample_shading ? nir_load_sample_id(&b) : nir_f2i32(&b, nir_channel(&b, coord, 3)));
      nir_def_init(&fetch->instr, &fetch->def, 4, 32);
      nir_builder_instr_insert(&b, &fetch->instr);
      nir_def *channels[4];
      for (unsigned c = 0; c < 4; c++) {
         if (store) {
            nir_def *value = nir_channel(&b, &fetch->def, c);
            if (c == 3) value = xr->alpha ? nir_fsat(&b, value) : nir_imm_float(&b, 1.0f);
            if (variant && c < 3) value = xr_srgb_transfer(&b, value, true);
            channels[c] = nir_f2u32(&b, nir_fround_even(&b,
               nir_fmin(&b, nir_fmax(&b, nir_fadd_imm(&b, nir_fmul_imm(&b, value, 510.0f), 384.0f),
                                   nir_imm_float(&b, 0.0f)), nir_imm_float(&b, 1023.0f))));
         } else {
            nir_def *code = xr->alpha ? nir_ushr_imm(&b, nir_channel(&b, &fetch->def, c == 3 ? 3 : 2 - c), 6) :
               nir_iand_imm(&b, nir_ushr_imm(&b, nir_channel(&b, &fetch->def, 0), (2 - MIN2(c, 2)) * 10), 1023);
            nir_def *value = nir_fmul_imm(&b, nir_fadd_imm(&b, nir_u2f32(&b, code), -384.0f), 1.0f / 510.0f);
            if (c == 3) value = xr->alpha ? nir_fsat(&b, value) : nir_imm_float(&b, 1.0f);
            if (variant && c < 3) value = xr_srgb_transfer(&b, value, false);
            channels[c] = value;
         }
      }
      nir_def *result;
      if (store && xr->alpha)
         result = nir_ishl_imm(&b, nir_vec4(&b, channels[2], channels[1], channels[0], channels[3]), 6);
      else if (store)
         result = nir_vec4(&b, nir_ior(&b, channels[2], nir_ior(&b, nir_ishl_imm(&b, channels[1], 10),
                           nir_ishl_imm(&b, channels[0], 20))), nir_imm_int(&b, 0), nir_imm_int(&b, 0), nir_imm_int(&b, 0));
      else result = nir_vec(&b, channels, 4);
      nir_variable *output = nir_variable_create(b.shader, nir_var_shader_out,
         store ? glsl_uvec4_type() : glsl_vec4_type(), "color");
      output->data.location = FRAG_RESULT_DATA0;
      nir_store_var(&b, output, result, 15);
      nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
      struct pipe_shader_state state = {.type = PIPE_SHADER_IR_NIR, .ir.nir = b.shader};
      *shader = device->pipe->create_fs_state(device->pipe, &state);
      if (!*shader) { say(why, why_size, "could not create XR multisample conversion shader"); return -1; }
   }
   struct pipe_blit_info blit = {0};
   blit.src.resource = source; blit.dst.resource = destination;
   blit.src.format = store ? source->format : pixel_format(xr->alpha ? 113 : 53)->pipe;
   blit.dst.format = store ? pixel_format(xr->alpha ? 113 : 53)->pipe : destination->format;
   blit.src.level = store ? 0 : xr->backing->first_level;
   blit.dst.level = store ? xr->backing->first_level : 0;
   blit.src.box = blit.dst.box = (struct pipe_box){.width = xr->backing->shape.width,
      .height = xr->backing->shape.height, .depth = xr->backing->layers};
   if (store) blit.dst.box.z = xr->backing->first_layer;
   else blit.src.box.z = xr->backing->first_layer;
   blit.mask = xr->alpha || !store ? PIPE_MASK_RGBA : PIPE_MASK_R;
   blit.filter = PIPE_TEX_FILTER_NEAREST;
   panfrost_blit_with_shader(device->pipe, &blit, *shader);
   return 0;
}

// Ordinary views created before an XR view share its packed storage and invalidation state.
static void
xr_attach_storage(struct rwa_texture *texture)
{
   if (texture->xr) return;
   for (struct rwa_xr_storage *xr = texture->device->xr_storages; xr; xr = xr->next) {
      if (xr->backing->res != texture->res) continue;
      texture->xr = xr;
      texture->xr_packed_view = true;
      xr->references++;
      return;
   }
}

static int
xr_transfer(struct rwa_texture *texture, unsigned variant, bool store, char *why, size_t why_size)
{
   if (texture->xr->linear[variant]->nr_samples > 1)
      return xr_transfer_msaa(texture, variant, store, why, why_size);
   struct rwa_xr_storage *xr = texture->xr;
   struct pipe_context *pipe = texture->device->pipe;
   struct pipe_resource *raw = xr->backing->res, *linear = xr->linear[variant];
   struct rwa_texture *backing = xr->backing;
   bool alpha = xr->alpha;
   for (unsigned level = 0; level < MAX2(backing->shape.mip_levels, 1); level++) {
      struct pipe_box box = {.width = u_minify(backing->shape.width, level),
         .height = u_minify(MAX2(backing->shape.height, 1), level),
         .depth = raw->target == PIPE_TEXTURE_3D ? u_minify(backing->shape.depth, level) : backing->layers};
      if (raw->target == PIPE_TEXTURE_1D_ARRAY) { box.height = backing->layers; box.depth = 1; }
      struct pipe_box raw_box = box;
      if (raw->target == PIPE_TEXTURE_1D_ARRAY) raw_box.y = backing->first_layer;
      else raw_box.z = backing->first_layer;
      struct pipe_transfer *raw_transfer, *linear_transfer;
      uint8_t *raw_map = pipe->texture_map(pipe, raw, level + backing->first_level, store ? PIPE_MAP_WRITE : PIPE_MAP_READ,
                                          &raw_box, &raw_transfer);
      if (!raw_map) { say(why, why_size, "could not map XR packed storage"); return -1; }
      uint8_t *linear_map = pipe->texture_map(pipe, linear, level, store ? PIPE_MAP_READ : PIPE_MAP_WRITE,
                                             &box, &linear_transfer);
      if (!linear_map) {
         pipe->texture_unmap(pipe, raw_transfer);
         say(why, why_size, "could not map XR linear storage"); return -1;
      }
      for (int z = 0; z < box.depth; z++) {
         for (int y = 0; y < box.height; y++) {
            uint8_t *packed = raw_map + z * raw_transfer->layer_stride + y * raw_transfer->stride;
            uint16_t *rgba = (uint16_t *)(linear_map + z * linear_transfer->layer_stride + y * linear_transfer->stride);
            for (int x = 0; x < box.width; x++) {
               uint64_t bits = 0;
               if (!store) memcpy(&bits, packed + x * (alpha ? 8 : 4), alpha ? 8 : 4);
               for (unsigned c = 0; c < 4; c++) {
                  unsigned shift = alpha ? (c == 3 ? 3 : 2 - c) * 16 + 6 : (2 - MIN2(c, 2)) * 10;
                  if (store) {
                     if (c == 3 && !alpha) continue;
                     float value = _mesa_half_to_float(rgba[x * 4 + c]);
                     if (c == 3) value = CLAMP(value, 0.0f, 1.0f);
                     bits |= (uint64_t)xr_encode(value, variant && c < 3) << shift;
                  } else {
                     float value = c == 3 && !alpha ? 1.0f : xr_decode((bits >> shift) & 1023, variant && c < 3);
                     if (c == 3) value = CLAMP(value, 0.0f, 1.0f);
                     rgba[x * 4 + c] = _mesa_float_to_half(value);
                  }
               }
               if (store) memcpy(packed + x * (alpha ? 8 : 4), &bits, alpha ? 8 : 4);
            }
         }
      }
      pipe->texture_unmap(pipe, linear_transfer);
      pipe->texture_unmap(pipe, raw_transfer);
   }
   return 0;
}

int
rwa_texture_store(struct rwa_texture *texture, char *why, size_t why_size)
{
   if (!texture) return 0;
   xr_attach_storage(texture);
   if (!texture->xr || texture->xr->dirty < 0) return 0;
   if (!texture_write_allowed(texture, "XR texture store", why, why_size)) return -1;
   struct rwa_xr_storage *xr = texture->xr;
   if (xr->dirty < 2 && xr_transfer(texture, xr->dirty, true, why, why_size)) return -1;
   xr->dirty = -1;
   xr->valid[0] = xr->valid[1] = false;
   return 0;
}

static int
xr_prepare(struct rwa_texture *texture, char *why, size_t why_size)
{
   xr_attach_storage(texture);
   if (!texture->xr) return 0;
   struct rwa_xr_storage *xr = texture->xr;
   if (texture->xr_packed_view) return rwa_texture_store(texture, why, why_size);
   unsigned variant = texture->shape.pixel_format & 1;
   if (xr->dirty >= 0 && xr->dirty != (int)variant && rwa_texture_store(texture, why, why_size)) return -1;
   if (xr->valid[variant] && !(xr->dirty < 0 && (xr->backing->heap_backing || xr->backing->external_memory || xr->backing->surface_handle))) return 0;
   if (xr_transfer(texture, variant, false, why, why_size)) return -1;
   xr->valid[variant] = true;
   return 0;
}

static void
xr_written(struct rwa_texture *texture)
{
   xr_attach_storage(texture);
   if (!texture->xr) return;
   if (texture->xr_packed_view) {
      texture->xr->dirty = 2;
      texture->xr->valid[0] = texture->xr->valid[1] = false;
      return;
   }
   unsigned variant = texture->shape.pixel_format & 1;
   texture->xr->dirty = variant;
   texture->xr->valid[variant] = true;
   texture->xr->valid[variant ^ 1] = false;
}

static struct rwa_texture *
xr_wrap_storage(struct rwa_texture *backing, const struct rwa_texture_shape *shape,
                char *why, size_t why_size)
{
   if (!backing) return NULL;
   struct rwa_texture *texture = create_storage_texture(backing->device, shape, NULL, why, why_size);
   if (!texture) { rwa_texture_destroy(backing); return NULL; }
   texture->xr = calloc(1, sizeof(*texture->xr));
   if (!texture->xr) {
      say(why, why_size, "out of memory retaining XR storage");
      rwa_texture_destroy(texture); rwa_texture_destroy(backing); return NULL;
   }
   texture->xr->next = texture->device->xr_storages;
   texture->device->xr_storages = texture->xr;
   texture->xr->references = 1;
   texture->xr->backing = backing;
   texture->xr->dirty = -1;
   texture->xr->alpha = shape->pixel_format < 554;
   pipe_resource_reference(&texture->xr->linear[shape->pixel_format & 1], texture->res);
   if (!texture->device->software)
      panfrost_resource_set_xr_encoding(texture->res, shape->pixel_format - 551);
   texture->surface_handle = backing->surface_handle;
   texture->read_only_memory = backing->read_only_memory;
   return texture;
}

static struct rwa_texture *
texture_of_shape(struct rwa_device *device, const struct rwa_texture_shape *shape,
                 const struct rwa_surface_import *import, char *why, size_t why_size)
{
   if (!shape || !rwa_texture_format_is_xr(shape->pixel_format))
      return create_storage_texture(device, shape, import, why, why_size);
   struct rwa_texture_shape packed = *shape;
   packed.pixel_format = xr_raw_format(shape->pixel_format);
   packed.usage |= RWA_USAGE_SHADER_READ | RWA_USAGE_RENDER_TARGET;
   return xr_wrap_storage(create_storage_texture(device, &packed, import, why, why_size), shape, why, why_size);
}

static bool
texture_init_pvrtc(struct rwa_texture *texture, char *why, size_t why_size)
{
   if (texture->shape.pixel_format < 160 || texture->shape.pixel_format > 167) return true;
   texture->pvrtc_bits = ((texture->shape.pixel_format - 160) & 2) ? 4 : 2;
   texture->pvrtc = calloc(1, sizeof(*texture->pvrtc));
   if (!texture->pvrtc) { say(why, why_size, "out of memory retaining PVRTC blocks"); return false; }
   texture->pvrtc->references = 1;
   for (unsigned level = 0; level < texture->shape.mip_levels; level++) {
      struct pipe_resource resource = {
         .target = texture->layers > 1 ? PIPE_TEXTURE_2D_ARRAY : PIPE_TEXTURE_2D,
         .format = PIPE_FORMAT_R32G32_UINT,
         .width0 = MAX2(2, DIV_ROUND_UP(u_minify(texture->shape.width, level), texture->pvrtc_bits == 2 ? 8 : 4)),
         .height0 = MAX2(2, DIV_ROUND_UP(u_minify(texture->shape.height, level), 4)),
         .depth0 = 1, .array_size = texture->layers,
         .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHADER_IMAGE | PIPE_BIND_RENDER_TARGET,
         .usage = PIPE_USAGE_DEFAULT,
      };
      texture->pvrtc->levels[level] = texture->device->screen->resource_create(texture->device->screen, &resource);
      if (!texture->pvrtc->levels[level]) {
         say(why, why_size, "could not allocate PVRTC block storage");
         return false;
      }
   }
   return true;
}

static int
pvrtc_decode_level(struct rwa_texture *texture, unsigned level, unsigned layer,
                    char *why, size_t why_size)
{
   struct pipe_context *pipe = texture->device->pipe;
   struct pipe_resource *raw = texture->pvrtc->levels[level + texture->pvrtc_level];
   struct pipe_box box = {.width = raw->width0, .height = raw->height0,
      .z = texture->pvrtc_layer + layer, .depth = 1};
   struct pipe_transfer *transfer;
   const uint8_t *mapped = pipe->texture_map(pipe, raw, 0, PIPE_MAP_READ, &box, &transfer);
   if (!mapped) { say(why, why_size, "could not map PVRTC blocks"); return -1; }
   unsigned width = u_minify(texture->shape.width, level), height = u_minify(texture->shape.height, level);
   size_t row = raw->width0 * 8, encoded_size = row * raw->height0;
   uint8_t *encoded = malloc(encoded_size), *rgba = malloc((size_t)width * height * 4);
   if (!encoded || !rgba) {
      free(encoded); free(rgba); pipe->texture_unmap(pipe, transfer);
      say(why, why_size, "out of memory decoding PVRTC"); return -1;
   }
   for (unsigned y = 0; y < raw->height0; y++)
      memcpy(encoded + y * row, mapped + y * transfer->stride, row);
   pipe->texture_unmap(pipe, transfer);
   rwa_pvrtc_decode(encoded, texture->pvrtc_bits, width, height, rgba);
   if (texture->shape.pixel_format < 164)
      for (size_t pixel = 0; pixel < (size_t)width * height; pixel++) rgba[pixel * 4 + 3] = 255;
   struct pipe_box full = {.width = width, .height = height, .z = layer + texture->first_layer, .depth = 1};
   pipe->texture_subdata(pipe, texture->res, level + texture->first_level, PIPE_MAP_WRITE, &full, rgba, width * 4, width * height * 4);
   free(encoded); free(rgba);
   return 0;
}

struct rwa_texture *
rwa_texture_create(struct rwa_device *device, const struct rwa_texture_shape *shape,
                   char *why, size_t why_size)
{
   struct rwa_texture *texture = texture_of_shape(device, shape, NULL, why, why_size);
   if (texture && !texture_init_pvrtc(texture, why, why_size)) {
      rwa_texture_destroy(texture);
      return NULL;
   }
   return texture;
}

struct rwa_texture *
rwa_texture_view(struct rwa_texture *parent, unsigned format, unsigned type,
   unsigned first_level, unsigned level_count, unsigned first_slice, unsigned slice_count,
   char *why, size_t why_size)
{
   const struct rwa_pixel_format *pixel = pixel_format(format);
   unsigned parent_layers = parent->shape.type == RWA_TYPE_3D ? u_minify(parent->shape.depth, first_level) : parent->layers;
   if (!pixel || !level_count || first_level >= parent->shape.mip_levels ||
       level_count > parent->shape.mip_levels - first_level || !slice_count ||
       first_slice >= parent_layers || slice_count > parent_layers - first_slice) {
      say(why, why_size, "texture view format or subresource range is invalid");
      return NULL;
   }
   xr_attach_storage(parent);
   if (!parent->xr && rwa_texture_format_is_xr(format)) {
      struct rwa_texture *backing = malloc(sizeof(*backing));
      if (!backing) { say(why, why_size, "out of memory retaining XR view backing"); return NULL; }
      *backing = *parent;
      backing->res = NULL; backing->view = NULL; backing->surface = NULL;
      backing->is_view = true;
      backing->first_level = backing->first_layer = 0;
      backing->shape.width = parent->res->width0;
      backing->shape.height = parent->res->height0;
      backing->shape.depth = parent->res->depth0;
      backing->shape.mip_levels = parent->res->last_level + 1;
      backing->layers = parent->res->array_size;
      backing->shape.array_length = parent->res->array_size;
      switch (parent->res->target) {
      case PIPE_TEXTURE_1D: backing->shape.type = RWA_TYPE_1D; break;
      case PIPE_TEXTURE_1D_ARRAY: backing->shape.type = RWA_TYPE_1D_ARRAY; break;
      case PIPE_TEXTURE_2D:
         backing->shape.type = parent->res->nr_samples > 1 ? RWA_TYPE_2D_MULTISAMPLE : RWA_TYPE_2D; break;
      case PIPE_TEXTURE_2D_ARRAY:
         backing->shape.type = parent->res->nr_samples > 1 ? RWA_TYPE_2D_MULTISAMPLE_ARRAY : RWA_TYPE_2D_ARRAY; break;
      case PIPE_TEXTURE_3D: backing->shape.type = RWA_TYPE_3D; break;
      case PIPE_TEXTURE_CUBE: backing->shape.type = RWA_TYPE_CUBE; backing->shape.array_length = 1; break;
      case PIPE_TEXTURE_CUBE_ARRAY:
         backing->shape.type = RWA_TYPE_CUBE_ARRAY; backing->shape.array_length /= 6; break;
      default: unreachable("texture view resource target");
      }
      if (backing->pvrtc) backing->pvrtc->references++;
      if (backing->heap_backing) backing->heap_backing->references++;
      pipe_resource_reference(&backing->res, parent->res);
      struct rwa_texture_shape shape = backing->shape;
      shape.pixel_format = format;
      struct rwa_texture *linear = xr_wrap_storage(backing, &shape, why, why_size);
      if (!linear) return NULL;
      parent->xr = linear->xr;
      parent->xr->references++;
      parent->xr_packed_view = true;
      rwa_texture_destroy(linear);
   }
   struct rwa_texture *view = calloc(1, sizeof(*view));
   if (!view) { say(why, why_size, "out of memory creating a texture view"); return NULL; }
   view->device = parent->device;
   pipe_resource_reference(&view->res, parent->res);
   view->shape = parent->shape;
   view->shape.pixel_format = format;
   view->shape.type = type;
   view->shape.width = u_minify(parent->shape.width, first_level);
   view->shape.height = u_minify(parent->shape.height, first_level);
   view->shape.depth = type == RWA_TYPE_3D ? u_minify(parent->shape.depth, first_level) : 1;
   view->shape.mip_levels = level_count;
   view->shape.array_length = type == RWA_TYPE_CUBE || type == RWA_TYPE_CUBE_ARRAY ? slice_count / 6 : slice_count;
   view->layers = slice_count;
   view->first_level = parent->first_level + first_level;
   view->first_layer = parent->first_layer + first_slice;
   view->view_format = pixel->pipe;
   view->format_name = pixel->name;
   view->shader_read = parent->shader_read;
   view->shader_write = parent->shader_write;
   view->read_only_memory = parent->read_only_memory;
   view->surface_handle = parent->surface_handle;
   view->is_view = true;
   if (parent->pvrtc_bits) {
      view->pvrtc_bits = parent->pvrtc_bits;
      view->pvrtc = parent->pvrtc;
      view->pvrtc->references++;
      view->pvrtc_level = parent->pvrtc_level + first_level;
      view->pvrtc_layer = parent->pvrtc_layer + first_slice;
   }
   if (parent->xr) {
      unsigned variant = format & 1;
      struct rwa_xr_storage *xr = parent->xr;
      view->xr_packed_view = !rwa_texture_format_is_xr(format);
      int level_offset = xr->backing->first_level, layer_offset = xr->backing->first_layer;
      if (parent->xr_packed_view != view->xr_packed_view) {
         view->first_level += parent->xr_packed_view ? -level_offset : level_offset;
         view->first_layer += parent->xr_packed_view ? -layer_offset : layer_offset;
      }
      if (view->xr_packed_view) {
         pipe_resource_reference(&view->res, xr->backing->res);
      } else {
         if (!xr->linear[variant]) {
            struct rwa_texture_shape shape = xr->backing->shape;
            shape.pixel_format = format;
            struct rwa_texture *linear = create_storage_texture(parent->device, &shape, NULL, why, why_size);
            if (!linear) { rwa_texture_destroy(view); return NULL; }
            pipe_resource_reference(&xr->linear[variant], linear->res);
            if (!parent->device->software)
               panfrost_resource_set_xr_encoding(linear->res, format - 551);
            linear->is_view = true;
            rwa_texture_destroy(linear);
         }
         pipe_resource_reference(&view->res, xr->linear[variant]);
      }
      view->xr = xr;
      xr->references++;
   }
   return view;
}

struct rwa_texture *
rwa_texture_compressed_view(struct rwa_texture *parent, unsigned format, unsigned type,
                            unsigned level, unsigned slice, char *why, size_t why_size)
{
   const struct rwa_pixel_format *pixel = pixel_format(format);
   enum pipe_format source_format = texture_format(parent);
   if (!pixel || (!parent->pvrtc_bits && !util_format_is_compressed(source_format)) ||
       util_format_is_compressed(pixel->pipe) ||
       util_format_get_blocksize(pixel->pipe) != (parent->pvrtc_bits ? 8 : util_format_get_blocksize(source_format))) {
      say(why, why_size, "compressed views require an uncompressed format with the same block size");
      return NULL;
   }
   struct rwa_texture *view = rwa_texture_view(parent, format, type, level, 1, slice, 1, why, why_size);
   if (!view) return NULL;
   if (parent->pvrtc_bits) {
      pipe_resource_reference(&view->res, parent->pvrtc->levels[parent->pvrtc_level + level]);
      view->first_level = 0;
      view->first_layer = parent->pvrtc_layer + slice;
      view->shape.width = view->res->width0;
      view->shape.height = view->res->height0;
      view->pvrtc_bits = 0;
   } else {
      view->shape.width = util_format_get_nblocksx(source_format, view->shape.width);
      view->shape.height = util_format_get_nblocksy(source_format, view->shape.height);
      view->shape.depth = util_format_get_nblocksz(source_format, view->shape.depth);
   }
   return view;
}

const struct rwa_texture_shape *
rwa_texture_get_shape(const struct rwa_texture *texture)
{
   return &texture->shape;
}

int
rwa_texture_rotate_surface(struct rwa_texture *logical, struct rwa_texture *physical,
   unsigned rotation, bool load, char *why, size_t why_size)
{
   if (!texture_write_allowed(load ? logical : physical, "surface rotation", why, why_size))
      return -1;
   if (xr_prepare(load ? physical : logical, why, why_size)) return -1;
   struct pipe_context *pipe = logical->device->pipe;
   struct pipe_box logical_box = {.width = logical->shape.width, .height = logical->shape.height, .depth = 1};
   struct pipe_box physical_box = {.width = physical->shape.width, .height = physical->shape.height, .depth = 1};
   struct pipe_transfer *logical_transfer, *physical_transfer;
   uint8_t *logical_pixels = pipe->texture_map(pipe, logical->res, 0,
      load ? PIPE_MAP_WRITE : PIPE_MAP_READ, &logical_box, &logical_transfer);
   if (!logical_pixels) { say(why, why_size, "could not map the rotated render target"); return -1; }
   uint8_t *physical_pixels = pipe->texture_map(pipe, physical->res, 0,
      load ? PIPE_MAP_READ : PIPE_MAP_WRITE, &physical_box, &physical_transfer);
   if (!physical_pixels) {
      pipe->texture_unmap(pipe, logical_transfer);
      say(why, why_size, "could not map the rotated IOSurface"); return -1;
   }
   unsigned width = logical->shape.width, height = logical->shape.height;
   unsigned pixel_size = util_format_get_blocksize(texture_format(logical));
   // AGX uses a clockwise quarter-turn per rotation value, followed by translation into the surface.
   for (unsigned y = 0; y < height; y++) {
      for (unsigned x = 0; x < width; x++) {
         unsigned px = x, py = y;
         if (rotation == 1) { px = height - 1 - y; py = x; }
         else if (rotation == 2) { px = width - 1 - x; py = height - 1 - y; }
         else if (rotation == 3) { px = y; py = width - 1 - x; }
         uint8_t *logical_pixel = logical_pixels + y * logical_transfer->stride + x * pixel_size;
         uint8_t *physical_pixel = physical_pixels + py * physical_transfer->stride + px * pixel_size;
         memcpy(load ? logical_pixel : physical_pixel, load ? physical_pixel : logical_pixel, pixel_size);
      }
   }
   pipe->texture_unmap(pipe, physical_transfer);
   pipe->texture_unmap(pipe, logical_transfer);
   xr_written(load ? logical : physical);
   return load ? 0 : rwa_texture_store(physical, why, why_size);
}

int
rwa_texture_blit_aspects(struct rwa_texture *source, struct rwa_texture *destination,
                         unsigned aspects, char *why, size_t why_size)
{
   if (!texture_write_allowed(destination, "texture aspect copy", why, why_size))
      return -1;
   struct pipe_blit_info blit = {0};
   blit.src.resource = source->res;
   blit.src.format = texture_format(source);
   blit.src.level = source->first_level;
   blit.src.box = (struct pipe_box){.width = source->shape.width, .height = source->shape.height,
                                  .z = source->first_layer, .depth = 1};
   blit.dst.resource = destination->res;
   blit.dst.format = texture_format(destination);
   blit.dst.level = destination->first_level;
   blit.dst.box = (struct pipe_box){.width = destination->shape.width, .height = destination->shape.height,
                                  .z = destination->first_layer, .depth = 1};
   blit.mask = aspects ? ((aspects & 1 ? PIPE_MASK_Z : 0) | (aspects & 2 ? PIPE_MASK_S : 0)) :
      util_format_get_mask(blit.src.format);
   blit.filter = PIPE_TEX_FILTER_NEAREST;
   source->device->pipe->blit(source->device->pipe, &blit);
   return 0;
}

int
rwa_texture_resolve(struct rwa_texture *source, struct rwa_texture *destination)
{
   char why[256];
   if (!texture_write_allowed(destination, "multisample resolve", why, sizeof(why))) return -1;
   if (xr_prepare(source, why, sizeof(why)) || xr_prepare(destination, why, sizeof(why))) return -1;
   if (rwa_texture_blit_aspects(source, destination, 0, why, sizeof(why))) return -1;
   xr_written(destination);
   return 0;
}

struct rwa_texture *
rwa_texture_from_surface(struct rwa_device *device, const struct rwa_texture_shape *shape,
                         int surface_id, unsigned offset, unsigned row_bytes, char *why,
                         size_t why_size)
{

   if (surface_id <= 0) {
      say(why, why_size, "IOSurface %d is not a surface: an ID of zero is what a surface "
                         "that was never made shareable answers, and there is nothing for "
                         "the kernel to look up", surface_id);
      return NULL;
   }
   const struct rwa_surface_import import = {
      .id = surface_id, .offset = offset, .row_bytes = row_bytes };

   return texture_of_shape(device, shape, &import, why, why_size);
}

struct rwa_texture *
rwa_texture_from_memory(struct rwa_device *device, const struct rwa_texture_shape *shape,
                        void *memory, size_t length, unsigned row_bytes, char *why, size_t why_size)
{
   if (!device || !memory || !length || ((uintptr_t)memory & 4095) || (length & 4095) ||
       length > UINT32_MAX || length > UINTPTR_MAX - (uintptr_t)memory) {
      say(why, why_size, "shared texture memory must cover a valid page-aligned range");
      return NULL;
   }
   const struct rwa_surface_import import = {.memory = memory, .length = length, .row_bytes = row_bytes};
   return texture_of_shape(device, shape, &import, why, why_size);
}

int
rwa_texture_invalidate_surface(struct rwa_texture *texture)
{
   xr_attach_storage(texture);
   if (texture->xr) {
      texture->xr->valid[0] = texture->xr->valid[1] = false;
      texture->xr->dirty = -1;
   }
   if (!texture->surface_handle) return 0;
   // A new IOSurface seed can represent a write through another process's CPU mapping.
   struct drm_panfrost_wait_bo request = {
      .handle = texture->surface_handle,
      .timeout_ns = os_time_get_absolute_timeout(RWA_FENCE_TIMEOUT_NS),
   };
   return drmIoctl(texture->device->render_fd, DRM_IOCTL_PANFROST_WAIT_BO, &request);
}

static struct rwa_texture xr_packed_texture(struct rwa_texture *texture);

int
rwa_texture_copy(struct rwa_texture *src, unsigned slevel, unsigned sslice, const unsigned so[3],
                 struct rwa_texture *dst, unsigned dlevel, unsigned dslice, const unsigned dorg[3], const unsigned size[3])
{
   char why[256];
   if (!texture_write_allowed(dst, "texture copy", why, sizeof(why))) return -1;
   // XR blits copy packed codes even when the destination changes the transfer function.
   xr_attach_storage(src);
   xr_attach_storage(dst);
   if (src->xr || dst->xr) {
      if (src->res->nr_samples <= 1) return -1;
      if (rwa_texture_store(src, why, sizeof(why)) || rwa_texture_store(dst, why, sizeof(why))) return -1;
      struct rwa_texture source = src->xr ? xr_packed_texture(src) : *src;
      struct rwa_texture destination = dst->xr ? xr_packed_texture(dst) : *dst;
      enum pipe_format raw_format = pixel_format(xr_raw_format(src->xr ?
         (src->xr->alpha ? 552 : 554) : dst->xr->alpha ? 552 : 554))->pipe;
      struct pipe_blit_info blit = {0};
      blit.src.resource = source.res; blit.dst.resource = destination.res;
      blit.src.format = blit.dst.format = raw_format;
      blit.src.level = slevel + source.first_level;
      blit.dst.level = dlevel + destination.first_level;
      blit.src.box = (struct pipe_box){so[0], so[1], so[2] + sslice + source.first_layer,
         size[0], size[1], size[2] ? size[2] : 1};
      blit.dst.box = (struct pipe_box){dorg[0], dorg[1], dorg[2] + dslice + destination.first_layer,
         size[0], size[1], size[2] ? size[2] : 1};
      blit.mask = util_format_get_blocksize(raw_format) == 8 ? PIPE_MASK_RGBA : PIPE_MASK_R;
      blit.filter = PIPE_TEX_FILTER_NEAREST;
      src->device->pipe->blit(src->device->pipe, &blit);
      if (dst->xr) {
         dst->xr->valid[0] = dst->xr->valid[1] = false;
         dst->xr->dirty = -1;
      }
      return 0;
   }
   if (src->pvrtc_bits && dst->pvrtc_bits) {
      struct pipe_resource *source = src->pvrtc->levels[src->pvrtc_level + slevel];
      struct pipe_resource *destination = dst->pvrtc->levels[dst->pvrtc_level + dlevel];
      struct pipe_box blocks = {.width = source->width0, .height = source->height0,
         .z = src->pvrtc_layer + sslice, .depth = 1};
      src->device->pipe->resource_copy_region(src->device->pipe, destination, 0,
         0, 0, dst->pvrtc_layer + dslice, source, 0, &blocks);
      return 0;
   }
   if ((util_format_is_compressed(src->res->format) && !util_format_is_compressed(texture_format(src))) ||
       (util_format_is_compressed(dst->res->format) && !util_format_is_compressed(texture_format(dst))))
      return -1;

   if (!src || !dst || !src->res || !dst->res || src->device != dst->device)
      return -1;
   if (util_format_get_blocksize(texture_format(src)) != util_format_get_blocksize(texture_format(dst)) ||
       util_format_get_blockwidth(texture_format(src)) != util_format_get_blockwidth(texture_format(dst)))
      return -1;
   struct pipe_box box;
   u_box_3d((int)so[0], (int)so[1], (int)(so[2] + sslice + src->first_layer), (int)size[0], (int)size[1], (int)(size[2] ? size[2] : 1), &box);
   struct pipe_context *pipe = src->device->pipe;
   pipe->resource_copy_region(pipe, dst->res, dlevel + dst->first_level, dorg[0], dorg[1], dorg[2] + dslice + dst->first_layer, src->res, slevel + src->first_level, &box);
   return 0;
}

/* Chlorophyll: -[MTLBlitCommandEncoder generateMipmapsForTexture:], on the GPU and in order with the draws: each level a
 * linear-filtered blit of the one above (util_gen_mipmap), every slice. CoreAnimation's blurs downsample through a mip chain
 * and sample its lower levels; with the call ignored those levels kept whatever the allocation held (blocky, oversaturated
 * material backgrounds in Control Center). -1: nothing to do (one level) or the driver could not blit this format. */
int
rwa_texture_generate_mipmaps(struct rwa_texture *texture)
{
   if (!texture || !texture->res) return -1;
   if (texture->shape.mip_levels == 1) return 0;
   char why[256];
   if (!texture_write_allowed(texture, "mipmap generation", why, sizeof(why))) return -1;
   if (xr_prepare(texture, why, sizeof(why))) return -1;
   struct pipe_resource *res = texture->res;
   if (!util_gen_mipmap(texture->device->pipe, res, texture_format(texture), texture->first_level, texture->first_level + texture->shape.mip_levels - 1, texture->first_layer, texture->first_layer + texture->layers - 1,
                        PIPE_TEX_FILTER_LINEAR)) return -1;
   xr_written(texture);
   return rwa_texture_store(texture, why, sizeof(why));
}

/* Chlorophyll: the texture's cached render surface (see rwa_texture.surface). */
static struct pipe_surface *
texture_surface(struct rwa_texture *t)
{
   if (!t->surface)
      t->surface = t->device->pipe->create_surface(t->device->pipe, t->res,
                                                   &(struct pipe_surface){ .format = texture_format(t), .u.tex.level = t->first_level,
             .u.tex.first_layer = t->first_layer, .u.tex.last_layer = t->first_layer });
   return t->surface;
}

static void
fb_bind(struct rwa_device *device, const struct pipe_framebuffer_state *fb, struct rwa_texture *const *color,
        unsigned color_count, struct rwa_texture *depth)
{
   device->pipe->set_framebuffer_state(device->pipe, fb);
   for (unsigned i = 0; i < PIPE_MAX_COLOR_BUFS; i++)
      device->fb_color[i] = i < color_count ? color[i] : NULL;
   device->fb_depth = depth;
}

/* Unbind the framebuffer if it holds this texture, before its surface (and the resource under it) goes. */
static void
fb_release_texture(struct rwa_device *device, struct rwa_texture *t)
{
   bool held = device->fb_depth == t;
   for (unsigned i = 0; i < PIPE_MAX_COLOR_BUFS; i++)
      held |= device->fb_color[i] == t;
   if (!held)
      return;
   device->pipe->set_framebuffer_state(device->pipe, &(struct pipe_framebuffer_state){ 0 });
   memset(device->fb_color, 0, sizeof(device->fb_color));
   device->fb_depth = NULL;
}

void
rwa_texture_destroy(struct rwa_texture *texture)
{
   if (!texture)
      return;
   xr_attach_storage(texture);
   /* The framebuffer may still hold its surface (draws leave it bound): let go of it first. */
   if (texture->surface) {
      fb_release_texture(texture->device, texture);
      pipe_surface_reference(&texture->surface, NULL);
   }
   argbuf_scrub(texture->device, NULL, texture, NULL);
   if (texture->pvrtc && --texture->pvrtc->references == 0) {
      for (unsigned level = 0; level < ARRAY_SIZE(texture->pvrtc->levels); level++)
         pipe_resource_reference(&texture->pvrtc->levels[level], NULL);
      free(texture->pvrtc);
   }
   if (texture->xr && --texture->xr->references == 0) {
      struct rwa_xr_storage **entry = &texture->device->xr_storages;
      while (*entry != texture->xr) entry = &(*entry)->next;
      *entry = texture->xr->next;
      rwa_texture_destroy(texture->xr->backing);
      for (unsigned variant = 0; variant < 2; variant++)
         pipe_resource_reference(&texture->xr->linear[variant], NULL);
      free(texture->xr);
   }
   /* The view first: it holds a reference of its own on the resource. Nothing has to
    * be unbound here, because rwa_dispatch unbinds every texture it bound once its
    * fence has come back -- a context left holding this would be holding freed memory
    * the moment the last reference went, which is the same trap delete_compute_state
    * below is about.
    */
   if (!texture->xr && !texture->is_view && !texture->heap_backing && !texture->surface_handle && texture->res &&
       tex_pool_put(texture->device, texture->res, texture->view)) {
      free(texture);          /* the pool holds the resource's reference and the view now */
      return;
   }
   if (texture->view) {
      unbind_tex_state(texture->device, texture->view);
      texture->device->pipe->sampler_view_destroy(texture->device->pipe, texture->view);
   }
   pipe_resource_reference(&texture->res, NULL);
   rwa_buffer_destroy(texture->heap_backing);
   free(texture);
}

/*
 * A region of a texture, as Gallium wants it, and everything that will not fit in one
 * refused.
 *
 * Two conventions meet here and only one of them is the obvious one: a slice of a 2D
 * array or a face of a cube goes in box.z, and a slice of a 1D ARRAY goes in box.y.
 * softpipe asserts exactly that (sp_texture.c, softpipe_transfer_map), so a 1D array
 * written through z lands on the wrong slice -- and in a release build, where that
 * assertion is compiled out, it lands there quietly.
 */
static bool
texture_box(const struct rwa_texture *texture, unsigned level, unsigned layer,
            const unsigned origin[3], const unsigned size[3], struct pipe_box *box,
            char *why, size_t why_size)
{
   const struct pipe_resource *res = texture->res;
   /* origin and size may both be left out, which is the whole level: a caller filling
    * a texture it has just made has nothing else to say, and -replaceRegion: with the
    * texture's own region is what it would write.
    */
   unsigned o[3] = { origin ? origin[0] : 0, origin ? origin[1] : 0, origin ? origin[2] : 0 };

   if (level >= texture->shape.mip_levels) {
      say(why, why_size, "level %u of a texture with %u", level, res->last_level + 1);
      return false;
   }

   bool volume = res->target == PIPE_TEXTURE_3D;
   bool rows = res->target != PIPE_TEXTURE_1D && res->target != PIPE_TEXTURE_1D_ARRAY;
   unsigned w = u_minify(texture->shape.width, level);
   unsigned h = rows ? u_minify(texture->shape.height, level) : 1;
   unsigned d = volume ? u_minify(texture->shape.depth, level) : 1;
   unsigned s[3] = { size ? size[0] : w, size ? size[1] : h, size ? size[2] : d };

   if (layer >= texture->layers) {
      say(why, why_size, "slice %u of a texture with %u", layer, texture->layers);
      return false;
   }
   if (!s[0] || !s[1] || !s[2]) {
      say(why, why_size, "a region of %ux%ux%u texels has no texels in it", s[0], s[1], s[2]);
      return false;
   }
   if (o[0] + s[0] > w || o[1] + s[1] > h || o[2] + s[2] > d) {
      say(why, why_size, "a region of %ux%ux%u texels at (%u, %u, %u) of a level that is "
                         "%ux%ux%u", s[0], s[1], s[2], o[0], o[1], o[2], w, h, d);
      return false;
   }

   *box = (struct pipe_box){ .x = o[0], .width = s[0] };
   if (!rows) {
      box->y = layer + texture->first_layer;
      box->height = 1;
      box->z = 0;
      box->depth = 1;
   } else {
      box->y = o[1];
      box->height = s[1];
      box->z = (volume ? o[2] : layer) + texture->first_layer;
      box->depth = volume ? s[2] : 1;
   }
   return true;
}

/* How wide a row of the caller's memory is, with Metal's convention that zero means
 * tightly packed, and the check that it is at least a row: a stride shorter than the
 * region would make every row after the first read from inside the one before it,
 * which produces an image rather than an error.
 */
static void
texture_storage_box(const struct rwa_texture *texture, struct pipe_box *box)
{
   if (util_format_is_compressed(texture->res->format) && !util_format_is_compressed(texture_format(texture))) {
      unsigned width = util_format_get_blockwidth(texture->res->format);
      unsigned height = util_format_get_blockheight(texture->res->format);
      box->x *= width; box->y *= height;
      box->width = MIN2(box->width * width, u_minify(texture->res->width0, texture->first_level) - box->x);
      box->height = MIN2(box->height * height, u_minify(texture->res->height0, texture->first_level) - box->y);
   }
}

static bool
caller_stride(const struct rwa_texture *texture, const struct pipe_box *box, size_t stride,
              size_t *out, char *why, size_t why_size)
{
   /* A row is a row of blocks: one texel for the plain formats, a 4x4 (or larger) block for ASTC. */
   unsigned texel = util_format_get_blocksize(texture_format(texture));
   size_t least = (size_t)util_format_get_nblocksx(texture_format(texture), box->width) * texel;
   if (stride == 0) {
      *out = least;
      return true;
   }
   if (stride < least) {
      say(why, why_size, "%zu bytes per row for %u texels of %s, which need %zu", stride,
          box->width, texture->format_name, least);
      return false;
   }
   *out = stride;
   return true;
}

static struct rwa_texture
xr_packed_texture(struct rwa_texture *texture)
{
   struct rwa_texture packed = *texture;
   packed.res = texture->xr->backing->res;
   packed.view_format = packed.res->format;
   if (!texture->xr_packed_view) {
      packed.first_level += texture->xr->backing->first_level;
      packed.first_layer += texture->xr->backing->first_layer;
   }
   packed.xr_packed_view = true;
   return packed;
}

int
rwa_texture_write_strided(struct rwa_texture *texture, unsigned level, unsigned layer,
                  const unsigned origin[3], const unsigned size[3], const void *bytes,
                  size_t stride, size_t image_stride, char *why, size_t why_size)
{
   if (!texture_write_allowed(texture, "texture upload", why, why_size)) return -1;
   xr_attach_storage(texture);
   if (texture->xr_packed_view && rwa_texture_store(texture, why, why_size)) return -1;
   if (texture->xr && !texture->xr_packed_view && texture->res->nr_samples <= 1) {
      if (rwa_texture_store(texture, why, why_size)) return -1;
      struct rwa_texture packed = xr_packed_texture(texture);
      int result = rwa_texture_write_strided(&packed, level, layer, origin, size, bytes,
                                             stride, image_stride, why, why_size);
      texture->xr->valid[0] = texture->xr->valid[1] = false;
      return result;
   }
   if (texture->pvrtc_bits) {
      struct pipe_resource *raw = texture->pvrtc->levels[level + texture->pvrtc_level];
      struct pipe_box box = {.width = raw->width0, .height = raw->height0,
         .z = layer + texture->pvrtc_layer, .depth = 1};
      texture->device->pipe->texture_subdata(texture->device->pipe, raw, 0,
         PIPE_MAP_WRITE, &box, bytes, raw->width0 * 8, raw->width0 * raw->height0 * 8);
      return 0;
   }
   struct pipe_box box;
   size_t row;

   if (!bytes) {
      say(why, why_size, "no bytes to write into a texture");
      return -1;
   }
   if (texture->res->nr_samples > 1) {
      say(why, why_size, "writing texels into a %s of %u samples per texel: Metal writes "
                         "no multisample texture from the processor (one cannot be "
                         "MTLStorageModeShared on this device, and -replaceRegion: writes "
                         "only what the processor can see) and this GPU lays the samples of "
                         "a texel out in an order of its own, so these bytes would land in "
                         "no defined sample. A multisample texture is filled by rendering "
                         "into it", texture->format_name, texture->res->nr_samples);
      return -1;
   }
   if (!texture_box(texture, level, layer, origin, size, &box, why, why_size) ||
       !caller_stride(texture, &box, stride, &row, why, why_size))
      return -1;

   // A zero image stride uses tightly packed block rows.
   if (!image_stride) image_stride = row * util_format_get_nblocksy(texture_format(texture), box.height);
   texture_storage_box(texture, &box);
   texture->device->pipe->texture_subdata(texture->device->pipe, texture->res, level + texture->first_level,
                                          PIPE_MAP_WRITE, &box, bytes, row,
                                          image_stride);
   xr_written(texture);
   return 0;
}

int
rwa_texture_read_strided(struct rwa_texture *texture, unsigned level, unsigned layer,
                 const unsigned origin[3], const unsigned size[3], void *bytes,
                 size_t stride, size_t image_stride, char *why, size_t why_size)
{
   xr_attach_storage(texture);
   if (texture->xr_packed_view && rwa_texture_store(texture, why, why_size)) return -1;
   if (texture->xr && !texture->xr_packed_view && texture->res->nr_samples <= 1) {
      if (rwa_texture_store(texture, why, why_size)) return -1;
      struct rwa_texture packed = xr_packed_texture(texture);
      return rwa_texture_read_strided(&packed, level, layer, origin, size, bytes,
                                      stride, image_stride, why, why_size);
   }
   if (texture->pvrtc_bits) {
      struct pipe_context *pipe = texture->device->pipe;
      struct pipe_resource *raw = texture->pvrtc->levels[level + texture->pvrtc_level];
      struct pipe_box box = {.width = raw->width0, .height = raw->height0,
         .z = layer + texture->pvrtc_layer, .depth = 1};
      struct pipe_transfer *transfer;
      const uint8_t *mapped = pipe->texture_map(pipe, raw, 0, PIPE_MAP_READ, &box, &transfer);
      if (!mapped) { say(why, why_size, "could not map PVRTC blocks"); return -1; }
      for (unsigned y = 0; y < raw->height0; y++)
         memcpy((uint8_t *)bytes + y * raw->width0 * 8, mapped + y * transfer->stride, raw->width0 * 8);
      pipe->texture_unmap(pipe, transfer);
      return 0;
   }
   struct pipe_context *pipe = texture->device->pipe;
   struct pipe_box box;
   size_t row;

   if (!bytes) {
      say(why, why_size, "nowhere to read a texture into");
      return -1;
   }
   /* A multisample texture has no one texel to give back: it holds nr_samples values
    * per texel and this call's answer is one of them, which is the same shape of
    * refusal as a depth texel's two aspects -- except that there is nowhere to add a
    * sample argument either, because Metal has no call that reads one sample of a
    * multisample texture to the processor (-getBytes: refuses one for the storage-mode
    * reason rwa_texture_write gives). The two things that read one in Metal are a
    * shader (read(coord, sample), which is what this library binds it for) and a
    * resolve into a one-sample texture, which this library has not got.
    */
   if (texture->res->nr_samples > 1) {
      say(why, why_size, "reading texels out of a %s of %u samples per texel: it holds %u "
                         "values per texel and the one answer this call can give would be "
                         "whichever sample the caller did not mean. Metal reads one with a "
                         "shader's read(coord, sample) or with a resolve, and neither is "
                         "this call", texture->format_name, texture->res->nr_samples,
          texture->res->nr_samples);
      return -1;
   }
   if (!texture_box(texture, level, layer, origin, size, &box, why, why_size) ||
       !caller_stride(texture, &box, stride, &row, why, why_size))
      return -1;

   size_t texel_row = (size_t)util_format_get_nblocksx(texture_format(texture), box.width) * util_format_get_blocksize(texture_format(texture));
   unsigned rows = util_format_get_nblocksy(texture_format(texture), box.height);
   texture_storage_box(texture, &box);
   struct pipe_transfer *xfer = NULL;
   const uint8_t *map = pipe->texture_map(pipe, texture->res, level + texture->first_level, PIPE_MAP_READ, &box,
                                          &xfer);
   if (!map) {
      say(why, why_size, "the GPU driver would not map a %ux%u region of this texture for "
                         "the processor", box.width, box.height);
      return -1;
   }

   if (!image_stride) image_stride = rows * row;
   uint8_t *dst = bytes;
   for (int z = 0; z < box.depth; z++)
      for (unsigned y = 0; y < rows; y++)
         memcpy(dst + (size_t)z * image_stride + (size_t)y * row,
                map + (size_t)z * xfer->layer_stride + (size_t)y * xfer->stride, texel_row);

   pipe->texture_unmap(pipe, xfer);
   return 0;
}

int
rwa_texture_write(struct rwa_texture *texture, unsigned level, unsigned layer,
   const unsigned origin[3], const unsigned size[3], const void *bytes, size_t stride,
   char *why, size_t why_size)
{
   return rwa_texture_write_strided(texture, level, layer, origin, size, bytes, stride, 0, why, why_size);
}

int
rwa_texture_read(struct rwa_texture *texture, unsigned level, unsigned layer,
   const unsigned origin[3], const unsigned size[3], void *bytes, size_t stride,
   char *why, size_t why_size)
{
   return rwa_texture_read_strided(texture, level, layer, origin, size, bytes, stride, 0, why, why_size);
}

int
rwa_depth_read(struct rwa_texture *texture, unsigned level, unsigned layer,
               const unsigned origin[3], const unsigned size[3], float *depth,
               uint8_t *stencil, char *why, size_t why_size)
{
   struct pipe_context *pipe = texture->device->pipe;
   enum pipe_format format = texture_format(texture);
   struct pipe_box box;

   if (!depth && !stencil) {
      say(why, why_size, "a depth read that asks for neither aspect");
      return -1;
   }
   if (!format_is_depth_stencil(format)) {
      say(why, why_size, "%s is a colour format and has no depth or stencil aspect; its "
                         "texels come back through rwa_texture_read", texture->format_name);
      return -1;
   }
   /* An aspect the format has not got is refused by name rather than zeroed: a caller
    * asking for the stencil of a Depth32Float texture believes it allocated a different
    * texture, and a buffer of zeros would be evidence for that belief.
    */
   if (depth && !format_has_depth(format)) {
      say(why, why_size, "the depth of a %s texture, which has only a stencil aspect",
          texture->format_name);
      return -1;
   }
   if (stencil && !format_has_stencil(format)) {
      say(why, why_size, "the stencil of a %s texture, which has only a depth aspect",
          texture->format_name);
      return -1;
   }
   /* A multisample depth attachment is refused here for rwa_texture_read's reason and
    * not for this one's: the aspect is named, the sample is not, and there is no Metal
    * call that reads one sample of one to the processor.
    */
   if (texture->res->nr_samples > 1) {
      say(why, why_size, "the depth of a %s of %u samples per texel: this call gives one "
                         "value per texel and such a texture holds %u, with no argument "
                         "here to say which. A multisample depth attachment is read by a "
                         "shader or resolved, and this library resolves nothing",
          texture->format_name, texture->res->nr_samples, texture->res->nr_samples);
      return -1;
   }
   if (!texture_box(texture, level, layer, origin, size, &box, why, why_size))
      return -1;

   const struct util_format_unpack_description *unpack =
      util_format_unpack_description(format);
   if ((depth && !unpack->unpack_z_float) || (stencil && !unpack->unpack_s_8uint)) {
      say(why, why_size, "Mesa has no unpacker for the %s aspect of %s, and this library "
                         "will not take the bits apart itself",
          depth && !unpack->unpack_z_float ? "depth" : "stencil", texture->format_name);
      return -1;
   }

   struct pipe_transfer *xfer = NULL;
   const uint8_t *map = pipe->texture_map(pipe, texture->res, level + texture->first_level, PIPE_MAP_READ, &box,
                                          &xfer);
   if (!map) {
      say(why, why_size, "the GPU driver would not map a %ux%u region of this %s texture "
                         "for the processor", box.width, box.height, texture->format_name);
      return -1;
   }

   /* Row by row and slice by slice, for rwa_texture_read's reason: the driver's rows are
    * as far apart as its layout says. The caller's are tightly packed, one value per
    * texel, which is what the contract promises and is why there is no stride argument.
    */
   for (int z = 0; z < box.depth; z++) {
      for (int y = 0; y < box.height; y++) {
         const uint8_t *row = map + (size_t)z * xfer->layer_stride + (size_t)y * xfer->stride;
         size_t at = ((size_t)z * box.height + y) * box.width;
         if (depth)
            unpack->unpack_z_float(depth + at, 0, row, 0, box.width, 1);
         if (stencil)
            unpack->unpack_s_8uint(stencil + at, 0, row, 0, box.width, 1);
      }
   }

   pipe->texture_unmap(pipe, xfer);
   return 0;
}

static bool compare_function_from_metal(unsigned f, unsigned *out, const char *what,
                                        char *why, size_t why_size);

static bool
sampler_state_from_metal(const struct rwa_sampler_state *st, struct pipe_sampler_state *out,
                         char *why, size_t why_size)
{
   static const unsigned wrap[] = {
      [RWA_ADDRESS_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      [RWA_ADDRESS_MIRROR_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE,
      [RWA_ADDRESS_REPEAT] = PIPE_TEX_WRAP_REPEAT,
      [RWA_ADDRESS_MIRROR_REPEAT] = PIPE_TEX_WRAP_MIRROR_REPEAT,
      [RWA_ADDRESS_CLAMP_TO_ZERO] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
      [RWA_ADDRESS_CLAMP_TO_BORDER] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
   };
   static const char *const axis[3] = { "s", "t", "r" };

   for (unsigned i = 0; i < 3; i++) {
      if (st->address[i] >= ARRAY_SIZE(wrap)) {
         say(why, why_size, "address mode %u on %s is not one of MTLSamplerAddressMode's six",
             st->address[i], axis[i]);
         return false;
      }
   }
   if (st->min_filter > RWA_FILTER_LINEAR || st->mag_filter > RWA_FILTER_LINEAR) {
      say(why, why_size, "filters %u and %u: MTLSamplerMinMagFilter is nearest or linear",
          st->min_filter, st->mag_filter);
      return false;
   }
   if (st->mip_filter > RWA_MIP_LINEAR) {
      say(why, why_size, "mip filter %u is not one of MTLSamplerMipFilter's three",
          st->mip_filter);
      return false;
   }
   unsigned compare_func;
   if (!compare_function_from_metal(st->compare_function, &compare_func,
                                    "the sampler's compare function", why, why_size))
      return false;
   if (st->max_anisotropy > 16) {
      say(why, why_size, "a maxAnisotropy of %u, where Metal's range is 1 to 16",
          st->max_anisotropy);
      return false;
   }
   if (!(st->lod_min <= st->lod_max)) {
      say(why, why_size, "a LOD clamp of [%g, %g]", (double)st->lod_min,
          (double)st->lod_max);
      return false;
   }

   /* MTLSamplerMipFilter and PIPE_TEX_MIPFILTER are not in the same order -- Gallium's
    * NONE is last and Metal's NotMipmapped is first -- so this is a table and not a
    * cast.
    */
   static const unsigned mip[] = {
      [RWA_MIP_NOT_MIPMAPPED] = PIPE_TEX_MIPFILTER_NONE,
      [RWA_MIP_NEAREST] = PIPE_TEX_MIPFILTER_NEAREST,
      [RWA_MIP_LINEAR] = PIPE_TEX_MIPFILTER_LINEAR,
   };

   *out = (struct pipe_sampler_state){
      .wrap_s = wrap[st->address[0]],
      .wrap_t = wrap[st->address[1]],
      .wrap_r = wrap[st->address[2]],
      .min_img_filter = st->min_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                            : PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = st->mag_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                            : PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = mip[st->mip_filter],
      /* Metal decides at the SAMPLE CALL whether a comparison happens
       * (sample_compare) and not in the sampler, so this state is the one a plain
       * sample() wants and rwa_sampler_create builds a second object out of it with
       * the comparison switched on (struct rwa_sampler). A stage binds that one into
       * the slots a shadow instruction reads and this one everywhere else -- which is
       * Metal's rule said in Gallium's words, and is why the function below is mapped
       * through a table whether a comparison happens or not.
       */
      .compare_mode = PIPE_TEX_COMPARE_NONE,
      .compare_func = compare_func,
      /* Gallium's field means the opposite of Metal's property, and both are called
       * something like "normalized": zero anisotropy is off, and unnormalized_coords
       * is pixel space.
       */
      .unnormalized_coords = !st->normalized_coordinates,
      .max_anisotropy = st->max_anisotropy > 1 ? st->max_anisotropy : 0,
      .min_lod = st->lod_min,
      .max_lod = st->lod_max,
   };
   /* transparent black, which is both Metal's default border colour and what
    * clamp_to_zero reads by definition. Written out rather than left to the zeroing
    * above, because it is a decision and not an omission.
    */
   out->border_color.f[0] = out->border_color.f[1] = 0.0f;
   out->border_color.f[2] = out->border_color.f[3] = 0.0f;

   return true;
}

static bool
sampler_state_from_air(const struct air_sampler_state *a, unsigned index,
                       struct rwa_sampler_state *out, char *why, size_t why_size)
{
   static const unsigned address[] = {
      [AIR_SAMPLER_CLAMP_TO_ZERO] = RWA_ADDRESS_CLAMP_TO_ZERO,
      [AIR_SAMPLER_CLAMP_TO_EDGE] = RWA_ADDRESS_CLAMP_TO_EDGE,
      [AIR_SAMPLER_REPEAT] = RWA_ADDRESS_REPEAT,
      [AIR_SAMPLER_MIRRORED_REPEAT] = RWA_ADDRESS_MIRROR_REPEAT,
      [AIR_SAMPLER_CLAMP_TO_BORDER] = RWA_ADDRESS_CLAMP_TO_BORDER,
   };

   for (unsigned i = 0; i < 3; i++) {
      if (a->address[i] >= ARRAY_SIZE(address)) {
         say(why, why_size, "the shader's own sampler at index %u carries address mode %u, "
                            "which is none of the five its word can hold", index,
             a->address[i]);
         return false;
      }

      if (a->address[i] == AIR_SAMPLER_CLAMP_TO_BORDER && a->border_color != 0) {
         say(why, why_size, "the shader's own sampler at index %u clamps to a border colour "
                            "%u (opaque black or white), and nothing in this contract can "
                            "bind one: Metal's default, transparent black, is the only "
                            "border a sampler here has", index, a->border_color);
         return false;
      }
   }

   if (a->mag_filter > AIR_SAMPLER_BICUBIC || a->min_filter > AIR_SAMPLER_BICUBIC ||
       a->mip_filter > AIR_SAMPLER_MIP_LINEAR) {
      say(why, why_size, "the shader's own sampler at index %u carries filters %u/%u/%u, "
                         "which are not values its word can hold", index, a->mag_filter,
          a->min_filter, a->mip_filter);
      return false;
   }

   /*
    * The word's comparison function, which is NOT MTLCompareFunction's order and not
    * AGX's either -- the one field in this word where a cast would turn a comparison
    * into its opposite, so it is a table, and the table has three sources.
    *
    *   AIR, bits 16-19         MTLCompareFunction        AGX's _AGCCompareFunction
    *   0 none                  (Never: see below)        0 NONE
    *   1 less                  1 Less                    2 LESS
    *   2 less_equal            3 LessEqual               3 LEQUAL
    *   3 greater               4 Greater                 4 GREATER
    *   4 greater_equal         6 GreaterEqual            5 GEQUAL
    *   5 equal                 2 Equal                   6 EQUAL
    *   6 not_equal             5 NotEqual                7 NOTEQUAL
    *   7 always                7 Always                  8 ALWAYS
    *   8 never                 0 Never                   1 NEVER
    *
    * Casting the AIR value into MTLCompareFunction is wrong for five of the nine and
    * reverses the direction of two of them: 2 `less_equal` would arrive as Equal and 3
    * `greater` as LessEqual. Casting it into AGX's enumeration -- the other plausible
    * reading, since AGX is what Apple's own stack does with this field -- is wrong for
    * eight of the nine and, decisively, would make the DEFAULT mean `always`.
    *
    * Where the three columns come from:
    *
    *  - Apple's own metal_stdlib on the device declares `enum class compare_func` with
    *    these nine names in this order (metal_texture), and metal_config defines both
    *    __HAVE_NONE_COMPARE_FUNCTION__ and __HAVE_ALWAYS_NEVER_COMPARE_FUNCTION__ for
    *    this language version, so all nine exist.
    *  - the VALUES are clang's own, out of the macro table in libGPUCompilerImpl that
    *    defines __METAL_COMPARE_FUNC_*__: NOT_EQUAL 6, ALWAYS 7, NEVER 8, each value
    *    emitted beside its name.
    *  - and the mapping is confirmed by Apple's DECODER, AIRConstSampler::
    *    constructFlatReply in AGXCompilerCore, which reads this very field and
    *    translates it with a byte table -- `ubfx x8, x8, #16, #4; sub x8, #1;
    *    lsr x9, 0x0108070605040302, x8*8` -- so field 1 becomes AGC 2 (LESS), field 8
    *    becomes AGC 1 (NEVER), and field 0 falls out of range to AGC 0 (NONE). The
    *    same function reads the address modes at bits 0-8, the filters at 9-14 and the
    *    two LOD halves at bytes 3 and 5, which is how this reading of the whole word
    *    is checked and not only of this field.
    *
    * `never` AT 8 IS THE DEFAULT, AND THAT IS THE WHOLE POINT. _get_sampler_state() in
    * Apple's header initialises the field to __METAL_COMPARE_FUNC_NEVER__, so every
    * `constexpr sampler` whose source names no compare_func carries 8 -- including all
    * three words the 456-module corpus holds, whose every other unnamed field also
    * comes out equal to the header's default. The refusal this replaces tested for
    * `!= 0`, read `none` as the default, and so refused every inline sampler Apple's
    * compiler has ever emitted. In one boot of the window server that was 653 of 653
    * failed draws (logs/032854-run.log), all of them at value 8.
    *
    * `none` has no MTLCompareFunction: the API enumeration has eight values and no
    * "not configured". It becomes Never, which is MTLSamplerDescriptor's own default
    * for compareFunction, so a word that says `compare_func::none` and a descriptor
    * nobody touched arrive as the same sampler -- true for a plain sample, which is
    * the only thing either can do. What is NOT true is that they mean the same to a
    * comparison, where AGX keeps NONE and NEVER apart, so bind_stage refuses a shadow
    * instruction that reads a sampler whose word says `none` rather than comparing
    * with a function Apple spells differently.
    */
   static const unsigned compare[] = {
      [0] = 0,   /* none          -> MTLCompareFunctionNever, and see above */
      [1] = 1,   /* less          -> MTLCompareFunctionLess */
      [2] = 3,   /* less_equal    -> MTLCompareFunctionLessEqual */
      [3] = 4,   /* greater       -> MTLCompareFunctionGreater */
      [4] = 6,   /* greater_equal -> MTLCompareFunctionGreaterEqual */
      [5] = 2,   /* equal         -> MTLCompareFunctionEqual */
      [6] = 5,   /* not_equal     -> MTLCompareFunctionNotEqual */
      [7] = 7,   /* always        -> MTLCompareFunctionAlways */
      [8] = 0,   /* never         -> MTLCompareFunctionNever */
   };
   if (a->compare_func >= ARRAY_SIZE(compare)) {
      say(why, why_size, "the shader's own sampler at index %u carries compare function %u, "
                         "and Metal's compare_func has nine values: 0 none to 8 never",
          index, a->compare_func);
      return false;
   }

   static const unsigned filter[] = {
      [AIR_SAMPLER_NEAREST] = RWA_FILTER_NEAREST,
      [AIR_SAMPLER_LINEAR] = RWA_FILTER_LINEAR,
      [AIR_SAMPLER_BICUBIC] = RWA_FILTER_LINEAR,   /* approximation, see above */
   };
   /* AIR_SAMPLER_MIP_* and MTLSamplerMipFilter happen to be in the same order; said as
    * a table anyway, so that the next field someone adds is not cast through by habit.
    */
   static const unsigned mip[] = {
      [AIR_SAMPLER_MIP_NONE] = RWA_MIP_NOT_MIPMAPPED,
      [AIR_SAMPLER_MIP_NEAREST] = RWA_MIP_NEAREST,
      [AIR_SAMPLER_MIP_LINEAR] = RWA_MIP_LINEAR,
   };

   *out = (struct rwa_sampler_state){
      .address = { address[a->address[0]], address[a->address[1]], address[a->address[2]] },
      .min_filter = filter[a->min_filter],
      .mag_filter = filter[a->mag_filter],
      .mip_filter = mip[a->mip_filter],
      .compare_function = compare[a->compare_func],
      .max_anisotropy = a->max_anisotropy,
      /* the word says coord::pixel; the descriptor says normalizedCoordinates = NO */
      .normalized_coordinates = !a->pixel_coord,

      .lod_min = _mesa_half_to_float(a->lod_min),
      .lod_max = _mesa_half_to_float(a->lod_max),
   };
   return true;
}

struct rwa_sampler *
rwa_sampler_create(struct rwa_device *device, const struct rwa_sampler_state *state,
                   char *why, size_t why_size)
{
   if (!state) {
      say(why, why_size, "a sampler with no state");
      return NULL;
   }

   struct pipe_sampler_state st;
   if (!sampler_state_from_metal(state, &st, why, why_size))
      return NULL;

   struct rwa_sampler *sampler = calloc(1, sizeof(*sampler));
   if (!sampler) {
      say(why, why_size, "out of memory making a sampler");
      return NULL;
   }
   sampler->device = device;
   sampler->cso = device->pipe->create_sampler_state(device->pipe, &st);
   /* and the same state once more with the comparison switched on, for the slots a
    * sample_compare reads: struct rwa_sampler says why there have to be two. The
    * function is already in `st` -- sampler_state_from_metal mapped it whether a
    * comparison happens or not -- so this is one field and not a second translation.
    */
   st.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
   sampler->cso_compare = device->pipe->create_sampler_state(device->pipe, &st);
   if (!sampler->cso || !sampler->cso_compare) {
      say(why, why_size, "%s would not make a sampler of that state",
          rwa_device_name(device));
      if (sampler->cso)
         device->pipe->delete_sampler_state(device->pipe, sampler->cso);
      if (sampler->cso_compare)
         device->pipe->delete_sampler_state(device->pipe, sampler->cso_compare);
      free(sampler);
      return NULL;
   }
   return sampler;
}

void
rwa_sampler_destroy(struct rwa_sampler *sampler)
{
   if (!sampler)
      return;
   /* Nothing is unbound here: rwa_dispatch binds the samplers it needs and unbinds
    * them once its fence has come back, so nothing of this is in the context now. It
    * matters that it is not -- softpipe's delete_sampler_state is a plain FREE
    * (sp_state_sampler.c), so a state deleted while bound leaves the context holding
    * freed memory until something else is bound over it.
    */
   argbuf_scrub(sampler->device, NULL, NULL, sampler);
   unbind_tex_state(sampler->device, sampler->cso);
   unbind_tex_state(sampler->device, sampler->cso_compare);
   sampler->device->pipe->delete_sampler_state(sampler->device->pipe, sampler->cso);
   sampler->device->pipe->delete_sampler_state(sampler->device->pipe,
                                               sampler->cso_compare);
   free(sampler);
}

/*
 * ---------------------------------------------------------------------------------------
 * THE ARGUMENT BUFFER RECORDER: MTLArgumentEncoder's three set calls, and nothing
 * written into the buffer.
 *
 * air_metal.h carries the whole of why. In one line: the frontend resolved every member
 * of every set to a binding while translating, Metal's 8-byte handles mean nothing to a
 * driver that binds by index, and so an encoder here records (resource, Metal id)
 * against (destination buffer, destination offset) and the draw binds what it finds.
 */

/* The encoding at `offset` of this buffer, or NULL. A buffer with no encodings -- which
 * is every buffer that is only ever a buffer -- answers in one comparison.
 */
static struct rwa_argbuf_encoding *
argbuf_find(const struct rwa_buffer *dest, size_t offset)
{
   for (struct rwa_argbuf_encoding *e = dest ? dest->encodings : NULL; e; e = e->next) {
      if (e->offset == offset)
         return e;
   }
   return NULL;
}

/* The encoding at `offset`, made if it is not there, with room for `id`.
 *
 * It is NOT cleared when it is found, and that is Metal's behaviour rather than a
 * shortcut: -setArgumentBuffer:offset: starts an encoding over a buffer whose BYTES are
 * still whatever the last encoding wrote there, so an application that sets three of
 * five members leaves the other two as they were. A record that cleared itself would
 * refuse a draw Metal would have made.
 */
static struct rwa_argbuf_encoding *
argbuf_encoding_for(struct rwa_buffer *dest, size_t offset, unsigned id, char *why,
                    size_t why_size)
{
   struct rwa_argbuf_encoding *e = argbuf_find(dest, offset);

   if (!e) {
      e = calloc(1, sizeof(*e));
      if (!e) {
         say(why, why_size, "out of memory recording an argument buffer");
         return NULL;
      }
      e->offset = offset;
      e->next = dest->encodings;
      dest->encodings = e;
      /* and the buffer joins the device's list of buffers that hold records, once, so
       * that destroying a resource can scrub itself out of them */
      if (!dest->listed) {
         dest->listed = true;
         dest->next_encoded = dest->device->encoded;
         dest->device->encoded = dest;
      }
   }

   if (id >= e->slots) {
      unsigned want = (id + 8) & ~7u;
      struct rwa_argbuf_slot *grown = realloc(e->slot, want * sizeof(*grown));

      if (!grown) {
         say(why, why_size, "out of memory recording member %u of an argument buffer", id);
         return NULL;
      }
      memset(grown + e->slots, 0, (want - e->slots) * sizeof(*grown));
      e->slot = grown;
      e->slots = want;
   }
   return e;
}

static struct rwa_argbuf_encoding *
argbuf_begin_member(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                    const char *what, char *why, size_t why_size)
{
   if (!dest) {
      say(why, why_size, "%s was encoded into no argument buffer at all: Metal's "
                         "-setArgumentBuffer:offset: has to name one first", what);
      return NULL;
   }
   if (id >= RWA_MAX_ARGBUF_MEMBERS) {
      say(why, why_size, "%s was encoded at id %u and this library records %u members of "
                         "a set", what, id, RWA_MAX_ARGBUF_MEMBERS);
      return NULL;
   }
   /* The handle Metal would write is eight bytes at dest_offset + 8 * id, and an
    * encoding that does not fit the buffer is an application that allocated it from
    * something other than -encodedLength. Nothing of ours would read those bytes, which
    * is exactly why it has to be said here: this library would otherwise be the only
    * thing in the system that did not notice.
    */
   size_t need = dest_offset + (size_t)8 * id + 8;
   if (need > dest->size) {
      say(why, why_size, "%s was encoded at id %u of an argument buffer at offset %zu, "
                         "which Metal would write %zu bytes into, and that buffer holds "
                         "%zu", what, id, dest_offset, need, dest->size);
      return NULL;
   }
   return argbuf_encoding_for(dest, dest_offset, id, why, why_size);
}

int
rwa_argbuf_encode_buffer(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                         struct rwa_buffer *buffer, size_t offset, char *why,
                         size_t why_size)
{
   struct rwa_argbuf_encoding *e =
      argbuf_begin_member(dest, dest_offset, id, "a buffer", why, why_size);

   if (!e)
      return -1;
   if (!buffer) {
      say(why, why_size, "no buffer was encoded at id %u, and a member of a set cannot "
                         "be unbound: this library binds every member a shader declares "
                         "and refuses the draw otherwise", id);
      return -1;
   }
   if (buffer->device != dest->device) {
      say(why, why_size, "the buffer encoded at id %u belongs to another device", id);
      return -1;
   }
   if (offset > buffer->size) {
      say(why, why_size, "the buffer encoded at id %u is bound at offset %zu of %zu "
                         "bytes", id, offset, buffer->size);
      return -1;
   }
   if (!e->slot[id].set)
      e->members++;
   e->slot[id] = (struct rwa_argbuf_slot){ .set = true, .kind = RWA_ARGBUF_BUFFER,
                                           .buffer = buffer, .offset = offset };
   return 0;
}

int
rwa_argbuf_encode_texture(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                          struct rwa_texture *texture, char *why, size_t why_size)
{
   struct rwa_argbuf_encoding *e =
      argbuf_begin_member(dest, dest_offset, id, "a texture", why, why_size);

   if (!e)
      return -1;
   if (!texture) {
      say(why, why_size, "no texture was encoded at id %u, and a member of a set cannot "
                         "be unbound", id);
      return -1;
   }
   if (texture->device != dest->device) {
      say(why, why_size, "the texture encoded at id %u belongs to another device", id);
      return -1;
   }
   if (!e->slot[id].set)
      e->members++;
   e->slot[id] = (struct rwa_argbuf_slot){ .set = true, .kind = RWA_ARGBUF_TEXTURE,
                                           .texture = texture };
   return 0;
}

int
rwa_argbuf_encode_sampler(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                          struct rwa_sampler *sampler, char *why, size_t why_size)
{
   struct rwa_argbuf_encoding *e =
      argbuf_begin_member(dest, dest_offset, id, "a sampler", why, why_size);

   if (!e)
      return -1;
   if (!sampler) {
      say(why, why_size, "no sampler was encoded at id %u, and a member of a set cannot "
                         "be unbound", id);
      return -1;
   }
   if (sampler->device != dest->device) {
      say(why, why_size, "the sampler encoded at id %u belongs to another device", id);
      return -1;
   }
   if (!e->slot[id].set)
      e->members++;
   e->slot[id] = (struct rwa_argbuf_slot){ .set = true, .kind = RWA_ARGBUF_SAMPLER,
                                           .sampler = sampler };
   return 0;
}

unsigned
rwa_argbuf_encoded_members(const struct rwa_buffer *dest, size_t dest_offset)
{
   const struct rwa_argbuf_encoding *e = argbuf_find(dest, dest_offset);

   return e ? e->members : 0;
}

static void
argbuf_scrub(struct rwa_device *device, const struct rwa_buffer *buffer,
             const struct rwa_texture *texture, const struct rwa_sampler *sampler)
{
   for (struct rwa_buffer *b = device ? device->encoded : NULL; b; b = b->next_encoded) {
      for (struct rwa_argbuf_encoding *e = b->encodings; e; e = e->next) {
         for (unsigned i = 0; i < e->slots; i++) {
            struct rwa_argbuf_slot *sl = &e->slot[i];

            if (!sl->set || sl->destroyed)
               continue;
            if ((buffer && sl->buffer == buffer) ||
                (texture && sl->texture == texture) ||
                (sampler && sl->sampler == sampler)) {
               sl->destroyed = true;
               sl->buffer = NULL;
               sl->texture = NULL;
               sl->sampler = NULL;
            }
         }
      }
   }
}

/* And the records of a buffer that is itself going away. Called from
 * rwa_buffer_destroy, which also scrubs that buffer out of everybody else's records.
 */
static void
argbuf_forget_all(struct rwa_buffer *dest)
{
   struct rwa_argbuf_encoding *e = dest->encodings;

   while (e) {
      struct rwa_argbuf_encoding *next = e->next;

      free(e->slot);
      free(e);
      e = next;
   }
   dest->encodings = NULL;
   if (dest->listed) {
      struct rwa_buffer **link = &dest->device->encoded;

      while (*link && *link != dest)
         link = &(*link)->next_encoded;
      if (*link == dest)
         *link = dest->next_encoded;
      dest->listed = false;
      dest->next_encoded = NULL;
   }
}

/*
 * WHAT A BUFFER'S OFFSET HAS TO SATISFY, for a member of an argument buffer and for a
 * plain buffer argument alike -- one rule and one sentence, because they are the same
 * arithmetic: Metal's own `offset:` from -setFragmentBuffer:offset:atIndex: or from
 * -[MTLArgumentEncoder setBuffer:offset:atIndex:], and Gallium's binding underneath.
 *
 * `constant` (a UBO) is NOT refused for its alignment here, because bind_stage serves any
 * offset: an aligned one as the binding's own offset, and one this GPU cannot fetch from
 * as a `user_buffer`, which both back ends upload themselves. `device` (an SSBO) is
 * refused, and the asymmetry is the point rather than an omission -- the shader may WRITE
 * an SSBO, so the copy that serves a UBO would take the writes with it when it was thrown
 * away, and Gallium has no user_buffer on a shader buffer for that very reason.
 */
static int
buffer_offset_ok(const struct rwa_device *device, const struct air_resource *r,
                 const struct rwa_buffer *b, size_t offset, const char *name,
                 const char *what, char *why, size_t why_size)
{
   if (offset > b->size) {
      say(why, why_size, "%s is bound at offset %zu of a buffer that holds %zu bytes",
          what, offset, b->size);
      return -1;
   }
   if (r->kind == AIR_RESOURCE_DEVICE_BUFFER &&
       (b->resource_offset + offset) % device->ssbo_offset_align != 0) {
      say(why, why_size, "%s is bound at offset %zu, and %s declares it in the `device` "
                         "address space, whose offsets this GPU fetches in multiples of "
                         "%u bytes. A `constant` buffer at such an offset is uploaded "
                         "instead; a `device` one cannot be, because the shader may write "
                         "it and the copy would throw the writes away", what, offset,
          name, device->ssbo_offset_align);
      return -1;
   }
   return 0;
}

static int
direct_buffer_offset(const struct air_resource *r, const struct rwa_bindings *bindings,
                     const struct rwa_buffer_bind *table, unsigned table_count,
                     const char *name, size_t *offset, char *why, size_t why_size)
{
   *offset = 0;
   if (!table || r->index >= table_count || !table[r->index].buffer)
      return 0;
   if (bindings->buffers && r->index < bindings->buffer_count &&
       bindings->buffers[r->index] &&
       bindings->buffers[r->index] != table[r->index].buffer) {
      say(why, why_size, "the two buffer tables of this draw disagree about index %u: %s "
                         "reads a buffer there, and one table names one buffer and the "
                         "other names another", r->index, name);
      return -1;
   }
   *offset = table[r->index].offset;
   return 0;
}

/*
 * ONE MEMBER, AT THE DRAW: what is bound for the resource the frontend resolved out of a
 * set, and the five refusals that are the whole point of this feature.
 *
 * `r` is a resource whose `argbuf_set` is not ~0u: a member of the set bound at Metal
 * buffer index `r->argbuf_set`, named `r->argbuf_id` by the application and bound at
 * `r->index` by this library. What comes back is whichever of the three pointers the
 * member's kind asks for, or -1 and a sentence.
 */
static int
argbuf_member(const struct air_resource *r, const struct rwa_buffer_bind *table,
              unsigned table_count, const char *name, struct rwa_buffer **buffer,
              size_t *offset, struct rwa_texture **texture, struct rwa_sampler **sampler,
              char *why, size_t why_size)
{
   const char *kind = r->kind == AIR_RESOURCE_SAMPLER   ? "sampler"
                    : r->kind == AIR_RESOURCE_TEXTURE   ? "texture"
                    : r->kind == AIR_RESOURCE_IMAGE     ? "texture"
                                                        : "buffer";
   const char *member = r->name ? r->name : "an unnamed member";

   if (buffer)
      *buffer = NULL;
   if (texture)
      *texture = NULL;
   if (sampler)
      *sampler = NULL;
   if (offset)
      *offset = 0;

   /* Nothing bound at the set's own Metal index. The shader would read a descriptor out
    * of memory that is not there at all.
    */
   const struct rwa_buffer_bind *bind =
      table && r->argbuf_set < table_count ? &table[r->argbuf_set] : NULL;
   if (!bind || !bind->buffer) {
      say(why, why_size, "%s reads %s `%s` out of the argument buffer at Metal buffer "
                         "index %u and nothing is bound there (%u slot%s given)", name,
          kind, member, r->argbuf_set, table_count, table_count == 1 ? "" : "s");
      return -1;
   }

   if (rwa_argbuf_encoded_members(bind->buffer, bind->offset) == 0) {
      say(why, why_size, "the buffer bound as the argument buffer at Metal buffer index "
                         "%u (offset %zu) was never filled through an MTLArgumentEncoder, "
                         "so there is no record of what %s's %s `%s` (id %u) should be. "
                         "This driver binds an argument buffer's members from what the "
                         "encoder recorded and never from the handles in the buffer, "
                         "which are an Apple GPU's descriptors; one written by the "
                         "processor, by a kernel or by a blit cannot be read here at all",
          r->argbuf_set, bind->offset, name, kind, member, r->argbuf_id);
      return -1;
   }

   const struct rwa_argbuf_encoding *e = argbuf_find(bind->buffer, bind->offset);
   const struct rwa_argbuf_slot *sl =
      e && r->argbuf_id < e->slots ? &e->slot[r->argbuf_id] : NULL;

   /* Encoded, but not this member: Metal would have written a handle of zero there and
    * the GPU would read descriptor zero of the device, which is some other resource.
    */
   if (!sl || !sl->set) {
      say(why, why_size, "%s reads %s `%s` at id %u of the argument buffer at Metal "
                         "buffer index %u, and that id was never set on the encoder "
                         "(%u member%s encoded at offset %zu)", name, kind, member,
          r->argbuf_id, r->argbuf_set, e ? e->members : 0,
          e && e->members == 1 ? "" : "s", bind->offset);
      return -1;
   }
   if (sl->destroyed) {
      say(why, why_size, "the %s encoded at id %u of the argument buffer at Metal buffer "
                         "index %u has been destroyed since, and %s reads `%s` out of it",
          kind, r->argbuf_id, r->argbuf_set, name, member);
      return -1;
   }

   /* Encoded as the wrong kind of thing. The id is the same number in both namings, so
    * an application that sent -setTexture:atIndex: where the shader declares a buffer
    * has either the wrong shader or the wrong id, and the handle Metal wrote would be a
    * texture descriptor read as a pointer.
    */
   unsigned want = r->kind == AIR_RESOURCE_SAMPLER ? RWA_ARGBUF_SAMPLER
                 : r->kind == AIR_RESOURCE_TEXTURE ? RWA_ARGBUF_TEXTURE
                 : r->kind == AIR_RESOURCE_IMAGE   ? RWA_ARGBUF_TEXTURE
                                                   : RWA_ARGBUF_BUFFER;
   if (sl->kind != want) {
      static const char *const encoded_as[] = { "a buffer", "a texture", "a sampler" };

      say(why, why_size, "%s declares %s `%s` at id %u of the argument buffer at Metal "
                         "buffer index %u, and %s was encoded there", name, kind, member,
          r->argbuf_id, r->argbuf_set,
          sl->kind < 3 ? encoded_as[sl->kind] : "something else");
      return -1;
   }

   if (want == RWA_ARGBUF_BUFFER) {
      /* Metal's own offset:, honoured, by the rule a direct argument's offset follows:
       * see buffer_offset_ok, which is where both sentences live.
       */
      char what[192];

      snprintf(what, sizeof(what), "the buffer encoded at id %u of the argument buffer at "
                                   "Metal buffer index %u (member `%s`)", r->argbuf_id,
               r->argbuf_set, member);
      if (buffer_offset_ok(sl->buffer->device, r, sl->buffer, sl->offset, name, what, why,
                           why_size) != 0)
         return -1;
      if (buffer)
         *buffer = sl->buffer;
      if (offset)
         *offset = sl->offset;
   } else if (want == RWA_ARGBUF_TEXTURE) {
      if (texture)
         *texture = sl->texture;
   } else if (sampler) {
      *sampler = sl->sampler;
   }
   return 0;
}

/*
 * The element type of a texture argument as Apple's metadata declares it, onto the slot:
 * the word inside the angle brackets of air.arg_type_name, which is the Metal
 * programmer's own `texture2d<half, write>` or `texture2d<uint, sample>`.
 *
 * It is read from the name rather than from the shader's instructions because it is the
 * declaration a driver has to honour, and the only statement of the element type in
 * hand that did not come through this front end's translation. All three fields are
 * written or none: a name this does not recognise leaves declared_element NULL, which
 * is how every reader asks whether there is a declaration at all.
 */
static void
declare_slot_element(const char *type_name, struct rwa_slot *slot)
{
   const char *lt = type_name ? strchr(type_name, '<') : NULL;
   if (!lt)
      return;
   for (lt++; *lt == ' '; lt++)
      ;

   /* Every element type MSL allows a texture: 32- and 16-bit, and no 8-bit one -- a
    * texture of chars is spelled with a normalised format and read as float.
    */
   static const struct { const char *word; nir_alu_type type; unsigned bits; } words[] = {
      { "float",  nir_type_float, 32 }, { "half",   nir_type_float, 16 },
      { "int",    nir_type_int,   32 }, { "short",  nir_type_int,   16 },
      { "uint",   nir_type_uint,  32 }, { "ushort", nir_type_uint,  16 },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(words); i++) {
      size_t n = strlen(words[i].word);
      /* the whole word and not a prefix of it: "ushort" must not read as "uint" */
      if (strncmp(lt, words[i].word, n) ||
          (lt[n] != ',' && lt[n] != '>' && lt[n] != ' '))
         continue;
      slot->declared_type = words[i].type;
      slot->declared_element = words[i].word;
      slot->declared_bits = words[i].bits;
      return;
   }
}

/* The shape of every texture slot a kernel touches, off its own instructions.
 *
 * This is air_run's image_shapes() and texture_shapes() in one pass, and the reason
 * they read instructions rather than the Metal type name in the metadata is theirs:
 * air.read_texture_* and air.write_texture_* become nir_image_load and nir_image_store
 * while a read-only texture's read() becomes a txf (air_intrinsics.c), so whether a
 * slot wants a sampler view or an image view, and what element type it is read as, are
 * properties of the instruction the GPU will execute. air_run reads them to invent a
 * texture; here they are read to check the one the caller brought, which is the same
 * knowledge pointed the other way.
 *
 * Per slot and not per shader: BlitLumaKernel_Unorm reads a uint image and writes a
 * half one, so one answer for the kernel would be right for one of its two images and
 * quietly wrong for the other.
 *
 * `compare_sampler` is the one answer here that is about SAMPLER slots and not texture
 * slots, and is optional. It records which samplers a shadow texture instruction reads,
 * which is the question struct rwa_sampler exists to answer: Metal decides at the
 * sample call that a comparison happens, Gallium decides it in the sampler state, and
 * the two only agree if the comparison is switched on for exactly these slots. Read off
 * the instructions for the same reason everything else here is: a `constexpr sampler`
 * carrying compare_func::less is still a plain sampler to every sample() that reads it.
 */
static void
slot_shapes(nir_shader *cs, struct rwa_slot slots[RWA_MAX_TEXTURES],
            bool compare_sampler[RWA_MAX_TEXTURES])
{
   nir_foreach_function_impl(impl, cs) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            unsigned binding;
            nir_alu_type type;
            enum glsl_sampler_dim dim;
            bool is_array;

            bool is_tex = instr->type == nir_instr_type_tex;

            if (is_tex) {
               nir_tex_instr *t = nir_instr_as_tex(instr);
               binding = t->texture_index;
               type = t->dest_type;
               dim = t->sampler_dim;
               is_array = t->is_array;
               if (compare_sampler && t->is_shadow &&
                   t->sampler_index < RWA_MAX_TEXTURES)
                  compare_sampler[t->sampler_index] = true;
               if (t->is_shadow && binding < RWA_MAX_TEXTURES)
                  slots[binding].shadow = true;
            } else if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
               if (in->intrinsic == nir_intrinsic_image_load)
                  type = nir_intrinsic_dest_type(in);
               else if (in->intrinsic == nir_intrinsic_image_store)
                  type = nir_intrinsic_src_type(in);
               else
                  continue;
               /* a computed binding: there is nothing here to check a texture against,
                * and the slot stays unknown rather than wrongly shaped
                */
               if (!nir_src_is_const(in->src[0]))
                  continue;
               binding = nir_src_as_uint(in->src[0]);
               dim = nir_intrinsic_image_dim(in);
               is_array = nir_intrinsic_image_array(in);
            } else {
               continue;
            }

            if (binding >= RWA_MAX_TEXTURES)
               continue;   /* an index past the slots is refused by name in rwa_dispatch */
            if (!slots[binding].shape_known) {
               slots[binding].shape_known = true;
               slots[binding].dim = dim;
               slots[binding].is_array = is_array;
            }

            /* The element type is taken from a tex instruction and from nothing else.
             *
             * nir_tex_instr::dest_type is a real statement about the texture: a half
             * texture read through Metal's read() becomes a txf whose dest_type is
             * float16, and that is the type the slot holds. An image_load's dest_type
             * and an image_store's src_type are not: with format=none they mean "raw
             * bits, the bound image's format decides the conversion", so the front end
             * emits uint for both, and BlitKernel_Unorm -- whose dst is declared
             * texture2d<half, write> -- stores through src_type=uint. Reading that as a
             * claim about the texture refused 5 of AV1SW's 11 kernels when each was
             * bound the formats its own metadata asks for, measured with
             * air_metal_test: every one of the _Unorm kernels, whose destination is
             * half, and for binding a float format to what was taken for an integer
             * shader -- the opposite of what Apple declared.
             *
             * The shape (dim, array) is a different matter and is taken from either,
             * because an image intrinsic's image_dim does say which texture it is.
             */
            if (is_tex && !slots[binding].type_known) {
               slots[binding].type_known = true;
               slots[binding].type = nir_alu_type_get_base_type(type);
            }
         }
      }
   }
}

static void
lower_metal_buffers(nir_shader *nir, struct air_shader_info *info, struct rwa_device *device)
{
   if (device->software) return;
   nir_foreach_function_impl(impl, nir) {
      nir_builder builder = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *load = nir_instr_as_intrinsic(instr);
            if (load->intrinsic != nir_intrinsic_load_ubo) continue;
            builder.cursor = nir_before_instr(instr);
            nir_def *value = nir_load_ssbo(&builder, load->def.num_components, load->def.bit_size,
               load->src[0].ssa, load->src[1].ssa, .access = ACCESS_NON_WRITEABLE,
               .align_mul = nir_intrinsic_align_mul(load), .align_offset = nir_intrinsic_align_offset(load));
            nir_def_rewrite_uses(&load->def, value);
            nir_instr_remove(instr);
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   unsigned image_map[RWA_MAX_TEXTURES] = {0}, image_count = 0;
   for (unsigned i = 0; i < info->num_resources; i++) {
      if (info->resources[i].kind == AIR_RESOURCE_IMAGE)
         image_map[info->resources[i].index] = image_count++;
   }
   BITSET_ZERO(nir->info.images_used);
   nir->info.num_images = image_count;
   // Midgard attribute descriptors encode a mip as part of the image index.
   nir->info.image_mip_levels = 16;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *image = nir_instr_as_intrinsic(instr);
            if (image->intrinsic != nir_intrinsic_image_load &&
                image->intrinsic != nir_intrinsic_image_store &&
                image->intrinsic != nir_intrinsic_image_size &&
                image->intrinsic != nir_intrinsic_image_samples &&
                image->intrinsic != nir_intrinsic_image_levels) continue;
            unsigned binding = image_map[nir_src_as_uint(image->src[0])];
            nir_builder builder = nir_builder_at(nir_before_instr(instr));
            nir_src_rewrite(&image->src[0], nir_imm_int(&builder, binding));
            BITSET_SET(nir->info.images_used, binding);
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   for (unsigned i = 0; i < info->num_resources; i++) {
      struct air_resource *resource = &info->resources[i];
      if (resource->kind == AIR_RESOURCE_CONSTANT_BUFFER) resource->kind = AIR_RESOURCE_DEVICE_BUFFER;
      if (resource->kind == AIR_RESOURCE_DEVICE_BUFFER) nir->info.num_ssbos = MAX2(nir->info.num_ssbos, resource->index + 1);
   }
   nir->info.num_ubos = 0;
}

struct rwa_compute *
rwa_compute_create(struct rwa_device *device, const void *bitcode, size_t size,
                   const char *entry, struct rwa_compute_info *info,
                   char *why, size_t why_size)
{
   if (!bitcode || size < 4) {
      say(why, why_size, "%zu bytes is not a shader module", size);
      return NULL;
   }

   struct rwa_compute *compute = calloc(1, sizeof(*compute));
   if (!compute) {
      say(why, why_size, "out of memory compiling a shader");
      return NULL;
   }
   compute->device = device;
   compute->mem_ctx = ralloc_context(NULL);

   /* library_wrapper is false, unlike air_run --library: a wrapped air.visible function
    * is a shader made up to be measurable, not a pipeline anyone can dispatch. Metal
    * stitches those into a caller at pipeline time (air.stitching_info), which this
    * frontend does not implement, and a driver asked to make a compute pipeline out of
    * one should be told that rather than handed a wrapper.
    */
   const struct air_to_nir_options options = {
      .specialize_threadgroup_memory = true,
      .use_module_constants = true,
   };
   const char *error;
   compute->nir = air_to_nir(compute->mem_ctx, bitcode, size, entry, &options,
                             device->nir_options, &compute->info, &error);
   if (!compute->nir) {
      /* The sentence the translator wrote, which is the one that matters: it begins
       * with its own category (reader, stage, interface, instruction, intrinsic) and
       * names what it met. 135 of the corpus's 456 modules are refused with one of
       * these, and a driver should repeat it to the application rather than swallow it.
       */
      say(why, why_size, "%s", error ? error : "the module could not be translated");
      goto fail;
   }

   if (compute->info.stage != MESA_SHADER_COMPUTE) {
      /* Nothing reaches the first branch as of now: the translator refuses an
       * air.visible function itself, with "stage: air.visible, a library function (not
       * yet)", and never returns info for one. It is here because that refusal is the
       * frontend's own wording about its own limit, and the day the frontend translates
       * these without a wrapper this is the sentence a driver should get instead.
       */
      if (compute->info.stage == MESA_SHADER_NONE)
         say(why, why_size, "%s is an air.visible library function and not an entry "
                            "point, so it is not a compute pipeline: Metal stitches "
                            "these into a caller at pipeline time",
             compute->info.entry_point ? compute->info.entry_point : "the function");
      else
         /* the stage in words and not as its enumerator's name: this sentence ends up
          * in an NSError that an application shows a person
          */
         say(why, why_size, "%s is a %s shader, and this makes compute pipelines",
             compute->info.entry_point ? compute->info.entry_point : "the function",
             compute->info.stage >= MESA_SHADER_VERTEX &&
             compute->info.stage < MESA_SHADER_STAGES
                ? _mesa_shader_stage_to_string(compute->info.stage) : "non-compute");
      goto fail;
   }

   for (unsigned i = 0; i < compute->info.num_resources; i++) {
      const struct air_resource *r = &compute->info.resources[i];
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER:
         compute->caps.buffers = MAX2(compute->caps.buffers, r->index + 1);
         break;
      case AIR_RESOURCE_THREADGROUP_BUFFER:
         break;
      case AIR_RESOURCE_TEXTURE:
         compute->caps.textures = MAX2(compute->caps.textures, r->index + 1);
         /* and which slot it is, so that a dispatch can bind a sampler view here and
          * an image view at the next index: Metal gives a sampled texture and a
          * written one the same [[texture(n)]] index space, and a driver told only
          * "textures: 2" cannot tell which of the two it has.
          */
         if (r->index < RWA_MAX_TEXTURES) {
            compute->slots[r->index].sampled = true;
            compute->slots[r->index].read |= r->read;
            compute->slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &compute->slots[r->index]);
         }
         break;
      case AIR_RESOURCE_IMAGE:
         /* A texture the kernel writes. Metal gives it a [[texture(n)]] index like any
          * other, so it counts in the same total a driver has to fill; what differs is
          * that Gallium wants it as an image view and not a sampler view
          * (air_to_nir.c), which is why the two are counted apart as well.
          */
         compute->caps.textures = MAX2(compute->caps.textures, r->index + 1);
         if (r->index < RWA_MAX_TEXTURES) {
            compute->slots[r->index].stored = true;
            compute->slots[r->index].read |= r->read;
            compute->slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &compute->slots[r->index]);
         }
         break;
      case AIR_RESOURCE_SAMPLER:
         /* Only the ones the API has to bind. A `constexpr sampler` the shader declares
          * itself is already decoded (air_resource.sampler) and is nothing for a driver
          * to create; counting it here would tell the driver to bind a slot it must
          * leave alone.
          */
         if (!r->inline_sampler)
            compute->caps.samplers = MAX2(compute->caps.samplers, r->index + 1);
         break;
      }
   }

   slot_shapes(compute->nir, compute->slots, compute->compare_sampler);

   compute->caps.static_shared_bytes = compute->info.threadgroup_bytes;
   if (compute->caps.static_shared_bytes > device->limits.threadgroup_memory) {
      say(why, why_size, "shader threadgroup memory exceeds the GPU limit");
      goto fail;
   }
   compute->caps.max_threads_per_group = device->max_threads_per_group;
   compute->caps.thread_execution_width = device->thread_execution_width;
   /* And which of those buffer indices are sets rather than arguments, so that a driver
    * knows which of its bound buffers to pass as rwa_dispatch_buffers' array.
    */
   if (argbuf_mask_of(&compute->info,
                      compute->info.entry_point ? compute->info.entry_point
                                                : "the function",
                      &compute->caps.argbuf_mask, why, why_size) != 0)
      goto fail;

   lower_metal_buffers(compute->nir, &compute->info, device);
   if (info)
      *info = compute->caps;
   return compute;

fail:
   ralloc_free(compute->mem_ctx);
   free(compute);
   return NULL;
}

static void
delete_compute_state(struct rwa_device *device, void *cso)
{
   device->pipe->bind_compute_state(device->pipe, NULL);
   device->pipe->delete_compute_state(device->pipe, cso);
}

void
rwa_compute_destroy(struct rwa_compute *compute)
{
   if (!compute)
      return;
   if (compute->cso)
      delete_compute_state(compute->device, compute->cso);
   /* and the states built for the samplers the shader declared itself. Nothing is
    * unbound first, for the reason rwa_sampler_destroy gives: a dispatch leaves
    * nothing of its own bound.
    */
   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++)
      if (compute->own_sampler[i]) {
         unbind_tex_state(compute->device, compute->own_sampler[i]);
         compute->device->pipe->delete_sampler_state(compute->device->pipe,
                                                     compute->own_sampler[i]);
      }
   ralloc_free(compute->mem_ctx);
   free(compute);
}

static void *
compute_state_for(struct rwa_compute *compute, const unsigned block[3],
                  const unsigned shared_offsets[31], unsigned shared_bytes,
                  char *why, size_t why_size)
{
   struct rwa_device *device = compute->device;

   if (compute->cso && compute->cso_block[0] == block[0] &&
       compute->cso_block[1] == block[1] && compute->cso_block[2] == block[2] &&
       compute->cso_shared_bytes == shared_bytes &&
       memcmp(compute->cso_shared_offsets, shared_offsets, sizeof(compute->cso_shared_offsets)) == 0)
      return compute->cso;

   if (compute->cso) {
      delete_compute_state(device, compute->cso);
      compute->cso = NULL;
   }

   nir_shader *cs = nir_shader_clone(NULL, compute->nir);
   if (!cs) {
      say(why, why_size, "out of memory compiling the shader");
      return NULL;
   }
   cs->info.workgroup_size[0] = block[0];
   cs->info.workgroup_size[1] = block[1];
   cs->info.workgroup_size[2] = block[2];
   cs->info.workgroup_size_variable = false;

   nir_function_impl *impl = nir_shader_get_entrypoint(cs);
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic) continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic != nir_intrinsic_load_uniform) continue;
         nir_builder builder = nir_builder_at(nir_before_instr(instr));
         nir_def *base = nir_imm_int(&builder, shared_offsets[nir_intrinsic_base(intr) / 4]);
         nir_def_rewrite_uses(&intr->def, base);
         nir_instr_remove(instr);
      }
   }
   nir_metadata_preserve(impl, nir_metadata_none);
   cs->info.shared_size = shared_bytes;
   finalize_for_gallium(cs, device);

   void *cso = device->pipe->create_compute_state(device->pipe,
      &(struct pipe_compute_state){
         .ir_type = PIPE_SHADER_IR_NIR, .prog = cs,
         .static_shared_mem = cs->info.shared_size });
   if (!cso) {
      /* The clone is not freed here: a driver that refused it may or may not have taken
       * it already, and neither of the two drivers in this build can reach this at all
       * (both return a state object and report a bad shader later, at launch).
       */
      say(why, why_size, "%s would not make a compute pipeline of %s",
          device->screen->get_name(device->screen),
          compute->info.entry_point ? compute->info.entry_point : "the shader");
      return NULL;
   }

   if (device->pipe->get_compute_state_info) {
      struct pipe_compute_state_object_info si = { 0 };
      device->pipe->get_compute_state_info(device->pipe, cso, &si);
      unsigned threads = block[0] * block[1] * block[2];
      if (si.max_threads && threads > si.max_threads) {
         say(why, why_size, "this dispatch asks for %u threads in a threadgroup and the "
                            "compiled shader takes at most %u: it uses too many "
                            "registers for a group that large", threads, si.max_threads);
         delete_compute_state(device, cso);
         return NULL;
      }
   }

   compute->cso = cso;
   memcpy(compute->cso_shared_offsets, shared_offsets, sizeof(compute->cso_shared_offsets));
   compute->cso_shared_bytes = shared_bytes;
   compute->cso_block[0] = block[0];
   compute->cso_block[1] = block[1];
   compute->cso_block[2] = block[2];
   return cso;
}

static int
finish_or_say_why(struct rwa_device *device, bool required, const char *what,
                  char *why, size_t why_size)
{
   struct pipe_fence_handle *fence = NULL;
   device->pipe->flush(device->pipe, &fence, 0);
   if (!fence) {
      if (!required)
         return 0;
      say(why, why_size, "the GPU driver gave no fence for the %s, so nothing can tell "
                         "whether it finished; a dispatch nobody waited for is not a "
                         "result", what);
      return -1;
   }

   bool done = device->screen->fence_finish(device->screen, NULL, fence,
                                            RWA_FENCE_TIMEOUT_NS);
   device->screen->fence_reference(device->screen, &fence, NULL);
   if (!done) {
      say(why, why_size, "the GPU did not finish the %s within two seconds. Anything in "
                         "the buffers is what was put there, not what the shader "
                         "computed. The likeliest reason is the shader's input: a "
                         "kernel whose buffers carry counts, indices or sentinels, "
                         "given values it was never written for, loops on a condition "
                         "that never comes -- both kernels measured this way turned out "
                         "to be exactly that (docs/air.md section 5). And one timeout "
                         "wedges this GPU for the rest of the boot, so every later "
                         "dispatch in it is vacuous too", what);
      return -1;
   }
   return 0;
}

static const char *
shader_texture_name(enum glsl_sampler_dim dim, bool is_array)
{
   switch (dim) {
   case GLSL_SAMPLER_DIM_1D:   return is_array ? "texture1d_array" : "texture1d";
   case GLSL_SAMPLER_DIM_2D:   return is_array ? "texture2d_array" : "texture2d";
   case GLSL_SAMPLER_DIM_3D:   return "texture3d";
   case GLSL_SAMPLER_DIM_CUBE: return is_array ? "texturecube_array" : "texturecube";
   case GLSL_SAMPLER_DIM_MS:   return is_array ? "texture2d_ms_array" : "texture2d_ms";
   case GLSL_SAMPLER_DIM_BUF:  return "texture_buffer";
   default:                    return "a texture of a kind with no Metal name";
   }
}

static const char *
base_type_name(nir_alu_type type)
{
   switch (type) {
   case nir_type_int:   return "int";
   case nir_type_uint:  return "uint";
   case nir_type_float: return "float";
   default:             return "a type with no Metal name";
   }
}

/* The slot's kind as MTLTextureType, which is the number rwa_texture_shape.type takes.
 *
 * One table, read by the two callers that must agree: texture_fits, which refuses a
 * bound texture whose type is not this number, and rwa_module_textures, which reports
 * this number so a caller can ask for a texture that fits. The mismatch the sweep in
 * userland/src/metal_drv_test.m measured came from a caller having no way to ask; two
 * tables pointing opposite ways would have been the next way to get it wrong.
 *
 * False when the dimension has no Metal spelling at all -- a kind no AIR module can
 * declare, which is refused by name rather than compared against.
 */
static bool
metal_texture_type(enum glsl_sampler_dim dim, bool is_array, unsigned *out)
{
   switch (dim) {
   case GLSL_SAMPLER_DIM_1D:
      *out = is_array ? RWA_TYPE_1D_ARRAY : RWA_TYPE_1D;
      return true;
   case GLSL_SAMPLER_DIM_2D:
      *out = is_array ? RWA_TYPE_2D_ARRAY : RWA_TYPE_2D;
      return true;
   case GLSL_SAMPLER_DIM_3D:
      *out = RWA_TYPE_3D;
      return true;
   case GLSL_SAMPLER_DIM_CUBE:
      *out = is_array ? RWA_TYPE_CUBE_ARRAY : RWA_TYPE_CUBE;
      return true;
   case GLSL_SAMPLER_DIM_MS:
      *out = is_array ? RWA_TYPE_2D_MULTISAMPLE_ARRAY : RWA_TYPE_2D_MULTISAMPLE;
      return true;
   case GLSL_SAMPLER_DIM_BUF:
      *out = RWA_TYPE_TEXTURE_BUFFER;
      return true;
   default:
      return false;
   }
}

/*
 * What element type the shader asks of a slot, and in whose words -- Apple's declaration
 * first, the translated instructions only where there is none.
 *
 * That order is the whole of the element check, and it is here rather than inline in it
 * because rwa_module_textures has to report the same answer the check will judge by: a
 * query that preferred the NIR would tell a caller to bind a format the check then
 * refuses. An image_store's src_type is a transport type -- "raw bits, the bound format
 * decides" -- so judging by it refuses every float or normalised image the corpus writes
 * (slot_shapes says what that cost); a txf's dest_type is a real statement and is the
 * fallback for a slot whose metadata carries no type name.
 *
 * False when neither exists, and that is the right way round: this exists to catch a
 * caller binding an integer texture where the shader reads floats, and a slot nothing
 * describes is a slot there are no grounds to refuse. `bits` may be NULL, and is 0 for
 * the NIR fallback, which carries the class and not the width.
 */
static bool
slot_element(const struct rwa_slot *s, nir_alu_type *type, const char **word,
             unsigned *bits)
{
   if (s->declared_element) {
      *type = s->declared_type;
      *word = s->declared_element;
      if (bits)
         *bits = s->declared_bits;
      return true;
   }
   if (s->type_known) {
      *type = s->type;
      *word = base_type_name(s->type);
      if (bits)
         *bits = 0;
      return true;
   }
   return false;
}

static bool
texture_fits(const struct rwa_texture *t, const struct rwa_slot *s, const char *name,
             unsigned index, char *why, size_t why_size)
{
   if (!s->shape_known)
      return true;   /* a computed binding: nothing was declared to compare against */

   if (s->shadow && !format_is_depth_stencil(texture_format(t))) {
      say(why, why_size, "%s samples texture %u with a comparison and the texture bound "
                         "there is %s, which is a colour format: Metal declares "
                         "sample_compare on depth2d alone, and this GPU answers a "
                         "comparison of a colour texture with the texel instead of 0 or 1",
          name, index, t->format_name);
      return false;
   }

   /* Compared as MTLTextureType numbers, in the one direction metal_texture_type goes:
    * the bound texture's type is already Metal's own, so mapping the DECLARATION to
    * Metal rather than the binding to Gallium leaves one table instead of two, and that
    * table is the one rwa_module_textures reports from.
    */
   unsigned declared;
   if (!metal_texture_type(s->dim, s->is_array, &declared)) {
      say(why, why_size, "%s declares texture %u as %s, which has no MTLTextureType, so "
                         "there is no texture a caller could bind there", name, index,
          shader_texture_name(s->dim, s->is_array));
      return false;
   }
   if (declared != t->shape.type) {
      say(why, why_size, "%s declares texture %u as a %s and the texture bound there is a "
                         "%s", name, index, shader_texture_name(s->dim, s->is_array),
          texture_type_name(t->shape.type));
      return false;
   }

   /* The element type, which Metal writes into the shader's own type and the API into
    * the pixel format. Integer formats are exactly the ones a shader must read as
    * integers: the bits of a float read as a uint, or a uint fed through a format's
    * conversion, both come back as numbers. Which declaration counts, and why, is
    * slot_element's -- shared with the query so that what a caller is told to bind and
    * what it is refused for cannot be two different things.
    */
   nir_alu_type want = util_format_is_pure_uint(texture_format(t)) ? nir_type_uint
                     : util_format_is_pure_sint(texture_format(t)) ? nir_type_int
                                                                : nir_type_float;
   nir_alu_type have;
   const char *have_word;
   if (!slot_element(s, &have, &have_word, NULL))
      return true;
   if (want != have) {
      say(why, why_size, "%s reads texture %u as a %s<%s> and %s is %s format", name, index,
          shader_texture_name(s->dim, s->is_array), have_word, t->format_name,
          want == nir_type_float ? "a floating-point or normalised"
                                 : want == nir_type_uint ? "an unsigned integer"
                                                         : "a signed integer");
      return false;
   }
   return true;
}

/* The state for a texture slot no sampler reaches: nearest, clamped, in pixels.
 *
 * It is not a guess about what the shader wanted -- a slot gets this only when the
 * shader declared no sampler for it at all, which means every fetch from it is a Metal
 * read(), a txf that carries its own integer coordinate and ignores the sampler
 * entirely. What needs the state to exist is softpipe: set_shader_sampler() hands the
 * executor samplers[unit] for every unit the shader touches (sp_state_derived.c) and
 * the texture code dereferences it, so a NULL in a used slot is a crash and not a
 * default. These are also the values air_run binds in its compute path, so a number
 * measured here and a number measured there are comparable.
 */
static void *
default_sampler(struct rwa_device *device)
{
   if (!device->default_sampler) {
      device->default_sampler = device->pipe->create_sampler_state(device->pipe,
         &(struct pipe_sampler_state){
            .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
            .unnormalized_coords = true });
   }
   return device->default_sampler;
}

/*
 * Which Metal buffer indices a module declares ARGUMENT BUFFERS at, one bit each, and a
 * refusal when one is past the 32 a mask holds.
 *
 * A driver needs this for the reason it needs the vertex stream mask: Metal has one
 * buffer table per stage, an index in it is a stream, a buffer argument or a set, and
 * only the shader and the vertex descriptor together say which. Thirty-two is not a
 * narrowing in practice -- every module of both corpora carries
 * `air.max_device_buffers i32 31`, which is Metal's own limit on this device -- but a
 * set past it has to be named rather than dropped out of a mask, because an index
 * missing from this mask is an index a driver would hand over as a plain buffer.
 */
static int
argbuf_mask_of(const struct air_shader_info *info, const char *name, unsigned *mask,
               char *why, size_t why_size)
{
   *mask = 0;
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];

      if (r->argbuf_set == ~0u)
         continue;
      if (r->argbuf_set >= 32) {
         say(why, why_size, "%s declares an argument buffer at Metal buffer index %u, and "
                            "this contract reports the first 32 indices", name,
             r->argbuf_set);
         return -1;
      }
      *mask |= 1u << r->argbuf_set;
   }
   return 0;
}

static int
check_bindings(const struct air_shader_info *info, const struct rwa_slot *slots,
               const struct rwa_bindings *bindings,
               const struct rwa_buffer_bind *table, unsigned table_count,
               const char *name, char *why, size_t why_size)
{
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];

      /*
       * A MEMBER OF AN ARGUMENT BUFFER comes from the encoder's record and not from the
       * caller's arrays, and everything below this point is the same for both: the
       * member's own `index` is the Gallium slot either way, and what is checked about a
       * texture or a buffer does not depend on how the application named it.
       *
       * argbuf_member is where this feature's refusals live, the unencoded buffer among
       * them. A member resolved here is a resource of this device that exists.
       */
      struct rwa_buffer *mbuffer = NULL;
      struct rwa_texture *mtexture = NULL;
      size_t moffset = 0;
      bool member = r->argbuf_set != ~0u;

      if (member && argbuf_member(r, table, table_count, name, &mbuffer, &moffset,
                                  &mtexture, NULL, why, why_size) != 0)
         return -1;

      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER: {
         struct rwa_buffer *b = mbuffer;

         if (!member) {
            if (r->index >= bindings->buffer_count || !bindings->buffers[r->index]) {
               say(why, why_size, "%s reads buffer %u and %u buffer%s bound", name,
                   r->index, bindings->buffer_count,
                   bindings->buffer_count == 1 ? " was" : "s were");
               return -1;
            }
            b = bindings->buffers[r->index];
            char what[96];

            if (direct_buffer_offset(r, bindings, table, table_count, name, &moffset, why,
                                     why_size) != 0)
               return -1;
            snprintf(what, sizeof(what), "buffer %u of %s", r->index, name);
            if (buffer_offset_ok(b->device, r, b, moffset, name, what, why, why_size) != 0)
               return -1;
         }
         /* `r->size` is air.buffer_size, which a member never carries: the frontend
          * adds a member's resource with a size of zero because the nested descriptor
          * has no such key (air_to_nir.c's allocate_argbuf_indices). Where it IS
          * carried, what the shader can read has to be there AFTER the offset: a
          * buffer bound 1164 bytes in is 1164 bytes shorter for the shader than it is
          * for the application.
          */
         if (r->size && b->size - MIN2(b->size, moffset) < r->size) {
            say(why, why_size, "buffer %u is %zu bytes%s and %s declares it as %u",
                r->index, b->size - MIN2(b->size, moffset),
                moffset ? " after the offset it is bound at" : "", name, r->size);
            return -1;
         }
         if (r->kind == AIR_RESOURCE_DEVICE_BUFFER && r->write && b->read_only) {
            say(why, why_size, "%s writes buffer %u backed by read-only client memory",
                name, r->index);
            return -1;
         }
         break;
      }

      case AIR_RESOURCE_TEXTURE:
      case AIR_RESOURCE_IMAGE: {
         bool stored = r->kind == AIR_RESOURCE_IMAGE;
         if (r->index >= RWA_MAX_TEXTURES) {
            say(why, why_size, "%s binds a texture at index %u, past the %u slots this "
                               "library fills", name, r->index, RWA_MAX_TEXTURES);
            return -1;
         }
         if (!member && (r->index >= bindings->texture_count ||
                         !bindings->textures[r->index])) {
            say(why, why_size, "%s %s texture %u and %u texture%s bound", name,
                stored ? "writes" : "reads", r->index, bindings->texture_count,
                bindings->texture_count == 1 ? " was" : "s were");
            return -1;
         }
         const struct rwa_texture *t = member ? mtexture : bindings->textures[r->index];
         /* MTLTextureUsage, honoured rather than noted: Metal refuses to bind a
          * texture to a shader that writes it unless the application asked for
          * ShaderWrite, and a texture allocated without it may not even be laid out so
          * that a store can reach it.
          */
         if (stored && !t->shader_write) {
            say(why, why_size, "%s writes texture %u and that texture was made without "
                               "MTLTextureUsageShaderWrite", name, r->index);
            return -1;
         }
         if (stored && t->read_only_memory) {
            say(why, why_size, "%s writes texture %u backed by read-only client memory",
                name, r->index);
            return -1;
         }
         if (!stored && !t->shader_read) {
            say(why, why_size, "%s samples texture %u and that texture was made without "
                               "MTLTextureUsageShaderRead", name, r->index);
            return -1;
         }
         if (!texture_fits(t, &slots[r->index], name, r->index, why, why_size))
            return -1;
         break;
      }

      case AIR_RESOURCE_SAMPLER:
         if (r->index >= RWA_MAX_TEXTURES) {
            say(why, why_size, "%s binds a sampler at index %u, past the %u slots this "
                               "library fills", name, r->index, RWA_MAX_TEXTURES);
            return -1;
         }
         /* A `constexpr sampler` the shader declares is nothing for the caller to bind
          * -- rwa_compute_info does not count it -- so this library builds it, below.
          */
         if (r->inline_sampler)
            break;
         /* A member's sampler was resolved above, and there is nothing further to check
          * about a sampler state: it is a created object of this device or the encoding
          * was refused.
          */
         if (member)
            break;
         if (r->index >= bindings->sampler_count || !bindings->samplers[r->index]) {
            say(why, why_size, "%s takes sampler %u from the API and %u sampler%s bound",
                name, r->index, bindings->sampler_count,
                bindings->sampler_count == 1 ? " was" : "s were");
            return -1;
         }
         break;

      case AIR_RESOURCE_THREADGROUP_BUFFER:
         break;   /* a dispatch refuses one before it reaches here; no draw stage has it */
      }
   }
   return 0;
}

struct rwa_bound {
   unsigned num_ssbo, num_views, num_images, num_samplers;
   unsigned xr_write_count;
   struct rwa_texture *xr_writes[RWA_MAX_TEXTURES];
};

/*
 * Bind one stage's resources, each as the kind its own instructions ask for, and record
 * what was bound. This is air_run's compute binding with the shader stage lifted out of
 * it, so the dispatch and a draw's fragment stage share it rather than keep two copies
 * that drift: a Metal [[buffer(n)]]/[[texture(n)]]/[[sampler(n)]] index means the same
 * thing in a kernel and in a fragment shader, and only the pipe_shader_type differs.
 *
 * `own_sampler` is the pipeline's cache of the samplers the shader declares for itself,
 * built once and kept; the caller passes the array that belongs to this stage.
 * `compare_sampler` is slot_shapes' answer for the same stage: which sampler slots a
 * shadow texture instruction reads, which is what decides, per slot, which of a
 * sampler's two state objects is bound.
 */
static int
bind_stage(struct rwa_device *device, enum pipe_shader_type stage,
           const struct air_shader_info *info, void **own_sampler,
           const bool *compare_sampler,
           const struct rwa_bindings *bindings, const struct rwa_buffer_bind *table,
           unsigned table_count, const char *name, struct rwa_bound *bound, char *why,
           size_t why_size)
{
   struct pipe_context *pipe = device->pipe;

   /* Each buffer bound as whatever the shader declared the index to be. Metal has one
    * [[buffer(n)]] index space and Gallium has two, so a `constant` parameter is a UBO
    * at n and a `device` one is an SSBO at n, and binding a constant buffer as an SSBO
    * would leave the shader reading an unbound slot.
    */
   struct pipe_shader_buffer sb[PIPE_MAX_SHADER_BUFFERS] = { 0 };
   unsigned num_ssbo = 0, writable = 0;
   uint32_t cb_deltas[16] = { 0 };     /* add_cb_deltas: per buffer index, read by the shader from slot cb_delta_ubo - 1 */

   /* and each texture as the kind of view its own instructions ask for. A read-only
    * texture stays a texture: Metal's read() on one becomes a txf, a texture fetch, so
    * it needs a sampler view even inside a compute shader, while a written one wants
    * an image view (air_to_nir.c, air_run.c's texture_shapes). BlitKernel_Unorm has
    * one of each, and binding only the image left its fetch reading nothing.
    */
   struct pipe_sampler_view *views[RWA_MAX_TEXTURES] = { 0 };
   struct pipe_image_view images[RWA_MAX_TEXTURES] = { 0 };
   void *samplers[RWA_MAX_TEXTURES] = { 0 };
   unsigned num_views = 0, num_images = 0, num_samplers = 0;

   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      struct rwa_buffer *b = NULL;
      struct rwa_texture *t = NULL;
      struct rwa_sampler *sm = NULL;
      size_t boffset = 0;

      /* A member of an argument buffer comes from the encoder's record; everything
       * below binds it exactly as a direct argument, at the index the frontend gave it.
       * check_bindings has already resolved every member once and refused what could
       * not be -- this cannot fail where that succeeded, and it is asked again rather
       * than carried between the two because a lookup is cheaper than a table that
       * could disagree with itself.
       */
      if (r->argbuf_set != ~0u) {
         if (argbuf_member(r, table, table_count, name, &b, &boffset, &t, &sm, why,
                           why_size) != 0)
            return -1;
      } else {
         switch (r->kind) {
         case AIR_RESOURCE_DEVICE_BUFFER:
         case AIR_RESOURCE_CONSTANT_BUFFER:
            b = bindings->buffers[r->index];
            /* and Metal's own offset on it, which check_bindings has already judged */
            if (direct_buffer_offset(r, bindings, table, table_count, name, &boffset, why,
                                     why_size) != 0)
               return -1;
            break;
         case AIR_RESOURCE_TEXTURE:
         case AIR_RESOURCE_IMAGE:
            t = bindings->textures[r->index];
            break;
         case AIR_RESOURCE_SAMPLER:
            if (!r->inline_sampler)
               sm = bindings->samplers[r->index];
            break;
         default:
            break;
         }
      }

      switch (r->kind) {
      case AIR_RESOURCE_DEVICE_BUFFER:
         if (r->index >= ARRAY_SIZE(sb)) {
            say(why, why_size, "%s binds a buffer at index %u, past the %u Gallium has "
                               "slots for", name, r->index, (unsigned)ARRAY_SIZE(sb));
            return -1;
         }
         sb[r->index].buffer = b->res;
         /* Metal's own `offset:`, for a member of a set and for a buffer argument
          * alike, and an offset this GPU cannot fetch from has already been refused by
          * name (buffer_offset_ok: a `device` buffer may be written, so the upload that
          * serves a `constant` one would lose the writes). The SIZE is what is left of
          * the buffer after the offset, so a shader reading past its own block reads
          * past its binding rather than into the next one.
          */
         sb[r->index].buffer_offset = (unsigned)(b->resource_offset + boffset);
         sb[r->index].buffer_size = b->size - MIN2(b->size, boffset);
         num_ssbo = MAX2(num_ssbo, r->index + 1);
         if (r->write)
            writable |= 1u << r->index;
         break;

      case AIR_RESOURCE_CONSTANT_BUFFER: {
         if (r->index >= PIPE_MAX_CONSTANT_BUFFERS) {
            say(why, why_size, "%s binds a constant buffer at index %u, past the %u "
                               "Gallium has slots for", name, r->index,
                (unsigned)PIPE_MAX_CONSTANT_BUFFERS);
            return -1;
         }
         size_t left = b->size - MIN2(b->size, boffset);

         struct pipe_constant_buffer cb = {
            .buffer_offset = (unsigned)(b->resource_offset + boffset),
            .buffer_size = (unsigned)left,
         };
         if ((b->resource_offset + boffset) % device->ubo_offset_align == 0) {
            cb.buffer = b->res;
         } else if (info->cb_delta_ubo && r->index < 16 && (info->cb_delta_mask & (1u << r->index))) {
            /* Chlorophyll: bound in place at the aligned offset below; the shader adds the rest (add_cb_deltas). */
            size_t aligned = b->resource_offset + boffset -
                             (b->resource_offset + boffset) % device->ubo_offset_align;
            cb.buffer = b->res;
            cb.buffer_offset = (unsigned)aligned;
            cb.buffer_size = (unsigned)(left + (b->resource_offset + boffset - aligned));
            cb_deltas[r->index] = (uint32_t)(b->resource_offset + boffset - aligned);
         } else {
            size_t want = r->size && r->size <= left ? r->size : left;
            if (!r->size) {
               static size_t cap;
               if (!cap) cap = getenv("RWA_UNSIZED_CB") ? (size_t)strtoul(getenv("RWA_UNSIZED_CB"), NULL, 0) : 4096;
               if (want > cap) want = cap;
            }

            cb.user_buffer = (const char *)b->map + boffset;
            cb.buffer_offset = 0;
            cb.buffer_size = (unsigned)want;
         }
         pipe->set_constant_buffer(pipe, stage, r->index, false, &cb);
         break;
      }

      case AIR_RESOURCE_TEXTURE:
         if (xr_prepare(t, why, why_size)) return -1;
         if (t->pvrtc_bits)
            for (unsigned level = 0; level < t->shape.mip_levels; level++)
               for (unsigned layer = 0; layer < t->layers; layer++)
                  if (pvrtc_decode_level(t, level, layer, why, why_size)) return -1;
         /* The view is made once and kept with the texture: a device has one context,
          * so a view of this texture is a view for every pipeline that will sample it.
          */
         if (!t->view) {
            struct pipe_sampler_view tmpl = { 0 };
            u_sampler_view_default_template(&tmpl, t->res, texture_format(t));
            static const enum pipe_texture_target targets[] = {PIPE_TEXTURE_1D, PIPE_TEXTURE_1D_ARRAY,
               PIPE_TEXTURE_2D, PIPE_TEXTURE_2D_ARRAY, PIPE_TEXTURE_2D, PIPE_TEXTURE_CUBE,
               PIPE_TEXTURE_CUBE_ARRAY, PIPE_TEXTURE_3D, PIPE_TEXTURE_2D_ARRAY, PIPE_BUFFER};
            tmpl.target = targets[t->shape.type];
            tmpl.u.tex.first_level = t->first_level;
            tmpl.u.tex.last_level = t->first_level + t->shape.mip_levels - 1;
            tmpl.u.tex.first_layer = t->first_layer;
            tmpl.u.tex.last_layer = t->first_layer + t->layers - 1;
            t->view = pipe->create_sampler_view(pipe, t->res, &tmpl);
            if (!t->view) {
               say(why, why_size, "%s would not make a sampler view of the %s bound at "
                                  "texture %u", rwa_device_name(device), t->format_name,
                   r->index);
               return -1;
            }
         }
         views[r->index] = t->view;
         num_views = MAX2(num_views, r->index + 1);
         break;

      case AIR_RESOURCE_IMAGE: {
         if (xr_prepare(t, why, why_size)) return -1;
         if (r->write && t->xr) {
            xr_written(t);
            bound->xr_writes[bound->xr_write_count++] = t;
         }
         unsigned image_index = device->software ? r->index : num_images;
         images[image_index] = (struct pipe_image_view){
            .resource = t->res,
            .format = texture_format(t),
            .access = (r->read ? PIPE_IMAGE_ACCESS_READ : 0) |
                      (r->write ? PIPE_IMAGE_ACCESS_WRITE : 0),
            .shader_access = (r->read ? PIPE_IMAGE_ACCESS_READ : 0) |
                             (r->write ? PIPE_IMAGE_ACCESS_WRITE : 0),
            .u.tex.level = t->first_level,
            .u.tex.last_level = t->first_level + t->shape.mip_levels - 1,
            .u.tex.first_layer = t->first_layer,
            .u.tex.last_layer = t->first_layer + (t->shape.type == RWA_TYPE_3D ? t->shape.depth : t->layers) - 1,
         };
         num_images = MAX2(num_images, image_index + 1);
         break;
      }

      case AIR_RESOURCE_SAMPLER:
         if (r->inline_sampler) {

            bool compares = compare_sampler && compare_sampler[r->index];
            if (!own_sampler[r->index]) {
               struct rwa_sampler_state as_metal;
               struct pipe_sampler_state st;
               if (!sampler_state_from_air(&r->sampler, r->index, &as_metal, why, why_size) ||
                   !sampler_state_from_metal(&as_metal, &st, why, why_size))
                  return -1;
               /* One state object and not two, unlike an API sampler: this word
                * belongs to this shader, so whether a shadow instruction reads it is
                * already known and the other object would never be bound.
                */
               if (compares) {
                  /* `none` is the one value of the word that has no
                   * MTLCompareFunction, and it reached as_metal as Never --
                   * MTLSamplerDescriptor's default, which is right for the plain
                   * sample that is all either can do. A comparison is where they part
                   * company: AGX keeps its NONE and its NEVER apart, and what it does
                   * differently is not readable from here, so a shadow instruction
                   * through such a sampler is refused rather than compared with a
                   * function Apple spells differently (sampler_state_from_air).
                   */
                  if (r->sampler.compare_func == 0) {
                     say(why, why_size, "%s samples sampler %u with a comparison and its "
                                        "own word says compare_func::none, which is not "
                                        "one of MTLCompareFunction's eight: a sampler "
                                        "that was not made to compare", name, r->index);
                     return -1;
                  }
                  st.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
               }
               own_sampler[r->index] = pipe->create_sampler_state(pipe, &st);
               if (!own_sampler[r->index]) {
                  say(why, why_size, "%s would not make the sampler %s declares at index %u",
                      rwa_device_name(device), name, r->index);
                  return -1;
               }
            }
            samplers[r->index] = own_sampler[r->index];
         } else {
            /* Metal's sampler, and the instruction's choice of which of its two state
             * objects: struct rwa_sampler.
             */
            samplers[r->index] = (compare_sampler && compare_sampler[r->index])
                                    ? sm->cso_compare : sm->cso;
         }
         num_samplers = MAX2(num_samplers, r->index + 1);
         break;

      case AIR_RESOURCE_THREADGROUP_BUFFER:
         break;
      }
   }

   /* softpipe: one unit for a texture and its sampler (see lower_tex_unit_cb): the sampler a texture is sampled with goes at the texture's index */
   if (device->software) {
      void *orig[RWA_MAX_TEXTURES];
      memcpy(orig, samplers, sizeof(orig));
      for (unsigned t = 0; t < num_views; t++) {
         if (!views[t] || !info->tex_sampler_init[t])
            continue;
         int sidx = info->tex_sampler[t];
         if (sidx >= 0 && sidx < RWA_MAX_TEXTURES && orig[sidx]) {
            samplers[t] = orig[sidx];
            num_samplers = MAX2(num_samplers, t + 1);
         }
      }
   }

   /* A sampler in every slot a sampler view went into, whether a sampler was declared
    * for it or not: see default_sampler() -- softpipe dereferences the state of every
    * unit the shader touches, so a slot left empty is a crash rather than a default.
    */
   for (unsigned i = 0; i < num_views; i++) {
      if (!views[i] || samplers[i])
         continue;
      samplers[i] = default_sampler(device);
      if (!samplers[i]) {
         say(why, why_size, "%s would not make a sampler at all", rwa_device_name(device));
         return -1;
      }
      num_samplers = MAX2(num_samplers, i + 1);
   }

   if (info->cb_delta_ubo) {
      struct pipe_constant_buffer dcb = { .user_buffer = cb_deltas, .buffer_size = sizeof(cb_deltas) };
      pipe->set_constant_buffer(pipe, stage, info->cb_delta_ubo - 1, false, &dcb);
   }
   if (num_ssbo)
      pipe->set_shader_buffers(pipe, stage, 0, num_ssbo, sb, writable);
   if (num_views || device->n_bound_views[stage]) {
      unsigned had = device->n_bound_views[stage];
      if (num_views != had || memcmp(views, device->bound_views[stage], num_views * sizeof(views[0]))) {
         pipe->set_sampler_views(pipe, stage, 0, num_views, had > num_views ? had - num_views : 0, false, views);
         memset(device->bound_views[stage], 0, sizeof(device->bound_views[stage]));
         memcpy(device->bound_views[stage], views, num_views * sizeof(views[0]));
         device->n_bound_views[stage] = num_views;
      }
   }
   if (num_images)
      pipe->set_shader_images(pipe, stage, 0, num_images, 0, images);
   if (num_samplers || device->n_bound_samplers[stage]) {
      unsigned had = device->n_bound_samplers[stage];
      if (num_samplers != had || memcmp(samplers, device->bound_samplers[stage], num_samplers * sizeof(samplers[0]))) {
         void *all[RWA_MAX_TEXTURES] = { 0 };
         memcpy(all, samplers, num_samplers * sizeof(samplers[0]));
         pipe->bind_sampler_states(pipe, stage, 0, MAX2(num_samplers, had), all);
         memset(device->bound_samplers[stage], 0, sizeof(device->bound_samplers[stage]));
         memcpy(device->bound_samplers[stage], samplers, num_samplers * sizeof(samplers[0]));
         device->n_bound_samplers[stage] = num_samplers;
      }
   }

   bound->num_ssbo = num_ssbo;
   bound->num_views = num_views;
   bound->num_images = num_images;
   bound->num_samplers = num_samplers;
   return 0;
}

/* Take back the views, images and samplers once the fence is in, which is why it can be
 * done at all: the caller's next call may be rwa_texture_destroy or rwa_sampler_destroy,
 * and a Gallium context that still holds a sampler state is holding a pointer the next
 * delete_sampler_state frees -- softpipe's is a plain FREE (sp_state_sampler.c). The
 * buffers are left bound (see struct rwa_bound).
 */
static void
unbind_stage(struct rwa_device *device, enum pipe_shader_type stage,
             const struct rwa_bound *bound)
{
   struct pipe_context *pipe = device->pipe;
   if (device->n_bound_views[stage])
      pipe->set_sampler_views(pipe, stage, 0, 0, device->n_bound_views[stage], false, NULL);
   if (bound->num_images)
      pipe->set_shader_images(pipe, stage, 0, 0, bound->num_images, NULL);
   if (device->n_bound_samplers[stage]) {
      void *none[RWA_MAX_TEXTURES] = { 0 };
      pipe->bind_sampler_states(pipe, stage, 0, device->n_bound_samplers[stage], none);
   }
   memset(device->bound_views[stage], 0, sizeof(device->bound_views[stage]));
   memset(device->bound_samplers[stage], 0, sizeof(device->bound_samplers[stage]));
   device->n_bound_views[stage] = device->n_bound_samplers[stage] = 0;
}

int
rwa_dispatch(struct rwa_compute *compute, const struct rwa_bindings *bindings,
             const unsigned groups[3], const unsigned group_size[3],
             char *why, size_t why_size)
{
   /* No argument buffers, which is what every caller written before they existed means.
    * A kernel that declares one is refused by argbuf_member, naming the Metal buffer
    * index it wanted a set at and that nothing was given.
    */
   return rwa_dispatch_buffers(compute, bindings, NULL, 0, groups, group_size, why,
                               why_size);
}

int
rwa_dispatch_buffers(struct rwa_compute *compute, const struct rwa_bindings *bindings,
                     const struct rwa_buffer_bind *table, unsigned table_count,
                     const unsigned groups[3], const unsigned group_size[3],
                     char *why, size_t why_size)
{
   return rwa_dispatch_threadgroup_memory(compute, bindings, table, table_count,
      groups, group_size, NULL, why, why_size);
}

int
rwa_dispatch_threadgroup_memory(struct rwa_compute *compute, const struct rwa_bindings *bindings,
                     const struct rwa_buffer_bind *table, unsigned table_count,
                     const unsigned groups[3], const unsigned group_size[3],
                     const unsigned shared_lengths[31], char *why, size_t why_size)
{
   struct rwa_device *device = compute->device;
   struct pipe_context *pipe = device->pipe;
   const char *name = compute->info.entry_point ? compute->info.entry_point : "the shader";

   /* A caller with nothing to bind may say so with NULL rather than with a zeroed
    * struct. A shader that declares anything is then refused by the counts below,
    * which is the same answer in the same words.
    */
   static const struct rwa_bindings nothing = { 0 };
   if (!bindings)
      bindings = &nothing;

   if (!groups || !group_size) {
      say(why, why_size, "missing Metal dispatch dimensions");
      return -1;
   }
   uint64_t threads = 1;
   for (unsigned i = 0; i < 3; i++) {
      if (groups[i] == 0 || group_size[i] == 0) {
         /* Zero threads is the trap air_run walked into from the other side: a grid
          * that runs nothing leaves every buffer exactly as it was, which reads like a
          * kernel that computed nothing rather than like a dispatch that never ran.
          */
         say(why, why_size, "a grid of %ux%ux%u threadgroups of %ux%ux%u threads has no "
                            "threads in it, so it would leave every buffer as it is",
             groups[0], groups[1], groups[2],
             group_size[0], group_size[1], group_size[2]);
         return -1;
      }
      if (group_size[i] > device->limits.threads[i] || groups[i] > device->limits.groups[i]) {
         say(why, why_size, "dispatch axis %u exceeds the GPU grid or threadgroup limit", i);
         return -1;
      }
      threads *= group_size[i];
   }

   if (compute->caps.max_threads_per_group &&
       threads > compute->caps.max_threads_per_group) {
      say(why, why_size, "%ux%ux%u is %llu threads in one threadgroup and this GPU takes "
                         "at most %u", group_size[0], group_size[1], group_size[2],
          (unsigned long long)threads, compute->caps.max_threads_per_group);
      return -1;
   }

   unsigned shared_offsets[31] = {0};
   unsigned shared_bytes = ALIGN_POT(compute->caps.static_shared_bytes, 16);
   for (unsigned i = 0; i < 31; i++) {
      shared_offsets[i] = shared_bytes;
      shared_bytes += shared_lengths ? ALIGN_POT(shared_lengths[i], 16) : 0;
   }
   if (shared_bytes > device->limits.threadgroup_memory) {
      say(why, why_size, "dispatch threadgroup memory exceeds the GPU limit");
      return -1;
   }

   /* Everything the kernel declares has to be bound, of the right kind and big enough.
    * The same check, in the same words, guards a draw's stages -- check_bindings.
    */
   if (check_bindings(&compute->info, compute->slots, bindings, table, table_count,
                      name, why, why_size) != 0)
      return -1;

   void *cso = compute_state_for(compute, group_size, shared_offsets, shared_bytes, why, why_size);
   if (!cso)
      return -1;
   pipe->bind_compute_state(pipe, cso);

   /* The binding is bind_stage's, shared with the fragment stage of a draw. On a
    * failure mid-bind nothing has been set yet (the set_* calls are at its end), so
    * there is nothing to take back; the compute state stays bound and is replaced by
    * the next dispatch or dropped at delete, as before.
    */
   struct rwa_bound bound = { 0 };
   if (bind_stage(device, PIPE_SHADER_COMPUTE, &compute->info, compute->own_sampler,
                  compute->compare_sampler,
                  bindings, table, table_count, name, &bound, why, why_size) != 0)
      return -1;

   struct pipe_grid_info grid = {
      .work_dim = 3,
      .block = { group_size[0], group_size[1], group_size[2] },
      .grid = { groups[0], groups[1], groups[2] },
   };
   pipe->launch_grid(pipe, &grid);

   /* Waited for here, and not left to rwa_finish, because this is the call that can
    * say which dispatch did not come back -- and because the buffers are mapped the
    * whole time, so a caller that read them before the fence would read what it wrote
    * and call it a result. rwa_finish is for a caller that wants to wait again, or to
    * wait for work dispatched through another pipeline of the same device.
    */
   int rc = finish_or_say_why(device, true, "dispatch", why, why_size);
   unbind_stage(device, PIPE_SHADER_COMPUTE, &bound);
   if (!rc)
      for (unsigned i = 0; i < bound.xr_write_count; i++)
         if (rwa_texture_store(bound.xr_writes[i], why, why_size)) { rc = -1; break; }
   return rc;
}

int
rwa_finish(struct rwa_device *device, char *why, size_t why_size)
{
   return finish_or_say_why(device, false, "work", why, why_size);
}

void
rwa_memory_barrier(struct rwa_device *device)
{
   device->pipe->memory_barrier(device->pipe, PIPE_BARRIER_ALL);
   device->pipe->texture_barrier(device->pipe, PIPE_TEXTURE_BARRIER_SAMPLER);
}

uint64_t
rwa_device_timestamp(struct rwa_device *device)
{
   return device->screen->get_timestamp(device->screen);
}

struct rwa_fence *
rwa_flush(struct rwa_device *device)
{
   struct pipe_fence_handle *fence = NULL;
   device->pipe->flush(device->pipe, &fence, 0);
   return (struct rwa_fence *)fence;
}

int
rwa_fence_wait(struct rwa_device *device, struct rwa_fence *fence, char *why, size_t why_size)
{
   if (!fence) {
      say(why, why_size, "the GPU did not provide a completion fence");
      return -1;
   }
   if (!device->screen->fence_finish(device->screen, NULL, (struct pipe_fence_handle *)fence, RWA_FENCE_TIMEOUT_NS)) {
      say(why, why_size, "the GPU did not finish the work within the fence timeout");
      return -1;
   }
   return 0;
}

void
rwa_fence_release(struct rwa_device *device, struct rwa_fence *fence)
{
   struct pipe_fence_handle *f = (struct pipe_fence_handle *)fence;
   if (f)
      device->screen->fence_reference(device->screen, &f, NULL);
}

/* A full-screen quad covering the whole attachment, in clip space. A TRIANGLE_STRIP of
 * these four is what air_run draws and what rwa_render_draw expects when the library
 * supplied the vertex stage.
 */
static const float rwa_quad_verts[] = {
   -1, -1, 0, 1,   1, -1, 0, 1,   -1, 1, 0, 1,   1, 1, 0, 1,
};

/* The texel the generated vertex stage puts under every fragment, as air_run does
 * (TEX_SIZE/TEX_X/TEX_Y there). It matters only to a fragment shader that samples a
 * texture: there is no real vertex stage to interpolate a coordinate, so one constant
 * coordinate is handed to every fragment, and a shader reading a texture reads the same
 * texel at every pixel. The value is air_run's exactly, so a pixel drawn here and one
 * drawn there are the same measurement; a driver that wants interpolated coordinates
 * across real geometry needs a real vertex shader, which is the vertex_bitcode path.
 */
#define RWA_TEX_SIZE 4
#define RWA_TEX_X 1
#define RWA_TEX_Y 1

/* A vertex shader for the quad: it takes the position as attribute 0 and passes it
 * through. Written here rather than translated, because what is under test is the
 * fragment shader; when a .metallib has a vertex shader of its own that is the
 * vertex_bitcode path and nothing is generated. This is air_run.c's quad_vertex_shader.
 */
static nir_shader *
quad_vertex_shader(const struct nir_shader_compiler_options *options, unsigned num_varyings)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, options, "quad");
   nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in,
                                          glsl_vec4_type(), "pos_in");
   in->data.location = VERT_ATTRIB_GENERIC0;
   in->data.driver_location = 0;
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out,
                                           glsl_vec4_type(), "pos_out");
   out->data.location = VARYING_SLOT_POS;
   out->data.driver_location = 0;
   nir_store_var(&b, out, nir_load_var(&b, in), 0xf);

   /* One constant coordinate per varying the fragment shader reads: the centre of texel
    * (TEX_X, TEX_Y), so every fragment samples the same texel and the expected value is
    * a single known one.
    */
   float c = (RWA_TEX_X + 0.5f) / RWA_TEX_SIZE;
   float d = (RWA_TEX_Y + 0.5f) / RWA_TEX_SIZE;
   for (unsigned i = 0; i < num_varyings; i++) {
      nir_variable *v = nir_variable_create(b.shader, nir_var_shader_out,
                                            glsl_vec4_type(), "varying");
      v->data.location = VARYING_SLOT_VAR0 + i;
      v->data.driver_location = 1 + i;
      v->data.interpolation = INTERP_MODE_SMOOTH;
      nir_store_var(&b, v, nir_imm_vec4(&b, c, d, c, 1.0f), 0xf);
   }
   b.shader->num_inputs = 1;
   b.shader->num_outputs = 1 + num_varyings;
   return b.shader;
}

/* MTLPrimitiveType in Gallium's terms. The names are Metal's own enumeration. */
static bool
mesa_prim_from_metal(unsigned p, enum mesa_prim *out, char *why, size_t why_size)
{
   switch (p) {
   case 0: *out = MESA_PRIM_POINTS;         return true;
   case 1: *out = MESA_PRIM_LINES;          return true;
   case 2: *out = MESA_PRIM_LINE_STRIP;     return true;
   case 3: *out = MESA_PRIM_TRIANGLES;      return true;
   case 4: *out = MESA_PRIM_TRIANGLE_STRIP; return true;
   default:
      say(why, why_size, "primitive type %u is not one of MTLPrimitiveType's five", p);
      return false;
   }
}

/*
 * MTLIndexType in bytes. Metal has exactly two values, UInt16 = 0 and UInt32 = 1
 * (MTLStageInputOutputDescriptor.h), and there is no third: an eight-bit index type
 * exists on both of these back ends (`pc_di_index_size` has INDEX_SIZE_8_BIT, and the
 * draw module switches on eltSize 1) and in Metal it does not, so a value this does not
 * know is refused by name rather than guessed into a size. The number is in the refusal
 * because that is the one thing a caller whose struct layout does not match this
 * library's will show here (see rwa_draw's own comment).
 */
static bool
index_size_from_metal(unsigned type, unsigned *out, char *why, size_t why_size)
{
   switch (type) {
   case 0: *out = 2; return true;   /* MTLIndexTypeUInt16 */
   case 1: *out = 4; return true;   /* MTLIndexTypeUInt32 */
   default:
      say(why, why_size, "index type %u is neither of MTLIndexType's two values "
                         "(MTLIndexTypeUInt16 = 0, MTLIndexTypeUInt32 = 1)", type);
      return false;
   }
}

/* The name of an index type, for the sentences below. */
static const char *
index_type_name(unsigned type)
{
   return type == 0 ? "MTLIndexTypeUInt16" : "MTLIndexTypeUInt32";
}

/*
 * The smallest and largest index the draw will read, which has to be walked rather than
 * assumed, and this is the only reader of the index buffer on the processor.
 *
 * Mesa does the same walk in the same place and with the same convention
 * (u_vbuf_get_minmax_index: `count` elements from offset start * index_size, and the
 * values are the raw indices with no index_bias added), so these numbers mean what a
 * Gallium driver's min_index/max_index mean. Gallium's own helper for an indexed draw,
 * util_draw_elements, instead leaves index_bounds_valid false with max_index 0xffffffff,
 * which is legal and is what the draw module falls back to (draw_pt.c: min 0, max ~0);
 * walking is still worth the pass, for two reasons that have nothing to do with speed:
 * the generated vertex stage has a vertex buffer of exactly four elements and an index
 * past it must be refused rather than clamped, and the bounds let a driver's fetch stay
 * inside what it was told.
 *
 * The cost is honest and it is O(count) on the processor at every draw: an application
 * drawing a hundred thousand indices pays for a hundred thousand loads here. Mesa pays
 * the same cost in u_vbuf and caches it per buffer; nothing is cached here yet, and the
 * draw already waits for the GPU on this thread (rwa_render_draw's fence), which is the
 * larger of the two by far.
 */
static void
index_range(const uint8_t *indices, unsigned count, unsigned index_size, bool restart, unsigned restart_index, unsigned *min_out,
            unsigned *max_out)
{
   unsigned min = UINT32_MAX, max = 0;
   for (unsigned i = 0; i < count; i++) {
      unsigned v;
      if (index_size == 2) {
         uint16_t u;
         memcpy(&u, indices + (size_t)i * 2, sizeof(u));
         v = u;
      } else {
         uint32_t u;
         memcpy(&u, indices + (size_t)i * 4, sizeof(u));
         v = u;
      }
      if (restart && v == restart_index) continue;
      if (v < min)
         min = v;
      if (v > max)
         max = v;
   }
   *min_out = min;
   *max_out = max;
}

static void
count_resources(const struct air_shader_info *info, struct rwa_slot slots[RWA_MAX_TEXTURES],
                unsigned *buffers, unsigned *textures, unsigned *samplers)
{
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER:
         *buffers = MAX2(*buffers, r->index + 1);
         break;
      case AIR_RESOURCE_TEXTURE:
         *textures = MAX2(*textures, r->index + 1);
         if (r->index < RWA_MAX_TEXTURES) {
            slots[r->index].sampled = true;
            slots[r->index].read |= r->read;
            slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &slots[r->index]);
         }
         break;
      case AIR_RESOURCE_IMAGE:
         *textures = MAX2(*textures, r->index + 1);
         if (r->index < RWA_MAX_TEXTURES) {
            slots[r->index].stored = true;
            slots[r->index].read |= r->read;
            slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &slots[r->index]);
         }
         break;
      case AIR_RESOURCE_SAMPLER:
         if (!r->inline_sampler)
            *samplers = MAX2(*samplers, r->index + 1);
         break;
      case AIR_RESOURCE_THREADGROUP_BUFFER:
         /* Metal has no threadgroup memory in a fragment or vertex stage; nothing to
          * count. A dispatch is where one is met, and refused there.
          */
         break;
      }
   }
}

/*
 * What textures a module declares (air_metal.h). Here rather than beside the texture
 * calls because it is count_resources and slot_shapes that answer it, and those are the
 * two halves a pipeline fills its own slots with: the same metadata and the same
 * instructions, read once more for a caller that has to bind before it has a pipeline.
 *
 * It takes a device and not just the bitcode on purpose. air_to_nir is handed
 * device->nir_options, exactly as rwa_compute_create and rwa_render_create hand it, so
 * the shader this reads is the shader that pipeline will hold. A query that translated
 * with options of its own would be a second translation with a second answer, and the
 * point of this call is that there is only one.
 *
 * It is NOT asked of a pipeline, which would avoid the second translation altogether and
 * was the first shape tried. A pipeline cannot answer for a module that gets none -- an
 * air.visible library function, or a fragment shader handed to the compute path -- and a
 * third of the corpus is air.visible, so the host-side table of what every function
 * declares would have holes exactly where a reader would most want a row. The cost of
 * the extra translation is one shader per query, which is nothing beside a draw.
 */
int
rwa_module_textures(struct rwa_device *device, const void *bitcode, size_t size,
                    const char *entry, struct rwa_texture_decl *out, unsigned max,
                    unsigned *count, char *why, size_t why_size)
{
   if (count)
      *count = 0;
   if (!device) {
      say(why, why_size, "no device to read a module with");
      return -1;
   }
   if (!bitcode || size < 4) {
      say(why, why_size, "%zu bytes is not a shader module", size);
      return -1;
   }
   if (!out && max) {
      say(why, why_size, "nowhere to put %u texture declarations", max);
      return -1;
   }

   void *mem_ctx = ralloc_context(NULL);
   if (!mem_ctx) {
      say(why, why_size, "out of memory reading a module");
      return -1;
   }

   const struct air_to_nir_options options = {
      .use_module_constants = true,
   };
   struct air_shader_info info = { 0 };
   const char *error;
   nir_shader *nir = air_to_nir(mem_ctx, bitcode, size, entry, &options,
                                device->nir_options, &info, &error);
   if (!nir) {
      say(why, why_size, "%s", error ? error : "the module could not be translated");
      ralloc_free(mem_ctx);
      return -1;
   }
   const char *name = info.entry_point ? info.entry_point : "the function";

   /* A slot past the sixteen is refused here and by name, on check_bindings' grounds: a
    * caller told "three textures" that cannot be told WHICH three would bind the wrong
    * ones and dispatch over them.
    */
   for (unsigned i = 0; i < info.num_resources; i++) {
      const struct air_resource *r = &info.resources[i];
      if ((r->kind == AIR_RESOURCE_TEXTURE || r->kind == AIR_RESOURCE_IMAGE) &&
          r->index >= RWA_MAX_TEXTURES) {
         say(why, why_size, "%s binds a texture at index %u, past the %u slots this "
                            "library fills", name, r->index, RWA_MAX_TEXTURES);
         ralloc_free(mem_ctx);
         return -1;
      }
   }

   struct rwa_slot slots[RWA_MAX_TEXTURES] = { 0 };
   unsigned buffers = 0, textures = 0, samplers = 0;
   count_resources(&info, slots, &buffers, &textures, &samplers);
   slot_shapes(nir, slots, NULL);

   unsigned n = 0;
   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++) {
      if (!slots[i].sampled && !slots[i].stored)
         continue;
      if (n >= max) {
         say(why, why_size, "%s declares a texture at slot %u and there is room for %u "
                            "declaration%s", name, i, max, max == 1 ? "" : "s");
         ralloc_free(mem_ctx);
         return -1;
      }

      struct rwa_texture_decl *d = &out[n++];
      memset(d, 0, sizeof(*d));
      d->index = i;

      /* The usage bits check_bindings will insist on, and not a superset of them: a
       * texture made ShaderRead|ShaderWrite where the shader only samples is a texture
       * this GPU may lay out differently for nothing.
       */
      if (slots[i].sampled || slots[i].read)
         d->usage |= RWA_USAGE_SHADER_READ;
      if (slots[i].stored || slots[i].write)
         d->usage |= RWA_USAGE_SHADER_WRITE;

      if (slots[i].shape_known)
         d->type_known = metal_texture_type(slots[i].dim, slots[i].is_array, &d->type);

      nir_alu_type have;
      const char *word;
      unsigned bits;
      if (slot_element(&slots[i], &have, &word, &bits)) {
         d->element = have == nir_type_float ? RWA_ELEMENT_FLOAT
                    : have == nir_type_int   ? RWA_ELEMENT_INT
                    : have == nir_type_uint  ? RWA_ELEMENT_UINT
                                             : RWA_ELEMENT_UNKNOWN;
         if (d->element != RWA_ELEMENT_UNKNOWN)
            d->element_bits = bits;
      }

      /* Apple's own words for the whole type, copied: the strings live under mem_ctx,
       * which this call frees, and a caller printing a table wants the declaration as
       * its author wrote it rather than this library's reconstruction of it.
       */
      for (unsigned k = 0; k < info.num_resources; k++) {
         const struct air_resource *r = &info.resources[k];
         if ((r->kind != AIR_RESOURCE_TEXTURE && r->kind != AIR_RESOURCE_IMAGE) ||
             r->index != i || !r->type_name)
            continue;
         snprintf(d->metal_type, sizeof(d->metal_type), "%s", r->type_name);
         break;
      }
   }

   if (count)
      *count = n;
   ralloc_free(mem_ctx);
   return 0;
}

int
rwa_module_argbufs(struct rwa_device *device, const void *bitcode, size_t size,
                   const char *entry, struct rwa_argbuf_layout *out, unsigned max,
                   unsigned *count, char *why, size_t why_size)
{
   if (count)
      *count = 0;
   if (!device) {
      say(why, why_size, "no device to read a module with");
      return -1;
   }
   if (!bitcode || size < 4) {
      say(why, why_size, "%zu bytes is not a shader module", size);
      return -1;
   }
   if (!out && max) {
      say(why, why_size, "nowhere to put %u argument buffer layouts", max);
      return -1;
   }

   void *mem_ctx = ralloc_context(NULL);
   if (!mem_ctx) {
      say(why, why_size, "out of memory reading a module");
      return -1;
   }

   const struct air_to_nir_options options = {
      .use_module_constants = true,
   };
   struct air_shader_info info = { 0 };
   const char *error;
   nir_shader *nir = air_to_nir(mem_ctx, bitcode, size, entry, &options,
                                device->nir_options, &info, &error);
   if (!nir) {
      say(why, why_size, "%s", error ? error : "the module could not be translated");
      ralloc_free(mem_ctx);
      return -1;
   }
   const char *name = info.entry_point ? info.entry_point : "the function";

   /* The sets, in the order the module declares them, which is the order the frontend
    * lists their members in: one pass, appending a layout the first time a set's Metal
    * index is seen.
    */
   unsigned n = 0;
   for (unsigned i = 0; i < info.num_resources; i++) {
      const struct air_resource *r = &info.resources[i];

      if (r->argbuf_set == ~0u)
         continue;

      struct rwa_argbuf_layout *l = NULL;
      for (unsigned k = 0; k < n; k++) {
         if (out[k].metal_index == r->argbuf_set) {
            l = &out[k];
            break;
         }
      }
      if (!l) {
         if (n >= max) {
            say(why, why_size, "%s declares an argument buffer at Metal buffer index %u "
                               "and there is room for %u layout%s", name, r->argbuf_set,
                max, max == 1 ? "" : "s");
            ralloc_free(mem_ctx);
            return -1;
         }
         l = &out[n++];
         memset(l, 0, sizeof(*l));
         l->metal_index = r->argbuf_set;
         l->alignment = 8;
      }

      if (l->member_count >= RWA_MAX_ARGBUF_MEMBERS) {
         say(why, why_size, "the argument buffer %s declares at Metal buffer index %u has "
                            "more than the %u members this library records", name,
             r->argbuf_set, RWA_MAX_ARGBUF_MEMBERS);
         ralloc_free(mem_ctx);
         return -1;
      }
      if (r->argbuf_id >= RWA_MAX_ARGBUF_MEMBERS) {
         say(why, why_size, "member `%s` of the argument buffer %s declares at Metal "
                            "buffer index %u is id %u, and this library records %u "
                            "members of a set", r->name ? r->name : "?", name,
             r->argbuf_set, r->argbuf_id, RWA_MAX_ARGBUF_MEMBERS);
         ralloc_free(mem_ctx);
         return -1;
      }

      struct rwa_argbuf_member *m = &l->members[l->member_count++];
      m->id = r->argbuf_id;
      m->index = r->index;
      m->write = r->write ? 1 : 0;
      m->kind = r->kind == AIR_RESOURCE_SAMPLER ? RWA_ARGBUF_SAMPLER
              : r->kind == AIR_RESOURCE_TEXTURE ? RWA_ARGBUF_TEXTURE
              : r->kind == AIR_RESOURCE_IMAGE   ? RWA_ARGBUF_TEXTURE
                                                : RWA_ARGBUF_BUFFER;
      /* Copied and not pointed at: the strings live under mem_ctx, which this call
       * frees before it returns. */
      snprintf(m->name, sizeof(m->name), "%s", r->name ? r->name : "");
   }

   for (unsigned k = 0; k < n; k++) {
      struct rwa_argbuf_layout *l = &out[k];

      uint64_t seen = 0;
      for (unsigned i = 0; i < l->member_count; i++) {
         if (l->members[i].id >= l->member_count) {
            say(why, why_size, "the argument buffer %s declares at Metal buffer index %u "
                               "has %u members and one of them (`%s`) is id %u: Metal's "
                               "encodedLength is over the highest id, so this library "
                               "will not answer a length for a set whose ids have a gap "
                               "in them", name, l->metal_index, l->member_count,
                l->members[i].name, l->members[i].id);
            ralloc_free(mem_ctx);
            return -1;
         }
         if (seen & (1ull << l->members[i].id)) {
            say(why, why_size, "two members of the argument buffer %s declares at Metal "
                               "buffer index %u are both id %u", name, l->metal_index,
                l->members[i].id);
            ralloc_free(mem_ctx);
            return -1;
         }
         seen |= 1ull << l->members[i].id;
      }
      l->encoded_length = 8 * l->member_count;
   }

   if (count)
      *count = n;
   ralloc_free(mem_ctx);
   return 0;
}

/*
 * -------------------------------------------------------------------------------------
 * Depth and stencil state: MTLDepthStencilDescriptor in Gallium's terms.
 *
 * A created object, as it is in Metal (-newDepthStencilStateWithDescriptor:), and for
 * the reason a sampler is one here: the Gallium state is compiled once and bound at
 * every draw, and a compare function Metal has no name for must be refused where the
 * caller's own struct is still in hand.
 */

/* The state it was built from is not kept, as a sampler's is not: a refusal about a
 * depth/stencil state happens while it is being created, where the caller's struct is
 * still in hand, and what Metal asks of the state object afterwards (-readsDepth and
 * its three neighbours) is answered by the driver from the descriptor it still holds.
 */
struct rwa_depth_stencil {
   struct rwa_device *device;
   void *cso;
};

/* MTLCompareFunction, spelled out so a refusal names what the caller passed. */
static const char *
compare_function_name(unsigned f)
{
   static const char *const names[] = {
      "MTLCompareFunctionNever", "MTLCompareFunctionLess", "MTLCompareFunctionEqual",
      "MTLCompareFunctionLessEqual", "MTLCompareFunctionGreater",
      "MTLCompareFunctionNotEqual", "MTLCompareFunctionGreaterEqual",
      "MTLCompareFunctionAlways",
   };
   return f < ARRAY_SIZE(names) ? names[f] : NULL;
}

/*
 * MTLCompareFunction as PIPE_FUNC_x.
 *
 * The two enumerations happen to run in the same order, so this table is the identity
 * -- and it is written out for exactly that reason. A cast would be a bet that two
 * enumerations nobody here controls stay aligned; the table is a statement that they
 * are, checkable by reading eight lines. The sampler path's compare function is passed
 * through as a number today (sampler_state_from_metal) and nothing reads it, which is
 * why that one was not worth a table and this one is: a depth test reads it every
 * fragment.
 */
static bool
compare_function_from_metal(unsigned f, unsigned *out, const char *what, char *why,
                            size_t why_size)
{
   static const unsigned func[] = {
      PIPE_FUNC_NEVER, PIPE_FUNC_LESS, PIPE_FUNC_EQUAL, PIPE_FUNC_LEQUAL,
      PIPE_FUNC_GREATER, PIPE_FUNC_NOTEQUAL, PIPE_FUNC_GEQUAL, PIPE_FUNC_ALWAYS,
   };
   if (f >= ARRAY_SIZE(func)) {
      say(why, why_size, "%s is %u, which is not one of MTLCompareFunction's eight", what, f);
      return false;
   }
   *out = func[f];
   return true;
}

/*
 * MTLStencilOperation as PIPE_STENCIL_OP_x, and this one is NOT the identity: Metal
 * counts IncrementClamp, DecrementClamp, Invert, IncrementWrap, DecrementWrap, and
 * Gallium counts INCR, DECR, INCR_WRAP, DECR_WRAP, INVERT. Invert is 5 in one and 7 in
 * the other, and the two wrapping operations sit where Metal keeps Invert. A cast would
 * turn "invert the stencil" into "increment it and wrap", which is a picture and not a
 * failure.
 */
static bool
stencil_op_from_metal(unsigned op, unsigned *out, const char *what, char *why,
                      size_t why_size)
{
   static const unsigned ops[] = {
      PIPE_STENCIL_OP_KEEP,        /* MTLStencilOperationKeep */
      PIPE_STENCIL_OP_ZERO,        /* ...Zero */
      PIPE_STENCIL_OP_REPLACE,     /* ...Replace */
      PIPE_STENCIL_OP_INCR,        /* ...IncrementClamp */
      PIPE_STENCIL_OP_DECR,        /* ...DecrementClamp */
      PIPE_STENCIL_OP_INVERT,      /* ...Invert -- 5 here, PIPE's 7 */
      PIPE_STENCIL_OP_INCR_WRAP,   /* ...IncrementWrap */
      PIPE_STENCIL_OP_DECR_WRAP,   /* ...DecrementWrap */
   };
   if (op >= ARRAY_SIZE(ops)) {
      say(why, why_size, "%s is %u, which is not one of MTLStencilOperation's eight", what,
          op);
      return false;
   }
   *out = ops[op];
   return true;
}

static bool
stencil_face_does_anything(const struct rwa_stencil_face *f)
{
   return f->compare_function != 7 /* MTLCompareFunctionAlways */ ||
          f->stencil_fail_operation != 0 || f->depth_fail_operation != 0 ||
          f->depth_stencil_pass_operation != 0;
}

static bool
stencil_face_from_metal(const struct rwa_stencil_face *in, struct pipe_stencil_state *out,
                        const char *face, char *why, size_t why_size)
{
   char what[64];
   unsigned func, fail, zfail, zpass;

   snprintf(what, sizeof(what), "the %s face's stencilCompareFunction", face);
   if (!compare_function_from_metal(in->compare_function, &func, what, why, why_size))
      return false;
   snprintf(what, sizeof(what), "the %s face's stencilFailureOperation", face);
   if (!stencil_op_from_metal(in->stencil_fail_operation, &fail, what, why, why_size))
      return false;
   snprintf(what, sizeof(what), "the %s face's depthFailureOperation", face);
   if (!stencil_op_from_metal(in->depth_fail_operation, &zfail, what, why, why_size))
      return false;
   snprintf(what, sizeof(what), "the %s face's depthStencilPassOperation", face);
   if (!stencil_op_from_metal(in->depth_stencil_pass_operation, &zpass, what, why, why_size))
      return false;

   out->func = func;
   out->fail_op = fail;
   out->zfail_op = zfail;
   out->zpass_op = zpass;
   /* Metal's masks are uint32 over an eight-bit buffer, and its own default is
    * 0xFFFFFFFF; Gallium's fields are the eight bits that can select anything. So the
    * high bits are dropped and not refused -- refusing Metal's own default would refuse
    * every descriptor an application makes.
    */
   out->valuemask = in->read_mask & 0xff;
   out->writemask = in->write_mask & 0xff;
   return true;
}

struct rwa_depth_stencil *
rwa_depth_stencil_create(struct rwa_device *device,
                         const struct rwa_depth_stencil_state *state, char *why,
                         size_t why_size)
{
   if (!state) {
      say(why, why_size, "a depth/stencil state with no descriptor");
      return NULL;
   }

   struct pipe_depth_stencil_alpha_state dsa = { 0 };
   unsigned func;
   if (!compare_function_from_metal(state->depth_compare_function, &func,
                                    "depthCompareFunction", why, why_size))
      return NULL;

   /* depth_enabled is on whenever a state exists, and the compare function carries the
    * whole meaning. Metal has no enable bit: MTLCompareFunctionAlways with no write IS
    * its off state, and PIPE_FUNC_ALWAYS with depth_writemask 0 is the same thing to
    * both drivers here. One fewer derived flag is one fewer place for the two to
    * disagree.
    */
   dsa.depth_enabled = 1;
   dsa.depth_func = func;
   dsa.depth_writemask = state->depth_write_enabled ? 1 : 0;

   if (!stencil_face_from_metal(&state->front, &dsa.stencil[0], "front", why, why_size) ||
       !stencil_face_from_metal(&state->back, &dsa.stencil[1], "back", why, why_size))
      return NULL;

   /* Gallium's two enable bits are not symmetrical and that is the trap here:
    * stencil[0].enabled means "stencil testing at all" and stencil[1].enabled means
    * "the back face has its own state" (p_state.h says so in as many words). Metal
    * always carries two faces, so the second bit is on only when they differ --
    * otherwise a driver would emit two-sided state for a descriptor that asked for one
    * behaviour, which is not wrong but is not what was asked either.
    */
   dsa.stencil[0].enabled = stencil_face_does_anything(&state->front) ||
                            stencil_face_does_anything(&state->back);
   dsa.stencil[1].enabled = dsa.stencil[0].enabled &&
                            memcmp(&state->front, &state->back, sizeof(state->front)) != 0;

   struct rwa_depth_stencil *ds = calloc(1, sizeof(*ds));
   if (!ds) {
      say(why, why_size, "out of memory making a depth/stencil state");
      return NULL;
   }
   ds->device = device;
   ds->cso = device->pipe->create_depth_stencil_alpha_state(device->pipe, &dsa);
   if (!ds->cso) {
      say(why, why_size, "%s would not make a depth/stencil state of %s%s",
          rwa_device_name(device), compare_function_name(state->depth_compare_function),
          state->depth_write_enabled ? " writing depth" : " not writing depth");
      free(ds);
      return NULL;
   }
   return ds;
}

void
rwa_depth_stencil_destroy(struct rwa_depth_stencil *state)
{
   if (!state)
      return;
   /* Unbound before deleted, unlike a sampler and like a pipeline's own states: a draw
    * binds this one and leaves it bound, so the context is holding exactly this pointer
    * when the caller lets it go. softpipe's delete is a plain FREE
    * (sp_state_derived.c's bound pointer is not cleared for it), so deleting it bound
    * leaves the context pointing at freed memory until something else is bound over it
    * -- the same trap delete_compute_state is about.
    */
   state->device->pipe->bind_depth_stencil_alpha_state(state->device->pipe, NULL);
   state->device->pipe->delete_depth_stencil_alpha_state(state->device->pipe, state->cso);
   free(state);
}

struct rwa_vertex_format {
   unsigned mtl;
   const char *name;
   enum pipe_format pipe;
   enum air_attribute_base_type delivers;
   unsigned bytes;
};

static const struct rwa_vertex_format rwa_vertex_formats[] = {
   {  1, "MTLVertexFormatUChar2", PIPE_FORMAT_R8G8_UINT, AIR_ATTRIB_UINT, 2 },
   {  2, "MTLVertexFormatUChar3", PIPE_FORMAT_R8G8B8_UINT, AIR_ATTRIB_UINT, 3 },
   {  3, "MTLVertexFormatUChar4", PIPE_FORMAT_R8G8B8A8_UINT, AIR_ATTRIB_UINT, 4 },
   {  4, "MTLVertexFormatChar2", PIPE_FORMAT_R8G8_SINT, AIR_ATTRIB_INT, 2 },
   {  5, "MTLVertexFormatChar3", PIPE_FORMAT_R8G8B8_SINT, AIR_ATTRIB_INT, 3 },
   {  6, "MTLVertexFormatChar4", PIPE_FORMAT_R8G8B8A8_SINT, AIR_ATTRIB_INT, 4 },
   {  7, "MTLVertexFormatUChar2Normalized", PIPE_FORMAT_R8G8_UNORM, AIR_ATTRIB_FLOAT, 2 },
   {  8, "MTLVertexFormatUChar3Normalized", PIPE_FORMAT_R8G8B8_UNORM, AIR_ATTRIB_FLOAT, 3 },
   {  9, "MTLVertexFormatUChar4Normalized", PIPE_FORMAT_R8G8B8A8_UNORM, AIR_ATTRIB_FLOAT, 4 },
   { 10, "MTLVertexFormatChar2Normalized", PIPE_FORMAT_R8G8_SNORM, AIR_ATTRIB_FLOAT, 2 },
   { 11, "MTLVertexFormatChar3Normalized", PIPE_FORMAT_R8G8B8_SNORM, AIR_ATTRIB_FLOAT, 3 },
   { 12, "MTLVertexFormatChar4Normalized", PIPE_FORMAT_R8G8B8A8_SNORM, AIR_ATTRIB_FLOAT, 4 },
   { 13, "MTLVertexFormatUShort2", PIPE_FORMAT_R16G16_UINT, AIR_ATTRIB_UINT, 4 },
   { 14, "MTLVertexFormatUShort3", PIPE_FORMAT_R16G16B16_UINT, AIR_ATTRIB_UINT, 6 },
   { 15, "MTLVertexFormatUShort4", PIPE_FORMAT_R16G16B16A16_UINT, AIR_ATTRIB_UINT, 8 },
   { 16, "MTLVertexFormatShort2", PIPE_FORMAT_R16G16_SINT, AIR_ATTRIB_INT, 4 },
   { 17, "MTLVertexFormatShort3", PIPE_FORMAT_R16G16B16_SINT, AIR_ATTRIB_INT, 6 },
   { 18, "MTLVertexFormatShort4", PIPE_FORMAT_R16G16B16A16_SINT, AIR_ATTRIB_INT, 8 },
   { 19, "MTLVertexFormatUShort2Normalized", PIPE_FORMAT_R16G16_UNORM, AIR_ATTRIB_FLOAT, 4 },
   { 20, "MTLVertexFormatUShort3Normalized", PIPE_FORMAT_R16G16B16_UNORM, AIR_ATTRIB_FLOAT, 6 },
   { 21, "MTLVertexFormatUShort4Normalized", PIPE_FORMAT_R16G16B16A16_UNORM, AIR_ATTRIB_FLOAT, 8 },
   { 22, "MTLVertexFormatShort2Normalized", PIPE_FORMAT_R16G16_SNORM, AIR_ATTRIB_FLOAT, 4 },
   { 23, "MTLVertexFormatShort3Normalized", PIPE_FORMAT_R16G16B16_SNORM, AIR_ATTRIB_FLOAT, 6 },
   { 24, "MTLVertexFormatShort4Normalized", PIPE_FORMAT_R16G16B16A16_SNORM, AIR_ATTRIB_FLOAT, 8 },
   { 25, "MTLVertexFormatHalf2", PIPE_FORMAT_R16G16_FLOAT, AIR_ATTRIB_FLOAT, 4 },
   { 26, "MTLVertexFormatHalf3", PIPE_FORMAT_R16G16B16_FLOAT, AIR_ATTRIB_FLOAT, 6 },
   { 27, "MTLVertexFormatHalf4", PIPE_FORMAT_R16G16B16A16_FLOAT, AIR_ATTRIB_FLOAT, 8 },
   { 28, "MTLVertexFormatFloat", PIPE_FORMAT_R32_FLOAT, AIR_ATTRIB_FLOAT, 4 },
   { 29, "MTLVertexFormatFloat2", PIPE_FORMAT_R32G32_FLOAT, AIR_ATTRIB_FLOAT, 8 },
   { 30, "MTLVertexFormatFloat3", PIPE_FORMAT_R32G32B32_FLOAT, AIR_ATTRIB_FLOAT, 12 },
   { 31, "MTLVertexFormatFloat4", PIPE_FORMAT_R32G32B32A32_FLOAT, AIR_ATTRIB_FLOAT, 16 },
   { 32, "MTLVertexFormatInt", PIPE_FORMAT_R32_SINT, AIR_ATTRIB_INT, 4 },
   { 33, "MTLVertexFormatInt2", PIPE_FORMAT_R32G32_SINT, AIR_ATTRIB_INT, 8 },
   { 34, "MTLVertexFormatInt3", PIPE_FORMAT_R32G32B32_SINT, AIR_ATTRIB_INT, 12 },
   { 35, "MTLVertexFormatInt4", PIPE_FORMAT_R32G32B32A32_SINT, AIR_ATTRIB_INT, 16 },
   { 36, "MTLVertexFormatUInt", PIPE_FORMAT_R32_UINT, AIR_ATTRIB_UINT, 4 },
   { 37, "MTLVertexFormatUInt2", PIPE_FORMAT_R32G32_UINT, AIR_ATTRIB_UINT, 8 },
   { 38, "MTLVertexFormatUInt3", PIPE_FORMAT_R32G32B32_UINT, AIR_ATTRIB_UINT, 12 },
   { 39, "MTLVertexFormatUInt4", PIPE_FORMAT_R32G32B32A32_UINT, AIR_ATTRIB_UINT, 16 },
   { 42, "MTLVertexFormatUChar4Normalized_BGRA", PIPE_FORMAT_B8G8R8A8_UNORM,
         AIR_ATTRIB_FLOAT, 4 },
   { 45, "MTLVertexFormatUChar", PIPE_FORMAT_R8_UINT, AIR_ATTRIB_UINT, 1 },
   { 46, "MTLVertexFormatChar", PIPE_FORMAT_R8_SINT, AIR_ATTRIB_INT, 1 },
   { 47, "MTLVertexFormatUCharNormalized", PIPE_FORMAT_R8_UNORM, AIR_ATTRIB_FLOAT, 1 },
   { 48, "MTLVertexFormatCharNormalized", PIPE_FORMAT_R8_SNORM, AIR_ATTRIB_FLOAT, 1 },
   { 49, "MTLVertexFormatUShort", PIPE_FORMAT_R16_UINT, AIR_ATTRIB_UINT, 2 },
   { 50, "MTLVertexFormatShort", PIPE_FORMAT_R16_SINT, AIR_ATTRIB_INT, 2 },
   { 51, "MTLVertexFormatUShortNormalized", PIPE_FORMAT_R16_UNORM, AIR_ATTRIB_FLOAT, 2 },
   { 52, "MTLVertexFormatShortNormalized", PIPE_FORMAT_R16_SNORM, AIR_ATTRIB_FLOAT, 2 },
   { 53, "MTLVertexFormatHalf", PIPE_FORMAT_R16_FLOAT, AIR_ATTRIB_FLOAT, 2 },
};

static const struct rwa_vertex_format *
vertex_format(unsigned mtl)
{
   for (unsigned i = 0; i < ARRAY_SIZE(rwa_vertex_formats); i++)
      if (rwa_vertex_formats[i].mtl == mtl)
         return &rwa_vertex_formats[i];
   return NULL;
}

static const char *
vertex_format_refusal(unsigned f)
{
   switch (f) {
   case 0:
      return "MTLVertexFormatInvalid, which is what an unconfigured attribute holds";
   case 40:
      return "MTLVertexFormatInt1010102Normalized: four channels packed in one word, and "
             "this library declines a packed format because Metal's channel order and "
             "Gallium's are two conventions -- getting it wrong shifts a channel by two "
             "bits in a picture that still looks like a picture. R10G10B10A2_SNORM does "
             "have an a6xx vertex entry, so what this needs is a measurement and not a "
             "format";
   case 41:
      return "MTLVertexFormatUInt1010102Normalized: the same packed word as 40, declined "
             "for the same unmeasured channel order";
   case 54:
      return "MTLVertexFormatFloatRG11B10, which the iOS 16.5 SDK's MTLVertexFormat has "
             "not got (it ends at Half, 53): three channels packed in one word, and "
             "declined for the channel order the same way";
   case 55:
      return "MTLVertexFormatFloatRGB9E5, which the iOS 16.5 SDK's MTLVertexFormat has "
             "not got: PIPE_FORMAT_R9G9B9E5_FLOAT is texture-only in a6xx's format "
             "table, so fd6_vertex_format() answers FMT6_NONE and the hardware cannot "
             "fetch it at all";
   case 43: case 44:
      return "a gap in Apple's own MTLVertexFormat enumeration";
   default:
      return "not a value of MTLVertexFormat";
   }
}

/* MTLVertexStepFunction's five, named for the refusals. */
static const char *
step_function_name(unsigned f)
{
   static const char *const names[] = {
      "MTLVertexStepFunctionConstant", "MTLVertexStepFunctionPerVertex",
      "MTLVertexStepFunctionPerInstance", "MTLVertexStepFunctionPerPatch",
      "MTLVertexStepFunctionPerPatchControlPoint",
   };
   return f < ARRAY_SIZE(names) ? names[f] : NULL;
}

static const char *
attribute_type_name(enum air_attribute_base_type t)
{
   switch (t) {
   case AIR_ATTRIB_FLOAT: return "floating-point";
   case AIR_ATTRIB_INT:   return "signed integer";
   case AIR_ATTRIB_UINT:  return "unsigned integer";
   }
   return "?";
}

struct rwa_vertex_state {
   struct pipe_vertex_element element[RWA_MAX_VERTEX_ATTRIBUTES];
   unsigned count;
   unsigned attribute[RWA_MAX_VERTEX_ATTRIBUTES];
   unsigned stream_mask;                     /* buffer indices fetched from */
   unsigned stream_count;                    /* the highest of them plus one */
   unsigned stride[RWA_MAX_VERTEX_BUFFERS];  /* per buffer index, for the draw's bounds */
   unsigned per_vertex;                      /* which of them step per vertex */
   unsigned bytes[RWA_MAX_VERTEX_BUFFERS];   /* the largest element end in each */
};

static bool
build_vertex_state(const struct air_shader_info *vinfo,
                   const struct rwa_render_shape *shape, const char *vname,
                   struct pipe_screen *screen, struct rwa_vertex_state *out,
                   char *why, size_t why_size)
{
   memset(out, 0, sizeof(*out));

   for (unsigned i = 0; i < vinfo->num_vertex_attributes; i++) {
      const struct air_vertex_attribute *a = &vinfo->vertex_attributes[i];

      /* An attribute nothing reads needs no fetch and no binding, and Metal does not
       * require the application's descriptor to configure one: eight of QuartzCore's 46
       * are air.arg_unused.
       */
      if (!a->used)
         continue;
      if (a->index >= RWA_MAX_VERTEX_ATTRIBUTES) {
         say(why, why_size, "%s reads vertex attribute %u and Metal has %u", vname,
             a->index, RWA_MAX_VERTEX_ATTRIBUTES);
         return false;
      }
      if (a->driver_location >= ARRAY_SIZE(out->element)) {
         say(why, why_size, "%s puts vertex attribute %u at driver location %u, past the "
                            "%u NIR has generic slots for", vname, a->index,
             a->driver_location, (unsigned)ARRAY_SIZE(out->element));
         return false;
      }

      const struct rwa_vertex_attribute *d = &shape->vertex_attribute[a->index];
      unsigned loc = a->driver_location;

      out->count = MAX2(out->count, loc + 1);
      out->attribute[loc] = a->index;

      if (d->format == 0) {

         if (!a->function_constant) {
            say(why, why_size, "%s reads vertex attribute %u (%s, %s) and the vertex "
                               "descriptor configures no format there, so the fetch "
                               "would read a slot nothing was set up for", vname,
                a->index, a->name ? a->name : "unnamed",
                a->type_name ? a->type_name : "?");
            return false;
         }
         /* The placeholder: this library's own quad buffer, read at stride 0. */
         out->element[loc] = (struct pipe_vertex_element){
            .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
            .src_offset = 0, .src_stride = 0,
            .vertex_buffer_index = RWA_MAX_VERTEX_BUFFERS,
         };
         continue;
      }

      const struct rwa_vertex_format *f = vertex_format(d->format);
      if (!f) {
         say(why, why_size, "vertex attribute %u of %s: format %u is %s", a->index, vname,
             d->format, vertex_format_refusal(d->format));
         return false;
      }
      if (f->delivers != a->base_type) {
         say(why, why_size, "vertex attribute %u of %s is %s, which wants %s components, "
                            "and %s delivers %s ones", a->index, vname,
             a->type_name ? a->type_name : (a->name ? a->name : "unnamed"),
             attribute_type_name(a->base_type), f->name,
             attribute_type_name(f->delivers));
         return false;
      }
      /* The polite question, asked of the screen rather than assumed: fd6_screen.cc
       * answers it from fd6_vertex_format() != FMT6_NONE, which is the same test
       * fd6_vertex_state_create then asserts on. Asking means a format this library
       * maps but that hardware cannot fetch is a sentence here instead of an assertion
       * there.
       */
      if (!screen->is_format_supported(screen, f->pipe, PIPE_BUFFER, 0, 0,
                                       PIPE_BIND_VERTEX_BUFFER)) {
         say(why, why_size, "%s cannot fetch %s (%s) as a vertex attribute",
             screen->get_name(screen), f->name, util_format_short_name(f->pipe));
         return false;
      }
      if (d->buffer_index >= RWA_MAX_VERTEX_BUFFERS) {
         say(why, why_size, "vertex attribute %u of %s is fetched from buffer index %u, "
                            "and Metal has %u", a->index, vname, d->buffer_index,
             RWA_MAX_VERTEX_BUFFERS);
         return false;
      }
      /* Twelve bits at shift 5 in VFD_DECODE_INSTR, set with a masking setter: 4096
       * would fetch offset 0. Metal allows more, so this is ours to refuse.
       */
      if (d->offset > 4095) {
         say(why, why_size, "vertex attribute %u of %s is at offset %u, and a6xx's "
                            "VFD_DECODE_INSTR.offset is twelve bits (4095): the setter "
                            "masks rather than asserts, so this would silently fetch "
                            "offset %u", a->index, vname, d->offset, d->offset & 4095);
         return false;
      }

      const struct rwa_vertex_layout *l = &shape->vertex_layout[d->buffer_index];
      const char *sf = step_function_name(l->step_function);
      unsigned rate = l->step_rate ? l->step_rate : 1;
      unsigned divisor = 0;
      unsigned stride = l->stride;

      if (!sf) {
         say(why, why_size, "buffer index %u of %s's vertex descriptor has step function "
                            "%u, which is not one of MTLVertexStepFunction's five",
             d->buffer_index, vname, l->step_function);
         return false;
      }
      switch (l->step_function) {
      case 0:   /* Constant: every vertex and every instance reads element 0 */
         stride = 0;
         break;
      case 1:   /* PerVertex */
         if (rate != 1) {
            say(why, why_size, "buffer index %u of %s's vertex descriptor steps per "
                               "vertex at a rate of %u: Gallium has a divisor for "
                               "instances and nothing to express a rate over vertices "
                               "with", d->buffer_index, vname, rate);
            return false;
         }
         out->per_vertex |= 1u << d->buffer_index;
         break;
      case 2:   /* PerInstance: Gallium's instance_divisor exactly */
         divisor = rate;
         break;
      default:
         say(why, why_size, "buffer index %u of %s's vertex descriptor steps with %s, "
                            "which is tessellation: there is no pipe_vertex_element "
                            "field for it and no tessellation stage in this port",
             d->buffer_index, vname, sf);
         return false;
      }
      if (stride > 4095) {

         say(why, why_size, "buffer index %u of %s's vertex descriptor has a stride of "
                            "%u bytes, and a6xx's vertex fetch stride is twelve bits "
                            "(4095)", d->buffer_index, vname, stride);
         return false;
      }
      if (l->step_function != 0 && stride == 0) {
         say(why, why_size, "buffer index %u of %s's vertex descriptor steps with %s and "
                            "has a stride of 0, so every vertex would read the same "
                            "element: that is what %s is for", d->buffer_index, vname,
             sf, step_function_name(0));
         return false;
      }
      if (stride && (size_t)d->offset + f->bytes > stride) {
         say(why, why_size, "vertex attribute %u of %s is %s at offset %u of a %u-byte "
                            "element, so it reads %u bytes of the next vertex", a->index,
             vname, f->name, d->offset, stride,
             (unsigned)((size_t)d->offset + f->bytes - stride));
         return false;
      }

      out->element[loc] = (struct pipe_vertex_element){
         .src_format = f->pipe,
         .src_offset = (uint16_t)d->offset,
         .src_stride = stride,
         .vertex_buffer_index = d->buffer_index,
         .instance_divisor = divisor,
      };
      out->stream_mask |= 1u << d->buffer_index;
      out->stream_count = MAX2(out->stream_count, d->buffer_index + 1);
      out->stride[d->buffer_index] = stride;
      out->bytes[d->buffer_index] = MAX2(out->bytes[d->buffer_index],
                                         d->offset + f->bytes);
   }

   /* Metal's one buffer table, which both -setVertexBuffer: and a [[buffer(n)]] argument
    * read out of, so an index is a stream or an argument and never both. The frontend
    * knows which indices the module declares; this is where the two sets meet.
    */
   for (unsigned i = 0; i < vinfo->num_resources; i++) {
      const struct air_resource *r = &vinfo->resources[i];
      if (r->kind != AIR_RESOURCE_CONSTANT_BUFFER && r->kind != AIR_RESOURCE_DEVICE_BUFFER)
         continue;
      if (r->index < RWA_MAX_VERTEX_BUFFERS && (out->stream_mask & (1u << r->index))) {
         say(why, why_size, "buffer index %u is a vertex stream in this descriptor and "
                            "%s reads it as [[buffer(%u)]] (%s): Metal has one table "
                            "behind -setVertexBuffer:offset:atIndex: and an index can be "
                            "a stream or an argument, not both", r->index, vname,
             r->index, r->name ? r->name : "unnamed");
         return false;
      }
   }

   /* The placeholder's buffer index, chosen after the real ones are known: one past
    * Metal's highest, so it can never collide with a stream or an argument, and the draw
    * binds this library's quad there.
    */
   if (out->count) {
      bool placeholder = false;
      for (unsigned i = 0; i < out->count; i++)
         placeholder = placeholder ||
                       out->element[i].vertex_buffer_index == RWA_MAX_VERTEX_BUFFERS;
      if (placeholder)
         out->stream_count = MAX2(out->stream_count, RWA_MAX_VERTEX_BUFFERS + 1);
   }
   return true;
}

// Gallium owns each graphics shader's NIR clone; pipeline metadata lives under mem_ctx.
struct rwa_render {
   struct rwa_device *device;
   void *mem_ctx;

   struct air_shader_info finfo;
   struct air_shader_info vinfo;      /* valid only when a vertex module was supplied */
   bool generated_vertex;

   struct rwa_render_shape shape;

   /* the fragment and (real) vertex texture slots and the samplers each stage declares
    * for itself, kept with the pipeline like rwa_compute's
    */
   struct rwa_slot frag_slots[RWA_MAX_TEXTURES];
   struct rwa_slot vert_slots[RWA_MAX_TEXTURES];
   void *frag_own_sampler[RWA_MAX_TEXTURES];
   void *vert_own_sampler[RWA_MAX_TEXTURES];
   bool frag_compare_sampler[RWA_MAX_TEXTURES];
   bool vert_compare_sampler[RWA_MAX_TEXTURES];

   /* the compiled state, made once: a render pipeline has a fixed shape, so unlike a
    * compute state there is no threadgroup size to recompile for
    */
   void *vs_cso, *fs_cso;
   void *blend, *dsa, *rast, *velem;
   struct pipe_rasterizer_state raster;
   struct pipe_resource *vbuf;        /* the full-screen quad, for the generated stage */

   struct rwa_vertex_state vstate;
};

/* Clone, finalise and compile one stage, handing the driver a copy it may steal. The
 * clone is not freed on failure, for compute_state_for's reason: a driver that refused
 * it may or may not have taken it, and neither driver in this build reaches this (both
 * return a state object and report a bad shader later, at the draw).
 */
static void *
make_stage_cso(struct rwa_device *device, nir_shader *nir, char *why, size_t why_size)
{
   nir_shader *clone = nir_shader_clone(NULL, nir);
   if (!clone) {
      say(why, why_size, "out of memory compiling a shader stage");
      return NULL;
   }
   finalize_for_gallium(clone, device);

   struct pipe_shader_state templ = { .type = PIPE_SHADER_IR_NIR, .ir.nir = clone };
   struct pipe_context *pipe = device->pipe;
   void *cso = nir->info.stage == MESA_SHADER_VERTEX
                  ? pipe->create_vs_state(pipe, &templ)
                  : pipe->create_fs_state(pipe, &templ);
   if (!cso)
      say(why, why_size, "%s would not compile the %s stage",
          device->screen->get_name(device->screen),
          nir->info.stage == MESA_SHADER_VERTEX ? "vertex" : "fragment");
   return cso;
}

/*
 * Whether the fragment shader stores to [[depth]], which decides what a depth
 * attachment ends up holding: the interpolated z, or whatever the shader computed.
 *
 * A declaration is not enough and that is the whole point of walking the stores. Both
 * of Apple's depth shaders declare a colour output and never store to it
 * (texturedFragment2DDepth returns {undef, depth}), so a shader's variables say what it
 * might write and only its stores say what it does -- air_run makes the same walk for
 * the colour side and refuses to read back an attachment nothing stored to.
 */
/* Removes every store to [[depth]] (and the variable) and says how many colour stores remain. */
static unsigned
strip_depth_stores(nir_shader *fs)
{
   unsigned colour = 0;
   nir_foreach_function_impl(impl, fs) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_store_deref)
               continue;
            nir_deref_instr *d = nir_src_as_deref(in->src[0]);
            if (!d || d->deref_type != nir_deref_type_var || d->var->data.mode != nir_var_shader_out)
               continue;
            if (d->var->data.location == FRAG_RESULT_DEPTH)
               nir_instr_remove(instr);
            else if (d->var->data.location >= FRAG_RESULT_DATA0)
               colour++;
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   nir_foreach_shader_out_variable_safe(var, fs)
      if (var->data.location == FRAG_RESULT_DEPTH)
         exec_node_remove(&var->node);
   NIR_PASS(_, fs, nir_opt_dce);
   return colour;
}

static bool
fragment_writes_depth(nir_shader *fs)
{
   nir_foreach_function_impl(impl, fs) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_store_deref)
               continue;
            nir_deref_instr *d = nir_src_as_deref(in->src[0]);
            if (d && d->deref_type == nir_deref_type_var &&
                d->var->data.location == FRAG_RESULT_DEPTH)
               return true;
         }
      }
   }
   return false;
}

static bool
vertex_reads_attributes(nir_shader *vs)
{
   nir_foreach_variable_with_modes(var, vs, nir_var_shader_in)
      return true;
   return false;
}

/*
 * THE SHAPE OF THE TWO STRUCTS THE METAL DRIVER TYPES OUT BY HAND, stated here as
 * numbers so that an edit to one side alone fails to build on that side.
 *
 * The same four numbers are asserted in userland/src/hkmetal.m against ITS
 * definitions. Neither file can see the other's structs, so this is not a comparison --
 * it is two independent statements of one agreement, which is the most a hand-copied
 * struct admits of. This port has paid twice for getting it wrong: a primitive type that
 * arrived as 1871292816, and struct air_resource growing by eight bytes so that every
 * resource after the first was read eight bytes early.
 *
 * The OFFSETS are asserted as well as the sizes, and that is the point: the discipline
 * is that a new field goes on the END, and a field inserted in the middle keeps the size
 * while moving everything after it -- which is the failure that leaves no trace. The
 * blend state took rwa_render_shape from 792 bytes to 1052 (260 bytes at offset 792,
 * nothing above it moved) and rwa_render_info from 108 to 116 (8 bytes at offset 108).
 */
static_assert(sizeof(struct rwa_color_blend) == 32 &&
                 sizeof(struct rwa_render_shape) == 1056 &&
                 offsetof(struct rwa_render_shape, vertex_attribute) == 48 &&
                 offsetof(struct rwa_render_shape, vertex_layout) == 420 &&
                 offsetof(struct rwa_render_shape, color_blend) == 792 &&
                 offsetof(struct rwa_render_shape, color_blend_count) == 1048,
              "struct rwa_render_shape is not the shape hkmetal.m asserts: a field "
              "was added in the middle, or only one of the two copies was rebuilt");
static_assert(sizeof(struct rwa_render_info) == 116 &&
                 offsetof(struct rwa_render_info, vertex_argbuf_mask) == 100 &&
                 offsetof(struct rwa_render_info, blend_enabled_mask) == 108,
              "struct rwa_render_info is not the shape hkmetal.m asserts, and this "
              "one the LIBRARY writes into: a driver with a shorter one is overrun");

/* MTLBlendFactor, spelled out so a refusal names what the caller passed rather than
 * printing a number at them. */
static const char *
blend_factor_name(unsigned f)
{
   static const char *const names[] = {
      "MTLBlendFactorZero", "MTLBlendFactorOne",
      "MTLBlendFactorSourceColor", "MTLBlendFactorOneMinusSourceColor",
      "MTLBlendFactorSourceAlpha", "MTLBlendFactorOneMinusSourceAlpha",
      "MTLBlendFactorDestinationColor", "MTLBlendFactorOneMinusDestinationColor",
      "MTLBlendFactorDestinationAlpha", "MTLBlendFactorOneMinusDestinationAlpha",
      "MTLBlendFactorSourceAlphaSaturated",
      "MTLBlendFactorBlendColor", "MTLBlendFactorOneMinusBlendColor",
      "MTLBlendFactorBlendAlpha", "MTLBlendFactorOneMinusBlendAlpha",
      "MTLBlendFactorSource1Color", "MTLBlendFactorOneMinusSource1Color",
      "MTLBlendFactorSource1Alpha", "MTLBlendFactorOneMinusSource1Alpha",
   };
   return f < ARRAY_SIZE(names) ? names[f] : NULL;
}

static const char *
blend_operation_name(unsigned op)
{
   static const char *const names[] = {
      "MTLBlendOperationAdd", "MTLBlendOperationSubtract",
      "MTLBlendOperationReverseSubtract", "MTLBlendOperationMin",
      "MTLBlendOperationMax",
   };
   return op < ARRAY_SIZE(names) ? names[op] : NULL;
}

/* The factors this library cannot serve, and WHY each one -- the reason differs, and
 * "unsupported" would hide which of the two it is. Returns NULL for a factor that is
 * served. */
static const char *
blend_factor_refusal(unsigned f)
{
   if (f >= 15 && f <= 18)
      /* Deliberately short: `why` is 512 bytes here and in the driver, and the prefix
       * naming the field takes some of it, so a longer sentence would arrive truncated
       * -- which is how a refusal stops being evidence. The argument in full is in
       * air_metal.h's refusal list.
       */
      return "one of Metal's SOURCE 1 factors: dual-source blending reads a SECOND "
             "fragment output at [[color(0), index(1)]], and neither this contract nor "
             "this frontend carries one -- air_shader_info has one colour per target and "
             "names no index. The gap is this library's, not a6xx's: freedreno reports "
             "one dual-source target";
   return NULL;
}

/*
 * MTLBlendFactor as pipe_blendfactor. The table above says what a cast would have done
 * with each row.
 */
static bool
blend_factor_from_metal(unsigned f, bool alpha_channel, unsigned *out, const char *what,
                        char *why, size_t why_size)
{
   static const unsigned factor[] = {
      PIPE_BLENDFACTOR_ZERO,               /* MTLBlendFactorZero                     0 */
      PIPE_BLENDFACTOR_ONE,                /* ...One                                 1 */
      PIPE_BLENDFACTOR_SRC_COLOR,          /* ...SourceColor                         2 */
      PIPE_BLENDFACTOR_INV_SRC_COLOR,      /* ...OneMinusSourceColor                 3 */
      PIPE_BLENDFACTOR_SRC_ALPHA,          /* ...SourceAlpha                         4 */
      PIPE_BLENDFACTOR_INV_SRC_ALPHA,      /* ...OneMinusSourceAlpha                 5 */
      PIPE_BLENDFACTOR_DST_COLOR,          /* ...DestinationColor                    6 */
      PIPE_BLENDFACTOR_INV_DST_COLOR,      /* ...OneMinusDestinationColor            7 */
      PIPE_BLENDFACTOR_DST_ALPHA,          /* ...DestinationAlpha                    8 */
      PIPE_BLENDFACTOR_INV_DST_ALPHA,      /* ...OneMinusDestinationAlpha            9 */
      PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE, /* ...SourceAlphaSaturated               10 */
      PIPE_BLENDFACTOR_CONST_COLOR,        /* ...BlendColor            11 */
      PIPE_BLENDFACTOR_INV_CONST_COLOR,    /* ...OneMinusBlendColor    12 */
      PIPE_BLENDFACTOR_CONST_ALPHA,        /* ...BlendAlpha            13 */
      PIPE_BLENDFACTOR_INV_CONST_ALPHA,    /* ...OneMinusBlendAlpha    14 */
      PIPE_BLENDFACTOR_SRC1_COLOR,         /* ...Source1Color          15  REFUSED */
      PIPE_BLENDFACTOR_INV_SRC1_COLOR,     /* ...OneMinusSource1Color  16  REFUSED */
      PIPE_BLENDFACTOR_SRC1_ALPHA,         /* ...Source1Alpha          17  REFUSED */
      PIPE_BLENDFACTOR_INV_SRC1_ALPHA,     /* ...OneMinusSource1Alpha  18  REFUSED */
   };
   if (f >= ARRAY_SIZE(factor)) {
      say(why, why_size, "%s is %u, which is not one of MTLBlendFactor's nineteen values",
          what, f);
      return false;
   }
   const char *no = blend_factor_refusal(f);
   if (no) {
      say(why, why_size, "%s is %s, %s", what, blend_factor_name(f), no);
      return false;
   }

   if (alpha_channel && f == 10 /* MTLBlendFactorSourceAlphaSaturated */) {
      say(why, why_size, "%s is MTLBlendFactorSourceAlphaSaturated, and the two "
                         "specifications disagree about what that means for the ALPHA "
                         "channel: GL (and softpipe, sp_quad_blend.c) define the alpha "
                         "factor as 1 where Metal's own equation gives min(As, 1 - Ad) "
                         "for all four channels. It is served for the RGB factors, where "
                         "they agree. Nothing on this device says which the Adreno's "
                         "blender does", what);
      return false;
   }
   *out = factor[f];
   return true;
}

/*
 * MTLBlendOperation as pipe_blend_func. The identity, written out rather than cast.
 */
static bool
blend_operation_from_metal(unsigned op, unsigned *out, const char *what, char *why,
                           size_t why_size)
{
   static const unsigned func[] = {
      PIPE_BLEND_ADD,              /* MTLBlendOperationAdd             0 */
      PIPE_BLEND_SUBTRACT,         /* ...Subtract                      1 */
      PIPE_BLEND_REVERSE_SUBTRACT, /* ...ReverseSubtract               2 */
      PIPE_BLEND_MIN,              /* ...Min                           3 */
      PIPE_BLEND_MAX,              /* ...Max                           4 */
   };
   if (op >= ARRAY_SIZE(func)) {
      say(why, why_size, "%s is %u, which is not one of MTLBlendOperation's five values",
          what, op);
      return false;
   }
   *out = func[op];
   return true;
}

/*
 * MTLColorWriteMask as Gallium's colormask: FOUR BITS IN THE OTHER ORDER.
 *
 * Written as a table over all sixteen masks and not as four shifts, so that what it does
 * can be read rather than worked out -- and so that the four palindromes (0x0, 0x6, 0x9,
 * 0xf), which are the masks a cast gets right and therefore the masks a careless test
 * would be built out of, are visible as the exceptions they are.
 */
static bool
color_write_mask_from_metal(unsigned m, unsigned *out, const char *what, char *why,
                            size_t why_size)
{
   static const unsigned mask[16] = {
      /* Metal 0x0 None        */ 0,
      /* Metal 0x1 A           */ PIPE_MASK_A,
      /* Metal 0x2 B           */ PIPE_MASK_B,
      /* Metal 0x3 B|A         */ PIPE_MASK_B | PIPE_MASK_A,
      /* Metal 0x4 G           */ PIPE_MASK_G,
      /* Metal 0x5 G|A         */ PIPE_MASK_G | PIPE_MASK_A,
      /* Metal 0x6 G|B         */ PIPE_MASK_G | PIPE_MASK_B,
      /* Metal 0x7 G|B|A       */ PIPE_MASK_G | PIPE_MASK_B | PIPE_MASK_A,
      /* Metal 0x8 R           */ PIPE_MASK_R,
      /* Metal 0x9 R|A         */ PIPE_MASK_R | PIPE_MASK_A,
      /* Metal 0xa R|B         */ PIPE_MASK_R | PIPE_MASK_B,
      /* Metal 0xb R|B|A       */ PIPE_MASK_R | PIPE_MASK_B | PIPE_MASK_A,
      /* Metal 0xc R|G         */ PIPE_MASK_R | PIPE_MASK_G,
      /* Metal 0xd R|G|A       */ PIPE_MASK_R | PIPE_MASK_G | PIPE_MASK_A,
      /* Metal 0xe R|G|B       */ PIPE_MASK_R | PIPE_MASK_G | PIPE_MASK_B,
      /* Metal 0xf All         */ PIPE_MASK_RGBA,
   };
   if (m > 0xf) {
      say(why, why_size, "%s is 0x%x, and MTLColorWriteMask is four bits "
                         "(MTLColorWriteMaskAll is 0xf)", what, m);
      return false;
   }
   *out = mask[m];
   return true;
}

/*
 * The three tables' own shape, asserted at run time rather than trusted.
 *
 * Every claim here is about THIS file and is decidable here, which is what makes it
 * worth the cycles: the factor table has one row per Metal value, each one-minus row is
 * its plain row with Gallium's invert bit set, the operation table is the identity, and
 * the mask table is the bit-reversal of its index. A row deleted, duplicated or
 * transposed by hand breaks one of those, and the library then refuses to open a device
 * at all instead of drawing with a table nobody checked.
 *
 * It does NOT check that Apple's numbering is what the left column says. Nothing on this
 * machine can: see the comment at the top of this section for how that half is
 * corroborated.
 */
static bool
blend_tables_are_shaped_right(char *why, size_t why_size)
{
   unsigned plain, inverted, got;
   char ignored[8];

   /* nineteen factors, and the one-minus of each plain factor is the plain one with
    * Gallium's invert bit set. Metal pairs them adjacently from One onwards: 1/0 is
    * One/Zero (Zero IS the one-minus of One in Gallium's construction), then 2/3, 4/5,
    * 6/7, 8/9.
    */
   static const unsigned pair[][2] = { { 1, 0 }, { 2, 3 }, { 4, 5 }, { 6, 7 }, { 8, 9 } };
   for (unsigned i = 0; i < ARRAY_SIZE(pair); i++) {
      if (!blend_factor_from_metal(pair[i][0], false, &plain, "", ignored,
                                   sizeof(ignored)) ||
          !blend_factor_from_metal(pair[i][1], false, &inverted, "", ignored,
                                   sizeof(ignored)) ||
          (plain | PIPE_BLENDFACTOR_INVERT_BIT) != inverted ||
          util_blendfactor_is_inverted((enum pipe_blendfactor)plain) ||
          !util_blendfactor_is_inverted((enum pipe_blendfactor)inverted)) {
         say(why, why_size, "the blend factor table is wrong: MTLBlendFactor %u and %u "
                            "are not a factor and its one-minus form", pair[i][0],
             pair[i][1]);
         return false;
      }
   }
   if (blend_factor_from_metal(19, false, &plain, "", ignored, sizeof(ignored)) ||
       !blend_factor_name(18) || blend_factor_name(19)) {
      say(why, why_size, "the blend factor table is not nineteen values wide");
      return false;
   }
   /* the five operations, the identity */
   for (unsigned op = 0; op < 5; op++) {
      if (!blend_operation_from_metal(op, &got, "", ignored, sizeof(ignored)) ||
          got != op || !blend_operation_name(op)) {
         say(why, why_size, "the blend operation table is wrong at MTLBlendOperation %u",
             op);
         return false;
      }
   }
   if (blend_operation_from_metal(5, &got, "", ignored, sizeof(ignored)) ||
       blend_operation_name(5)) {
      say(why, why_size, "the blend operation table is not five values wide");
      return false;
   }
   /* and the write mask: the reversal of the nibble, every one of the sixteen */
   for (unsigned m = 0; m <= 0xf; m++) {
      unsigned want = ((m & 0x8) ? PIPE_MASK_R : 0) | ((m & 0x4) ? PIPE_MASK_G : 0) |
                      ((m & 0x2) ? PIPE_MASK_B : 0) | ((m & 0x1) ? PIPE_MASK_A : 0);
      if (!color_write_mask_from_metal(m, &got, "", ignored, sizeof(ignored)) ||
          got != want) {
         say(why, why_size, "the colour write mask table is wrong at MTLColorWriteMask "
                            "0x%x: it gives 0x%x where the reversal of the nibble is "
                            "0x%x", m, got, want);
         return false;
      }
   }
   if (color_write_mask_from_metal(0x10, &got, "", ignored, sizeof(ignored))) {
      say(why, why_size, "the colour write mask table accepts a fifth bit");
      return false;
   }
   return true;
}

static bool
rt_blend_equal(const struct pipe_rt_blend_state *a, const struct pipe_rt_blend_state *b)
{
   return a->blend_enable == b->blend_enable && a->rgb_func == b->rgb_func &&
          a->rgb_src_factor == b->rgb_src_factor &&
          a->rgb_dst_factor == b->rgb_dst_factor && a->alpha_func == b->alpha_func &&
          a->alpha_src_factor == b->alpha_src_factor &&
          a->alpha_dst_factor == b->alpha_dst_factor && a->colormask == b->colormask;
}

/*
 * THE WHOLE BLEND STATE, from the shape's `color_blend[]` to one pipe_blend_state.
 *
 * `color_blend_count` of 0 is a shape that carries no blend state, and it produces
 * EXACTLY what this library made before these fields existed:
 * `{ .rt[0].colormask = PIPE_MASK_RGBA }`. Every draw of the corpus, every pixel-compared
 * fragment shader and every one of air_metal_test's own designated initialisers is that
 * case, so the proven path is not merely preserved, it is the same struct.
 */
static bool
blend_state_from_metal(const struct rwa_render_shape *shape, struct pipe_screen *screen,
                       struct pipe_blend_state *out, unsigned *enabled_mask,
                       unsigned *write_masks, char *why, size_t why_size)
{
   *out = (struct pipe_blend_state){ .rt[0].colormask = PIPE_MASK_RGBA };
   *enabled_mask = 0;
   *write_masks = 0;

   if (shape->color_blend_count == 0) {
      /* The state every draw before now used, and the mask reported for it is the
       * PIPE_MASK_RGBA actually programmed on render target 0 -- which governs them all
       * with independent blending off.
       */
      for (unsigned i = 0; i < shape->color_count && i < 8; i++)
         *write_masks |= PIPE_MASK_RGBA << (4 * i);
      return true;
   }
   if (shape->color_blend_count < shape->color_count) {
      say(why, why_size, "this pipeline has %u colour attachment%s and blend state for "
                         "only %u: the attachment%s after that would silently draw with "
                         "blending off and all four channels written, which is what a "
                         "struct filled in only as far as the caller cared about looks "
                         "like", shape->color_count, shape->color_count == 1 ? "" : "s",
          shape->color_blend_count, shape->color_count - shape->color_blend_count == 1
                                       ? "" : "s");
      return false;
   }
   if (shape->color_blend_count > 8) {
      say(why, why_size, "blend state for %u colour attachments, and Metal's descriptor "
                         "has eight", shape->color_blend_count);
      return false;
   }

   out->max_rt = shape->color_count ? shape->color_count - 1 : 0;

   for (unsigned i = 0; i < shape->color_count; i++) {
      const struct rwa_color_blend *b = &shape->color_blend[i];
      struct pipe_rt_blend_state *rt = &out->rt[i];
      char what[160];
      unsigned v;

      snprintf(what, sizeof(what), "colour attachment %u's writeMask", i);
      if (!color_write_mask_from_metal(b->write_mask, &v, what, why, why_size))
         return false;
      rt->colormask = v;
      *write_masks |= v << (4 * i);

      if (!b->blending_enabled) {
         /*
          * AND NOTHING ELSE OF THIS ENTRY IS READ, which is Metal's own rule -- with
          * blending disabled the source replaces the destination and the factors and
          * operations are not consulted -- and on this device it is also the difference
          * between a correct home screen and a doubly blended one.
          *
          * 504 of the 1079 pipelines in this device's own CoreAnimation archive blend
          * INSIDE THE FRAGMENT SHADER and leave this descriptor untouched, at Apple's
          * defaults: source factor One, write mask 0xf, both operations Add. Every one of
          * those fields is non-zero, so any rule of the form "some field is set,
          * therefore this descriptor means to blend" would enable the blender for all
          * 504 and blend them twice. `blendingEnabled` is the only field that says so,
          * and a refusal over a factor such a pipeline was never going to use would
          * refuse a perfectly legal one.
          */
         rt->blend_enable = 0;
         continue;
      }

      const struct rwa_pixel_format *pf = pixel_format(shape->color_format[i]);
      if (pf && util_format_is_pure_integer(pf->pipe)) {
         say(why, why_size, "colour attachment %u is %s and this pipeline enables "
                            "blending on it: a blend equation over integers has no "
                            "defined meaning in Metal, in GL or in Vulkan", i, pf->name);
         return false;
      }

      rt->blend_enable = 1;
      *enabled_mask |= 1u << i;

      snprintf(what, sizeof(what), "colour attachment %u's rgbBlendOperation", i);
      if (!blend_operation_from_metal(b->rgb_blend_operation, &v, what, why, why_size))
         return false;
      rt->rgb_func = v;
      snprintf(what, sizeof(what), "colour attachment %u's alphaBlendOperation", i);
      if (!blend_operation_from_metal(b->alpha_blend_operation, &v, what, why, why_size))
         return false;
      rt->alpha_func = v;

      snprintf(what, sizeof(what), "colour attachment %u's sourceRGBBlendFactor", i);
      if (!blend_factor_from_metal(b->source_rgb_blend_factor, false, &v, what, why,
                                   why_size))
         return false;
      rt->rgb_src_factor = v;
      snprintf(what, sizeof(what), "colour attachment %u's destinationRGBBlendFactor", i);
      if (!blend_factor_from_metal(b->destination_rgb_blend_factor, false, &v, what, why,
                                   why_size))
         return false;
      rt->rgb_dst_factor = v;
      snprintf(what, sizeof(what), "colour attachment %u's sourceAlphaBlendFactor", i);
      if (!blend_factor_from_metal(b->source_alpha_blend_factor, true, &v, what, why,
                                   why_size))
         return false;
      rt->alpha_src_factor = v;
      snprintf(what, sizeof(what), "colour attachment %u's destinationAlphaBlendFactor",
               i);
      if (!blend_factor_from_metal(b->destination_alpha_blend_factor, true, &v, what, why,
                                   why_size))
         return false;
      rt->alpha_dst_factor = v;

      for (unsigned half = 0; half < 2; half++) {
         unsigned op = half ? rt->alpha_func : rt->rgb_func;
         unsigned sf = half ? rt->alpha_src_factor : rt->rgb_src_factor;
         unsigned df = half ? rt->alpha_dst_factor : rt->rgb_dst_factor;
         unsigned msf = half ? b->source_alpha_blend_factor : b->source_rgb_blend_factor;
         unsigned mdf = half ? b->destination_alpha_blend_factor
                             : b->destination_rgb_blend_factor;

         if ((op != PIPE_BLEND_MIN && op != PIPE_BLEND_MAX) ||
             (sf == PIPE_BLENDFACTOR_ONE && df == PIPE_BLENDFACTOR_ONE))
            continue;
         say(why, why_size, "colour attachment %u's %sBlendOperation is %s and its "
                            "factors are %s and %s: Metal's equation multiplies by the "
                            "factors and then takes the minimum or maximum, GL ignores "
                            "the factors for these two operations entirely, and the two "
                            "readings differ unless both factors are "
                            "MTLBlendFactorOne -- which is served, and is the only form "
                            "a maximum-blend is written in", i,
             half ? "alpha" : "rgb",
             blend_operation_name(half ? b->alpha_blend_operation
                                       : b->rgb_blend_operation),
             blend_factor_name(msf), blend_factor_name(mdf));
         return false;
      }

      /*
       * A format with no alpha channel, and this is a FIX-UP rather than a refusal
       * because both APIs agree on what it means: an attachment that stores no alpha
       * reads as alpha = 1 on the destination side. Gallium has the conversion by name
       * (util_blend_dst_alpha_to_one, src/util/blend.h: DST_ALPHA becomes ONE and
       * INV_DST_ALPHA becomes ZERO) and it is applied here, where the format is known,
       * rather than left to a driver that may or may not do it -- on a surface with no
       * alpha the undisturbed factor reads whatever the hardware keeps in those bits,
       * which on an RGBX surface is not 1 and not reliably 0 either.
       */
      if (pf && !util_format_has_alpha(pf->pipe)) {
         rt->rgb_dst_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->rgb_dst_factor);
         rt->rgb_src_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->rgb_src_factor);
         rt->alpha_dst_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->alpha_dst_factor);
         rt->alpha_src_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->alpha_src_factor);
      }
   }

   bool differ = false;
   for (unsigned i = 1; i < shape->color_count; i++)
      differ = differ || !rt_blend_equal(&out->rt[i], &out->rt[0]);
   if (differ) {
      bool enable = screen->caps.indep_blend_enable;
      bool func = screen->caps.indep_blend_func;
      if (!enable || !func) {
         say(why, why_size, "this pipeline's %u colour attachments do not all ask for "
                            "the same blend state, and %s reports %s: with independent "
                            "blending off Gallium reads render target 0's state for "
                            "every attachment, so the others would silently blend with "
                            "the first one's equation", shape->color_count,
             screen->get_name(screen),
             !enable ? "no independent blend enable at all"
                     : "independent enables but a single blend equation");
         return false;
      }
      out->independent_blend_enable = 1;
   }
   return true;
}

/* Chlorophyll: an unsized constant pointer (no air.buffer_size) whose every read has a constant offset is given the exact
 * size it reads, so the upload a misaligned binding needs copies those bytes and not a 4 KB cap (CoreAnimation's
 * texture_matrix reads 16, lod_bias 4, and the copies were the largest cost left in the Metal compositor). A pointer read
 * at a computed offset keeps size 0 and the cap. */
static void
size_unsized_constants(nir_shader *nir, struct air_shader_info *info)
{
   /* Chlorophyll: a computed offset is bounded with NIR's range analysis where it can be (an index clamped or masked
    * by the shader, a loop counter): the binding then uploads up to that bound instead of the 4 KB cap. */
   static const nir_unsigned_upper_bound_config ub_cfg = {
      .min_subgroup_size = 1, .max_subgroup_size = 128, .max_workgroup_invocations = 1024,
      .max_workgroup_count = { 65535, 65535, 65535 }, .max_workgroup_size = { 1024, 1024, 64 },
      .vertex_attrib_max = { [0 ... 31] = UINT32_MAX },
   };
   struct hash_table *range_ht = NULL;
   for (unsigned i = 0; i < info->num_resources; i++) {
      struct air_resource *r = &info->resources[i];
      if (r->kind != AIR_RESOURCE_CONSTANT_BUFFER || r->size)
         continue;
      unsigned end = 0;
      bool bounded = true;
      nir_foreach_function_impl(impl, nir) {
         nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
               if (instr->type != nir_instr_type_intrinsic)
                  continue;
               nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
               if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0]) ||
                   nir_src_as_uint(in->src[0]) != r->index)
                  continue;
               unsigned bytes = in->def.num_components * in->def.bit_size / 8;
               if (!nir_src_is_const(in->src[1])) {
                  if (!range_ht)
                     range_ht = _mesa_pointer_hash_table_create(NULL);
                  uint32_t ub = nir_unsigned_upper_bound(nir, range_ht, nir_get_scalar(in->src[1].ssa, 0), &ub_cfg);
                  if (ub >= 65536) {
                     bounded = false;
                     continue;
                  }
                  end = MAX2(end, ub + bytes);
                  continue;
               }
               unsigned e = (unsigned)nir_src_as_uint(in->src[1]) + bytes;
               end = MAX2(end, e);
            }
         }
      }
      if (bounded && end)
         r->size = end;
      else if (bounded)
         r->size = 4;   /* never read by this stage (CoreAnimation binds its uniforms to both): not the 4 KB cap */
   }
   if (range_ht)
      _mesa_hash_table_destroy(range_ht, NULL);
}

#define CB_DELTA_SLOT 15
static void
add_cb_deltas(nir_shader *nir, struct air_shader_info *info)
{
   static int on = -1;
   if (on < 0)
      on = !(getenv("RWA_CB_DELTA") && getenv("RWA_CB_DELTA")[0] == '0');
   unsigned mask = 0;
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      if (r->kind != AIR_RESOURCE_CONSTANT_BUFFER)
         continue;
      if (r->index >= CB_DELTA_SLOT)
         return;                 /* the slot is the shader's own (or past it): keep the copying path */
      if (!r->size)
         mask |= 1u << r->index;
   }
   if (!on || !mask)
      return;
   nir_foreach_function_impl(impl, nir) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0]))
               continue;
            unsigned idx = nir_src_as_uint(in->src[0]);
            if (idx >= 32 || !(mask & (1u << idx)))
               continue;
            b.cursor = nir_before_instr(instr);
            nir_def *delta = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, CB_DELTA_SLOT), nir_imm_int(&b, 4 * idx),
                                          .align_mul = 4, .align_offset = 0, .range_base = 0, .range = 64);
            nir_def *off = nir_iadd(&b, in->src[1].ssa, delta);
            nir_src_rewrite(&in->src[1], off);
            /* the delta is a multiple of 4, so the load is only known 4-aligned now */
            if (nir_intrinsic_align_mul(in) > 4) {
               nir_intrinsic_set_align_mul(in, 4);
               nir_intrinsic_set_align_offset(in, nir_intrinsic_align_offset(in) % 4);
            }
            nir_intrinsic_set_range_base(in, 0);
            nir_intrinsic_set_range(in, ~0);
         }
      }
      nir_metadata_preserve(impl, nir_metadata_control_flow);
   }
   nir->info.num_ubos = MAX2(nir->info.num_ubos, CB_DELTA_SLOT + 1);
   info->cb_delta_mask = mask;
   info->cb_delta_ubo = CB_DELTA_SLOT + 1;
}

struct rwa_render *
rwa_render_create(struct rwa_device *device,
                  const void *vertex_bitcode, size_t vertex_size,
                  const char *vertex_entry,
                  const void *fragment_bitcode, size_t fragment_size,
                  const char *fragment_entry,
                  const struct rwa_render_shape *shape,
                  struct rwa_render_info *info, char *why, size_t why_size)
{
   if (!shape) {
      say(why, why_size, "a render pipeline with no attachment description");
      return NULL;
   }
   if (fragment_bitcode && fragment_size < 4) {
      say(why, why_size, "%zu bytes is not a fragment shader module", fragment_size);
      return NULL;
   }
   /* No colour attachment is allowed only with a depth one, which is Metal's own rule
    * (a depth-only pass is a shadow map) and is the one case where a draw that writes
    * no colour still produces something a caller can read. Without either there is
    * nothing for the fragment shader to write at all, and the draw would "succeed"
    * having left no mark.
    */
   if (shape->color_count == 0 && shape->depth_format == 0 && shape->stencil_format == 0) {
      say(why, why_size, "a render pipeline with no colour attachments and no depth "
                         "attachment: there would be nothing for the fragment shader to "
                         "write");
      return NULL;
   }
   if (shape->color_count > PIPE_MAX_COLOR_BUFS) {
      say(why, why_size, "%u colour attachments, more than the %u this GPU can bind",
          shape->color_count, (unsigned)PIPE_MAX_COLOR_BUFS);
      return NULL;
   }
   /*
    * The pass's sample count. Metal's own MTLRenderPipelineDescriptor.sampleCount
    * defaults to 1, and 0 here is a caller's struct filled in only as far as it cared
    * about, so both mean one sample per pixel.
    *
    * Above one, every attachment of the pass is a multisample texture of exactly this
    * count. That is Metal's rule (the pipeline's sampleCount must be the attachments')
    * and Gallium's too, in a way worth knowing: a framebuffer's sample count is read
    * back off the attachment's own resource and NOT from pipe_framebuffer_state.samples,
    * which util_framebuffer_get_num_samples looks at only when there is no attachment
    * at all. So the agreement is checked here and at the draw rather than being carried
    * in the framebuffer state.
    *
    * What a multisample pass is FOR here is the only thing that fills a multisample
    * texture, in Metal or on this GPU: rendering into one. Nothing writes one from the
    * processor (rwa_texture_write says why at length), so a pass like this is how the
    * six multisample fragment shaders of AppleMetalGLRenderer get something defined to
    * read.
    */
   unsigned samples = shape->sample_count ? shape->sample_count : 1;
   // Separate depth and stencil attachments are rendered through a combined surface.
   unsigned zs_format = shape->depth_format && shape->stencil_format ? 260 :
      shape->depth_format ? shape->depth_format : shape->stencil_format;
   if (zs_format) {
      const struct rwa_pixel_format *fmt = pixel_format(zs_format);
      if (!fmt) {
         say(why, why_size, "the depth/stencil attachment: pixel format %u is %s", zs_format,
             pixel_format_refusal(zs_format));
         return NULL;
      }
      if (!format_is_depth_stencil(fmt->pipe)) {
         say(why, why_size, "%s as the depth/stencil attachment: it is a colour format, and "
                            "a pass tests depth against a depth format", fmt->name);
         return NULL;
      }
      /* Which aspect the format actually has, against which the pipeline asked for.
       * Metal lets an application set stencilAttachmentPixelFormat to a depth-only
       * format and get no stencil; here that is said rather than discovered at the
       * draw, because a stencil test against a buffer with no stencil aspect passes
       * every fragment and looks like a stencil test that works.
       */
      if (shape->stencil_format && !format_has_stencil(fmt->pipe)) {
         say(why, why_size, "%s as the stencil attachment: that format has a depth aspect "
                            "and no stencil one, so there would be nothing to test",
             fmt->name);
         return NULL;
      }
      if (shape->depth_format && !format_has_depth(fmt->pipe)) {
         say(why, why_size, "%s as the depth attachment: that format has a stencil aspect "
                            "and no depth one, so there would be nothing to test",
             fmt->name);
         return NULL;
      }
      unsigned q = samples > 1 ? samples : 0;
      if (!device->screen->is_format_supported(device->screen, fmt->pipe, PIPE_TEXTURE_2D,
                                               q, q, PIPE_BIND_DEPTH_STENCIL)) {
         char ms[48] = "";
         if (q)
            snprintf(ms, sizeof(ms), " of %u samples per pixel", q);
         say(why, why_size, "%s cannot use %s%s as a depth/stencil attachment",
             rwa_device_name(device), fmt->name, ms);
         return NULL;
      }
   }

   for (unsigned i = 0; i < shape->color_count; i++) {
      if (!shape->color_format[i]) continue;
      const struct rwa_pixel_format *fmt = pixel_format(shape->color_format[i]);
      if (!fmt) {
         say(why, why_size, "colour attachment %u: pixel format %u is %s", i,
             shape->color_format[i], pixel_format_refusal(shape->color_format[i]));
         return NULL;
      }
      /* Named here rather than left to is_format_supported, which would decline it with
       * a sentence about the GPU: a depth format in a colour slot is a descriptor that
       * put the attachment in the wrong place, and that is what the caller needs told.
       */
      if (format_is_depth_stencil(fmt->pipe)) {
         say(why, why_size, "colour attachment %u is %s, a depth or stencil format: it "
                            "belongs in the depth attachment of the shape and not among "
                            "the colours", i, fmt->name);
         return NULL;
      }
      unsigned q = samples > 1 ? samples : 0;
      if (!device->screen->is_format_supported(device->screen, fmt->pipe,
                                               PIPE_TEXTURE_2D, q, q,
                                               PIPE_BIND_RENDER_TARGET)) {
         char ms[48] = "";
         if (q)
            snprintf(ms, sizeof(ms), " of %u samples per pixel", q);
         say(why, why_size, "%s cannot render into %s%s", rwa_device_name(device),
             fmt->name, ms);
         return NULL;
      }
   }

   struct rwa_render *render = calloc(1, sizeof(*render));
   if (!render) {
      say(why, why_size, "out of memory making a render pipeline");
      return NULL;
   }
   render->device = device;
   render->mem_ctx = ralloc_context(NULL);
   render->shape = *shape;

   struct rwa_render_info out = { 0 };

   const char *error = NULL;
   nir_shader *fs;
   if (fragment_bitcode) {
      const struct air_to_nir_options fopts = { .use_module_constants = true };
      fs = air_to_nir(render->mem_ctx, fragment_bitcode, fragment_size, fragment_entry,
                      &fopts, device->nir_options, &render->finfo, &error);
   } else {
      nir_builder builder = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, device->nir_options, "depth-only");
      fs = builder.shader;
      ralloc_steal(render->mem_ctx, fs);
      render->finfo.stage = MESA_SHADER_FRAGMENT;
   }
   if (!fs) {
      say(why, why_size, "%s", error ? error : "the fragment module could not be translated");
      goto fail;
   }
   if (render->finfo.stage != MESA_SHADER_FRAGMENT) {
      say(why, why_size, "%s is a %s shader, and this makes render pipelines with a "
                         "fragment stage",
          render->finfo.entry_point ? render->finfo.entry_point : "the function",
          render->finfo.stage >= MESA_SHADER_VERTEX &&
          render->finfo.stage < MESA_SHADER_STAGES
             ? _mesa_shader_stage_to_string(render->finfo.stage) : "non-fragment");
      goto fail;
   }
   slot_shapes(fs, render->frag_slots, render->frag_compare_sampler);
   count_resources(&render->finfo, render->frag_slots, &out.fragment_buffers,
                   &out.fragment_textures, &out.fragment_samplers);
   out.fragment_writes_depth = fragment_writes_depth(fs) ? 1 : 0;

   /* A shader that stores to [[depth]] with nowhere to store it is refused here, by name.
    *
    * This is not tidiness. texturedFragment2DDepth is one of Apple's own, it stores a
    * depth and no colour, and the draw sweep built it a pipeline with three colour
    * attachments and no depth one: the dispatch never came back and took the whole boot
    * with it (logs/082415-run.log, where the sweep's own "about to draw" line is the last
    * thing in it). Metal's rule is the same one -- a pipeline whose fragment function
    * writes depth needs a depthAttachmentPixelFormat -- so refusing is both what the API
    * says and what keeps a GPU answering.
    */
   /* Except QuartzCore's image shaders (TimgA2Xhf_Isrc, ...), which store a colour AND a depth and are drawn into passes
    * with no depth attachment, where Apple's GPU discards the depth. With a colour store left the stage is an ordinary
    * colour shader after the depth store is removed, which is what a pass with no depth buffer does with it anyway; a
    * shader that would store nothing else (texturedFragment2DDepth) is still refused below. */
   if (out.fragment_writes_depth && !shape->depth_format && strip_depth_stores(fs) != 0)
      out.fragment_writes_depth = 0;
   if (out.fragment_writes_depth && !shape->depth_format) {
      say(why, why_size, "%s stores to [[depth]] and this pipeline has no depth attachment, "
                         "so there is nowhere for that store to go",
          render->finfo.entry_point ? render->finfo.entry_point : "the fragment function");
      goto fail;
   }

   nir_shader *vs;
   if (vertex_bitcode) {
      if (vertex_size < 4) {
         say(why, why_size, "%zu bytes is not a vertex shader module", vertex_size);
         goto fail;
      }
      const struct air_to_nir_options vopts = {
         .use_module_constants = true, .direct_vertex_locations = true,
      };
      vs = air_to_nir(render->mem_ctx, vertex_bitcode, vertex_size, vertex_entry, &vopts,
                      device->nir_options, &render->vinfo, &error);
      if (!vs) {
         say(why, why_size, "%s", error ? error : "the vertex module could not be translated");
         goto fail;
      }
      if (render->vinfo.stage != MESA_SHADER_VERTEX) {
         say(why, why_size, "%s is a %s shader, and the vertex stage of a render pipeline "
                            "takes a vertex function",
             render->vinfo.entry_point ? render->vinfo.entry_point : "the function",
             render->vinfo.stage >= MESA_SHADER_VERTEX &&
             render->vinfo.stage < MESA_SHADER_STAGES
                ? _mesa_shader_stage_to_string(render->vinfo.stage) : "non-vertex");
         goto fail;
      }

      const char *vn = render->vinfo.entry_point ? render->vinfo.entry_point
                                                 : "the vertex shader";
      unsigned fetched = 0;
      for (unsigned i = 0; i < render->vinfo.num_vertex_attributes; i++)
         fetched += render->vinfo.vertex_attributes[i].used ? 1 : 0;
      if (vertex_reads_attributes(vs) != (fetched != 0)) {
         say(why, why_size, "%s: the translated shader %s vertex attribute inputs and its "
                            "interface lists %u fetched attribute%s, and the elements are "
                            "built from the interface", vn,
             vertex_reads_attributes(vs) ? "has" : "has no", fetched,
             fetched == 1 ? "" : "s");
         goto fail;
      }
      if (fetched &&
          !build_vertex_state(&render->vinfo, shape, vn, device->screen, &render->vstate,
                              why, why_size))
         goto fail;
      /* A descriptor configuring attributes this module does not read is ignored, as
       * Metal ignores it: the module's interface decides what is fetched, and an
       * attribute nothing reads has no fetch to configure.
       */
      slot_shapes(vs, render->vert_slots, render->vert_compare_sampler);
      unsigned vtex = 0, vsamp = 0;
      count_resources(&render->vinfo, render->vert_slots, &out.vertex_buffers, &vtex, &vsamp);
      render->generated_vertex = false;
      out.generated_vertex_stage = 0;
   } else {
      /* A vertex descriptor with no vertex function is refused rather than ignored. The
       * generated stage draws this library's own quad out of this library's own buffer
       * -- that is the whole of what it is for -- so a layout for it would describe
       * memory the caller does not own, and honouring it would replace the one vertex
       * path that has 255 pixel-compared draws behind it with an untested one. In Metal
       * a pipeline with a vertexDescriptor and no vertexFunction is not a pipeline at
       * all; the generated stage is this library's own extension and keeps its own
       * vertices.
       */
      for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
         if (shape->vertex_attribute[i].format == 0)
            continue;
         say(why, why_size, "a vertex descriptor configures attribute %u and this "
                            "descriptor names no vertex function: the stage this library "
                            "would generate draws its own full-screen quad out of its own "
                            "buffer, and has no attribute to lay out", i);
         goto fail;
      }
      /* num_varyings of the fragment shader: one coordinate out of the generated stage
       * for each interpolated input the fragment shader reads, so the two stages link.
       */
      vs = quad_vertex_shader(device->nir_options, render->finfo.num_varyings);
      if (!vs) {
         say(why, why_size, "out of memory building the vertex stage");
         goto fail;
      }
      render->generated_vertex = true;
      out.vertex_buffers = 0;
      out.generated_vertex_stage = 1;
   }

   /* Link the varyings BY NAME, as Metal does. Each stage numbers its varyings in the
    * order it declares them, so the slots only agree when the vertex function outputs
    * exactly what the fragment function reads, in the same order. QuartzCore shares one
    * vertex function (VfxXh, ...) between many fragment functions that read a subset of
    * its outputs: A2Xhf read its colour from the slot of the vertex stage's first
    * user output, and every CoreAnimation draw came out with the right geometry and
    * garbage colours. Every fragment input is moved to the slot (and component) of the
    * vertex output with the same AIR name; an input no output names is reported, which
    * Metal refuses as a pipeline error. The generated quad stage numbers its outputs
    * after the fragment inputs and needs nothing here.
    */
   if (!render->generated_vertex) {
      nir_foreach_shader_in_variable(var, fs) {
         if (var->data.location < VARYING_SLOT_VAR0)
            continue;
         const struct air_varying *in = NULL, *out = NULL;
         for (unsigned i = 0; i < render->finfo.num_varyings && !in; i++)
            if (render->finfo.varyings[i].slot == (unsigned)var->data.location &&
                render->finfo.varyings[i].component == var->data.location_frac)
               in = &render->finfo.varyings[i];
         if (!in || !in->name)
            continue;
         for (unsigned i = 0; i < render->vinfo.num_varyings && !out; i++)
            if (render->vinfo.varyings[i].name && !strcmp(render->vinfo.varyings[i].name, in->name))
               out = &render->vinfo.varyings[i];
         if (!out) {
            say(why, why_size, "%s reads the varying %s, which %s does not output: Metal "
                               "refuses a pipeline whose stages do not link",
                render->finfo.entry_point ? render->finfo.entry_point : "the fragment function",
                in->name, render->vinfo.entry_point ? render->vinfo.entry_point : "the vertex function");
            goto fail;
         }
         var->data.location = out->slot;
         var->data.location_frac = out->component;
      }
   }

   size_unsized_constants(fs, &render->finfo);
   lower_metal_buffers(fs, &render->finfo, device);
   if (device->software) add_cb_deltas(fs, &render->finfo);
   if (!render->generated_vertex) {
      size_unsized_constants(vs, &render->vinfo);
      lower_metal_buffers(vs, &render->vinfo, device);
      if (device->software) add_cb_deltas(vs, &render->vinfo);
   }

   // Compile both stages at pipeline creation; Gallium links their variants at draw time.
   unsigned clip_planes = BITFIELD_MASK(vs->info.clip_distance_array_size);
   render->fs_cso = make_stage_cso(device, fs, why, why_size);
   ralloc_free(fs);
   if (!render->fs_cso) {
      ralloc_free(vs);
      goto fail;
   }
   render->vs_cso = make_stage_cso(device, vs, why, why_size);
   ralloc_free(vs);
   if (!render->vs_cso)
      goto fail;

   if (!blend_tables_are_shaped_right(why, why_size))
      goto fail;
   struct pipe_blend_state blend;
   if (!blend_state_from_metal(shape, device->screen, &blend, &out.blend_enabled_mask,
                               &out.color_write_masks, why, why_size))
      goto fail;
   blend.alpha_to_coverage = shape->alpha_to_coverage;
   blend.alpha_to_one = shape->alpha_to_one;
   render->blend = device->pipe->create_blend_state(device->pipe, &blend);
   /* The pipeline's own depth/stencil state, and it is the ZEROED one on purpose: it is
    * what a draw gets when the caller passes no rwa_depth_stencil, which is Metal's
    * state before an application has set one. depth_enabled 0 is "no test", not
    * "PIPE_FUNC_NEVER", and the difference matters -- the zeroed struct's depth_func is
    * NEVER, so a driver reading it with the test enabled would discard every fragment.
    * Every draw this library has ever made used this state, there having been no depth
    * attachment to test against.
    */
   render->dsa = device->pipe->create_depth_stencil_alpha_state(device->pipe,
      &(struct pipe_depth_stencil_alpha_state){ 0 });

   render->raster = (struct pipe_rasterizer_state){
         .cull_face = PIPE_FACE_NONE, .half_pixel_center = 1, .bottom_edge_rule = 1,
         .clip_plane_enable = clip_planes,
         /* Chlorophyll: Metal's provoking vertex is the FIRST vertex of a primitive ([[flat]] varyings take its value);
          * Gallium's default is OpenGL's last. CoreAnimation passes per-quad flat data, so with the default one triangle of
          * every quad sampled the wrong source: the diagonal split across Control Center's materials and artwork
          * (test/bgmtl_quad_probe: [[flat]] colours came out swapped between the two triangles). */
         .flatshade_first = 1,
         /* Chlorophyll: Metal's scissor rect always applies; the draw sets it (the whole attachment when the
          * encoder never did). CoreAnimation draws a widget's corner patches and edge lines one pixel outside
          * the rect it scissors them to, and without this they landed in the neighbouring pixels (the dark
          * dashes along the top and left edges of the widgets). */
         .scissor = 1,
         .depth_clip_near = 1, .depth_clip_far = 1, .clip_halfz = 1,
         .multisample = samples > 1,
         .rasterizer_discard = shape->rasterization_disabled,
         /* Metal's lines and points are one pixel; Gallium's zero default draws nothing.
          * CoreAnimation fills a mask's coverage with line primitives (TcmaA2S1LlnXhf into
          * the second attachment), and with a width of 0 every mask came out empty. A
          * [[point_size]] the vertex stage writes still wins (point_size_per_vertex). */
         .line_width = 1.0f, .point_size = 1.0f, .point_size_per_vertex = 1 };
   render->rast = device->pipe->create_rasterizer_state(device->pipe, &render->raster);
   if (!render->blend || !render->dsa || !render->rast) {
      say(why, why_size, "%s would not make the fixed render state", rwa_device_name(device));
      goto fail;
   }

   /*
    * ... and a stage that FETCHES ATTRIBUTES gets the elements the descriptor describes
    * instead, in driver_location order, which is what build_vertex_state above is for.
    * The quad is still made: a function-constant-gated attribute the descriptor leaves
    * unconfigured is fetched from it at stride 0 rather than from an empty VFD slot,
    * and the generated stage and every attribute-less vertex module still draw with it.
    */
   render->velem = render->vstate.count
      ? device->pipe->create_vertex_elements_state(device->pipe, render->vstate.count,
                                                   render->vstate.element)
      : device->pipe->create_vertex_elements_state(device->pipe, 1,
           &(struct pipe_vertex_element){
              .src_offset = 0, .src_stride = 16, .vertex_buffer_index = 0,
              .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT });
   render->vbuf = pipe_buffer_create(device->screen, PIPE_BIND_VERTEX_BUFFER,
                                     PIPE_USAGE_DEFAULT, sizeof(rwa_quad_verts));
   if (!render->velem || !render->vbuf) {
      say(why, why_size, "%s would not make the quad a draw covers the attachment with",
          rwa_device_name(device));
      goto fail;
   }
   pipe_buffer_write(device->pipe, render->vbuf, 0, sizeof(rwa_quad_verts),
                     rwa_quad_verts);

   out.vertex_attribute_count = render->vstate.count;
   for (unsigned i = 0; i < render->vstate.count &&
                        i < ARRAY_SIZE(out.vertex_attribute_index); i++)
      out.vertex_attribute_index[i] = render->vstate.attribute[i];
   out.vertex_streams = render->vstate.stream_count;
   out.vertex_stream_mask = render->vstate.stream_mask;

   /* And which buffer indices of each stage are ARGUMENT BUFFERS. Metal's one table per
    * stage now holds three things -- a stream, an argument and a set -- and a driver
    * that could not tell them apart would hand a set's buffer to a shader expecting a
    * constant block. A set at an index the vertex descriptor also fetches from is
    * refused below for the same reason an argument at one is.
    */
   const char *fn = render->finfo.entry_point ? render->finfo.entry_point
                                             : "the fragment function";
   const char *vn = render->vinfo.entry_point ? render->vinfo.entry_point
                                              : "the vertex function";
   if (argbuf_mask_of(&render->finfo, fn, &out.fragment_argbuf_mask, why, why_size) != 0)
      goto fail;
   if (!render->generated_vertex &&
       argbuf_mask_of(&render->vinfo, vn, &out.vertex_argbuf_mask, why, why_size) != 0)
      goto fail;
   if (out.vertex_argbuf_mask & out.vertex_stream_mask) {
      unsigned both = out.vertex_argbuf_mask & out.vertex_stream_mask;

      say(why, why_size, "the vertex descriptor fetches attributes from buffer index %u "
                         "and %s declares an argument buffer there: Metal has one table "
                         "behind -setVertexBuffer:offset:atIndex: and an index is either "
                         "a stream or a set", ffs(both) - 1, vn);
      goto fail;
   }

   if (info)
      *info = out;
   return render;

fail:
   rwa_render_destroy(render);
   return NULL;
}

void
rwa_render_destroy(struct rwa_render *render)
{
   if (!render)
      return;
   struct pipe_context *pipe = render->device->pipe;

   /* Unbound before deleted, each of them, for the reason delete_compute_state and
    * rwa_sampler_destroy give: a Gallium context holds a pointer to the state bound in
    * it, and softpipe's delete is a plain FREE, so a state deleted while bound leaves
    * the context holding freed memory until something is bound over it.
    */
   if (render->vs_cso) {
      pipe->bind_vs_state(pipe, NULL);
      pipe->delete_vs_state(pipe, render->vs_cso);
   }
   if (render->fs_cso) {
      pipe->bind_fs_state(pipe, NULL);
      pipe->delete_fs_state(pipe, render->fs_cso);
   }
   if (render->blend) {
      pipe->bind_blend_state(pipe, NULL);
      pipe->delete_blend_state(pipe, render->blend);
   }
   if (render->dsa) {
      pipe->bind_depth_stencil_alpha_state(pipe, NULL);
      pipe->delete_depth_stencil_alpha_state(pipe, render->dsa);
   }
   if (render->rast) {
      pipe->bind_rasterizer_state(pipe, NULL);
      pipe->delete_rasterizer_state(pipe, render->rast);
   }
   if (render->velem) {
      /* Unbound before deleted, and the vertex buffer unbound with it: the context holds
       * a reference of its own to whatever is bound there (set_vertex_buffers took it),
       * and a draw does not clear it afterwards, so this is where it goes.
       */
      pipe->bind_vertex_elements_state(pipe, NULL);
      pipe->set_vertex_buffers(pipe, 0, NULL);
      pipe->delete_vertex_elements_state(pipe, render->velem);
   }
   if (render->vbuf)
      pipe_resource_reference(&render->vbuf, NULL);

   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++) {
      if (render->frag_own_sampler[i]) {
         unbind_tex_state(render->device, render->frag_own_sampler[i]);
         pipe->delete_sampler_state(pipe, render->frag_own_sampler[i]);
      }
      if (render->vert_own_sampler[i]) {
         unbind_tex_state(render->device, render->vert_own_sampler[i]);
         pipe->delete_sampler_state(pipe, render->vert_own_sampler[i]);
      }
   }

   ralloc_free(render->mem_ctx);
   free(render);
}

/*
 * Whether one attachment of a pass has the shape the pipeline was compiled for, in the
 * two ways that are not its pixel format.
 *
 * Metal spells "more than one sample" twice -- in the texture's TYPE
 * (MTLTextureType2DMultisample) and in its sampleCount -- and requires the pipeline's
 * sampleCount to be the attachment's. Both are checked, in both directions: a
 * multisample texture in a one-sample pass and a plain 2D texture in a multisample pass
 * are each a descriptor that disagrees with itself, and neither can be honoured by
 * halves. Gallium gives no second opinion to fall back on here, because a framebuffer's
 * sample count IS the attachment's resource's (util_framebuffer_get_num_samples): a
 * mismatch would silently become whatever the first attachment happened to be.
 */
static bool
attachment_shape_fits(const struct rwa_texture *t, unsigned samples, const char *what,
                      char *why, size_t why_size)
{
   unsigned want_type = samples > 1 ? RWA_TYPE_2D_MULTISAMPLE : RWA_TYPE_2D;
   if (t->shape.type != want_type) {
      say(why, why_size, "%s is a %s and a pass of %u sample%s per pixel renders into a %s",
          what, texture_type_name(t->shape.type), samples, samples == 1 ? "" : "s",
          texture_type_name(want_type));
      return false;
   }
   unsigned have = t->res->nr_samples > 1 ? t->res->nr_samples : 1;
   if (have != samples) {
      say(why, why_size, "%s has %u sample%s per pixel and the pipeline was made for %u",
          what, have, have == 1 ? "" : "s", samples);
      return false;
   }
   return true;
}

static void
xr_clear_color(const struct rwa_texture *texture, union pipe_color_union *color)
{
   if (!texture->xr || texture->xr_packed_view) return;
   bool srgb = texture->shape.pixel_format & 1;
   for (unsigned c = 0; c < 4; c++) {
      float value = color->f[c];
      if (c == 3) value = texture->xr->alpha ? CLAMP(value, 0.0f, 1.0f) : 1.0f;
      color->f[c] = xr_decode(xr_encode(value, srgb && c < 3), srgb && c < 3);
   }
}

int
rwa_render_clear(struct rwa_device *device, const struct rwa_clear *clear, char *why, size_t why_size)
{
   struct pipe_context *pipe = device->pipe;
   if (!clear || (clear->color_count == 0 && !clear->depth)) {
      say(why, why_size, "a clear of nothing");
      return -1;
   }
   unsigned w = 0, h = 0;
   struct pipe_surface *surf[PIPE_MAX_COLOR_BUFS] = { 0 };
   struct pipe_surface *zsurf = NULL;
   struct pipe_framebuffer_state fb = { .nr_cbufs = clear->color_count, .samples = 1 };
   if (clear->color_count > PIPE_MAX_COLOR_BUFS) {
      say(why, why_size, "a clear of %u colour attachments", clear->color_count);
      return -1;
   }
   unsigned present = 0;
   for (unsigned i = 0; i < clear->color_count; i++) {
      struct rwa_texture *t = clear->color[i];
      /* Chlorophyll: a slot without a texture is legal in Metal (the clear of that slot does nothing); the wallpaper
       * poster's passes have one, and failing them tripped its watchdog (3 failed command buffers: Metal off) */
      if (!t) continue;
      if ((clear->color_mask & (1u << i)) &&
          !texture_write_allowed(t, "colour clear", why, why_size))
         goto fail;
      if (!(t->res->bind & PIPE_BIND_RENDER_TARGET)) {
         say(why, why_size, "colour attachment %u (%s) was made without MTLTextureUsageRenderTarget", i, t->format_name);
         goto fail;
      }
      if (present++ == 0) { w = t->shape.width; h = t->shape.height ? t->shape.height : 1; }
      if (xr_prepare(t, why, why_size)) goto fail;
      surf[i] = texture_surface(t);
      if (!surf[i]) { say(why, why_size, "no render surface for colour attachment %u", i); goto fail; }
      fb.cbufs[i] = surf[i];
   }
   if (present == 0 && !clear->depth) {
      return 0;            /* only empty slots: nothing to clear */
   }
   if (clear->depth) {
      struct rwa_texture *t = clear->depth;
      if (present == 0) { w = t->shape.width; h = t->shape.height ? t->shape.height : 1; }
      zsurf = texture_surface(t);
      if (!zsurf) { say(why, why_size, "no render surface for the depth attachment"); goto fail; }
      fb.zsbuf = zsurf;
   }
   fb.width = w;
   fb.height = h;
   fb_bind(device, &fb, clear->color, clear->color_count, clear->depth);
   for (unsigned i = 0; i < clear->color_count; i++) {
      if (!(clear->color_mask & (1u << i)) || !fb.cbufs[i])
         continue;
      union pipe_color_union cv;
      for (unsigned c = 0; c < 4; c++)
         cv.f[c] = clear->color_value[i][c];
      xr_clear_color(clear->color[i], &cv);
      pipe->clear(pipe, PIPE_CLEAR_COLOR0 << i, NULL, &cv, 0.0, 0);
      xr_written(clear->color[i]);
   }
   if (clear->depth) {
      unsigned mask = 0;
      if (clear->clear_depth && format_has_depth(clear->depth->res->format))
         mask |= PIPE_CLEAR_DEPTH;
      if (clear->clear_stencil && format_has_stencil(clear->depth->res->format))
         mask |= PIPE_CLEAR_STENCIL;
      if (mask) {
         if (!texture_write_allowed(clear->depth, "depth/stencil clear", why, why_size))
            goto fail;
         union pipe_color_union none = { 0 };
         pipe->clear(pipe, mask, NULL, &none, clear->clear_depth ? (double)*clear->clear_depth : 0.0,
                     clear->clear_stencil ? *clear->clear_stencil & 0xff : 0);
      }
   }
   return 0;     /* the framebuffer stays bound and the surfaces stay with their textures */
fail:
   return -1;
}

int
rwa_render_draw(struct rwa_render *render, const struct rwa_draw *draw,
                char *why, size_t why_size)
{
   struct rwa_device *device = render->device;
   struct pipe_context *pipe = device->pipe;
   const char *fname = render->finfo.entry_point ? render->finfo.entry_point
                                                 : "the fragment shader";

   if (!draw) {
      say(why, why_size, "a draw with no description");
      return -1;
   }
   if (draw->raster) {
      const struct rwa_raster_state *state = draw->raster;
      if (state->cull_mode > 2 || state->front_winding > 1 || state->depth_clip_mode > 1 ||
          state->fill_mode > 1 || !isfinite(state->depth_bias) || !isfinite(state->slope_scale) ||
          !isfinite(state->depth_bias_clamp)) {
         say(why, why_size, "invalid Metal rasterizer state");
         return -1;
      }
      if (state->fill_mode) {
         say(why, why_size, "Panfrost does not support wireframe rasterization");
         return -1;
      }
      struct pipe_rasterizer_state raster = render->raster;
      raster.cull_face = state->cull_mode == 1 ? PIPE_FACE_FRONT
                          : state->cull_mode == 2 ? PIPE_FACE_BACK : PIPE_FACE_NONE;
      // The negative viewport Y scale reverses winding when translating Metal clip coordinates.
      raster.front_ccw = state->front_winding == 0;
      raster.depth_clip_near = raster.depth_clip_far = !state->depth_clip_mode;
      raster.depth_clamp = state->depth_clip_mode;
      raster.fill_front = raster.fill_back = state->fill_mode ? PIPE_POLYGON_MODE_LINE : PIPE_POLYGON_MODE_FILL;
      raster.offset_tri = state->depth_bias != 0 || state->slope_scale != 0;
      raster.offset_units = state->depth_bias;
      raster.offset_scale = state->slope_scale;
      raster.offset_clamp = state->depth_bias_clamp;
      if (memcmp(&raster, &render->raster, sizeof(raster))) {
         void *replacement = pipe->create_rasterizer_state(pipe, &raster);
         if (!replacement) {
            say(why, why_size, "Panfrost could not create the Metal rasterizer state");
            return -1;
         }
         pipe->bind_rasterizer_state(pipe, NULL);
         pipe->delete_rasterizer_state(pipe, render->rast);
         render->rast = replacement;
         render->raster = raster;
      }
   }
   /* The attachments of the pass must be the attachments the pipeline was compiled for:
    * Metal requires the render pass descriptor's colour formats to match the pipeline
    * state's, and a fragment shader writing a colour a different format would read back
    * as the right bits the wrong way.
    */
   if (draw->color_count != render->shape.color_count) {
      say(why, why_size, "drawn into %u colour attachments and the pipeline was made for "
                         "%u", draw->color_count, render->shape.color_count);
      return -1;
   }
   /* And the depth attachment either is there or is not, on both sides. Metal requires
    * the pass's formats to be the pipeline's; a pass with a depth texture the pipeline
    * knows nothing of would be tested against state the pipeline was not compiled with,
    * and a pipeline made for depth drawn without one would quietly do no test -- which
    * is the failure that reads as "depth testing does not work here".
    */
   unsigned zs_format = render->shape.depth_format && render->shape.stencil_format ? 260 :
      render->shape.depth_format ? render->shape.depth_format : render->shape.stencil_format;
   if (!!draw->depth != !!zs_format) {
      say(why, why_size, "%s and %s", draw->depth ? "the pass has a depth attachment"
                                                  : "the pass has no depth attachment",
          zs_format ? "the pipeline was made with one" : "the pipeline was made without one");
      return -1;
   }

   enum mesa_prim prim;
   if (!mesa_prim_from_metal(draw->primitive, &prim, why, why_size))
      return -1;
   if (draw->vertex_count == 0) {
      /* A draw of no vertices is the quad trap from the other side: it rasterises
       * nothing and leaves every attachment as it was, which reads like a shader that
       * stored nothing rather than like a draw that never ran.
       */
      say(why, why_size, "a draw of no vertices, which would leave every attachment as it "
                         "is");
      return -1;
   }

   /*
    * Indexed or not, and everything the index buffer has to satisfy before a draw is
    * made of it. rwa_draw's comment carries the reasons; this is the order they are
    * checked in, which is cheapest-and-most-wrong first: the type decides the size, the
    * size decides whether the offset converts to Gallium's element start at all, and
    * only then is it worth reading the indices.
    *
    * `index_size` 0 below means "not indexed" exactly as it does in pipe_draw_info, so
    * the draw at the bottom reads one field and not a flag plus a field.
    */
   unsigned index_size = 0, index_start = 0;
   bool primitive_restart = draw->primitive == 2 || draw->primitive == 4;
   if (draw->primitive_restart_mode) primitive_restart = draw->primitive_restart_mode == 2;
   unsigned restart_index = UINT32_MAX;
   unsigned min_index = draw->vertex_start;
   unsigned max_index = draw->vertex_start + draw->vertex_count - 1;
   if (!draw->index_buffer) {
      /* Metal's non-indexed forms have no baseVertex and no index type or offset to
       * give. A caller that filled one in asked for something -drawPrimitives: cannot
       * express -- or is a driver whose copy of this struct is a different shape, which
       * is the same sentence and the more likely one.
       */
      if (draw->base_vertex != 0 || draw->index_type != 0 ||
          draw->index_buffer_offset != 0) {
         say(why, why_size, "a draw with no index buffer, and a base vertex of %d, index "
                            "type %u and index buffer offset %zu: -drawPrimitives: has "
                            "none of the three", draw->base_vertex, draw->index_type,
             draw->index_buffer_offset);
         return -1;
      }
      if (render->generated_vertex && draw->vertex_start + draw->vertex_count > 4) {
         say(why, why_size, "vertices %u..%u of the generated full-screen quad, which has "
                            "four (0..3)", draw->vertex_start,
             draw->vertex_start + draw->vertex_count - 1);
         return -1;
      }
   } else {
      if (draw->vertex_start != 0) {
         say(why, why_size, "an indexed draw starting at vertex %u: Metal's indexed draws "
                            "have no vertexStart, and where the indices start is the index "
                            "buffer offset", draw->vertex_start);
         return -1;
      }
      if (!index_size_from_metal(draw->index_type, &index_size, why, why_size))
         return -1;
      restart_index = draw->primitive_restart_mode ? draw->primitive_restart_index : UINT32_MAX;
      if (index_size == 2) restart_index &= UINT16_MAX;
      /* Apple's own rule, in Apple's own words in MTLRenderCommandEncoder.h:
       * "indexBufferOffset must be a multiple of the index size". Gallium counts the
       * start in elements, so this division is the whole of the conversion and it has to
       * be exact.
       */
      if (draw->index_buffer_offset % index_size != 0) {
         say(why, why_size, "an index buffer offset of %zu bytes with %s, whose indices "
                            "are %u bytes each: Metal requires the offset to be a "
                            "multiple of the index size", draw->index_buffer_offset,
             index_type_name(draw->index_type), index_size);
         return -1;
      }
      size_t need = draw->index_buffer_offset + (size_t)draw->vertex_count * index_size;
      size_t have = rwa_buffer_size(draw->index_buffer);
      if (need > have) {

         say(why, why_size, "%u indices of %u bytes at offset %zu want %zu bytes of an "
                            "index buffer that holds %zu", draw->vertex_count, index_size,
             draw->index_buffer_offset, need, have);
         return -1;
      }
      index_start = (unsigned)((draw->index_buffer->resource_offset +
                                draw->index_buffer_offset) / index_size);
      index_range((const uint8_t *)rwa_buffer_map(draw->index_buffer) +
                  draw->index_buffer_offset, draw->vertex_count, index_size, primitive_restart, restart_index, &min_index,
                  &max_index);
      if (min_index > max_index) return 0;
      /* The generated vertex stage's own quad has four corners and this library owns the
       * buffer they are in, so an index past it is not the application's mistake to make
       * -- it is a fetch outside a resource of ours, and both back ends answer one with
       * a vertex rather than an error. This is the indexed form of the vertex_start
       * check above, with base_vertex where Metal puts it.
       */
      if (render->generated_vertex) {
         int64_t low = (int64_t)min_index + draw->base_vertex;
         int64_t high = (int64_t)max_index + draw->base_vertex;
         if (low < 0 || high > 3) {
            say(why, why_size, "indices %u..%u and a base vertex of %d, which is vertices "
                               "%lld..%lld of the generated full-screen quad, and it has "
                               "four (0..3)", min_index, max_index, draw->base_vertex,
                (long long)low, (long long)high);
            return -1;
         }
      }
   }
   /* Metal's instanceCount, with zero read as one: see rwa_draw. An instance count of
    * one is what every draw this library made before this field existed asked for, and
    * what Metal's non-instanced forms mean.
    */
   unsigned instances = draw->instance_count ? draw->instance_count : 1;

   /*
    * THE VERTEX STREAMS, checked here -- before a surface or a binding is made, so a
    * refusal costs nothing to undo -- and bound further down with the elements.
    *
    * This runs only for a pipeline whose vertex stage fetches attributes. Every other
    * draw binds the library's own quad at slot 0, exactly as it did before the layout
    * existed, and passes nothing here.
    */
   const struct rwa_vertex_state *vst = &render->vstate;
   int64_t low_vertex = (int64_t)min_index + (index_size ? draw->base_vertex : 0);
   int64_t high_vertex = (int64_t)max_index + (index_size ? draw->base_vertex : 0);
   for (unsigned k = 0; vst->count && k < RWA_MAX_VERTEX_BUFFERS; k++) {
      if (!(vst->stream_mask & (1u << k)))
         continue;
      const struct rwa_vertex_stream *s =
         k < draw->vertex_stream_count && draw->vertex_streams ? &draw->vertex_streams[k]
                                                               : NULL;
      if (!s || !s->buffer) {
         say(why, why_size, "the vertex descriptor fetches from buffer index %u and "
                            "nothing is bound there (the draw covers %u stream slot%s): "
                            "the fetch would read whatever that slot held", k,
             draw->vertex_stream_count, draw->vertex_stream_count == 1 ? "" : "s");
         return -1;
      }
      size_t have = rwa_buffer_size(s->buffer);
      if (s->offset > have) {
         say(why, why_size, "vertex stream %u is bound at offset %zu of a buffer that "
                            "holds %zu bytes", k, s->offset, have);
         return -1;
      }
      /* The element this draw's last vertex reads, against what is left of the buffer.
       * Only a PER-VERTEX stream is bounded this way: which element an instanced stream
       * reads is the hardware's arithmetic over the base instance and the divisor, and a
       * bound computed from the wrong formula would refuse legal draws (air_metal.h).
       */
      if (!(vst->per_vertex & (1u << k)))
         continue;
      int64_t first = (int64_t)s->offset + (int64_t)vst->stride[k] * low_vertex;
      if (first < 0) {
         say(why, why_size, "vertex %lld of stream %u is %lld bytes before the start of "
                            "its buffer: a base vertex of %d at a stride of %u",
             (long long)low_vertex, k, (long long)-first, draw->base_vertex,
             vst->stride[k]);
         return -1;
      }
      size_t need = (size_t)((int64_t)s->offset +
                             (int64_t)vst->stride[k] * high_vertex) + vst->bytes[k];
      if (need > have) {
         say(why, why_size, "vertex %lld of stream %u ends %zu bytes into a buffer that "
                            "holds %zu: %u attribute byte%s at a stride of %u from offset "
                            "%zu", (long long)high_vertex, k, need, have, vst->bytes[k],
             vst->bytes[k] == 1 ? "" : "s", vst->stride[k], s->offset);
         return -1;
      }
   }

   /* Each colour attachment: a 2D texture, made as a render target, of the format the
    * pipeline was compiled for, and all the same size -- one render pass has one size.
    */
   unsigned samples = render->shape.sample_count ? render->shape.sample_count : 1;
   unsigned w = 0, h = 0, present = 0;
   for (unsigned i = 0; i < draw->color_count; i++) {
      struct rwa_texture *t = draw->color ? draw->color[i] : NULL;
      char what[48];
      /* Chlorophyll: a slot without a texture is legal in Metal; what the pipeline writes there is discarded (a NULL
       * cbuf). The wallpaper poster's passes have one, and failing them tripped its watchdog. */
      if (!t)
         continue;
      snprintf(what, sizeof(what), "colour attachment %u", i);
      if (!attachment_shape_fits(t, samples, what, why, why_size))
         return -1;
      if (!(t->res->bind & PIPE_BIND_RENDER_TARGET)) {
         say(why, why_size, "colour attachment %u (%s) was made without "
                            "MTLTextureUsageRenderTarget", i, t->format_name);
         return -1;
      }
      if (!texture_write_allowed(t, "colour render pass", why, why_size))
         return -1;
      if (t->shape.pixel_format != render->shape.color_format[i]) {
         say(why, why_size, "colour attachment %u is pixel format %u and the pipeline's "
                            "attachment %u is %u", i, t->shape.pixel_format, i,
             render->shape.color_format[i]);
         return -1;
      }
      unsigned tw = t->shape.width;
      unsigned th = t->shape.height ? t->shape.height : 1;
      if (present++ == 0) {
         w = tw;
         h = th;
      } else if (tw != w || th != h) {
         say(why, why_size, "colour attachment %u is %ux%u and the first one is %ux%u", i,
             tw, th, w, h);
         return -1;
      }
   }

   /* The depth/stencil attachment, by the same checks and one more: it is the only
    * attachment whose format decides which Gallium binding it needed, so a texture made
    * without MTLTextureUsageRenderTarget has no PIPE_BIND_DEPTH_STENCIL and could not be
    * a zsbuf at all.
    */
   if (draw->depth) {
      struct rwa_texture *t = draw->depth;
      if (!attachment_shape_fits(t, samples, "the depth attachment", why, why_size))
         return -1;
      if (!format_is_depth_stencil(texture_format(t))) {
         say(why, why_size, "the depth attachment is %s, which is a colour format",
             t->format_name);
         return -1;
      }
      if (t->shape.pixel_format != zs_format) {
         say(why, why_size, "the depth attachment is pixel format %u and the pipeline's is "
                            "%u", t->shape.pixel_format, zs_format);
         return -1;
      }
      if (!(t->res->bind & PIPE_BIND_DEPTH_STENCIL)) {
         say(why, why_size, "the depth attachment (%s) was made without "
                            "MTLTextureUsageRenderTarget, so the GPU was never told it "
                            "could be drawn into", t->format_name);
         return -1;
      }
      if (!texture_write_allowed(t, "depth render pass", why, why_size))
         return -1;
      unsigned tw = t->shape.width;
      unsigned th = t->shape.height ? t->shape.height : 1;
      if (present == 0) {
         w = tw;        /* a depth-only pass: the depth attachment is the pass's size */
         h = th;
      } else if (tw != w || th != h) {
         say(why, why_size, "the depth attachment is %ux%u and colour attachment 0 is %ux%u",
             tw, th, w, h);
         return -1;
      }
   }

   /* Everything each stage declares has to be bound, the same check a dispatch makes. */
   if (check_bindings(&render->finfo, render->frag_slots, &draw->fragment,
                      draw->fragment_buffer_table, draw->fragment_buffer_table_count, fname, why,
                      why_size) != 0)
      return -1;
   const char *vname = NULL;
   if (!render->generated_vertex) {
      vname = render->vinfo.entry_point ? render->vinfo.entry_point : "the vertex shader";
      if (check_bindings(&render->vinfo, render->vert_slots, &draw->vertex,
                         draw->vertex_buffer_table, draw->vertex_buffer_table_count, vname, why,
                         why_size) != 0)
         return -1;
   }

   struct pipe_surface *surf[PIPE_MAX_COLOR_BUFS] = { 0 };
   struct pipe_surface *zsurf = NULL;
   /* pipe_framebuffer_state.samples is filled in although nothing here reads it: both
    * drivers take the pass's sample count off the attachments instead
    * (util_framebuffer_get_num_samples ignores this field whenever there is one), and a
    * field left at zero that happens to mean "one sample" is a thing to be found out by
    * the next driver rather than by this comment.
    */
   struct pipe_framebuffer_state fb = { .width = w, .height = h,
                                        .nr_cbufs = draw->color_count,
                                        .samples = samples };
   if (present == 0 && !draw->depth)
      return 0;         /* every slot empty and no depth: the draw writes nothing */
   for (unsigned i = 0; i < draw->color_count; i++) {
      if (!draw->color[i])
         continue;
      if (xr_prepare(draw->color[i], why, why_size)) return -1;
      surf[i] = texture_surface(draw->color[i]);
      if (!surf[i]) {
         say(why, why_size, "%s would not make a render surface of colour attachment %u",
             rwa_device_name(device), i);
         return -1;
      }
      fb.cbufs[i] = surf[i];
   }
   if (draw->depth) {
      zsurf = texture_surface(draw->depth);
      if (!zsurf) {
         say(why, why_size, "%s would not make a render surface of the depth attachment",
             rwa_device_name(device));
         return -1;
      }
      fb.zsbuf = zsurf;
   }

   fb_bind(device, &fb, draw->color, draw->color_count, draw->depth);

   if (render->finfo.fbfetch_targets)
      pipe->texture_barrier(pipe, PIPE_TEXTURE_BARRIER_FRAMEBUFFER);

   float znear = draw->depth_range ? draw->depth_range[0] : 0.0f;
   float zfar = draw->depth_range ? draw->depth_range[1] : 1.0f;
   double vx = draw->viewport ? draw->viewport[0] : 0;
   double vy = draw->viewport ? draw->viewport[1] : 0;
   double vw = draw->viewport ? draw->viewport[2] : w;
   double vh = draw->viewport ? draw->viewport[3] : h;
   if (!isfinite(vx) || !isfinite(vy) || !isfinite(vw) || !isfinite(vh) || vw < 0 || vh < 0 ||
       fabs(vx) + vw > FLT_MAX || fabs(vy) + vh > FLT_MAX) {
      say(why, why_size, "invalid Metal viewport");
      return -1;
   }
   pipe->set_viewport_states(pipe, 0, 1, &(struct pipe_viewport_state){
      .scale = { vw / 2.0, -vh / 2.0, zfar - znear },
      .translate = { vx + vw / 2.0, vy + vh / 2.0, znear } });

   {
      /* Chlorophyll: Metal's scissor test (see rwa_draw.scissor), clamped to the attachment as Metal requires. */
      struct pipe_scissor_state sc = { .minx = 0, .miny = 0, .maxx = w, .maxy = h };
      if (draw->scissor) {
         unsigned x0 = MIN2(draw->scissor[0], w), y0 = MIN2(draw->scissor[1], h);
         unsigned x1 = MIN2((uint64_t)draw->scissor[0] + draw->scissor[2], w);
         unsigned y1 = MIN2((uint64_t)draw->scissor[1] + draw->scissor[3], h);
         sc = (struct pipe_scissor_state){ .minx = x0, .miny = y0, .maxx = x1, .maxy = y1 };
      }
      pipe->set_scissor_states(pipe, 0, 1, &sc);
   }
   pipe->bind_blend_state(pipe, render->blend);
   /* The caller's depth/stencil state, or the pipeline's zeroed one, which is Metal's
    * behaviour with no MTLDepthStencilState set: no test and no write.
    */
   pipe->bind_depth_stencil_alpha_state(pipe, draw->depth_stencil ? draw->depth_stencil->cso
                                                                  : render->dsa);
   /* Metal keeps the reference value on the encoder and not in the state object, so it
    * is set per draw. Gallium's is one byte per face, which is the stencil buffer's
    * width; Metal's is a uint32 and only those bits can match anything.
    */
   pipe->set_stencil_ref(pipe, (struct pipe_stencil_ref){
      .ref_value = { (uint8_t)(draw->stencil_reference[0] & 0xff),
                     (uint8_t)(draw->stencil_reference[1] & 0xff) } });
   pipe->bind_rasterizer_state(pipe, render->rast);
   pipe->bind_vs_state(pipe, render->vs_cso);
   pipe->bind_fs_state(pipe, render->fs_cso);

   /*
    * The streams, when the stage fetches attributes: one pipe_vertex_buffer per slot
    * from 0 to the highest index any element names, because set_vertex_buffers takes a
    * COUNT from slot 0 where Metal's -setVertexBuffer:atIndex: takes an index. A slot no
    * element names is left empty on purpose -- a descriptor that uses index 5 alone is
    * an array of six with five empty entries -- and the slot one past Metal's highest is
    * where the placeholder for a gated, unconfigured attribute reads this library's own
    * quad.
    */
   struct pipe_vertex_buffer vbs[PIPE_MAX_ATTRIBS] = { 0 };
   unsigned nvb = 1;
   if (vst->count) {
      nvb = MIN2(vst->stream_count, (unsigned)PIPE_MAX_ATTRIBS);
      for (unsigned k = 0; k < nvb; k++) {
         if (k == RWA_MAX_VERTEX_BUFFERS) {
            pipe_resource_reference(&vbs[k].buffer.resource, render->vbuf);
            continue;
         }
         if (!(vst->stream_mask & (1u << k)))
            continue;
         const struct rwa_vertex_stream *s = &draw->vertex_streams[k];
         vbs[k].buffer_offset = (unsigned)(s->buffer->resource_offset + s->offset);
         pipe_resource_reference(&vbs[k].buffer.resource, s->buffer->res);
      }
   } else {
      pipe_resource_reference(&vbs[0].buffer.resource, render->vbuf);
   }
   /* Elements first, buffers second, which is the order p_context.h requires of a
    * frontend: "Frontends MUST call set_vertex_buffers after bind_vertex_elements_state
    * and before the next draw", because a driver is allowed to merge the two in
    * set_vertex_buffers rather than in draw_vbo. Neither driver here does, so the
    * other order worked; it worked by permission and not by contract.
    */
   pipe->bind_vertex_elements_state(pipe, render->velem);
   pipe->set_vertex_buffers(pipe, nvb, vbs);

   struct rwa_bound fbound = { 0 }, vbound = { 0 };
   int rc = -1;
   if (bind_stage(device, PIPE_SHADER_FRAGMENT, &render->finfo, render->frag_own_sampler,
                  render->frag_compare_sampler,
                  &draw->fragment, draw->fragment_buffer_table, draw->fragment_buffer_table_count,
                  fname, &fbound, why, why_size) != 0)
      goto unbind;
   if (!render->generated_vertex &&
       bind_stage(device, PIPE_SHADER_VERTEX, &render->vinfo, render->vert_own_sampler,
                  render->vert_compare_sampler,
                  &draw->vertex, draw->vertex_buffer_table, draw->vertex_buffer_table_count, vname,
                  &vbound, why, why_size) != 0)
      goto unbind;

   /* clear_color NULL is MTLLoadActionLoad: keep what the attachment holds. A pointer
    * to four floats is MTLLoadActionClear, and the union is filled from them -- for an
    * integer attachment the bits of the float land in the right place when the colour
    * is zero, which is the one air_run uses.
    *
    * Depth and stencil are each their own pointer and so their own load action, because
    * a pass that clears the depth and keeps the stencil is ordinary and one action for
    * both would be a lie about one of them. Gallium takes all three in one call with a
    * mask, and a mask of nothing means no clear at all -- which is three load actions
    * of Load and the case where this does nothing.
    */
   {
      union pipe_color_union clear;
      unsigned mask = 0;
      for (unsigned c = 0; c < 4; c++)
         clear.f[c] = draw->clear_color ? draw->clear_color[c] : 0.0f;
      if (draw->clear_color) {
         for (unsigned i = 0; i < draw->color_count; i++) {
            if (!draw->color[i]) continue;
            union pipe_color_union color = clear;
            xr_clear_color(draw->color[i], &color);
            pipe->clear(pipe, PIPE_CLEAR_COLOR0 << i, NULL, &color, 0.0, 0);
         }
      }
      /* An aspect is cleared only if the attachment has it: clearing the stencil of a
       * Depth32Float buffer is a caller's mistake, but Gallium's clear would either
       * ignore it or touch a plane that is not there, and neither is worth finding out
       * at a draw. The format decides, and the format was checked at creation.
       */
      if (draw->clear_depth && draw->depth && format_has_depth(draw->depth->res->format))
         mask |= PIPE_CLEAR_DEPTH;
      if (draw->clear_stencil && draw->depth &&
          format_has_stencil(draw->depth->res->format))
         mask |= PIPE_CLEAR_STENCIL;
      if (mask)
         pipe->clear(pipe, mask, NULL, &clear,
                     draw->clear_depth ? (double)*draw->clear_depth : 0.0,
                     draw->clear_stencil ? *draw->clear_stencil & 0xff : 0);
   }

   {
      /*
       * The one call both forms go through, which is Gallium's shape and not two of
       * ours: `index_size` 0 is a non-indexed draw there as it is here, `start` is in
       * elements of whatever is being walked (vertices, or indices from the index
       * buffer's base), and `index_bias` is the base vertex. Nothing below is
       * conditional except what the index buffer itself provides.
       *
       * take_index_buffer_ownership stays off as well: the reference belongs to the
       * caller's rwa_buffer, which outlives this draw and may be drawn with again.
       */
      struct pipe_draw_info info = {
         .mode = prim, .index_bounds_valid = true,
         .index_size = (uint16_t)index_size,
         .min_index = min_index, .max_index = max_index,
         .instance_count = instances,
         .start_instance = draw->base_instance,
         .primitive_restart = index_size && primitive_restart,
         .restart_index = restart_index,
      };
      if (index_size)
         info.index.resource = draw->index_buffer->res;
      struct pipe_draw_start_count_bias sc = {
         .start = index_size ? index_start : draw->vertex_start,
         .count = draw->vertex_count,
         .index_bias = index_size ? draw->base_vertex : 0,
      };
      struct pipe_blend_color blend = {0};
      if (draw->blend_color) memcpy(blend.color, draw->blend_color, sizeof(blend.color));
      pipe->set_blend_color(pipe, &blend);
      struct pipe_query *query = NULL;
      if (draw->visibility_mode) {
         query = pipe->create_query(pipe, draw->visibility_mode == 1 ?
            PIPE_QUERY_OCCLUSION_PREDICATE : PIPE_QUERY_OCCLUSION_COUNTER, 0);
         if (!query) {
            say(why, why_size, "could not allocate visibility query");
            rc = -1;
            goto unbind;
         }
         if (!pipe->begin_query(pipe, query)) {
            pipe->destroy_query(pipe, query);
            say(why, why_size, "could not begin visibility query");
            rc = -1;
            goto unbind;
         }
      }
      pipe->draw_vbo(pipe, &info, 0, NULL, &sc, 1);
      if (query) {
         pipe->end_query(pipe, query);
         int result = finish_or_say_why(device, true, "visibility query", why, why_size);
         union pipe_query_result visibility = {0};
         if (result == 0) {
            if (!pipe->get_query_result(pipe, query, false, &visibility)) {
               say(why, why_size, "completed visibility query has no result");
               result = -1;
            } else {
               uint8_t *destination = (uint8_t *)rwa_buffer_map(draw->visibility_buffer) + draw->visibility_offset;
               uint64_t previous;
               memcpy(&previous, destination, sizeof(previous));
               uint64_t value = draw->visibility_mode == 1 ? previous | visibility.b : previous + visibility.u64;
               memcpy(destination, &value, sizeof(value));
            }
         }
         pipe->destroy_query(pipe, query);
         if (result) { rc = result; goto unbind; }
      }
   }

   rc = 0;
   for (unsigned i = 0; i < draw->color_count; i++)
      if (draw->color[i]) xr_written(draw->color[i]);

unbind:
   /* Chlorophyll: views and samplers stay bound for the next draw (rwa_device.bound_views; unbind_tex_state frees them
    * safely); shader images do not. */
   if (fbound.num_images)
      pipe->set_shader_images(pipe, PIPE_SHADER_FRAGMENT, 0, 0, fbound.num_images, NULL);
   if (!render->generated_vertex && vbound.num_images)
      pipe->set_shader_images(pipe, PIPE_SHADER_VERTEX, 0, 0, vbound.num_images, NULL);
   if (!rc) {
      for (unsigned i = 0; i < fbound.xr_write_count; i++)
         if (rwa_texture_store(fbound.xr_writes[i], why, why_size)) { rc = -1; break; }
      for (unsigned i = 0; i < vbound.xr_write_count && !rc; i++)
         if (rwa_texture_store(vbound.xr_writes[i], why, why_size)) rc = -1;
   }
   /* The framebuffer is released before the surfaces are destroyed, and both before the
    * caller's next call, which may be rwa_texture_destroy on one of these attachments:
    * a context still holding a surface of a freed resource is the same trap as a bound
    * sampler state (rwa_sampler_destroy).
    */
   /* Chlorophyll: the framebuffer stays bound for the next draw of the pass (rwa_device.fb_color); the surfaces
    * belong to their textures, and rwa_texture_destroy unbinds the framebuffer if it still holds one. */
   return rc;
}

#include "air_metal_heap.c.inc"
