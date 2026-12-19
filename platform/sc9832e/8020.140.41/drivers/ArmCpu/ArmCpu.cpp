// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOCPU.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <mach/processor.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm/board_config.h>

extern "C" void rtclock_intr (unsigned int);
extern "C" void CleanPoC_DcacheRegion_Force (vm_offset_t, size_t);
extern "C" void sc9832e_secondary_start_addresses (unsigned, uint32_t *, uint32_t *, uint32_t *);
extern "C" void ml_cpu_init_completed (void);
extern "C" void ml_arm_sleep (void) __dead2;
extern "C" bool ml_cpu_signal_is_enabled (void);
extern "C" kern_return_t IOCPURunPlatformActiveActions (void);
extern "C" kern_return_t IOCPURunPlatformQuiesceActions (void);
extern "C" uint64_t armcpu_spi_count (uint32_t);
extern "C" IOReturn armcpu_spi_detach (uint32_t, void (*) (void *), void *);
extern "C" IOReturn armcpu_spi_attach (uint32_t, bool, void (*) (void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_irq_attach_existing (uint32_t, void (*) (void *), void *);
extern "C" IOReturn armcpu_spi_mask (uint32_t);
extern "C" IOReturn armcpu_spi_unmask (uint32_t);
extern "C" bool sprd_graphics_console_start_interrupts (IOReturn (*) (uint32_t, bool, void (*) (void *), void *, uint32_t *, uint64_t *));
bool sc9832eConfigureBootCpuClock (IOService *);

struct SecondaryStart {
  uint32_t bootArgs;
  uint32_t cpuData;
  uint32_t entry;
};

static_assert (sizeof (SecondaryStart) == 12, "EL2 handshake ABI");
static SecondaryStart gSecondaryStart[MAX_CPUS];

// PSCI enters AArch64 EL2, but the linked armv7k object carries these instructions as data.
alignas (4) static const uint32_t kSecondaryEntry[] = {
  0xd53c1004, // mrs x4, SCTLR_EL2
  0x927ff884, // and x4, x4, #0xfffffffffffffffe
  0x927df884, // and x4, x4, #0xfffffffffffffffb
  0x9273f884, // and x4, x4, #0xffffffffffffefff
  0xd51c1004, // msr SCTLR_EL2, x4
  0xd5033fdf, // isb
  0xd50c871f, // tlbi alle2
  0xd5033f9f, // dsb sy
  0xd5033fdf, // isb
  0xd51c111f, // msr HCR_EL2, xzr
  0xd5033fdf, // isb
  0xd2800064, // mov x4, #0x3
  0xd51ce104, // msr CNTHCTL_EL2, x4
  0xd51ce07f, // msr CNTVOFF_EL2, xzr
  0xd51ce23f, // msr CNTHP_CTL_EL2, xzr
  0xd2867fe4, // mov x4, #0x33ff
  0xd51c1144, // msr CPTR_EL2, x4
  0xd51c117f, // msr HSTR_EL2, xzr
  0xd51c211f, // msr VTTBR_EL2, xzr
  0xd5380504, // mrs x4, ID_AA64DFR0_EL1
  0x93482c84, // sbfx x4, x4, #8, #4
  0xf100049f, // cmp x4, #0x1
  0x5400008b, // b.lt no PMU
  0xd53b9c04, // mrs x4, PMCR_EL0
  0xd34b3c84, // ubfx x4, x4, #11, #5
  0x14000002, // b set MDCR
  0xaa1f03e4, // mov x4, xzr
  0xd51c1124, // msr MDCR_EL2, x4
  0xd5380004, // mrs x4, MIDR_EL1
  0xd51c0004, // msr VPIDR_EL2, x4
  0xd53800a4, // mrs x4, MPIDR_EL1
  0xd51c00a4, // msr VMPIDR_EL2, x4
  0xd2800f04, // mov x4, #0x78
  0xf2a018a4, // movk x4, #0xc5, lsl #16
  0xd5181004, // msr SCTLR_EL1, x4
  0xd518205f, // msr TCR_EL1, xzr
  0xd518201f, // msr TTBR0_EL1, xzr
  0xd518203f, // msr TTBR1_EL1, xzr
  0xd5033fdf, // isb
  0xd508871f, // tlbi vmalle1
  0xd508751f, // ic iallu
  0xd5033f9f, // dsb sy
  0xd5033fdf, // isb
  0xd2803a64, // mov x4, #0x1d3
  0xd51c4004, // msr SPSR_EL2, x4
  0xb9400802, // ldr w2, [x0, #0x8]
  0xd51c4022, // msr ELR_EL2, x2
  0x29400400, // ldp w0, w1, [x0]
  0xd69f03e0, // eret
};

static constexpr uint32_t kPsciCpuOn = 0x84000003;
static constexpr uint32_t kPsciEntryFirst = 0x80000000;
static constexpr uint32_t kPsciEntryLast = 0xfeffffff;

static int32_t psci (uint32_t function, uint32_t cpu = 0, uint32_t entry = 0, uint32_t context = 0)
{
  register uint32_t r0 __asm__ ("r0") = function;
  register uint32_t r1 __asm__ ("r1") = cpu;
  register uint32_t r2 __asm__ ("r2") = entry;
  register uint32_t r3 __asm__ ("r3") = context;
  __asm__ volatile (".arch_extension sec\n\tsmc #0" :
      "+r" (r0), "+r" (r1), "+r" (r2), "+r" (r3) : : "r12", "cc", "memory");
  return static_cast<int32_t> (r0);
}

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
static const unsigned kSecondaryStartTimeoutMs = 500;

static uintptr_t gDistributor;
static uintptr_t gCpuInterface;
static uint32_t gBootTarget;
static uint32_t gTimerInterrupt;
static uint32_t gInterruptCount;
static bool gGicReady;
static IOSimpleLock *gGicLock;
static IOLock *gSecondaryStartLock;
static volatile uint32_t gOnlineMask;
static IOCPUInterruptController *gController;

struct ArmCpuSpi {
  uint32_t id;
  void (*handler) (void *);
  void *context;
  uint64_t count;
  unsigned inFlight;
  bool detaching;
};
static ArmCpuSpi gSpi[kSpiSlots];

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

class ArmCpuInterruptController : public IOCPUInterruptController {
  OSDeclareDefaultStructors (ArmCpuInterruptController)
public:
  IOReturn handleInterrupt (void *, IOService *nub, int) override;
};

OSDefineMetaClassAndStructors (ArmCpuInterruptController, IOCPUInterruptController)

class GicGuard {
  IOInterruptState state = IOSimpleLockLockDisableInterrupt (gGicLock);
public:
  ~GicGuard () { IOSimpleLockUnlockEnableInterrupt (gGicLock, state); }
};

class ArmCpu : public IOCPU {
  OSDeclareDefaultStructors (ArmCpu)
  IOMemoryMap *distributor = nullptr;
  IOMemoryMap *cpuInterface = nullptr;
  const OSSymbol *cpuName = nullptr;
  uint32_t physical = 0;
  uint32_t targetMask = 0;
  bool mapGic (void);
  void initializeGic (void);
  friend class ArmCpuInterruptController;
  void interrupt (void);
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
  if (ml_get_cpu_number (physical) < 0) { return nullptr; }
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
  uint32_t counterFrequency;
  __asm__ volatile ("mrc p15, 0, %0, c14, c0, 0" : "=r" (counterFrequency));
  if (!valid || gTimerInterrupt < 16 || gTimerInterrupt >= 32 || !frequency || frequency != counterFrequency) { return false; }
  if (regions[1] < 0x1000 || regions[3] < 0x1000) { return false; }
  for (unsigned index = 0; index < 4; index += 2) {
    if (regions[index] < bus[0] || regions[index] - bus[0] > bus[2] ||
        regions[index + 1] > bus[2] - (regions[index] - bus[0]) || regions[index + 1] > UINT32_MAX ||
        bus[1] > UINT32_MAX || regions[index] - bus[0] > UINT32_MAX - bus[1] ||
        regions[index + 1] - 1 > UINT32_MAX - (bus[1] + regions[index] - bus[0])) { return false; }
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
  return true;
}

void ArmCpu::initializeGic (void)
{
  // Non-secure GICv2 bit 0 controls Group 1 delivery.
  write32 (gDistributor, kGicdControl, read32 (gDistributor, kGicdControl) & ~1U);
  gInterruptCount = ((read32 (gDistributor, kGicdType) & 31) + 1) * 32;
  for (unsigned id = 32; id < gInterruptCount && id < 1020; id += 32) {
    write32 (gDistributor, kGicdDisable + id / 8, 0xffffffff);
    write32 (gDistributor, kGicdClearPending + id / 8, 0xffffffff);
    write32 (gDistributor, kGicdClearActive + id / 8, 0xffffffff);
  }
}

bool ArmCpu::start (IOService *provider)
{
  auto *reg = OSDynamicCast (OSData, provider->getProperty ("reg"));
  memcpy (&physical, reg->getBytesNoCopy (), sizeof (physical));
  const auto logical = static_cast<unsigned> (ml_get_cpu_number (physical));
  const bool isBoot = logical == static_cast<unsigned> (ml_get_boot_cpu_number ());
  if (isBoot) {
    if (!mapGic ()) { return false; }
  } else {
    waitForService (resourceMatching ("ArmCpuInterrupts"));
  }
  if (!IOCPU::start (provider)) { return false; }
  cpuName = OSSymbol::withCStringNoCopy (isBoot ? "ARM architectural boot CPU" : "ARM architectural CPU");
  if (cpuName == nullptr) { return false; }

  ml_processor_info_t info = {};
  info.cpu_id = this;
  info.phys_id = physical;
  info.log_id = logical;
  info.cluster_type = ml_get_boot_cluster_type ();
  perfmon_interrupt_handler_func performanceHandler;
  kern_return_t status = ml_processor_register (&info, &machProcessor, &ipi_handler, &performanceHandler);
  if (status != KERN_SUCCESS) { panic ("ArmCpu: CPU %u registration failed: %d", logical, status); }
  setCPUNumber (logical);

  if (isBoot) {
    gGicLock = IOSimpleLockAlloc ();
    gSecondaryStartLock = IOLockAlloc ();
    gController = new ArmCpuInterruptController;
    int count = static_cast<int> (ml_get_cpu_count ());
    if (gGicLock == nullptr || gSecondaryStartLock == nullptr || gController == nullptr ||
        gController->initCPUInterruptController (count, count) != kIOReturnSuccess) {
      panic ("ArmCpu: CPU interrupt controller allocation failed");
    }
    gController->registerCPUInterruptController ();
    initializeGic ();
    gController->enableCPUInterrupt (this);
    status = processor_start (machProcessor);
    if (status != KERN_SUCCESS) { panic ("ArmCpu: CPU %u start failed: %d", logical, status); }
    if (!sprd_graphics_console_start_interrupts (armcpu_spi_attach)) {
      panic ("ArmCpu: display interrupt registration failed");
    }
    if (!sc9832eConfigureBootCpuClock (this)) { IOLog ("ArmCpu: MPLL setup failed\n"); }
    publishResource ("ArmCpuInterrupts");
  } else {
    IOLockLock (gSecondaryStartLock);
    gController->enableCPUInterrupt (this);
    setCPUState (kIOCPUStateStopped);
    status = processor_start (machProcessor);
    if (status == KERN_SUCCESS) {
      uint64_t deadline;
      clock_interval_to_deadline (kSecondaryStartTimeoutMs, kMillisecondScale, &deadline);
      const uint32_t cpuBit = 1U << logical;
      while (!(__atomic_load_n (&gOnlineMask, __ATOMIC_ACQUIRE) & cpuBit) &&
          mach_absolute_time () < deadline) {
        IOSleep (1);
      }
    }
    IOLockUnlock (gSecondaryStartLock);
    if (status != KERN_SUCCESS) { panic ("ArmCpu: CPU %u start failed: %d", logical, status); }
  }
  registerService ();
  return true;
}

void ArmCpu::free (void)
{
  if (distributor != nullptr) { distributor->release (); }
  if (cpuInterface != nullptr) { cpuInterface->release (); }
  if (cpuName != nullptr) { cpuName->release (); }
  IOCPU::free ();
}

void ArmCpu::initCPU (bool boot)
{
  const unsigned cpu = getCPUNumber ();
  const bool isBoot = cpu == static_cast<unsigned> (ml_get_boot_cpu_number ());
  if (!boot && isBoot && ml_is_quiescing ()) {
    IOCPURunPlatformActiveActions ();
  }
  write32 (gCpuInterface, kGiccControl, 0);
  // ITARGETSR0..7 are banked and identify the local interface independently of MPIDR.
  uint32_t targets = 0;
  for (unsigned offset = kGicdTarget; offset < kGicdTarget + 0x20; offset += 4) {
    targets |= read32 (gDistributor, offset);
  }
  targets |= targets >> 16;
  targets |= targets >> 8;
  __atomic_store_n (&targetMask, targets & 0xff, __ATOMIC_RELEASE);
  if (targetMask == 0) { panic ("ArmCpu: no GIC target for CPU %u", static_cast<unsigned> (getCPUNumber ())); }

  if (!isBoot) {
    write32 (gDistributor, kGicdDisable, 0xffff0000);
    write32 (gDistributor, kGicdClearPending, 0xffff0000);
  }
  uint32_t enabled = 1U | (1U << gTimerInterrupt);
  write32 (gDistributor, kGicdGroup, read32 (gDistributor, kGicdGroup) | enabled);
  *reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdPriority) = 0x80;
  *reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdPriority + gTimerInterrupt) = 0x80;
  write32 (gDistributor, kGicdConfig + 4, read32 (gDistributor, kGicdConfig + 4) &
      ~(2U << ((gTimerInterrupt - 16) * 2)));
  write32 (gDistributor, kGicdEnable, enabled);
  if (isBoot && !gGicReady) {
    GicGuard guard;
    gBootTarget = targetMask;
    write32 (gDistributor, kGicdControl, read32 (gDistributor, kGicdControl) | 1U);
    gGicReady = true;
    armcpu_gic_ready = 1;
  }
  // EOImodeNS=0 makes EOIR drop priority and deactivate the IRQ.
  write32 (gCpuInterface, kGiccPriorityMask, 0xff);
  write32 (gCpuInterface, kGiccBinaryPoint, 0);
  write32 (gCpuInterface, kGiccControl, (read32 (gCpuInterface, kGiccControl) & ~(1U << 9)) | 1U);
  __asm__ volatile ("isb" ::: "memory");
  enableCPUTimeBase (true);
  setCPUState (kIOCPUStateRunning);
  // Self-IPI clears SIGPdisabled via ipi_handler so xcalls and WFI idle work.
  signalCPU (this);
  while (ml_get_interrupts_enabled () && !ml_cpu_signal_is_enabled ()) {
    __asm__ volatile ("dmb ish" ::: "memory");
  }
  if (boot && __atomic_add_fetch (&armcpu_registered, 1U, __ATOMIC_ACQ_REL) == ml_get_cpu_count ()) {
    ml_cpu_init_completed ();
  }
  __atomic_fetch_or (&gOnlineMask, 1U << cpu, __ATOMIC_RELEASE);
}

IOReturn ArmCpuInterruptController::handleInterrupt (void *, IOService *nub, int)
{
  static_cast<ArmCpu *> (nub)->interrupt ();
  return kIOReturnSuccess;
}

void ArmCpu::interrupt (void)
{
  for (;;) {
    uint32_t token = read32 (gCpuInterface, kGiccAcknowledge);
    uint32_t id = token & 0x3ff;
    if (id >= 1020) { break; }
    if (id == 0) {
      __atomic_fetch_add (&armcpu_ipi_interrupts, 1, __ATOMIC_RELAXED);
      // Pair the SGI acknowledge with the sender's publication of the IPI flags.
      __asm__ volatile ("dmb ish" ::: "memory");
      write32 (gCpuInterface, kGiccEnd, token);
      ipi_handler ();
      continue;
    }
    if (id == gTimerInterrupt) {
      __atomic_fetch_add (&armcpu_timer_interrupts, 1, __ATOMIC_RELAXED);
      rtclock_intr (0);
    } else {
      ArmCpuSpi *spi = nullptr;
      {
        GicGuard guard;
        for (auto &entry : gSpi) {
          if (entry.handler != nullptr && entry.id == id && !entry.detaching) {
            spi = &entry;
            ++spi->count;
            ++spi->inFlight;
            break;
          }
        }
        if (spi == nullptr && (id < 16 || id >= 32)) {
          armcpu_spi_unhandled++;
          armcpu_spi_unhandled_id = id;
          if (id >= 32) {
            write32 (gDistributor, kGicdDisable + (id / 32) * 4, 1U << (id % 32));
          }
        }
      }
      if (spi != nullptr) {
        spi->handler (spi->context);
        GicGuard guard;
        --spi->inFlight;
      } else if (id >= 16 && id < 32) {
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
  auto *cpu = static_cast<ArmCpu *> (target);
  __asm__ volatile ("dsb ishst" ::: "memory");
  write32 (gDistributor, kGicdSoftwareInterrupt, __atomic_load_n (&cpu->targetMask, __ATOMIC_ACQUIRE) << 16);
}

void ArmCpu::enableCPUTimeBase (bool enabled)
{
  uint32_t control = enabled ? 1 : 0;
  __asm__ volatile ("mcr p15, 0, %0, c14, c2, 1\n\tisb" :: "r" (control) : "memory");
}

void ArmCpu::quiesceCPU (void)
{
  if (getCPUNumber () == static_cast<UInt32> (ml_get_boot_cpu_number ())) {
    IOCPURunPlatformQuiesceActions ();
  }
  enableCPUTimeBase (false);
  write32 (gCpuInterface, kGiccControl, read32 (gCpuInterface, kGiccControl) & ~1U);
  ml_arm_sleep ();
}

void ArmCpu::haltCPU (void)
{
  setCPUState (kIOCPUStateStopped);
  processor_exit (machProcessor);
}

kern_return_t ArmCpu::startCPU (vm_offset_t, vm_offset_t)
{
  const UInt32 logical = getCPUNumber ();
  auto &start = gSecondaryStart[logical];
  auto entryVA = reinterpret_cast<vm_offset_t> (kSecondaryEntry);
  auto startVA = reinterpret_cast<vm_offset_t> (&start);
  uint32_t entry = ml_static_vtop (entryVA);
  uint32_t context = ml_static_vtop (startVA);
  if (entry < kPsciEntryFirst || entry > kPsciEntryLast) { return KERN_INVALID_ADDRESS; }
  sc9832e_secondary_start_addresses (logical, &start.bootArgs, &start.cpuData, &start.entry);
  CleanPoC_DcacheRegion_Force (entryVA, sizeof (kSecondaryEntry));
  CleanPoC_DcacheRegion_Force (startVA, sizeof (start));
  __asm__ volatile ("dsb sy" ::: "memory");
  int32_t status = psci (kPsciCpuOn, physical, entry, context);
  if (status == 0) { return KERN_SUCCESS; }
  return KERN_FAILURE;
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
  GicGuard guard;
  ArmCpuSpi *slot = nullptr;
  for (auto &entry : gSpi) {
    if (entry.handler != nullptr && entry.id == intid) { return kIOReturnExclusiveAccess; }
    if (slot == nullptr && entry.handler == nullptr) { slot = &entry; }
  }
  if (slot == nullptr) { return kIOReturnNoResources; }
  uint32_t word = (intid / 32) * 4, bit = 1U << (intid % 32);
  write32 (gDistributor, kGicdDisable + word, bit);
  write32 (gDistributor, kGicdGroup + word, read32 (gDistributor, kGicdGroup + word) | bit);
  unsigned cfg = kGicdConfig + (intid / 16) * 4, shift = (intid % 16) * 2 + 1;
  *reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdPriority + intid) = 0xa0;
  write32 (gDistributor, cfg, (read32 (gDistributor, cfg) & ~(1U << shift)) | ((edge ? 1U : 0U) << shift));
  *reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdTarget + intid) = static_cast<uint8_t> (gBootTarget);
  *slot = {intid, handler, context, 0, 0, false};
  write32 (gDistributor, kGicdEnable + word, bit);
  if (readback != nullptr) {
    *readback = ((read32 (gDistributor, kGicdGroup + word) & bit) ? 1U : 0U) |
        ((read32 (gDistributor, kGicdEnable + word) & bit) ? 2U : 0U) |
        (((read32 (gDistributor, cfg) >> shift) & 1U) << 2) |
        (static_cast<uint32_t> (*reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdPriority + intid)) << 8);
  }
  if (router != nullptr) { *router = *reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdTarget + intid); }
  return kIOReturnSuccess;
}

extern "C" IOReturn armcpu_irq_attach_existing (uint32_t intid, void (*handler) (void *), void *context)
{
  if (!gGicReady || handler == nullptr) { return kIOReturnNotReady; }
  if (intid < 16 || intid == gTimerInterrupt || intid >= 1020 || intid >= gInterruptCount) { return kIOReturnBadArgument; }
  GicGuard guard;
  ArmCpuSpi *slot = nullptr;
  for (auto &entry : gSpi) {
    if (entry.handler != nullptr && entry.id == intid) { return kIOReturnExclusiveAccess; }
    if (slot == nullptr && entry.handler == nullptr) { slot = &entry; }
  }
  if (slot == nullptr) { return kIOReturnNoResources; }
  uint32_t word = (intid / 32) * 4, bit = 1U << (intid % 32);
  write32 (gDistributor, kGicdDisable + word, bit);
  if (intid >= 32) {
    *reinterpret_cast<volatile uint8_t *> (gDistributor + kGicdTarget + intid) = static_cast<uint8_t> (gBootTarget);
  }
  *slot = {intid, handler, context, 0, 0, false};
  write32 (gDistributor, kGicdEnable + word, bit);
  if (!(read32 (gDistributor, kGicdEnable + word) & bit)) {
    *slot = {};
    return kIOReturnNotPermitted;
  }
  return kIOReturnSuccess;
}

extern "C" uint64_t armcpu_spi_count (uint32_t intid)
{
  GicGuard guard;
  for (auto &entry : gSpi) {
    if (entry.handler != nullptr && entry.id == intid) { return entry.count; }
  }
  return 0;
}

extern "C" IOReturn armcpu_spi_detach (uint32_t intid, void (*handler) (void *), void *context)
{
  if (!gGicReady) { return kIOReturnNotReady; }
  ArmCpuSpi *slot = nullptr;
  {
    GicGuard guard;
    for (auto &entry : gSpi) {
      if (entry.handler == nullptr || entry.id != intid) { continue; }
      if (entry.handler != handler || entry.context != context || entry.detaching) { return kIOReturnExclusiveAccess; }
      uint32_t word = (intid / 32) * 4, bit = 1U << (intid % 32);
      write32 (gDistributor, kGicdDisable + word, bit);
      write32 (gDistributor, kGicdClearPending + word, bit);
      entry.detaching = true;
      slot = &entry;
      break;
    }
  }
  if (slot == nullptr) { return kIOReturnNotFound; }
  // A dispatched handler can finish and take the GIC lock before its context is released.
  for (;;) {
    {
      GicGuard guard;
      if (slot->inFlight == 0) { *slot = {}; return kIOReturnSuccess; }
    }
    __asm__ volatile ("yield");
  }
}

extern "C" IOReturn armcpu_spi_mask (uint32_t intid)
{
  if (!gGicReady || intid < 16 || intid == gTimerInterrupt || intid >= gInterruptCount) { return kIOReturnNotReady; }
  GicGuard guard;
  write32 (gDistributor, kGicdDisable + (intid / 32) * 4, 1U << (intid % 32));
  return kIOReturnSuccess;
}

extern "C" IOReturn armcpu_spi_unmask (uint32_t intid)
{
  if (!gGicReady || intid < 16 || intid == gTimerInterrupt || intid >= gInterruptCount) { return kIOReturnNotReady; }
  GicGuard guard;
  for (auto &entry : gSpi) {
    if (entry.handler != nullptr && entry.id == intid && !entry.detaching) {
      write32 (gDistributor, kGicdEnable + (intid / 32) * 4, 1U << (intid % 32));
      return kIOReturnSuccess;
    }
  }
  return kIOReturnNotFound;
}
