// SPDX-License-Identifier: GPL-2.0
#include "PanfrostPageTable.h"

#define PANFROST_PAGE_BYTES 4096U
#define PANFROST_TABLE_ENTRIES 512U
#define PANFROST_PTE_BLOCK UINT64_C(1)
#define PANFROST_PTE_TABLE UINT64_C(3)
#define PANFROST_PTE_READ (UINT64_C(1) << 6)
#define PANFROST_PTE_WRITE (UINT64_C(1) << 7)
#define PANFROST_PTE_OUTER_SHAREABLE (UINT64_C(2) << 8)
#define PANFROST_PTE_NO_EXECUTE (UINT64_C(3) << 53)
#define PANFROST_PTE_CACHE (UINT64_C(1) << 2)

struct panfrost_page_table_node {
    struct panfrost_page page;
    struct panfrost_page_table_node *children[PANFROST_TABLE_ENTRIES];
};

static struct panfrost_page_table_node *allocate_node(struct panfrost_page_table *table)
{
    struct panfrost_page_allocator *allocator = &table->allocator;
    struct panfrost_page_table_node *node = allocator->allocate_metadata(allocator->context, sizeof(*node));
    if (!node) { return NULL; }
    *node = (struct panfrost_page_table_node){0};
    if (!allocator->allocate(allocator->context, &node->page)) {
        allocator->release_metadata(allocator->context, node, sizeof(*node));
        return NULL;
    }
    if (!node->page.entries || ((uintptr_t)node->page.entries & (PANFROST_PAGE_BYTES - 1)) ||
        !node->page.physical || (node->page.physical & (PANFROST_PAGE_BYTES - 1)) ||
        (node->page.physical >> table->physical_bits)) {
        allocator->release(allocator->context, &node->page);
        allocator->release_metadata(allocator->context, node, sizeof(*node));
        return NULL;
    }
    for (unsigned index = 0; index < PANFROST_TABLE_ENTRIES; index++) {
        node->page.entries[index] = 0;
    }
    allocator->clean(allocator->context, &node->page);
    return node;
}

static void release_node(struct panfrost_page_table *table, struct panfrost_page_table_node *node)
{
    for (unsigned index = 0; index < PANFROST_TABLE_ENTRIES; index++) {
        if (node->children[index]) { release_node(table, node->children[index]); }
    }
    table->allocator.release(table->allocator.context, &node->page);
    table->allocator.release_metadata(table->allocator.context, node, sizeof(*node));
}

enum panfrost_mapping_result panfrost_page_table_init(struct panfrost_page_table *table,
    const struct panfrost_page_allocator *allocator, unsigned virtual_bits, unsigned physical_bits)
{
    if (!table || !allocator || !allocator->allocate || !allocator->release || !allocator->clean ||
        !allocator->publish || !allocator->allocate_metadata || !allocator->release_metadata ||
        virtual_bits < 32 || virtual_bits > 48 || physical_bits < 32 || physical_bits > 40) {
        return PANFROST_MAPPING_INVALID;
    }
    *table = (struct panfrost_page_table){ .allocator = *allocator,
        .virtual_bits = virtual_bits, .physical_bits = physical_bits };
    table->root = allocate_node(table);
    return table->root ? PANFROST_MAPPING_OK : PANFROST_MAPPING_NO_MEMORY;
}

enum panfrost_mapping_result panfrost_page_table_map(struct panfrost_page_table *table,
    uint64_t virtual_address, uint64_t physical_address, unsigned permissions)
{
    if (!table || !table->root || !virtual_address ||
        ((virtual_address | physical_address) & (PANFROST_PAGE_BYTES - 1)) ||
        (virtual_address >> table->virtual_bits) || (physical_address >> table->physical_bits) ||
        !(permissions & (PANFROST_MAPPING_READ | PANFROST_MAPPING_WRITE)) || (permissions & ~15U)) {
        return PANFROST_MAPPING_INVALID;
    }
    struct panfrost_page_table_node *node = table->root;
    for (unsigned level = 0; level < 3; level++) {
        unsigned index = (virtual_address >> (39 - level * 9)) & (PANFROST_TABLE_ENTRIES - 1);
        if (!node->children[index]) {
            struct panfrost_page_table_node *child = allocate_node(table);
            if (!child) { return PANFROST_MAPPING_NO_MEMORY; }
            node->children[index] = child;
            table->allocator.publish(table->allocator.context, &node->page, index,
                                      child->page.physical | PANFROST_PTE_TABLE);
        }
        node = node->children[index];
    }
    unsigned index = (virtual_address >> 12) & (PANFROST_TABLE_ENTRIES - 1);
    if (node->page.entries[index]) { return PANFROST_MAPPING_EXISTS; }
    uint64_t descriptor = physical_address | PANFROST_PTE_BLOCK | PANFROST_PTE_OUTER_SHAREABLE;
    if (permissions & PANFROST_MAPPING_READ) { descriptor |= PANFROST_PTE_READ; }
    if (permissions & PANFROST_MAPPING_WRITE) { descriptor |= PANFROST_PTE_WRITE; }
    if (permissions & PANFROST_MAPPING_CACHE) { descriptor |= PANFROST_PTE_CACHE; }
    if (!(permissions & PANFROST_MAPPING_EXECUTE)) { descriptor |= PANFROST_PTE_NO_EXECUTE; }
    table->allocator.publish(table->allocator.context, &node->page, index, descriptor);
    return PANFROST_MAPPING_OK;
}

enum panfrost_mapping_result panfrost_page_table_unmap(struct panfrost_page_table *table,
                                                       uint64_t virtual_address)
{
    if (!table || !table->root || !virtual_address || (virtual_address & (PANFROST_PAGE_BYTES - 1)) ||
        (virtual_address >> table->virtual_bits)) { return PANFROST_MAPPING_INVALID; }
    struct panfrost_page_table_node *node = table->root;
    for (unsigned level = 0; level < 3; level++) {
        unsigned index = (virtual_address >> (39 - level * 9)) & (PANFROST_TABLE_ENTRIES - 1);
        node = node->children[index];
        if (!node) { return PANFROST_MAPPING_NOT_FOUND; }
    }
    unsigned index = (virtual_address >> 12) & (PANFROST_TABLE_ENTRIES - 1);
    if (!node->page.entries[index]) { return PANFROST_MAPPING_NOT_FOUND; }
    // Keep empty tables until address-space teardown so no GPU walk can reference a freed table.
    table->allocator.publish(table->allocator.context, &node->page, index, 0);
    return PANFROST_MAPPING_OK;
}

void panfrost_page_table_destroy(struct panfrost_page_table *table)
{
    if (!table || !table->root) { return; }
    release_node(table, table->root);
    table->root = NULL;
}

uint64_t panfrost_page_table_transtab(const struct panfrost_page_table *table)
{
    return table && table->root ? table->root->page.physical | UINT64_C(7) : 0;
}

uint64_t panfrost_page_table_memattr(void)
{
    return UINT64_C(0x888d88);
}
