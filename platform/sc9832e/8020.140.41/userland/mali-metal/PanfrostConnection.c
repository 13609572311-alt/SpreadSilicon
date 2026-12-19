// SPDX-License-Identifier: MIT
#include "PanfrostConnection.h"
#include <CoreFoundation/CoreFoundation.h>

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t main_port, CFDictionaryRef matching);
extern kern_return_t IOObjectRelease(mach_port_t object);
extern kern_return_t IOServiceOpen(mach_port_t service, task_port_t task, uint32_t type, mach_port_t *connection);
extern kern_return_t IOServiceClose(mach_port_t connection);
extern kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector,
    const uint64_t *input, uint32_t input_count, const void *input_struct, size_t input_struct_size,
    uint64_t *output, uint32_t *output_count, void *output_struct, size_t *output_struct_size);
extern kern_return_t IOConnectMapMemory64(mach_port_t connection, uint32_t memory_type, task_port_t task,
    mach_vm_address_t *address, mach_vm_size_t *size, uint32_t options);
extern kern_return_t IOConnectUnmapMemory64(mach_port_t connection, uint32_t memory_type, task_port_t task,
    mach_vm_address_t address);

kern_return_t panfrost_connection_open(struct panfrost_connection *connection)
{
    if (!connection || connection->port != MACH_PORT_NULL) { return KERN_INVALID_ARGUMENT; }
    CFMutableDictionaryRef matching = IOServiceMatching("SC9832EPanfrost");
    if (!matching) { return KERN_RESOURCE_SHORTAGE; }
    mach_port_t service = IOServiceGetMatchingService(MACH_PORT_NULL, matching);
    if (service == MACH_PORT_NULL) { return KERN_FAILURE; }
    kern_return_t result = IOServiceOpen(service, mach_task_self(), PANFROST_CLIENT_DEVICE, &connection->port);
    IOObjectRelease(service);
    if (result != KERN_SUCCESS) { connection->port = MACH_PORT_NULL; }
    return result;
}

kern_return_t panfrost_connection_close(struct panfrost_connection *connection)
{
    if (!connection || connection->port == MACH_PORT_NULL) { return KERN_INVALID_ARGUMENT; }
    kern_return_t result = IOServiceClose(connection->port);
    if (result == KERN_SUCCESS) { connection->port = MACH_PORT_NULL; }
    return result;
}

kern_return_t panfrost_connection_parameter(struct panfrost_connection *connection, uint32_t parameter,
                                            uint64_t *value)
{
    if (!connection || !connection->port || !value) { return KERN_INVALID_ARGUMENT; }
    struct panfrost_client_get_param request = {.param = parameter}, response = {0};
    size_t size = sizeof(response);
    kern_return_t result = IOConnectCallMethod(connection->port, PANFROST_CLIENT_GET_PARAM, NULL, 0,
        &request, sizeof(request), NULL, NULL, &response, &size);
    if (result != KERN_SUCCESS) { return result; }
    if (size != sizeof(response) || response.param != parameter || response.pad) { return KERN_FAILURE; }
    *value = response.value;
    return KERN_SUCCESS;
}

kern_return_t panfrost_connection_create_buffer(struct panfrost_connection *connection, uint32_t bytes,
    uint32_t flags, struct panfrost_client_create_bo *buffer)
{
    uint32_t alignment = (flags & 2) ? 2 * 1024 * 1024 : 4096;
    if (!connection || !connection->port || !buffer || !bytes || bytes > UINT32_MAX - (alignment - 1) ||
        (flags & ~3U) || ((flags & 2) && !(flags & 1))) {
        return KERN_INVALID_ARGUMENT;
    }
    struct panfrost_client_create_bo request = {.size = bytes, .flags = flags}, response = {0};
    size_t size = sizeof(response);
    kern_return_t result = IOConnectCallMethod(connection->port, PANFROST_CLIENT_CREATE_BO, NULL, 0,
        &request, sizeof(request), NULL, NULL, &response, &size);
    if (result != KERN_SUCCESS) { return result; }
    if (size != sizeof(response) || !response.handle || response.pad || response.flags != flags ||
        response.size != ((bytes + alignment - 1) & ~(alignment - 1)) ||
        (response.offset & (alignment - 1)) || !response.offset) {
        return KERN_FAILURE;
    }
    *buffer = response;
    return KERN_SUCCESS;
}

kern_return_t panfrost_connection_close_buffer(struct panfrost_connection *connection, uint32_t handle)
{
    if (!connection || !connection->port || !handle) { return KERN_INVALID_ARGUMENT; }
    struct panfrost_client_gem_close request = {.handle = handle};
    return IOConnectCallMethod(connection->port, PANFROST_CLIENT_GEM_CLOSE, NULL, 0,
        &request, sizeof(request), NULL, NULL, NULL, NULL);
}

kern_return_t panfrost_connection_import_surface(struct panfrost_connection *connection, uint32_t id,
    struct panfrost_client_surface *surface)
{
    if (!connection || !connection->port || !id || !surface) { return KERN_INVALID_ARGUMENT; }
    struct panfrost_client_surface request = {.surface_id = id}, response = {0};
    size_t size = sizeof(response);
    kern_return_t result = IOConnectCallMethod(connection->port, PANFROST_CLIENT_IMPORT_SURFACE, NULL, 0,
        &request, sizeof(request), NULL, NULL, &response, &size);
    if (result != KERN_SUCCESS) { return result; }
    if (size != sizeof(response) || response.surface_id != id || !response.handle || !response.size ||
        !response.offset || (response.offset & 4095) || (response.size & 4095) ||
        (response.flags & ~PANFROST_CLIENT_SURFACE_READ_ONLY) ||
        response.pad ||
        !response.width || !response.height || (!response.planes && (!response.stride ||
        response.data_offset + (uint64_t)response.stride * response.height > response.size))) { return KERN_FAILURE; }
    *surface = response;
    return KERN_SUCCESS;
}

kern_return_t panfrost_connection_buffer_offset(struct panfrost_connection *connection, uint32_t handle,
                                                uint64_t *address)
{
    if (!connection || !connection->port || !handle || !address) { return KERN_INVALID_ARGUMENT; }
    struct panfrost_client_bo_offset request = {.handle = handle}, response = {0};
    size_t size = sizeof(response);
    kern_return_t result = IOConnectCallMethod(connection->port, PANFROST_CLIENT_GET_BO_OFFSET, NULL, 0,
        &request, sizeof(request), NULL, NULL, &response, &size);
    if (result != KERN_SUCCESS) { return result; }
    if (size != sizeof(response) || response.handle != handle || response.flags || !response.offset ||
        (response.offset & 4095)) { return KERN_FAILURE; }
    *address = response.offset;
    return KERN_SUCCESS;
}

kern_return_t panfrost_connection_import_memory(struct panfrost_connection *connection, void *address,
    size_t bytes, struct panfrost_client_memory *memory)
{
    if (!connection || !connection->port || !address || !bytes || !memory ||
        ((uintptr_t)address & 4095) || (bytes & 4095) || bytes > UINT32_MAX ||
        bytes > UINTPTR_MAX - (uintptr_t)address) { return KERN_INVALID_ARGUMENT; }
    struct panfrost_client_memory request = {.address = (uintptr_t)address, .size = bytes}, response = {0};
    size_t size = sizeof(response);
    kern_return_t result = IOConnectCallMethod(connection->port, PANFROST_CLIENT_IMPORT_MEMORY, NULL, 0,
        &request, sizeof(request), NULL, NULL, &response, &size);
    if (result != KERN_SUCCESS) { return result; }
    if (size != sizeof(response) || response.address != request.address || response.size != bytes ||
        !response.handle || (response.flags & ~PANFROST_CLIENT_MEMORY_READ_ONLY) ||
        !response.offset || (response.offset & 4095)) {
        if (response.handle) {
            kern_return_t closed = panfrost_connection_close_buffer(connection, response.handle);
            if (closed != KERN_SUCCESS) { return closed; }
        }
        return KERN_FAILURE;
    }
    *memory = response;
    return KERN_SUCCESS;
}

kern_return_t panfrost_connection_map_buffer(struct panfrost_connection *connection, uint32_t handle,
    mach_vm_address_t *address, mach_vm_size_t *size)
{
    if (!connection || !connection->port || !handle || !address || !size) { return KERN_INVALID_ARGUMENT; }
    *address = 0;
    *size = 0;
    return IOConnectMapMemory64(connection->port, handle, mach_task_self(), address, size, 1);
}

kern_return_t panfrost_connection_unmap_buffer(struct panfrost_connection *connection, uint32_t handle,
                                              mach_vm_address_t address)
{
    if (!connection || !connection->port || !handle || !address) { return KERN_INVALID_ARGUMENT; }
    return IOConnectUnmapMemory64(connection->port, handle, mach_task_self(), address);
}

kern_return_t panfrost_connection_submit(struct panfrost_connection *connection,
                                         const struct panfrost_client_submit *request)
{
    if (!connection || !connection->port || !request) { return KERN_INVALID_ARGUMENT; }
    return IOConnectCallMethod(connection->port, PANFROST_CLIENT_SUBMIT, NULL, 0,
        request, sizeof(*request), NULL, NULL, NULL, NULL);
}

kern_return_t panfrost_connection_wait_buffer(struct panfrost_connection *connection, uint32_t handle,
                                              int64_t deadline_ns)
{
    if (!connection || !connection->port || !handle) { return KERN_INVALID_ARGUMENT; }
    struct panfrost_client_wait_bo request = {.handle = handle, .timeout_ns = deadline_ns};
    return IOConnectCallMethod(connection->port, PANFROST_CLIENT_WAIT_BO, NULL, 0,
        &request, sizeof(request), NULL, NULL, NULL, NULL);
}

kern_return_t panfrost_connection_create_sync(struct panfrost_connection *connection, uint32_t flags,
                                              uint32_t *handle)
{
    if (!connection || !connection->port || !handle) { return KERN_INVALID_ARGUMENT; }
    struct panfrost_client_syncobj_create request = {.flags = flags}, response = {0};
    size_t size = sizeof(response);
    kern_return_t result = IOConnectCallMethod(connection->port, PANFROST_CLIENT_SYNCOBJ_CREATE, NULL, 0,
        &request, sizeof(request), NULL, NULL, &response, &size);
    if (result != KERN_SUCCESS) { return result; }
    if (size != sizeof(response) || !response.handle || response.flags != flags) { return KERN_FAILURE; }
    *handle = response.handle;
    return KERN_SUCCESS;
}

kern_return_t panfrost_connection_destroy_sync(struct panfrost_connection *connection, uint32_t handle)
{
    if (!connection || !connection->port || !handle) { return KERN_INVALID_ARGUMENT; }
    struct panfrost_client_gem_close request = {.handle = handle};
    return IOConnectCallMethod(connection->port, PANFROST_CLIENT_SYNCOBJ_DESTROY, NULL, 0,
        &request, sizeof(request), NULL, NULL, NULL, NULL);
}

kern_return_t panfrost_connection_wait_sync(struct panfrost_connection *connection,
                                           struct panfrost_client_syncobj_wait *request)
{
    if (!connection || !connection->port || !request) { return KERN_INVALID_ARGUMENT; }
    struct panfrost_client_syncobj_wait response = {0};
    size_t size = sizeof(response);
    kern_return_t result = IOConnectCallMethod(connection->port, PANFROST_CLIENT_SYNCOBJ_WAIT, NULL, 0,
        request, sizeof(*request), NULL, NULL, &response, &size);
    if (result != KERN_SUCCESS) { return result; }
    if (size != sizeof(response) || (request->count && response.first_signaled >= request->count) ||
        response.handles != request->handles || response.count != request->count ||
        response.flags != request->flags || response.timeout_ns != request->timeout_ns || response.pad) {
        return KERN_FAILURE;
    }
    *request = response;
    return KERN_SUCCESS;
}

kern_return_t panfrost_connection_transfer_sync(struct panfrost_connection *connection,
    uint32_t source, uint32_t destination)
{
    if (!connection || !connection->port || !source || !destination) { return KERN_INVALID_ARGUMENT; }
    struct panfrost_client_syncobj_transfer request = {.source = source, .destination = destination};
    return IOConnectCallMethod(connection->port, PANFROST_CLIENT_SYNCOBJ_TRANSFER, NULL, 0,
        &request, sizeof(request), NULL, NULL, NULL, NULL);
}

kern_return_t panfrost_connection_update_sync(struct panfrost_connection *connection,
                                             const uint32_t *handles, uint32_t count, int signal)
{
    if (!connection || !connection->port || !handles || !count) { return KERN_INVALID_ARGUMENT; }
    struct panfrost_client_syncobj_array request = {.handles = (uintptr_t)handles, .count = count};
    return IOConnectCallMethod(connection->port, signal ? PANFROST_CLIENT_SYNCOBJ_SIGNAL : PANFROST_CLIENT_SYNCOBJ_RESET,
        NULL, 0, &request, sizeof(request), NULL, NULL, NULL, NULL);
}
