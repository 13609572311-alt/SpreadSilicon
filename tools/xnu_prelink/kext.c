// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "prelink.h"
#include <ctype.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static void save_text(const char *path, const char *text)
{
    Buffer buffer = {.data = (uint8_t *)text, .size = strlen(text)};
    write_file(path, &buffer, false);
}

static int range_order(const void *a, const void *b)
{
    uint64_t left = number(item(*(Json *const *)a, 0)), right = number(item(*(Json *const *)b, 0));
    return (left > right) - (left < right);
}

void kext_command(int argc, char **argv)
{
    if (argc < 2) fail("kext base|metadata|layout|imports|finish CONFIG ...");
    const char *command = argv[0];
    Json *config = json_read(argv[1], false), *paths = required(config, "paths"), *options = required(config, "prelink");
    const char *output = text(required(paths, "output"));
    if (!strcmp(command, "base")) {
        if (argc != 4) fail("kext base CONFIG IMAGE STATE");
        require_output(output, argv[2]); require_output(output, argv[3]);
        Plan plan;
        plan_create(&plan, text(required(paths, "kernel")), text(required(paths, "kernelcache")), options);
        Buffer image = emit_image(&plan, NULL, text(required(options, "format")));
        write_file(argv[2], &image, false);
        Json *state = json_object();
        put(state, "occupied", occupied_ranges(&plan));
        put(state, "uuid", json_string(macho_uuid(&plan.base_kernel)));
        json_write(argv[3], state); return;
    }
    if (argc < 3) fail("missing local kext index");
    Json *driver = item(required(config, "local_kext"), (size_t)parse_u64(argv[2]));
    if (!driver) fail("local kext index outside configuration");
    char *directory = format_text(text(required(driver, "output")), paths);
    require_output(output, directory);
    const char *tree = text(required(paths, "tree"));
    Buffer info_data = read_file(path_join(tree, format_text(text(required(driver, "info")), paths)));
    Json *info = plist_read(info_data.data, info_data.size);
    const char *identifier = text(required(info, "CFBundleIdentifier"));
    if (!strcmp(command, "metadata")) {
        const char *version = text(required(info, "CFBundleVersion"));
        const char *strings[] = {identifier, version};
        for (size_t index = 0; index < 2; index++)
            for (const unsigned char *c = (const unsigned char *)strings[index]; *c; c++)
                if (*c > 127 || !(isalnum(*c) || *c == '.' || *c == '_' || *c == '-')) fail("invalid kext identifier or version");
        save_text(path_join(directory, "kmod-runtime.h"), "#include <mach/kmod.h>\n#include <libkern/OSKextLib.h>\nextern kern_return_t _start(kmod_info_t *, void *);\nextern kern_return_t _stop(kmod_info_t *, void *);\nextern const char *OSKextGetCurrentIdentifier(void);\nextern const char *OSKextGetCurrentVersionString(void);\nextern OSKextLoadTag OSKextGetCurrentLoadTag(void);\n");
        save_text(path_join(directory, "kmod-info.c"), stringf("#include <mach/kmod.h>\nextern kern_return_t _start(kmod_info_t *, void *);\nextern kern_return_t _stop(kmod_info_t *, void *);\nkmod_start_func_t *_realmain = 0;\nkmod_stop_func_t *_antimain = 0;\nKMOD_EXPLICIT_DECL(%s, \"%s\", _start, _stop)\n", identifier, version));
        puts(identifier); return;
    }
    const char *bundle_path = path_join(directory, "unlinked.macho");
    Buffer bundle_data = read_file(bundle_path);
    Macho bundle = macho_parse(&bundle_data, 0);
    if (bundle.kind != 11) fail("expected MH_KEXT_BUNDLE");
    Json *spec = required(config, "local_kexts");
    const char *layout_path = path_join(directory, "layout.json");
    if (!strcmp(command, "layout")) {
        if (argc != 5) fail("kext layout CONFIG INDEX IMAGE STATE");
        require_output(output, argv[4]);
        Json *state = json_read(argv[4], false), *occupied = required(state, "occupied"), *addresses = json_object();
        Buffer base_data = read_file(argv[3]); Macho base = macho_parse(&base_data, 0);
        if (base.is64 != bundle.is64) fail("kext and base architectures differ");
        uint64_t alignment = number(required(spec, "segment_align"));
        if (!bundle.is64) {
            if (alignment < 4096 || alignment & (alignment - 1)) fail("invalid ARM32 kext alignment");
            Segment *parent = segment_named(&base, "__PRELINK_TEXT");
            uint64_t extent = 0;
            for (size_t index = 0; index < bundle.segment_count; index++) {
                Segment *segment = &bundle.segments[index];
                if (segment->address != segment->file_offset || segment->file_size > segment->size)
                    fail("ARM32 kext requires contiguous segment layout");
                uint64_t end = segment->address + segment->size;
                if (end > extent) extent = end;
            }
            if (!extent || segment_named(&bundle, "__TEXT")->address) fail("invalid ARM32 kext extent");
            extent = aligned(extent, alignment);
            uint64_t cursor = aligned(parent->address, alignment);
            Json **sorted = allocate(count(occupied) * sizeof(Json *));
            for (size_t index = 0; index < count(occupied); index++) sorted[index] = item(occupied, index);
            qsort(sorted, count(occupied), sizeof(Json *), range_order);
            for (size_t index = 0; index < count(occupied); index++) {
                uint64_t begin = number(item(sorted[index], 0)), end = number(item(sorted[index], 1));
                if (end <= cursor || begin >= parent->address + parent->size) continue;
                if (begin >= cursor && extent <= begin - cursor) break;
                if (end > cursor) cursor = aligned(end, alignment);
            }
            free(sorted);
            if (!contains(parent, cursor, extent, false) || cursor > UINT32_MAX || extent > (UINT64_C(1) << 32) - cursor)
                fail("no contiguous ARM32 prelink space");
            Json *layout = json_object(), *extents = json_object();
            for (size_t index = 0; index < bundle.segment_count; index++) {
                Segment *segment = &bundle.segments[index];
                put(addresses, segment->name, json_uint(cursor + segment->address));
                put(extents, segment->name, json_uint(segment->size));
            }
            put(layout, "addresses", addresses); put(layout, "extents", extents);
            put(layout, "arguments", json_array()); put(layout, "bytes", json_uint(extent));
            Json *range = json_array(); push(range, json_uint(cursor)); push(range, json_uint(cursor + extent)); push(occupied, range);
            json_write(layout_path, layout); json_write(argv[4], state); return;
        }
        yyjson_mut_obj_iter iterator; yyjson_mut_obj_iter_init(required(spec, "segments"), &iterator); Json *key;
        while ((key = yyjson_mut_obj_iter_next(&iterator))) {
            const char *name = text(yyjson_mut_obj_iter_get_val(key));
            Segment *segment = segment_named(&bundle, name), *parent = segment_named(&base, text(key));
            if (segment->protection != parent->protection) fail("kext protection mismatch: %s", name);
            uint64_t extent = aligned(segment->size, alignment), cursor = aligned(parent->address, alignment);
            Json **sorted = allocate(count(occupied) * sizeof(Json *));
            for (size_t index = 0; index < count(occupied); index++) sorted[index] = item(occupied, index);
            qsort(sorted, count(occupied), sizeof(Json *), range_order);
            for (size_t index = 0; index < count(occupied); index++) {
                uint64_t begin = number(item(sorted[index], 0)), end = number(item(sorted[index], 1));
                if (end <= cursor || begin >= parent->address + parent->size) continue;
                if (begin >= cursor && extent <= begin - cursor) break;
                if (end > cursor) cursor = aligned(end, alignment);
            }
            free(sorted);
            if (!contains(parent, cursor, extent, false)) fail("no contiguous prelink space for %s", name);
            put(addresses, name, json_uint(cursor));
            Json *range = json_array(); push(range, json_uint(cursor)); push(range, json_uint(cursor + extent)); push(occupied, range);
        }
        uint64_t end = 0;
        for (size_t index = 0; index < base.segment_count; index++) {
            Segment *segment = &base.segments[index];
            if (segment->address + segment->size > end) end = segment->address + segment->size;
        }
        put(addresses, "__LINKEDIT", json_uint(aligned(end, alignment)));
        Json *layout = json_object(), *arguments = json_array(), *extents = json_object();
        Json *order = required(spec, "link_order");
        uint64_t text_address = number(required(addresses, "__TEXT"));
        for (size_t index = 0; index < count(order); index++) {
            const char *name = text(item(order, index)); uint64_t address = number(required(addresses, name));
            if (address < text_address) fail("kext layout precedes text segment");
            push(arguments, json_string("-segaddr")); push(arguments, json_string(name)); push(arguments, json_string(stringf("0x%" PRIx64, address - text_address)));
            put(extents, name, json_uint(aligned(segment_named(&bundle, name)->size, alignment)));
        }
        put(layout, "addresses", addresses); put(layout, "arguments", arguments); put(layout, "extents", extents);
        json_write(layout_path, layout); json_write(argv[4], state); return;
    }
    Json *layout = json_read(layout_path, false), *addresses = required(layout, "addresses");
    uint64_t text_address = number(required(addresses, "__TEXT"));
    for (size_t index = 0; index < bundle.segment_count; index++) {
        Segment *segment = &bundle.segments[index];
        if (segment->address != number(required(addresses, segment->name)) - text_address) fail("relinked segment layout mismatch");
        if (strcmp(segment->name, "__LINKEDIT") && segment->size > number(required(required(layout, "extents"), segment->name))) fail("relinked segment exceeds allocation");
    }
    if (!strcmp(command, "imports")) {
        if (argc != 4) fail("kext imports CONFIG INDEX BASE_IMAGE");
        Buffer data = read_file(argv[3]); Macho image = macho_parse(&data, 0);
        if (image.is64 != bundle.is64) fail("kext and dependency architectures differ");
        bool empty_sections = false;
        for (size_t index = 0; index < image.segment_count; index++)
            if (!image.segments[index].size && image.segments[index].section_count) empty_sections = true;
        if (empty_sections) {
            // KXLD excludes zero-sized segments from its section index.
            uint8_t section_map[256] = {0};
            size_t input_sections = 0, retained = 0;
            for (size_t part = 0; part < image.segment_count; part++)
                for (size_t section = 0; section < image.segments[part].section_count; section++) {
                    if (++input_sections > 255) fail("dependency has too many sections");
                    if (image.segments[part].size) section_map[input_sections] = (uint8_t)++retained;
                }
            Buffer commands = {0};
            for (size_t index = 0; index < image.command_count; index++) {
                Command *command = &image.commands[index];
                if (command->type == 2) {
                    if (command->size != 24) fail("invalid dependency symbol table");
                    uint32_t offset = read32(&data, command->offset + 8), symbols = read32(&data, command->offset + 12);
                    size_t width = image.is64 ? 16 : 12;
                    bounds(&data, offset, (uint64_t)symbols * width);
                    for (uint32_t symbol = 0; symbol < symbols; symbol++) {
                        size_t at = offset + (size_t)symbol * width;
                        uint8_t section = data.data[at + 5];
                        if (section > input_sections) fail("invalid dependency symbol section");
                        if (!section) continue;
                        data.data[at + 5] = section_map[section];
                        if (!section_map[section] && !(data.data[at + 4] & 0xe0))
                            data.data[at + 4] = (data.data[at + 4] & ~0x0e) | 2;
                    }
                }
                size_t at = commands.size, extent = command->size;
                bool empty = command->type == (image.is64 ? 0x19u : 1u) &&
                    !(image.is64 ? read64(&data, command->offset + 32) : read32(&data, command->offset + 28));
                if (empty) extent = image.is64 ? 72 : 56;
                buffer_append(&commands, data.data + command->offset, extent);
                if (empty) {
                    write32(&commands, at + 4, (uint32_t)extent);
                    write32(&commands, at + (image.is64 ? 64 : 48), 0);
                }
            }
            size_t header = image.is64 ? 32 : 28;
            memset(data.data + header, 0, read32(&data, 20));
            memcpy(data.data + header, commands.data, commands.size);
            write32(&data, 20, (uint32_t)commands.size);
            buffer_free(&commands); macho_free(&image); image = macho_parse(&data, 0);
        }
        Symbols exports = symbols_read(&image);
        Command *symtab = NULL;
        for (size_t index = 0; index < image.command_count; index++) if (image.commands[index].type == 2) { if (symtab) fail("duplicate symtab"); symtab = &image.commands[index]; }
        if (!symtab || symtab->size != 24) fail("invalid dependency symbol table");
        uint32_t symoff = read32(&data, symtab->offset + 8), total = read32(&data, symtab->offset + 12), stroff = read32(&data, symtab->offset + 16), strsize = read32(&data, symtab->offset + 20);
        size_t symbol_size = image.is64 ? 16 : 12;
        bounds(&data, symoff, (uint64_t)total * symbol_size); bounds(&data, stroff, strsize);
        Buffer symbols = {0}, strings = {0}; buffer_append(&symbols, data.data + symoff, (size_t)total * symbol_size); buffer_append(&strings, data.data + stroff, strsize);
        yyjson_mut_obj_iter iterator; yyjson_mut_obj_iter_init(required(driver, "imports"), &iterator); Json *key;
        while ((key = yyjson_mut_obj_iter_next(&iterator))) {
            const char *name = text(key);
            for (size_t index = 0; index < exports.count; index++) if (!strcmp(exports.by_name[index].name, name)) fail("import alias conflicts with export: %s", name);
            uint64_t address = shifted(number(yyjson_mut_obj_iter_get_val(key)), signed_number(required(options, "slide")));
            if (!image.is64 && address > UINT32_MAX) fail("ARM32 import address overflow: %s", name);
            uint64_t section_address = address;
            bool thumb = false;
            if (!image.is64 && (address & 1)) {
                Segment *prelink = segment_named(&image, "__PRELINK_INFO");
                size_t at = mapped_offset(&image, prelink->address, prelink->file_size);
                Json *metadata = plist_read(data.data + at, (size_t)prelink->file_size);
                Json *entries = required(metadata, "_PrelinkInfoDictionary");
                for (size_t part = 0; part < count(entries); part++) {
                    Json *entry = item(entries, part), *load = get(entry, "_PrelinkExecutableLoadAddr"), *size = get(entry, "_PrelinkExecutableSize");
                    if (!load || !size || address < number(load) || address - number(load) >= number(size)) continue;
                    Macho component = macho_parse(&data, mapped_offset(&image, number(load), number(size)));
                    if (component.is64) fail("ARM32 import provider architecture mismatch");
                    for (size_t segment = 0; segment < component.segment_count; segment++)
                        for (size_t section = 0; section < component.segments[segment].section_count; section++) {
                            Section *record = &component.segments[segment].sections[section];
                            uint64_t candidate = address & ~UINT64_C(1);
                            if (candidate >= record->address && candidate - record->address < record->size &&
                                (read32(&data, record->command_offset + 56) & 0x80000400)) thumb = true;
                        }
                    macho_free(&component);
                }
            }
            size_t ordinal = 0, found = 0, matches = 0;
            for (size_t part = 0; part < image.segment_count; part++) for (size_t section = 0; section < image.segments[part].section_count; section++) {
                Section *entry = &image.segments[part].sections[section]; ordinal++;
                bool code = !image.is64 && (thumb || (read32(&data, entry->command_offset + 56) & 0x80000400));
                uint64_t candidate = code ? address & ~UINT64_C(1) : address;
                if (candidate >= entry->address && candidate - entry->address < entry->size) {
                    found = ordinal; matches++; section_address = candidate; thumb = code && (address & 1);
                }
            }
            if (matches != 1 || found > 255 || strings.size > UINT32_MAX || total == UINT32_MAX) fail("invalid import section or symbol extent: %s", name);
            size_t at = symbols.size; buffer_size(&symbols, at + symbol_size); write32(&symbols, at, (uint32_t)strings.size); symbols.data[at + 4] = 15; symbols.data[at + 5] = (uint8_t)found;
            if (image.is64) write64(&symbols, at + 8, address);
            else {
                // Mach-O represents Thumb functions with an even value and N_ARM_THUMB_DEF.
                symbols.data[at + 6] = thumb ? 8 : 0;
                write32(&symbols, at + 8, (uint32_t)section_address);
            }
            buffer_append(&strings, name, strlen(name) + 1); total++;
        }
        if (data.size > UINT32_MAX || symbols.size > UINT32_MAX - data.size || strings.size > UINT32_MAX) fail("dependency symtab overflow");
        write32(&data, symtab->offset + 8, (uint32_t)data.size); buffer_append(&data, symbols.data, symbols.size);
        write32(&data, symtab->offset + 12, total); write32(&data, symtab->offset + 16, (uint32_t)data.size); write32(&data, symtab->offset + 20, (uint32_t)strings.size); buffer_append(&data, strings.data, strings.size);
        write_file(path_join(directory, "dependency.macho"), &data, false); return;
    }
    if (!strcmp(command, "finish")) {
        if (argc != 5) fail("kext finish CONFIG INDEX STATE LINK_REPORT");
        Json *state = json_read(argv[3], false), *report = json_read(argv[4], false);
        char *linked_path = path_join(directory, "linked.macho"); Buffer data = read_file(linked_path); Macho linked = macho_parse(&data, 0);
        if (linked.is64 != bundle.is64) fail("linked kext architecture differs");
        if (!linked.is64) {
            if (strcmp(text(required(report, "arch")), "armv7k") || number(required(report, "bytes")) != data.size ||
                data.size > number(required(layout, "bytes"))) fail("ARM32 linked kext exceeds allocation");
            uint64_t kmod = number(required(report, "kmod_info"));
            size_t at = mapped_offset(&linked, kmod, 168);
            if (read32(&data, at + 148) != text_address || read32(&data, at + 152) != data.size)
                fail("ARM32 kmod extent disagrees with linked image");
            for (size_t index = 0; index < linked.segment_count; index++) {
                Segment *segment = &linked.segments[index], *input_segment = segment_named(&bundle, segment->name);
                if (segment->address < text_address || segment->address - text_address != segment->file_offset ||
                    segment->size > data.size || segment->file_offset > data.size - segment->size ||
                    segment->file_size != segment->size) fail("ARM32 linked kext is not contiguous");
                write32(&data, segment->command_offset + 40, input_segment->maximum_protection);
                write32(&data, segment->command_offset + 44, input_segment->protection);
            }
            Json *manifest = json_object(); put(manifest, "image", json_string("linked.macho")); put(manifest, "info", info); put(manifest, "link", report);
            put(manifest, "imports", json_copy(required(driver, "imports"))); put(manifest, "slide", json_copy(required(options, "slide")));
            put(manifest, "base_kernel_uuid", json_copy(required(state, "uuid")));
            write_file(linked_path, &data, false); json_write(path_join(directory, "prelink.json"), manifest); return;
        }
        for (size_t index = 0; index < linked.segment_count; index++) {
            Segment *segment = &linked.segments[index], *input_segment = segment_named(&bundle, segment->name);
            write32(&data, segment->command_offset + 56, input_segment->maximum_protection); write32(&data, segment->command_offset + 60, input_segment->protection);
        }
        Json *offsets = required(report, "kaslr_offsets"), *split = json_array();
        uint64_t input_text = segment_named(&bundle, "__TEXT")->address;
        for (size_t index = 0; index < count(offsets); index++) {
            uint64_t offset = number(item(offsets, index)); if (offset > UINT64_MAX - input_text) fail("relocation site overflow"); uint64_t site = input_text + offset;
            Segment *found = NULL;
            for (size_t part = 0; part < bundle.segment_count; part++) {
                Segment *segment = &bundle.segments[part];
                if (strcmp(segment->name, "__LINKEDIT") && contains(segment, site, 8, true)) { if (found) fail("ambiguous relocation site"); found = segment; }
            }
            if (!found) fail("unbacked relocation site");
            uint64_t base = number(required(addresses, found->name));
            push(split, json_uint(base - text_address + site - found->address));
        }
        put(report, "kaslr_offsets", split);
        Json *manifest = json_object(); put(manifest, "image", json_string("linked.macho")); put(manifest, "info", info); put(manifest, "link", report);
        put(manifest, "imports", json_copy(required(driver, "imports"))); put(manifest, "slide", json_copy(required(options, "slide"))); put(manifest, "base_kernel_uuid", json_copy(required(state, "uuid")));
        write_file(linked_path, &data, false); json_write(path_join(directory, "prelink.json"), manifest); return;
    }
    fail("unknown kext command: %s", command);
}
