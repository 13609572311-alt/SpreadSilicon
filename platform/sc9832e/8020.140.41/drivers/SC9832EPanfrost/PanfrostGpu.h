// SPDX-License-Identifier: GPL-2.0
#ifndef SC9832E_PANFROST_GPU_H
#define SC9832E_PANFROST_GPU_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct panfrost_gpu_io {
    void *context;
    uint32_t (*read32)(void *context, uint32_t offset);
    void (*write32)(void *context, uint32_t offset, uint32_t value);
    void (*delay_us)(void *context, uint32_t microseconds);
};

struct panfrost_gpu_features {
    uint32_t gpu_id;
    uint32_t l2, core, tiler, memory, mmu, thread, coherency, afbc;
    uint32_t max_threads, max_workgroup_size, max_barrier_size;
    uint32_t address_spaces, job_slots, texture[4], job[16], tls_alloc;
    uint64_t shaders_present, tilers_present, l2_present, stacks_present;
};

enum panfrost_gpu_result {
    PANFROST_GPU_SUCCESS,
    PANFROST_GPU_INVALID_ARGUMENT,
    PANFROST_GPU_UNSUPPORTED,
    PANFROST_GPU_TIMEOUT
};

enum panfrost_gpu_result panfrost_gpu_probe(const struct panfrost_gpu_io *, struct panfrost_gpu_features *);
enum panfrost_gpu_result panfrost_gpu_reset(const struct panfrost_gpu_io *);
enum panfrost_gpu_result panfrost_gpu_power_on(const struct panfrost_gpu_io *, const struct panfrost_gpu_features *);
enum panfrost_gpu_result panfrost_gpu_power_off(const struct panfrost_gpu_io *, const struct panfrost_gpu_features *);
void panfrost_gpu_mask_interrupts(const struct panfrost_gpu_io *);

#ifdef __cplusplus
}
#endif
#endif
