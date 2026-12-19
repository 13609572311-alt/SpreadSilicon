// SPDX-License-Identifier: BSD-2-Clause

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <libkern/kxld.h>
#include <mach-o/loader.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct input_image {
    unsigned char *data;
    size_t size;
};

struct arm_placement {
    uint64_t address;
    size_t size;
};

static kxld_addr_t allocate_arm_kext(size_t size, KXLDAllocateFlags *flags, void *context)
{
    struct arm_placement *placement = context;
    if (!size || placement->address > UINT32_MAX || size > UINT64_C(0x100000000) - placement->address) {
        errx(1, "linked kext exceeds ARM32 address space");
    }
    *flags = kKxldAllocateDefault;
    placement->size = size;
    return placement->address;
}

static struct input_image read_image(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd == -1) {
        err(1, "%s", path);
    }
    struct stat info;
    if (fstat(fd, &info) == -1) {
        err(1, "%s", path);
    }
    if (info.st_size <= 0 || (uintmax_t)info.st_size > SIZE_MAX) {
        errx(1, "%s: invalid image size", path);
    }
    unsigned char *data = mmap(NULL, (size_t)info.st_size,
        PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) {
        err(1, "%s", path);
    }
    if (close(fd) == -1) {
        err(1, "%s", path);
    }
    return (struct input_image){data, (size_t)info.st_size};
}

static uint64_t parse_address(const char *value)
{
    char *end;
    errno = 0;
    unsigned long long address = strtoull(value, &end, 0);
    if (errno || !*value || *value == '-' || *end || (address & 4095)) {
        errx(1, "invalid page-aligned address: %s", value);
    }
    return address;
}

static void log_linker(KXLDLogSubsystem subsystem, KXLDLogLevel level,
    const char *format, va_list arguments, void *context)
{
    (void)subsystem;
    (void)level;
    (void)context;
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
}

int main(int argc, char **argv)
{
    if (argc != 6 && argc != 10) {
        errx(1, "usage: %s kext dependency output identifier text [text-exec data-const data linkedit]", argv[0]);
    }
    struct input_image kext = read_image(argv[1]);
    struct input_image dependency = read_image(argv[2]);
    struct mach_header header;
    if (kext.size < sizeof(header)) {
        errx(1, "%s: truncated Mach-O header", argv[1]);
    }
    memcpy(&header, kext.data, sizeof(header));
    bool arm32 = header.magic == MH_MAGIC && header.cputype == CPU_TYPE_ARM &&
        header.cpusubtype == CPU_SUBTYPE_ARM_V7K;
    bool arm64 = header.magic == MH_MAGIC_64 && header.cputype == CPU_TYPE_ARM64 &&
        header.cpusubtype == CPU_SUBTYPE_ARM64_ALL && kext.size >= sizeof(struct mach_header_64);
    if ((!arm32 && !arm64) || (arm32 && argc != 6) || (arm64 && argc != 10)) {
        errx(1, "expected ARMv7k with one base address or ARM64 with five segment addresses");
    }
    splitKextLinkInfo image = {
        .kextExecutable = kext.data,
        .kextSize = kext.size,
        .vmaddr_TEXT = parse_address(argv[5]),
    };
    if (arm64) {
        image.vmaddr_TEXT_EXEC = parse_address(argv[6]);
        image.vmaddr_DATA_CONST = parse_address(argv[7]);
        image.vmaddr_DATA = parse_address(argv[8]);
        image.vmaddr_LINKEDIT = parse_address(argv[9]);
    }
    struct arm_placement placement = {.address = image.vmaddr_TEXT};
    KXLDDependency library = {
        .kext = dependency.data,
        .kext_size = dependency.size,
        .kext_name = argv[2],
        .is_direct_dependency = true,
    };
    KXLDContext *context;
    kern_return_t status = kxld_create_context(&context, arm32 ? allocate_arm_kext : NULL, log_linker,
        kKXLDFlagIncludeRelocs, header.cputype, header.cpusubtype, 4096);
    if (status != KERN_SUCCESS) {
        errx(1, "kxld_create_context: %d", status);
    }
    kxld_addr_t kmod_info;
    if (arm32) {
        status = kxld_link_file(context, kext.data, kext.size, argv[4], &placement,
            &library, 1, &image.linkedKext, &kmod_info);
        image.linkedKextSize = placement.size;
    } else {
        status = kxld_link_split_file(context, &image, argv[4], NULL, &library, 1, &kmod_info);
    }
    if (status != KERN_SUCCESS) {
        errx(1, "%s: %d", arm32 ? "kxld_link_file" : "kxld_link_split_file", status);
    }
    int fd = open(argv[3], O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd == -1) {
        err(1, "%s", argv[3]);
    }
    size_t written = 0;
    while (written < image.linkedKextSize) {
        ssize_t count = write(fd, image.linkedKext + written, image.linkedKextSize - written);
        if (count == -1) {
            if (errno == EINTR) {
                continue;
            }
            err(1, "%s", argv[3]);
        }
        if (!count) {
            errx(1, "%s: short write", argv[3]);
        }
        written += (size_t)count;
    }
    if (close(fd) == -1) {
        err(1, "%s", argv[3]);
    }
    printf("{\"kmod_info\":%" PRIu64 ",\"bytes\":%zu",
        (uint64_t)kmod_info, image.linkedKextSize);
    if (arm32) {
        puts(",\"arch\":\"armv7k\"}");
    } else {
        printf(",\"kaslr_offsets\":[");
        for (uint32_t index = 0; index < image.kaslr_offsets_count; index++) {
            printf("%s%" PRIu32, index ? "," : "", image.kaslr_offsets[index]);
        }
        puts("]}");
    }
    kxld_destroy_context(context);
    free(image.linkedKext);
    free(image.kaslr_offsets);
    if (munmap(kext.data, kext.size) == -1 || munmap(dependency.data, dependency.size) == -1) {
        err(1, "munmap");
    }
    return 0;
}
