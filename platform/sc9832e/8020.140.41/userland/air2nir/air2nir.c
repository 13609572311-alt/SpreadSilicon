/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * air2nir: the frontend from the command line, as spirv2nir is for SPIR-V.
 *
 *   air2nir FILE [FUNCTION]          translate and print the NIR
 *   air2nir --ll FILE [FUNCTION]     print what the bitcode reader read, as LLVM assembly
 *   air2nir --list FILE.metallib     the functions of a container
 *   air2nir --report FILE...         one line per module, for tools/air/corpus.py
 *   air2nir --interface FILE [FUNC]  what the shader expects of the runtime
 *                                    (air_shader_info), key=value per line
 *
 * FILE is a .metallib (then FUNCTION picks one; without it, every function)
 * or one module's bitcode, wrapped or not. --report forks for every module,
 * so that an assertion in one is a line in the report and not the end of it.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <inttypes.h>

#include "nir.h"
#include "nir_builder.h"
#include "nir_air.h"
#include "air_module.h"
#include "util/ralloc.h"
#ifdef AIR_PANFROST_RUNTIME
#include "air_metal.h"
#include "PanfrostConnection.h"
#include <CoreFoundation/CoreFoundation.h>
#include <sys/sysctl.h>
#include <syslog.h>

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t main_port, CFDictionaryRef matching);
extern kern_return_t IOObjectRelease(mach_port_t object);
extern CFTypeRef IORegistryEntryCreateCFProperty(mach_port_t entry, CFStringRef key,
                                                CFAllocatorRef allocator, uint32_t options);
extern kern_return_t IORegistryEntryCreateCFProperties(mach_port_t entry, CFMutableDictionaryRef *properties,
                                                       CFAllocatorRef allocator, uint32_t options);
extern int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t buffersize);

enum { MEMORYSTATUS_CMD_GET_MEMLIMIT_PROPERTIES = 8 };
struct memorystatus_memlimit_properties {
   int32_t memlimit_active;
   uint32_t memlimit_active_attr;
   int32_t memlimit_inactive;
   uint32_t memlimit_inactive_attr;
};
#endif

static bool library_wrapper = false;

static const nir_shader_compiler_options default_options = {
   .lower_fdiv = false,
};

static void *
map_file(const char *path, size_t *size)
{
   int fd = open(path, O_RDONLY);
   if (fd < 0) {
      fprintf(stderr, "air2nir: %s: %s\n", path, strerror(errno));
      return NULL;
   }
   struct stat st;
   if (fstat(fd, &st) || st.st_size <= 0 || (uint64_t)st.st_size > SIZE_MAX) {
      fprintf(stderr, "air2nir: %s: invalid input size\n", path);
      close(fd);
      return NULL;
   }
   *size = st.st_size;
   void *p = mmap(NULL, st.st_size ? st.st_size : 1, PROT_READ, MAP_PRIVATE, fd, 0);
   close(fd);
   return p == MAP_FAILED ? NULL : p;
}

struct module_ref {
   const char *name;
   int container_type;
   const void *bitcode;
   size_t size;
};

/* every module of FILE (one, unless it is a container) */
static unsigned
modules_of(void *ctx, const char *path, const char *only, struct module_ref **out)
{
   size_t size;
   const uint8_t *data = map_file(path, &size);
   if (!data)
      return 0;
   if (size >= 4 && !memcmp(data, "MTLB", 4)) {
      struct air_metallib lib;
      const char *err;
      if (!air_metallib_parse(ctx, data, size, &lib, &err)) {
         fprintf(stderr, "air2nir: %s: %s\n", path, err);
         return 0;
      }
      *out = rzalloc_array(ctx, struct module_ref, lib.num_functions ? lib.num_functions : 1);
      unsigned n = 0;
      for (unsigned i = 0; i < lib.num_functions; i++) {
         if (only && strcmp(only, lib.functions[i].name))
            continue;
         (*out)[n++] = (struct module_ref) {
            lib.functions[i].name, lib.functions[i].type,
            lib.functions[i].bitcode, lib.functions[i].bitcode_size,
         };
      }
      return n;
   }
   *out = rzalloc(ctx, struct module_ref);
   (*out)[0] = (struct module_ref) { path, -1, data, size };
   return 1;
}

static const char *
stage_name(int stage)
{
   switch (stage) {
   case MESA_SHADER_VERTEX: return "vertex";
   case MESA_SHADER_FRAGMENT: return "fragment";
   case MESA_SHADER_COMPUTE: return "kernel";
   case MESA_SHADER_NONE: return "visible";
   default: return "unknown";
   }
}


/* The argument buffer of a wrapped library function holds floats, not the byte
 * pattern.
 *
 * Every one of these functions is compiled with no-nans-fp-math and
 * no-infs-fp-math: the module promises its inputs are finite. Arbitrary bytes
 * are mostly not -- they are infinities, NaNs and denormals -- so the inputs
 * would land outside the contract the shader was compiled under, where
 * 0 * inf may legally be either NaN or inf and a disagreement means nothing.
 * One case did disagree exactly there (folded NaN, softpipe +inf) and said
 * nothing about either side.
 *
 * Word w is ((w * 13) % 29 - 14) / 4: finite, exactly representable in
 * binary32, and different for 29 words running -- so a harness that mixed up
 * two slots, or two lanes of one slot, would get a different answer. cpuref.py
 * fills the same words.
 */
static uint8_t
library_byte(unsigned i)
{
   float f = (float)((int)((i / 4 * 13) % 29) - 14) / 4.0f;
   uint32_t u;
   memcpy(&u, &f, sizeof(u));
   return (u >> (8 * (i % 4))) & 0xff;
}

/* the same pattern cpuref.py fills its buffers with */
static uint8_t
pattern_byte(unsigned i)
{
   return library_wrapper ? library_byte(i) : (i * 7 + 13) & 0xff;
}

struct eval_state {
   struct air_shader_info *info;
   bool folded_a_load;
};

static bool
fold_buffer_loads(struct nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct eval_state *st = data;
   if (intr->intrinsic != nir_intrinsic_load_ubo && intr->intrinsic != nir_intrinsic_load_ssbo)
      return false;

   unsigned isrc = 0, osrc = 1;
   if (!nir_src_is_const(intr->src[isrc]) || !nir_src_is_const(intr->src[osrc]))
      return false;
   unsigned index = nir_src_as_uint(intr->src[isrc]);
   unsigned offset = nir_src_as_uint(intr->src[osrc]);

   /* only a buffer the interface actually declared, and only within its size */
   unsigned size = 0;
   bool found = false;
   for (unsigned i = 0; i < st->info->num_resources; i++) {
      const struct air_resource *r = &st->info->resources[i];
      bool want = intr->intrinsic == nir_intrinsic_load_ubo
                     ? r->kind == AIR_RESOURCE_CONSTANT_BUFFER
                     : r->kind == AIR_RESOURCE_DEVICE_BUFFER;
      if (want && r->index == index) {
         size = r->size ? r->size : 256;
         found = true;
         break;
      }
   }
   if (!found)
      return false;

   unsigned bytes = intr->def.num_components * intr->def.bit_size / 8;
   if (offset + bytes > size)
      return false;

   nir_const_value v[NIR_MAX_VEC_COMPONENTS] = { 0 };
   for (unsigned c = 0; c < intr->def.num_components; c++) {
      uint64_t bits = 0;
      unsigned nb = intr->def.bit_size / 8;
      for (unsigned k = 0; k < nb; k++)
         bits |= (uint64_t)pattern_byte(offset + c * nb + k) << (8 * k);
      v[c].u64 = bits;
   }

   b->cursor = nir_before_instr(&intr->instr);
   nir_def *imm = nir_build_imm(b, intr->def.num_components, intr->def.bit_size, v);
   nir_def_replace(&intr->def, imm);
   st->folded_a_load = true;
   return true;
}

/* print one stored output value, if it folded to a constant */
static void
print_output(nir_variable *var, nir_def *value)
{
   printf("  %-24s ", var->name ? var->name : "?");
   if (!nir_src_is_const(nir_src_for_ssa(value))) {
      printf("did not fold to a constant\n");
      return;
   }
   const struct glsl_type *t = glsl_without_array(var->type);
   bool is_float = glsl_get_base_type(t) == GLSL_TYPE_FLOAT ||
                   glsl_get_base_type(t) == GLSL_TYPE_FLOAT16;
   for (unsigned c = 0; c < value->num_components; c++) {
      uint64_t bits = nir_src_comp_as_uint(nir_src_for_ssa(value), c);
      if (is_float && value->bit_size == 32) {
         float f;
         uint32_t u = bits;
         memcpy(&f, &u, 4);
         printf("%s%.9g", c ? " " : "", (double)f);
      } else if (is_float && value->bit_size == 16) {
         printf("%s0x%04" PRIx64, c ? " " : "", bits);
      } else {
         printf("%s%" PRIu64, c ? " " : "", bits);
      }
   }
   printf("\n");
}

/* A wrapped library function returns its value by storing it to a buffer, not
 * to a shader output, so --eval has to read it from there. The type name comes
 * from Apple's own air.visible_output metadata, carried on the resource: how
 * to print the bytes is not something this can infer from a store.
 */
static unsigned
print_buffer_stores(nir_shader *nir, const struct air_shader_info *info)
{
   unsigned printed = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_store_ssbo)
               continue;
            if (!nir_src_is_const(intr->src[1]))
               continue;
            unsigned index = nir_src_as_uint(intr->src[1]);
            const char *type_name = NULL;
            for (unsigned i = 0; i < info->num_resources; i++) {
               const struct air_resource *r = &info->resources[i];
               if (r->kind == AIR_RESOURCE_DEVICE_BUFFER && r->index == index && r->write)
                  type_name = r->type_name;
            }
            nir_def *value = intr->src[0].ssa;
            printf("  buffer%u%*s", index, 18, "");
            if (!nir_src_is_const(nir_src_for_ssa(value))) {
               printf("did not fold to a constant\n");
               printed++;
               continue;
            }
            bool is_float = !type_name || strstr(type_name, "float") ||
                            strstr(type_name, "half");
            for (unsigned c = 0; c < value->num_components; c++) {
               uint64_t bits = nir_src_comp_as_uint(nir_src_for_ssa(value), c);
               if (is_float && value->bit_size == 32) {
                  float f;
                  uint32_t u = bits;
                  memcpy(&f, &u, 4);
                  printf("%s%.9g", c ? " " : "", (double)f);
               } else if (is_float && value->bit_size == 16) {
                  printf("%s0x%04" PRIx64, c ? " " : "", bits);
               } else {
                  printf("%s%" PRIu64, c ? " " : "", bits);
               }
            }
            printf("\n");
            printed++;
         }
      }
   }
   return printed;
}

static int
eval_module(const struct module_ref *mod)
{
   void *ctx = ralloc_context(NULL);
   const char *err = NULL;
   struct air_constant_value *fc;
   unsigned num_fc = air_module_function_constants(ctx, mod->bitcode, mod->size, &fc);
   struct air_to_nir_options options = { .constants = fc, .num_constants = num_fc,
                                        .library_wrapper = library_wrapper };
   struct air_shader_info info;
   nir_shader *nir = air_to_nir(ctx, mod->bitcode, mod->size, NULL, &options,
                                &default_options, &info, &err);
   if (!nir) {
      fprintf(stderr, "air2nir: %s: %s\n", mod->name, err);
      ralloc_free(ctx);
      return 1;
   }

   printf("eval: %s (%s), buffers filled with (i * 7 + 13) & 0xff\n", info.entry_point,
          gl_shader_stage_name(info.stage));
   for (unsigned i = 0; i < info.num_resources; i++) {
      const struct air_resource *r = &info.resources[i];
      if (r->kind == AIR_RESOURCE_CONSTANT_BUFFER || r->kind == AIR_RESOURCE_DEVICE_BUFFER)
         printf("  %s buffer at index %u, %u bytes\n",
                r->kind == AIR_RESOURCE_CONSTANT_BUFFER ? "constant" : "device",
                r->index, r->size);
   }

   struct eval_state st = { .info = &info };
   nir_shader_intrinsics_pass(nir, fold_buffer_loads, nir_metadata_control_flow, &st);

   /* Fold what the loads made foldable, and nothing else: no algebraic
    * rewriting, so the arithmetic is IEEE and comparable with LLVM's.
    *
    * Control flow is simplified, though, and that is not a rewriting of any
    * arithmetic: once a comparison has folded, the branch under it is dead and
    * the phi below it has one live source. Without this, 20 of the corpus's
    * library functions had no folded value at all -- every one of them is
    * straight-line arithmetic behind one `if` -- and a shader with a branch
    * could never be compared against LLVM, which has no such trouble.
    */
   bool progress;
   unsigned rounds = 0;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_copy_prop);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
      NIR_PASS(progress, nir, nir_opt_dce);
      NIR_PASS(progress, nir, nir_lower_vars_to_ssa);
      NIR_PASS(progress, nir, nir_opt_dead_cf);
      NIR_PASS(progress, nir, nir_opt_if, nir_opt_if_optimize_phi_true_false);
   } while (progress && ++rounds < 16);

   printf("eval: the outputs this shader stores:\n");
   unsigned printed = 0;
   printed += print_buffer_stores(nir, &info);
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_store_deref)
               continue;
            nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
            if (!deref || deref->deref_type != nir_deref_type_var)
               continue;
            print_output(deref->var, intr->src[1].ssa);
            printed++;
         }
      }
   }
   if (!printed)
      printf("  (none: every store was removed, or none folded)\n");
   ralloc_free(ctx);
   return 0;
}

static void
one_line(const char *s, FILE *fp)
{
   for (; *s; s++)
      fputc(*s == '\n' || *s == '\t' ? ' ' : *s, fp);
}

static int
interface_module(const struct module_ref *mod)
{
   void *ctx = ralloc_context(NULL);
   const char *err = NULL;
   struct air_constant_value *fc;
   unsigned num_fc = air_module_function_constants(ctx, mod->bitcode, mod->size, &fc);
   struct air_to_nir_options options = { .constants = fc, .num_constants = num_fc,
                                        .library_wrapper = library_wrapper };
   struct air_shader_info info;
   nir_shader *nir = air_to_nir(ctx, mod->bitcode, mod->size, NULL, &options,
                                &default_options, &info, &err);
   if (!nir) {
      fprintf(stderr, "air2nir: %s: %s\n", mod->name, err);
      ralloc_free(ctx);
      return 1;
   }

   printf("entry=%s\tstage=%s\n", info.entry_point, gl_shader_stage_name(info.stage));
   printf("inputs_read=0x%" PRIx64 "\n", (uint64_t)nir->info.inputs_read);
   printf("vertex_attributes=%u\tvertex_attributes_read=0x%x\n",
          info.num_vertex_attributes, info.vertex_attributes_read);
   for (unsigned i = 0; i < info.num_vertex_attributes; i++) {
      const struct air_vertex_attribute *a = &info.vertex_attributes[i];
      printf("attribute\tindex=%u\tlocation=%s\tdriver_location=%d\tcomponents=%u"
             "\tbits=%u\ttype=%s\tname=%s\tdecl=%s\tused=%s\tfc=%s\n",
             a->index, gl_vert_attrib_name((gl_vert_attrib)a->location),
             a->driver_location == ~0u ? -1 : (int)a->driver_location, a->components,
             a->bit_size,
             a->base_type == AIR_ATTRIB_FLOAT ? "float" :
             a->base_type == AIR_ATTRIB_UINT ? "uint" : "int",
             a->name ? a->name : "-", a->type_name ? a->type_name : "-",
             a->used ? "yes" : "no",
             a->function_constant ? a->function_constant : "-");
   }
   for (unsigned i = 0; i < info.num_varyings; i++)
      printf("varying\tslot=%u\tcomponents=%u\tname=%s\n", info.varyings[i].slot,
             info.varyings[i].components,
             info.varyings[i].name ? info.varyings[i].name : "-");
   for (unsigned i = 0; i < info.num_resources; i++) {
      const struct air_resource *r = &info.resources[i];
      /* set and id are the Metal name of an argument-buffer member, which is
       * the one case where index is this frontend's number and not Metal's --
       * so a check can see both halves of the mapping and not just the one it
       * would have guessed (tools/air/argbufcheck.py)
       */
      printf("resource\tkind=%d\tindex=%u\tsize=%u\tname=%s\tset=%d\tid=%d\n",
             r->kind, r->index, r->size, r->name ? r->name : "-",
             r->argbuf_set == ~0u ? -1 : (int)r->argbuf_set,
             r->argbuf_id == ~0u ? -1 : (int)r->argbuf_id);
   }
   for (unsigned i = 0; i < info.num_notes; i++) {
      fputs("note\t", stdout);
      one_line(info.notes[i], stdout);
      fputc('\n', stdout);
   }
   ralloc_free(ctx);
   return 0;
}

/* tools/air/corpus.py reads these lines: tab-separated key=value */
static void
report_one(const struct module_ref *mod)
{
   void *ctx = ralloc_context(NULL);
   const char *err = NULL, *calls = NULL;

   printf("module=%s\tcontainer=%s", mod->name,
          mod->container_type >= 0 ? air_metallib_type_name(mod->container_type) : "-");

   struct air_module *m = air_module_read(ctx, mod->bitcode, mod->size, &err);
   if (!m) {
      printf("\treader=fail\terror=");
      one_line(err, stdout);
      printf("\n");
      ralloc_free(ctx);
      return;
   }
   printf("\treader=ok");

   int stage = air_module_stage(ctx, mod->bitcode, mod->size, &calls, &err);
   printf("\tstage=%s\tcalls=", stage_name(stage));
   for (const char *c = calls; c && *c; c += strlen(c) + 1)
      printf("%s%s", c == calls ? "" : ",", c);

   /* Function constants are values the API supplies at pipeline creation. The
    * report has no API, so it compiles with every one set to zero and says so:
    * a module that needs values is not a module the translator cannot handle.
    */
   struct air_constant_value *fc;
   unsigned num_fc = air_module_function_constants(ctx, mod->bitcode, mod->size, &fc);
   struct air_to_nir_options options = { .constants = fc, .num_constants = num_fc,
                                        .library_wrapper = library_wrapper };
   if (num_fc)
      printf("\tfc=%u", num_fc);

   struct air_shader_info info;
   nir_shader *nir = air_to_nir(ctx, mod->bitcode, mod->size, NULL, &options, &default_options,
                                &info, &err);
   if (!nir) {
      printf("\ttranslate=fail\terror=");
      one_line(err, stdout);
      printf("\n");
      ralloc_free(ctx);
      return;
   }
   nir_validate_shader(nir, "after air_to_nir");
   unsigned instrs = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block)
            instrs++;
      }
   }
   printf("\ttranslate=ok\tnir_instrs=%u", instrs);
   for (unsigned i = 0; i < info.num_notes; i++) {
      fputs(i ? ";" : "\tnotes=", stdout);
      one_line(info.notes[i], stdout);
   }
   printf("\n");
   ralloc_free(nir);
   ralloc_free(ctx);
}

#ifdef AIR_PANFROST_RUNTIME
static bool
dimensions(const char *text, unsigned output[3])
{
   for (unsigned axis = 0; axis < 3; axis++) {
      if (*text < '0' || *text > '9') return false;
      errno = 0;
      char *end;
      unsigned long value = strtoul(text, &end, 10);
      if (errno || !value || value > UINT32_MAX || (axis < 2 ? *end != ',' : *end != 0)) return false;
      output[axis] = value;
      text = axis < 2 ? end + 1 : end;
   }
   return true;
}

static int
gpu_command(int argc, char **argv)
{
   if (argc == 3 && !strcmp(argv[1], "--gpu-fault-watch")) {
      char boot_uuid[37];
      size_t boot_uuid_size = sizeof(boot_uuid);
      if (sysctlbyname("kern.bootsessionuuid", boot_uuid, &boot_uuid_size, NULL, 0))
         fprintf(stderr, "air2nir: boot UUID query failed: %s\n", strerror(errno));
      else
         fprintf(stderr, "air2nir: fault watcher started pid=%d boot=%s\n", getpid(), boot_uuid);
      struct memorystatus_memlimit_properties memlimits;
      if (memorystatus_control(MEMORYSTATUS_CMD_GET_MEMLIMIT_PROPERTIES, getpid(), 0,
                              &memlimits, sizeof(memlimits)))
         fprintf(stderr, "air2nir: memory limit query failed: %s\n", strerror(errno));
      else
         fprintf(stderr, "air2nir: effective memory limits active=%d MB inactive=%d MB\n",
                 memlimits.memlimit_active, memlimits.memlimit_inactive);
      mach_port_t service = MACH_PORT_NULL;
      while (!service) {
         service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("SC9832EPanfrost"));
         if (!service) sleep(1);
      }
      int64_t saved_sequence = 0;
      for (;;) {
         CFNumberRef sequence = IORegistryEntryCreateCFProperty(service, CFSTR("GPUFailedJobSequence"),
                                                                 kCFAllocatorDefault, 0);
         int64_t current_sequence = 0;
         if (sequence) {
            CFNumberGetValue(sequence, kCFNumberSInt64Type, &current_sequence);
            CFRelease(sequence);
         }
         if (current_sequence && current_sequence != saved_sequence) {
            CFMutableDictionaryRef properties = NULL;
            kern_return_t status = IORegistryEntryCreateCFProperties(service, &properties, kCFAllocatorDefault, 0);
            if (status != KERN_SUCCESS) {
               fprintf(stderr, "air2nir: reading GPU fault properties failed: 0x%x\n", status);
               IOObjectRelease(service);
               return 1;
            }
            if (CFDictionaryContainsKey(properties, CFSTR("GPUFaultSnapshot"))) {
               CFErrorRef error = NULL;
               CFDataRef data = CFPropertyListCreateData(kCFAllocatorDefault, properties,
                  kCFPropertyListBinaryFormat_v1_0, 0, &error);
               CFRelease(properties);
               if (!data) {
                  fprintf(stderr, "air2nir: fault snapshot serialization failed\n");
                  CFShow(error);
                  CFRelease(error);
                  IOObjectRelease(service);
                  return 1;
               }
               char *temporary;
               if (asprintf(&temporary, "%s.XXXXXX", argv[2]) < 0) {
                  fprintf(stderr, "air2nir: fault snapshot path allocation failed\n");
                  CFRelease(data);
                  IOObjectRelease(service);
                  return 1;
               }
               int fd = mkstemp(temporary);
               int failure = fd < 0 ? errno : 0;
               const UInt8 *bytes = CFDataGetBytePtr(data);
               CFIndex length = CFDataGetLength(data), offset = 0;
               while (!failure && offset < length) {
                  ssize_t written = write(fd, bytes + offset, length - offset);
                  if (written < 0 && errno == EINTR) continue;
                  if (written <= 0) failure = written < 0 ? errno : EIO;
                  else offset += written;
               }
               if (!failure && fsync(fd)) failure = errno;
               if (fd >= 0 && close(fd) && !failure) failure = errno;
               if (!failure && rename(temporary, argv[2])) failure = errno;
               if (failure) {
                  fprintf(stderr, "air2nir: saving fault snapshot to %s failed: %s\n", argv[2], strerror(failure));
                  if (fd >= 0 && unlink(temporary))
                     fprintf(stderr, "air2nir: removing incomplete fault snapshot failed: %s\n", strerror(errno));
               } else {
                  saved_sequence = current_sequence;
                  fprintf(stderr, "air2nir: saved GPU fault sequence=%lld bytes=%ld to %s\n",
                          (long long)saved_sequence, (long)length, argv[2]);
               }
               free(temporary);
               CFRelease(data);
               if (failure) { IOObjectRelease(service); return 1; }
            } else CFRelease(properties);
         }
         sleep(1);
      }
   }
   if (argc == 2 && !strcmp(argv[1], "--gpu-info")) {
      struct panfrost_connection connection = {0};
      kern_return_t status = panfrost_connection_open(&connection);
      if (status != KERN_SUCCESS) {
         syslog(LOG_ERR, "air2nir: GPU open failed: 0x%x", status);
         fprintf(stderr, "air2nir: GPU open failed: 0x%x\n", status);
         return 1;
      }
      const unsigned parameters[] = {0, 1, 2, 6, 7, 12};
      uint64_t values[6] = {0};
      for (unsigned i = 0; i < 6 && status == KERN_SUCCESS; i++)
         status = panfrost_connection_parameter(&connection, parameters[i], &values[i]);
      kern_return_t closed = panfrost_connection_close(&connection);
      if (status != KERN_SUCCESS || closed != KERN_SUCCESS) {
         syslog(LOG_ERR, "air2nir: GPU query/close failed: 0x%x / 0x%x", status, closed);
         fprintf(stderr, "air2nir: GPU query/close failed: 0x%x / 0x%x\n", status, closed);
         return 1;
      }
      printf("{\"product\":%llu,\"revision\":%llu,\"shader_mask\":%llu,\"address_spaces\":%llu,\"job_slots\":%llu,\"mmu_features\":%llu}\n",
          (unsigned long long)values[0], (unsigned long long)values[1], (unsigned long long)values[2],
          (unsigned long long)values[3], (unsigned long long)values[4], (unsigned long long)values[5]);
      syslog(LOG_NOTICE, "air2nir: GPU product=0x%llx revision=0x%llx shaders=0x%llx AS=0x%llx slots=0x%llx mmu=0x%llx",
          (unsigned long long)values[0], (unsigned long long)values[1], (unsigned long long)values[2],
          (unsigned long long)values[3], (unsigned long long)values[4], (unsigned long long)values[5]);
      return 0;
   }
   unsigned groups[3], threads[3];
   if (argc < 6 || argc > 22 || strcmp(argv[1], "--gpu-execute") ||
       !dimensions(argv[4], groups) || !dimensions(argv[5], threads)) {
      fprintf(stderr, "usage: air2nir --gpu-info\n"
          "       air2nir --gpu-fault-watch SNAPSHOT_PLIST\n"
          "       air2nir --gpu-execute FILE FUNCTION GROUPS_X,Y,Z THREADS_X,Y,Z [BUFFER_FILE ...]\n");
      return 2;
   }
   if (getenv("RWA_SOFTWARE")) {
      fprintf(stderr, "air2nir: GPU execution requires RWA_SOFTWARE to be unset\n");
      return 2;
   }
   void *context = ralloc_context(NULL);
   struct module_ref *modules;
   unsigned count = modules_of(context, argv[2], argv[3], &modules);
   if (count != 1) {
      fprintf(stderr, "air2nir: expected exactly one matching kernel\n");
      ralloc_free(context);
      return 1;
   }
   char error[512] = {0};
   struct rwa_device *device = rwa_device_open(error, sizeof(error));
   if (!device) {
      fprintf(stderr, "air2nir: %s\n", error);
      ralloc_free(context);
      return 1;
   }
   struct rwa_compute_info info = {0};
   struct rwa_compute *compute = rwa_compute_create(device, modules[0].bitcode, modules[0].size,
       argv[3], &info, error, sizeof(error));
   struct rwa_buffer *buffers[16] = {0};
   int result = 1;
   unsigned supplied = argc - 6;
   if (!compute) goto out;
   if (info.textures || info.samplers || info.argbuf_mask || info.buffers > supplied) {
      snprintf(error, sizeof(error), "kernel requires unsupported resources or missing buffer files");
      goto out;
   }
   for (unsigned i = 0; i < supplied; i++) {
      size_t size;
      void *data = map_file(argv[6 + i], &size);
      if (!data) { snprintf(error, sizeof(error), "cannot read buffer slot %u", i); goto out; }
      buffers[i] = rwa_buffer_create(device, size, error, sizeof(error));
      if (!buffers[i]) { munmap(data, size); goto out; }
      void *mapped = rwa_buffer_map(buffers[i]);
      if (mapped) memcpy(mapped, data, size);
      if (munmap(data, size)) { snprintf(error, sizeof(error), "buffer input unmap failed"); goto out; }
      if (!mapped) { snprintf(error, sizeof(error), "GPU buffer mapping failed"); goto out; }
   }
   struct rwa_bindings bindings = {.buffers = buffers, .buffer_count = supplied};
   if (rwa_dispatch(compute, &bindings, groups, threads, error, sizeof(error)) ||
       rwa_finish(device, error, sizeof(error))) goto out;
   for (unsigned i = 0; i < supplied; i++) {
      const uint8_t *data = rwa_buffer_map(buffers[i]);
      if (!data) { snprintf(error, sizeof(error), "GPU result mapping failed"); goto out; }
      printf("buffer=%u bytes=%zu data=", i, rwa_buffer_size(buffers[i]));
      for (size_t byte = 0; byte < rwa_buffer_size(buffers[i]); byte++) printf("%02x", data[byte]);
      putchar('\n');
   }
   result = 0;
out:
   if (result) fprintf(stderr, "air2nir: %s\n", error);
   if (compute) rwa_compute_destroy(compute);
   for (unsigned i = 0; i < supplied; i++)
      if (buffers[i]) rwa_buffer_destroy(buffers[i]);
   rwa_device_close(device);
   ralloc_free(context);
   return result;
}
#endif

int
main(int argc, char **argv)
{
#ifdef AIR_PANFROST_RUNTIME
   if (argc > 1 && (!strcmp(argv[1], "--gpu-info") || !strcmp(argv[1], "--gpu-execute") ||
                    !strcmp(argv[1], "--gpu-fault-watch")))
      return gpu_command(argc, argv);
#endif
   enum { TRANSLATE, LL, LIST, REPORT, EVAL, INTERFACE } mode = TRANSLATE;
   int i = 1;
   while (i < argc && !strcmp(argv[i], "--library"))
      library_wrapper = true, i++;
   if (i < argc && !strcmp(argv[i], "--ll"))
      mode = LL, i++;
   else if (i < argc && !strcmp(argv[i], "--list"))
      mode = LIST, i++;
   else if (i < argc && !strcmp(argv[i], "--report"))
      mode = REPORT, i++;
   else if (i < argc && !strcmp(argv[i], "--eval"))
      mode = EVAL, i++;
   else if (i < argc && !strcmp(argv[i], "--interface"))
      mode = INTERFACE, i++;
   if (i >= argc) {
      fprintf(stderr,
              "usage: air2nir [--library] "
              "[--ll | --list | --report | --eval | --interface] "
              "FILE [FUNCTION]\n");
      return 2;
   }

   glsl_type_singleton_init_or_ref();
   void *ctx = ralloc_context(NULL);
   int status = 0;

   if (mode == REPORT) {
#ifdef AIR_PANFROST_RUNTIME
      fprintf(stderr, "air2nir: --report is available in the host build\n");
      ralloc_free(ctx);
      glsl_type_singleton_decref();
      return 2;
#else
      setvbuf(stdout, NULL, _IOLBF, 0);
      for (; i < argc; i++) {
         struct module_ref *mods;
         unsigned n = modules_of(ctx, argv[i], NULL, &mods);
         for (unsigned k = 0; k < n; k++) {
            fflush(stdout);
            pid_t pid = fork();
            if (pid == 0) {
               alarm(60);
               report_one(&mods[k]);
               fflush(stdout);
               _exit(0);
            }
            int ws;
            waitpid(pid, &ws, 0);
            if (!WIFEXITED(ws) || WEXITSTATUS(ws) != 0)
               printf("module=%s\tcrash=%s %d\n", mods[k].name,
                      WIFSIGNALED(ws) ? "signal" : "exit",
                      WIFSIGNALED(ws) ? WTERMSIG(ws) : WEXITSTATUS(ws));
         }
      }
      ralloc_free(ctx);
      glsl_type_singleton_decref();
      return 0;
#endif
   }

   struct module_ref *mods;
   unsigned n = modules_of(ctx, argv[i], i + 1 < argc ? argv[i + 1] : NULL, &mods);
   if (n == 0)
      return 1;

   for (unsigned k = 0; k < n; k++) {
      const char *err = NULL;
      if (mode == EVAL) {
         status |= eval_module(&mods[k]);
         continue;
      }
      if (mode == INTERFACE) {
         status |= interface_module(&mods[k]);
         continue;
      }
      if (mode == LIST) {
         printf("%-60s %-12s %zu\n", mods[k].name,
                air_metallib_type_name(mods[k].container_type), mods[k].size);
         continue;
      }
      if (mode == LL) {
         struct air_module *m = air_module_read(ctx, mods[k].bitcode, mods[k].size, &err);
         if (!m) {
            fprintf(stderr, "air2nir: %s: %s\n", mods[k].name, err);
            status = 1;
            continue;
         }
         air_module_print(m, stdout);
         continue;
      }
      struct air_constant_value *fc;
      unsigned num_fc = air_module_function_constants(ctx, mods[k].bitcode, mods[k].size, &fc);
      struct air_to_nir_options options = { .constants = fc, .num_constants = num_fc,
                                        .library_wrapper = library_wrapper };
      struct air_shader_info info;
      nir_shader *nir = air_to_nir(ctx, mods[k].bitcode, mods[k].size, NULL, &options,
                                   &default_options, &info, &err);
      if (!nir) {
         fprintf(stderr, "air2nir: %s: %s\n", mods[k].name, err);
         status = 1;
         continue;
      }
      nir_print_shader(nir, stdout);
   }

   ralloc_free(ctx);
   glsl_type_singleton_decref();
   return status;
}
