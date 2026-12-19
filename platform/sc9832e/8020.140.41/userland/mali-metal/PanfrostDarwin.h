// SPDX-License-Identifier: MIT
#ifndef MALI_METAL_PANFROST_DARWIN_H
#define MALI_METAL_PANFROST_DARWIN_H

#include <sys/mman.h>
#include <stdbool.h>
#include <unistd.h>
#include "PanfrostABI.h"

#ifdef __cplusplus
extern "C" {
#endif
int panfrost_darwin_close(int fd);
void *panfrost_darwin_mmap(void *, size_t, int, int, int, off_t);
int panfrost_darwin_munmap(void *, size_t);
bool panfrost_darwin_shader_cache_path(char *, size_t);
int panfrost_darwin_import_surface(int fd, uint32_t id, struct panfrost_client_surface *);
int panfrost_darwin_import_memory(int fd, void *, size_t, struct panfrost_client_memory *);
#ifdef __cplusplus
}
#endif

#ifndef PANFROST_DARWIN_IMPLEMENTATION
#define close panfrost_darwin_close
#define mmap panfrost_darwin_mmap
#define munmap panfrost_darwin_munmap
#endif
#endif
