// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "prelink.h"
#include <ctype.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static uint64_t optional_number(Json *object, const char *key)
{
    Json *value = get(object, key);
    return value ? number(value) : 0;
}

static int module_order(const void *left, const void *right)
{
    return strcmp(((const Module *)left)->identifier, ((const Module *)right)->identifier);
}

Module *module_named(Plan *plan, const char *identifier)
{
    Module key = {.identifier = identifier};
    Module *result = bsearch(&key, plan->modules, plan->module_count, sizeof(Module), module_order);
    if (!result) fail("missing declared dependency: %s", identifier);
    return result;
}

static int owned_order(const void *left, const void *right)
{
    const Owned *a = left, *b = right;
    return (a->begin > b->begin) - (a->begin < b->begin);
}

static int offset_order(const void *left, const void *right)
{
    uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
    return (a > b) - (a < b);
}

Owned *owner_at(const Plan *plan, uint64_t address)
{
    size_t low = 0, high = plan->owned_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (plan->owned[middle].begin <= address) low = middle + 1;
        else high = middle;
    }
    if (!low || address >= plan->owned[low - 1].end) return NULL;
    return &plan->owned[low - 1];
}

bool emitted_module(const Module *module)
{
    return module->selected && module->executable && !module->resource;
}

static void select_module(Plan *plan, Module *module)
{
    if (module->selected) return;
    module->selected = true;
    if (module->interface) return;
    Json *dependencies = get(module->entry, "OSBundleLibraries");
    yyjson_mut_obj_iter iterator;
    yyjson_mut_obj_iter_init(dependencies, &iterator);
    Json *name;
    while ((name = yyjson_mut_obj_iter_next(&iterator))) select_module(plan, module_named(plan, text(name)));
}

static uint64_t bind_resource(Plan *plan, Module *module, uint64_t kernelcache, const char *symbol)
{
    Owned *source = owner_at(plan, kernelcache);
    if (!source || source->module != module) fail("base_kernel resource binding outside %s: 0x%" PRIx64, module->identifier, kernelcache);
    uint64_t base_kernel = symbol_address(&plan->base_kernel_symbols, symbol);
    Segment *destination = NULL;
    for (size_t index = 0; index < plan->base_kernel.segment_count; index++) {
        Segment *segment = &plan->base_kernel.segments[index];
        if (!contains(segment, base_kernel, 1, false)) continue;
        if (destination) fail("ambiguous base_kernel resource segment: %s", symbol);
        destination = segment;
    }
    if (!destination || (source->segment->protection & 4) != (destination->protection & 4))
        fail("base_kernel resource protection mismatch: %s", symbol);
    ResourceBinding *binding = NULL;
    for (size_t index = 0; index < plan->resource_count; index++) {
        if (plan->resources[index].kernelcache != kernelcache) continue;
        binding = &plan->resources[index];
        if (binding->base_kernel != base_kernel) fail("conflicting base_kernel resource binding");
    }
    if (!binding) {
        grow((void **)&plan->resources, &plan->resource_capacity, plan->resource_count + 1, sizeof(ResourceBinding));
        binding = &plan->resources[plan->resource_count++];
        *binding = (ResourceBinding){kernelcache, base_kernel, json_array()};
    }
    bool present = false;
    for (size_t index = 0; index < count(binding->symbols); index++)
        if (!strcmp(text(item(binding->symbols, index)), symbol)) present = true;
    if (!present) push(binding->symbols, json_string(symbol));
    return base_kernel;
}

static uint64_t pointer_at(const Macho *image, uint64_t address)
{
    size_t offset = mapped_offset(image, address, image->is64 ? 8 : 4);
    return image->is64 ? read64(image->buffer, offset) : read32(image->buffer, offset);
}

static void resource_class(Plan *plan, Module *module, Json *definition)
{
    const char *name = text(required(definition, "name"));
    if (!*name || !(isalpha((unsigned char)*name) || *name == '_')) fail("invalid resource class name");
    for (const unsigned char *cursor = (const unsigned char *)name; *cursor; cursor++)
        if (*cursor > 127 || !(isalnum(*cursor) || *cursor == '_')) fail("invalid resource class name");
    uint64_t kernelcache = number(required(definition, "vtable")), size = number(required(definition, "vtable_size"));
    uint64_t width = plan->base_kernel.is64 ? 8 : 4, header = width * 2;
    if (kernelcache < header || size < header + width || size % width || size > UINT64_MAX - header || kernelcache > UINT64_MAX - size - header)
        fail("invalid resource vtable size: %s", name);
    char *encoded = stringf("%zu%s", strlen(name), name);
    char *symbol = stringf("__ZTV%s", encoded);
    uint64_t base_kernel = bind_resource(plan, module, kernelcache, symbol);
    free(symbol);
    symbol = stringf("__ZN%s10gMetaClassE", encoded);
    uint64_t meta = bind_resource(plan, module, number(required(definition, "metaclass")), symbol);
    free(symbol);
    symbol = stringf("__ZN%s9metaClassE", encoded);
    uint64_t meta_pointer = bind_resource(plan, module, kernelcache - header, symbol);
    free(symbol);
    if (pointer_at(&plan->kernelcache, kernelcache - header) != number(required(definition, "metaclass")) ||
        pointer_at(&plan->base_kernel, meta_pointer) != meta) fail("base_kernel resource metaclass mismatch: %s", name);
    Owned *end = owner_at(plan, kernelcache + size - 1);
    if (!end || end->module != module) fail("resource vtable exceeds component: %s", name);
    const Macho *images[] = {&plan->kernelcache, &plan->base_kernel};
    uint64_t tables[] = {kernelcache, base_kernel};
    for (size_t index = 0; index < 2; index++) {
        if (pointer_at(images[index], tables[index]) || pointer_at(images[index], tables[index] + width) ||
            pointer_at(images[index], tables[index] + size) || pointer_at(images[index], tables[index] + size + width))
            fail("base_kernel resource vtable boundary mismatch: %s", name);
    }
    for (uint64_t offset = header; offset < size; offset += width) {
        uint64_t old = pointer_at(&plan->kernelcache, kernelcache + offset), replacement = pointer_at(&plan->base_kernel, base_kernel + offset);
        if (!old && !replacement) continue;
        Owned *owner = owner_at(plan, old);
        if (owner && owner->module == module) {
            size_t names;
            const Symbol *symbols = symbols_at(&plan->base_kernel_symbols, plan->base_kernel.is64 ? replacement : replacement & ~UINT64_C(1), &names);
            if (!names) fail("unexported base_kernel virtual method: %s+0x%" PRIx64, name, offset);
            bind_resource(plan, module, old, symbols[0].name);
        } else if (bind_symbol(old, &plan->kernelcache_symbols, &plan->base_kernel_symbols) != replacement)
            fail("base_kernel inherited virtual method mismatch: %s+0x%" PRIx64, name, offset);
    }
    Json *constructors = required(definition, "constructors");
    symbol = stringf("__ZN%sC2EPK11OSMetaClass", encoded);
    for (size_t index = 0; index < count(constructors); index++) bind_resource(plan, module, number(item(constructors, index)), symbol);
    free(symbol);
    symbol = stringf("__ZN%sD2Ev", encoded);
    bind_resource(plan, module, number(required(definition, "destructor")), symbol);
    free(symbol);
    free(encoded);
}

static Json *addend_at(Json *addends, uint64_t site, Json *used)
{
    Json *result = NULL, *key;
    yyjson_mut_obj_iter iterator;
    yyjson_mut_obj_iter_init(addends, &iterator);
    while ((key = yyjson_mut_obj_iter_next(&iterator))) {
        if (parse_u64(text(key)) != site) continue;
        if (result) fail("duplicate numeric pointer addend address");
        result = yyjson_mut_obj_iter_get_val(key);
        put(used, text(key), json_bool(true));
    }
    return result;
}

void plan_create(Plan *plan, const char *kernel, const char *apple_path, Json *options)
{
    *plan = (Plan){.base_kernel_data = read_file(kernel), .kernelcache_data = read_file(apple_path), .options = options};
    plan->base_kernel = macho_parse(&plan->base_kernel_data, 0);
    plan->kernelcache = macho_parse(&plan->kernelcache_data, 0);
    if (plan->base_kernel.is64 != plan->kernelcache.is64) fail("kernel architectures do not match");
    plan->slide = signed_number(required(options, "slide"));
    if (plan->slide == INT64_MIN || plan->slide % 4096 || plan->base_kernel.kind != 2 || plan->kernelcache.kind != 2) fail("expected executable kernels and a 4 KiB-aligned slide");
    Segment *info = segment_named(&plan->kernelcache, "__PRELINK_INFO");
    size_t offset = mapped_offset(&plan->kernelcache, info->address, info->file_size);
    plan->metadata = plist_read(plan->kernelcache_data.data + offset, (size_t)info->file_size);
    Json *entries = required(plan->metadata, "_PrelinkInfoDictionary");
    plan->module_count = count(entries);
    plan->modules = allocate(plan->module_count * sizeof(Module));
    for (size_t index = 0; index < plan->module_count; index++) {
        Module *module = &plan->modules[index];
        module->entry = item(entries, index);
        module->identifier = text(required(module->entry, "CFBundleIdentifier"));
        module->interface = truth(get(module->entry, "OSKernelResource"));
        uint64_t address = optional_number(module->entry, "_PrelinkExecutableLoadAddr");
        uint64_t size = optional_number(module->entry, "_PrelinkExecutableSize");
        if (module->interface || !address || !size) continue;
        module->image = macho_parse(&plan->kernelcache_data, mapped_offset(&plan->kernelcache, address, plan->kernelcache.is64 ? 32 : 28));
        if (module->image.is64 != plan->kernelcache.is64) fail("component architecture mismatch: %s", module->identifier);
        if (module->image.kind != 11) fail("expected MH_KEXT_BUNDLE: %s", module->identifier);
        module->executable = true;
    }
    qsort(plan->modules, plan->module_count, sizeof(Module), module_order);
    for (size_t index = 1; index < plan->module_count; index++)
        if (!strcmp(plan->modules[index - 1].identifier, plan->modules[index].identifier)) fail("duplicate prelink identifier");
    for (size_t index = 0; index < plan->module_count; index++) {
        Module *module = &plan->modules[index];
        for (size_t segment_index = 0; segment_index < module->image.segment_count; segment_index++) {
            Segment *segment = &module->image.segments[segment_index];
            if (!segment->size || (plan->kernelcache.is64 && !strcmp(segment->name, "__LINKEDIT"))) continue;
            grow((void **)&plan->owned, &plan->owned_capacity, plan->owned_count + 1, sizeof(Owned));
            plan->owned[plan->owned_count++] = (Owned){segment->address, segment->address + segment->size, module, segment};
        }
    }
    qsort(plan->owned, plan->owned_count, sizeof(Owned), owned_order);
    for (size_t index = 1; index < plan->owned_count; index++)
        if (plan->owned[index - 1].end > plan->owned[index].begin) fail("overlapping component extents");
    Json *roots = required(options, "roots");
    for (size_t index = 0; index < count(roots); index++) select_module(plan, module_named(plan, text(item(roots, index))));
    for (size_t index = 0; index < plan->module_count; index++) {
        Module *module = &plan->modules[index];
        if (!module->selected || module->interface || module->executable) continue;
        static const char *keys[] = {"CFBundleExecutable", "_PrelinkExecutableLoadAddr", "_PrelinkExecutableSourceAddr", "_PrelinkExecutableSize", "_PrelinkKmodInfo"};
        for (size_t key = 0; key < sizeof(keys) / sizeof(*keys); key++)
            if (get(module->entry, keys[key])) fail("codeless component has executable fields: %s", module->identifier);
        if (!yyjson_mut_is_obj(get(module->entry, "IOKitPersonalities")) || !count(get(module->entry, "IOKitPersonalities")))
            fail("codeless component lacks personalities: %s", module->identifier);
        module->codeless = true;
    }
    plan->base_kernel_symbols = symbols_read(&plan->base_kernel);
    plan->kernelcache_symbols = symbols_read(&plan->kernelcache);
    Json *resources = get(options, "base_resources"), *key;
    yyjson_mut_obj_iter iterator;
    yyjson_mut_obj_iter_init(resources, &iterator);
    while ((key = yyjson_mut_obj_iter_next(&iterator))) {
        Module *module = module_named(plan, text(key));
        if (!module->selected || !module->executable || module->interface) fail("base_kernel resource is not selected executable code");
        module->resource = true;
        Json *definition = yyjson_mut_obj_iter_get_val(key);
        if (strcmp(text(required(module->entry, "CFBundleVersion")), text(required(definition, "version")))) fail("base_kernel resource version mismatch");
        Json *classes = required(definition, "classes");
        for (size_t index = 0; index < count(classes); index++) resource_class(plan, module, item(classes, index));
        yyjson_mut_obj_iter symbols;
        yyjson_mut_obj_iter_init(get(definition, "symbols"), &symbols);
        Json *address;
        while ((address = yyjson_mut_obj_iter_next(&symbols)))
            bind_resource(plan, module, parse_u64(text(address)), text(yyjson_mut_obj_iter_get_val(address)));
    }
    uint64_t base = segment_named(&plan->kernelcache, "__PRELINK_TEXT")->address;
    Buffer packed = {0};
    if (plan->kernelcache.is64) {
        packed = binary(required(plan->metadata, "_PrelinkLinkKASLROffsets"));
    } else {
        buffer_size(&packed, 4);
        uint32_t records = 0;
        for (size_t index = 0; index < plan->module_count; index++) {
            Module *module = &plan->modules[index];
            if (!emitted_module(module)) continue;
            const Command *table = NULL;
            for (size_t command = 0; command < module->image.command_count; command++) {
                const Command *entry = &module->image.commands[command];
                if (entry->type != 0xb) continue;
                if (table || entry->size != 80) fail("invalid component dynamic symbol table: %s", module->identifier);
                table = entry;
            }
            if (!table) fail("missing component relocation table: %s", module->identifier);
            if (read32(&plan->kernelcache_data, table->offset + 68))
                fail("external ARM relocations remain in linked component: %s", module->identifier);
            uint32_t offset = read32(&plan->kernelcache_data, table->offset + 72);
            uint32_t entries = read32(&plan->kernelcache_data, table->offset + 76);
            if (!entries) continue;
            Segment *linkedit = segment_named(&module->image, "__LINKEDIT");
            uint64_t bytes = (uint64_t)entries * 8;
            if (offset < linkedit->file_offset || offset - linkedit->file_offset > linkedit->file_size ||
                bytes > linkedit->file_size - (offset - linkedit->file_offset))
                fail("ARM relocation table exceeds linkedit: %s", module->identifier);
            uint64_t table_address = linkedit->address + offset - linkedit->file_offset;
            size_t at = mapped_offset(&plan->kernelcache, table_address, bytes);
            uint64_t text_address = segment_named(&module->image, "__TEXT")->address;
            size_t sections = 0;
            for (size_t segment = 0; segment < module->image.segment_count; segment++)
                sections += module->image.segments[segment].section_count;
            for (uint32_t relocation = 0; relocation < entries; relocation++) {
                uint32_t displacement = read32(&plan->kernelcache_data, at + (size_t)relocation * 8);
                uint32_t flags = read32(&plan->kernelcache_data, at + (size_t)relocation * 8 + 4);
                // Linked ARM images retain absolute 32-bit pointer relocations.
                if ((displacement & 0x80000000) || (flags & 0xff000000) != 0x04000000)
                    fail("unsupported ARM relocation in %s at 0x%" PRIx32, module->identifier, displacement);
                if (!(flags & 0x00ffffff)) continue;
                if ((flags & 0x00ffffff) > sections)
                    fail("invalid ARM relocation section ordinal: %s", module->identifier);
                uint64_t site = text_address + displacement;
                Owned *source = owner_at(plan, site);
                if (!source || source->module != module || source != owner_at(plan, site + 3) ||
                    (site & 3) || site < base || site - base > UINT32_MAX || records == UINT32_MAX)
                    fail("invalid ARM pointer relocation site: %s", module->identifier);
                size_t end = packed.size;
                buffer_size(&packed, end + 4);
                write32(&packed, end, (uint32_t)(site - base));
                records++;
            }
        }
        write32(&packed, 0, records);
    }
    uint32_t total = read32(&packed, 0);
    if ((uint64_t)total * 4 + 4 != packed.size) fail("invalid pointer table extent");
    Json *used_addends = json_object(), *addends = get(options, "kernel_pointer_addends");
    uint32_t *seen = allocate((size_t)total * sizeof(uint32_t));
    size_t pointer_size = plan->kernelcache.is64 ? 8 : 4;
    Json *pointer_counts = json_object();
    for (uint32_t index = 0; index < total; index++) {
        uint32_t displacement = read32(&packed, 4 + (size_t)index * 4);
        seen[index] = displacement;
        if (displacement > UINT64_MAX - base) fail("pointer relocation address overflow");
        uint64_t site = base + displacement;
        Owned *source = owner_at(plan, site);
        if (!source || !emitted_module(source->module)) continue;
        if (site > UINT64_MAX - (pointer_size - 1) || source != owner_at(plan, site + pointer_size - 1)) fail("pointer spans component extent");
        uint64_t target = pointer_at(&plan->kernelcache, site), replacement;
        Owned *destination = owner_at(plan, target);
        const char *kind;
        Json *addend = addend_at(addends, site, used_addends);
        if (addend) {
            int64_t delta = signed_number(required(addend, "addend"));
            if (delta == INT64_MIN) fail("invalid kernel pointer addend");
            uint64_t symbol_base = shifted(target, -delta);
            if (destination || !symbol_has_name(&plan->kernelcache_symbols, symbol_base, text(required(addend, "symbol"))))
                fail("kernel pointer addend mismatches kernelcache symbol: 0x%" PRIx64, site);
            replacement = shifted(bind_symbol(symbol_base, &plan->kernelcache_symbols, &plan->base_kernel_symbols), delta);
            if (!image_contains(&plan->base_kernel, replacement)) fail("base_kernel symbol addend is outside mapped kernel");
            kind = "kernel";
        } else if (destination && destination->module->resource) {
            bool found = false;
            replacement = 0;
            for (size_t binding = 0; binding < plan->resource_count; binding++) {
                if (plan->resources[binding].kernelcache != target) continue;
                found = true;
                replacement = plan->resources[binding].base_kernel;
            }
            if (!found) fail("unmapped base_kernel resource target: 0x%" PRIx64, target);
            kind = "base_kernel-resource";
        } else if (destination) {
            if (!destination->module->selected) fail("undeclared component pointer dependency: %s", destination->module->identifier);
            replacement = shifted(target, plan->slide);
            kind = "component";
        } else {
            replacement = bind_symbol(target, &plan->kernelcache_symbols, &plan->base_kernel_symbols);
            if (!image_contains(&plan->base_kernel, replacement)) fail("base_kernel export is outside mapped kernel");
            kind = "kernel";
        }
        shifted(site, plan->slide);
        if (!plan->base_kernel.is64 && (replacement > UINT32_MAX || shifted(site, plan->slide) > UINT32_MAX))
            fail("ARM relocation exceeds 32-bit address space");
        grow((void **)&plan->bindings, &plan->binding_capacity, plan->binding_count + 1, sizeof(Binding));
        plan->bindings[plan->binding_count++] = (Binding){site, target, replacement, source->module, kind};
        put(pointer_counts, kind, json_uint(optional_number(pointer_counts, kind) + 1));
    }
    qsort(seen, total, sizeof(uint32_t), offset_order);
    for (size_t index = 1; index < total; index++)
        if (seen[index - 1] == seen[index]) fail("duplicate pointer relocation site");
    free(seen);
    buffer_free(&packed);
    if (count(used_addends) != count(addends)) fail("unused declared kernel pointer addends");
    Json *extents = json_array(), *bindings = json_array(), *components = json_array(), *interfaces = json_array();
    Json *base_resources = json_array(), *codeless = json_array(), *resource_bindings = json_array();
    for (size_t index = 0; index < plan->module_count; index++) {
        Module *module = &plan->modules[index];
        if (!module->selected) continue;
        push(module->interface ? interfaces : module->resource ? base_resources : module->codeless ? codeless : components, json_string(module->identifier));
    }
    for (size_t index = 0; index < plan->owned_count; index++) {
        Owned *owned = &plan->owned[index];
        if (!emitted_module(owned->module)) continue;
        uint64_t begin = shifted(owned->begin, plan->slide), end = shifted(owned->end, plan->slide);
        if (!plan->base_kernel.is64 && (begin > UINT32_MAX || end > (UINT64_C(1) << 32)))
            fail("ARM component exceeds 32-bit address space: %s", owned->module->identifier);
        for (size_t segment = 0; segment < plan->base_kernel.segment_count; segment++) {
            Segment *base_kernel = &plan->base_kernel.segments[segment];
            if (base_kernel->size && begin < base_kernel->address + base_kernel->size && base_kernel->address < end)
                fail("rebased component collides with base_kernel %s", base_kernel->name);
        }
        Json *entry = json_object();
        put(entry, "module", json_string(owned->module->identifier));
        put(entry, "segment", json_string(owned->segment->name));
        put(entry, "va", json_uint(begin));
        put(entry, "size", json_uint(end - begin));
        push(extents, entry);
    }
    for (size_t index = 0; index < plan->binding_count; index++) {
        Binding *binding = &plan->bindings[index];
        Json *entry = json_object();
        put(entry, "site", json_uint(binding->site));
        put(entry, "target", json_uint(binding->target));
        put(entry, "new_site", json_uint(shifted(binding->site, plan->slide)));
        put(entry, "new_target", json_uint(binding->replacement));
        put(entry, "kind", json_string(binding->kind));
        put(entry, "module", json_string(binding->module->identifier));
        push(bindings, entry);
    }
    for (size_t index = 0; index < plan->resource_count; index++) {
        Json *entry = json_object();
        put(entry, "kernelcache", json_uint(plan->resources[index].kernelcache));
        put(entry, "base_kernel", json_uint(plan->resources[index].base_kernel));
        put(entry, "symbols", plan->resources[index].symbols);
        push(resource_bindings, entry);
    }
    plan->report = json_object();
    put(plan->report, "slide", json_int(plan->slide));
    put(plan->report, "components", components);
    put(plan->report, "kernel_interfaces", interfaces);
    put(plan->report, "base_resources", base_resources);
    put(plan->report, "codeless_components", codeless);
    put(plan->report, "base_resource_bindings", resource_bindings);
    put(plan->report, "pointer_counts", pointer_counts);
    put(plan->report, "extents", extents);
    put(plan->report, "bindings", bindings);
    Json *patches = get(options, "binary_patches"), *applied = json_array();
    for (size_t index = 0; index < count(patches); index++) {
        Json *patch = item(patches, index);
        const char *name = text(required(patch, "name"));
        Module *module = module_named(plan, text(required(patch, "module")));
        uint64_t address = number(required(patch, "address"));
        Buffer expected = binary(required(patch, "expected"));
        Buffer replacement = binary(required(patch, "replacement"));
        Owned *owner = owner_at(plan, address);
        if (!emitted_module(module) || !expected.size || expected.size != replacement.size ||
            !owner || owner->module != module || !(owner->segment->protection & 4) ||
            !contains(owner->segment, address, expected.size, true))
            fail("invalid binary patch extent: %s", name);
        uint64_t end = address + expected.size;
        for (size_t previous = 0; previous < index; previous++) {
            Json *entry = item(applied, previous);
            uint64_t begin = number(required(entry, "address"));
            if (address < begin + number(required(entry, "size")) && begin < end)
                fail("overlapping binary patches: %s", name);
        }
        for (size_t binding = 0; binding < plan->binding_count; binding++) {
            uint64_t site = plan->bindings[binding].site;
            if (address < site + (plan->kernelcache.is64 ? 8 : 4) && site < end)
                fail("binary patch overlaps pointer relocation: %s", name);
        }
        size_t at = mapped_offset(&plan->kernelcache, address, expected.size);
        if (memcmp(plan->kernelcache_data.data + at, expected.data, expected.size))
            fail("binary patch input mismatch: %s", name);
        memcpy(plan->kernelcache_data.data + at, replacement.data, replacement.size);
        Json *entry = json_object();
        put(entry, "name", json_string(name));
        put(entry, "module", json_string(module->identifier));
        put(entry, "address", json_uint(address));
        put(entry, "new_address", json_uint(shifted(address, plan->slide)));
        put(entry, "size", json_uint(expected.size));
        push(applied, entry);
        buffer_free(&expected);
        buffer_free(&replacement);
    }
    put(plan->report, "binary_patches", applied);
}

Json *occupied_ranges(const Plan *plan)
{
    Json *result = json_array();
    for (size_t index = 0; index < plan->owned_count; index++) {
        const Owned *owned = &plan->owned[index];
        if (!emitted_module(owned->module)) continue;
        Json *range = json_array();
        push(range, json_uint(shifted(owned->begin, plan->slide)));
        push(range, json_uint(shifted(owned->end, plan->slide)));
        push(result, range);
    }
    for (size_t index = 0; index < plan->module_count; index++) {
        Module *module = &plan->modules[index];
        uint64_t size = optional_number(module->entry, "_PrelinkExecutableSize");
        if (!module->selected || !module->interface || !size) continue;
        uint64_t address = number(required(module->entry, "_PrelinkExecutableLoadAddr"));
        if (size > UINT64_MAX - address) fail("kernel interface extent overflow");
        Json *range = json_array();
        push(range, json_uint(shifted(address, plan->slide)));
        push(range, json_uint(shifted(address + size, plan->slide)));
        push(result, range);
    }
    return result;
}
