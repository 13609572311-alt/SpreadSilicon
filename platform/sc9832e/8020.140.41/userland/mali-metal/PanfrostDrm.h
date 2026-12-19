// SPDX-License-Identifier: MIT
#ifndef MALI_METAL_PANFROST_DRM_H
#define MALI_METAL_PANFROST_DRM_H

#include "PanfrostConnection.h"

// One Mesa render connection owns its BO and synchronization handle namespaces.
struct panfrost_drm {
    struct panfrost_connection connection;
};

int panfrost_drm_open(struct panfrost_drm *);
int panfrost_drm_close(struct panfrost_drm *);
int panfrost_drm_ioctl(struct panfrost_drm *, unsigned long request, void *argument);
int panfrost_drm_import_surface(struct panfrost_drm *, uint32_t id, struct panfrost_client_surface *);
kern_return_t panfrost_drm_import_memory(struct panfrost_drm *, void *, size_t, struct panfrost_client_memory *);
void *panfrost_drm_map(struct panfrost_drm *, uint32_t handle, size_t *length);
int panfrost_drm_unmap(struct panfrost_drm *, uint32_t handle, void *address);
#endif
