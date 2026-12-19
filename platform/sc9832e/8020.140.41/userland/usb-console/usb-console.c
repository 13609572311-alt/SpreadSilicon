// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int proc_kmsgbuf(void *, uint32_t);
extern CFMutableDictionaryRef IOServiceMatching(const char *);
extern mach_port_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef);
extern kern_return_t IOServiceOpen(mach_port_t, task_port_t, uint32_t, mach_port_t *);
extern kern_return_t IOServiceClose(mach_port_t);
extern kern_return_t IOObjectRelease(mach_port_t);
extern kern_return_t IOConnectCallMethod(mach_port_t, uint32_t, const uint64_t *, uint32_t,
    const void *, size_t, uint64_t *, uint32_t *, void *, size_t *);

struct stream {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    char *bytes;
    size_t capacity, head, length;
    uint64_t dropped;
};

static void *transmit(void *context)
{
    struct stream *stream = context;
    mach_port_t connection = MACH_PORT_NULL;
    char chunk[4096];
    for (;;) {
        if (!connection) {
            CFMutableDictionaryRef match = IOServiceMatching("UsbSerialData");
            if (!match) { fprintf(stderr, "USB console: cannot allocate service matching dictionary\n"); exit(1); }
            mach_port_t service = IOServiceGetMatchingService(MACH_PORT_NULL, match);
            if (!service) { sleep(1); continue; }
            kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, &connection);
            IOObjectRelease(service);
            if (result != KERN_SUCCESS) { connection = MACH_PORT_NULL; sleep(1); continue; }
        }
        pthread_mutex_lock(&stream->lock);
        while (!stream->length && !stream->dropped) { pthread_cond_wait(&stream->changed, &stream->lock); }
        uint64_t dropped = stream->dropped;
        size_t length;
        if (dropped) {
            length = (size_t)snprintf(chunk, sizeof(chunk), "\n[USB console: %llu log bytes dropped while disconnected]\n",
                (unsigned long long)dropped);
        } else {
            length = stream->length < sizeof(chunk) ? stream->length : sizeof(chunk);
            size_t first = length < stream->capacity - stream->head ? length : stream->capacity - stream->head;
            memcpy(chunk, stream->bytes + stream->head, first);
            memcpy(chunk + first, stream->bytes, length - first);
            stream->head = (stream->head + length) % stream->capacity;
            stream->length -= length;
        }
        pthread_mutex_unlock(&stream->lock);
        kern_return_t result = IOConnectCallMethod(connection, 1, NULL, 0, chunk, length, NULL, NULL, NULL, NULL);
        pthread_mutex_lock(&stream->lock);
        if (result == KERN_SUCCESS) {
            if (dropped) { stream->dropped -= dropped; }
        } else if (!dropped) {
            // A failed transfer may have delivered a prefix; report the lost chunk instead of replaying it silently.
            stream->dropped += length;
        }
        pthread_mutex_unlock(&stream->lock);
        if (result != KERN_SUCCESS) {
            fprintf(stderr, "USB console: transfer failed: 0x%x\n", result);
            IOServiceClose(connection);
            connection = MACH_PORT_NULL;
            sleep(1);
        }
    }
}

static int configure(const char *path)
{
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CFReadStreamRef input = url ? CFReadStreamCreateWithFile(NULL, url) : NULL;
    if (!input || !CFReadStreamOpen(input)) { fprintf(stderr, "USB console: cannot read %s\n", path); return 1; }
    CFErrorRef error = NULL;
    CFPropertyListRef plist = CFPropertyListCreateWithStream(NULL, input, 0, kCFPropertyListMutableContainersAndLeaves, NULL, &error);
    CFReadStreamClose(input);
    CFRelease(input);
    if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        fprintf(stderr, "USB console: USB configuration must be a dictionary\n"); return 1;
    }
    CFDictionaryRef configurations = CFDictionaryGetValue(plist, CFSTR("configurations"));
    if (!configurations || CFGetTypeID(configurations) != CFDictionaryGetTypeID()) {
        fprintf(stderr, "USB console: configurations dictionary is missing\n"); return 1;
    }
    CFIndex count = CFDictionaryGetCount(configurations);
    const void **values = calloc((size_t)count, sizeof(*values));
    if (!values) { fprintf(stderr, "USB console: allocation failed\n"); return 1; }
    CFDictionaryGetKeysAndValues(configurations, NULL, values);
    unsigned modified = 0, matching = 0;
    for (CFIndex i = 0; i < count; ++i) {
        if (CFGetTypeID(values[i]) != CFArrayGetTypeID()) { fprintf(stderr, "USB console: configuration group is not an array\n"); return 1; }
        CFArrayRef group = values[i];
        for (CFIndex j = 0; j < CFArrayGetCount(group); ++j) {
            CFDictionaryRef config = CFArrayGetValueAtIndex(group, j);
            if (CFGetTypeID(config) != CFDictionaryGetTypeID()) { fprintf(stderr, "USB console: configuration entry is not a dictionary\n"); return 1; }
            CFMutableArrayRef interfaces = (CFMutableArrayRef)CFDictionaryGetValue(config, CFSTR("Interfaces"));
            if (!interfaces || CFGetTypeID(interfaces) != CFArrayGetTypeID()) { continue; }
            CFRange range = CFRangeMake(0, CFArrayGetCount(interfaces));
            if (!CFArrayContainsValue(interfaces, range, CFSTR("AppleUSBMux"))) { continue; }
            ++matching;
            CFStringRef serial[] = {CFSTR("UsbSerialControl"), CFSTR("UsbSerialData")};
            for (unsigned k = 0; k < 2; ++k) {
                if (!CFArrayContainsValue(interfaces, CFRangeMake(0, CFArrayGetCount(interfaces)), serial[k])) {
                    CFArrayAppendValue(interfaces, serial[k]); ++modified;
                }
            }
        }
    }
    free(values);
    if (!matching) { fprintf(stderr, "USB console: no AppleUSBMux configuration found\n"); return 1; }
    CFDataRef data = CFPropertyListCreateData(NULL, plist, kCFPropertyListXMLFormat_v1_0, 0, &error);
    struct stat attributes;
    if (!data || stat(path, &attributes)) { fprintf(stderr, "USB console: cannot serialize or stat USB configuration\n"); return 1; }
    size_t temporaryLength = strlen(path) + sizeof(".XXXXXX");
    char *temporary = malloc(temporaryLength);
    if (!temporary) { fprintf(stderr, "USB console: allocation failed\n"); return 1; }
    snprintf(temporary, temporaryLength, "%s.XXXXXX", path);
    int file = mkstemp(temporary);
    if (file < 0) { fprintf(stderr, "USB console: cannot create configuration candidate: %s\n", strerror(errno)); return 1; }
    bool success = !fchown(file, attributes.st_uid, attributes.st_gid) && !fchmod(file, attributes.st_mode & 07777);
    size_t written = 0, length = (size_t)CFDataGetLength(data);
    while (success && written < length) {
        ssize_t result = write(file, CFDataGetBytePtr(data) + written, length - written);
        if (result < 0 && errno == EINTR) { continue; }
        if (result <= 0) { success = false; break; }
        written += (size_t)result;
    }
    if (success) { success = fsync(file) == 0; }
    if (close(file)) { success = false; }
    if (success) { success = rename(temporary, path) == 0; }
    if (!success) {
        fprintf(stderr, "USB console: configuration publication failed: %s\n", strerror(errno));
        if (unlink(temporary)) { fprintf(stderr, "USB console: configuration candidate cleanup failed: %s\n", strerror(errno)); }
        return 1;
    }
    free(temporary);
    CFRelease(data); CFRelease(plist); CFRelease(url);
    if (error) { CFRelease(error); }
    printf("{\"interfaces_added\":%u}\n", modified);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--configure-plist")) { return configure(argv[2]); }
    if (argc != 1) { fprintf(stderr, "Usage: usb-console [--configure-plist FILE]\n"); return 2; }
    if (geteuid()) { fprintf(stderr, "USB console: root is required to read the kernel message buffer\n"); return 1; }
    int ringSize = 0;
    size_t size = sizeof(ringSize);
    if (sysctlbyname("kern.msgbuf", &ringSize, &size, NULL, 0) || ringSize <= 0 || ringSize > 16 * 1024 * 1024) {
        fprintf(stderr, "USB console: invalid kernel message buffer size: %s\n", strerror(errno)); return 1;
    }
    size_t capacity = (size_t)ringSize + 2;
    char *previous = calloc(capacity, 1), *current = malloc(capacity);
    size_t *prefix = calloc(capacity, sizeof(*prefix));
    struct stream stream = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER,
        .capacity = capacity * 4, .bytes = malloc(capacity * 4)};
    if (!previous || !current || !prefix || !stream.bytes) { fprintf(stderr, "USB console: allocation failed\n"); return 1; }
    pthread_t worker;
    int result = pthread_create(&worker, NULL, transmit, &stream);
    if (result) { fprintf(stderr, "USB console: transmitter creation failed: %s\n", strerror(result)); return 1; }
    size_t previousLength = 0;
    for (;;) {
        errno = 0;
        int length = proc_kmsgbuf(current, (uint32_t)capacity);
        if (length <= 0) { fprintf(stderr, "USB console: kernel message buffer read failed: %s\n", strerror(errno)); return 1; }
        size_t currentLength = strnlen(current, (size_t)length);
        // Match the previous snapshot's suffix to the new prefix after the kernel ring wraps.
        prefix[0] = 0;
        for (size_t i = 1, matched = 0; i < currentLength; ++i) {
            while (matched && current[i] != current[matched]) { matched = prefix[matched - 1]; }
            if (current[i] == current[matched]) { ++matched; }
            prefix[i] = matched;
        }
        size_t overlap = 0;
        for (size_t i = 0; i < previousLength && currentLength; ++i) {
            while (overlap && (overlap == currentLength || previous[i] != current[overlap])) { overlap = prefix[overlap - 1]; }
            if (previous[i] == current[overlap]) { ++overlap; }
        }
        size_t append = currentLength - overlap;
        pthread_mutex_lock(&stream.lock);
        if (previousLength && !overlap && currentLength) {
            // Snapshot polling has no kernel sequence number; a missing overlap means continuity was lost.
            static const char warning[] = "\n[USB console: kernel log continuity lost; resending retained snapshot]\n";
            size_t warningLength = sizeof(warning) - 1;
            size_t needed = append + warningLength;
            if (needed > stream.capacity - stream.length) {
                size_t discard = needed - (stream.capacity - stream.length);
                stream.head = (stream.head + discard) % stream.capacity;
                stream.length -= discard;
                stream.dropped += discard;
            }
            for (size_t i = 0; i < warningLength; ++i) {
                stream.bytes[(stream.head + stream.length++) % stream.capacity] = warning[i];
            }
        }
        if (append > stream.capacity - stream.length) {
            size_t discard = append - (stream.capacity - stream.length);
            stream.head = (stream.head + discard) % stream.capacity;
            stream.length -= discard;
            stream.dropped += discard;
        }
        size_t tail = (stream.head + stream.length) % stream.capacity;
        size_t first = append < stream.capacity - tail ? append : stream.capacity - tail;
        memcpy(stream.bytes + tail, current + overlap, first);
        memcpy(stream.bytes, current + overlap + first, append - first);
        stream.length += append;
        pthread_cond_signal(&stream.changed);
        pthread_mutex_unlock(&stream.lock);
        char *swap = previous; previous = current; current = swap;
        previousLength = currentLength;
        usleep(250000);
    }
}
