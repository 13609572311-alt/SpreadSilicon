// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "prelink.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    Module *module;
    uint64_t begin, end;
    const char *kind;
    bool declared;
} LiteralPool;

// Executable sections can contain complete assembler-emitted constant tables.
static const uint32_t sha256_constants[] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

Json *instruction_inventory(const Buffer *data, const Macho *parent, Module **modules, size_t module_count, Json *inline_data)
{
    LiteralPool *pools = NULL;
    size_t pool_count = 0, pool_capacity = 0;
    for (size_t index = 0; index < count(inline_data); index++) {
        Json *definition = item(inline_data, index);
        const char *identifier = text(required(definition, "module"));
        Module *module = NULL;
        for (size_t selected = 0; selected < module_count; selected++)
            if (!strcmp(modules[selected]->identifier, identifier)) module = modules[selected];
        uint64_t address = number(required(definition, "address")), size = number(required(definition, "size"));
        const char *kind = text(required(definition, "kind"));
        if (!module || !*kind || address % 4 || !size || size % 4 || size > UINT64_MAX - address)
            fail("invalid declared inline data pool");
        size_t matches = 0;
        for (size_t segment_index = 0; segment_index < module->image.segment_count; segment_index++) {
            Segment *segment = &module->image.segments[segment_index];
            if (!strcmp(segment->name, "__TEXT_EXEC") && contains(segment, address, size, true)) matches++;
        }
        if (matches != 1) fail("inline data pool is outside its executable component");
        for (size_t previous = 0; previous < pool_count; previous++)
            if (pools[previous].module == module && address < pools[previous].end && pools[previous].begin < address + size)
                fail("overlapping declared inline data pools");
        grow((void **)&pools, &pool_capacity, pool_count + 1, sizeof(LiteralPool));
        pools[pool_count++] = (LiteralPool){module, address, address + size, kind, true};
    }
    uint8_t sha[256] = {0}, inflate[528] = {0}, adler[40] = {0};
    Buffer sha_buffer = {sha, sizeof(sha), sizeof(sha)}, adler_buffer = {adler, sizeof(adler), sizeof(adler)};
    for (size_t index = 0; index < 64; index++) write32(&sha_buffer, index * 4, sha256_constants[index]);
    for (unsigned distance = 1; distance < 16; distance++)
        for (unsigned index = 0; index < 32; index++) inflate[distance * 32 + index] = (uint8_t)(index % distance);
    const uint8_t strides[] = {32,32,32,30,16,30,30,28,16,27,30,22,24,26,28,30};
    memcpy(inflate + 512, strides, sizeof(strides));
    for (unsigned index = 0; index < 32; index++) adler[index] = (uint8_t)(32 - index);
    write32(&adler_buffer, 32, 65521);
    write32(&adler_buffer, 36, 0x80078071);
    struct { const char *kind; const uint8_t *data; size_t size; } patterns[] = {
        {"sha256-round-constants", sha, sizeof(sha)},
        {"inflate-repeat-tables", inflate, sizeof(inflate)},
        {"adler32-vector-constants", adler, sizeof(adler)}
    };
    uint64_t instructions = 0;
    Json *known = json_array();
    for (size_t selected = 0; selected < module_count; selected++) {
        Module *module = modules[selected];
        for (size_t segment_index = 0; segment_index < module->image.segment_count; segment_index++) {
            Segment *segment = &module->image.segments[segment_index];
            if (strcmp(segment->name, "__TEXT_EXEC") || !segment->file_size) continue;
            size_t file_offset = mapped_offset(parent, segment->address, segment->file_size);
            for (size_t pattern = 0; pattern < sizeof(patterns) / sizeof(*patterns); pattern++) {
                if (patterns[pattern].size > segment->file_size) continue;
                for (size_t offset = 0; offset <= segment->file_size - patterns[pattern].size; offset += 4) {
                    if (memcmp(data->data + file_offset + offset, patterns[pattern].data, patterns[pattern].size)) continue;
                    grow((void **)&pools, &pool_capacity, pool_count + 1, sizeof(LiteralPool));
                    uint64_t address = segment->address + offset;
                    pools[pool_count++] = (LiteralPool){module, address, address + patterns[pattern].size, patterns[pattern].kind, false};
                }
            }
            for (uint64_t offset = 0; segment->file_size - offset >= 4; offset += 4) {
                uint64_t pc = segment->address + offset;
                bool literal = false;
                for (size_t pool = 0; pool < pool_count; pool++)
                    if (pools[pool].module == module && pools[pool].begin <= pc && pc < pools[pool].end) literal = true;
                if (literal) continue;
                uint64_t target;
                bool page, branch;
                if (!pc_relative(read32(data, file_offset + (size_t)offset), pc, &target, &page, &branch)) continue;
                for (size_t pool = 0; pool < pool_count; pool++)
                    if (branch && pools[pool].declared && pools[pool].begin <= target && target < pools[pool].end)
                        fail("control flow enters declared inline data: 0x%" PRIx64, pc);
                bool internal = false;
                for (size_t destination = 0; destination < module_count; destination++) {
                    Macho *image = &modules[destination]->image;
                    for (size_t part = 0; part < image->segment_count; part++) {
                        Segment *extent = &image->segments[part];
                        if (!extent->size || !strcmp(extent->name, "__LINKEDIT")) continue;
                        if (page) {
                            if ((extent->address & ~UINT64_C(4095)) <= target && target < aligned(extent->address + extent->size, 4096)) internal = true;
                        } else if (contains(extent, target, 1, false)) internal = true;
                    }
                }
                if (!internal) fail("external PC-relative encoding at 0x%" PRIx64, pc);
                instructions++;
            }
        }
    }
    for (size_t index = 0; index < pool_count; index++) {
        Json *entry = json_object();
        put(entry, "module", json_string(pools[index].module->identifier));
        put(entry, "va", json_uint(pools[index].begin));
        put(entry, "size", json_uint(pools[index].end - pools[index].begin));
        put(entry, "kind", json_string(pools[index].kind));
        push(known, entry);
    }
    free(pools);
    Json *result = json_object();
    put(result, "pc_relative_encodings_preserved", json_uint(instructions));
    put(result, "known_inline_data", known);
    put(result, "register_dataflow_qualified", json_bool(false));
    return result;
}
