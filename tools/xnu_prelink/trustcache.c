// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "support.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/random.h>

typedef struct { uint8_t hash[20], type, flags; } TrustEntry;
_Static_assert(sizeof(TrustEntry) == 22, "version-1 trust cache entry ABI");

static unsigned hex_digit(char value)
{
    if (value >= '0' && value <= '9') return (unsigned)(value - '0');
    if (value >= 'a' && value <= 'f') return (unsigned)(value - 'a') + 10;
    if (value >= 'A' && value <= 'F') return (unsigned)(value - 'A') + 10;
    fail("invalid cdhash hexadecimal digit");
}

static int compare_entry(const void *left, const void *right)
{
    return memcmp(((const TrustEntry *)left)->hash, ((const TrustEntry *)right)->hash, 20);
}

void trustcache_command(int argc, char **argv)
{
    if (argc < 4 || (argc & 1)) fail("trustcache-add INPUT OUTPUT CDHASH HASH_TYPE [CDHASH HASH_TYPE ...]");
    Buffer input = read_file(argv[0]);
    bounds(&input, 0, 32);
    if (read32(&input, 0) != 1 || read32(&input, 4) != 8 || read32(&input, 8) != 1)
        fail("trustcache-add requires one version-1 cache in the bootloader container");
    uint32_t input_count = read32(&input, 28);
    if (input_count > (input.size - 32) / 22 || input.size != 32 + (uint64_t)input_count * 22)
        fail("invalid version-1 trust cache size");
    size_t added = (size_t)(argc - 2) / 2;
    if (added > UINT32_MAX - input_count || input_count + added > (SIZE_MAX - 32) / sizeof(TrustEntry))
        fail("trust cache entry count overflow");
    size_t total = input_count;
    TrustEntry *entries = allocate((input_count + added) * sizeof(*entries));
    for (uint32_t index = 0; index < input_count; index++) {
        memcpy(&entries[index], input.data + 32 + (size_t)index * 22, sizeof(*entries));
        if (entries[index].type < 1 || entries[index].type > 4 ||
            (index && compare_entry(&entries[index - 1], &entries[index]) > 0))
            fail("invalid version-1 trust cache entry");
    }
    for (int argument = 2; argument < argc; argument += 2) {
        if (strlen(argv[argument]) != 40) fail("cdhash must contain 40 hexadecimal digits");
        TrustEntry entry = {0};
        for (unsigned byte = 0; byte < 20; byte++)
            entry.hash[byte] = (uint8_t)((hex_digit(argv[argument][2 * byte]) << 4) | hex_digit(argv[argument][2 * byte + 1]));
        uint64_t type = parse_u64(argv[argument + 1]);
        if (type < 1 || type > 4) fail("invalid CodeDirectory hash type");
        entry.type = (uint8_t)type;
        bool present = false;
        for (size_t index = 0; index < total; index++) {
            if (!memcmp(entries[index].hash, entry.hash, 20)) {
                if (entries[index].type != entry.type) fail("cdhash has a conflicting hash type");
                present = true;
                break;
            }
        }
        if (!present) entries[total++] = entry;
    }
    qsort(entries, total, sizeof(*entries), compare_entry);
    Buffer output = {0};
    buffer_size(&output, 32 + total * sizeof(*entries));
    memcpy(output.data, input.data, 32);
    write32(&output, 28, (uint32_t)total);
    memcpy(output.data + 32, entries, total * sizeof(*entries));
    // A cache UUID identifies its contents; use a new identity whenever entries change.
    if (total != input_count) {
        if (getentropy(output.data + 12, 16)) fail("cannot generate a trust cache UUID");
        output.data[18] = (output.data[18] & 15) | 0x40;
        output.data[20] = (output.data[20] & 63) | 0x80;
    }
    write_file(argv[1], &output, false);
    Json *report = json_object();
    put(report, "entries", json_uint(total));
    put(report, "added", json_uint(total - input_count));
    put(report, "output", json_string(argv[1]));
    json_print(report);
    free(entries); buffer_free(&input); buffer_free(&output);
}
