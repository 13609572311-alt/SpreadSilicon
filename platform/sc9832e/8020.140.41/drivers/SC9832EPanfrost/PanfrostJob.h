// SPDX-License-Identifier: GPL-2.0
#ifndef SC9832E_PANFROST_JOB_H
#define SC9832E_PANFROST_JOB_H

#include "PanfrostGpu.h"

#ifdef __cplusplus
extern "C" {
#endif

struct panfrost_job_registers {
    uint32_t slot, address_space;
    uint64_t chain, affinity, sequence;
};

struct panfrost_job_event {
    uint32_t slot, interrupt_status, exception, state;
    uint64_t tail;
};

// The owner pins the BO list and address space, cleans descriptors, and serializes slot access.
enum panfrost_gpu_result panfrost_job_submit(const struct panfrost_gpu_io *,
    const struct panfrost_gpu_features *, const struct panfrost_job_registers *);
// Handle events before submitting a replacement; the caller owns fence signaling and reset decisions.
bool panfrost_job_read_event(const struct panfrost_gpu_io *, uint32_t slot, struct panfrost_job_event *);
enum panfrost_gpu_result panfrost_job_stop(const struct panfrost_gpu_io *, uint32_t slot, bool hard);

#ifdef __cplusplus
}
#endif
#endif
