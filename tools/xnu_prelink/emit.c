// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "prelink.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

typedef struct { Buffer data; Macho image; Json *entry, *link; } LocalModule;
typedef struct { const char *parent, *component; } SegmentPair;
static const SegmentPair pairs[] = {
    {"__PRELINK_TEXT", "__TEXT"}, {"__PLK_TEXT_EXEC", "__TEXT_EXEC"},
    {"__PLK_DATA_CONST", "__DATA_CONST"}, {"__PRELINK_DATA", "__DATA"}
};

static void merge_object(Json *destination, Json *source)
{
    yyjson_mut_obj_iter iterator;
    yyjson_mut_obj_iter_init(source, &iterator);
    Json *key;
    while ((key = yyjson_mut_obj_iter_next(&iterator))) put(destination, text(key), json_copy(yyjson_mut_obj_iter_get_val(key)));
}

static void check_marker(Plan *plan, const char *name)
{
    uint64_t address = symbol_address(&plan->base_kernel_symbols, name);
    if (read32(&plan->base_kernel_data, mapped_offset(&plan->base_kernel, address, 4)) != 1) fail("unsupported base_kernel ABI marker: %s", name);
}

static Json *early_initializer_addresses(Plan *plan)
{
    Json *initializers = get(plan->options, "early_security_initializers"), *report = json_object();
    if (count(initializers)) check_marker(plan, "_kernel_prelink_security_init_version");
    yyjson_mut_obj_iter iterator;
    yyjson_mut_obj_iter_init(initializers, &iterator);
    Json *key;
    while ((key = yyjson_mut_obj_iter_next(&iterator))) {
        Module *module = module_named(plan, text(key));
        uint64_t address = number(yyjson_mut_obj_iter_get_val(key));
        bool arm32 = !plan->base_kernel.is64;
        if (!emitted_module(module) || !truth(get(module->entry, "AppleSecurityExtension")) ||
            (arm32 ? !(address & 1) : address % 4))
            fail("early initializer requires a selected security extension");
        uint64_t code = arm32 ? address & ~UINT64_C(1) : address;
        bool valid = false;
        for (size_t index = 0; index < module->image.segment_count; index++) {
            Segment *segment = &module->image.segments[index];
            if (!strcmp(segment->name, arm32 ? "__TEXT" : "__TEXT_EXEC") &&
                segment->protection == 5 && !(segment->maximum_protection & 2) &&
                contains(segment, code, arm32 ? 2 : 4, true)) valid = true;
        }
        if (!valid) fail("early security initializer is outside kernelcache module code");
        uint64_t destination = shifted(address, plan->slide);
        if (arm32 && destination > UINT32_MAX) fail("ARM32 early initializer address overflow");
        put(report, text(key), json_uint(destination));
    }
    return report;
}

static void append_segment(Plan *plan, Buffer *output, Macho *mappings, const char *name,
                           uint64_t address, const Buffer *data, uint64_t size, uint32_t protection)
{
    if (address % 4096 || size % 4096 || data->size > size || size > UINT64_MAX - address || size > SIZE_MAX)
        fail("invalid coalesced segment alignment or extent: %s", name);
    const Macho *images[] = {&plan->base_kernel, mappings};
    for (size_t image = 0; image < 2; image++)
        for (size_t index = 0; index < images[image]->segment_count; index++) {
            Segment *segment = &images[image]->segments[index];
            if (segment->size && address < segment->address + segment->size && segment->address < address + size)
                fail("coalesced segment collides with existing mapping: %s", name);
        }
    Segment *placeholder = segment_named(&plan->base_kernel, name);
    if (placeholder->size || placeholder->section_count != 1) fail("expected an empty base_kernel segment and section: %s", name);
    uint64_t file_offset = aligned(output->size, 4096);
    if (file_offset > UINT32_MAX || size > SIZE_MAX - file_offset) fail("coalesced segment file extent overflow");
    buffer_size(output, (size_t)(file_offset + size));
    if (data->size) memcpy(output->data + file_offset, data->data, data->size);
    size_t command = placeholder->command_offset, section = placeholder->sections[0].command_offset;
    if (plan->base_kernel.is64) {
        write64(output, command + 24, address);
        write64(output, command + 32, size);
        write64(output, command + 40, file_offset);
        write64(output, command + 48, size);
        write32(output, command + 56, protection);
        write32(output, command + 60, protection);
        write64(output, section + 32, address);
        write64(output, section + 40, size);
        write32(output, section + 48, (uint32_t)file_offset);
    } else {
        if (address > UINT32_MAX || size > UINT32_MAX || size > (UINT64_C(1) << 32) - address ||
            file_offset + size > UINT32_MAX) fail("ARM32 coalesced segment extent overflow");
        write32(output, command + 24, (uint32_t)address);
        write32(output, command + 28, (uint32_t)size);
        write32(output, command + 32, (uint32_t)file_offset);
        write32(output, command + 36, (uint32_t)size);
        write32(output, command + 40, protection);
        write32(output, command + 44, protection);
        write32(output, section + 32, (uint32_t)address);
        write32(output, section + 36, (uint32_t)size);
        write32(output, section + 40, (uint32_t)file_offset);
    }
    Segment *segment = &mappings->segments[mappings->segment_count++];
    strcpy(segment->name, name);
    segment->address = address;
    segment->size = size;
    segment->file_offset = file_offset;
    segment->file_size = size;
    segment->protection = protection;
    segment->maximum_protection = protection;
}

static void add_range(Json *occupied, uint64_t begin, uint64_t size)
{
    if (size > UINT64_MAX - begin) fail("occupied range overflow");
    for (size_t index = 0; index < count(occupied); index++) {
        Json *range = item(occupied, index);
        if (begin < number(item(range, 1)) && number(item(range, 0)) < begin + size)
            fail("local component segment overlaps another component");
    }
    Json *range = json_array();
    push(range, json_uint(begin));
    push(range, json_uint(begin + size));
    push(occupied, range);
}

static LocalModule *load_locals(Plan *plan, Json *paths, size_t *length, const char *format)
{
    *length = count(paths);
    if (*length && strcmp(format, "4903")) fail("local components require the 4903 prelink format");
    LocalModule *modules = allocate(*length * sizeof(LocalModule));
    char *uuid = macho_uuid(&plan->base_kernel);
    Json *occupied = occupied_ranges(plan), *reports = json_object();
    for (size_t index = 0; index < *length; index++) {
        const char *path = text(item(paths, index));
        Json *manifest = json_read(path, false);
        if (strcmp(text(required(manifest, "base_kernel_uuid")), uuid) || signed_number(required(manifest, "slide")) != plan->slide)
            fail("local kext was linked against a different base_kernel kernel");
        LocalModule *module = &modules[index];
        module->entry = json_copy(required(manifest, "info"));
        module->link = json_copy(required(manifest, "link"));
        const char *identifier = text(required(module->entry, "CFBundleIdentifier"));
        for (size_t module_index = 0; module_index < plan->module_count; module_index++)
            if (!strcmp(plan->modules[module_index].identifier, identifier)) fail("duplicate local kext identifier: %s", identifier);
        for (size_t previous = 0; previous < index; previous++)
            if (!strcmp(text(required(modules[previous].entry, "CFBundleIdentifier")), identifier)) fail("duplicate local kext identifier");
        yyjson_mut_obj_iter dependencies;
        yyjson_mut_obj_iter_init(get(module->entry, "OSBundleLibraries"), &dependencies);
        Json *dependency;
        while ((dependency = yyjson_mut_obj_iter_next(&dependencies))) {
            Module *provider = module_named(plan, text(dependency));
            if (!provider->selected || provider->codeless) fail("local kext dependency was not selected: %s", text(dependency));
        }
        char *directory = path_parent(path), *image_path = path_join(directory, text(required(manifest, "image")));
        module->data = read_file(image_path);
        free(directory);
        free(image_path);
        module->image = macho_parse(&module->data, 0);
        if (!module->image.is64) fail("ARMv7k local kext emission is not implemented");
        if (module->image.kind != 11) fail("local component is not MH_KEXT_BUNDLE");
        Module local = {.identifier = identifier, .image = module->image};
        Module *one[] = {&local};
        put(reports, identifier, instruction_inventory(&module->data, &module->image, one, 1, NULL));
        for (size_t part = 0; part < module->image.segment_count; part++) {
            Segment *segment = &module->image.segments[part];
            if (!segment->size || !strcmp(segment->name, "__LINKEDIT")) continue;
            size_t enclosing = 0;
            for (size_t pair = 0; pair < sizeof(pairs) / sizeof(*pairs); pair++) {
                if (strcmp(pairs[pair].component, segment->name)) continue;
                Segment parent = *segment_named(&plan->kernelcache, pairs[pair].parent);
                parent.address = shifted(parent.address, plan->slide);
                if (contains(&parent, segment->address, segment->size, false) && parent.protection == segment->protection) enclosing++;
            }
            if (enclosing != 1 || segment->address % 4096) fail("local segment is outside its matching coalesced mapping");
            add_range(occupied, segment->address, segment->size);
        }
        Segment *text_segment = segment_named(&module->image, "__TEXT");
        uint64_t kmod = number(required(module->link, "kmod_info"));
        size_t at = mapped_offset(&module->image, kmod, 196);
        if (read64(&module->data, at + 156) != text_segment->address) fail("local kmod address disagrees with its header");
        for (size_t command = 0; command < module->image.command_count; command++) {
            Command *record = &module->image.commands[command];
            if (record->type == 2 || record->type == 0xb || record->type == 0x1e) {
                size_t bytes = record->type == 2 ? 16 : record->type == 0xb ? 72 : 8;
                if (record->size != bytes + 8) fail("invalid local relocation or symbol command");
                memset(module->data.data + record->offset + 8, 0, bytes);
            } else if (record->type == 0x19 && !memcmp(module->data.data + record->offset + 8, "__LINKEDIT", 10)) {
                memset(module->data.data + record->offset + 24, 0, 32);
            }
        }
        put(module->entry, "_PrelinkExecutableLoadAddr", json_uint(text_segment->address));
        put(module->entry, "_PrelinkExecutableSourceAddr", json_uint(text_segment->address));
        put(module->entry, "_PrelinkExecutableSize", json_uint(text_segment->file_size));
        put(module->entry, "_PrelinkKmodInfo", json_uint(kmod));
    }
    free(uuid);
    put(plan->report, "local_instruction_inventory", reports);
    return modules;
}

static int u32_order(const void *left, const void *right)
{
    uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
    return (a > b) - (a < b);
}

static int u64_order(const void *left, const void *right)
{
    uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return (a > b) - (a < b);
}

Buffer emit_image(Plan *plan, Json *local_manifests, const char *format)
{
    if (!plan->base_kernel.is64) {
        if (strcmp(format, "armv7k")) fail("ARMv7k requires the armv7k prelink format");
        if (count(get(plan->options, "inline_data"))) fail("ARMv7k does not support ARM64 instruction metadata");
        Json *initializers_report = early_initializer_addresses(plan);
        put(plan->report, "early_security_initializers", initializers_report);
        Segment *source = segment_named(&plan->kernelcache, "__PRELINK_TEXT");
        Buffer blob = {0}, output = {0};
        if (source->size > SIZE_MAX) fail("ARM32 prelink segment is too large");
        buffer_size(&blob, (size_t)source->size);
        Json *selected = json_array(), *entrypoints = json_object();
        for (size_t index = 0; index < plan->module_count; index++) {
            Module *module = &plan->modules[index];
            if (!module->selected) continue;
            Json *entry = json_copy(module->entry);
            if (module->resource) {
                entry = json_object();
                const char *keys[] = {"CFBundleIdentifier", "CFBundleExecutable", "CFBundleVersion", "OSBundleCompatibleVersion", "OSBundleRequired"};
                for (size_t key = 0; key < sizeof(keys) / sizeof(*keys); key++) {
                    Json *value = get(module->entry, keys[key]);
                    if (!value && key != 4) fail("ARM32 base_kernel resource lacks %s", keys[key]);
                    if (value) put(entry, keys[key], json_copy(value));
                }
                put(entry, "OSKernelResource", json_bool(true));
            } else if (module->executable) {
                uint64_t address = number(required(entry, "_PrelinkExecutableLoadAddr"));
                uint64_t size = number(required(entry, "_PrelinkExecutableSize"));
                if (!contains(source, address, size, true)) fail("ARM32 component exceeds prelink mapping");
                uint64_t destination = shifted(address, plan->slide);
                if (destination > UINT32_MAX || size > (UINT64_C(1) << 32) - destination)
                    fail("ARM32 component address overflow");
                Json *source_address = get(entry, "_PrelinkExecutableSourceAddr");
                if (source_address && number(source_address) != address)
                    fail("ARM32 source and load addresses differ");
                size_t old_header = mapped_offset(&plan->kernelcache, address, size);
                if (size < 28 || read32(&plan->kernelcache_data, old_header + 20) > size - 28)
                    fail("ARM32 component load commands exceed its extent");
                size_t new_header = (size_t)(address - source->address);
                memcpy(blob.data + new_header, plan->kernelcache_data.data + old_header, (size_t)size);
                for (size_t part = 0; part < module->image.segment_count; part++) {
                    Segment *segment = &module->image.segments[part];
                    if (!contains(source, segment->address, segment->size, true) ||
                        segment->address < address || segment->address - address > size ||
                        segment->size > size - (segment->address - address) ||
                        segment->file_offset != segment->address - address || segment->file_size != segment->size)
                        fail("ARM32 component is not a contiguous loaded image: %s", module->identifier);
                    uint64_t rebased = shifted(segment->address, plan->slide);
                    if (rebased > UINT32_MAX || segment->size > (UINT64_C(1) << 32) - rebased)
                        fail("ARM32 embedded segment address overflow");
                    write32(&blob, new_header + segment->command_offset - old_header + 24, (uint32_t)rebased);
                    for (size_t section = 0; section < segment->section_count; section++) {
                        Section *record = &segment->sections[section];
                        if (!record->address) continue;
                        uint64_t relocated = shifted(record->address, plan->slide);
                        if (relocated > UINT32_MAX || record->size > (UINT64_C(1) << 32) - relocated)
                            fail("ARM32 embedded section address overflow");
                        write32(&blob, new_header + record->command_offset - old_header + 32, (uint32_t)relocated);
                    }
                }
                for (size_t command = 0; command < module->image.command_count; command++) {
                    Command *table = &module->image.commands[command];
                    if (table->type == 2)
                        fail("ARM32 component symbol table rebasing is not implemented");
                    if (table->type != 0xb) continue;
                    uint32_t offset = read32(&plan->kernelcache_data, table->offset + 72);
                    uint32_t entries = read32(&plan->kernelcache_data, table->offset + 76);
                    if (offset > size || (uint64_t)entries * 8 > size - offset)
                        fail("ARM32 relocation table exceeds its component");
                    uint32_t retained = 0;
                    for (uint32_t relocation = 0; relocation < entries; relocation++) {
                        size_t record = old_header + offset + (size_t)relocation * 8;
                        // OSKext slides every retained record, including R_ABS constants.
                        if (!(read32(&plan->kernelcache_data, record + 4) & 0x00ffffff)) continue;
                        memcpy(blob.data + new_header + offset + (size_t)retained * 8,
                               plan->kernelcache_data.data + record, 8);
                        retained++;
                    }
                    write32(&blob, new_header + table->offset - old_header + 76, retained);
                }
                uint64_t kmod = number(required(entry, "_PrelinkKmodInfo"));
                if (kmod < address || kmod - address > size || 168 > size - (kmod - address))
                    fail("ARM32 kmod info exceeds its component");
                size_t kernelcache_kmod = mapped_offset(&plan->kernelcache, kmod, 168);
                uint32_t start = read32(&plan->kernelcache_data, kernelcache_kmod + 160);
                uint32_t stop = read32(&plan->kernelcache_data, kernelcache_kmod + 164);
                uint32_t loaded = read32(&plan->kernelcache_data, kernelcache_kmod + 148);
                if (loaded && loaded != address) fail("ARM32 kmod address disagrees with component header");
                if (loaded) write32(&blob, (size_t)(kmod - source->address) + 148, (uint32_t)destination);
                Json *points = json_object();
                put(points, "kmod_info_va", json_uint(shifted(kmod, plan->slide)));
                put(points, "start_va", json_uint(start ? shifted(start, plan->slide) : 0));
                put(points, "stop_va", json_uint(stop ? shifted(stop, plan->slide) : 0));
                put(entrypoints, module->identifier, points);
                put(entry, "_PrelinkExecutableLoadAddr", json_uint(destination));
                put(entry, "_PrelinkExecutableSourceAddr", json_uint(destination));
                put(entry, "_PrelinkKmodInfo", json_uint(shifted(kmod, plan->slide)));
            } else if (module->interface && get(entry, "_PrelinkExecutableSize") && number(required(entry, "_PrelinkExecutableSize"))) {
                uint64_t address = number(required(entry, "_PrelinkExecutableLoadAddr"));
                uint64_t size = number(required(entry, "_PrelinkExecutableSize"));
                uint64_t destination = shifted(address, plan->slide);
                Json *source_address = get(entry, "_PrelinkExecutableSourceAddr");
                if (!contains(source, address, size, true) || destination > UINT32_MAX ||
                    size > (UINT64_C(1) << 32) - destination ||
                    (source_address && number(source_address) != address) ||
                    number(required(entry, "_PrelinkKmodInfo")))
                    fail("invalid ARM32 kernel interface extent");
                size_t at = mapped_offset(&plan->kernelcache, address, size);
                if (size < 28 || read32(&plan->kernelcache_data, at + 20) > size - 28)
                    fail("ARM32 interface load commands exceed its extent");
                Macho interface = macho_parse(&plan->kernelcache_data, at);
                if (interface.is64 || interface.kind != 11) fail("invalid ARM32 kernel interface header");
                for (size_t part = 0; part < interface.segment_count; part++)
                    if (interface.segments[part].address || interface.segments[part].section_count)
                        fail("ARM32 kernel interface contains mapped sections");
                for (size_t command = 0; command < interface.command_count; command++) {
                    Command *table = &interface.commands[command];
                    if (table->type != 2) continue;
                    if (table->size != 24) fail("invalid ARM32 interface symbol table");
                    uint32_t offset = read32(&plan->kernelcache_data, table->offset + 8);
                    uint32_t symbols = read32(&plan->kernelcache_data, table->offset + 12);
                    uint32_t strings = read32(&plan->kernelcache_data, table->offset + 16);
                    uint32_t string_size = read32(&plan->kernelcache_data, table->offset + 20);
                    if (offset > size || (uint64_t)symbols * 12 > size - offset ||
                        strings > size || string_size > size - strings)
                        fail("ARM32 interface symbol table exceeds component");
                    for (uint32_t symbol = 0; symbol < symbols; symbol++) {
                        size_t value = at + offset + (size_t)symbol * 12;
                        uint8_t type = plan->kernelcache_data.data[value + 4];
                        uint32_t name = read32(&plan->kernelcache_data, value);
                        uint32_t target = read32(&plan->kernelcache_data, value + 8);
                        if (name >= string_size || !memchr(plan->kernelcache_data.data + at + strings + name, 0, string_size - name))
                            fail("unterminated ARM32 interface symbol name");
                        // N_INDR stores a string-table index rather than a kernel address.
                        if (type == 11 && target < string_size &&
                            memchr(plan->kernelcache_data.data + at + strings + target, 0, string_size - target)) continue;
                        if (type != 1 || target)
                            fail("ARM32 interface contains resolved symbol values");
                    }
                }
                macho_free(&interface);
                memcpy(blob.data + address - source->address, plan->kernelcache_data.data + at, (size_t)size);
                put(entry, "_PrelinkExecutableLoadAddr", json_uint(destination));
                put(entry, "_PrelinkExecutableSourceAddr", json_uint(destination));
            }
            if (get(entry, "_KernelPrelinkEarlySecurityInit")) fail("initializer supplied by input metadata");
            Json *initializer = get(initializers_report, module->identifier);
            if (initializer) put(entry, "_KernelPrelinkEarlySecurityInit", json_copy(initializer));
            push(selected, entry);
        }
        for (size_t index = 0; index < plan->binding_count; index++) {
            Binding *binding = &plan->bindings[index];
            if (binding->replacement > UINT32_MAX || !contains(source, binding->site, 4, true))
                fail("invalid ARM32 output pointer binding");
            write32(&blob, (size_t)(binding->site - source->address), (uint32_t)binding->replacement);
        }
        Json *occupied = occupied_ranges(plan), *local_identifiers = json_array();
        char *uuid = macho_uuid(&plan->base_kernel);
        Segment parent = *source;
        parent.address = shifted(parent.address, plan->slide);
        for (size_t index = 0; index < count(local_manifests); index++) {
            const char *path = text(item(local_manifests, index));
            Json *manifest = json_read(path, false), *entry = json_copy(required(manifest, "info"));
            Json *link = required(manifest, "link");
            if (strcmp(text(required(manifest, "base_kernel_uuid")), uuid) ||
                signed_number(required(manifest, "slide")) != plan->slide ||
                strcmp(text(required(link, "arch")), "armv7k")) fail("ARM32 local kext was linked against a different kernel");
            const char *identifier = text(required(entry, "CFBundleIdentifier"));
            for (size_t part = 0; part < count(selected); part++)
                if (!strcmp(identifier, text(required(item(selected, part), "CFBundleIdentifier")))) fail("duplicate ARM32 kext: %s", identifier);
            yyjson_mut_obj_iter dependencies;
            yyjson_mut_obj_iter_init(get(entry, "OSBundleLibraries"), &dependencies);
            Json *dependency;
            while ((dependency = yyjson_mut_obj_iter_next(&dependencies)))
                if (!module_named(plan, text(dependency))->selected) fail("ARM32 local dependency is not selected");
            char *directory = path_parent(path), *image_path = path_join(directory, text(required(manifest, "image")));
            Buffer data = read_file(image_path);
            free(directory); free(image_path);
            Macho image = macho_parse(&data, 0);
            if (image.is64 || image.kind != 11 || data.size != number(required(link, "bytes")))
                fail("invalid ARM32 local kext image");
            Segment *text_segment = segment_named(&image, "__TEXT");
            uint64_t address = text_segment->address;
            if (!image.segment_count || &image.segments[0] != text_segment || !address)
                fail("ARM32 local relocation base is not the first text segment");
            if (!contains(&parent, address, data.size, true)) fail("ARM32 local kext exceeds prelink mapping");
            add_range(occupied, address, data.size);
            uint64_t kmod = number(required(link, "kmod_info"));
            size_t at = mapped_offset(&image, kmod, 168);
            if (read32(&data, at + 148) != address || read32(&data, at + 152) != data.size)
                fail("ARM32 local kmod extent mismatch");
            for (size_t part = 0; part < image.segment_count; part++) {
                Segment *segment = &image.segments[part];
                if (segment->address < address || segment->address - address != segment->file_offset ||
                    segment->size > data.size || segment->file_offset > data.size - segment->size ||
                    segment->file_size != segment->size) fail("ARM32 local kext is not contiguous");
            }
            size_t relocation_tables = 0;
            for (size_t command = 0; command < image.command_count; command++) {
                Command *table = &image.commands[command];
                if (table->type == 2) {
                    if (table->size != 24) fail("invalid ARM32 local symbol command");
                    memset(data.data + table->offset + 8, 0, 16);
                }
                if (table->type != 0xb) continue;
                if (++relocation_tables != 1 || table->size != 80 || read32(&data, table->offset + 68)) fail("invalid ARM32 local relocation command");
                uint32_t offset = read32(&data, table->offset + 72), entries = read32(&data, table->offset + 76);
                bounds(&data, offset, (uint64_t)entries * 8);
                Segment *linkedit = segment_named(&image, "__LINKEDIT");
                if (offset < linkedit->file_offset || offset - linkedit->file_offset > linkedit->file_size ||
                    (uint64_t)entries * 8 > linkedit->file_size - (offset - linkedit->file_offset))
                    fail("ARM32 local relocations exceed linkedit");
                uint32_t retained = 0;
                uint32_t *sites = allocate((size_t)entries * sizeof(uint32_t));
                for (uint32_t record = 0; record < entries; record++) {
                    size_t relocation = offset + (size_t)record * 8;
                    uint32_t flags = read32(&data, relocation + 4), site = read32(&data, relocation);
                    if (!(flags & 0x00ffffff)) continue;
                    if ((flags & 0xff000000) != 0x04000000 || site % 4 ||
                        site > data.size || 4 > data.size - site || site >= linkedit->file_offset)
                        fail("unsupported ARM32 local relocation");
                    uint32_t target = read32(&data, site);
                    if (!image_contains(&plan->base_kernel, target & ~UINT32_C(1)) && !contains(&parent, target & ~UINT32_C(1), 1, false))
                        fail("ARM32 local relocation target is outside kernel mappings");
                    memmove(data.data + offset + (size_t)retained * 8, data.data + relocation, 8);
                    sites[retained] = site;
                    retained++;
                }
                qsort(sites, retained, sizeof(uint32_t), u32_order);
                for (uint32_t record = 1; record < retained; record++)
                    if (sites[record - 1] == sites[record]) fail("duplicate ARM32 local relocation site");
                free(sites);
                write32(&data, table->offset + 76, retained);
            }
            if (relocation_tables != 1) fail("missing ARM32 local relocation table");
            memcpy(blob.data + address - parent.address, data.data, data.size);
            put(entry, "_PrelinkExecutableLoadAddr", json_uint(address));
            put(entry, "_PrelinkExecutableSourceAddr", json_uint(address));
            put(entry, "_PrelinkExecutableSize", json_uint(data.size));
            put(entry, "_PrelinkKmodInfo", json_uint(kmod));
            push(selected, entry); push(local_identifiers, json_string(identifier));
            macho_free(&image); buffer_free(&data);
        }
        free(uuid);
        put(plan->report, "local_components", local_identifiers);
        buffer_append(&output, plan->base_kernel_data.data, plan->base_kernel_data.size);
        Macho mappings = {.buffer = &output, .segments = allocate(2 * sizeof(Segment))};
        uint64_t prelink_address = shifted(source->address, plan->slide);
        append_segment(plan, &output, &mappings, "__PRELINK_TEXT", prelink_address, &blob, source->size, source->protection);
        buffer_free(&blob);
        Json *metadata = json_object();
        put(metadata, "_PrelinkInfoDictionary", selected);
        uint8_t kcid[16];
        if (getentropy(kcid, sizeof(kcid))) fail("kernel collection UUID generation failed");
        kcid[6] = (kcid[6] & 15) | 0x40;
        kcid[8] = (kcid[8] & 63) | 0x80;
        put(metadata, "_PrelinkKCID", binary_json(kcid, sizeof(kcid)));
        Buffer xml = plist_write(metadata);
        uint64_t info_address = prelink_address + source->size;
        for (size_t index = 0; index < plan->base_kernel.segment_count; index++) {
            Segment *segment = &plan->base_kernel.segments[index];
            if (segment->address + segment->size > info_address) info_address = segment->address + segment->size;
        }
        append_segment(plan, &output, &mappings, "__PRELINK_INFO", aligned(info_address, 4096), &xml, aligned(xml.size, 4096), 3);
        buffer_free(&xml);
        Macho checked = macho_parse(&output, 0);
        put(plan->report, "coalesced_segments", json_copy(required(macho_json(&checked), "segments")));
        put(plan->report, "module_entrypoints", entrypoints);
        put(plan->report, "candidate_bytes", json_uint(output.size));
        put(plan->report, "format", json_string(format));
        put(plan->report, "runtime_qualified", json_bool(false));
        macho_free(&checked);
        free(mappings.segments);
        return output;
    }
    bool current = !strcmp(format, "current");
    if (!current && strcmp(format, "4903")) fail("unsupported prelink format: %s", format);
    if (current) check_marker(plan, "_kalloc_sparse_prelink_index_version");
    Module **modules = allocate(plan->module_count * sizeof(Module *));
    size_t module_count = 0;
    for (size_t index = 0; index < plan->module_count; index++) if (emitted_module(&plan->modules[index])) modules[module_count++] = &plan->modules[index];
    merge_object(plan->report, instruction_inventory(&plan->kernelcache_data, &plan->kernelcache, modules, module_count, get(plan->options, "inline_data")));
    size_t local_count;
    LocalModule *locals = load_locals(plan, local_manifests, &local_count, format);
    Json *initializers_report = early_initializer_addresses(plan);
    put(plan->report, "early_security_initializers", initializers_report);
    Buffer output = {0};
    buffer_append(&output, plan->base_kernel_data.data, plan->base_kernel_data.size);
    Macho mappings = {.buffer = &output, .segments = allocate(5 * sizeof(Segment))};
    for (size_t pair = 0; pair < sizeof(pairs) / sizeof(*pairs); pair++) {
        Segment *source = segment_named(&plan->kernelcache, pairs[pair].parent);
        Buffer blob = {0};
        if (source->size > SIZE_MAX) fail("coalesced source is too large");
        buffer_size(&blob, (size_t)source->size);
        if (!current && !strcmp(source->name, "__PRELINK_TEXT")) {
            size_t at = mapped_offset(&plan->kernelcache, source->address, source->file_size);
            memcpy(blob.data, plan->kernelcache_data.data + at, (size_t)source->file_size);
        } else {
            for (size_t index = 0; index < module_count; index++) {
                Macho *image = &modules[index]->image;
                for (size_t part = 0; part < image->segment_count; part++) {
                    Segment *segment = &image->segments[part];
                    if (strcmp(segment->name, pairs[pair].component) || !segment->file_size) continue;
                    if (!contains(source, segment->address, segment->size, false)) fail("component is outside kernelcache coalesced range");
                    size_t at = mapped_offset(&plan->kernelcache, segment->address, segment->file_size);
                    memcpy(blob.data + segment->address - source->address, plan->kernelcache_data.data + at, (size_t)segment->file_size);
                }
            }
            if (!strcmp(source->name, "__PRELINK_TEXT")) {
                for (size_t index = 0; index < plan->module_count; index++) {
                    Module *module = &plan->modules[index];
                    if (!module->selected || !module->interface) continue;
                    uint64_t address = number(required(module->entry, "_PrelinkExecutableLoadAddr")), size = number(required(module->entry, "_PrelinkExecutableSize"));
                    if (!contains(source, address, size, false)) fail("kernel interface is outside readonly prelink range");
                    size_t at = mapped_offset(&plan->kernelcache, address, size);
                    memcpy(blob.data + address - source->address, plan->kernelcache_data.data + at, (size_t)size);
                }
            }
        }
        for (size_t index = 0; index < local_count; index++) {
            for (size_t part = 0; part < locals[index].image.segment_count; part++) {
                Segment *segment = &locals[index].image.segments[part];
                if (strcmp(segment->name, pairs[pair].component) || !segment->file_size) continue;
                uint64_t address = shifted(segment->address, -plan->slide);
                if (!contains(source, address, segment->file_size, false)) fail("local component exceeds coalesced segment");
                bounds(&locals[index].data, segment->file_offset, segment->file_size);
                memcpy(blob.data + address - source->address, locals[index].data.data + segment->file_offset, (size_t)segment->file_size);
            }
        }
        append_segment(plan, &output, &mappings, source->name, shifted(source->address, plan->slide), &blob, source->size, source->protection);
        buffer_free(&blob);
    }
    for (size_t index = 0; index < plan->binding_count; index++) {
        Binding *binding = &plan->bindings[index];
        write64(&output, mapped_offset(&mappings, shifted(binding->site, plan->slide), 8), binding->replacement);
    }
    Json *entrypoints = json_object();
    for (size_t index = 0; index < module_count; index++) {
        Module *module = modules[index];
        uint64_t address = number(required(module->entry, "_PrelinkExecutableLoadAddr"));
        size_t old_header = mapped_offset(&plan->kernelcache, address, 32), new_header = mapped_offset(&mappings, shifted(address, plan->slide), 32);
        for (size_t part = 0; part < module->image.segment_count; part++) {
            Segment *segment = &module->image.segments[part];
            if (segment->address) write64(&output, new_header + segment->command_offset - old_header + 24, shifted(segment->address, plan->slide));
            for (size_t section = 0; section < segment->section_count; section++) {
                Section *record = &segment->sections[section];
                if (record->address) write64(&output, new_header + record->command_offset - old_header + 32, shifted(record->address, plan->slide));
            }
        }
        uint64_t kmod = number(required(module->entry, "_PrelinkKmodInfo"));
        size_t at = mapped_offset(&plan->kernelcache, kmod, 196);
        uint64_t start = read64(&plan->kernelcache_data, at + 180), stop = read64(&plan->kernelcache_data, at + 188);
        uint64_t kmod_address = read64(&plan->kernelcache_data, at + 156);
        if (kmod_address) {
            if (kmod_address != address) fail("kernelcache kmod address disagrees with its component header");
            write64(&output, mapped_offset(&mappings, shifted(kmod, plan->slide) + 156, 8), shifted(kmod_address, plan->slide));
        }
        Json *entry = json_object();
        put(entry, "kmod_info_va", json_uint(shifted(kmod, plan->slide)));
        put(entry, "start_va", json_uint(start ? shifted(start, plan->slide) : 0));
        put(entry, "stop_va", json_uint(stop ? shifted(stop, plan->slide) : 0));
        put(entrypoints, module->identifier, entry);
    }
    put(plan->report, "module_entrypoints", entrypoints);
    uint64_t index_address = 0, index_size = 0, index_file = 0;
    if (current) {
        Segment *readonly = segment_named(&mappings, "__PRELINK_TEXT");
        index_size = module_count * 8;
        if (index_size > readonly->size) fail("sparse header index exceeds readonly mapping");
        index_address = (readonly->address + readonly->size - index_size) & ~UINT64_C(7);
        uint64_t occupied = readonly->address;
        Json *ranges = occupied_ranges(plan);
        for (size_t index = 0; index < count(ranges); index++) {
            Json *range = item(ranges, index);
            uint64_t high = number(item(range, 1));
            if (number(item(range, 0)) >= readonly->address && high <= readonly->address + readonly->size && high > occupied) occupied = high;
        }
        if (index_address < occupied) fail("no readonly padding for sparse header index");
        index_file = mapped_offset(&mappings, index_address, index_size);
        uint64_t *headers = allocate(module_count * sizeof(uint64_t));
        for (size_t index = 0; index < module_count; index++) headers[index] = shifted(number(required(modules[index]->entry, "_PrelinkExecutableLoadAddr")), plan->slide);
        qsort(headers, module_count, sizeof(uint64_t), u64_order);
        for (size_t index = 0; index < module_count; index++) write64(&output, (size_t)index_file + index * 8, headers[index]);
        free(headers);
    }
    Json *selected = json_array();
    for (unsigned category = 0; category < 4; category++) {
        for (size_t index = 0; index < plan->module_count; index++) {
            Module *module = &plan->modules[index];
            if (!module->selected) continue;
            unsigned group = module->interface ? 0 : module->resource ? 3 : module->codeless ? 2 : 1;
            if (group != category) continue;
            Json *entry;
            if (module->resource) {
                entry = json_object();
                const char *keys[] = {"CFBundleIdentifier", "CFBundleExecutable", "CFBundleVersion", "OSBundleCompatibleVersion", "OSBundleRequired"};
                for (size_t key_index = 0; key_index < sizeof(keys) / sizeof(*keys); key_index++) {
                    Json *value = get(module->entry, keys[key_index]);
                    if (!value && key_index != 4) fail("base_kernel resource lacks %s", keys[key_index]);
                    if (value) put(entry, keys[key_index], json_copy(value));
                }
                put(entry, "OSKernelResource", json_bool(true));
            } else entry = json_copy(module->entry);
            if (get(entry, "_KernelPrelinkEarlySecurityInit")) fail("initializer supplied by input metadata");
            Json *initializer = get(initializers_report, module->identifier);
            if (initializer) put(entry, "_KernelPrelinkEarlySecurityInit", json_copy(initializer));
            const char *keys[] = {"_PrelinkExecutableLoadAddr", "_PrelinkExecutableSourceAddr", "_PrelinkKmodInfo"};
            for (size_t key_index = 0; key_index < sizeof(keys) / sizeof(*keys); key_index++) {
                Json *value = get(entry, keys[key_index]);
                if (value && number(value)) put(entry, keys[key_index], json_uint(shifted(number(value), plan->slide)));
            }
            push(selected, entry);
        }
    }
    uint64_t base = segment_named(&mappings, "__PRELINK_TEXT")->address;
    uint32_t *offsets = NULL;
    size_t offset_count = 0, offset_capacity = 0;
    for (size_t index = 0; index < plan->binding_count; index++) {
        uint64_t address = shifted(plan->bindings[index].site, plan->slide);
        if (address < base || address - base > UINT32_MAX) fail("KASLR offset exceeds kernelcache 32-bit format");
        grow((void **)&offsets, &offset_capacity, offset_count + 1, sizeof(uint32_t));
        offsets[offset_count++] = (uint32_t)(address - base);
    }
    size_t local_pointers = 0;
    Json *local_identifiers = json_array();
    for (size_t index = 0; index < local_count; index++) {
        LocalModule *local = &locals[index];
        uint64_t text_address = number(required(local->entry, "_PrelinkExecutableLoadAddr")), kmod = number(required(local->entry, "_PrelinkKmodInfo"));
        Json *relocations = required(local->link, "kaslr_offsets");
        for (size_t relocation = 0; relocation < count(relocations); relocation++) {
            uint64_t offset = number(item(relocations, relocation));
            if (offset > UINT64_MAX - text_address) fail("local relocation site overflow");
            uint64_t site = text_address + offset;
            Segment *linkedit = segment_named(&local->image, "__LINKEDIT");
            if (contains(linkedit, site, 8, false)) fail("local relocation points into linkedit");
            uint64_t target = read64(&local->data, mapped_offset(&local->image, site, 8));
            if (!image_contains(&plan->base_kernel, target) && !image_contains(&mappings, target)) fail("local KASLR target is outside kernel mappings");
            if (site == kmod + 156) continue;
            if (site < base || site - base > UINT32_MAX) fail("local KASLR offset exceeds 32-bit format");
            grow((void **)&offsets, &offset_capacity, offset_count + 1, sizeof(uint32_t));
            offsets[offset_count++] = (uint32_t)(site - base);
            local_pointers++;
        }
        push(selected, json_copy(local->entry));
        push(local_identifiers, json_copy(required(local->entry, "CFBundleIdentifier")));
    }
    uint32_t *sorted = allocate(offset_count * sizeof(uint32_t));
    memcpy(sorted, offsets, offset_count * sizeof(uint32_t));
    qsort(sorted, offset_count, sizeof(uint32_t), u32_order);
    for (size_t index = 1; index < offset_count; index++) if (sorted[index - 1] == sorted[index]) fail("duplicate prelink KASLR sites");
    free(sorted);
    if (offset_count > UINT32_MAX || offset_count > (SIZE_MAX - 4) / 4) fail("prelink pointer table overflow");
    Buffer packed = {0};
    buffer_size(&packed, 4 + offset_count * 4);
    write32(&packed, 0, (uint32_t)offset_count);
    for (size_t index = 0; index < offset_count; index++) write32(&packed, 4 + index * 4, offsets[index]);
    free(offsets);
    uint8_t kcid[16];
    if (getentropy(kcid, sizeof(kcid))) fail("kernel collection UUID generation failed");
    kcid[6] = (kcid[6] & 15) | 0x40;
    kcid[8] = (kcid[8] & 63) | 0x80;
    Json *metadata = json_object();
    put(metadata, "_PrelinkInfoDictionary", selected);
    put(metadata, "_PrelinkLinkKASLROffsets", binary_json(packed.data, packed.size));
    put(metadata, "_PrelinkKCID", binary_json(kcid, sizeof(kcid)));
    buffer_free(&packed);
    Buffer xml = plist_write(metadata);
    uint64_t info_address = 0;
    for (size_t index = 0; index < plan->base_kernel.segment_count; index++) {
        Segment *segment = &plan->base_kernel.segments[index];
        if (segment->size && segment->address + segment->size > info_address) info_address = segment->address + segment->size;
    }
    info_address = aligned(info_address, 4096);
    append_segment(plan, &output, &mappings, "__PRELINK_INFO", info_address, &xml, aligned(xml.size, 4096), 3);
    buffer_free(&xml);
    if (current) {
        Buffer commands = {0};
        for (size_t index = 0; index < plan->base_kernel.command_count; index++) {
            Command *command = &plan->base_kernel.commands[index];
            size_t start = commands.size;
            buffer_append(&commands, output.data + command->offset, command->size);
            if (command->type != 0x19 || memcmp(output.data + command->offset + 8, "__PRELINK_TEXT", 14)) continue;
            if (command->size != 152) fail("invalid sparse-index segment placeholder");
            buffer_size(&commands, commands.size + 80);
            write32(&commands, start + 4, (uint32_t)command->size + 80);
            write32(&commands, start + 64, 2);
            write64(&commands, start + 72 + 40, index_address - segment_named(&mappings, "__PRELINK_TEXT")->address);
            size_t section = start + command->size;
            memcpy(commands.data + section, "__macho_list", 12);
            memcpy(commands.data + section + 16, "__PRELINK_TEXT", 14);
            write64(&commands, section + 32, index_address);
            write64(&commands, section + 40, index_size);
            write32(&commands, section + 48, (uint32_t)index_file);
            write32(&commands, section + 52, 3);
        }
        size_t first_payload = output.size;
        for (size_t index = 0; index < plan->base_kernel.segment_count; index++) {
            Segment *segment = &plan->base_kernel.segments[index];
            for (size_t part = 0; part < segment->section_count; part++) {
                Section *section = &segment->sections[part];
                if (section->size && section->file_offset && section->file_offset < first_payload) first_payload = section->file_offset;
            }
        }
        if (first_payload < 32 || commands.size > UINT32_MAX || commands.size > first_payload - 32) fail("insufficient header padding for sparse index");
        write32(&output, 20, (uint32_t)commands.size);
        memcpy(output.data + 32, commands.data, commands.size);
        buffer_free(&commands);
    }
    Macho checked = macho_parse(&output, 0);
    Json *image = macho_json(&checked);
    put(plan->report, "coalesced_segments", json_copy(required(image, "segments")));
    put(plan->report, "candidate_bytes", json_uint(output.size));
    put(plan->report, "format", json_string(format));
    put(plan->report, "local_components", local_identifiers);
    put(plan->report, "local_kaslr_pointers", json_uint(local_pointers));
    put(plan->report, "source_inputs_modified", json_bool(false));
    put(plan->report, "runtime_qualified", json_bool(false));
    macho_free(&checked);
    free(mappings.segments);
    free(modules);
    for (size_t index = 0; index < local_count; index++) { macho_free(&locals[index].image); buffer_free(&locals[index].data); }
    free(locals);
    return output;
}
