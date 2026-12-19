// SPDX-License-Identifier: BSD-2-Clause-Patent

#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/c++/OSOrderedSet.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

// Nub publication does not imply that a matching driver has started.
extern "C" {
volatile uint32_t armdt_platform_configured = 0;
volatile uint32_t armdt_platform_child_count = 0;
volatile uint32_t armdt_platform_cpu_count = 0;
volatile uint32_t armdt_platform_bus_count = 0;
volatile uint32_t armdt_platform_defaults_count = 0;
volatile uint32_t armdt_platform_nvram_proxy = 0;
volatile uint32_t armdt_platform_device_count = 0;
}

class ArmDTPlatform : public IODTPlatformExpert {
  OSDeclareDefaultStructors (ArmDTPlatform)
public:
  bool configure (IOService *provider) override;
  OSString *createSystemSerialNumberString (OSData *property) override;
  const char *deleteList (void) override;
  const char *excludeList (void) override;
  int haltRestart (unsigned int type) override;
  long getGMTTimeOfDay () override;
  void setGMTTimeOfDay (long secs) override;
  void getUTCTimeOfDay (clock_sec_t *secs, clock_nsec_t *nsecs) override;
  void setUTCTimeOfDay (clock_sec_t secs, clock_nsec_t nsecs) override;
  IOReturn callPlatformFunction (const OSSymbol *, bool, void *, void *, void *, void *) override;
private:
  using PowerAction = int (*)(void *, unsigned);
  using ReadRtc = IOReturn (*)(void *, clock_sec_t &);
  using WriteRtc = IOReturn (*)(void *, clock_sec_t);
  PowerAction powerAction = nullptr;
  IOService *powerController = nullptr;
  IOService *rtcController = nullptr;
  ReadRtc readRtc = nullptr;
  WriteRtc writeRtc = nullptr;
  bool hasNVRAMProxy (IOService *provider);
  bool createDeviceNubs (IOService *provider);
};

OSDefineMetaClassAndStructors (ArmDTPlatform, IODTPlatformExpert)

IOReturn ArmDTPlatform::callPlatformFunction (const OSSymbol *name, bool wait, void *controller,
                                             void *action, void *arg2, void *arg3)
{
  if (name->isEqualTo ("SC9832EPmicRegisterRTC")) {
    rtcController = static_cast<IOService *> (controller);
    rtcController->retain ();
    __atomic_store_n (&readRtc, *static_cast<ReadRtc *> (action), __ATOMIC_RELEASE);
    __atomic_store_n (&writeRtc, *static_cast<WriteRtc *> (arg2), __ATOMIC_RELEASE);
    return kIOReturnSuccess;
  }
  if (!name->isEqualTo ("SC9832EPmicRegisterPower")) {
    return IODTPlatformExpert::callPlatformFunction (name, wait, controller, action, arg2, arg3);
  }
  // The power controller must remain resident for shutdown and panic callbacks.
  powerController = static_cast<IOService *> (controller);
  powerController->retain ();
  __atomic_store_n (&powerAction, *static_cast<PowerAction *> (action), __ATOMIC_RELEASE);
  return kIOReturnSuccess;
}

long ArmDTPlatform::getGMTTimeOfDay ()
{
  clock_sec_t secs;
  clock_nsec_t nsecs;
  getUTCTimeOfDay (&secs, &nsecs);
  return static_cast<long> (secs);
}

void ArmDTPlatform::setGMTTimeOfDay (long secs)
{
  setUTCTimeOfDay (static_cast<clock_sec_t> (secs), 0);
}

void ArmDTPlatform::getUTCTimeOfDay (clock_sec_t *secs, clock_nsec_t *nsecs)
{
  *secs = 0;
  *nsecs = 0;
  if (auto read = __atomic_load_n (&readRtc, __ATOMIC_ACQUIRE)) {
    IOReturn result = read (rtcController, *secs);
    if (result != kIOReturnSuccess) { IOLog ("ArmDTPlatform: RTC read failed: 0x%x\n", result); }
  }
}

void ArmDTPlatform::setUTCTimeOfDay (clock_sec_t secs, clock_nsec_t)
{
  if (auto write = __atomic_load_n (&writeRtc, __ATOMIC_ACQUIRE)) {
    IOReturn result = write (rtcController, secs);
    if (result != kIOReturnSuccess) { IOLog ("ArmDTPlatform: RTC write failed: 0x%x\n", result); }
  }
}

int ArmDTPlatform::haltRestart (unsigned int type)
{
  switch (type) {
  case kPEHaltCPU:
  case kPERestartCPU:
  case kPEUPSDelayHaltCPU:
  case kPEPanicRestartCPU:
  case kPEPanicRestartCPUNoCallouts: {
    auto action = __atomic_load_n (&powerAction, __ATOMIC_ACQUIRE);
    return action ? action (powerController, type) : kIOReturnNotReady;
  }
  default:
    return IODTPlatformExpert::haltRestart (type);
  }
}

// A null matching list selects every node; an empty serialized list selects none.
const char *ArmDTPlatform::deleteList (void)
{
  return "()";
}

const char *ArmDTPlatform::excludeList (void)
{
  // IODTNVRAM owns its variables outside the registry property table.
  return "(\"options\")";
}

OSString *ArmDTPlatform::createSystemSerialNumberString (OSData *property)
{
  const char *serial = static_cast<const char *> (property->getBytesNoCopy ());
  unsigned int length = property->getLength ();
  if (length < 2 || serial[0] == 0 || serial[length - 1] != 0) {
    return nullptr;
  }
  return OSString::withCString (serial);
}

bool ArmDTPlatform::hasNVRAMProxy (IOService *provider)
{
  IORegistryEntry *chosen = provider->childFromPath ("chosen", gIODTPlane);
  if (chosen == nullptr) {
    return false;
  }
  OSData *bankSize = OSDynamicCast (OSData, chosen->getProperty ("nvram-bank-size"));
  OSData *proxyData = OSDynamicCast (OSData, chosen->getProperty ("nvram-proxy-data"));
  bool valid = (bankSize != nullptr) && (bankSize->getLength () == sizeof (uint32_t)) &&
               (proxyData != nullptr) && (proxyData->getLength () != 0);
  chosen->release ();
  return valid;
}

bool ArmDTPlatform::createDeviceNubs (IOService *provider)
{
  IORegistryEntry *bus = provider->childFromPath ("arm-io", gIODTPlane);
  if (bus == nullptr) {
    return false;
  }
  // Service parents resolve resources; device-tree parents retain reg/ranges translation.
  OSIterator *iterator = bus->getChildIterator (gIODTPlane);
  bus->release ();
  if (iterator == nullptr) {
    return false;
  }
  uint32_t count = 0;
  IORegistryEntry *entry;
  while ((entry = OSDynamicCast (IORegistryEntry, iterator->getNextObject ())) != nullptr) {
    IOService *nub = nullptr;
    auto *className = OSDynamicCast (OSData, entry->getProperty ("platform-nub-class"));
    if (className != nullptr) {
      const char *name = static_cast<const char *> (className->getBytesNoCopy ());
      if (className->getLength () < 2 || name[0] == 0 ||
          strnlen (name, className->getLength ()) != className->getLength () - 1) {
        IOLog ("ArmDTPlatform: invalid platform nub class\n");
        iterator->release ();
        return false;
      }
      auto *module = OSDynamicCast (OSData, entry->getProperty ("platform-nub-module"));
      if (module != nullptr) {
        const char *identifier = static_cast<const char *> (module->getBytesNoCopy ());
        if (module->getLength () < 2 || identifier[0] == 0 ||
            strnlen (identifier, module->getLength ()) != module->getLength () - 1) {
          IOLog ("ArmDTPlatform: invalid platform nub module\n");
          iterator->release ();
          return false;
        }
        OSReturn result = OSKext::loadKextWithIdentifier (identifier, false, true);
        if (result != kOSReturnSuccess) {
          IOLog ("ArmDTPlatform: nub module %s failed to load: 0x%x\n", identifier, result);
          iterator->release ();
          return false;
        }
      }
      auto *object = OSMetaClass::allocClassWithName (name);
      nub = OSDynamicCast (IOService, object);
      if (nub == nullptr) {
        OSSafeReleaseNULL (object);
        IOLog ("ArmDTPlatform: platform nub class %s is unavailable\n", name);
        iterator->release ();
        return false;
      }
      bool initialized;
      if (strcmp (name, "AppleARMIODevice") == 0) {
        using InitializeDevice = bool (*)(IOService *, IOService *, IORegistryEntry *);
        auto **methods = *reinterpret_cast<void ***> (nub);
        auto initialize = reinterpret_cast<InitializeDevice> (methods[0x344 / sizeof (void *)]);
        initialized = initialize (nub, this, entry);
      } else {
        initialized = nub->init (entry, gIODTPlane);
      }
      if (!initialized) {
        nub->release ();
        iterator->release ();
        return false;
      }
    } else {
      nub = createNub (entry);
    }
    if (nub == nullptr) {
      continue;
    }
    if (!nub->attach (this)) {
      IOLog ("ArmDTPlatform: failed to attach nub %s\n", entry->getName ());
      nub->release ();
      continue;
    }
    if (className != nullptr) {
      auto *parent = nub->getParentEntry (gIODTPlane);
      auto *ranges = parent ? OSDynamicCast (OSData, parent->getProperty ("ranges")) : nullptr;
      auto *reg = OSDynamicCast (OSData, nub->getProperty ("reg"));
      uint64_t bus[3];
      if (ranges == nullptr || ranges->getLength () != sizeof (bus) || reg == nullptr ||
          reg->getLength () == 0 || reg->getLength () % (2 * sizeof (uint64_t))) {
        IOLog ("ArmDTPlatform: invalid register ranges for nub %s\n", nub->getName ());
        nub->detach (this);
        nub->release ();
        iterator->release ();
        return false;
      }
      memcpy (bus, ranges->getBytesNoCopy (), sizeof (bus));
      unsigned rangeCount = reg->getLength () / (2 * sizeof (uint64_t));
      auto *memory = OSArray::withCapacity (rangeCount);
      bool resolved = memory != nullptr;
      for (unsigned index = 0; resolved && index < rangeCount; ++index) {
        uint64_t region[2];
        memcpy (region, static_cast<const uint8_t *> (reg->getBytesNoCopy ()) + index * sizeof (region), sizeof (region));
        uint64_t offset = region[0], length = region[1];
        if (!length || length > UINT32_MAX || offset < bus[0] || offset - bus[0] > bus[2] ||
            length > bus[2] - (offset - bus[0]) || bus[1] > UINT32_MAX ||
            offset - bus[0] > UINT32_MAX - bus[1] || length - 1 > UINT32_MAX - (bus[1] + offset - bus[0])) {
          resolved = false;
          break;
        }
        auto *range = IODeviceMemory::withRange (bus[1] + offset - bus[0], length);
        resolved = range && memory->setObject (range);
        OSSafeReleaseNULL (range);
      }
      if (!resolved) {
        OSSafeReleaseNULL (memory);
        IOLog ("ArmDTPlatform: cannot resolve register resources for nub %s\n", nub->getName ());
        nub->detach (this);
        nub->release ();
        iterator->release ();
        return false;
      }
      nub->setDeviceMemory (memory);
      memory->release ();
      IOReturn result = nub->getResources ();
      IOLog ("ArmDTPlatform: nub %s resolved %u register ranges resources=0x%x\n", nub->getName (), rangeCount, result);
      if (result != kIOReturnSuccess) {
        nub->detach (this);
        nub->release ();
        iterator->release ();
        return false;
      }
    }
    nub->registerService ();
    if (className != nullptr) {
      IOLog ("ArmDTPlatform: published nub %s class=%s\n", nub->getName (), nub->getMetaClass ()->getClassName ());
    }
    nub->release ();
    count++;
  }
  iterator->release ();
  armdt_platform_device_count = count;
  return true;
}

bool ArmDTPlatform::configure (IOService *provider)
{
  IORegistryEntry *cpus = provider->childFromPath ("cpus", gIODTPlane);
  IORegistryEntry *bus = provider->childFromPath ("arm-io", gIODTPlane);
  IORegistryEntry *defaults = provider->childFromPath ("defaults", gIODTPlane);
  IORegistryEntry *options = provider->childFromPath ("options", gIODTPlane);
  bool structure = (cpus != nullptr) && (bus != nullptr) &&
                   (defaults != nullptr) && (options != nullptr);
  if (cpus != nullptr) { cpus->release (); }
  if (bus != nullptr) { bus->release (); }
  if (defaults != nullptr) { defaults->release (); }
  if (options != nullptr) { options->release (); }
  if (!structure) {
    IOLog ("ArmDTPlatform: required /cpus, /arm-io, /defaults or /options node is absent\n");
    return false;
  }
  if (!hasNVRAMProxy (provider)) {
    IOLog ("ArmDTPlatform: /chosen does not supply a usable CHRP NVRAM proxy\n");
    return false;
  }
  if (!IODTPlatformExpert::configure (provider)) {
    return false;
  }

  OSIterator *iterator = getChildIterator (gIOServicePlane);
  if (iterator == nullptr) {
    return false;
  }
  uint32_t count = 0;
  uint32_t cpuCount = 0;
  uint32_t busCount = 0;
  uint32_t defaultsCount = 0;
  IORegistryEntry *child;
  while ((child = OSDynamicCast (IORegistryEntry, iterator->getNextObject ())) != nullptr) {
    count++;
    OSData *type = OSDynamicCast (OSData, child->getProperty ("device_type"));
    if ((type != nullptr) && (type->getLength () == 4) &&
        (memcmp (type->getBytesNoCopy (), "cpu", 4) == 0)) {
      cpuCount++;
    }
    if (strcmp (child->getName (), "arm-io") == 0) {
      busCount++;
    }
    if (strcmp (child->getName (), "defaults") == 0) {
      defaultsCount++;
    }
  }
  iterator->release ();
  armdt_platform_child_count = count;
  armdt_platform_cpu_count = cpuCount;
  armdt_platform_bus_count = busCount;
  armdt_platform_defaults_count = defaultsCount;
  armdt_platform_nvram_proxy = 1;
  armdt_platform_configured = 1;
  if (!createDeviceNubs (provider)) {
    return false;
  }
  registerService ();
  return true;
}
