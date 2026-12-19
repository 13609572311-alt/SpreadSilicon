// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/ipc_mig.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSUnserialize.h>
#include <corecrypto/ccchacha20poly1305.h>
#include <libkern/crypto/crypto_internal.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <sys/stdio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include "SoftwareKeybag.h"
#include "SoftwareKeyWrap.h"

namespace {
constexpr UInt32 kLockAssertionTypeCount = 5;
constexpr UInt8 kDeviceLockStateDisabled = 3;
constexpr UInt32 kBagHandleCount = 32;
constexpr size_t kMaximumKeybagFileSize = 65536;

struct BinaryKeybagPlist {
    const UInt8 *bytes;
    size_t size;
    UInt64 objectCount = 0;
    size_t table = 0;
    UInt8 offsetSize = 0;
    UInt8 referenceSize = 0;

    bool integer(size_t position, UInt8 width, UInt64 &value) const {
        if (!width || width > sizeof(value) || position > size || width > size - position) { return false; }
        value = 0;
        for (UInt8 index = 0; index < width; index++) { value = (value << 8) | bytes[position + index]; }
        return true;
    }

    bool object(UInt64 reference, UInt8 &type, size_t &data, UInt64 &count) const {
        UInt64 offset;
        if (reference >= objectCount || !integer(table + static_cast<size_t>(reference) * offsetSize, offsetSize, offset) ||
            offset < 8 || offset >= table) { return false; }
        type = bytes[offset] >> 4;
        count = bytes[offset] & 15;
        data = static_cast<size_t>(offset) + 1;
        if (count == 15) {
            if (data >= table || (bytes[data] >> 4) != 1 || (bytes[data] & 15) > 3) { return false; }
            UInt8 width = static_cast<UInt8>(1U << (bytes[data++] & 15));
            if (width > table - data || !integer(data, width, count)) { return false; }
            data += width;
        }
        return true;
    }

    bool string(UInt64 reference, const char *expected) const {
        UInt8 type;
        size_t data;
        UInt64 count;
        if (!object(reference, type, data, count) || count != strlen(expected) || (type != 5 && type != 6)) { return false; }
        size_t width = type == 6 ? 2 : 1;
        if (count > (table - data) / width) { return false; }
        for (size_t index = 0; index < count; index++) {
            if ((width == 2 && bytes[data + index * width]) ||
                bytes[data + index * width + width - 1] != static_cast<UInt8>(expected[index])) { return false; }
        }
        return true;
    }

    int decode(SoftwareKeybag &bag) {
        if (size < 40) { return EILSEQ; }
        size_t trailer = size - 32;
        offsetSize = bytes[trailer + 6];
        referenceSize = bytes[trailer + 7];
        UInt64 root, tableOffset;
        if (!offsetSize || offsetSize > 8 || !referenceSize || referenceSize > 8 ||
            !integer(trailer + 8, 8, objectCount) || !integer(trailer + 16, 8, root) ||
            !integer(trailer + 24, 8, tableOffset) || tableOffset < 8 || tableOffset >= trailer ||
            !objectCount) { return EILSEQ; }
        table = static_cast<size_t>(tableOffset);
        if (objectCount > (trailer - table) / offsetSize) { return EILSEQ; }
        UInt8 type;
        size_t data;
        UInt64 count;
        if (!object(root, type, data, count) || type != 13 || count > (table - data) / (2U * referenceSize)) { return EILSEQ; }
        bool haveVersion = false;
        bool haveKeys = false;
        for (size_t index = 0; index < count; index++) {
            UInt64 key, value;
            if (!integer(data + index * referenceSize, referenceSize, key) ||
                !integer(data + (static_cast<size_t>(count) + index) * referenceSize, referenceSize, value)) { return EILSEQ; }
            if (string(key, "KeyBagVersion")) {
                if (haveVersion) { return EILSEQ; }
                if (!string(value, "1")) { return ENOTSUP; }
                haveVersion = true;
            } else if (string(key, "KeyBagKeys")) {
                if (haveKeys) { return EILSEQ; }
                UInt8 valueType;
                size_t valueData;
                UInt64 valueCount;
                if (!object(value, valueType, valueData, valueCount) || valueType != 4 || valueCount > table - valueData) { return EILSEQ; }
                if (valueCount != sizeof(bag)) { return ENOTSUP; }
                memcpy(&bag, bytes + valueData, sizeof(bag));
                if (!software_keybag_valid(&bag)) { return ENOTSUP; }
                haveKeys = true;
            }
        }
        return haveVersion && haveKeys ? 0 : EILSEQ;
    }
};

int readKeybag(vnode_t file, vfs_context_t context, SoftwareKeybag &bag)
{
    struct vnode_attr attributes;
    VATTR_INIT(&attributes);
    VATTR_WANTED(&attributes, va_uid);
    VATTR_WANTED(&attributes, va_mode);
    VATTR_WANTED(&attributes, va_data_size);
    int error = vnode_getattr(file, &attributes, context);
    if (error) { return error; }
    if (!vnode_isreg(file) || !VATTR_IS_SUPPORTED(&attributes, va_uid) ||
        !VATTR_IS_SUPPORTED(&attributes, va_mode) || !VATTR_IS_SUPPORTED(&attributes, va_data_size) ||
        attributes.va_uid || (attributes.va_mode & 022) || vnode_vfsisrdonly(file)) { return EPERM; }
    if (!attributes.va_data_size) { return EILSEQ; }
    if (attributes.va_data_size > kMaximumKeybagFileSize) { return EFBIG; }
    size_t size = static_cast<size_t>(attributes.va_data_size);
    auto *buffer = static_cast<char *>(IOMalloc(size + 1));
    if (!buffer) { return ENOMEM; }
    int residual = 0;
    error = vn_rdwr(UIO_READ, file, buffer, static_cast<int>(size), 0, UIO_SYSSPACE,
                    0, vfs_context_ucred(context), &residual, vfs_context_proc(context));
    if (!error && residual) { error = EIO; }
    if (!error && size >= 8 && !memcmp(buffer, "bplist00", 8)) {
        BinaryKeybagPlist plist = {reinterpret_cast<const UInt8 *>(buffer), size};
        error = plist.decode(bag);
    } else if (!error) {
        buffer[size] = 0;
        OSObject *object = OSUnserializeXML(buffer);
        auto *dictionary = OSDynamicCast(OSDictionary, object);
        auto *version = dictionary ? OSDynamicCast(OSString, dictionary->getObject("KeyBagVersion")) : nullptr;
        auto *keys = dictionary ? OSDynamicCast(OSData, dictionary->getObject("KeyBagKeys")) : nullptr;
        if (!version || !keys) {
            error = EILSEQ;
        } else if (!version->isEqualTo("1") || keys->getLength() != sizeof(bag)) {
            error = ENOTSUP;
        } else {
            memcpy(&bag, keys->getBytesNoCopy(), sizeof(bag));
            if (!software_keybag_valid(&bag)) { error = ENOTSUP; }
        }
        if (keys) { bzero(const_cast<void *>(keys->getBytesNoCopy()), keys->getLength()); }
        if (object) { object->release(); }
    }
    bzero(buffer, size + 1);
    IOFree(buffer, size + 1);
    return error;
}

int writeKeybag(vnode_t file, vfs_context_t context, const SoftwareKeybag &bag)
{
    auto *dictionary = OSDictionary::withCapacity(2);
    auto *version = OSString::withCString("1");
    auto *keys = OSData::withBytes(&bag, sizeof(bag));
    auto *xml = OSSerialize::withCapacity(512);
    int error = ENOMEM;
    if (dictionary && version && keys && xml && dictionary->setObject("KeyBagVersion", version) &&
        dictionary->setObject("KeyBagKeys", keys) && xml->addString("<plist version=\"1.0\">") &&
        dictionary->serialize(xml) && xml->addString("</plist>")) {
        int residual = 0;
        error = vn_rdwr(UIO_WRITE, file, xml->text(), static_cast<int>(xml->getLength() - 1),
                        0, UIO_SYSSPACE, IO_SYNC, vfs_context_ucred(context), &residual,
                        vfs_context_proc(context));
        if (!error && residual) { error = EIO; }
        if (!error) { error = VNOP_FSYNC(file, MNT_WAIT, context); }
    }
    if (xml) { bzero(xml->text(), xml->getLength()); xml->release(); }
    if (keys) { bzero(const_cast<void *>(keys->getBytesNoCopy()), keys->getLength()); keys->release(); }
    if (version) { version->release(); }
    if (dictionary) { dictionary->release(); }
    return error;
}
}

class AppleKeyStoreUserClient;

class AppleKeyStore : public IOService {
    OSDeclareDefaultStructors(AppleKeyStore)
    friend class AppleKeyStoreUserClient;
    IOLock *stateLock = nullptr;
    IOLock *fileLock = nullptr;
    char keybagDirectory[MAXPATHLEN] = {};
    char keybagPath[MAXPATHLEN] = {};
    char writingPath[MAXPATHLEN] = {};
    AppleKeyStoreUserClient *clients = nullptr;
    bool locked = false;
    bool notificationStateSet = false;
    struct Bag {
        SoftwareKeybag contents = {};
        bool present = false;
        bool locked = false;
        AppleKeyStoreUserClient *owner = nullptr;
    } bags[kBagHandleCount];
    bool hasBag(UInt64 handle, AppleKeyStoreUserClient *client) const {
        return handle < kBagHandleCount && bags[handle].present && (!handle || bags[handle].owner == client);
    }
    void setLocked(bool value);
    bool hasLockAssertions();
    IOReturn ensureSystemBag();
public:
    bool start(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
};

class AppleKeyStoreUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleKeyStoreUserClient)
    friend class AppleKeyStore;
    struct Notification {
        mach_port_t port = MACH_PORT_NULL;
        io_user_reference_t reference = 0;
    } notifications[2];
    AppleKeyStore *store = nullptr;
    bool connected = false;
    AppleKeyStoreUserClient *next = nullptr;
    UInt64 reportedSelectors[2] = {};
    OSArray *lockAssertions[kLockAssertionTypeCount] = {};
    void disconnect();
    IOReturn cryptKey(bool, IOExternalMethodArguments *);
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOService *getService() override { return store; }
    IOReturn clientClose() override;
    IOReturn registerNotificationPort(mach_port_t, UInt32, io_user_reference_t) override;
    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override;
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService)
OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient)

bool AppleKeyStore::start(IOService *provider)
{
    if (!IOService::start(provider)) { return false; }
    stateLock = IOLockAlloc();
    fileLock = IOLockAlloc();
    auto *path = OSDynamicCast(OSString, getProperty("SystemKeybagPath"));
    auto *mount = OSDynamicCast(OSString, getProperty("DataMountPath"));
    if (!stateLock || !fileLock || !path || !mount ||
        path->getCStringNoCopy()[0] != '/' || mount->getCStringNoCopy()[0] != '/' ||
        strlcpy(keybagPath, path->getCStringNoCopy(), sizeof(keybagPath)) >= sizeof(keybagPath) ||
        snprintf(writingPath, sizeof(writingPath), "%s.writing", keybagPath) >= static_cast<int>(sizeof(writingPath))) {
        return false;
    }
    strlcpy(keybagDirectory, keybagPath, sizeof(keybagDirectory));
    char *separator = strrchr(keybagDirectory, '/');
    if (!separator || !separator[1]) { return false; }
    *separator = 0;
    if (strncmp(keybagDirectory, mount->getCStringNoCopy(), mount->getLength()) ||
        keybagDirectory[mount->getLength()] != '/') { return false; }
    setName("AppleKeyStore");
    setProperty("DataProtectionSupported", false);
    registerService();
    IOLog("AppleKeyStoreState: software keybag service ready\n");
    return true;
}

void AppleKeyStore::free()
{
    for (auto &bag : bags) { software_keybag_clear(&bag.contents); }
    if (stateLock) { IOLockFree(stateLock); }
    if (fileLock) { IOLockFree(fileLock); }
    IOService::free();
}

IOReturn AppleKeyStore::ensureSystemBag()
{
    IOLockLock(fileLock);
    IOLockLock(stateLock);
    bool present = bags[0].present;
    IOLockUnlock(stateLock);
    if (present) { IOLockUnlock(fileLock); return kIOReturnSuccess; }

    auto *mountPath = OSDynamicCast(OSString, getProperty("DataMountPath"));
    vfs_context_t context = vfs_context_create(nullptr);
    vnode_t dataRoot = nullptr;
    vnode_t directory = nullptr;
    SoftwareKeybag contents = {};
    int error = [&]() -> int {
        int result = vfs_context_suser(context);
        if (result) { return result; }
        result = vnode_lookup(mountPath->getCStringNoCopy(), VNODE_LOOKUP_NOFOLLOW, &dataRoot, context);
        if (result) { return result; }
        // A query before the Data mount must not create files in the covered root directory.
        mount_t mount = vnode_mount(dataRoot);
        if (!vnode_isdir(dataRoot) || vnode_vfsisrdonly(dataRoot) ||
            strcmp(vfs_statfs(mount)->f_mntonname, mountPath->getCStringNoCopy())) { return ENXIO; }
        result = vnode_lookup(keybagDirectory, VNODE_LOOKUP_NOFOLLOW, &directory, context);
        if (result == ENOENT) {
            struct vnode_attr attributes;
            VATTR_INIT(&attributes);
            VATTR_SET(&attributes, va_mode, 0700);
            VATTR_SET(&attributes, va_uid, 0);
            VATTR_SET(&attributes, va_gid, 0);
            result = mkdir1at(context, reinterpret_cast<user_addr_t>(keybagDirectory), &attributes,
                             AT_FDCWD, UIO_SYSSPACE);
            if (result && result != EEXIST) { return result; }
            result = vnode_lookup(keybagDirectory, VNODE_LOOKUP_NOFOLLOW, &directory, context);
            if (result) { return result; }
            result = VNOP_FSYNC(dataRoot, MNT_WAIT, context);
        }
        if (result) { return result; }
        struct vnode_attr attributes;
        VATTR_INIT(&attributes);
        VATTR_WANTED(&attributes, va_uid);
        VATTR_WANTED(&attributes, va_mode);
        result = vnode_getattr(directory, &attributes, context);
        if (result) { return result; }
        if (!vnode_isdir(directory) || vnode_mount(directory) != mount ||
            !VATTR_IS_SUPPORTED(&attributes, va_uid) || !VATTR_IS_SUPPORTED(&attributes, va_mode) ||
            attributes.va_uid || (attributes.va_mode & 077)) { return EPERM; }

        vnode_t file = nullptr;
        bool corruptMainFile = false;
        result = vnode_open(keybagPath, FREAD | O_NOFOLLOW, 0, 0, &file, context);
        if (!result) {
            result = readKeybag(file, context, contents);
            int closeResult = vnode_close(file, FREAD, context);
            if (!result) { result = closeResult; }
            if (result != EILSEQ) { return result; }
            corruptMainFile = true;
        }
        if (!corruptMainFile && result != ENOENT) { return result; }

        // An interrupted first save can leave an unpublished, complete keybag.
        result = vnode_open(writingPath, FREAD | O_NOFOLLOW, 0, 0, &file, context);
        if (!result) {
            result = readKeybag(file, context, contents);
            int closeResult = vnode_close(file, FREAD, context);
            if (!result) { result = closeResult; }
            if (corruptMainFile) { return result; }
            if (result == EILSEQ) {
                result = unlink1(context, nullptr, reinterpret_cast<user_addr_t>(writingPath), UIO_SYSSPACE, 0);
                if (!result) { result = ENOENT; }
            }
        }
        if (corruptMainFile) { return result == ENOENT ? EILSEQ : result; }
        if (result == ENOENT) {
            software_keybag_init(&contents);
            read_random(contents.uuid, sizeof(contents.uuid));
            read_random(contents.key, sizeof(contents.key));
            contents.uuid[6] = (contents.uuid[6] & 15) | 0x40;
            contents.uuid[8] = (contents.uuid[8] & 63) | 0x80;
            result = vnode_open(writingPath, FWRITE | O_CREAT | O_EXCL | O_NOFOLLOW, 0600, 0, &file, context);
            if (result) { return result; }
            result = writeKeybag(file, context, contents);
            int closeResult = vnode_close(file, FWRITE, context);
            if (!result) { result = closeResult; }
            if (result) {
                int unlinkResult = unlink1(context, nullptr, reinterpret_cast<user_addr_t>(writingPath), UIO_SYSSPACE, 0);
                if (unlinkResult) { IOLog("AppleKeyStoreState: temporary keybag cleanup failed: %d\n", unlinkResult); }
                return result;
            }
        }
        if (result) { return result; }
        result = renameat_internal(context, AT_FDCWD, reinterpret_cast<user_addr_t>(writingPath),
                                   AT_FDCWD, reinterpret_cast<user_addr_t>(keybagPath), UIO_SYSSPACE,
                                   RENAME_EXCL | RENAME_NOFOLLOW_ANY);
        if (result) { return result; }
        return VNOP_FSYNC(directory, MNT_WAIT, context);
    }();
    if (directory) { vnode_put(directory); }
    if (dataRoot) { vnode_put(dataRoot); }
    vfs_context_rele(context);
    if (!error) {
        IOLockLock(stateLock);
        bags[0].contents = contents;
        bags[0].present = true;
        IOLockUnlock(stateLock);
    } else {
        IOLog("AppleKeyStoreState: system keybag initialization failed: %d\n", error);
    }
    software_keybag_clear(&contents);
    IOLockUnlock(fileLock);
    return !error ? kIOReturnSuccess : error == ENXIO ? kIOReturnNotReady : kIOReturnIOError;
}

IOReturn AppleKeyStore::newUserClient(task_t task, void *security, UInt32 type,
                                    OSDictionary *properties, IOUserClient **result)
{
    *result = nullptr;
    if (type != 0) { return kIOReturnUnsupported; }
    auto *client = new AppleKeyStoreUserClient;
    if (!client) { return kIOReturnNoMemory; }
    if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    *result = client;
    return kIOReturnSuccess;
}

bool AppleKeyStoreUserClient::start(IOService *provider)
{
    store = OSDynamicCast(AppleKeyStore, provider);
    if (!store || !IOUserClient::start(provider)) { store = nullptr; return false; }
    store->retain();
    for (auto &assertions : lockAssertions) {
        assertions = OSArray::withCapacity(1);
        if (!assertions) { return false; }
    }
    IOLockLock(store->stateLock);
    connected = true;
    next = store->clients;
    store->clients = this;
    IOLockUnlock(store->stateLock);
    return true;
}

void AppleKeyStoreUserClient::disconnect()
{
    if (!store) { return; }
    IOLockLock(store->stateLock);
    if (!connected) { IOLockUnlock(store->stateLock); return; }
    connected = false;
    for (UInt32 handle = 1; handle < kBagHandleCount; handle++) {
        auto &bag = store->bags[handle];
        if (bag.owner != this) { continue; }
        software_keybag_clear(&bag.contents);
        bag.present = false;
        bag.locked = false;
        bag.owner = nullptr;
    }
    for (auto *assertions : lockAssertions) { assertions->flushCollection(); }
    for (auto **entry = &store->clients; *entry; entry = &(*entry)->next) {
        if (*entry == this) { *entry = next; break; }
    }
    for (auto &notification : notifications) {
        if (notification.port != MACH_PORT_NULL) {
            releaseNotificationPort(notification.port);
            notification.port = MACH_PORT_NULL;
        }
    }
    IOLockUnlock(store->stateLock);
}

void AppleKeyStoreUserClient::stop(IOService *provider)
{
    disconnect();
    IOUserClient::stop(provider);
}

void AppleKeyStoreUserClient::free()
{
    disconnect();
    for (auto *assertions : lockAssertions) {
        if (assertions) { assertions->release(); }
    }
    if (store) { store->release(); }
    IOUserClient::free();
}

IOReturn AppleKeyStoreUserClient::clientClose()
{
    disconnect();
    terminate();
    return kIOReturnSuccess;
}

IOReturn AppleKeyStoreUserClient::registerNotificationPort(mach_port_t port, UInt32 type,
                                                         io_user_reference_t reference)
{
    if (!store || type != 0 || (reference != 42 && reference != 43)) {
        if (port != MACH_PORT_NULL) { releaseNotificationPort(port); }
        return store ? kIOReturnUnsupported : kIOReturnNotOpen;
    }
    IOLockLock(store->stateLock);
    if (!connected) {
        if (port != MACH_PORT_NULL) { releaseNotificationPort(port); }
        IOLockUnlock(store->stateLock);
        return kIOReturnNotOpen;
    }
    Notification *slot = nullptr;
    for (auto &notification : notifications) {
        if (notification.port != MACH_PORT_NULL && notification.reference == reference) {
            slot = &notification;
            break;
        }
        if (!slot && notification.port == MACH_PORT_NULL) { slot = &notification; }
    }
    if (slot) {
        if (slot->port != MACH_PORT_NULL) { releaseNotificationPort(slot->port); }
        slot->port = port;
        slot->reference = reference;
    } else if (port != MACH_PORT_NULL) {
        releaseNotificationPort(port);
    }
    IOLockUnlock(store->stateLock);
    return slot ? kIOReturnSuccess : kIOReturnNoResources;
}

bool AppleKeyStore::hasLockAssertions()
{
    UInt64 now;
    clock_get_uptime(&now);
    bool active = false;
    for (auto *client = clients; client; client = client->next) {
        for (auto *assertions : client->lockAssertions) {
            for (unsigned index = assertions->getCount(); index > 0;) {
                --index;
                auto *entry = static_cast<OSNumber *>(assertions->getObject(index));
                UInt64 deadline = entry->unsigned64BitValue();
                if (!deadline || deadline > now) { active = true; }
                else { assertions->removeObject(index); }
            }
        }
    }
    return active;
}

void AppleKeyStore::setLocked(bool value)
{
    bags[0].locked = value;
    if (locked == value) { return; }
    locked = value;
    struct Message {
        mach_msg_header_t header;
        UInt32 handle;
        UInt32 lockState;
    } message = {};
    message.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    message.header.msgh_size = sizeof(message);
    message.handle = 0;
    message.lockState = locked;
    for (auto *client = clients; client; client = client->next) {
        for (const auto &notification : client->notifications) {
            if (notification.port == MACH_PORT_NULL ||
                (notification.reference != 42 && notification.reference != 43)) { continue; }
            message.header.msgh_remote_port = notification.port;
            message.header.msgh_id = static_cast<mach_msg_id_t>(notification.reference);
            mach_msg_return_t result = mach_msg_send_from_kernel_with_options(
                &message.header, sizeof(message), MACH_SEND_TIMEOUT, 0);
            if (result != MACH_MSG_SUCCESS) {
                IOLog("AppleKeyStoreState: notification %u failed: 0x%x\n",
                      message.header.msgh_id, result);
            }
        }
    }
}

IOReturn AppleKeyStoreUserClient::cryptKey(bool wrapping, IOExternalMethodArguments *args)
{
    if (args->scalarInputCount != 2 || args->scalarOutputCount != (wrapping ? 1U : 0U) ||
        (wrapping && !args->scalarOutput) || args->structureInputDescriptor || args->structureOutputDescriptor ||
        !args->structureInput || !args->structureOutput || args->asyncWakePort ||
        args->scalarInput[1] == 0 || args->scalarInput[1] > UINT32_MAX) { return kIOReturnBadArgument; }
    size_t inputSize = args->structureInputSize;
    if (inputSize % 8 || inputSize < (wrapping ? 16U : 24U) || inputSize > (wrapping ? 64U : 72U)) {
        return kIOReturnBadArgument;
    }
    UInt32 outputSize = static_cast<UInt32>(wrapping ? inputSize + 8 : inputSize - 8);
    if (args->structureOutputSize < outputSize) { return kIOReturnNoSpace; }
    if (!g_crypto_funcs || !g_crypto_funcs->ccsha256_di || !g_crypto_funcs->cchmac_fn ||
        !g_crypto_funcs->ccaes_ecb_encrypt || !g_crypto_funcs->ccaes_ecb_decrypt) { return kIOReturnNotReady; }
    if (!args->scalarInput[0]) {
        IOReturn result = store->ensureSystemBag();
        if (result != kIOReturnSuccess) { return result; }
    }
    SoftwareKeybag bag = {};
    IOLockLock(store->stateLock);
    IOReturn result = kIOReturnSuccess;
    if (!connected) { result = kIOReturnNotOpen; }
    else if (!store->hasBag(args->scalarInput[0], this)) { result = kIOReturnNotFound; }
    else if (store->bags[args->scalarInput[0]].locked) { result = kIOReturnNotPermitted; }
    else { bag = store->bags[args->scalarInput[0]].contents; }
    IOLockUnlock(store->stateLock);
    if (result != kIOReturnSuccess) { return result; }
    const auto *mode = wrapping ? g_crypto_funcs->ccaes_ecb_encrypt : g_crypto_funcs->ccaes_ecb_decrypt;
    auto *keyContext = static_cast<ccecb_ctx *>(IOMallocAligned(mode->size, alignof(ccecb_ctx)));
    if (!keyContext) { software_keybag_clear(&bag); return kIOReturnNoMemory; }
    // Bind the wrapping key to the persisted bag identity, class and format version.
    UInt8 binding[28] = {'S', 'S', 'K', 'W', 1};
    UInt32 keyClass = static_cast<UInt32>(args->scalarInput[1]);
    for (size_t byte = 0; byte < 4; byte++) binding[8 + byte] = static_cast<UInt8>(keyClass >> (24 - byte * 8));
    memcpy(binding + 12, bag.uuid, sizeof(bag.uuid));
    UInt8 wrappingKey[32], output[72] = {};
    g_crypto_funcs->cchmac_fn(g_crypto_funcs->ccsha256_di, sizeof(bag.key), bag.key,
                             sizeof(binding), binding, wrappingKey);
    struct BlockContext { const ccmode_ecb *mode; ccecb_ctx *key; } blockContext = {mode, keyContext};
    if (mode->init(mode, keyContext, sizeof(wrappingKey), wrappingKey) ||
        software_key_wrap(wrapping, static_cast<const UInt8 *>(args->structureInput), inputSize,
                          output, &blockContext, [](void *context, const UInt8 *input, UInt8 *ciphertext) {
                              auto *block = static_cast<BlockContext *>(context);
                              return block->mode->ecb(block->key, 1, input, ciphertext);
                          })) {
        result = kIOReturnError;
    } else {
        memcpy(args->structureOutput, output, outputSize);
        args->structureOutputSize = outputSize;
        if (wrapping) { args->scalarOutput[0] = keyClass; }
    }
    volatile UInt8 *clearKey = wrappingKey, *clearOutput = output;
    volatile UInt8 *clearContext = reinterpret_cast<UInt8 *>(keyContext);
    for (size_t byte = 0; byte < sizeof(wrappingKey); byte++) clearKey[byte] = 0;
    for (size_t byte = 0; byte < sizeof(output); byte++) clearOutput[byte] = 0;
    for (size_t byte = 0; byte < mode->size; byte++) clearContext[byte] = 0;
    software_keybag_clear(&bag);
    IOFreeAligned(keyContext, mode->size);
    return result;
}

IOReturn AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                                IOExternalMethodDispatch *, OSObject *, void *)
{
    if (!store) { return kIOReturnNotOpen; }
    if (args && (selector == 10 || selector == 11)) { return cryptKey(selector == 10, args); }
    if (!args || (selector != 6 && (args->structureInputSize || args->structureInputDescriptor)) || args->asyncWakePort) {
        return kIOReturnBadArgument;
    }
    IOReturn result = kIOReturnUnsupported;
    if (selector == 5 || selector == 14) {
        if ((selector == 5 && args->scalarInputCount != 4) ||
            (selector == 14 && (args->scalarInputCount > 1 || args->scalarOutputCount != 1 || !args->scalarOutput)) ||
            (selector == 5 && args->scalarOutputCount) || args->structureOutputSize || args->structureOutputDescriptor) {
            return kIOReturnBadArgument;
        }
        if ((selector == 5 && (args->scalarInput[1] || args->scalarInput[2] || args->scalarInput[3])) ||
            (selector == 14 && args->scalarInputCount && args->scalarInput[0])) { return kIOReturnUnsupported; }
        result = store->ensureSystemBag();
        if (result != kIOReturnSuccess) { return result; }
    }
    IOLockLock(store->stateLock);
    if (!connected) { IOLockUnlock(store->stateLock); return kIOReturnNotOpen; }
    switch (selector) {
    case 0:
        if (args->scalarInputCount || args->scalarOutputCount || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        result = kIOReturnSuccess;
        break;
    case 2:
    case 6: {
        if (args->scalarInputCount != (selector == 2 ? 6U : 0U) ||
            args->scalarOutputCount != 1 || !args->scalarOutput || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        SoftwareKeybag contents = {};
        if (selector == 2) {
            if (args->scalarInput[0] != 2 || args->scalarInput[1] ||
                args->scalarInput[3] || args->scalarInput[5]) { result = kIOReturnUnsupported; break; }
            software_keybag_init(&contents);
            read_random(contents.uuid, sizeof(contents.uuid));
            read_random(contents.key, sizeof(contents.key));
            contents.uuid[6] = (contents.uuid[6] & 15) | 0x40;
            contents.uuid[8] = (contents.uuid[8] & 63) | 0x80;
        } else {
            if (args->structureInputDescriptor) {
                if (args->structureInputDescriptor->getLength() != sizeof(contents)) { result = kIOReturnUnsupported; break; }
                result = args->structureInputDescriptor->prepare(kIODirectionOut);
                if (result != kIOReturnSuccess) { break; }
                IOByteCount copied = args->structureInputDescriptor->readBytes(0, &contents, sizeof(contents));
                result = args->structureInputDescriptor->complete(kIODirectionOut);
                if (result != kIOReturnSuccess || copied != sizeof(contents)) {
                    software_keybag_clear(&contents);
                    if (result == kIOReturnSuccess) { result = kIOReturnVMError; }
                    break;
                }
            } else {
                if (!args->structureInput || args->structureInputSize != sizeof(contents)) { result = kIOReturnUnsupported; break; }
                memcpy(&contents, args->structureInput, sizeof(contents));
            }
            if (!software_keybag_valid(&contents)) {
                software_keybag_clear(&contents);
                result = kIOReturnUnsupported;
                break;
            }
        }
        UInt32 handle = 1;
        while (handle < kBagHandleCount && store->bags[handle].present) { handle++; }
        if (handle == kBagHandleCount) {
            software_keybag_clear(&contents);
            result = kIOReturnNoResources;
            break;
        }
        store->bags[handle].contents = contents;
        store->bags[handle].present = true;
        store->bags[handle].locked = false;
        store->bags[handle].owner = this;
        software_keybag_clear(&contents);
        args->scalarOutput[0] = handle;
        result = kIOReturnSuccess;
        break;
    }
    case 3:
    case 23: {
        if (args->scalarInputCount != 1 || args->scalarOutputCount) { result = kIOReturnBadArgument; break; }
        UInt64 handle = args->scalarInput[0];
        if (!store->hasBag(handle, this)) { result = kIOReturnNotFound; break; }
        SoftwareKeybag contents = store->bags[handle].contents;
        const void *data = selector == 3 ? static_cast<const void *>(&contents) : contents.uuid;
        size_t length = selector == 3 ? sizeof(contents) : sizeof(contents.uuid);
        IOLockUnlock(store->stateLock);
        if (args->structureOutputDescriptor) {
            if (args->structureOutputDescriptorSize < length) {
                software_keybag_clear(&contents);
                return kIOReturnNoSpace;
            }
            auto *output = args->structureOutputDescriptor;
            result = output->prepare(kIODirectionIn);
            if (result == kIOReturnSuccess) {
                IOByteCount copied = output->writeBytes(0, data, length);
                result = output->complete(kIODirectionIn);
                if (result == kIOReturnSuccess && copied != length) { result = kIOReturnVMError; }
                if (result == kIOReturnSuccess) { args->structureOutputDescriptorSize = static_cast<UInt32>(length); }
            }
        } else if (!args->structureOutput || args->structureOutputSize < length) {
            result = kIOReturnNoSpace;
        } else {
            memcpy(args->structureOutput, data, length);
            args->structureOutputSize = static_cast<UInt32>(length);
            result = kIOReturnSuccess;
        }
        software_keybag_clear(&contents);
        return result;
    }
    case 4:
        if (args->scalarInputCount != 1 || args->scalarOutputCount || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        if (!store->hasBag(args->scalarInput[0], this)) { result = kIOReturnNotFound; break; }
        if (!args->scalarInput[0]) { result = kIOReturnNotPermitted; break; }
        software_keybag_clear(&store->bags[args->scalarInput[0]].contents);
        store->bags[args->scalarInput[0]].present = false;
        store->bags[args->scalarInput[0]].locked = false;
        store->bags[args->scalarInput[0]].owner = nullptr;
        result = kIOReturnSuccess;
        break;
    case 5:
        if (!store->hasBag(args->scalarInput[0], this)) { result = kIOReturnNotFound; break; }
        // Only a copy of the persisted bag can become the system handle.
        if (memcmp(&store->bags[0].contents, &store->bags[args->scalarInput[0]].contents, sizeof(SoftwareKeybag))) {
            result = kIOReturnNotPermitted;
            break;
        }
        // The system copy remains valid when the caller unloads its temporary handle.
        if (args->scalarInput[0]) {
            software_keybag_clear(&store->bags[0].contents);
            store->bags[0] = store->bags[args->scalarInput[0]];
            store->bags[0].owner = nullptr;
            store->setLocked(store->bags[0].locked);
        }
        result = kIOReturnSuccess;
        break;
    case 14:
        args->scalarOutput[0] = 0;
        result = kIOReturnSuccess;
        break;
    case 7:
        if (args->scalarInputCount != 1 || args->scalarOutputCount != 1 || !args->scalarOutput ||
            args->structureOutputSize || args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        if (!store->hasBag(args->scalarInput[0], this)) { result = kIOReturnNotFound; break; }
        args->scalarOutput[0] = 6U | static_cast<UInt32>(args->scalarInput[0] ? store->bags[args->scalarInput[0]].locked : store->locked);
        result = kIOReturnSuccess;
        break;
    case 102:
    case 103:
        if (args->scalarInputCount || args->scalarOutputCount != (selector == 103 ? 1U : 0U) ||
            (selector == 103 && !args->scalarOutput) || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        if (selector == 102) { store->notificationStateSet = true; }
        else { args->scalarOutput[0] = store->notificationStateSet; }
        result = kIOReturnSuccess;
        break;
    case 17:
    case 31:
    case 35: {
        if (args->scalarInputCount > 1 || (selector == 31 && args->scalarInputCount != 1) ||
            args->scalarOutputCount) { result = kIOReturnBadArgument; break; }
        if (!store->hasBag(args->scalarInputCount ? args->scalarInput[0] : 0, this)) { result = kIOReturnNotFound; break; }
        UInt8 der[128] = {0x31, 0};
        size_t length = 2;
        // An empty configuration set leaves policy overrides unspecified.
        if (selector != 31) {
            const struct { const char *key; UInt8 value; } entries[] = {
                {"sb", 0}, {"sr", 0}, {"ss", 4}, {"sas", 0}, {"sfa", 0},
                {"sgs", 0}, {"sls", kDeviceLockStateDisabled}, {"sgpe", 0}, {"srcd", 0},
            };
            for (const auto &entry : entries) {
                size_t keyLength = strlen(entry.key);
                der[length++] = 0x30;
                der[length++] = static_cast<UInt8>(keyLength + 5);
                der[length++] = 0x0c;
                der[length++] = static_cast<UInt8>(keyLength);
                memcpy(der + length, entry.key, keyLength);
                length += keyLength;
                der[length++] = 0x02;
                der[length++] = 1;
                der[length++] = entry.value;
            }
        }
        der[1] = static_cast<UInt8>(length - 2);
        IOLockUnlock(store->stateLock);
        if (args->structureOutputDescriptor) {
            if (args->structureOutputDescriptorSize < length) { return kIOReturnNoSpace; }
            IOMemoryDescriptor *output = args->structureOutputDescriptor;
            result = output->prepare(kIODirectionIn);
            if (result != kIOReturnSuccess) { return result; }
            IOByteCount written = output->writeBytes(0, der, length);
            result = output->complete(kIODirectionIn);
            if (result != kIOReturnSuccess) { return result; }
            if (written != length) { return kIOReturnVMError; }
            args->structureOutputDescriptorSize = static_cast<UInt32>(length);
        } else {
            if (!args->structureOutput || args->structureOutputSize < length) { return kIOReturnNoSpace; }
            memcpy(args->structureOutput, der, length);
            args->structureOutputSize = static_cast<UInt32>(length);
        }
        return kIOReturnSuccess;
    }
    case 9:
    case 12:
        if (args->scalarInputCount != 3 || args->scalarOutputCount || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        if (!store->hasBag(args->scalarInput[0], this)) { result = kIOReturnNotFound; break; }
        if (args->scalarInput[2] != 0) { break; }
        if (args->scalarInput[0]) { store->bags[args->scalarInput[0]].locked = false; }
        else { store->setLocked(false); }
        result = kIOReturnSuccess;
        break;
    case 8:
    case 13:
    case 32:
        if (args->scalarInputCount > 1 || (selector == 13 && args->scalarInputCount != 1) ||
            args->scalarOutputCount || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        if (!store->hasBag(args->scalarInputCount ? args->scalarInput[0] : 0, this)) { result = kIOReturnNotFound; break; }
        if (!args->scalarInputCount || !args->scalarInput[0]) {
            if (store->hasLockAssertions()) { result = kIOReturnBusy; break; }
            store->setLocked(true);
        } else { store->bags[args->scalarInput[0]].locked = true; }
        result = kIOReturnSuccess;
        break;
    case 26:
    case 27: {
        UInt32 minimumInputs = selector == 26 ? 2U : 1U;
        if ((args->scalarInputCount != minimumInputs && args->scalarInputCount != minimumInputs + 1) || args->scalarOutputCount ||
            args->structureOutputSize || args->structureOutputDescriptor ||
            args->scalarInput[0] >= kLockAssertionTypeCount) { result = kIOReturnBadArgument; break; }
        if (args->scalarInputCount > minimumInputs && args->scalarInput[minimumInputs] != 0) { result = kIOReturnNotFound; break; }
        OSArray *assertions = lockAssertions[args->scalarInput[0]];
        if (selector == 27) {
            if (!assertions->getCount()) { result = kIOReturnNotFound; break; }
            assertions->removeObject(assertions->getCount() - 1);
            result = kIOReturnSuccess;
            break;
        }
        if (store->locked) { result = kIOReturnNotPermitted; break; }
        store->hasLockAssertions();
        UInt64 seconds = args->scalarInput[1];
        UInt64 deadline = 0;
        if (seconds) {
            if (seconds > UINT64_MAX / NSEC_PER_SEC) { result = kIOReturnBadArgument; break; }
            UInt64 now;
            clock_get_uptime(&now);
            UInt64 duration;
            nanoseconds_to_absolutetime(seconds * NSEC_PER_SEC, &duration);
            if (duration > UINT64_MAX - now) { result = kIOReturnBadArgument; break; }
            deadline = now + duration;
        }
        auto *entry = OSNumber::withNumber(deadline, 64);
        if (!entry) { result = kIOReturnNoMemory; break; }
        bool added = assertions->setObject(entry);
        entry->release();
        result = added ? kIOReturnSuccess : kIOReturnNoMemory;
        break;
    }
    case 34:
        if (args->scalarInputCount != 2 || args->scalarOutputCount != 1 || !args->scalarOutput ||
            args->structureOutputSize || args->structureOutputDescriptor || args->scalarInput[1] > 1) {
            result = kIOReturnBadArgument; break;
        }
        if (args->scalarInput[0] != 0) { result = kIOReturnNotFound; break; }
        args->scalarOutput[0] = 0;
        result = args->scalarInput[1] == 1 ? kIOReturnSuccess : kIOReturnNotFound;
        break;
    case 37:
        if (args->scalarInputCount || args->scalarOutputCount || args->structureOutputSize ||
            args->structureOutputDescriptor) { result = kIOReturnBadArgument; break; }
        result = kIOReturnSuccess;
        break;
    default:
        break;
    }
    if (result == kIOReturnUnsupported && selector < 128 &&
        !(reportedSelectors[selector / 64] & (1ULL << (selector % 64)))) {
        reportedSelectors[selector / 64] |= 1ULL << (selector % 64);
        char process[MAXCOMLEN + 1];
        proc_selfname(process, sizeof(process));
        IOLog("AppleKeyStoreState: pid=%d process=%s unsupported selector=%u scalar=%u/%u structure=%u/%u\n",
              proc_selfpid(), process, selector, args->scalarInputCount, args->scalarOutputCount,
              args->structureInputDescriptor ? static_cast<unsigned int>(args->structureInputDescriptor->getLength()) : args->structureInputSize,
              args->structureOutputDescriptor ? args->structureOutputDescriptorSize : args->structureOutputSize);
    }
    IOLockUnlock(store->stateLock);
    return result;
}
