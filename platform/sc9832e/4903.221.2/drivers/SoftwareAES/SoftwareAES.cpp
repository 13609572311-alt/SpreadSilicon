// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "IOAESAccelerator.h"
#include <IOKit/IOLib.h>
#include <libkern/crypto/aes.h>
#include <corecrypto/ccchacha20poly1305.h>
#include <libkern/crypto/crypto_internal.h>
#include <kern/task.h>

class SoftwareAES : public IOAESAccelerator {
    OSDeclareDefaultStructors(SoftwareAES)
public:
    bool start(IOService *provider) override {
        if (!g_crypto_funcs || !g_crypto_funcs->ccaes_cbc_encrypt ||
            !g_crypto_funcs->ccaes_cbc_decrypt || !IOService::start(provider)) { return false; }
        setProperty("SoftwareKeysOnly", true);
        registerService();
        IOLog("SoftwareAES: AES-CBC software key provider ready\n");
        return true;
    }
    IOWorkLoop *getWorkLoop() const override { return IOService::getWorkLoop(); }
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d) override {
        return IOService::callPlatformFunction(name, wait, a, b, c, d);
    }
    const char *getAlgorithmName() override { return "AES-CBC"; }
    bool isKeySupported(unsigned selector) override { return selector == 0; }
    unsigned getSupportedOptions() override { return 1; }
    IOReturn performAES(void *, void *, task_t, unsigned long long, IOAESIV *,
                        IOAESOperation, IOAESKeyData *, IOAESCompletion, void *) override;
    IOReturn performAES(IOMemoryDescriptor *, IOMemoryDescriptor *, unsigned long long,
                        IOAESIV *, IOAESOperation, IOAESKeyData *, unsigned long long,
                        unsigned long long, IOAESCompletion, void *) override;
};

OSDefineMetaClassAndStructors(SoftwareAES, IOAESAccelerator)

IOReturn SoftwareAES::performAES(void *input, void *output, task_t task, unsigned long long bytes,
                                IOAESIV *iv, IOAESOperation operation, IOAESKeyData *key,
                                IOAESCompletion completion, void *reference)
{
    if (!input || !output || !task || !bytes ||
        reinterpret_cast<uintptr_t>(input) > UINTPTR_MAX - bytes ||
        reinterpret_cast<uintptr_t>(output) > UINTPTR_MAX - bytes) { return kIOReturnBadArgument; }
    auto *source = IOMemoryDescriptor::withAddressRange(reinterpret_cast<mach_vm_address_t>(input),
                                                       bytes, kIODirectionOut, task);
    auto *destination = IOMemoryDescriptor::withAddressRange(reinterpret_cast<mach_vm_address_t>(output),
                                                            bytes, kIODirectionIn, task);
    if (!source || !destination) {
        if (source) { source->release(); }
        if (destination) { destination->release(); }
        return kIOReturnNoMemory;
    }
    uintptr_t begin = reinterpret_cast<uintptr_t>(input), end = reinterpret_cast<uintptr_t>(output);
    IOReturn result = kIOReturnBadArgument;
    if (begin == end || begin + bytes <= end || end + bytes <= begin) {
        result = performAES(source, destination, bytes, iv, operation, key, 0, 0, nullptr, nullptr);
    }
    source->release();
    destination->release();
    if (result == kIOReturnSuccess && completion) { completion(reference, 0); }
    return result;
}

IOReturn SoftwareAES::performAES(IOMemoryDescriptor *source, IOMemoryDescriptor *destination,
                                unsigned long long bytes, IOAESIV *iv, IOAESOperation operation,
                                IOAESKeyData *key, unsigned long long sourceOffset,
                                unsigned long long destinationOffset, IOAESCompletion completion,
                                void *reference)
{
    if (!source || !destination || !iv || !key || !bytes || bytes % AES_BLOCK_SIZE ||
        (operation != IOAESEncrypt && operation != IOAESDecrypt) ||
        (key->bits != 128 && key->bits != 192 && key->bits != 256) ||
        sourceOffset > source->getLength() || bytes > source->getLength() - sourceOffset ||
        destinationOffset > destination->getLength() || bytes > destination->getLength() - destinationOffset ||
        (source == destination && sourceOffset != destinationOffset &&
         sourceOffset < destinationOffset + bytes && destinationOffset < sourceOffset + bytes)) {
        return kIOReturnBadArgument;
    }
    if (key->selector != 0) { return kIOReturnUnsupported; }
    IOReturn result = source->prepare(source == destination ? kIODirectionInOut : kIODirectionOut);
    if (result != kIOReturnSuccess) { return result; }
    if (source != destination) {
        result = destination->prepare(kIODirectionIn);
        if (result != kIOReturnSuccess) { source->complete(); return result; }
    }
    auto *buffer = static_cast<UInt8 *>(IOMalloc(4096));
    union { aes_encrypt_ctx encrypt; aes_decrypt_ctx decrypt; } context = {};
    UInt8 currentIV[AES_BLOCK_SIZE], nextIV[AES_BLOCK_SIZE];
    memcpy(currentIV, iv->bytes, sizeof(currentIV));
    if (!buffer) { result = kIOReturnNoMemory; }
    else {
        int status = operation == IOAESDecrypt
            ? aes_decrypt_key(key->bytes, key->bits / 8, &context.decrypt)
            : aes_encrypt_key(key->bytes, key->bits / 8, &context.encrypt);
        if (status) { result = kIOReturnError; }
        for (UInt64 done = 0; result == kIOReturnSuccess && done < bytes;) {
            size_t count = static_cast<size_t>(bytes - done < 4096 ? bytes - done : 4096);
            if (source->readBytes(sourceOffset + done, buffer, count) != count) {
                result = kIOReturnVMError; break;
            }
            if (operation == IOAESDecrypt) {
                memcpy(nextIV, buffer + count - AES_BLOCK_SIZE, AES_BLOCK_SIZE);
                status = aes_decrypt_cbc(buffer, currentIV, static_cast<unsigned>(count / AES_BLOCK_SIZE),
                                         buffer, &context.decrypt);
            } else {
                status = aes_encrypt_cbc(buffer, currentIV, static_cast<unsigned>(count / AES_BLOCK_SIZE),
                                         buffer, &context.encrypt);
                memcpy(nextIV, buffer + count - AES_BLOCK_SIZE, AES_BLOCK_SIZE);
            }
            if (status) { result = kIOReturnError; break; }
            if (destination->writeBytes(destinationOffset + done, buffer, count) != count) {
                result = kIOReturnVMError; break;
            }
            memcpy(currentIV, nextIV, AES_BLOCK_SIZE);
            done += count;
        }
        bzero(buffer, 4096);
        IOFree(buffer, 4096);
    }
    bzero(&context, sizeof(context));
    if (source != destination) {
        IOReturn completed = destination->complete();
        if (result == kIOReturnSuccess) { result = completed; }
    }
    IOReturn completed = source->complete();
    if (result == kIOReturnSuccess) { result = completed; }
    if (result == kIOReturnSuccess) { memcpy(iv->bytes, currentIV, AES_BLOCK_SIZE); }
    bzero(currentIV, sizeof(currentIV));
    bzero(nextIV, sizeof(nextIV));
    if (result == kIOReturnSuccess && completion) { completion(reference, 0); }
    return result;
}
