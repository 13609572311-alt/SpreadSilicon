// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "support.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

yyjson_mut_doc *json_arena;

_Noreturn void fail(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
    fputc('\n', stderr);
    exit(EXIT_FAILURE);
}

void *allocate(size_t size)
{
    void *memory = calloc(1, size ? size : 1);
    if (!memory) fail("allocation failed: %zu bytes", size);
    return memory;
}

void *resize(void *memory, size_t size)
{
    void *result = realloc(memory, size ? size : 1);
    if (!result) fail("allocation failed: %zu bytes", size);
    return result;
}

void grow(void **data, size_t *capacity, size_t count, size_t element_size)
{
    if (count <= *capacity) return;
    size_t next = *capacity ? *capacity : 16;
    while (next < count) {
        if (next > SIZE_MAX / 2) fail("array extent overflow");
        next *= 2;
    }
    if (next > SIZE_MAX / element_size) fail("array size overflow");
    *data = resize(*data, next * element_size);
    *capacity = next;
}

char *stringf(const char *format, ...)
{
    va_list arguments, copy;
    va_start(arguments, format);
    va_copy(copy, arguments);
    int size = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (size < 0) fail("string formatting failed");
    char *result = allocate((size_t)size + 1);
    vsnprintf(result, (size_t)size + 1, format, arguments);
    va_end(arguments);
    return result;
}

uint64_t parse_u64(const char *input)
{
    while (isspace((unsigned char)*input)) input++;
    char *end;
    errno = 0;
    uint64_t result = strtoull(input, &end, 0);
    while (isspace((unsigned char)*end)) end++;
    if (errno || !*input || *input == '-' || *end) fail("invalid unsigned integer: %s", input);
    return result;
}

int64_t parse_i64(const char *input)
{
    while (isspace((unsigned char)*input)) input++;
    char *end;
    errno = 0;
    int64_t result = strtoll(input, &end, 0);
    while (isspace((unsigned char)*end)) end++;
    if (errno || !*input || *end) fail("invalid signed integer: %s", input);
    return result;
}

uint64_t shifted(uint64_t address, int64_t slide)
{
    if (slide >= 0) {
        if ((uint64_t)slide > UINT64_MAX - address) fail("address slide overflow");
        return address + (uint64_t)slide;
    }
    uint64_t magnitude = (uint64_t)(-(slide + 1)) + 1;
    if (magnitude > address) fail("address slide underflow");
    return address - magnitude;
}

uint64_t aligned(uint64_t value, uint64_t alignment)
{
    if (!alignment || (alignment & (alignment - 1)) || value > UINT64_MAX - (alignment - 1))
        fail("invalid alignment or overflowing extent");
    return (value + alignment - 1) & ~(alignment - 1);
}

void buffer_size(Buffer *buffer, size_t size)
{
    grow((void **)&buffer->data, &buffer->capacity, size, 1);
    if (size > buffer->size) memset(buffer->data + buffer->size, 0, size - buffer->size);
    buffer->size = size;
}

void buffer_append(Buffer *buffer, const void *data, size_t size)
{
    size_t offset = buffer->size;
    if (size > SIZE_MAX - offset) fail("buffer extent overflow");
    buffer_size(buffer, offset + size);
    if (size) memcpy(buffer->data + offset, data, size);
}

void buffer_free(Buffer *buffer)
{
    free(buffer->data);
    *buffer = (Buffer){0};
}

Buffer read_file(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (!file) fail("%s: %s", path, strerror(errno));
    struct stat info;
    if (fstat(fileno(file), &info) || info.st_size < 0 || (uintmax_t)info.st_size > SIZE_MAX)
        fail("%s: invalid file size", path);
    Buffer result = {0};
    buffer_size(&result, (size_t)info.st_size);
    if (fread(result.data, 1, result.size, file) != result.size || fclose(file))
        fail("%s: read failed", path);
    return result;
}

void mkdir_parents(const char *path)
{
    char *copy = strdup(path);
    if (!copy) fail("allocation failed");
    for (char *cursor = copy + 1; *cursor; cursor++) {
        if (*cursor != '/') continue;
        *cursor = '\0';
        if (mkdir(copy, 0755) && errno != EEXIST) fail("%s: %s", copy, strerror(errno));
        *cursor = '/';
    }
    free(copy);
}

void write_file(const char *path, const Buffer *buffer, bool exclusive)
{
    mkdir_parents(path);
    int fd = open(path, O_WRONLY | O_CREAT | (exclusive ? O_EXCL : O_TRUNC), 0644);
    if (fd == -1) fail("%s: %s", path, strerror(errno));
    size_t done = 0;
    while (done < buffer->size) {
        ssize_t written = write(fd, buffer->data + done, buffer->size - done);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) fail("%s: write failed: %s", path, strerror(errno));
        done += (size_t)written;
    }
    if (close(fd)) fail("%s: close failed", path);
}

void bounds(const Buffer *buffer, uint64_t offset, uint64_t size)
{
    if (offset > buffer->size || size > buffer->size - offset)
        fail("file extent outside image: 0x%" PRIx64 "+0x%" PRIx64, offset, size);
}

uint16_t read16(const Buffer *buffer, size_t offset)
{
    bounds(buffer, offset, 2);
    return (uint16_t)(buffer->data[offset] | (uint16_t)buffer->data[offset + 1] << 8);
}

uint32_t read32(const Buffer *buffer, size_t offset)
{
    bounds(buffer, offset, 4);
    uint32_t value = 0;
    for (unsigned index = 0; index < 4; index++) value |= (uint32_t)buffer->data[offset + index] << (index * 8);
    return value;
}

uint64_t read64(const Buffer *buffer, size_t offset)
{
    bounds(buffer, offset, 8);
    return read32(buffer, offset) | (uint64_t)read32(buffer, offset + 4) << 32;
}

void write32(Buffer *buffer, size_t offset, uint32_t value)
{
    bounds(buffer, offset, 4);
    for (unsigned index = 0; index < 4; index++) buffer->data[offset + index] = (uint8_t)(value >> (index * 8));
}

void write64(Buffer *buffer, size_t offset, uint64_t value)
{
    bounds(buffer, offset, 8);
    write32(buffer, offset, (uint32_t)value);
    write32(buffer, offset + 4, (uint32_t)(value >> 32));
}

Json *json_object(void) { return yyjson_mut_obj(json_arena); }
Json *json_array(void) { return yyjson_mut_arr(json_arena); }
Json *json_string(const char *value) { return yyjson_mut_strcpy(json_arena, value); }
Json *json_uint(uint64_t value) { return yyjson_mut_uint(json_arena, value); }
Json *json_int(int64_t value) { return yyjson_mut_sint(json_arena, value); }
Json *json_bool(bool value) { return yyjson_mut_bool(json_arena, value); }
Json *json_copy(Json *value) { return yyjson_mut_val_mut_copy(json_arena, value); }
Json *get(Json *object, const char *key) { return yyjson_mut_obj_get(object, key); }
Json *item(Json *array, size_t index) { return yyjson_mut_arr_get(array, index); }

Json *required(Json *object, const char *key)
{
    Json *value = get(object, key);
    if (!value) fail("missing JSON member: %s", key);
    return value;
}

void put(Json *object, const char *key, Json *value)
{
    if (!value || !yyjson_mut_obj_put(object, json_string(key), value)) fail("JSON object insertion failed: %s", key);
}

void push(Json *array, Json *value)
{
    if (!value || !yyjson_mut_arr_append(array, value)) fail("JSON array insertion failed");
}

const char *text(Json *value)
{
    const char *result = yyjson_mut_get_str(value);
    if (!result) fail("expected JSON string");
    return result;
}

uint64_t number(Json *value)
{
    if (yyjson_mut_is_str(value)) return parse_u64(text(value));
    if (yyjson_mut_is_uint(value)) return yyjson_mut_get_uint(value);
    if (yyjson_mut_is_sint(value) && yyjson_mut_get_sint(value) >= 0) return (uint64_t)yyjson_mut_get_sint(value);
    fail("expected unsigned 64-bit integer");
}

int64_t signed_number(Json *value)
{
    if (yyjson_mut_is_str(value)) return parse_i64(text(value));
    if (yyjson_mut_is_sint(value)) return yyjson_mut_get_sint(value);
    if (yyjson_mut_is_uint(value) && yyjson_mut_get_uint(value) <= INT64_MAX) return (int64_t)yyjson_mut_get_uint(value);
    fail("expected signed 64-bit integer");
}

bool truth(Json *value) { return yyjson_mut_is_true(value); }

size_t count(Json *value)
{
    if (yyjson_mut_is_arr(value)) return yyjson_mut_arr_size(value);
    if (yyjson_mut_is_obj(value)) return yyjson_mut_obj_size(value);
    if (!value) return 0;
    fail("expected JSON array or object");
}

Json *json_parse(const char *data, size_t size)
{
    yyjson_read_err error;
    yyjson_doc *document = yyjson_read_opts((char *)data, size, 0, NULL, &error);
    if (!document) fail("JSON at byte %zu: %s", error.pos, error.msg);
    Json *result = yyjson_val_mut_copy(json_arena, yyjson_doc_get_root(document));
    yyjson_doc_free(document);
    if (!result) fail("JSON allocation failed");
    return result;
}

Json *json_read(const char *path, bool clang_record)
{
    Buffer buffer = read_file(path);
    while (buffer.size && isspace(buffer.data[buffer.size - 1])) buffer.size--;
    if (clang_record && buffer.size && buffer.data[buffer.size - 1] == ',') buffer.size--;
    Json *result = json_parse((char *)buffer.data, buffer.size);
    buffer_free(&buffer);
    return result;
}

void json_write(const char *path, Json *value)
{
    size_t size;
    char *data = yyjson_mut_val_write(value, YYJSON_WRITE_PRETTY_TWO_SPACES, &size);
    if (!data) fail("JSON serialization failed");
    Buffer buffer = {0};
    buffer_append(&buffer, data, size);
    buffer_append(&buffer, "\n", 1);
    write_file(path, &buffer, false);
    buffer_free(&buffer);
    free(data);
}

void json_print(Json *value)
{
    char *data = yyjson_mut_val_write(value, 0, NULL);
    if (!data) fail("JSON serialization failed");
    puts(data);
    free(data);
}

char *path_parent(const char *path)
{
    char *copy = strdup(path);
    if (!copy) fail("allocation failed");
    char *slash = strrchr(copy, '/');
    if (!slash) { free(copy); return strdup("."); }
    slash[slash == copy ? 1 : 0] = '\0';
    return copy;
}

char *path_join(const char *base, const char *path)
{
    return *path == '/' ? strdup(path) : stringf("%s/%s", base, path);
}

char *path_absolute(const char *base, const char *path)
{
    char *joined = path_join(base, path);
    char *resolved = realpath(joined, NULL);
    if (resolved) { free(joined); return resolved; }
    if (errno != ENOENT) fail("%s: %s", joined, strerror(errno));
    char *parent = path_parent(joined);
    if (!strcmp(parent, joined)) fail("cannot resolve path: %s", joined);
    const char *name = strrchr(joined, '/');
    name = name ? name + 1 : joined;
    char *parent_resolved = path_absolute("/", parent);
    if (!*name || !strcmp(name, ".")) resolved = strdup(parent_resolved);
    else if (!strcmp(name, "..")) resolved = path_parent(parent_resolved);
    else {
        char *candidate = path_join(parent_resolved, name);
        resolved = realpath(candidate, NULL);
        if (!resolved) {
            if (errno != ENOENT) fail("%s: %s", candidate, strerror(errno));
            resolved = candidate;
        } else free(candidate);
    }
    free(parent_resolved);
    free(parent);
    free(joined);
    return resolved;
}

void require_output(const char *base, const char *path)
{
    char *resolved_base = path_absolute("/", base), *resolved = path_absolute("/", path);
    size_t size = strlen(resolved_base);
    if (strncmp(resolved_base, resolved, size) || resolved[size] != '/' || !resolved[size + 1])
        fail("generated path outside output directory: %s", path);
    free(resolved_base);
    free(resolved);
}

char *replace_text(const char *input, const char *old, const char *replacement)
{
    size_t old_size = strlen(old), new_size = strlen(replacement);
    if (!old_size) fail("empty replacement pattern");
    Buffer result = {0};
    const char *cursor = input, *match;
    while ((match = strstr(cursor, old))) {
        buffer_append(&result, cursor, (size_t)(match - cursor));
        buffer_append(&result, replacement, new_size);
        cursor = match + old_size;
    }
    buffer_append(&result, cursor, strlen(cursor) + 1);
    return (char *)result.data;
}

char *format_text(const char *input, Json *context)
{
    Buffer result = {0};
    for (const char *cursor = input; *cursor;) {
        if (*cursor != '{') { buffer_append(&result, cursor++, 1); continue; }
        const char *end = strchr(cursor + 1, '}');
        if (!end) fail("unterminated configuration placeholder: %s", input);
        char *key = strndup(cursor + 1, (size_t)(end - cursor - 1));
        Json *value = required(context, key);
        const char *replacement;
        char *encoded = NULL;
        if (yyjson_mut_is_str(value)) replacement = text(value);
        else { encoded = yyjson_mut_val_write(value, 0, NULL); replacement = encoded; }
        if (!replacement) fail("configuration value cannot be formatted: %s", key);
        buffer_append(&result, replacement, strlen(replacement));
        free(encoded);
        free(key);
        cursor = end + 1;
    }
    buffer_append(&result, "", 1);
    return (char *)result.data;
}

Json *format_array(Json *input, Json *context)
{
    Json *result = json_array();
    for (size_t index = 0; index < count(input); index++) {
        char *value = format_text(text(item(input, index)), context);
        push(result, json_string(value));
        free(value);
    }
    return result;
}

void print_arguments(Json *arguments)
{
    for (size_t index = 0; index < count(arguments); index++) {
        const char *value = text(item(arguments, index));
        if (fwrite(value, 1, strlen(value) + 1, stdout) != strlen(value) + 1) fail("argument output failed");
    }
}
