// SPDX-License-Identifier: GPL-2.0
#ifndef SC9832E_PANFROST_PAGE_TABLE_H
#define SC9832E_PANFROST_PAGE_TABLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct panfrost_page {
    uint64_t *entries;
    uint64_t physical;
    void *owner;
};

struct panfrost_page_allocator {
    void *context;
    bool (*allocate)(void *, struct panfrost_page *);
    void (*release)(void *, struct panfrost_page *);
    void (*clean)(void *, const struct panfrost_page *);
    void (*publish)(void *, const struct panfrost_page *, unsigned index, uint64_t value);
    void *(*allocate_metadata)(void *, size_t);
    void (*release_metadata)(void *, void *, size_t);
};

struct panfrost_page_table_node;
struct panfrost_page_table {
    struct panfrost_page_allocator allocator;
    struct panfrost_page_table_node *root;
    unsigned virtual_bits, physical_bits;
};

enum panfrost_mapping_result {
    PANFROST_MAPPING_OK,
    PANFROST_MAPPING_INVALID,
    PANFROST_MAPPING_NO_MEMORY,
    PANFROST_MAPPING_EXISTS,
    PANFROST_MAPPING_NOT_FOUND
};

enum panfrost_mapping_permissions {
    PANFROST_MAPPING_READ = 1,
    PANFROST_MAPPING_WRITE = 2,
    PANFROST_MAPPING_EXECUTE = 4,
    PANFROST_MAPPING_CACHE = 8
};

// Serialize all operations externally and complete the MMU flush before releasing mapped BO pages.
enum panfrost_mapping_result panfrost_page_table_init(struct panfrost_page_table *,
    const struct panfrost_page_allocator *, unsigned virtual_bits, unsigned physical_bits);
enum panfrost_mapping_result panfrost_page_table_map(struct panfrost_page_table *,
    uint64_t virtual_address, uint64_t physical_address, unsigned permissions);
enum panfrost_mapping_result panfrost_page_table_unmap(struct panfrost_page_table *, uint64_t virtual_address);
// Destroy only after disabling the hardware address space or completing a GPU reset.
void panfrost_page_table_destroy(struct panfrost_page_table *);
uint64_t panfrost_page_table_transtab(const struct panfrost_page_table *);
uint64_t panfrost_page_table_memattr(void);

#ifdef __cplusplus
}
#endif
#endif
