// SPDX-License-Identifier: MIT
#ifndef MALI_METAL_PANFROST_CONNECTION_H
#define MALI_METAL_PANFROST_CONNECTION_H

#include <mach/mach.h>
#include <stddef.h>
#include <stdint.h>
#include "PanfrostABI.h"

#ifdef __cplusplus
extern "C" {
#endif

struct panfrost_connection {
    mach_port_t port;
};

kern_return_t panfrost_connection_open(struct panfrost_connection *);
kern_return_t panfrost_connection_close(struct panfrost_connection *);
kern_return_t panfrost_connection_parameter(struct panfrost_connection *, uint32_t parameter, uint64_t *value);
kern_return_t panfrost_connection_create_buffer(struct panfrost_connection *, uint32_t bytes,
    uint32_t flags, struct panfrost_client_create_bo *);
kern_return_t panfrost_connection_close_buffer(struct panfrost_connection *, uint32_t handle);
kern_return_t panfrost_connection_import_surface(struct panfrost_connection *, uint32_t surface_id,
    struct panfrost_client_surface *);
kern_return_t panfrost_connection_import_memory(struct panfrost_connection *, void *, size_t,
    struct panfrost_client_memory *);
kern_return_t panfrost_connection_buffer_offset(struct panfrost_connection *, uint32_t handle, uint64_t *address);
kern_return_t panfrost_connection_map_buffer(struct panfrost_connection *, uint32_t handle,
    mach_vm_address_t *address, mach_vm_size_t *size);
kern_return_t panfrost_connection_unmap_buffer(struct panfrost_connection *, uint32_t handle,
    mach_vm_address_t address);
kern_return_t panfrost_connection_submit(struct panfrost_connection *, const struct panfrost_client_submit *);
kern_return_t panfrost_connection_wait_buffer(struct panfrost_connection *, uint32_t handle, int64_t deadline_ns);
kern_return_t panfrost_connection_create_sync(struct panfrost_connection *, uint32_t flags, uint32_t *handle);
kern_return_t panfrost_connection_destroy_sync(struct panfrost_connection *, uint32_t handle);
kern_return_t panfrost_connection_transfer_sync(struct panfrost_connection *, uint32_t source,
    uint32_t destination);
kern_return_t panfrost_connection_wait_sync(struct panfrost_connection *, struct panfrost_client_syncobj_wait *);
kern_return_t panfrost_connection_update_sync(struct panfrost_connection *, const uint32_t *handles,
    uint32_t count, int signal);

#ifdef __cplusplus
}
#endif
#endif
