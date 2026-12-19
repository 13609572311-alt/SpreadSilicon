// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "support.h"
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct { Buffer bytes; } CacheFile;
typedef struct { uint64_t address, size, offset; size_t file; } CacheMapping;
typedef struct {
    CacheFile *files;
    CacheMapping *mappings;
    size_t file_count, file_capacity, mapping_count, mapping_capacity;
} Cache;

static void cache_file(Cache *cache, const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) fail("%s: %s", path, strerror(errno));
    struct stat status;
    if (fstat(fd, &status) || status.st_size < 32 || (uint64_t)status.st_size > SIZE_MAX)
        fail("invalid cache file: %s", path);
    void *data = mmap(NULL, (size_t)status.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) fail("%s: %s", path, strerror(errno));
    if (close(fd)) fail("%s: %s", path, strerror(errno));
    Buffer bytes = {.data = data, .size = (size_t)status.st_size};
    if (memcmp(bytes.data, "dyld_v1", 7)) fail("not a dyld cache: %s", path);
    uint32_t offset = read32(&bytes, 16), count = read32(&bytes, 20);
    bounds(&bytes, offset, (uint64_t)count * 32);
    grow((void **)&cache->files, &cache->file_capacity, cache->file_count + 1, sizeof(*cache->files));
    cache->files[cache->file_count] = (CacheFile){bytes};
    for (uint32_t index = 0; index < count; index++) {
        size_t at = offset + (size_t)index * 32;
        CacheMapping mapping = {read64(&bytes, at), read64(&bytes, at + 8), read64(&bytes, at + 16), cache->file_count};
        if (!mapping.size || mapping.size > UINT64_MAX - mapping.address) fail("invalid cache mapping: %s", path);
        bounds(&bytes, mapping.offset, mapping.size);
        for (size_t prior = 0; prior < cache->mapping_count; prior++) {
            CacheMapping *other = &cache->mappings[prior];
            if (mapping.address < other->address + other->size && other->address < mapping.address + mapping.size)
                fail("overlapping cache mappings: %s", path);
        }
        grow((void **)&cache->mappings, &cache->mapping_capacity, cache->mapping_count + 1, sizeof(*cache->mappings));
        cache->mappings[cache->mapping_count++] = mapping;
    }
    cache->file_count++;
}

static Buffer cache_bytes(const Cache *cache, uint64_t address, uint64_t size)
{
    for (size_t index = 0; index < cache->mapping_count; index++) {
        const CacheMapping *mapping = &cache->mappings[index];
        if (address < mapping->address || address - mapping->address >= mapping->size ||
            size > mapping->size - (address - mapping->address)) continue;
        const Buffer *file = &cache->files[mapping->file].bytes;
        size_t offset = mapping->offset + address - mapping->address;
        bounds(file, offset, size);
        return (Buffer){.data = file->data + offset, .size = (size_t)size};
    }
    fail("cache does not map address 0x%llx", (unsigned long long)address);
}

static uint64_t uleb(const Buffer *bytes, size_t *offset)
{
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        bounds(bytes, *offset, 1);
        uint8_t byte = bytes->data[(*offset)++];
        if (shift == 63 && (byte & 0xfe)) fail("export trie ULEB overflow");
        value |= (uint64_t)(byte & 0x7f) << shift;
        if (!(byte & 0x80)) return value;
    }
    fail("unterminated export trie ULEB");
}

static void exports(const Buffer *trie, size_t node, const char *prefix, uint8_t *active,
                    Json *names, Json **groups, unsigned depth)
{
    bounds(trie, node, 1);
    if (depth > 1024 || active[node]) fail("cyclic or excessively deep export trie");
    active[node] = 1;
    size_t cursor = node;
    uint64_t terminal = uleb(trie, &cursor);
    bounds(trie, cursor, terminal);
    if (terminal) {
        size_t payload = cursor;
        Buffer bounded = {.data = trie->data, .size = cursor + (size_t)terminal};
        uint64_t flags = uleb(&bounded, &payload);
        if (!*prefix || get(names, prefix)) fail("empty or duplicate cache export");
        if ((flags & 3) == 3 || (flags & ~UINT64_C(0x3f))) fail("unknown export symbol flags");
        if (flags & 8) {
            if ((flags & 3) || (flags & 16)) fail("invalid reexport flags");
            uleb(&bounded, &payload);
            bounds(&bounded, payload, 1);
            const uint8_t *end = memchr(bounded.data + payload, 0, bounded.size - payload);
            if (!end) fail("unterminated reexport name");
            payload = (size_t)(end - bounded.data) + 1;
        } else {
            uleb(&bounded, &payload);
            if (flags & 16) {
                if (flags & 3) fail("invalid resolver symbol kind");
                uleb(&bounded, &payload);
            }
        }
        if (payload != bounded.size) fail("invalid export terminal size");
        put(names, prefix, json_bool(true));
        unsigned group = (flags & 3) == 1 ? 2 : (flags & 4) ? 1 : 0;
        push(groups[group], json_string(prefix));
    }
    cursor += (size_t)terminal;
    bounds(trie, cursor, 1);
    unsigned children = trie->data[cursor++];
    for (unsigned index = 0; index < children; index++) {
        bounds(trie, cursor, 1);
        const char *suffix = (const char *)trie->data + cursor;
        const char *end = memchr(suffix, 0, trie->size - cursor);
        if (!end || end == suffix) fail("invalid export trie edge");
        cursor += (size_t)(end - suffix) + 1;
        uint64_t child = uleb(trie, &cursor);
        if (child >= trie->size) fail("export trie child is outside its buffer");
        char *name = stringf("%s%s", prefix, suffix);
        exports(trie, (size_t)child, name, active, names, groups, depth + 1);
        free(name);
    }
    active[node] = 0;
}

static void append(Buffer *output, const char *value)
{
    buffer_append(output, value, strlen(value));
}

static void quoted(Buffer *output, const char *value)
{
    append(output, "'");
    for (const char *cursor = value; *cursor; cursor++) {
        if ((unsigned char)*cursor < 32) fail("control character in a stub symbol or path");
        buffer_append(output, cursor, 1);
        if (*cursor == '\'') append(output, "'");
    }
    append(output, "'");
}

static char *target(const Buffer *header, uint32_t platform)
{
    uint32_t cpu = read32(header, 4), subtype = read32(header, 8) & 0x00ffffff;
    const char *arch = cpu == 12 && subtype == 12 ? "armv7k"
        : cpu == 0x0100000c ? (subtype == 2 ? "arm64e" : "arm64")
        : cpu == 0x0200000c ? "arm64_32" : NULL;
    const char *system = platform == 1 ? "macos" : platform == 2 ? "ios"
        : platform == 3 ? "tvos" : platform == 4 ? "watchos" : platform == 5 ? "bridgeos"
        : platform == 6 ? "maccatalyst" : platform == 7 ? "ios-simulator"
        : platform == 8 ? "tvos-simulator" : platform == 9 ? "watchos-simulator" : NULL;
    if (!arch || !system) fail("unsupported cache target CPU 0x%x platform %u", cpu, platform);
    return stringf("%s-%s", arch, system);
}

void cache_stubs_command(int argc, char **argv)
{
    if (argc < 4) fail("cache-stubs CACHE EXTRACTED_ROOT OUTPUT INSTALL_NAME ...");
    Cache cache = {0};
    cache_file(&cache, argv[0]);
    char *pattern = stringf("%s.[0-9]*", argv[0]);
    glob_t paths = {0};
    int result = glob(pattern, 0, NULL, &paths);
    if (result && result != GLOB_NOMATCH) fail("cannot enumerate cache parts: %s", argv[0]);
    for (size_t index = 0; index < paths.gl_pathc; index++) cache_file(&cache, paths.gl_pathv[index]);
    globfree(&paths); free(pattern);
    Json *outputs = json_array();
    for (int index = 3; index < argc; index++) {
        const char *name = argv[index];
        if (*name != '/' || strstr(name, "/../") || strstr(name, "/./") || name[strlen(name) - 1] == '/')
            fail("invalid dylib install name: %s", name);
        char *input = path_join(argv[1], name + 1);
        Buffer data = read_file(input);
        Macho image = macho_parse(&data, 0);
        Segment *text_segment = segment_named(&image, "__TEXT");
        if (!text_segment) fail("missing image __TEXT: %s", input);
        size_t header_size = image.is64 ? 32 : 28;
        Buffer header = cache_bytes(&cache, text_segment->address, header_size);
        uint32_t command_count = read32(&header, 16), command_bytes = read32(&header, 20);
        if (command_count > command_bytes / 8 || read32(&header, 4) != read32(&data, 4) ||
            read32(&header, 8) != read32(&data, 8)) fail("extracted image does not match cache: %s", input);
        Buffer cache_header = cache_bytes(&cache, text_segment->address, (uint64_t)header_size + command_bytes);
        uint64_t link_address = 0, link_offset = 0, link_size = 0;
        uint32_t export_offset = 0, export_size = 0, platform = 0, current = 0, compatibility = 0;
        bool identity = false;
        size_t cursor = header_size;
        for (uint32_t part = 0; part < command_count; part++) {
            bounds(&cache_header, cursor, 8);
            uint32_t command = read32(&cache_header, cursor), size = read32(&cache_header, cursor + 4);
            if (size < 8) fail("invalid cache load command");
            bounds(&cache_header, cursor, size);
            if (command == (image.is64 ? 0x19u : 1u) && size >= (image.is64 ? 72u : 56u) &&
                !memcmp(cache_header.data + cursor + 8, "__LINKEDIT\0", 11)) {
                link_address = image.is64 ? read64(&cache_header, cursor + 24) : read32(&cache_header, cursor + 24);
                link_offset = image.is64 ? read64(&cache_header, cursor + 40) : read32(&cache_header, cursor + 32);
                link_size = image.is64 ? read64(&cache_header, cursor + 48) : read32(&cache_header, cursor + 36);
            } else if (command == 0x80000022 || command == 0x22) {
                if (size < 48) fail("truncated cache dyld info");
                export_offset = read32(&cache_header, cursor + 40); export_size = read32(&cache_header, cursor + 44);
            } else if (command == 0x80000033) {
                if (size < 16) fail("truncated cache export command");
                export_offset = read32(&cache_header, cursor + 8); export_size = read32(&cache_header, cursor + 12);
            } else if (command == 0x32) {
                if (size < 24) fail("truncated cache build version");
                platform = read32(&cache_header, cursor + 8);
            } else if (command == 0x25) platform = 2;
            else if (command == 0x2f) platform = 3;
            else if (command == 0x30) platform = 4;
            else if (command == 0xd) {
                if (size < 24) fail("truncated cache dylib identity");
                uint32_t offset = read32(&cache_header, cursor + 8);
                if (offset < 24 || offset >= size || !memchr(cache_header.data + cursor + offset, 0, size - offset) ||
                    strcmp((const char *)cache_header.data + cursor + offset, name)) fail("cache install name mismatch: %s", name);
                current = read32(&cache_header, cursor + 16); compatibility = read32(&cache_header, cursor + 20); identity = true;
            }
            cursor += size;
        }
        if (cursor != cache_header.size || !identity || !export_size || export_offset < link_offset ||
            export_offset - link_offset > link_size || export_size > link_size - (export_offset - link_offset) ||
            export_offset - link_offset > UINT64_MAX - link_address) fail("invalid cache export range: %s", name);
        Buffer trie = cache_bytes(&cache, link_address + export_offset - link_offset, export_size);
        uint8_t *active = calloc(trie.size, 1);
        if (!active) fail("cannot allocate export trie traversal state");
        Json *groups[] = {json_array(), json_array(), json_array()};
        exports(&trie, 0, "", active, json_object(), groups, 0); free(active);
        char *architecture = target(&header, platform);
        Buffer stub = {0};
        char *start = stringf("--- !tapi-tbd\ntbd-version: 4\ntargets: [ %s ]\ninstall-name: ", architecture);
        append(&stub, start); free(start); quoted(&stub, name);
        char *versions = stringf("\ncurrent-version: %u.%u.%u\ncompatibility-version: %u.%u.%u\nexports:\n  - targets: [ %s ]\n",
            current >> 16, (current >> 8) & 255, current & 255,
            compatibility >> 16, (compatibility >> 8) & 255, compatibility & 255, architecture);
        append(&stub, versions); free(versions); free(architecture);
        const char *keys[] = {"symbols", "weak-symbols", "thread-local-symbols"};
        for (unsigned group = 0; group < 3; group++) {
            if (!count(groups[group])) continue;
            char *label = stringf("    %s: [ ", keys[group]); append(&stub, label); free(label);
            for (size_t symbol = 0; symbol < count(groups[group]); symbol++) {
                if (symbol) append(&stub, ", ");
                quoted(&stub, text(item(groups[group], symbol)));
            }
            append(&stub, " ]\n");
        }
        append(&stub, "...\n");
        char *relative = stringf("%s.tbd", name + 1), *output = path_join(argv[2], relative);
        require_output(argv[2], output); write_file(output, &stub, false); push(outputs, json_string(output));
        free(relative); free(output); free(input); buffer_free(&stub); macho_free(&image); buffer_free(&data);
    }
    for (size_t index = 0; index < cache.file_count; index++)
        if (munmap(cache.files[index].bytes.data, cache.files[index].bytes.size)) fail("cannot unmap cache file");
    free(cache.files); free(cache.mappings);
    json_print(outputs);
}
