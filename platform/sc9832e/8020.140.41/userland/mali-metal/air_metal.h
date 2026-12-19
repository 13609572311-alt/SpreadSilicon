

#ifndef AIR_METAL_H
#define AIR_METAL_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct rwa_device;
struct rwa_buffer;
struct rwa_texture;
struct rwa_sampler;
struct rwa_compute;
struct air_module;
#define RWA_MAX_TEXTURE_BINDINGS 31
struct air_module *rwa_module_open(const void *, size_t, char *, size_t);
void rwa_module_close(struct air_module *);

struct rwa_device_limits {
    uint32_t threads[3];
    uint64_t groups[3];
    uint32_t threadgroup_memory, sample_counts;
    uint64_t buffer_length, working_set;
};

const struct rwa_device_limits *rwa_device_get_limits(const struct rwa_device *);

struct rwa_compute_info {
	unsigned max_threads_per_group;    /* -maxTotalThreadsPerThreadgroup */
	unsigned thread_execution_width;   /* -threadExecutionWidth */
	unsigned static_shared_bytes;      /* -staticThreadgroupMemoryLength */
	unsigned buffers;                  /* how many buffer bindings the shader reads */
	unsigned textures;                 /* and textures, and samplers: a driver that cannot */
	unsigned samplers;                 /* bind them yet needs to know before it dispatches */

	/* Which of those buffer indices are ARGUMENT BUFFERS rather than buffer
	 * arguments, one bit each (`air.indirect_buffer`, see below). A driver needs
	 * this before it dispatches for the reason it needs vertex_stream_mask before
	 * it draws: Metal has ONE buffer table and an index in it is either a set or an
	 * argument, and which it is nobody but the shader knows. Appended, so every
	 * field a driver already fills keeps its offset.
	 */
	unsigned argbuf_mask;
};

/* The device. One per Metal device object; it owns the screen and one context.
 * Returns NULL and fills `why` when there is no GPU to open -- which on this port is the
 * ordinary case when the kernel was booted without gpu=1. */
struct rwa_device *rwa_device_open(char *why, size_t why_size);
void rwa_device_close(struct rwa_device *device);

const char *rwa_device_name(struct rwa_device *device);

/* Memory a shader can read and write, and the processor can too. The mapping is write
 * combined, as the kernel makes it, so a driver has nothing to flush.
 *
 * It is also what an index buffer is (rwa_draw.index_buffer): Metal has one buffer
 * object and the application decides at the draw what the bytes in it are, so this makes
 * memory that can be any of them rather than asking what it will be used for. */
struct rwa_buffer *rwa_buffer_create(struct rwa_device *device, size_t size,
				     char *why, size_t why_size);
struct rwa_buffer *rwa_buffer_from_memory(struct rwa_device *, void *, size_t,
                                        char *why, size_t why_size);
void *rwa_buffer_map(struct rwa_buffer *buffer);
size_t rwa_buffer_size(struct rwa_buffer *buffer);
void rwa_buffer_destroy(struct rwa_buffer *buffer);
uint64_t rwa_device_allocated_size(struct rwa_device *);
size_t rwa_buffer_allocated_size(struct rwa_buffer *);
size_t rwa_texture_allocated_size(struct rwa_texture *);
struct rwa_buffer *rwa_buffer_alias(struct rwa_buffer *, size_t offset, size_t size,
                                    char *why, size_t why_size);

struct rwa_compute *rwa_compute_create(struct rwa_device *device, const void *bitcode,
				       size_t size, const char *entry,
				       struct rwa_compute_info *info, char *why, size_t why_size);
void rwa_compute_destroy(struct rwa_compute *compute);

struct rwa_texture_shape {
	unsigned pixel_format;
	unsigned type;
	unsigned width, height, depth;
	unsigned array_length;
	unsigned mip_levels;
	unsigned sample_count;
	unsigned usage;
};

struct rwa_texture *rwa_texture_create(struct rwa_device *device,
				       const struct rwa_texture_shape *shape,
				       char *why, size_t why_size);
struct rwa_texture *rwa_texture_from_memory(struct rwa_device *, const struct rwa_texture_shape *,
                                          void *, size_t, unsigned, char *, size_t);
int rwa_heap_texture_size(struct rwa_device *, const struct rwa_texture_shape *,
                          size_t *size, size_t *alignment, char *why, size_t why_size);
struct rwa_texture *rwa_texture_from_heap(struct rwa_buffer *, size_t offset, size_t size,
   const struct rwa_texture_shape *, char *why, size_t why_size);
struct rwa_texture *rwa_texture_from_buffer(struct rwa_buffer *, size_t offset, size_t row_stride,
   const struct rwa_texture_shape *, char *why, size_t why_size);
struct rwa_texture *rwa_texture_view(struct rwa_texture *, unsigned format, unsigned type,
   unsigned first_level, unsigned level_count, unsigned first_slice, unsigned slice_count,
   char *why, size_t why_size);
struct rwa_texture *rwa_texture_compressed_view(struct rwa_texture *, unsigned, unsigned,
   unsigned, unsigned, char *, size_t);
const struct rwa_texture_shape *rwa_texture_get_shape(const struct rwa_texture *);
int rwa_texture_rotate_surface(struct rwa_texture *logical, struct rwa_texture *physical,
   unsigned rotation, bool load, char *why, size_t why_size);
int rwa_texture_resolve(struct rwa_texture *, struct rwa_texture *);
int rwa_texture_blit_aspects(struct rwa_texture *, struct rwa_texture *, unsigned, char *, size_t);
void rwa_texture_destroy(struct rwa_texture *texture);

bool rwa_texture_format_is_xr(unsigned format);
int rwa_texture_store(struct rwa_texture *texture, char *why, size_t why_size);
int rwa_texture_invalidate_surface(struct rwa_texture *texture);

struct rwa_texture *rwa_texture_from_surface(struct rwa_device *device,
					     const struct rwa_texture_shape *shape,
					     int surface_id, unsigned offset,
					     unsigned row_bytes, char *why, size_t why_size);

/*
 * Pixels in and out, which is -replaceRegion:... and -getBytes:... on the Metal side. The
 * region is given in texels and `stride` in bytes per row of the caller's memory; a stride
 * of 0 means tightly packed. 0, or -1 and a sentence.
 */
int rwa_texture_write(struct rwa_texture *texture, unsigned level, unsigned layer,
		      const unsigned origin[3], const unsigned size[3], const void *bytes,
		      size_t stride, char *why, size_t why_size);
int rwa_texture_read(struct rwa_texture *texture, unsigned level, unsigned layer,
		     const unsigned origin[3], const unsigned size[3], void *bytes,
		     size_t stride, char *why, size_t why_size);
int rwa_texture_write_strided(struct rwa_texture *, unsigned, unsigned,
   const unsigned[3], const unsigned[3], const void *, size_t, size_t, char *, size_t);
int rwa_texture_read_strided(struct rwa_texture *, unsigned, unsigned,
   const unsigned[3], const unsigned[3], void *, size_t, size_t, char *, size_t);

/*
 * What a depth/stencil texture holds, by aspect, which is the reading rwa_texture_read
 * cannot give.
 *
 * `depth` takes one float per texel and `stencil` one byte per texel, both tightly
 * packed in the region's own row-major order, and either may be NULL. An aspect the
 * format does not have is refused BY NAME rather than filled with something: asking the
 * stencil of a Depth32Float texture is a caller that believes it allocated a different
 * texture, and a buffer of zeros would confirm that belief.
 *
 * The depth comes back as a float in [0, 1] whatever the format stores -- Depth16Unorm's
 * 65535 is 1.0 here -- because that is the number a depth test was made of and the only
 * one two formats can be compared in. The decoding is Mesa's own for the format
 * (util_format's unpack_z_float / unpack_s_8uint), not arithmetic written here, for the
 * reason the colour formats are a table of identities: a depth format packed by hand is
 * a wrong number that still looks like a depth.
 *
 * 0, or -1 and a sentence.
 */
int rwa_depth_read(struct rwa_texture *texture, unsigned level, unsigned layer,
		   const unsigned origin[3], const unsigned size[3], float *depth,
		   uint8_t *stencil, char *why, size_t why_size);

/*
 * What textures a module declares, slot by slot, in Metal's own terms.
 *
 * Everything above takes a texture's shape FROM the caller, because a driver has the
 * application's MTLTextureDescriptor in hand and never has to ask. Two callers do have
 * to ask, and neither has a descriptor to read it from:
 *
 *   - Metal's own pipeline reflection. -newRenderPipelineStateWithDescriptor:options:
 *     reflection: has to report MTLArgument.textureType and .textureDataType for every
 *     binding, and only whoever read the shader knows them.
 *   - a test standing in for an application. userland/src/metal_drv_test.m --draw-all
 *     sweeps every fragment function of a .metallib, and with one kind and one format
 *     bound for the whole library 13 of Apple's 271 were refused -- by this library, and
 *     rightly: they declare a texture3d, a texture2d<int> or a multisample texture where
 *     a texture2d<float> was bound. Thirteen shaders went unmeasured for a reason that
 *     has nothing to do with the hardware.
 *
 * What comes back is read off the same slots rwa_dispatch and rwa_render_draw judge a
 * binding by, through the same two helpers, so the two cannot drift: a caller that binds
 * what this reports is not refused for the shape, and a caller that binds something else
 * is refused BY NAME -- which is what keeps a deliberate mismatch testable.
 */
enum rwa_element {
	RWA_ELEMENT_UNKNOWN = 0,  /* the module states none: any format is accepted */
	RWA_ELEMENT_FLOAT,        /* float, half: a floating-point or normalised format */
	RWA_ELEMENT_INT,          /* int, short: a signed integer format */
	RWA_ELEMENT_UINT,         /* uint, ushort: an unsigned integer format */
};

struct rwa_texture_decl {
	unsigned index;          /* Metal's [[texture(n)]] */
	unsigned type;           /* MTLTextureType, as rwa_texture_shape.type takes it */
	unsigned type_known;     /* 0 when the shader indexes this slot with a computed
				  * value and no instruction declared a kind: `type` says
				  * nothing then, and any texture is accepted */
	unsigned usage;          /* the MTLTextureUsage bits the shader needs. Honoured and
				  * not advisory: a texture made without ShaderWrite is
				  * refused for a shader that writes it */
	unsigned element;        /* enum rwa_element */
	unsigned element_bits;   /* 32 for float/int/uint, 16 for half/short/ushort; 0 when
				  * Apple's metadata carries no type name for the slot and
				  * the element type came from the instructions, which say
				  * the class and not the width */
	char metal_type[64];     /* air.arg_type_name as Apple wrote it, e.g.
				  * "texture2d<half, write>"; "" when the module has none.
				  * Copied, not pointed at: this call frees everything it
				  * read before it returns */
};

/*
 * Fills `out` with one entry per texture slot the module declares, in slot order, and
 * writes how many into *count. Returns 0, or -1 with a sentence -- including when there
 * are more than `max` or when a slot is past the sixteen this library binds, because a
 * caller that quietly bound the first few would be dispatching a shader with a slot
 * nothing was bound to, which is the one outcome worse than an error.
 *
 * `bitcode`/`size`/`entry` are rwa_compute_create's, wrapper or not, and every stage is
 * accepted: a fragment shader's textures are as much a declaration as a kernel's. The
 * module is translated to answer, so a module this library cannot translate is refused
 * here with the same sentence rwa_compute_create would give.
 */
int rwa_module_textures(struct rwa_device *device, const void *bitcode, size_t size,
			const char *entry, struct rwa_texture_decl *out, unsigned max,
			unsigned *count, char *why, size_t why_size);

struct rwa_sampler_state {
	unsigned address[3];       /* s, t, r */
	unsigned min_filter, mag_filter, mip_filter;
	unsigned compare_function;         /* MTLCompareFunction: 0 Never .. 7 Always */
	unsigned max_anisotropy;
	unsigned normalized_coordinates;   /* 0: in pixels, as Metal's unnormalized sampler */
	float lod_min, lod_max;
};

struct rwa_sampler *rwa_sampler_create(struct rwa_device *device,
				       const struct rwa_sampler_state *state,
				       char *why, size_t why_size);
void rwa_sampler_destroy(struct rwa_sampler *sampler);

#define RWA_MAX_ARGBUF_MEMBERS 64

enum rwa_argbuf_kind {
	RWA_ARGBUF_BUFFER = 0,     /* `constant` or `device`: which it is, the shader decides */
	RWA_ARGBUF_TEXTURE = 1,
	RWA_ARGBUF_SAMPLER = 2,
};

/*
 * One member of one set, as the module declares it, in both namings -- and it takes two
 * because neither can be derived from the other:
 *
 *   - `id` is Metal's `[[id(n)]]`, which is what the APPLICATION passes to
 *     -setTexture:atIndex: and what this library's record is keyed by. It is per set, so
 *     set 0's member 0 and set 1's member 0 both say 0.
 *   - `index` is the flat per-kind binding the FRONTEND allocated, which is what the GPU
 *     is programmed with. A driver never has to use it: it is here so that the mapping
 *     can be read back and checked rather than trusted.
 */
struct rwa_argbuf_member {
	unsigned id;
	unsigned kind;             /* enum rwa_argbuf_kind */
	unsigned index;
	unsigned write;            /* 1 when the shader writes this member */
	char name[48];             /* air.arg_name, as Apple's compiler wrote it; "" if none */
};

struct rwa_argbuf_layout {
	unsigned metal_index;      /* the [[buffer(n)]] the SET is bound at */
	unsigned encoded_length;
	unsigned alignment;
	unsigned member_count;
	struct rwa_argbuf_member members[RWA_MAX_ARGBUF_MEMBERS];
};

/*
 * What argument buffers a module declares, set by set, in Metal's own terms:
 * rwa_module_textures' shape, for rwa_module_textures' reason. A driver asked for
 * -[MTLFunction newArgumentEncoderWithBufferIndex:] has a function's bitcode and nothing
 * else -- no pipeline yet, and no descriptor to read the layout from -- and the numbers
 * it must answer with are in the module.
 *
 * Returns 0 and fills `out` with the sets in the order the module declares them, or -1
 * and a sentence. A module with no argument buffer is 0 sets and not an error.
 *
 * REFUSED BY NAME here rather than at the draw, because each would otherwise be a
 * length the application allocates against: a set with more members than this library
 * records; two sets at one Metal buffer index; a member whose id is past the number of
 * members the set declares (Apple's encodedLength is over the highest id, and a set with
 * a gap in its ids would be allocated too short); and anything the module cannot be
 * translated at all for, with the sentence rwa_compute_create would give.
 */
int rwa_module_argbufs(struct rwa_device *device, const void *bitcode, size_t size,
		       const char *entry, struct rwa_argbuf_layout *out, unsigned max,
		       unsigned *count, char *why, size_t why_size);

/*
 * THE ENCODER, which is these three calls and no object: an encoder's whole state is
 * (destination buffer, destination offset), which the caller passes to each one, so
 * -setArgumentBuffer:offset: is a driver-side assignment and nothing happens here until
 * a member is set.
 *
 * `id` is Metal's `[[id(n)]]` as the application gave it. The KIND is the call, as it is
 * in Metal, and a member set with the wrong one is refused at the draw by name -- not
 * here, where the set this buffer is being encoded for is not known: one buffer may be
 * encoded for a set declared by a shader this library has never seen.
 *
 * `offset` on a buffer member is Metal's own `offset:` and is honoured, by the same rule
 * a DIRECT buffer argument's offset follows -- struct rwa_buffer_bind has it, and the
 * short of it is that a `constant` binding is served at any offset and a `device` one at
 * an offset this GPU cannot fetch from is refused by name. It is the ordinary case of an
 * application with one allocation and many blocks in it, and it is checked at the draw
 * rather than here, where the set this buffer is being encoded for is not known.
 *
 * 0, or -1 and a sentence: a destination that is not a buffer, an id past
 * RWA_MAX_ARGBUF_MEMBERS, a resource of another device, or an offset past the end of the
 * buffer being encoded.
 *
 * The records hold the resources, and keeping them alive while the encoding is drawn
 * with is the application's business, exactly as it is in Metal -- an argument buffer
 * there holds raw handles, which is what -useResource: exists for. What this library
 * does guarantee is that a resource destroyed after it was encoded is a REFUSAL at the
 * next draw and not a read of freed memory: rwa_buffer_destroy, rwa_texture_destroy and
 * rwa_sampler_destroy scrub the member they were encoded into and the draw then names
 * it.
 */
int rwa_argbuf_encode_buffer(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
			     struct rwa_buffer *buffer, size_t offset, char *why,
			     size_t why_size);
int rwa_argbuf_encode_texture(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
			      struct rwa_texture *texture, char *why, size_t why_size);
int rwa_argbuf_encode_sampler(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
			      struct rwa_sampler *sampler, char *why, size_t why_size);

/*
 * How many members are recorded at (dest, dest_offset), which is what -[MTLArgumentEncoder
 * constantDataAtIndex:] and a test need and what the refusal at the draw turns on: zero
 * is "this buffer was never encoded", and nothing else about a buffer says that. Not part
 * of any Metal protocol.
 */
unsigned rwa_argbuf_encoded_members(const struct rwa_buffer *dest, size_t dest_offset);

struct rwa_buffer_bind {
	struct rwa_buffer *buffer;   /* NULL: nothing bound at this index */
	size_t offset;               /* Metal's own `offset:` */
};

/*
 * What a dispatch is given. Each array is bound at indices 0..count-1, which is the
 * convention the front end already uses for a kernel's arguments.
 *
 * A shader that declares a texture the caller did not bind must not be dispatched: it would
 * read a slot nothing was bound to, and the answer would look like a result. This library
 * refuses that, by name, which is why rwa_compute_info reports the counts a shader wants.
 */
struct rwa_bindings {
	struct rwa_buffer *const *buffers;
	unsigned buffer_count;
	struct rwa_texture *const *textures;
	unsigned texture_count;
	struct rwa_sampler *const *samplers;
	unsigned sampler_count;
};

int rwa_dispatch(struct rwa_compute *compute, const struct rwa_bindings *bindings,
		 const unsigned groups[3], const unsigned group_size[3],
		 char *why, size_t why_size);

/*
 * The same dispatch, with the kernel's BUFFER TABLE: `table` is indexed by Metal's own
 * buffer index, as rwa_bindings.buffers is, and covers `table_count` slots from 0. It is
 * what carries an argument buffer's encoding offset and a buffer argument's own offset --
 * see struct rwa_buffer_bind, which has the whole of what each means.
 *
 * rwa_dispatch is this with no table at all: every offset is then zero, and a kernel that
 * declares an argument buffer is refused through it by name.
 *
 * It is a second entry point and not two more fields in rwa_bindings, and the reason is
 * the one rwa_buffer_bind gives: rwa_bindings is embedded by value in rwa_draw, so
 * growing it would move half of that struct for every driver built against the other
 * header. A new symbol, by contrast, is simply absent in an older library -- which the
 * driver's own dlsym already treats as a library too old to use.
 */
int rwa_dispatch_buffers(struct rwa_compute *compute, const struct rwa_bindings *bindings,
			 const struct rwa_buffer_bind *table, unsigned table_count,
			 const unsigned groups[3], const unsigned group_size[3],
			 char *why, size_t why_size);

int rwa_dispatch_threadgroup_memory(struct rwa_compute *, const struct rwa_bindings *,
   const struct rwa_buffer_bind *, unsigned, const unsigned groups[3],
   const unsigned group_size[3], const unsigned shared_lengths[31], char *, size_t);

/* Wait for everything dispatched so far, with a real fence. 0, or -1 and a sentence. */
int rwa_finish(struct rwa_device *device, char *why, size_t why_size);
void rwa_memory_barrier(struct rwa_device *device);
uint64_t rwa_device_timestamp(struct rwa_device *);
struct rwa_fence *rwa_flush(struct rwa_device *device);
int rwa_fence_wait(struct rwa_device *device, struct rwa_fence *fence, char *why, size_t why_size);
void rwa_fence_release(struct rwa_device *device, struct rwa_fence *fence);
int rwa_texture_copy(struct rwa_texture *src, unsigned slevel, unsigned sslice, const unsigned so[3],
                     struct rwa_texture *dst, unsigned dlevel, unsigned dslice, const unsigned dorg[3], const unsigned size[3]);
/* Chlorophyll: generateMipmapsForTexture on the GPU, levels 1..last from level 0 (0 or -1). */
int rwa_texture_generate_mipmaps(struct rwa_texture *texture);

struct rwa_render;
struct rwa_depth_stencil;

// Gallium binds one depth/stencil surface. Separate Metal attachments are combined
// into a temporary surface, with load/store actions copying only their own aspect.

struct rwa_vertex_attribute {
	unsigned format;         /* MTLVertexFormat; 0 (Invalid) is "not configured" */
	unsigned offset;         /* bytes from the start of the element, as Metal's is */
	unsigned buffer_index;   /* which stream it is fetched from: layout[] and
				  * rwa_draw.vertex_streams are indexed by this */
};

struct rwa_vertex_layout {
	unsigned stride;         /* bytes between one vertex's element and the next */
	unsigned step_function;  /* MTLVertexStepFunction: Constant 0, PerVertex 1,
				  * PerInstance 2, PerPatch 3, PerPatchControlPoint 4 */
	/* Metal's stepRate: with PerInstance, how many consecutive instances share one
	 * element, which is Gallium's instance_divisor exactly. ZERO IS READ AS ONE,
	 * because Metal's own default is 1 and a caller's struct filled in only as far
	 * as it cared about leaves this at 0 -- the same reading rwa_draw.instance_count
	 * gets, and for the same reason. With Constant there is no rate to honour (every
	 * vertex and every instance reads element 0) and this field is not read at all.
	 */
	unsigned step_rate;
};

/* Metal's own limits, from Apple's feature tables: 31 attributes and 31 buffer indices.
 * The modules corroborate the buffer half on this device -- every one of them carries
 * `air.max_device_buffers i32 31` -- and Gallium has room for both (PIPE_MAX_ATTRIBS is
 * 32 for elements and for buffers alike). What the SHADER side can use is narrower and
 * is the frontend's business: NIR has sixteen VERT_ATTRIB_GENERIC slots, so an
 * attribute index of 16 or more is refused when the module is translated, long before
 * one of these entries is read.
 */
#define RWA_MAX_VERTEX_ATTRIBUTES 31
#define RWA_MAX_VERTEX_BUFFERS    31

/*
 * THE BLEND STATE: MTLRenderPipelineColorAttachmentDescriptor's other half, and the
 * second thing this contract did not have at all.
 *
 * What the absence looked like. iOS's own window server composites the home screen
 * through this library, and CoreAnimation composites its layers with PREMULTIPLIED
 * ALPHA: a layer's texel holds colour already multiplied by its own coverage, and the
 * pipeline is asked for source-over -- source times one, plus destination times one
 * minus the source's alpha. With no blend state in the shape, every pipeline this
 * library made was
 *
 *     create_blend_state(pipe, &(struct pipe_blend_state){ .rt[0].colormask = RGBA })
 *
 * which is blending OFF: the source replaces the destination. A label layer whose
 * background is transparent black then lands as OPAQUE BLACK, which is exactly what the
 * phone showed -- every icon label in a black box, the Search pill a black rectangle,
 * the dock edged in dark red, the widgets flat white or black slabs. Not a refusal and
 * not a crash: a picture, wrong in a way only a photograph could report.
 *
 * WHAT IS CARRIED, and it is Metal's own eight properties per colour attachment, as
 * Metal's own numbers. The library maps each enumeration BY TABLE, refuses what it
 * cannot serve BY NAME, and derives nothing from a cast -- MTLBlendFactor and
 * pipe_blendfactor agree on exactly two of nineteen values, MTLColorWriteMask's bits run
 * in the OPPOSITE ORDER to Gallium's colormask, and air_metal.c has both tables with the
 * arithmetic of every disagreement written out.
 *
 * WHAT THE COMPOSITOR ACTUALLY ASKS FOR, measured and not assumed. CoreAnimation builds
 * every one of its pipelines in one function
 * (CA::OGL::MetalContext::create_pipeline_state, 0x188378090 of this device's
 * QuartzCore), out of a 55-entry table of blend modes at 0x18855c092, and what it sends
 * is readable instruction by instruction:
 *
 *     mode 3  "sov"  blendingEnabled YES, One / OneMinusSourceAlpha, Add, both halves,
 *                    and writeMask NEVER SENT -- so All, Apple's default
 *     mode 9  "dot"  Zero / OneMinusSourceAlpha      mode 12 "add"  One / One
 *     mode 15 "mul"  DestinationColor / Zero         mode 8  "din"  Zero / SourceAlpha
 *     mode 6  "sap"  DestinationAlpha / OneMinusSourceAlpha
 *     mode 13 "sbs"  One / One, ReverseSubtract      mode 16 "scn"  One / OneMinusSourceColor
 *
 * Of the 1079 pipelines in this device's own precompiled archive
 * (QuartzCore.framework/default.pipelinelib/pipelines.desc, whose names carry the mode),
 * 472 are source-over, 33 "dot", 31 "add", 19 "mul", 13 "din", 3 "sap", 2 "sbs", 1
 * "scn", 1 "ldg" -- and NOT ONE uses a factor this library refuses. The refusals below
 * cost the home screen nothing; they are there for the applications.
 *
 * AND 504 OF THOSE 1079 CARRY NO BLEND STATE AT ALL, which is the trap. Those layers
 * blend INSIDE THE FRAGMENT SHADER -- the mode is lifted into the fixed-function blender
 * only when it is one of the first 26 and some other conditions hold
 * (Pipeline::Spec::lift_blend_function, 0x18834859c), and the twenty-eight Photoshop-like
 * modes from "pld" onwards never are -- so their descriptor arrives UNTOUCHED, at
 * Apple's own defaults. Those defaults were read off
 * -[MTLRenderPipelineColorAttachmentDescriptorInternal init] (0x181a2e9a8), which writes
 * the word 0x78001080:
 *
 *     blendingEnabled NO, both operations Add, sourceRGB One, sourceAlpha One,
 *     destinationRGB Zero, destinationAlpha Zero, writeMask All (0xf)
 *
 * SO: THE SOURCE FACTOR OF A PIPELINE THAT DOES NOT BLEND IS ONE, AND ITS WRITE MASK IS
 * 0xF. A driver that inferred "this descriptor carries blending" from any field being
 * non-zero would turn the blender on for 504 of 1079 pipelines that have already blended
 * in their shader, and double-blend the home screen. `blendingEnabled` is the only field
 * that says, and when it is false this library reads NOTHING ELSE of the entry but the
 * write mask -- which is Metal's own rule.
 *
 * `color_blend_count` IS NOT DECORATION, and it is the one field here that is not
 * Metal's. It says how many entries of `color_blend[]` the caller filled in, and ZERO
 * MEANS NONE AT ALL -- blending off, all four channels written, which is the state every
 * draw this library ever made used and what a shape built before this field existed
 * still asks for. It has to exist because every field of a blend descriptor has a
 * meaningful zero and NOT ONE of those zeros is Metal's default, as the word above
 * shows:
 *
 *     blendingEnabled    false     -- which IS Metal's default, so zero is safe here
 *     writeMask          None (0)  -- Metal's default is All (0xf), and a zeroed entry
 *                                     would write NOTHING: a pipeline that draws
 *                                     nothing at all, and no refusal to say why
 *     the four factors    Zero     -- and Metal's defaults are One, One, Zero, Zero
 *     the two operations  Add      -- the one field whose zero IS the default
 *
 * So there is no value of `write_mask` that can mean "the caller never said", and the
 * project has already paid once for reading a meaningful zero as an absence: compare
 * function 8 is `never`, which is what Apple's own metal_stdlib writes into an inline
 * sampler, and a test for "not zero" refused 653 of 653 draws. The count is how this
 * contract tells None from never-said, and it is one number about the array rather than
 * a second opinion inside each entry.
 *
 * THE ENTRIES REALLY DO DIFFER PER ATTACHMENT on this device, so independent blending is
 * not a hypothetical: create_pipeline_state's own multiple-attachment loop sends
 * `setWriteMask: 0` to every attachment that is not the primary one and sends
 * `setBlendingEnabled:` to none of them, while the primary one gets the blend. That is
 * exactly the case Gallium's `independent_blend_enable` exists for, and exactly the case
 * where leaving it clear makes rt[0] govern them all.
 *
 * A caller that gives FEWER entries than `color_count` attachments is refused by name:
 * filling in attachment 0 and leaving attachment 1 to the zeros would turn the second
 * attachment's blending silently off, which is the failure this whole field exists to
 * end.
 *
 * It is in the SHAPE because that is where Metal puts it -- blend state is compiled into
 * the pipeline, not set on the encoder -- with ONE exception that is therefore refused:
 * the four factors that read Metal's BLEND COLOUR
 * (-setBlendColorRed:green:blue:alpha:) are encoder state, this contract has nowhere to
 * carry it, and the driver's own setter is a stub. See the refusal list at
 * rwa_render_create.
 */
struct rwa_color_blend {
	unsigned blending_enabled;               /* isBlendingEnabled */
	unsigned rgb_blend_operation;            /* MTLBlendOperation */
	unsigned alpha_blend_operation;          /* MTLBlendOperation */
	unsigned source_rgb_blend_factor;        /* MTLBlendFactor */
	unsigned destination_rgb_blend_factor;   /* MTLBlendFactor */
	unsigned source_alpha_blend_factor;      /* MTLBlendFactor */
	unsigned destination_alpha_blend_factor; /* MTLBlendFactor */
	/* MTLColorWriteMask, which is FOUR BITS IN THE OTHER ORDER FROM GALLIUM'S: Metal
	 * has Red at 1 << 3 and Alpha at 1 << 0 where PIPE_MASK_R is 0x1 and PIPE_MASK_A
	 * is 0x8. All (0xf) and None (0) are the same number either way, and so are
	 * green|blue and red|alpha, so twelve of the sixteen masks are exchanged by a
	 * cast and four are not -- which is why a test that only ever asks for All would
	 * pass with the bits backwards. Anything above 0xf is refused by name.
	 */
	unsigned write_mask;
};

struct rwa_render_shape {
	unsigned color_format[8];      /* MTLPixelFormat per colour attachment */
	unsigned color_count;
	unsigned depth_format;         /* MTLPixelFormat, or 0 for none */
	unsigned stencil_format;       /* the same format again, or 0: see above */
	unsigned sample_count;

	/*
	 * MTLRenderPipelineDescriptor.vertexDescriptor, appended for the reason the
	 * indexed fields of rwa_draw were appended: userland/src/hkmetal.m holds a
	 * copy of this struct typed out by hand, and appending leaves every field that
	 * driver already fills at the offset it already reads. Both still have to be
	 * rebuilt together.
	 *
	 * It is in the SHAPE and not in the draw because that is where Metal puts it: the
	 * vertex descriptor is pipeline state, compiled once, and -setVertexBuffer: is
	 * encoder state. The two halves of one fetch therefore arrive in two calls, and
	 * what each is checked against is different -- the layout against the shader at
	 * creation, the buffers against the layout at the draw.
	 */
	struct rwa_vertex_attribute vertex_attribute[RWA_MAX_VERTEX_ATTRIBUTES];
	struct rwa_vertex_layout vertex_layout[RWA_MAX_VERTEX_BUFFERS];

	/*
	 * MTLRenderPipelineColorAttachmentDescriptor's blend state, one entry per colour
	 * attachment, and APPENDED -- 8 * 32 + 4 = 260 bytes at the END of this struct,
	 * with every field above it left at the offset it already had.
	 *
	 * That is not tidiness. userland/src/hkmetal.m holds a copy of this struct
	 * typed out by hand, and this port has paid twice for a field inserted in the
	 * MIDDLE of a shared struct: once with a primitive type arriving as 1871292816
	 * (rwa_draw, see there), and once when struct air_resource grew by eight bytes
	 * and every resource after the first was read eight bytes early. Appending is
	 * what keeps the damage of a half-rebuilt pair to the new field alone. Both
	 * copies still have to be rebuilt together.
	 *
	 * `color_blend_count` of 0 is "this shape carries no blend state", which is
	 * blending off and all four channels written -- see struct rwa_color_blend for
	 * why a count is needed and a zeroed entry cannot stand in for one.
	 */
	struct rwa_color_blend color_blend[8];
	unsigned color_blend_count;
	bool alpha_to_coverage, alpha_to_one, rasterization_disabled;
};

/*
 * ONE THING ABOUT THE FOUR COUNTS BELOW, now that an argument buffer's members are
 * bindings of their own: they count the Gallium slots the stage READS, members included,
 * because that is what they have always meant and what a mismatch would be refused
 * against. A member is not a slot the driver fills, though -- it is filled from the
 * encoder's record (rwa_argbuf_bind) -- so a driver that bound `fragment_textures`
 * textures of its own would be binding over the members' slots. What it binds directly
 * is what the application bound at Metal's own indices, and nothing else; the masks
 * below say which buffer indices are sets.
 */
struct rwa_render_info {
	unsigned vertex_buffers;       /* what each stage binds, so a driver can refuse a */
	unsigned fragment_buffers;     /* mismatch before it draws rather than read a slot */
	unsigned fragment_textures;    /* nothing was bound to */
	unsigned fragment_samplers;
	unsigned generated_vertex_stage;   /* 1 when this library supplied the vertex stage */

	/* 1 when the fragment shader stores to [[depth]], and then the depth buffer holds
	 * what the shader computed rather than the interpolated z. Reported rather than
	 * made a requirement, because Metal does not require a depth attachment for such a
	 * shader -- it drops the writes -- and a caller that measures a shader needs to
	 * know which of the two it is looking at. Apple's own texturedFragment2DDepth and
	 * texturedFragment3DDepth are the two in the corpus: each declares a colour output
	 * and stores nothing to it, so with no depth attachment they draw and produce
	 * nothing anyone can read.
	 */
	unsigned fragment_writes_depth;

	/*
	 * What the vertex descriptor turned into, which a driver needs for two things it
	 * cannot work out on its own: how many stream slots a draw has to fill, and what
	 * Metal's pipeline reflection would have to report.
	 *
	 * `vertex_attribute_count` is how many attributes the vertex stage FETCHES -- the
	 * number of pipe_vertex_elements built, which is the used attributes of
	 * air_shader_info and not the configured entries of the descriptor: an attribute
	 * the module marks air.arg_unused costs no fetch, and a configured attribute no
	 * module reads is ignored exactly as Metal ignores it.
	 *
	 * `vertex_attribute_index[i]` is the Metal [[attribute(n)]] of element i, so the
	 * mapping this library built can be read back and compared with the shader's own
	 * interface instead of being taken on trust. The order is driver_location order,
	 * which is the order AIR lists the attributes with the unused ones skipped -- for
	 * std_vert0_lpf (attributes 0, 1 unused, 3) the two entries are 0 and 3.
	 *
	 * `vertex_streams` is the number of slots rwa_draw.vertex_streams must cover
	 * (the highest buffer index any fetched attribute names, plus one) and
	 * `vertex_stream_mask` is which of them are actually fetched from. A slot in the
	 * count but not in the mask needs nothing bound: Gallium's set_vertex_buffers
	 * takes a count from slot 0 where Metal's -setVertexBuffer:atIndex: takes an
	 * index, so a descriptor that uses index 5 alone is still an array of six with
	 * five empty entries.
	 */
	unsigned vertex_attribute_count;
	unsigned vertex_attribute_index[16];
	unsigned vertex_streams;
	unsigned vertex_stream_mask;

	/* And which Metal buffer indices of each stage are ARGUMENT BUFFERS, one bit
	 * each. Metal's one table per stage holds three things now -- a vertex stream,
	 * a buffer argument and a set -- and only the shader and the vertex descriptor
	 * together say which an index is: the descriptor's layouts are
	 * vertex_stream_mask above, the module's sets are these, and what is in neither
	 * mask is an ordinary [[buffer(n)]] argument. A driver that cannot tell them
	 * apart would hand a set's buffer to a shader expecting a constant block.
	 *
	 * Appended for the reason the attribute fields above were appended, and the
	 * same warning applies: this struct is filled in by the library, so a driver
	 * built against the shorter one is handed more than it has room for. Both still
	 * have to be rebuilt together.
	 */
	unsigned vertex_argbuf_mask;
	unsigned fragment_argbuf_mask;

	/*
	 * WHAT THE BLEND STATE BECAME, which is here for the reason
	 * `vertex_attribute_index` is: it is the only way a caller can read back the
	 * mapping this library made instead of trusting it.
	 *
	 * `blend_enabled_mask` is one bit per colour attachment, set when that attachment
	 * ends up blending.
	 *
	 * `color_write_masks` is four bits per attachment, attachment i at bits 4*i, and
	 * they are GALLIUM's bits -- PIPE_MASK_R 0x1 .. PIPE_MASK_A 0x8 -- and NOT
	 * MTLColorWriteMask's, which run the other way round. That is the whole point of
	 * reporting it: for any mask but All, None, green|blue and red|alpha the number
	 * here MUST differ from the writeMask the caller passed, and a log line where the
	 * two agree on, say, 0xe is a log line saying the bits were never reversed.
	 *
	 * Appended, with the warning the two fields above carry: this struct is filled in
	 * BY the library, so a driver built against the shorter one is handed more than it
	 * has room for. Both still have to be rebuilt together.
	 */
	unsigned blend_enabled_mask;
	unsigned color_write_masks;
};

/*
 * MTLDepthStencilDescriptor, which is a device object in Metal and a created state here
 * for the same reason a sampler is: it is compiled once and bound at every draw, and a
 * compare function Metal does not have must be refused when the state is made rather
 * than at the draw that was going to use it.
 *
 * The fields are MTLDepthStencilDescriptor's own, and the two faces are its
 * frontFaceStencil and backFaceStencil. Nothing here is a "stencil enabled" flag,
 * because Metal has none: its defaults -- compare Always, every operation Keep -- ARE
 * the off state, and this library derives Gallium's `enabled` bit from them rather than
 * taking a flag a Metal driver has nothing to fill in with.
 *
 * `read_mask` and `write_mask` are Metal's uint32 masks of an eight-bit buffer; only the
 * low eight bits can select anything and that is what is used.
 */
struct rwa_stencil_face {
	unsigned compare_function;              /* MTLCompareFunction */
	unsigned stencil_fail_operation;        /* MTLStencilOperation */
	unsigned depth_fail_operation;          /* MTLStencilOperation */
	unsigned depth_stencil_pass_operation;  /* MTLStencilOperation */
	unsigned read_mask, write_mask;
};

struct rwa_depth_stencil_state {
	unsigned depth_compare_function;   /* MTLCompareFunction */
	unsigned depth_write_enabled;      /* isDepthWriteEnabled */
	struct rwa_stencil_face front, back;
};

struct rwa_depth_stencil *rwa_depth_stencil_create(struct rwa_device *device,
						   const struct rwa_depth_stencil_state *state,
						   char *why, size_t why_size);
void rwa_depth_stencil_destroy(struct rwa_depth_stencil *state);

struct rwa_render *rwa_render_create(struct rwa_device *device,
				     const void *vertex_bitcode, size_t vertex_size,
				     const char *vertex_entry,
				     const void *fragment_bitcode, size_t fragment_size,
				     const char *fragment_entry,
				     const struct rwa_render_shape *shape,
				     struct rwa_render_info *info, char *why, size_t why_size);
void rwa_render_destroy(struct rwa_render *render);

struct rwa_vertex_stream {
	struct rwa_buffer *buffer;   /* NULL: nothing bound at this index */
	size_t offset;               /* bytes, Metal's own `offset:` argument */
};

struct rwa_raster_state {
    unsigned cull_mode, front_winding, depth_clip_mode, fill_mode;
    float depth_bias, slope_scale, depth_bias_clamp;
};

struct rwa_draw {
	struct rwa_texture *const *color;
	unsigned color_count;
	const float *clear_color;      /* NULL, or four floats */
	struct rwa_texture *depth;     /* the depth/stencil attachment, or NULL for none */
	const float *clear_depth;      /* NULL, or one float: MTLClearDepth */
	const unsigned *clear_stencil; /* NULL, or one value: MTLClearStencil */
	const struct rwa_depth_stencil *depth_stencil;   /* NULL: no test, no write */
	unsigned stencil_reference[2];                   /* front, back */
	const float *depth_range;      /* NULL, or { znear, zfar } */
	const double *viewport;        // NULL or Metal originX, originY, width, height
	const struct rwa_raster_state *raster;
	struct rwa_bindings vertex;
	struct rwa_bindings fragment;
	unsigned primitive;
	unsigned vertex_start, vertex_count;

	/* The indexed forms. Appended rather than placed beside `primitive` on purpose:
	 * userland/src/hkmetal.m holds a copy of this struct typed out by hand, and
	 * appending leaves every field that driver already fills at the offset it already
	 * reads. Both still have to be rebuilt together -- a driver compiled against one
	 * shape of this struct calling a library built with the other read a primitive
	 * type back as 1871292816 -- and the refusals above are what turns that mismatch
	 * into a sentence instead of a picture: an index type of 1871292816, an offset no
	 * index size divides and a count no buffer holds are all refused by name.
	 */
	struct rwa_buffer *index_buffer;   /* NULL: the non-indexed -drawPrimitives: */
	unsigned index_type;               /* MTLIndexType: UInt16 = 0, UInt32 = 1 */
	size_t index_buffer_offset;        /* bytes, and a multiple of the index size */
	int base_vertex;                   /* added to every index; may be negative */
	unsigned instance_count;           /* 0 is read as one */
	unsigned base_instance;            /* Metal's offset for [[instance_id]] */

	const struct rwa_vertex_stream *vertex_streams;
	unsigned vertex_stream_count;

	/*
	 * METAL'S BUFFER TABLE for each stage, at Metal's own indices and with Metal's
	 * own offsets, covering `*_buffer_table_count` slots from 0: an argument
	 * buffer's encoding offset and a buffer argument's own offset, which
	 * `vertex.buffers` and `fragment.buffers` have nowhere to put. struct
	 * rwa_buffer_bind says what each means and what is done with it.
	 *
	 * A driver fills these from the same table it fills `vertex.buffers` and
	 * `fragment.buffers` from -- the one Metal has -- and this library takes from
	 * each side what that side owns. A stream's offset is NOT here: a vertex stream
	 * is `vertex_streams` above, which has its own, and a buffer index is never both
	 * (rwa_render_create refuses a descriptor that claims an index the module reads).
	 *
	 * APPENDED, and that is the whole reason they are four fields here instead of
	 * two in rwa_bindings: `vertex` and `fragment` are embedded by value above, so a
	 * field added inside rwa_bindings moves `primitive` and everything after it for
	 * any driver built against the other shape of this header -- which is how a
	 * primitive type once arrived as 1871292816. These four move nothing.
	 *
	 * A set the pipeline declares with nothing bound at its index is refused by
	 * name, and so is one whose buffer holds no encoding: see rwa_buffer_bind.
	 */
	const struct rwa_buffer_bind *vertex_buffer_table;
	unsigned vertex_buffer_table_count;
	const struct rwa_buffer_bind *fragment_buffer_table;
	unsigned fragment_buffer_table_count;

	/* Chlorophyll: MTLRenderCommandEncoder's scissor rect, or NULL for the whole
	 * attachment (Metal's default). { x, y, width, height } in attachment pixels, top
	 * left origin, which is Gallium's window space under this library's flipped
	 * viewport. Appended, like the fields above. */
	const unsigned *scissor;
	const float *blend_color;
	struct rwa_buffer *visibility_buffer;
	size_t visibility_offset;
	unsigned visibility_mode;
	// Zero preserves Metal's strip restart default; one disables, two enables it.
	unsigned primitive_restart_mode;
	unsigned primitive_restart_index;
};

int rwa_render_draw(struct rwa_render *render, const struct rwa_draw *draw,
		    char *why, size_t why_size);

struct rwa_clear {
	struct rwa_texture *const *color;
	unsigned color_count;
	unsigned color_mask;
	float color_value[8][4];
	struct rwa_texture *depth;
	const float *clear_depth;
	const unsigned *clear_stencil;
};
int rwa_render_clear(struct rwa_device *device, const struct rwa_clear *clear, char *why, size_t why_size);
#ifdef __cplusplus
}
#endif

#endif /* AIR_METAL_H */
