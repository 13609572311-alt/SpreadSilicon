// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "prelink.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void prelink_command(int argc, char **argv)
{
    if (argc < 4) fail("emit|plan KERNEL KERNELCACHE OPTIONS_JSON [OUTPUT] [LOCAL_MANIFEST ...]");
    bool emit = !strcmp(argv[0], "emit");
    if (!emit && strcmp(argv[0], "plan")) fail("unknown prelink command: %s", argv[0]);
    if (emit && argc < 5) fail("emit requires an output path");
    Json *config = json_read(argv[3], false), *options = config;
    if (get(options, "prelink")) options = required(options, "prelink");
    Plan plan;
    plan_create(&plan, argv[1], argv[2], options);
    if (emit) {
        Json *locals = json_array();
        Json *drivers = get(config, "local_kext");
        if (drivers && count(drivers) != (size_t)(argc - 5)) fail("local kext manifest count disagrees with configuration");
        for (int index = 5; index < argc; index++) {
            Json *manifest = json_read(argv[index], false);
            if (drivers && (!yyjson_mut_equals(required(manifest, "imports"), required(item(drivers, (size_t)(index - 5)), "imports")) || signed_number(required(manifest, "slide")) != signed_number(required(options, "slide"))))
                fail("local kext import configuration changed; rebuild kexts: %s", argv[index]);
            push(locals, json_string(argv[index]));
        }
        Buffer result = emit_image(&plan, locals, text(required(options, "format")));
        write_file(argv[4], &result, true);
        buffer_free(&result);
    }
    json_print(plan.report);
}

int main(int argc, char **argv)
{
    json_arena = yyjson_mut_doc_new(NULL);
    if (!json_arena) fail("JSON arena allocation failed");
    if (argc < 2) fail("expected config, inspect, cache-stubs, trustcache-add, kext, plan or emit");
    if (!strcmp(argv[1], "kext")) kext_command(argc - 2, argv + 2);
    else if (!strcmp(argv[1], "cache-stubs")) cache_stubs_command(argc - 2, argv + 2);
    else if (!strcmp(argv[1], "trustcache-add")) trustcache_command(argc - 2, argv + 2);
    else if (!strcmp(argv[1], "config")) configuration_command(argc - 2, argv + 2);
    else if (!strcmp(argv[1], "inspect")) {
        if (argc != 3) fail("inspect MACHO");
        Buffer data = read_file(argv[2]);
        Macho image = macho_parse(&data, 0);
        json_print(macho_json(&image));
        macho_free(&image); buffer_free(&data);
    } else prelink_command(argc - 1, argv + 1);
    yyjson_mut_doc_free(json_arena);
    return EXIT_SUCCESS;
}
