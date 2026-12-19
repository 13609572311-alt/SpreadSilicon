// SPDX-License-Identifier: GPL-2.0
// Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org>
#include "PanfrostMmu.h"
#define BIT(index) (UINT32_C(1) << (index))
#include "upstream/panfrost_regs.h"

static bool valid_address_space(const struct panfrost_gpu_io *io, uint32_t address_space)
{
    return io && io->read32 && io->write32 && io->delay_us && address_space < 16 &&
           (io->read32(io->context, GPU_AS_PRESENT) & BIT(address_space));
}

static enum panfrost_gpu_result wait_ready(const struct panfrost_gpu_io *io, uint32_t address_space)
{
    for (uint32_t elapsed = 0; elapsed < 100000; elapsed += 10) {
        if (!(io->read32(io->context, AS_STATUS(address_space)) & AS_STATUS_AS_ACTIVE)) {
            return PANFROST_GPU_SUCCESS;
        }
        io->delay_us(io->context, 10);
    }
    return io->read32(io->context, AS_STATUS(address_space)) & AS_STATUS_AS_ACTIVE
        ? PANFROST_GPU_TIMEOUT : PANFROST_GPU_SUCCESS;
}

static enum panfrost_gpu_result command(const struct panfrost_gpu_io *io, uint32_t address_space,
                                         uint32_t operation)
{
    enum panfrost_gpu_result result = wait_ready(io, address_space);
    if (result == PANFROST_GPU_SUCCESS) {
        io->write32(io->context, AS_COMMAND(address_space), operation);
    }
    return result;
}

static void write_pair(const struct panfrost_gpu_io *io, uint32_t offset, uint64_t value)
{
    io->write32(io->context, offset, (uint32_t)value);
    io->write32(io->context, offset + 4, (uint32_t)(value >> 32));
}

enum panfrost_gpu_result panfrost_mmu_flush(const struct panfrost_gpu_io *io, uint32_t address_space,
                                            uint64_t address, uint64_t size, bool flush_memory)
{
    if (!valid_address_space(io, address_space) || !size) { return PANFROST_GPU_INVALID_ARGUMENT; }
    unsigned address_bits = io->read32(io->context, GPU_MMU_FEATURES) & 0xff;
    if (address_bits < 15 || address_bits > 48) { return PANFROST_GPU_UNSUPPORTED; }
    uint64_t limit = (UINT64_C(1) << address_bits) - 1;
    if (address > limit || size - 1 > limit - address) { return PANFROST_GPU_INVALID_ARGUMENT; }
    uint64_t difference = address ^ (address + size - 1);
    unsigned width = 15;
    while (difference >> width) { width++; }
    uint64_t region = (address & ~((UINT64_C(1) << width) - 1)) | (width - 1);
    enum panfrost_gpu_result result = wait_ready(io, address_space);
    if (result != PANFROST_GPU_SUCCESS) { return result; }
    write_pair(io, AS_LOCKADDR_LO(address_space), region);
    result = command(io, address_space, AS_COMMAND_LOCK);
    if (result != PANFROST_GPU_SUCCESS) { return result; }
    result = command(io, address_space, flush_memory ? AS_COMMAND_FLUSH_MEM : AS_COMMAND_FLUSH_PT);
    return result == PANFROST_GPU_SUCCESS ? wait_ready(io, address_space) : result;
}

enum panfrost_gpu_result panfrost_mmu_enable(const struct panfrost_gpu_io *io, uint32_t address_space,
                                             uint64_t translation_table, uint64_t memory_attributes)
{
    if (!valid_address_space(io, address_space) ||
        (translation_table & AS_TRANSTAB_LPAE_ADRMODE_MASK) != AS_TRANSTAB_LPAE_ADRMODE_TABLE) {
        return PANFROST_GPU_INVALID_ARGUMENT;
    }
    unsigned physical_bits = (io->read32(io->context, GPU_MMU_FEATURES) >> 8) & 0xff;
    unsigned address_bits = io->read32(io->context, GPU_MMU_FEATURES) & 0xff;
    if (physical_bits < 32 || physical_bits > 48 || address_bits < 15 || address_bits > 48) {
        return PANFROST_GPU_UNSUPPORTED;
    }
    uint64_t table_address = translation_table & AS_TRANSTAB_LPAE_ADDR_SPACE_MASK;
    if (!table_address || table_address >> physical_bits || (translation_table & UINT64_C(0xfe8))) {
        return PANFROST_GPU_INVALID_ARGUMENT;
    }
    enum panfrost_gpu_result result = panfrost_mmu_flush(io, address_space, 0,
                                                         UINT64_C(1) << address_bits, true);
    if (result != PANFROST_GPU_SUCCESS) { return result; }
    write_pair(io, AS_TRANSTAB_LO(address_space), translation_table);
    write_pair(io, AS_MEMATTR_LO(address_space), memory_attributes);
    result = command(io, address_space, AS_COMMAND_UPDATE);
    return result == PANFROST_GPU_SUCCESS ? wait_ready(io, address_space) : result;
}

enum panfrost_gpu_result panfrost_mmu_disable(const struct panfrost_gpu_io *io, uint32_t address_space)
{
    if (!valid_address_space(io, address_space)) { return PANFROST_GPU_INVALID_ARGUMENT; }
    unsigned address_bits = io->read32(io->context, GPU_MMU_FEATURES) & 0xff;
    if (address_bits < 15 || address_bits > 48) { return PANFROST_GPU_UNSUPPORTED; }
    enum panfrost_gpu_result result = panfrost_mmu_flush(io, address_space, 0,
                                                         UINT64_C(1) << address_bits, true);
    if (result != PANFROST_GPU_SUCCESS) { return result; }
    write_pair(io, AS_TRANSTAB_LO(address_space), 0);
    write_pair(io, AS_MEMATTR_LO(address_space), 0);
    result = command(io, address_space, AS_COMMAND_UPDATE);
    return result == PANFROST_GPU_SUCCESS ? wait_ready(io, address_space) : result;
}
