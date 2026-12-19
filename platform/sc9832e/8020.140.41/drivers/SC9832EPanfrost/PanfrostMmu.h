// SPDX-License-Identifier: GPL-2.0
#ifndef SC9832E_PANFROST_MMU_H
#define SC9832E_PANFROST_MMU_H

#include "PanfrostGpu.h"

#ifdef __cplusplus
extern "C" {
#endif

// The caller serializes address-space changes and cleans page tables before publishing them.
enum panfrost_gpu_result panfrost_mmu_enable(const struct panfrost_gpu_io *, uint32_t address_space,
                                             uint64_t translation_table, uint64_t memory_attributes);
enum panfrost_gpu_result panfrost_mmu_disable(const struct panfrost_gpu_io *, uint32_t address_space);
enum panfrost_gpu_result panfrost_mmu_flush(const struct panfrost_gpu_io *, uint32_t address_space,
                                            uint64_t address, uint64_t size, bool flush_memory);

#ifdef __cplusplus
}
#endif
#endif
