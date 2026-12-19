// SPDX-License-Identifier: GPL-2.0
// Copyright 2018 Marty E. Plummer <hanetzer@startmail.com>
// Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org>
// Copyright 2019 Collabora ltd.
#include "PanfrostGpu.h"
#define BIT(index) (UINT32_C(1) << (index))
#include "upstream/panfrost_regs.h"

static uint32_t read_register(const struct panfrost_gpu_io *io, uint32_t offset)
{
    return io->read32(io->context, offset);
}

static void write_register(const struct panfrost_gpu_io *io, uint32_t offset, uint32_t value)
{
    io->write32(io->context, offset, value);
}

static uint64_t read_pair(const struct panfrost_gpu_io *io, uint32_t low)
{
    return read_register(io, low) | ((uint64_t)read_register(io, low + 4) << 32);
}

static void write_pair(const struct panfrost_gpu_io *io, uint32_t low, uint64_t value)
{
    write_register(io, low, (uint32_t)value);
    write_register(io, low + 4, (uint32_t)(value >> 32));
}

static bool wait_bits(const struct panfrost_gpu_io *io, uint32_t offset,
                      uint32_t mask, uint32_t expected, uint32_t timeout_us)
{
    for (uint32_t elapsed = 0; elapsed < timeout_us; elapsed += 10) {
        if ((read_register(io, offset) & mask) == expected) { return true; }
        io->delay_us(io->context, 10);
    }
    return (read_register(io, offset) & mask) == expected;
}

enum panfrost_gpu_result panfrost_gpu_probe(const struct panfrost_gpu_io *io,
                                            struct panfrost_gpu_features *features)
{
    if (!io || !io->read32 || !features) { return PANFROST_GPU_INVALID_ARGUMENT; }
    *features = (struct panfrost_gpu_features){0};
    features->gpu_id = read_register(io, GPU_ID);
    if ((features->gpu_id >> 16) != 0x0820) { return PANFROST_GPU_UNSUPPORTED; }
    features->l2 = read_register(io, GPU_L2_FEATURES);
    features->core = read_register(io, GPU_CORE_FEATURES);
    features->tiler = read_register(io, GPU_TILER_FEATURES);
    features->memory = read_register(io, GPU_MEM_FEATURES);
    features->mmu = read_register(io, GPU_MMU_FEATURES);
    features->thread = read_register(io, GPU_THREAD_FEATURES);
    features->coherency = read_register(io, GPU_COHERENCY_FEATURES);
    features->afbc = read_register(io, GPU_AFBC_FEATURES);
    features->max_threads = read_register(io, GPU_THREAD_MAX_THREADS);
    features->max_workgroup_size = read_register(io, GPU_THREAD_MAX_WORKGROUP_SIZE);
    features->max_barrier_size = read_register(io, GPU_THREAD_MAX_BARRIER_SIZE);
    features->address_spaces = read_register(io, GPU_AS_PRESENT);
    features->job_slots = read_register(io, GPU_JS_PRESENT);
    features->tls_alloc = read_register(io, GPU_THREAD_TLS_ALLOC);
    for (unsigned index = 0; index < 4; index++) {
        features->texture[index] = read_register(io, GPU_TEXTURE_FEATURES(index));
    }
    for (unsigned index = 0; index < 16; index++) {
        if (features->job_slots & BIT(index)) {
            features->job[index] = read_register(io, GPU_JS_FEATURES(index));
        }
    }
    features->shaders_present = read_pair(io, GPU_SHADER_PRESENT_LO);
    features->tilers_present = read_pair(io, GPU_TILER_PRESENT_LO);
    features->l2_present = read_pair(io, GPU_L2_PRESENT_LO);
    features->stacks_present = read_pair(io, GPU_STACK_PRESENT_LO);
    return features->shaders_present && features->tilers_present && features->l2_present &&
           features->address_spaces && features->job_slots
        ? PANFROST_GPU_SUCCESS : PANFROST_GPU_UNSUPPORTED;
}

void panfrost_gpu_mask_interrupts(const struct panfrost_gpu_io *io)
{
    write_register(io, GPU_INT_MASK, 0);
    write_register(io, JOB_INT_MASK, 0);
    write_register(io, MMU_INT_MASK, 0);
}

enum panfrost_gpu_result panfrost_gpu_reset(const struct panfrost_gpu_io *io)
{
    if (!io || !io->read32 || !io->write32 || !io->delay_us) {
        return PANFROST_GPU_INVALID_ARGUMENT;
    }
    panfrost_gpu_mask_interrupts(io);
    write_register(io, GPU_INT_CLEAR, GPU_IRQ_RESET_COMPLETED);
    write_register(io, GPU_CMD, GPU_CMD_SOFT_RESET);
    if (!wait_bits(io, GPU_INT_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 10000)) {
        write_register(io, GPU_CMD, GPU_CMD_HARD_RESET);
        if (!wait_bits(io, GPU_INT_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 10000)) {
            return PANFROST_GPU_TIMEOUT;
        }
    }
    write_register(io, GPU_INT_CLEAR, GPU_IRQ_MASK_ALL);
    write_register(io, JOB_INT_CLEAR, UINT32_MAX);
    write_register(io, MMU_INT_CLEAR, UINT32_MAX);
    return PANFROST_GPU_SUCCESS;
}

enum panfrost_gpu_result panfrost_gpu_power_on(const struct panfrost_gpu_io *io,
                                               const struct panfrost_gpu_features *features)
{
    if (!io || !io->read32 || !io->write32 || !io->delay_us || !features) {
        return PANFROST_GPU_INVALID_ARGUMENT;
    }
    if ((features->gpu_id >> 16) != 0x0820 || !features->l2_present) {
        return PANFROST_GPU_UNSUPPORTED;
    }
    // T820 permits all attribute types and requires the tiler clock-gating workaround.
    write_register(io, GPU_SHADER_CONFIG, SC_LS_ALLOW_ATTR_TYPES);
    write_register(io, GPU_TILER_CONFIG, read_register(io, GPU_TILER_CONFIG) | TC_CLOCK_GATE_OVERRIDE);
    uint64_t core_mask = UINT64_MAX;
    if (features->l2_present != 1) {
        core_mask = ~(features->l2_present - 1) & (features->l2_present - 2);
    }
    const uint32_t power[] = {L2_PWRON_LO, SHADER_PWRON_LO, TILER_PWRON_LO};
    const uint32_t ready[] = {L2_READY_LO, SHADER_READY_LO, TILER_READY_LO};
    const uint64_t present[] = {features->l2_present & core_mask, features->shaders_present & core_mask,
                                features->tilers_present};
    const uint32_t timeout_us[] = {20000, 20000, 1000};
    for (unsigned index = 0; index < 3; index++) {
        write_pair(io, power[index], present[index]);
        if (!wait_bits(io, ready[index], UINT32_MAX, (uint32_t)present[index], timeout_us[index]) ||
            !wait_bits(io, ready[index] + 4, UINT32_MAX,
                       (uint32_t)(present[index] >> 32), timeout_us[index])) {
            return PANFROST_GPU_TIMEOUT;
        }
    }
    return PANFROST_GPU_SUCCESS;
}

enum panfrost_gpu_result panfrost_gpu_power_off(const struct panfrost_gpu_io *io,
                                                const struct panfrost_gpu_features *features)
{
    if (!io || !io->read32 || !io->write32 || !io->delay_us || !features) {
        return PANFROST_GPU_INVALID_ARGUMENT;
    }
    const uint32_t power[] = {SHADER_PWROFF_LO, TILER_PWROFF_LO, L2_PWROFF_LO};
    const uint32_t transition[] = {SHADER_PWRTRANS_LO, TILER_PWRTRANS_LO, L2_PWRTRANS_LO};
    const uint64_t present[] = {features->shaders_present, features->tilers_present, features->l2_present};
    enum panfrost_gpu_result result = PANFROST_GPU_SUCCESS;
    panfrost_gpu_mask_interrupts(io);
    for (unsigned index = 0; index < 3; index++) {
        write_pair(io, power[index], present[index]);
        if (!wait_bits(io, transition[index], UINT32_MAX, 0, 2000) ||
            !wait_bits(io, transition[index] + 4, UINT32_MAX, 0, 2000)) {
            result = PANFROST_GPU_TIMEOUT;
        }
    }
    return result;
}
