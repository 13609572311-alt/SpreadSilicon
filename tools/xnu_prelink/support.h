// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "vendor/yyjson/yyjson.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef yyjson_mut_val Json;
typedef struct { uint8_t *data; size_t size, capacity; } Buffer;
typedef struct { uint32_t type; size_t offset, size; } Command;
typedef struct {
    char name[17];
    uint64_t address, size;
    uint32_t file_offset;
    size_t command_offset;
} Section;
typedef struct {
    char name[17];
    uint64_t address, size, file_offset, file_size;
    uint32_t maximum_protection, protection;
    size_t command_offset, section_count;
    Section *sections;
} Segment;
typedef struct {
    Buffer *buffer;
    size_t header;
    uint32_t kind;
    bool is64;
    Command *commands;
    size_t command_count;
    Segment *segments;
    size_t segment_count;
} Macho;
typedef struct { char *name; uint64_t address; bool thumb; } Symbol;
typedef struct { Symbol *by_name, *by_address; size_t count; } Symbols;

extern yyjson_mut_doc *json_arena;
_Noreturn void fail(const char *format, ...);
void *allocate(size_t size);
void *resize(void *memory, size_t size);
void grow(void **data, size_t *capacity, size_t count, size_t element_size);
char *stringf(const char *format, ...);
uint64_t parse_u64(const char *text);
int64_t parse_i64(const char *text);
uint64_t shifted(uint64_t address, int64_t slide);
uint64_t aligned(uint64_t value, uint64_t alignment);
Buffer read_file(const char *path);
void write_file(const char *path, const Buffer *buffer, bool exclusive);
void buffer_size(Buffer *buffer, size_t size);
void buffer_append(Buffer *buffer, const void *data, size_t size);
void buffer_free(Buffer *buffer);
void bounds(const Buffer *buffer, uint64_t offset, uint64_t size);
uint16_t read16(const Buffer *buffer, size_t offset);
uint32_t read32(const Buffer *buffer, size_t offset);
uint64_t read64(const Buffer *buffer, size_t offset);
void write32(Buffer *buffer, size_t offset, uint32_t value);
void write64(Buffer *buffer, size_t offset, uint64_t value);
Json *json_object(void);
Json *json_array(void);
Json *json_string(const char *value);
Json *json_uint(uint64_t value);
Json *json_int(int64_t value);
Json *json_bool(bool value);
Json *json_copy(Json *value);
Json *json_read(const char *path, bool clang_record);
Json *json_parse(const char *data, size_t size);
void json_write(const char *path, Json *value);
void json_print(Json *value);
Json *get(Json *object, const char *key);
Json *required(Json *object, const char *key);
void put(Json *object, const char *key, Json *value);
void push(Json *array, Json *value);
const char *text(Json *value);
uint64_t number(Json *value);
int64_t signed_number(Json *value);
bool truth(Json *value);
size_t count(Json *value);
Json *item(Json *array, size_t index);
Buffer binary(Json *value);
Json *binary_json(const void *data, size_t size);
Json *plist_read(const void *data, size_t size);
Buffer plist_write(Json *value);
char *path_parent(const char *path);
char *path_join(const char *base, const char *path);
char *path_absolute(const char *base, const char *path);
void mkdir_parents(const char *path);
void require_output(const char *base, const char *path);
char *replace_text(const char *input, const char *old, const char *replacement);
char *format_text(const char *input, Json *context);
Json *format_array(Json *input, Json *context);
void print_arguments(Json *arguments);

Macho macho_parse(Buffer *buffer, size_t header);
void macho_free(Macho *image);
Segment *segment_named(const Macho *image, const char *name);
size_t mapped_offset(const Macho *image, uint64_t address, uint64_t size);
bool contains(const Segment *segment, uint64_t address, uint64_t size, bool file_backed);
bool image_contains(const Macho *image, uint64_t address);
Symbols symbols_read(const Macho *image);
void symbols_free(Symbols *symbols);
uint64_t symbol_address(const Symbols *symbols, const char *name);
const Symbol *symbols_at(const Symbols *symbols, uint64_t address, size_t *length);
bool symbol_has_name(const Symbols *symbols, uint64_t address, const char *name);
uint64_t bind_symbol(uint64_t address, const Symbols *kernelcache, const Symbols *base_kernel);
char *macho_uuid(const Macho *image);
Json *macho_json(const Macho *image);
bool pc_relative(uint32_t word, uint64_t pc, uint64_t *target, bool *page, bool *branch);

void configuration_command(int argc, char **argv);
void prelink_command(int argc, char **argv);
void kext_command(int argc, char **argv);
void cache_stubs_command(int argc, char **argv);
void trustcache_command(int argc, char **argv);
