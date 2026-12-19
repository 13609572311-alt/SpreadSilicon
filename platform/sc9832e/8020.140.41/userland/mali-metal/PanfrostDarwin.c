// SPDX-License-Identifier: MIT
#ifndef PANFROST_DARWIN_IMPLEMENTATION
#define PANFROST_DARWIN_IMPLEMENTATION
#endif
#include "PanfrostDarwin.h"
#include "PanfrostDrm.h"
#include <CoreFoundation/CoreFoundation.h>
#include <xf86drm.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <os/log.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

struct render_device {
    struct render_device *next;
    struct panfrost_drm drm;
    int fd;
    unsigned references;
};
struct render_mapping {
    struct render_mapping *next;
    struct render_device *device;
    uint32_t handle;
    void *address;
    size_t size;
    unsigned references;
};
static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static struct render_device *devices;
static struct render_mapping *mappings;

bool panfrost_darwin_shader_cache_path(char *path, size_t capacity)
{
    // Metal owns the process cache directory, including paths supplied by its clients.
    CFStringRef (*shader_cache_path)(void) = dlsym(RTLD_DEFAULT, "MTLGetShaderCachePath");
    if (!shader_cache_path) { return false; }
    CFStringRef directory = shader_cache_path();
    return directory && CFStringGetFileSystemRepresentation(directory, path, capacity);
}

static struct render_device *acquire(int fd)
{
    pthread_mutex_lock(&registry_lock);
    struct render_device *device;
    for (device = devices; device && device->fd != fd; device = device->next) {}
    if (device) { device->references++; }
    pthread_mutex_unlock(&registry_lock);
    return device;
}

static void release(struct render_device *device)
{
    pthread_mutex_lock(&registry_lock);
    bool destroy = --device->references == 0;
    pthread_mutex_unlock(&registry_lock);
    if (destroy) {
        int saved_errno = errno;
        if (panfrost_drm_close(&device->drm)) { abort(); }
        free(device);
        errno = saved_errno;
    }
}

int drmOpenWithType(const char *name, const char *busid, int type)
{
    if (!name || strcmp(name, "panfrost") || busid || type != DRM_NODE_RENDER) {
        errno = ENOTSUP;
        return -1;
    }
    struct render_device *device = calloc(1, sizeof(*device));
    if (!device) { return -1; }
    device->fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (device->fd < 0) { free(device); return -1; }
    if (panfrost_drm_open(&device->drm)) {
        int saved_errno = errno;
        close(device->fd);
        free(device);
        errno = saved_errno;
        return -1;
    }
    device->references = 1;
    pthread_mutex_lock(&registry_lock);
    device->next = devices;
    devices = device;
    pthread_mutex_unlock(&registry_lock);
    return device->fd;
}

int panfrost_darwin_close(int fd)
{
    pthread_mutex_lock(&registry_lock);
    struct render_device **position = &devices;
    while (*position && (*position)->fd != fd) { position = &(*position)->next; }
    struct render_device *device = *position;
    if (device) { *position = device->next; }
    pthread_mutex_unlock(&registry_lock);
    int result = close(fd);
    if (device) { release(device); }
    return result;
}

int drmClose(int fd)
{
    return panfrost_darwin_close(fd);
}

void *panfrost_darwin_mmap(void *address, size_t size, int prot, int flags, int fd, off_t offset)
{
    struct render_device *device = acquire(fd);
    if (!device) { return mmap(address, size, prot, flags, fd, offset); }
    uint64_t handle = (uint64_t)offset >> 32;
    if (address || !size || offset < 0 || ((uint64_t)offset & UINT32_MAX) || !handle ||
        flags != MAP_SHARED || prot != (PROT_READ | PROT_WRITE)) {
        os_log_error(OS_LOG_DEFAULT, "Panfrost BO map request rejected handle=%llu size=%zu offset=%lld prot=0x%x flags=0x%x",
            (unsigned long long)handle, size, (long long)offset, (unsigned)prot, (unsigned)flags);
        release(device);
        errno = EINVAL;
        return MAP_FAILED;
    }
    pthread_mutex_lock(&registry_lock);
    struct render_mapping *mapping;
    for (mapping = mappings; mapping; mapping = mapping->next) {
        if (mapping->device == device && mapping->handle == handle) { break; }
    }
    if (mapping) {
        size_t mapped_size = mapping->size;
        bool matches = mapped_size == size;
        if (matches) { mapping->references++; }
        void *result = matches ? mapping->address : MAP_FAILED;
        pthread_mutex_unlock(&registry_lock);
        release(device);
        if (!matches) {
            os_log_error(OS_LOG_DEFAULT, "Panfrost cached BO map size mismatch handle=%llu requested=%zu mapped=%zu",
                (unsigned long long)handle, size, mapped_size);
            errno = EINVAL;
        }
        return result;
    }
    mapping = calloc(1, sizeof(*mapping));
    if (!mapping) {
        pthread_mutex_unlock(&registry_lock);
        release(device);
        return MAP_FAILED;
    }
    size_t actual = 0;
    void *result = panfrost_drm_map(&device->drm, (uint32_t)handle, &actual);
    if (!result || size != actual) {
        if (result && panfrost_drm_unmap(&device->drm, (uint32_t)handle, result)) { abort(); }
        if (result) {
            os_log_error(OS_LOG_DEFAULT, "Panfrost BO map size mismatch handle=%llu requested=%zu mapped=%zu",
                (unsigned long long)handle, size, actual);
            errno = EINVAL;
        }
        free(mapping);
        pthread_mutex_unlock(&registry_lock);
        release(device);
        return MAP_FAILED;
    }
    *mapping = (struct render_mapping){.next = mappings, .device = device,
        .handle = (uint32_t)handle, .address = result, .size = actual, .references = 1};
    mappings = mapping;
    pthread_mutex_unlock(&registry_lock);
    return result;
}

int panfrost_darwin_munmap(void *address, size_t size)
{
    pthread_mutex_lock(&registry_lock);
    struct render_mapping **position = &mappings;
    while (*position && (*position)->address != address) { position = &(*position)->next; }
    struct render_mapping *mapping = *position;
    if (!mapping) { pthread_mutex_unlock(&registry_lock); return munmap(address, size); }
    if (mapping->size != size) { pthread_mutex_unlock(&registry_lock); errno = EINVAL; return -1; }
    if (mapping->references > 1) {
        mapping->references--;
        pthread_mutex_unlock(&registry_lock);
        return 0;
    }
    int result = panfrost_drm_unmap(&mapping->device->drm, mapping->handle, address);
    if (result) { pthread_mutex_unlock(&registry_lock); return result; }
    *position = mapping->next;
    pthread_mutex_unlock(&registry_lock);
    release(mapping->device);
    free(mapping);
    return 0;
}

int drmIoctl(int fd, unsigned long request, void *argument)
{
    struct render_device *device = acquire(fd);
    if (!device) { errno = EBADF; return -1; }
    int result = panfrost_drm_ioctl(&device->drm, request, argument);
    release(device);
    return result;
}

int panfrost_darwin_import_surface(int fd, uint32_t id, struct panfrost_client_surface *surface)
{
    struct render_device *device = acquire(fd);
    if (!device) { errno = EBADF; return -1; }
    int result = panfrost_drm_import_surface(&device->drm, id, surface);
    release(device);
    return result;
}

int panfrost_darwin_import_memory(int fd, void *address, size_t bytes, struct panfrost_client_memory *memory)
{
    struct render_device *device = acquire(fd);
    if (!device) { return KERN_INVALID_ARGUMENT; }
    kern_return_t result = panfrost_drm_import_memory(&device->drm, address, bytes, memory);
    release(device);
    return result;
}

drmVersionPtr drmGetVersion(int fd)
{
    struct render_device *device = acquire(fd);
    if (!device) { errno = EBADF; return NULL; }
    release(device);
    drmVersionPtr version = calloc(1, sizeof(*version));
    if (!version) { return NULL; }
    version->name = strdup("panfrost");
    if (!version->name) { free(version); return NULL; }
    version->name_len = strlen(version->name);
    version->version_major = 1;
    version->version_minor = 3;
    return version;
}

void drmFreeVersion(drmVersionPtr version)
{
    if (!version) { return; }
    free(version->name);
    free(version->date);
    free(version->desc);
    free(version);
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
    if (!value) { errno = EINVAL; return -1; }
    struct render_device *device = acquire(fd);
    if (!device) { errno = EBADF; return -1; }
    release(device);
    switch (capability) {
    case DRM_CAP_SYNCOBJ: *value = 1; return 0;
    case DRM_CAP_PRIME:
    case DRM_CAP_SYNCOBJ_TIMELINE: *value = 0; return 0;
    default: errno = ENOTSUP; return -1;
    }
}

int drmCloseBufferHandle(int fd, uint32_t handle)
{
    struct drm_gem_close request = {.handle = handle};
    return drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &request);
}

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
    if (!handle) { errno = EINVAL; return -1; }
    struct drm_syncobj_create request = {.flags = flags};
    int result = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &request);
    if (!result) { *handle = request.handle; }
    return result;
}

int drmSyncobjDestroy(int fd, uint32_t handle)
{
    struct drm_syncobj_destroy request = {.handle = handle};
    return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &request);
}

int drmSyncobjWait(int fd, uint32_t *handles, unsigned count, int64_t timeout,
                   unsigned flags, uint32_t *first)
{
    struct drm_syncobj_wait request = {.handles = (uintptr_t)handles, .count_handles = count,
        .timeout_nsec = timeout, .flags = flags};
    int result = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &request);
    if (result < 0) { return -errno; }
    if (first) { *first = request.first_signaled; }
    return result;
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count)
{
    struct drm_syncobj_array request = {.handles = (uintptr_t)handles, .count_handles = count};
    return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &request);
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t count)
{
    struct drm_syncobj_array request = {.handles = (uintptr_t)handles, .count_handles = count};
    return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &request);
}

int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
    struct drm_prime_handle request = {.fd = prime_fd};
    int result = drmIoctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &request);
    if (!result && handle) { *handle = request.handle; }
    return result;
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
    if (!prime_fd) { errno = EINVAL; return -1; }
    *prime_fd = -1;
    struct drm_prime_handle request = {.handle = handle, .flags = flags, .fd = -1};
    int result = drmIoctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &request);
    if (!result) { *prime_fd = request.fd; }
    return result;
}

int drmSyncobjFDToHandle(int fd, int sync_fd, uint32_t *handle)
{
    struct drm_syncobj_handle request = {.fd = sync_fd};
    int result = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &request);
    if (!result && handle) { *handle = request.handle; }
    return result;
}

int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_fd)
{
    struct drm_syncobj_handle request = {.handle = handle, .fd = sync_fd,
        .flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE};
    return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &request);
}

int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_fd)
{
    if (!sync_fd) { errno = EINVAL; return -1; }
    *sync_fd = -1;
    struct drm_syncobj_handle request = {.handle = handle, .fd = -1,
        .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE};
    int result = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &request);
    if (!result) { *sync_fd = request.fd; }
    return result;
}

int drmSyncobjTransfer(int fd, uint32_t destination, uint64_t destination_point,
                       uint32_t source, uint64_t source_point, uint32_t flags)
{
    struct drm_syncobj_transfer request = {.src_handle = source, .dst_handle = destination,
        .src_point = source_point, .dst_point = destination_point, .flags = flags};
    return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &request);
}


int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned count,
                           int64_t timeout, unsigned flags, uint32_t *first)
{
    struct drm_syncobj_timeline_wait request = {.handles = (uintptr_t)handles,
        .points = (uintptr_t)points, .count_handles = count, .timeout_nsec = timeout, .flags = flags};
    int result = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &request);
    if (result < 0) { return -errno; }
    if (first) { *first = request.first_signaled; }
    return result;
}
