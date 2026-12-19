// SPDX-License-Identifier: GPL-2.0
#include "PanfrostJob.h"
#define BIT(index) (UINT32_C(1) << (index))
#include "upstream/panfrost_regs.h"

enum panfrost_gpu_result panfrost_job_submit(const struct panfrost_gpu_io *io,
    const struct panfrost_gpu_features *features, const struct panfrost_job_registers *job)
{
    if (!io || !io->read32 || !io->write32 || !features || !job || job->slot >= 3 ||
        job->address_space >= 16 || !(features->job_slots & BIT(job->slot)) ||
        !(features->address_spaces & BIT(job->address_space)) || !job->chain || (job->chain & 63) ||
        !job->affinity || (job->affinity & ~features->shaders_present) || !job->sequence) {
        return PANFROST_GPU_INVALID_ARGUMENT;
    }
    if ((features->gpu_id >> 16) != 0x0820) { return PANFROST_GPU_UNSUPPORTED; }
    unsigned virtual_bits = features->mmu & 0xff;
    if (virtual_bits < 32 || virtual_bits > 48 || job->chain >> virtual_bits) {
        return PANFROST_GPU_INVALID_ARGUMENT;
    }
    if (io->read32(io->context, JS_COMMAND_NEXT(job->slot))) { return PANFROST_GPU_UNSUPPORTED; }
    uint64_t table = io->read32(io->context, AS_TRANSTAB_LO(job->address_space));
    table |= (uint64_t)io->read32(io->context, AS_TRANSTAB_HI(job->address_space)) << 32;
    if ((table & AS_TRANSTAB_LPAE_ADRMODE_MASK) != AS_TRANSTAB_LPAE_ADRMODE_TABLE ||
        !(table & AS_TRANSTAB_LPAE_ADDR_SPACE_MASK)) { return PANFROST_GPU_INVALID_ARGUMENT; }
    uint32_t config = job->address_space | JS_CONFIG_THREAD_PRI(8) |
                      JS_CONFIG_START_FLUSH_CLEAN_INVALIDATE | JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE;
    if (job->sequence & 1) { config |= JS_CONFIG_JOB_CHAIN_FLAG; }
    io->write32(io->context, JS_HEAD_NEXT_LO(job->slot), (uint32_t)job->chain);
    io->write32(io->context, JS_HEAD_NEXT_HI(job->slot), (uint32_t)(job->chain >> 32));
    io->write32(io->context, JS_AFFINITY_NEXT_LO(job->slot), (uint32_t)job->affinity);
    io->write32(io->context, JS_AFFINITY_NEXT_HI(job->slot), (uint32_t)(job->affinity >> 32));
    io->write32(io->context, JS_CONFIG_NEXT(job->slot), config);
    uint32_t mask = io->read32(io->context, JOB_INT_MASK);
    io->write32(io->context, JOB_INT_MASK, mask | (UINT32_C(0x10001) << job->slot));
    io->write32(io->context, JS_COMMAND_NEXT(job->slot), JS_COMMAND_START);
    return PANFROST_GPU_SUCCESS;
}

bool panfrost_job_read_event(const struct panfrost_gpu_io *io, uint32_t slot,
                            struct panfrost_job_event *event)
{
    if (!io || !io->read32 || !io->write32 || !event || slot >= 3) { return false; }
    uint32_t status = io->read32(io->context, JOB_INT_RAWSTAT) & (UINT32_C(0x10001) << slot);
    if (!status) { return false; }
    *event = (struct panfrost_job_event){ .slot = slot, .interrupt_status = status };
    if (status & JOB_INT_MASK_ERR(slot)) {
        io->write32(io->context, JS_COMMAND_NEXT(slot), JS_COMMAND_NOP);
        event->exception = io->read32(io->context, JS_STATUS(slot));
        event->tail = io->read32(io->context, JS_TAIL_LO(slot));
        event->tail |= (uint64_t)io->read32(io->context, JS_TAIL_HI(slot)) << 32;
    }
    io->write32(io->context, JOB_INT_CLEAR, status);
    event->state = io->read32(io->context, JOB_INT_JS_STATE) & (UINT32_C(0x10001) << slot);
    // New RAWSTAT events must be drained before interpreting CURRENT/NEXT as completed jobs.
    return true;
}

enum panfrost_gpu_result panfrost_job_stop(const struct panfrost_gpu_io *io, uint32_t slot, bool hard)
{
    if (!io || !io->read32 || !io->write32 || slot >= 3 ||
        !(io->read32(io->context, GPU_JS_PRESENT) & BIT(slot))) {
        return PANFROST_GPU_INVALID_ARGUMENT;
    }
    io->write32(io->context, JS_COMMAND_NEXT(slot), JS_COMMAND_NOP);
    io->write32(io->context, JS_COMMAND(slot), hard ? JS_COMMAND_HARD_STOP : JS_COMMAND_SOFT_STOP);
    return PANFROST_GPU_SUCCESS;
}
