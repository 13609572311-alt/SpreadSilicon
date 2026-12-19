// SPDX-License-Identifier: MIT
#include "PanfrostDrm.h"
#include <IOKit/IOReturn.h>
#include <errno.h>
#include <os/log.h>
#include <string.h>
#include <time.h>
#include <drm.h>
#include <drm-uapi/panfrost_drm.h>

static int64_t mach_deadline(int64_t monotonic_deadline)
{
    if (monotonic_deadline <= 0 || monotonic_deadline == INT64_MAX) { return monotonic_deadline; }
    uint64_t monotonic_now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    if ((uint64_t)monotonic_deadline <= monotonic_now) { return 0; }
    uint64_t remaining = (uint64_t)monotonic_deadline - monotonic_now;
    uint64_t uptime_now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    return remaining > INT64_MAX - uptime_now ? INT64_MAX : uptime_now + remaining;
}

static int result_errno(kern_return_t result)
{
    switch (result) {
    case KERN_SUCCESS: return 0;
    case kIOReturnTimeout: errno = ETIMEDOUT; break;
    case kIOReturnBusy: errno = EBUSY; break;
    case kIOReturnNoMemory:
    case KERN_RESOURCE_SHORTAGE: errno = ENOMEM; break;
    case kIOReturnNoResources:
    case kIOReturnNoSpace: errno = ENOSPC; break;
    case kIOReturnNotFound: errno = ENOENT; break;
    case kIOReturnNotReady: errno = ENODEV; break;
    case kIOReturnUnsupported: errno = ENOTSUP; break;
    case kIOReturnNotPrivileged:
    case kIOReturnNotPermitted: errno = EACCES; break;
    case kIOReturnAborted: errno = EINTR; break;
    case kIOReturnBadArgument:
    case KERN_INVALID_ARGUMENT: errno = EINVAL; break;
    default: errno = EIO; break;
    }
    return -1;
}

int panfrost_drm_open(struct panfrost_drm *device)
{
    if (!device) { errno = EINVAL; return -1; }
    return result_errno(panfrost_connection_open(&device->connection));
}

int panfrost_drm_close(struct panfrost_drm *device)
{
    if (!device) { errno = EINVAL; return -1; }
    return result_errno(panfrost_connection_close(&device->connection));
}

int panfrost_drm_import_surface(struct panfrost_drm *device, uint32_t id, struct panfrost_client_surface *surface)
{
    if (!device || !surface) { errno = EINVAL; return -1; }
    return result_errno(panfrost_connection_import_surface(&device->connection, id, surface));
}

kern_return_t panfrost_drm_import_memory(struct panfrost_drm *device, void *address, size_t bytes,
    struct panfrost_client_memory *memory)
{
    if (!device || !memory) { return KERN_INVALID_ARGUMENT; }
    return panfrost_connection_import_memory(&device->connection, address, bytes, memory);
}

int panfrost_drm_ioctl(struct panfrost_drm *device, unsigned long command, void *argument)
{
    if (!device || !argument) { errno = EINVAL; return -1; }
    switch (command) {
    case DRM_IOCTL_PANFROST_MADVISE: {
        struct drm_panfrost_madvise *request = argument;
        if (request->madv != PANFROST_MADV_DONTNEED && request->madv != PANFROST_MADV_WILLNEED) {
            errno = EINVAL;
            return -1;
        }
        uint64_t address;
        int result = result_errno(panfrost_connection_buffer_offset(&device->connection, request->handle, &address));
        // Wired IOKit backing is retained until GEM_CLOSE or connection teardown.
        if (!result) { request->retained = 1; }
        return result;
    }
    case DRM_IOCTL_PANFROST_GET_PARAM: {
        struct drm_panfrost_get_param *request = argument;
        if (request->pad || request->value) { errno = EINVAL; return -1; }
        return result_errno(panfrost_connection_parameter(&device->connection, request->param, &request->value));
    }
    case DRM_IOCTL_PANFROST_CREATE_BO: {
        struct drm_panfrost_create_bo *request = argument;
        if (request->handle || request->pad || request->offset) { errno = EINVAL; return -1; }
        struct panfrost_client_create_bo response;
        kern_return_t result = panfrost_connection_create_buffer(&device->connection, request->size,
                                                                  request->flags, &response);
        if (result != KERN_SUCCESS) { return result_errno(result); }
        request->size = response.size;
        request->handle = response.handle;
        request->offset = response.offset;
        return 0;
    }
    case DRM_IOCTL_GEM_CLOSE: {
        struct drm_gem_close *request = argument;
        if (request->pad) { errno = EINVAL; return -1; }
        return result_errno(panfrost_connection_close_buffer(&device->connection, request->handle));
    }
    case DRM_IOCTL_PANFROST_GET_BO_OFFSET: {
        struct drm_panfrost_get_bo_offset *request = argument;
        if (request->pad || request->offset) { errno = EINVAL; return -1; }
        return result_errno(panfrost_connection_buffer_offset(&device->connection, request->handle, &request->offset));
    }
    case DRM_IOCTL_PANFROST_MMAP_BO: {
        struct drm_panfrost_mmap_bo *request = argument;
        if (request->flags || request->offset) { errno = EINVAL; return -1; }
        uint64_t address;
        kern_return_t result = panfrost_connection_buffer_offset(&device->connection, request->handle, &address);
        if (result != KERN_SUCCESS) {
            os_log_error(OS_LOG_DEFAULT, "Panfrost BO map token failed handle=%u ret=0x%x",
                request->handle, (unsigned)result);
            return result_errno(result);
        }
        if (request->handle > INT32_MAX) { errno = EOVERFLOW; return -1; }
        // A whole-BO mapping token leaves subrange offsets distinct from all other handles.
        request->offset = (uint64_t)request->handle << 32;
        return 0;
    }
    case DRM_IOCTL_PANFROST_SUBMIT: {
        struct drm_panfrost_submit *request = argument;
        struct panfrost_client_submit submit = {request->jc, request->in_syncs, request->in_sync_count,
            request->out_sync, request->bo_handles, request->bo_handle_count, request->requirements};
        return result_errno(panfrost_connection_submit(&device->connection, &submit));
    }
    case DRM_IOCTL_PANFROST_WAIT_BO: {
        struct drm_panfrost_wait_bo *request = argument;
        if (request->pad) { errno = EINVAL; return -1; }
        return result_errno(panfrost_connection_wait_buffer(&device->connection, request->handle,
            mach_deadline(request->timeout_ns)));
    }
    case DRM_IOCTL_SYNCOBJ_CREATE: {
        struct drm_syncobj_create *request = argument;
        if (request->handle) { errno = EINVAL; return -1; }
        return result_errno(panfrost_connection_create_sync(&device->connection, request->flags, &request->handle));
    }
    case DRM_IOCTL_SYNCOBJ_DESTROY: {
        struct drm_syncobj_destroy *request = argument;
        if (request->pad) { errno = EINVAL; return -1; }
        return result_errno(panfrost_connection_destroy_sync(&device->connection, request->handle));
    }
    case DRM_IOCTL_SYNCOBJ_WAIT: {
        struct drm_syncobj_wait *request = argument;
        struct panfrost_client_syncobj_wait wait = {request->handles, mach_deadline(request->timeout_nsec),
            request->count_handles, request->flags, request->first_signaled, request->pad, request->deadline_nsec};
        kern_return_t status = panfrost_connection_wait_sync(&device->connection, &wait);
        if (status == kIOReturnTimeout) { errno = ETIME; return -1; }
        int result = result_errno(status);
        if (!result) { request->first_signaled = wait.first_signaled; }
        return result;
    }
    case DRM_IOCTL_SYNCOBJ_RESET:
    case DRM_IOCTL_SYNCOBJ_SIGNAL: {
        struct drm_syncobj_array *request = argument;
        if (request->pad || request->handles > UINTPTR_MAX) { errno = EINVAL; return -1; }
        return result_errno(panfrost_connection_update_sync(&device->connection,
            (const uint32_t *)(uintptr_t)request->handles, request->count_handles, command == DRM_IOCTL_SYNCOBJ_SIGNAL));
    }
    case DRM_IOCTL_SYNCOBJ_TRANSFER: {
        struct drm_syncobj_transfer *request = argument;
        if (request->src_point || request->dst_point || request->flags || request->pad) {
            errno = EINVAL;
            return -1;
        }
        return result_errno(panfrost_connection_transfer_sync(&device->connection,
            request->src_handle, request->dst_handle));
    }
    default: errno = ENOTSUP; return -1;
    }
}

void *panfrost_drm_map(struct panfrost_drm *device, uint32_t handle, size_t *length)
{
    if (!device || !length) { errno = EINVAL; return NULL; }
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    kern_return_t result = panfrost_connection_map_buffer(&device->connection, handle, &address, &size);
    if (result != KERN_SUCCESS) {
        os_log_error(OS_LOG_DEFAULT, "Panfrost BO map failed handle=%u ret=0x%x", handle, (unsigned)result);
        result_errno(result);
        return NULL;
    }
    if (address > UINTPTR_MAX || size > SIZE_MAX) {
        result = panfrost_connection_unmap_buffer(&device->connection, handle, address);
        if (result != KERN_SUCCESS) { result_errno(result); } else { errno = EOVERFLOW; }
        return NULL;
    }
    *length = (size_t)size;
    return (void *)(uintptr_t)address;
}

int panfrost_drm_unmap(struct panfrost_drm *device, uint32_t handle, void *address)
{
    if (!device) { errno = EINVAL; return -1; }
    return result_errno(panfrost_connection_unmap_buffer(&device->connection, handle, (uintptr_t)address));
}
