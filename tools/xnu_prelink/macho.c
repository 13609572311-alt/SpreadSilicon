// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "support.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

Macho macho_parse(Buffer *buffer, size_t header)
{
    bounds(buffer, header, 28);
    uint32_t magic = read32(buffer, header), cpu = read32(buffer, header + 4), subtype = read32(buffer, header + 8);
    bool is64 = magic == 0xfeedfacf;
    if (!((is64 && cpu == 0x100000c && subtype == 0) ||
          (magic == 0xfeedface && cpu == 12 && subtype == 12)))
        fail("expected a little-endian ARM64 or ARMv7k Mach-O image");
    size_t header_size = is64 ? 32 : 28;
    bounds(buffer, header, header_size);
    uint32_t commands = read32(buffer, header + 16), bytes = read32(buffer, header + 20);
    bounds(buffer, header + header_size, bytes);
    if (commands > bytes / 8) fail("invalid load command count");
    Macho result = {.buffer = buffer, .header = header, .kind = read32(buffer, header + 12), .is64 = is64, .command_count = commands};
    result.commands = allocate((size_t)commands * sizeof(*result.commands));
    result.segments = allocate((size_t)commands * sizeof(*result.segments));
    size_t cursor = header + header_size, end = cursor + bytes;
    for (size_t index = 0; index < commands; index++) {
        if (end - cursor < 8) fail("truncated load command");
        uint32_t type = read32(buffer, cursor), size = read32(buffer, cursor + 4);
        if (size < 8 || size % (is64 ? 8 : 4) || size > end - cursor) fail("invalid load command extent");
        result.commands[index] = (Command){type, cursor, size};
        if (type == (is64 ? 0x19u : 1u)) {
            size_t segment_size = is64 ? 72 : 56, section_size = is64 ? 80 : 68;
            if (size < segment_size) fail("truncated segment command");
            Segment *segment = &result.segments[result.segment_count++];
            memcpy(segment->name, buffer->data + cursor + 8, 16);
            segment->address = is64 ? read64(buffer, cursor + 24) : read32(buffer, cursor + 24);
            segment->size = is64 ? read64(buffer, cursor + 32) : read32(buffer, cursor + 28);
            segment->file_offset = is64 ? read64(buffer, cursor + 40) : read32(buffer, cursor + 32);
            segment->file_size = is64 ? read64(buffer, cursor + 48) : read32(buffer, cursor + 36);
            segment->maximum_protection = read32(buffer, cursor + (is64 ? 56 : 40));
            segment->protection = read32(buffer, cursor + (is64 ? 60 : 44));
            segment->section_count = read32(buffer, cursor + (is64 ? 64 : 48));
            segment->command_offset = cursor;
            if (segment->section_count > (size - segment_size) / section_size ||
                size != segment_size + section_size * segment->section_count ||
                segment->file_size > segment->size || segment->size > UINT64_MAX - segment->address)
                fail("invalid segment extent: %s", segment->name);
            if (!is64 && segment->size > (UINT64_C(1) << 32) - segment->address)
                fail("segment exceeds ARM32 address space: %s", segment->name);
            segment->sections = allocate(segment->section_count * sizeof(*segment->sections));
            for (size_t section_index = 0; section_index < segment->section_count; section_index++) {
                size_t at = cursor + segment_size + section_index * section_size;
                Section *section = &segment->sections[section_index];
                memcpy(section->name, buffer->data + at, 16);
                section->address = is64 ? read64(buffer, at + 32) : read32(buffer, at + 32);
                section->size = is64 ? read64(buffer, at + 40) : read32(buffer, at + 36);
                section->file_offset = read32(buffer, at + (is64 ? 48 : 40));
                section->command_offset = at;
                if (section->size && !contains(segment, section->address, section->size, false))
                    fail("section outside segment: %s,%s", segment->name, section->name);
            }
        }
        cursor += size;
    }
    if (cursor != end) fail("load command size mismatch");
    return result;
}

void macho_free(Macho *image)
{
    for (size_t index = 0; index < image->segment_count; index++) free(image->segments[index].sections);
    free(image->segments);
    free(image->commands);
    *image = (Macho){0};
}

Segment *segment_named(const Macho *image, const char *name)
{
    Segment *found = NULL;
    for (size_t index = 0; index < image->segment_count; index++) {
        if (strcmp(image->segments[index].name, name)) continue;
        if (found) fail("duplicate segment: %s", name);
        found = &image->segments[index];
    }
    if (!found) fail("missing segment: %s", name);
    return found;
}

bool contains(const Segment *segment, uint64_t address, uint64_t size, bool file_backed)
{
    uint64_t extent = file_backed ? segment->file_size : segment->size;
    return address >= segment->address && address - segment->address <= extent && size <= extent - (address - segment->address);
}

bool image_contains(const Macho *image, uint64_t address)
{
    for (size_t index = 0; index < image->segment_count; index++)
        if (contains(&image->segments[index], address, 1, false)) return true;
    return false;
}

size_t mapped_offset(const Macho *image, uint64_t address, uint64_t size)
{
    uint64_t result = 0;
    size_t matches = 0;
    for (size_t index = 0; index < image->segment_count; index++) {
        const Segment *segment = &image->segments[index];
        if (!contains(segment, address, size, true)) continue;
        uint64_t displacement = address - segment->address;
        if (displacement > UINT64_MAX - segment->file_offset) fail("segment file offset overflow");
        result = segment->file_offset + displacement;
        matches++;
    }
    if (matches != 1) fail("ambiguous or unbacked address: 0x%" PRIx64 "+0x%" PRIx64, address, size);
    bounds(image->buffer, result, size);
    return (size_t)result;
}

static int by_symbol_name(const void *left, const void *right)
{
    const Symbol *a = left, *b = right;
    int order = strcmp(a->name, b->name);
    return order ? order : (a->address > b->address) - (a->address < b->address);
}

static int by_symbol_address(const void *left, const void *right)
{
    const Symbol *a = left, *b = right;
    if (a->address != b->address) return (a->address > b->address) - (a->address < b->address);
    return strcmp(a->name, b->name);
}

Symbols symbols_read(const Macho *image)
{
    const Command *table = NULL;
    for (size_t index = 0; index < image->command_count; index++) {
        if (image->commands[index].type != 2) continue;
        if (table || image->commands[index].size != 24) fail("expected one valid symbol table");
        table = &image->commands[index];
    }
    if (!table) fail("missing symbol table");
    Buffer *buffer = image->buffer;
    size_t symbols = read32(buffer, table->offset + 8), total = read32(buffer, table->offset + 12);
    size_t strings = read32(buffer, table->offset + 16), string_size = read32(buffer, table->offset + 20);
    size_t symbol_size = image->is64 ? 16 : 12;
    bounds(buffer, symbols, (uint64_t)total * symbol_size);
    bounds(buffer, strings, string_size);
    Symbols result = {.by_name = allocate(total * sizeof(Symbol)), .by_address = allocate(total * sizeof(Symbol))};
    for (size_t index = 0; index < total; index++) {
        size_t offset = symbols + index * symbol_size;
        uint8_t type = buffer->data[offset + 4];
        if ((type & 0xe0) || !(type & 1) || !(type & 0x0e)) continue;
        uint32_t string_offset = read32(buffer, offset);
        if (string_offset >= string_size || !memchr(buffer->data + strings + string_offset, 0, string_size - string_offset))
            fail("unterminated symbol name");
        char *name = strdup((char *)buffer->data + strings + string_offset);
        if (!name) fail("symbol allocation failed");
        result.by_name[result.count++] = (Symbol){
            .name = name,
            .address = image->is64 ? read64(buffer, offset + 8) : read32(buffer, offset + 8),
            .thumb = !image->is64 && (read16(buffer, offset + 6) & 8) != 0,
        };
    }
    memcpy(result.by_address, result.by_name, result.count * sizeof(Symbol));
    qsort(result.by_name, result.count, sizeof(Symbol), by_symbol_name);
    qsort(result.by_address, result.count, sizeof(Symbol), by_symbol_address);
    return result;
}

void symbols_free(Symbols *symbols)
{
    for (size_t index = 0; index < symbols->count; index++) free(symbols->by_name[index].name);
    free(symbols->by_name);
    free(symbols->by_address);
    *symbols = (Symbols){0};
}

static bool lookup_symbol(const Symbols *symbols, const char *name, uint64_t *address)
{
    size_t low = 0, high = symbols->count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (strcmp(symbols->by_name[middle].name, name) < 0) low = middle + 1;
        else high = middle;
    }
    if (low == symbols->count || strcmp(symbols->by_name[low].name, name)) return false;
    *address = symbols->by_name[low].address | (symbols->by_name[low].thumb ? 1 : 0);
    while (++low < symbols->count && !strcmp(symbols->by_name[low].name, name))
        if ((symbols->by_name[low].address | (symbols->by_name[low].thumb ? 1 : 0)) != *address)
            fail("ambiguous symbol: %s", name);
    return true;
}

uint64_t symbol_address(const Symbols *symbols, const char *name)
{
    uint64_t address;
    if (!lookup_symbol(symbols, name, &address)) fail("missing symbol: %s", name);
    return address;
}

const Symbol *symbols_at(const Symbols *symbols, uint64_t address, size_t *length)
{
    size_t low = 0, high = symbols->count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (symbols->by_address[middle].address < address) low = middle + 1;
        else high = middle;
    }
    size_t end = low;
    while (end < symbols->count && symbols->by_address[end].address == address) end++;
    *length = end - low;
    return symbols->by_address + low;
}

bool symbol_has_name(const Symbols *symbols, uint64_t address, const char *name)
{
    uint64_t defined;
    return lookup_symbol(symbols, name, &defined) && defined == address;
}

uint64_t bind_symbol(uint64_t address, const Symbols *kernelcache, const Symbols *base_kernel)
{
    size_t length;
    const Symbol *at = symbols_at(kernelcache, address, &length);
    bool thumb = false;
    if (!length && (address & 1)) {
        at = symbols_at(kernelcache, address & ~UINT64_C(1), &length);
        thumb = true;
    }
    bool found = false;
    uint64_t result = 0;
    for (size_t index = 0; index < length; index++) {
        if (thumb && !at[index].thumb) continue;
        uint64_t replacement;
        if (!lookup_symbol(base_kernel, at[index].name, &replacement)) continue;
        if (found && result != replacement) fail("ambiguous base_kernel target: 0x%" PRIx64, address);
        found = true;
        result = replacement;
    }
    if (!found) fail("unresolved kernel target: 0x%" PRIx64, address);
    return result;
}

char *macho_uuid(const Macho *image)
{
    char *result = NULL;
    static const char hex[] = "0123456789abcdef";
    for (size_t index = 0; index < image->command_count; index++) {
        const Command *command = &image->commands[index];
        if (command->type != 0x1b) continue;
        if (result || command->size != 24) fail("expected one UUID command");
        result = allocate(33);
        for (unsigned byte = 0; byte < 16; byte++) {
            uint8_t value = image->buffer->data[command->offset + 8 + byte];
            result[byte * 2] = hex[value >> 4];
            result[byte * 2 + 1] = hex[value & 15];
        }
    }
    if (!result) fail("missing Mach-O UUID");
    return result;
}

Json *macho_json(const Macho *image)
{
    Json *result = json_object(), *segments = json_array();
    put(result, "kind", json_uint(image->kind));
    put(result, "arch", json_string(image->is64 ? "arm64" : "armv7k"));
    put(result, "uuid", json_string(macho_uuid(image)));
    for (size_t index = 0; index < image->segment_count; index++) {
        const Segment *segment = &image->segments[index];
        Json *entry = json_object(), *sections = json_array();
        put(entry, "name", json_string(segment->name));
        put(entry, "va", json_uint(segment->address));
        put(entry, "size", json_uint(segment->size));
        put(entry, "fileoff", json_uint(segment->file_offset));
        put(entry, "filesize", json_uint(segment->file_size));
        put(entry, "initprot", json_uint(segment->protection));
        put(entry, "maxprot", json_uint(segment->maximum_protection));
        for (size_t section_index = 0; section_index < segment->section_count; section_index++) {
            const Section *section = &segment->sections[section_index];
            Json *child = json_object();
            put(child, "name", json_string(section->name));
            put(child, "va", json_uint(section->address));
            put(child, "size", json_uint(section->size));
            put(child, "fileoff", json_uint(section->file_offset));
            push(sections, child);
        }
        put(entry, "sections", sections);
        push(segments, entry);
    }
    put(result, "segments", segments);
    return result;
}

static int64_t sign_extend(uint64_t value, unsigned bits)
{
    return (int64_t)(value ^ (UINT64_C(1) << (bits - 1))) - (INT64_C(1) << (bits - 1));
}

bool pc_relative(uint32_t word, uint64_t pc, uint64_t *target, bool *page, bool *branch)
{
    *page = false;
    *branch = false;
    if ((word & 0x9f000000) == 0x10000000 || (word & 0x9f000000) == 0x90000000) {
        int64_t immediate = sign_extend(((uint64_t)(word >> 5) & 0x7ffff) << 2 | ((word >> 29) & 3), 21);
        *page = (word & 0x80000000) != 0;
        *target = *page ? (pc & ~UINT64_C(4095)) + (uint64_t)(immediate * 4096) : pc + (uint64_t)immediate;
    } else if ((word & 0x7c000000) == 0x14000000) {
        *target = pc + (uint64_t)(sign_extend(word & 0x3ffffff, 26) * 4);
        *branch = true;
    } else if ((word & 0xff000010) == 0x54000000 || (word & 0x7e000000) == 0x34000000 || (word & 0x3b000000) == 0x18000000) {
        *target = pc + (uint64_t)(sign_extend((word >> 5) & 0x7ffff, 19) * 4);
        *branch = (word & 0xff000010) == 0x54000000 || (word & 0x7e000000) == 0x34000000;
    } else if ((word & 0x7e000000) == 0x36000000) {
        *target = pc + (uint64_t)(sign_extend((word >> 5) & 0x3fff, 14) * 4);
        *branch = true;
    } else return false;
    return true;
}
