// SPDX-License-Identifier: MIT
#ifndef SC9832E_PANFROST_ABI_H
#define SC9832E_PANFROST_ABI_H
#include <stdint.h>

enum panfrost_client_type { PANFROST_CLIENT_DEVICE = 1, PANFROST_CLIENT_SHARED = 2 };

enum panfrost_client_method {
    PANFROST_CLIENT_GEM_CLOSE = 0x09,
    PANFROST_CLIENT_SUBMIT = 0x40,
    PANFROST_CLIENT_WAIT_BO = 0x41,
    PANFROST_CLIENT_CREATE_BO = 0x42,
    PANFROST_CLIENT_MMAP_BO = 0x43,
    PANFROST_CLIENT_GET_PARAM = 0x44,
    PANFROST_CLIENT_GET_BO_OFFSET = 0x45,
    PANFROST_CLIENT_SYNCOBJ_CREATE = 0xbf,
    PANFROST_CLIENT_SYNCOBJ_DESTROY = 0xc0,
    PANFROST_CLIENT_SYNCOBJ_WAIT = 0xc3,
    PANFROST_CLIENT_SYNCOBJ_RESET = 0xc4,
    PANFROST_CLIENT_SYNCOBJ_SIGNAL = 0xc5,
    PANFROST_CLIENT_SYNCOBJ_TRANSFER = 0xcc,
    PANFROST_CLIENT_IMPORT_SURFACE = 0x100,
    PANFROST_CLIENT_IMPORT_MEMORY = 0x101
};

enum panfrost_client_memory_flags {
    PANFROST_CLIENT_MEMORY_READ_ONLY = 1u << 0
};

enum panfrost_client_surface_flags {
    PANFROST_CLIENT_SURFACE_READ_ONLY = 1u << 0
};

struct panfrost_client_create_bo {
    uint32_t size, flags, handle, pad;
    uint64_t offset;
};

struct panfrost_client_submit {
    uint64_t jc, in_syncs;
    uint32_t in_sync_count, out_sync;
    uint64_t bo_handles;
    uint32_t bo_handle_count, requirements;
};

struct panfrost_client_wait_bo {
    uint32_t handle, pad;
    int64_t timeout_ns;
};

struct panfrost_client_syncobj_create { uint32_t handle, flags; };
struct panfrost_client_syncobj_array { uint64_t handles; uint32_t count, pad; };
struct panfrost_client_syncobj_transfer { uint32_t source, destination, flags, pad; };
struct panfrost_client_syncobj_wait {
    uint64_t handles;
    int64_t timeout_ns;
    uint32_t count, flags, first_signaled, pad;
    uint64_t deadline_ns;
};

struct panfrost_client_get_param {
    uint32_t param, pad;
    uint64_t value;
};

struct panfrost_client_bo_offset {
    uint32_t handle, flags;
    uint64_t offset;
};

struct panfrost_client_gem_close {
    uint32_t handle, pad;
};

struct panfrost_client_surface {
    uint32_t surface_id, handle;
    uint64_t size, offset;
    uint32_t data_offset, stride, width, height, format, planes;
    uint32_t flags, pad;
};

struct panfrost_client_memory {
    uint64_t address, size, offset;
    uint32_t handle, flags;
};

#if defined(__cplusplus)
static_assert(sizeof(panfrost_client_create_bo) == 24, "Panfrost CREATE_BO ABI");
static_assert(sizeof(panfrost_client_get_param) == 16, "Panfrost GET_PARAM ABI");
static_assert(sizeof(panfrost_client_bo_offset) == 16, "Panfrost BO offset ABI");
static_assert(sizeof(panfrost_client_submit) == 40, "Panfrost SUBMIT ABI");
static_assert(sizeof(panfrost_client_syncobj_wait) == 40, "Panfrost SYNCOBJ_WAIT ABI");
static_assert(sizeof(panfrost_client_surface) == 56, "Panfrost IOSurface ABI");
static_assert(sizeof(panfrost_client_memory) == 32, "Panfrost user memory ABI");
static_assert(sizeof(panfrost_client_syncobj_transfer) == 16, "Panfrost sync transfer ABI");
#else
_Static_assert(sizeof(struct panfrost_client_create_bo) == 24, "Panfrost CREATE_BO ABI");
_Static_assert(sizeof(struct panfrost_client_get_param) == 16, "Panfrost GET_PARAM ABI");
_Static_assert(sizeof(struct panfrost_client_bo_offset) == 16, "Panfrost BO offset ABI");
_Static_assert(sizeof(struct panfrost_client_submit) == 40, "Panfrost SUBMIT ABI");
_Static_assert(sizeof(struct panfrost_client_syncobj_wait) == 40, "Panfrost SYNCOBJ_WAIT ABI");
_Static_assert(sizeof(struct panfrost_client_surface) == 56, "Panfrost IOSurface ABI");
_Static_assert(sizeof(struct panfrost_client_memory) == 32, "Panfrost user memory ABI");
_Static_assert(sizeof(struct panfrost_client_syncobj_transfer) == 16, "Panfrost sync transfer ABI");
#endif
#endif
