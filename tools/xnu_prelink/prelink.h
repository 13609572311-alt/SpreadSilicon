// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "support.h"

typedef struct {
    const char *identifier;
    Json *entry;
    Macho image;
    bool executable, selected, interface, resource, codeless;
} Module;
typedef struct { uint64_t begin, end; Module *module; Segment *segment; } Owned;
typedef struct { uint64_t kernelcache, base_kernel; Json *symbols; } ResourceBinding;
typedef struct { uint64_t site, target, replacement; Module *module; const char *kind; } Binding;
typedef struct {
    Buffer base_kernel_data, kernelcache_data;
    Macho base_kernel, kernelcache;
    Symbols base_kernel_symbols, kernelcache_symbols;
    int64_t slide;
    Json *options, *metadata, *report;
    Module *modules;
    size_t module_count;
    Owned *owned;
    size_t owned_count, owned_capacity;
    ResourceBinding *resources;
    size_t resource_count, resource_capacity;
    Binding *bindings;
    size_t binding_count, binding_capacity;
} Plan;

void plan_create(Plan *plan, const char *kernel, const char *apple_path, Json *options);
Module *module_named(Plan *plan, const char *identifier);
Owned *owner_at(const Plan *plan, uint64_t address);
bool emitted_module(const Module *module);
Json *instruction_inventory(const Buffer *data, const Macho *parent, Module **modules, size_t module_count, Json *inline_data);
Buffer emit_image(Plan *plan, Json *local_manifests, const char *format);
Json *occupied_ranges(const Plan *plan);
