// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "support.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Json *at_pointer(Json *value, const char *pointer)
{
    if (!*pointer) return value;
    if (*pointer != '/') fail("JSON pointer must start with /: %s", pointer);
    char *copy = strdup(pointer + 1), *cursor = copy, *part;
    while ((part = strsep(&cursor, "/"))) {
        char *slash = replace_text(part, "~1", "/"), *key = replace_text(slash, "~0", "~");
        if (yyjson_mut_is_arr(value)) value = item(value, (size_t)parse_u64(key));
        else value = get(value, key);
        if (!value) fail("missing JSON pointer: %s", pointer);
        free(slash); free(key);
    }
    free(copy);
    return value;
}

static void merge(Json *destination, Json *source)
{
    yyjson_mut_obj_iter iterator;
    yyjson_mut_obj_iter_init(source, &iterator);
    Json *key;
    while ((key = yyjson_mut_obj_iter_next(&iterator))) put(destination, text(key), json_copy(yyjson_mut_obj_iter_get_val(key)));
}

static Json *context_for(Json *config, int argc, char **argv)
{
    Json *context = get(config, "paths") ? json_copy(get(config, "paths")) : json_object();
    if (argc % 2) fail("context overrides require key/value pairs");
    for (int index = 0; index < argc; index += 2) put(context, argv[index], json_string(argv[index + 1]));
    return context;
}

static const char *scalar(Json *value)
{
    if (yyjson_mut_is_str(value)) return text(value);
    if (yyjson_mut_is_ctn(value)) fail("expected scalar configuration value");
    char *result = yyjson_mut_val_write(value, 0, NULL);
    if (!result) fail("configuration serialization failed");
    return result;
}

static char *config_directory(const char *path)
{
    char *directory = strdup(path), *separator = strrchr(directory, '/');
    if (!separator) fail("configuration requires a parent directory: %s", path);
    *separator = '\0';
    separator = strrchr(directory, '/');
    if (!separator) fail("configuration requires a version directory: %s", path);
    *separator = '\0';
    return directory;
}

static Json *normalize_drivers(Json *entries, const char *directory, Json *defaults, bool kext)
{
    Json *drivers = json_array();
    for (size_t index = 0; index < count(entries); index++) {
        Json *entry = item(entries, index);
        Json *driver = yyjson_mut_is_str(entry) ? json_object() : json_copy(entry);
        const char *name = text(yyjson_mut_is_str(entry) ? entry : required(driver, "name"));
        if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) fail("invalid driver name: %s", name);
        for (const unsigned char *cursor = (const unsigned char *)name; *cursor; cursor++)
            if (!(isalnum(*cursor) || *cursor == '_' || *cursor == '-' || *cursor == '.')) fail("invalid driver name: %s", name);
        put(driver, "name", json_string(name));
        Json *sources = get(driver, "sources");
        if (sources && get(driver, "source")) fail("driver %s defines both source and sources", name);
        if (!sources) {
            if (!get(driver, "source")) put(driver, "source", json_string(stringf("%s/drivers/%s/%s.cpp", directory, name, name)));
            sources = json_array();
            push(sources, json_copy(required(driver, "source")));
            put(driver, "sources", sources);
        }
        if (!yyjson_mut_is_arr(sources) || !count(sources)) fail("driver %s requires at least one source", name);
        for (size_t source = 0; source < count(sources); source++) {
            const char *path = text(item(sources, source));
            if (!*path) fail("driver %s has an empty source path", name);
            for (size_t previous = 0; previous < source; previous++)
                if (!strcmp(path, text(item(sources, previous)))) fail("driver %s repeats source: %s", name, path);
        }
        if (kext && !get(driver, "info")) put(driver, "info", json_string(stringf("%s/drivers/%s/Info.plist", directory, name)));
        if (kext && !get(driver, "link_options")) put(driver, "link_options", json_array());
        if (!get(driver, "output")) put(driver, "output", json_string(stringf("{output}/drivers/%s", name)));
        if (!get(driver, "compile_profile") && get(defaults, "compile_profile"))
            put(driver, "compile_profile", json_copy(get(defaults, "compile_profile")));
        push(drivers, driver);
    }
    return drivers;
}

static void workspace_paths(Json *spec, const char *prefix, Json *context, bool provider)
{
    const char *output = text(required(context, "output"));
    char *directory = path_absolute(output, format_text(text(required(spec, "work")), context));
    require_output(output, directory);
    const char *fields[] = {"source_work", "objects", "symbols", "dst"};
    const char *suffixes[] = {"source", "objects", "symbols", "destination"};
    const char *keys[] = {"source", "objects", "symbols", "dst"};
    for (size_t index = 0; index < (provider ? 2u : 4u); index++) {
        char *path = path_join(directory, suffixes[index]);
        put(spec, fields[index], json_string(path));
        put(context, stringf("%s_%s", prefix, keys[index]), json_string(path));
    }
    if (provider) {
        char *archive = path_absolute(directory, text(required(spec, "archive")));
        require_output(directory, archive);
        put(spec, "archive", json_string(archive));
        put(spec, "namespace", json_string(path_join(directory, "namespace.h")));
        put(context, stringf("%s_archive", prefix), json_string(archive));
        put(context, stringf("%s_namespace", prefix), json_copy(required(spec, "namespace")));
    }
}

static void resolve(int argc, char **argv)
{
    if (argc != 5) fail("resolve ROOT DEVICE VERSION VARIANT OUTPUT");
    char *root = path_absolute("/", argv[0]);
    Json *manifest = json_read(path_join(root, stringf("device/%s/version.json", argv[1])), false);
    Json *target = NULL, *versions = required(manifest, "versions");
    for (size_t index = 0; index < count(versions); index++) {
        Json *entry = item(versions, index);
        for (size_t previous = 0; previous < index; previous++)
            if (!strcmp(text(required(entry, "id")), text(required(item(versions, previous), "id")))) fail("duplicate version identifier");
        if (!strcmp(text(required(entry, "id")), argv[2])) target = entry;
    }
    if (!target) fail("unknown version: %s", argv[2]);
    bool variant = false;
    Json *variants = required(target, "variants");
    for (size_t index = 0; index < count(variants); index++) if (!strcmp(text(item(variants, index)), argv[3])) variant = true;
    if (!variant) fail("unknown variant: %s", argv[3]);
    const char *board_path = text(required(target, "config"));
    Json *board = json_read(path_join(root, board_path), false);
    const char *platform_path = text(required(board, "platform_config"));
    Json *config = json_read(path_join(root, platform_path), false);
    if (!get(config, "bootstrap_make")) {
        Json *bootstrap = json_object();
        put(bootstrap, "BUILD_STATIC_LINK", json_uint(1));
        put(bootstrap, "BUILD_XNU_LIBRARY", json_uint(1));
        put(config, "bootstrap_make", bootstrap);
    }
    if (!get(config, "tool_sdks")) put(config, "tool_sdks", json_object());
    if (strcmp(text(required(config, "arch")), text(required(target, "arch")))) fail("platform architecture mismatch");
    char *platform_directory = config_directory(platform_path), *device_directory = config_directory(board_path);
    put(config, "driver", normalize_drivers(required(config, "driver"), platform_directory, NULL, false));
    Json *kext_defaults = required(config, "local_kexts");
    put(config, "local_kext", normalize_drivers(required(config, "local_kext"), platform_directory, kext_defaults, true));
    put(board, "local_kext", normalize_drivers(required(board, "local_kext"), device_directory, kext_defaults, true));
    const char *arrays[] = {"patch_dir", "local_kext"};
    for (size_t index = 0; index < sizeof(arrays) / sizeof(*arrays); index++) {
        Json *source = required(board, arrays[index]), *destination = required(config, arrays[index]);
        for (size_t entry = 0; entry < count(source); entry++) push(destination, json_copy(item(source, entry)));
    }
    Json *drivers = required(config, "local_kext");
    for (size_t index = 0; index < count(drivers); index++) {
        Json *driver = item(drivers, index);
        put(driver, "imports", json_copy(required(required(board, "imports"), text(required(driver, "name")))));
    }
    Json *names = json_object();
    const char *driver_lists[] = {"driver", "local_kext"};
    for (size_t list = 0; list < 2; list++) {
        Json *entries = required(config, driver_lists[list]);
        for (size_t index = 0; index < count(entries); index++) {
            const char *name = text(required(item(entries, index), "name"));
            if (get(names, name)) fail("duplicate driver name: %s", name);
            put(names, name, json_uint(1));
        }
    }
    put(config, "prelink", json_copy(required(board, "prelink")));
    Json *build = required(manifest, "build");
    char *output_base = path_absolute(root, *argv[4] ? argv[4] : text(required(build, "output")));
    char *device = strdup(argv[1]), *separator = strchr(device, '/');
    if (!separator || strchr(separator + 1, '/')) fail("device must be OEM/DEVICE");
    *separator = '\0';
    Json *context = json_object();
    put(context, "tree", json_string(root));
    put(context, "oem", json_string(device));
    put(context, "device", json_string(separator + 1));
    put(context, "version", json_string(argv[2]));
    put(context, "variant", json_string(argv[3]));
    put(context, "platform_dir", json_string(platform_directory));
    put(context, "device_dir", json_string(device_directory));
    const char *machine = text(required(config, "machine_config"));
    put(context, "machine_config", json_string(machine));
    char *machine_lower = strdup(machine);
    for (char *cursor = machine_lower; *cursor; cursor++) *cursor = (char)tolower((unsigned char)*cursor);
    put(context, "machine_config_lower", json_string(machine_lower));
    put(context, "arch", json_copy(required(config, "arch")));
    put(context, "deployment_target", json_copy(required(config, "deployment_target")));
    put(context, "sdk_name", json_copy(required(config, "platform_sdk")));
    char *output = path_absolute(output_base, format_text(text(required(build, "output_pattern")), context));
    require_output(output_base, output);
    put(context, "output", json_string(output));
    const char *kernel_config = text(required(required(target, "kernel_configs"), argv[3]));
    put(context, "kernel_config", json_string(kernel_config));
    char *lowercase = strdup(kernel_config);
    for (char *cursor = lowercase; *cursor; cursor++) *cursor = (char)tolower((unsigned char)*cursor);
    put(context, "kernel_config_lower", json_string(lowercase));
    merge(context, required(required(config, "kernel_options"), kernel_config));
    Json *specs = json_object();
    put(specs, "xnu", json_copy(required(target, "xnu")));
    Json *dependencies = required(target, "dependencies");
    for (size_t index = 0; index < count(dependencies); index++) {
        Json *spec = item(dependencies, index);
        const char *name = text(required(spec, "name"));
        if (get(specs, name)) fail("duplicate dependency: %s", name);
        put(specs, name, json_copy(spec));
    }
    char *reference_root = path_absolute(output_base, text(required(build, "source_cache")));
    Json *references = json_object(), *key;
    yyjson_mut_obj_iter iterator;
    yyjson_mut_obj_iter_init(specs, &iterator);
    while ((key = yyjson_mut_obj_iter_next(&iterator))) {
        const char *name = text(key);
        Json *spec = yyjson_mut_obj_iter_get_val(key);
        if (!get(spec, "sparse_paths")) put(spec, "sparse_paths", json_array());
        char *relative = stringf("%s/%s", name, text(required(spec, "commit")));
        char *reference = path_absolute(reference_root, relative);
        put(references, name, json_string(reference));
        put(context, stringf("%s_source", name), json_string(reference));
        free(relative); free(reference);
    }
    Json *generated = json_array();
    push(generated, json_string("source"));
    const char *modules[] = {"ctf", "firehose"};
    for (size_t index = 0; index < 2; index++) {
        Json *spec = required(config, modules[index]);
        if (!count(spec)) continue;
        workspace_paths(spec, modules[index], context, false);
        push(generated, json_string(stringf("%s_source", modules[index])));
    }
    Json *providers = required(config, "provider");
    for (size_t index = 0; index < count(providers); index++) {
        Json *provider = item(providers, index);
        if (!get(provider, "generate")) put(provider, "generate", json_array());
        const char *name = text(required(provider, "name"));
        for (size_t previous = 0; previous < index; previous++)
            if (!strcmp(name, text(required(item(providers, previous), "name")))) fail("duplicate provider name: %s", name);
        for (size_t module = 0; module < 2; module++)
            if (!strcmp(name, modules[module])) fail("provider name conflicts with workspace: %s", name);
        workspace_paths(provider, name, context, true);
        push(generated, json_string(stringf("%s_source", name)));
    }
    Json *paths = json_copy(context);
    yyjson_mut_obj_iter_init(required(config, "paths"), &iterator);
    while ((key = yyjson_mut_obj_iter_next(&iterator)))
        put(paths, text(key), json_string(path_absolute(output, format_text(text(yyjson_mut_obj_iter_get_val(key)), context))));
    put(paths, "output", json_string(output));
    put(config, "generated_sources", generated);
    for (size_t index = 0; index < count(generated); index++) require_output(output, text(required(paths, text(item(generated, index)))));
    Json *includes = required(config, "include_dir"), *absolute_includes = json_array();
    for (size_t index = 0; index < count(includes); index++) {
        const char *value = text(item(includes, index));
        push(absolute_includes, json_string(path_absolute(root, format_text(value, paths))));
    }
    put(config, "include_dir", absolute_includes);
    put(config, "paths", paths);
    put(config, "references", references);
    put(config, "source_specs", specs);
    if (!get(config, "userland_sources")) put(config, "userland_sources", json_object());
    if (!get(config, "host_build")) put(config, "host_build", json_array());
    put(config, "target_spec", json_copy(target));
    put(config, "device", json_string(argv[1]));
    put(config, "version", json_string(argv[2]));
    put(config, "variant", json_string(argv[3]));
    put(config, "device_tree", json_string(path_absolute(root, text(required(board, "device_tree")))));
    json_print(config);
}

static void compile_arguments(int argc, char **argv)
{
    if (argc < 5) fail("compile CONFIG RECORD SOURCE DESTINATION OPTIONS_POINTER [RUNTIME_HEADER]");
    Json *config = json_read(argv[0], false), *context = required(config, "paths");
    require_output(text(required(context, "output")), argv[3]);
    Json *record = json_read(argv[1], true), *arguments = required(record, "arguments");
    Json *options = *argv[4] ? at_pointer(config, argv[4]) : json_object();
    Json *remove_options = get(options, "record_remove_options"), *remove_flags = get(options, "record_remove_flags");
    Json *command = json_array();
    size_t source_length = strlen(argv[2]);
    bool replaced = false, c_runtime = argc == 6;
    bool c_source = source_length >= 2 && !strcmp(argv[2] + source_length - 2, ".c");
    for (size_t index = 0; index < count(arguments); index++) {
        const char *value = text(item(arguments, index));
        bool omit = false, pair = false;
        for (size_t flag = 0; flag < count(remove_options); flag++) {
            const char *option = text(item(remove_options, flag));
            if (!strcmp(value, option)) { omit = true; pair = true; }
            else if ((!strcmp(option, "-D") || !strcmp(option, "-I")) && !strncmp(value, option, strlen(option))) omit = true;
        }
        for (size_t flag = 0; flag < count(remove_flags); flag++) if (!strcmp(value, text(item(remove_flags, flag)))) omit = true;
        if (!strcmp(value, "-MF") || !strcmp(value, "-MJ") || !strcmp(value, "-MT") || !strcmp(value, "-MQ") || !strcmp(value, "-o")) { omit = true; pair = true; }
        if (value[0] == '-' && value[1] == 'M' && strchr("FJTQ", value[2]) && value[2] && value[3]) omit = true;
        if (pair) { if (++index >= count(arguments)) fail("truncated Clang option"); continue; }
        if (omit || !strcmp(value, "-MD") || !strcmp(value, "-MMD") || !strcmp(value, "-MP")) continue;
        if (c_source && (!strncmp(value, "-std=", 5) || !strncmp(value, "-stdlib=", 8) || !strcmp(value, "-xc++") || !strcmp(value, "--driver-mode=g++") || !strcmp(value, "-fapple-kext"))) continue;
        if (!strcmp(value, text(required(record, "file")))) { value = argv[2]; replaced = true; }
        push(command, json_string(value));
        if (c_source && index == 0) { push(command, json_string("-x")); push(command, json_string("c")); }
    }
    if (!replaced) fail("source argument is absent from Clang record");
    push(command, json_string("-o")); push(command, json_string(argv[3]));
    Json *includes = get(options, "include_dir");
    if (!includes) includes = required(config, "include_dir");
    Json *provider = get(options, "source_work");
    if (provider) {
        context = json_copy(context);
        char *provider_source = format_text(text(provider), context);
        require_output(provider_source, argv[2]);
        put(context, "provider_source", json_string(provider_source));
    }
    for (size_t index = 0; index < count(includes); index++) {
        push(command, json_string("-I")); push(command, json_string(format_text(text(item(includes, index)), context)));
    }
    Json *extra = format_array(get(options, "compile_options"), context);
    Json *profile = get(options, "compile_profile");
    if (profile) {
        Json *shared = format_array(required(required(config, "compile_profiles"), text(profile)), context);
        for (size_t index = 0; index < count(shared); index++) push(command, json_copy(item(shared, index)));
    }
    for (size_t index = 0; index < count(extra); index++) push(command, json_copy(item(extra, index)));
    if (c_runtime) { push(command, json_string("-include")); push(command, json_string(argv[5])); }
    print_arguments(command);
}

void configuration_command(int argc, char **argv)
{
    if (!argc) fail("missing configuration command");
    const char *command = argv[0]; argc--; argv++;
    if (!strcmp(command, "resolve")) { resolve(argc, argv); return; }
    if (!strcmp(command, "compile")) { compile_arguments(argc, argv); return; }
    if (!strcmp(command, "xcodebuild")) {
        if (argc != 2) fail("xcodebuild CONFIG OPTIONS_POINTER");
        Json *config = json_read(argv[0], false), *context = required(config, "paths"), *spec = at_pointer(config, argv[1]);
        Json *arguments = json_array();
        const char *start[] = {"xcodebuild", "install", "-project"};
        for (size_t index = 0; index < 3; index++) push(arguments, json_string(start[index]));
        push(arguments, json_string(path_join(text(required(spec, "source_work")), text(required(spec, "project")))));
        Json *targets = required(spec, "targets");
        for (size_t index = 0; index < count(targets); index++) {
            push(arguments, json_string("-target")); push(arguments, json_copy(item(targets, index)));
        }
        const char *fields[] = {"config", "sdk"};
        const char *flags[] = {"-configuration", "-sdk"};
        for (size_t index = 0; index < 2; index++) {
            push(arguments, json_string(flags[index]));
            push(arguments, json_string(format_text(text(required(spec, fields[index])), context)));
        }
        push(arguments, json_string("-jobs")); push(arguments, json_copy(required(context, "jobs")));
        const char *arch = format_text(text(required(spec, "arch")), context);
        push(arguments, json_string(stringf("ARCHS=%s", arch)));
        push(arguments, json_string(stringf("VALID_ARCHS=%s", arch)));
        push(arguments, json_string("ONLY_ACTIVE_ARCH=NO"));
        push(arguments, json_string("CODE_SIGNING_ALLOWED=NO"));
        Json *key;
        yyjson_mut_obj_iter iterator;
        yyjson_mut_obj_iter_init(required(spec, "settings"), &iterator);
        while ((key = yyjson_mut_obj_iter_next(&iterator)))
            push(arguments, json_string(stringf("%s=%s", text(key), format_text(scalar(yyjson_mut_obj_iter_get_val(key)), context))));
        print_arguments(arguments); return;
    }
    if (!strcmp(command, "guard")) {
        if (argc != 2) fail("guard CONFIG PATH");
        Json *config = json_read(argv[0], false);
        require_output(text(required(required(config, "paths"), "output")), argv[1]); return;
    }
    if (!strcmp(command, "set")) {
        if (argc < 3 || (argc - 1) % 2) fail("set CONFIG KEY VALUE [...]");
        Json *config = json_read(argv[0], false);
        for (int index = 1; index < argc; index += 2) put(required(config, "paths"), argv[index], json_string(argv[index + 1]));
        json_write(argv[0], config); return;
    }
    if (!strcmp(command, "query")) {
        if (argc < 3) fail("query FILE POINTER raw|args|keys|pairs|count|json [KEY VALUE ...]");
        Json *config = json_read(argv[0], true), *value = at_pointer(config, argv[1]);
        Json *context = context_for(config, argc - 3, argv + 3);
        const char *mode = argv[2];
        if (!strcmp(mode, "json")) json_print(value);
        else if (!strcmp(mode, "count")) printf("%zu\n", count(value));
        else if (!strcmp(mode, "raw")) puts(format_text(scalar(value), context));
        else if (!strcmp(mode, "args")) print_arguments(format_array(value, context));
        else if (!strcmp(mode, "keys") || !strcmp(mode, "pairs")) {
            Json *result = json_array(), *key;
            yyjson_mut_obj_iter iterator;
            yyjson_mut_obj_iter_init(value, &iterator);
            while ((key = yyjson_mut_obj_iter_next(&iterator))) {
                push(result, json_copy(key));
                if (!strcmp(mode, "pairs")) push(result, json_string(format_text(scalar(yyjson_mut_obj_iter_get_val(key)), context)));
            }
            print_arguments(result);
        } else fail("unknown query output mode: %s", mode);
        return;
    }
    if (!strcmp(command, "firehose")) {
        if (argc != 2) fail("firehose CONFIG PROJECT_CONFIG");
        Json *config = json_read(argv[0], false), *spec = required(config, "firehose");
        Buffer input = read_file(argv[1]); buffer_append(&input, "", 1);
        char *content = strdup((char *)input.data);
        Json *replacements = required(spec, "replace");
        for (size_t index = 0; index < count(replacements); index++) {
            Json *entry = item(replacements, index);
            char *updated = replace_text(content, text(required(entry, "old")), text(required(entry, "new")));
            free(content); content = updated;
        }
        char *suffix = format_text(text(required(spec, "header_suffix")), required(config, "paths")), *cursor = content, *line;
        Buffer output = {0};
        while ((line = strsep(&cursor, "\n"))) {
            if (!cursor && !*line) break;
            buffer_append(&output, line, strlen(line));
            if (!strncmp(line, "HEADER_SEARCH_PATHS =", 21)) buffer_append(&output, suffix, strlen(suffix));
            buffer_append(&output, "\n", 1);
        }
        write_file(argv[1], &output, false); free(content); free(suffix); buffer_free(&input); buffer_free(&output); return;
    }
    fail("unknown configuration command: %s", command);
}
