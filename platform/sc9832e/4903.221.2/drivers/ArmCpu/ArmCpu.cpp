// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOCPU.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

extern "C" void rtclock_intr (unsigned int);
extern "C" uint64_t armcpu_spi_count (uint32_t intid);
extern "C" IOReturn armcpu_spi_detach (uint32_t, void (*) (void *), void *);
extern "C" IOReturn armcpu_spi_attach (uint32_t, bool, void (*) (void *), void *, uint32_t *, uint64_t *);
extern "C" bool sprd_graphics_console_start_interrupts (IOReturn (*) (uint32_t, bool, void (*) (void *), void *, uint32_t *, uint64_t *));

static const unsigned kGicdControl = 0;
static const unsigned kGicdType = 4;
static const unsigned kGicdGroup = 0x80;
static const unsigned kGicdEnable = 0x100;
static const unsigned kGicdDisable = 0x180;
static const unsigned kGicdClearPending = 0x280;
static const unsigned kGicdClearActive = 0x380;
static const unsigned kGicdPriority = 0x400;
static const unsigned kGicdTarget = 0x800;
static const unsigned kGicdConfig = 0xc00;
static const unsigned kGicdSoftwareInterrupt = 0xf00;
static const unsigned kGicdPeripheralId2 = 0xfe8;
static const unsigned kGiccControl = 0;
static const unsigned kGiccPriorityMask = 4;
static const unsigned kGiccBinaryPoint = 8;
static const unsigned kGiccAcknowledge = 0xc;
static const unsigned kGiccEnd = 0x10;
static const unsigned kSpiSlots = 16;

static uintptr_t gDistributor;
static uintptr_t gCpuInterface;
static uint32_t gBootTarget;
static uint32_t gTimerInterrupt;
static uint32_t gInterruptCount;
static bool gGicReady;

struct ArmCpuSpi {
  uint32_t id;
  void (*handler) (void *);
  void *context;
  uint64_t count;
};
static ArmCpuSpi gSpi[kSpiSlots];
static uint32_t gSpiUsed;

extern "C" {
volatile uint32_t armcpu_registered;
volatile uint32_t armcpu_gic_ready;
volatile uint64_t armcpu_timer_interrupts;
volatile uint64_t armcpu_ipi_interrupts;
volatile uint64_t armcpu_spi_unhandled;
volatile uint32_t armcpu_spi_unhandled_id;
}

static uint32_t read32 (uintptr_t base, unsigned offset)
{
  return *reinterpret_cast<volatile uint32_t *> (base + offset);
}

static void write32 (uintptr_t base, unsigned offset, uint32_t value)
{
  *reinterpret_cast<volatile uint32_t *> (base + offset) = value;
  __asm__ volatile ("dsb sy" ::: "memory");
}

class ArmCpu : public IOCPU {
  OSDeclareDefaultStructors (ArmCpu)
  IOMemoryMap *distributor = nullptr;
  IOMemoryMap *cpuInterface = nullptr;
  IOCPUInterruptController *controller = nullptr;
  const OSSymbol *cpuName = nullptr;
  bool mapGic (void);
  void initializeGic (void);
  void interrupt (void);
  static void dispatch (void *target, void *, void *, int);
public:
  IOService *probe (IOService *provider, SInt32 *score) override;
  bool start (IOService *provider) override;
  void free (void) override;
  void initCPU (bool boot) override;
  void quiesceCPU (void) override;
  void haltCPU (void) override;
  kern_return_t startCPU (vm_offset_t, vm_offset_t) override;
  void signalCPU (IOCPU *target) override;
  void enableCPUTimeBase (bool enabled) override;
  const OSSymbol *getCPUName (void) override;
};

OSDefineMetaClassAndStructors (ArmCpu, IOCPU)

IOService *ArmCpu::probe (IOService *provider, SInt32 *score)
{
  OSData *type = OSDynamicCast (OSData, provider->getProperty ("device_type"));
  OSData *reg = OSDynamicCast (OSData, provider->getProperty ("reg"));
  uint32_t physical;
  if (type == nullptr || type->getLength () != sizeof ("cpu") ||
      memcmp (type->getBytesNoCopy (), "cpu", sizeof ("cpu")) != 0 ||
      reg == nullptr || reg->getLength () != sizeof (physical)) { return nullptr; }
  memcpy (&physical, reg->getBytesNoCopy (), sizeof (physical));
  if (ml_get_cpu_count () != 1 || ml_get_cpu_number (physical) != ml_get_boot_cpu_number ()) { return nullptr; }
  return IOCPU::probe (provider, score);
}

bool ArmCpu::mapGic (void)
{
  IORegistryEntry *soc = IORegistryEntry::fromPath ("/arm-io", gIODTPlane);
  IORegistryEntry *gic = IORegistryEntry::fromPath ("/arm-io/intc", gIODTPlane);
  IORegistryEntry *timer = IORegistryEntry::fromPath ("/arm-io/timer", gIODTPlane);
  if (soc == nullptr || gic == nullptr || timer == nullptr) {
    if (soc != nullptr) { soc->release (); }
    if (gic != nullptr) { gic->release (); }
    if (timer != nullptr) { timer->release (); }
    return false;
  }
  OSData *ranges = OSDynamicCast (OSData, soc->getProperty ("ranges"));
  OSData *reg = OSDynamicCast (OSData, gic->getProperty ("reg"));
  OSData *compatible = OSDynamicCast (OSData, gic->getProperty ("compatible"));
  OSData *irq = OSDynamicCast (OSData, timer->getProperty ("physical-interrupt"));
  OSData *clock = OSDynamicCast (OSData, timer->getProperty ("clock-frequency"));
  uint64_t bus[3], regions[4];
  uint32_t frequency = 0;
  bool valid = ranges != nullptr && ranges->getLength () == sizeof (bus) &&
      reg != nullptr && reg->getLength () == sizeof (regions) &&
      compatible != nullptr && compatible->getLength () == sizeof ("arm,gic-400") &&
      memcmp (compatible->getBytesNoCopy (), "arm,gic-400", sizeof ("arm,gic-400")) == 0 &&
      irq != nullptr && irq->getLength () == sizeof (gTimerInterrupt) &&
      clock != nullptr && clock->getLength () == sizeof (frequency);
  if (valid) {
    memcpy (bus, ranges->getBytesNoCopy (), sizeof (bus));
    memcpy (regions, reg->getBytesNoCopy (), sizeof (regions));
    memcpy (&gTimerInterrupt, irq->getBytesNoCopy (), sizeof (gTimerInterrupt));
    memcpy (&frequency, clock->getBytesNoCopy (), sizeof (frequency));
  }
  soc->release ();
  gic->release ();
  timer->release ();
  uint64_t counterFrequency;
  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (counterFrequency));
  if (!valid || gTimerInterrupt < 16 || gTimerInterrupt >= 32 || !frequency || frequency != counterFrequency) { return false; }
  if (regions[1] < 0x1000 || regions[3] < 0x1000) { return false; }
  for (unsigned index = 0; index < 4; index += 2) {
    if (regions[index] < bus[0] || regions[index] - bus[0] > bus[2] ||
        regions[index + 1] > bus[2] - (regions[index] - bus[0]) ||
        bus[1] > UINT64_MAX - (regions[index] - bus[0])) { return false; }
  }
  IOMemoryDescriptor *distMemory = IOMemoryDescriptor::withPhysicalAddress (
      bus[1] + regions[0] - bus[0], regions[1], kIODirectionInOut);
  IOMemoryDescriptor *cpuMemory = IOMemoryDescriptor::withPhysicalAddress (
      bus[1] + regions[2] - bus[0], regions[3], kIODirectionInOut);
  if (distMemory != nullptr) {
    distributor = distMemory->map (kIOMapAnywhere | kIOMapInhibitCache);
    distMemory->release ();
  }
  if (cpuMemory != nullptr) {
    cpuInterface = cpuMemory->map (kIOMapAnywhere | kIOMapInhibitCache);
    cpuMemory->release ();
  }
  if (distributor == nullptr || cpuInterface == nullptr) { return false; }
  gDistributor = distributor->getVirtualAddress ();
  gCpuInterface = cpuInterface->getVirtualAddress ();
  if (((read32 (gDistributor, kGicdPeripheralId2) >> 4) & 15) != 2) { return false; }
  // Banked ITARGETSR0..7 identify the boot CPU interface independently of MPIDR numbering.
  for (unsigned offset = kGicdTarget; offset < kGicdTarget + 0x20 && gBootTarget == 0; offset += 4) {
    uint32_t targets = read32 (gDistributor, offset);
    targets |= targets >> 16;
    targets |= targets >> 8;
    gBootTarget = targets & 0xff;
  }
  return gBootTarget != 0;
}

void ArmCpu::initializeGic (void)
{
  write32 (gCpuInterface, kGiccControl, 0);
  // In the non-secure GICv2 view, bit 0 controls Group 1 delivery.
  write32 (gDistributor, kGicdControl, read32 (gDistributor, kGicdControl) & ~1U);
  gInterruptCount = ((read32 (gDistributor, kGicdType) & 31) + 1) * 32;
  for (unsigned id = 0; id < gInterruptCount && id < 1020; id += 32) {
    write32 (gDistributor, kGicdDisable + id / 8, 0xffffffff);
    write32 (gDistributor, kGicdClearPending + id / 8, 0xffffffff);
    write32 (gDistributor, kGicdClearActive + id / 8, 0xffffffff);
  }
  uint32_t enabled = 1U | (1U << gTimerInterrupt);
  write32 (gDistributor, kGicdGroup, read32 (gDistributor, kGicdGroup) | enabled);
  *reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdPriority) = 0x80;
  *reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdPriority + gTimerInterrupt) = 0x80;
  write32 (gDistributor, kGicdConfig + 4, read32 (gDistributor, kGicdConfig + 4) & ~(2U << ((gTimerInterrupt - 16) * 2)));
}

bool ArmCpu::start (IOService *provider)
{
  if (!mapGic () || !IOCPU::start (provider)) { return false; }
  initializeGic ();
  cpuName = OSSymbol::withCStringNoCopy ("ARM architectural boot CPU");
  if (cpuName == nullptr) { return false; }
  uint32_t physical;
  OSData *reg = OSDynamicCast (OSData, provider->getProperty ("reg"));
  memcpy (&physical, reg->getBytesNoCopy (), sizeof (physical));
  ml_processor_info_t info = {};
  info.cpu_id = this;
  info.phys_id = physical;
  info.log_id = ml_get_boot_cpu_number ();
  info.cluster_type = ml_get_boot_cluster ();
  kern_return_t status = ml_processor_register (&info, &machProcessor, &ipi_handler);
  if (status != KERN_SUCCESS) { panic ("ArmCpu: boot CPU registration failed: %d", status); }
  setCPUNumber (info.log_id);
  controller = new IOCPUInterruptController;
  if (controller == nullptr || controller->initCPUInterruptController (1, 1) != kIOReturnSuccess) {
    panic ("ArmCpu: CPU interrupt controller allocation failed");
  }
  controller->registerCPUInterruptController ();
  controller->enableCPUInterrupt (this);
  if (controller->registerInterrupt (provider, info.log_id, this, &ArmCpu::dispatch, nullptr) != kIOReturnSuccess) {
    panic ("ArmCpu: CPU IRQ registration failed");
  }
  initCPU (true);
  if (!sprd_graphics_console_start_interrupts (armcpu_spi_attach)) {
    panic ("ArmCpu: display interrupt registration failed");
  }
  armcpu_registered = 1;
  registerService ();
  return true;
}

void ArmCpu::free (void)
{
  if (distributor != nullptr) { distributor->release (); }
  if (cpuInterface != nullptr) { cpuInterface->release (); }
  if (cpuName != nullptr) { cpuName->release (); }
  if (controller != nullptr) { controller->release (); }
  IOCPU::free ();
}

void ArmCpu::initCPU (bool boot)
{
  if (!boot) { panic ("ArmCpu: CPU resume is unsupported"); }
  write32 (gCpuInterface, kGiccPriorityMask, 0xff);
  write32 (gCpuInterface, kGiccBinaryPoint, 0);
  write32 (gDistributor, kGicdEnable, 1U | (1U << gTimerInterrupt));
  write32 (gDistributor, kGicdControl, read32 (gDistributor, kGicdControl) | 1U);
  // EOImodeNS=0 makes EOIR perform both priority drop and interrupt deactivation.
  write32 (gCpuInterface, kGiccControl, (read32 (gCpuInterface, kGiccControl) & ~(1U << 9)) | 1U);
  __asm__ volatile ("isb" ::: "memory");
  gGicReady = true;
  armcpu_gic_ready = 1;
  enableCPUTimeBase (true);
  setCPUState (kIOCPUStateRunning);
}

void ArmCpu::dispatch (void *target, void *, void *, int)
{
  static_cast<ArmCpu *> (target)->interrupt ();
}

void ArmCpu::interrupt (void)
{
  for (;;) {
    uint32_t token = read32 (gCpuInterface, kGiccAcknowledge);
    uint32_t id = token & 0x3ff;
    if (id >= 1020) { break; }
    if (id == gTimerInterrupt) {
      armcpu_timer_interrupts++;
      rtclock_intr (0);
    } else if (id == 0) {
      armcpu_ipi_interrupts++;
      ipi_handler ();
    } else {
      ArmCpuSpi *spi = nullptr;
      for (unsigned slot = 0; slot < gSpiUsed; slot++) {
        if (gSpi[slot].id == id) { spi = &gSpi[slot]; break; }
      }
      if (spi != nullptr) {
        spi->count++;
        spi->handler (spi->context);
      } else if (id >= 32) {
        armcpu_spi_unhandled++;
        armcpu_spi_unhandled_id = id;
        write32 (gDistributor, kGicdDisable + (id / 32) * 4, 1U << (id % 32));
      } else {
        panic ("ArmCpu: unexpected PPI %u", id);
      }
    }
    __asm__ volatile ("dsb sy" ::: "memory");
    write32 (gCpuInterface, kGiccEnd, token);
    __asm__ volatile ("isb" ::: "memory");
  }
}

void ArmCpu::signalCPU (IOCPU *target)
{
  if (target != this) { panic ("ArmCpu: secondary CPUs are unsupported"); }
  __asm__ volatile ("dsb ishst" ::: "memory");
  write32 (gDistributor, kGicdSoftwareInterrupt, gBootTarget << 16);
}

void ArmCpu::enableCPUTimeBase (bool enabled)
{
  uint64_t control = enabled ? 1 : 0;
  __asm__ volatile ("msr cntp_ctl_el0, %0\n\tisb" :: "r" (control) : "memory");
}

void ArmCpu::quiesceCPU (void)
{
  enableCPUTimeBase (false);
  write32 (gCpuInterface, kGiccControl, read32 (gCpuInterface, kGiccControl) & ~1U);
}

void ArmCpu::haltCPU (void)
{
  quiesceCPU ();
  for (;;) { __asm__ volatile ("wfi"); }
}

kern_return_t ArmCpu::startCPU (vm_offset_t, vm_offset_t)
{
  return KERN_NOT_SUPPORTED;
}

const OSSymbol *ArmCpu::getCPUName (void)
{
  return cpuName;
}

extern "C" IOReturn armcpu_spi_attach (uint32_t intid, bool edge, void (*handler) (void *), void *context,
                                       uint32_t *readback, uint64_t *router)
{
  if (!gGicReady || handler == nullptr) { return kIOReturnNotReady; }
  if (intid < 32 || intid >= 1020 || intid >= gInterruptCount) { return kIOReturnBadArgument; }
  boolean_t enabled = ml_set_interrupts_enabled (FALSE);
  for (unsigned slot = 0; slot < gSpiUsed; slot++) {
    if (gSpi[slot].id == intid) { ml_set_interrupts_enabled (enabled); return kIOReturnExclusiveAccess; }
  }
  if (gSpiUsed == kSpiSlots) { ml_set_interrupts_enabled (enabled); return kIOReturnNoResources; }
  uint32_t word = (intid / 32) * 4, bit = 1U << (intid % 32);
  write32 (gDistributor, kGicdDisable + word, bit);
  write32 (gDistributor, kGicdGroup + word, read32 (gDistributor, kGicdGroup + word) | bit);
  *reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdPriority + intid) = 0xa0;
  unsigned cfg = kGicdConfig + (intid / 16) * 4, shift = (intid % 16) * 2 + 1;
  write32 (gDistributor, cfg, (read32 (gDistributor, cfg) & ~(1U << shift)) | ((edge ? 1U : 0U) << shift));
  *reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdTarget + intid) = gBootTarget;
  gSpi[gSpiUsed++] = {intid, handler, context, 0};
  write32 (gDistributor, kGicdEnable + word, bit);
  if (readback != nullptr) {
    *readback = ((read32 (gDistributor, kGicdGroup + word) & bit) ? 1U : 0U) |
        ((read32 (gDistributor, kGicdEnable + word) & bit) ? 2U : 0U) |
        (((read32 (gDistributor, cfg) >> shift) & 1U) << 2) |
        (static_cast<uint32_t> (*reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdPriority + intid)) << 8);
  }
  if (router != nullptr) { *router = *reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdTarget + intid); }
  ml_set_interrupts_enabled (enabled);
  return kIOReturnSuccess;
}

extern "C" uint64_t armcpu_spi_count (uint32_t intid)
{
  boolean_t enabled = ml_set_interrupts_enabled (FALSE);
  uint64_t count = 0;
  for (unsigned slot = 0; slot < gSpiUsed; slot++) {
    if (gSpi[slot].id == intid) { count = gSpi[slot].count; break; }
  }
  ml_set_interrupts_enabled (enabled);
  return count;
}

extern "C" IOReturn armcpu_spi_detach (uint32_t intid, void (*handler) (void *), void *context)
{
  if (!gGicReady) { return kIOReturnNotReady; }
  boolean_t enabled = ml_set_interrupts_enabled (FALSE);
  for (unsigned slot = 0; slot < gSpiUsed; slot++) {
    if (gSpi[slot].id != intid) { continue; }
    if (gSpi[slot].handler != handler || gSpi[slot].context != context) {
      ml_set_interrupts_enabled (enabled);
      return kIOReturnExclusiveAccess;
    }
    uint32_t word = (intid / 32) * 4, bit = 1U << (intid % 32);
    write32 (gDistributor, kGicdDisable + word, bit);
    write32 (gDistributor, kGicdClearPending + word, bit);
    gSpi[slot] = gSpi[--gSpiUsed];
    gSpi[gSpiUsed] = {};
    ml_set_interrupts_enabled (enabled);
    return kIOReturnSuccess;
  }
  ml_set_interrupts_enabled (enabled);
  return kIOReturnNotFound;
}
