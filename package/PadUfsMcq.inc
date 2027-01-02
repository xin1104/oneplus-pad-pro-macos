// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8650 UFS 4.0 Multi-Circular Queue (MCQ) transport layer (UFSHCI 4.0).
// Included before DirectUfsData.inc in the generated NativeUfs.cpp translation unit.

struct PadMcqCqe {
  uint64_t ucdBaseAddr;   // DW 0-1: bits 63:7 UCD physical address, bits 4:0 SQ ID
  uint16_t rspLen;        // DW 2
  uint16_t rspOff;
  uint16_t prdtLen;       // DW 3
  uint16_t prdtOff;
  uint8_t ocs;            // DW 4: Overall Command Status
  uint8_t extErr;
  uint16_t rsv1;
  uint8_t taskTag;        // DW 5
  uint8_t lun;
  uint8_t iid;
  uint8_t rsv2;
  uint32_t rsv3[2];       // DW 6-7
};
static_assert (sizeof (PadMcqCqe) == 32, "UFSHCI 4.0 CQE must be 32 bytes");

static constexpr unsigned kPadMcqQueues = 4;
static constexpr unsigned kPadMcqDepth = 32; // 32 entries * 32B = 1024B per SQ and per CQ
static constexpr uint32_t kPadMcqQcfgStride = 0x40U;
static constexpr uint32_t kPadMcqOprBaseOff = 0x21000U; // 0x1da5000 - 0x1d84000 (stock OPD2404 FDT)
static constexpr uint32_t kPadMcqOprStride = 0x100U;
static constexpr uint32_t kPadMcqCqisVsOff = 0x08U;     // UFS_MEM_CQIS_VS inside 0x1da4000

struct PadMcqHwQueue {
  uint32_t id;
  uintptr_t cfgBase;
  uintptr_t sqdBase;      // OPR_SQD:  +0x0 SQHP, +0x4 SQTP, +0x8 SQRTC, +0xc SQCTI, +0x10 SQRTS
  uintptr_t cqdBase;      // OPR_CQD:  +0x0 CQHP, +0x4 CQTP
  uintptr_t cqisBase;     // OPR_CQIS: +0x0 CQIS, +0x4 CQIE
  uint32_t *sqe;          // kPadMcqDepth * 8 dwords (1024B)
  PadMcqCqe *cqe;         // kPadMcqDepth * 32B (1024B)
  uint64_t sqPhys;
  uint64_t cqPhys;
  uint32_t sqTail;
  uint32_t cqHead;
  IOSimpleLock *sqLock;
  IOSimpleLock *cqLock;
  volatile uint64_t submits;
  volatile uint64_t completes;
  volatile uint64_t irqs;
};

// Until the NOP succeeds, only the initializer and IRQ handler may use MCQ.
enum : uint32_t { kPadMcqLegacy, kPadMcqTesting, kPadMcqOnline };

struct PadMcqState {
  bool probed;
  volatile uint32_t mode;
  bool coherentRings;
  const char *statusStr;
  OSSharedPtr<IOMemoryMap> cfgMap;
  OSSharedPtr<IOMemoryMap> sqdMap;
  OSSharedPtr<IOMemoryMap> vsMap;
  uintptr_t cfgBase;
  uintptr_t sqdBase;
  uintptr_t vsBase;
  IOBufferMemoryDescriptor *ringDma;
  uint8_t *ringVirt;
  uint64_t ringPhys;
  PadMcqHwQueue q[kPadMcqQueues];
  volatile uint32_t activeMask;
  volatile uint32_t completingMask;
  volatile uint32_t slotOcs[kSlots];
  volatile uint64_t totalIrqs;
  volatile uint64_t totalPolls;
  volatile uint64_t unknownCqe;
  uint32_t nopOcs;
  uint32_t nopResp;
};
static PadMcqState gPadMcq = {};

extern "C" volatile int opd2404_ufs_coherent_enable;
#ifdef __APPLE__
extern "C" void opd2404_cpufreq_storage_activity(void) __attribute__((weak_import));
#else
extern "C" void opd2404_cpufreq_storage_activity(void) __attribute__((weak));
#endif
extern "C" bool padUfsAsyncIrqClaimMcq (unsigned slotIdx);
extern "C" void padUfsAsyncIrqFlushWake (void);

extern "C" bool padMcqActive (void)
{
  return __atomic_load_n (&gPadMcq.mode, __ATOMIC_ACQUIRE) == kPadMcqOnline;
}

extern "C" bool padMcqSlotBusy (unsigned slotIdx)
{
  if (slotIdx >= kSlots) return true;
  return (__atomic_load_n (&gPadMcq.activeMask, __ATOMIC_ACQUIRE) & (1U << slotIdx)) != 0U;
}

extern "C" uint32_t padMcqSlotOcs (unsigned slotIdx)
{
  if (slotIdx >= kSlots) return 0x0fU;
  return __atomic_load_n (&gPadMcq.slotOcs[slotIdx], __ATOMIC_ACQUIRE);
}

static int padMcqSlotFromUcdPhys (uint64_t ucdPa, uint8_t tagHint)
{
  // O(1) verified hint fast-path avoids linear scanning up to 32 slots inside
  // the IRQ-disabled cqLock on every UFS completion (767k+ IRQs / 174k+ polls).
  const unsigned count = gSlotCount;
  if (count > kSlots) return -1;
  if (tagHint < count && gSlotGeom[tagHint].ucdPhys == ucdPa) {
    return static_cast<int> (tagHint);
  }
  for (unsigned s = 0; s < count; ++s) {
    if (gSlotGeom[s].ucdPhys == ucdPa) return static_cast<int> (s);
  }
  return -1;
}

static unsigned padMcqDrainCq (PadMcqHwQueue &hwq, bool fromIrq)
{
  IOInterruptState istate = IOSimpleLockLockDisableInterrupt (hwq.cqLock);
  const uint32_t cqtpBytes = read32 (hwq.cqdBase, 0x04);
  const uint32_t cqTail = (cqtpBytes >> 5) & (kPadMcqDepth - 1U);
  unsigned drained = 0;
  if (hwq.cqHead != cqTail) {
    __asm__ volatile ("dsb sy" ::: "memory");
    while (hwq.cqHead != cqTail) {
      PadMcqCqe *cqe = &hwq.cqe[hwq.cqHead];
      if (!gPadMcq.coherentRings) {
        cacheInvalidate (reinterpret_cast<const void *> (reinterpret_cast<uintptr_t> (cqe) & ~uintptr_t (63)), 64);
      }
      const uint64_t rawAddr = cqe->ucdBaseAddr;
      const uint8_t ocs = cqe->ocs;
      const uint8_t tagHint = cqe->taskTag;
      // CQHP is the consumption acknowledgement. A CPU writeback of the
      // 64-byte line could clobber the other 32-byte, device-owned CQE.
      hwq.cqHead = (hwq.cqHead + 1U) & (kPadMcqDepth - 1U);
      ++drained;
      if (!rawAddr) continue;
      const uint64_t ucdPa = rawAddr & ~0x7fULL;
      const int slotIdx = padMcqSlotFromUcdPhys (ucdPa, tagHint);
      if (slotIdx < 0 || static_cast<unsigned> (slotIdx) >= kSlots) {
        __atomic_fetch_add (&gPadMcq.unknownCqe, 1, __ATOMIC_RELAXED);
        continue;
      }
      const unsigned s = static_cast<unsigned> (slotIdx);
      // Publish a possible device cache loss before waking any command owner.
      if (!ocs) {
        const uint8_t *rsp = gSlotGeom[s].ucd + kRspOffset;
        cacheInvalidate (rsp, 64);
        padUfsObserveResponse (gSlotOpcode[s], rsp, gSlotFua[s] != 0U, s);
      }
      // Hold completingMask across activeMask release and async claim so a sync
      // poller cannot recycle slot s before gOutstanding/gSlotIssuedAt/async claim
      // finish, while async retries/reissues already observe activeMask cleared.
      __atomic_or_fetch (&gPadMcq.completingMask, 1U << s, __ATOMIC_RELEASE);
      __atomic_store_n (&gPadMcq.slotOcs[s], ocs, __ATOMIC_RELEASE);
      __atomic_and_fetch (&gOutstanding, ~gSlotGeom[s].bit, __ATOMIC_RELEASE);
      __atomic_store_n (&gSlotIssuedAt[s], 0, __ATOMIC_RELAXED);
      __atomic_and_fetch (&gPadMcq.activeMask, ~(1U << s), __ATOMIC_RELEASE);
      const bool claimedAsync = padUfsAsyncIrqClaimMcq (s);
      if (!claimedAsync && fromIrq) {
        uint64_t clear = 0;
        __atomic_compare_exchange_n (&gSlotDoneAt[s], &clear, mach_absolute_time (), false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
      }
      __atomic_and_fetch (&gPadMcq.completingMask, ~(1U << s), __ATOMIC_RELEASE);
      if (!claimedAsync) {
        __atomic_add_fetch (&gSlotGen[s], 1, __ATOMIC_RELEASE);
        thread_wakeup ((event_t) (uintptr_t) &gSlotGen[s]);
      }
    }
    __asm__ volatile ("dsb sy" ::: "memory");
    write32 (hwq.cqdBase, 0x00, hwq.cqHead * 32U); // REG_CQHP
    __asm__ volatile ("dsb sy" ::: "memory");
    __atomic_fetch_add (&hwq.completes, drained, __ATOMIC_RELAXED);
  }
  IOSimpleLockUnlockEnableInterrupt (hwq.cqLock, istate);
  return drained;
}

// Caller holds a register or issue gate through the last completion.
static void padMcqDrainAllCqs (void)
{
  __atomic_fetch_add (&gPadMcq.totalPolls, 1, __ATOMIC_RELAXED);
  for (unsigned i = 0; i < kPadMcqQueues; ++i) {
    (void) padMcqDrainCq (gPadMcq.q[i], false);
  }
  padUfsAsyncIrqFlushWake ();
}

static bool padMcqSleepIdle ()
{
  if (!padMcqActive ()) return true;
  for (auto &q : gPadMcq.q) {
    (void)padMcqDrainCq (q, false);
    if (read32 (q.sqdBase, 0) != q.sqTail * 32U ||
        read32 (q.sqdBase, 4) != q.sqTail * 32U ||
        read32 (q.cqdBase, 4) != q.cqHead * 32U) return false;
  }
  return !__atomic_load_n (&gPadMcq.activeMask, __ATOMIC_ACQUIRE) &&
         !__atomic_load_n (&gPadMcq.completingMask, __ATOMIC_ACQUIRE);
}

static void padMcqPollAllCqs (void)
{
  static_assert (kPadMcqQueues == 4 && kSlots <= 32, "MCQ queue mask assumes 4 queues and <=32 slots");
  if (!padMcqActive ()) return;
  const uint32_t mask = __atomic_load_n (&gPadMcq.activeMask, __ATOMIC_ACQUIRE);
  if (!mask) return;
  PadUfsRegsGate gate (kPadGateShared);
  if (!gate.open) return;
  __atomic_fetch_add (&gPadMcq.totalPolls, 1, __ATOMIC_RELAXED);
  for (unsigned i = 0; i < kPadMcqQueues; ++i) {
    // padMcqSubmit maps slotIdx strictly to queue (slotIdx & (kPadMcqQueues - 1)).
    if (!(mask & (0x11111111U << i))) continue;
    (void) padMcqDrainCq (gPadMcq.q[i], false);
  }
  padUfsAsyncIrqFlushWake ();
}

// After the storage chip lost writes that it had reported as done, nothing is written until the restart: APFS writes its new checkpoint
// after a flush, so what is on the flash stays the last whole one. UNMAP could take blocks of that one away. A panic text is still written.
extern "C" bool padUfsWriteRefused (uint8_t opcode)
{
  if ((opcode != 0x2aU && opcode != 0x35U && opcode != 0x42U) || !__atomic_load_n (&gPadUnsaved.lost, __ATOMIC_ACQUIRE) || gHostPanic) return false;
  static volatile bool told = false;
  if (!__atomic_exchange_n (&told, true, __ATOMIC_RELAXED))
    IOLog ("OPD2404 UFS: the storage chip was reset and may have lost writes; nothing is written until the restart\n");
  return true;
}

// A flush has succeeded. The chip tells of its reset to the first command after it, which may wait in another queue.
extern "C" bool padUfsFlushed (unsigned slotIdx)
{
  // Do not mark data safe when a concurrent reset prevents draining the
  // other queues. Wait for it, then check the chip's response under the gate.
  PadUfsIssueGate gate (slotIdx);
  if (!gate.open || gHost.poisoned) return false;
  if (padMcqActive ()) padMcqDrainAllCqs ();
  if (__atomic_load_n (&gPadUnsaved.lost, __ATOMIC_ACQUIRE) && !gHostPanic) return false;
  gPadUnsaved.flushed (gPadFlushMark[slotIdx]);
  return true;
}

static inline bool padMcqSlotPollBusy (unsigned slotIdx)
{
  const uint32_t bit = 1U << slotIdx;
  // Load activeMask before completingMask to synchronize with padMcqDrainCq()
  // setting completingMask before clearing activeMask.
  if (__atomic_load_n (&gPadMcq.activeMask, __ATOMIC_ACQUIRE) & bit) return true;
  return (__atomic_load_n (&gPadMcq.completingMask, __ATOMIC_ACQUIRE) & bit) != 0U;
}

extern "C" uint32_t padMcqPollSlot (unsigned slotIdx)
{
  if (slotIdx >= kSlots) return 0;
  if (!padMcqSlotPollBusy (slotIdx)) return 0;
  // A reset owner may miss an IRQ on its reserved slot. The CQ lock serializes
  // the drain with a late interrupt. Other IRQ users still honor both masks.
  if (!hostInterruptMode () || padUfsResetOwner ()) {
    PadUfsRegsGate gate (kPadGateShared);
    if (gate.open && padMcqActive ()) (void) padMcqDrainCq (gPadMcq.q[slotIdx & (kPadMcqQueues - 1U)], false);
  }
  return padMcqSlotPollBusy (slotIdx) ? 1U : 0U;
}

extern "C" void padMcqSubmit (unsigned slotIdx, const uint32_t words[8])
{
  if (slotIdx >= kSlots) return;
  PadMcqHwQueue &hwq = gPadMcq.q[slotIdx & (kPadMcqQueues - 1U)];
  __atomic_store_n (&gPadMcq.slotOcs[slotIdx], 0x0fU, __ATOMIC_RELEASE);
  const uint32_t newMask = __atomic_or_fetch (&gPadMcq.activeMask, 1U << slotIdx, __ATOMIC_RELEASE);

  IOInterruptState istate = IOSimpleLockLockDisableInterrupt (hwq.sqLock);
  uint32_t *dst = hwq.sqe + hwq.sqTail * 8U;
  for (unsigned i = 0; i < 8; ++i) dst[i] = words[i];
  if (gPadMcq.coherentRings) {
    __asm__ volatile ("dsb sy" ::: "memory");
  } else {
    cacheCivac (dst, 32);
  }
  hwq.sqTail = (hwq.sqTail + 1U) & (kPadMcqDepth - 1U);
  write32 (hwq.sqdBase, 0x04, hwq.sqTail * 32U); // REG_SQTP
  __asm__ volatile ("dsb sy" ::: "memory");
  __atomic_fetch_add (&hwq.submits, 1, __ATOMIC_RELAXED);
  IOSimpleLockUnlockEnableInterrupt (hwq.sqLock, istate);
  // 写完硬件门铃后再触发并发 IOWait 提频唤醒，避免增加命令下发延迟。
  if (!gHostPanic && preemption_enabled () &&
      __builtin_popcount (newMask) >= 2 && &opd2404_cpufreq_storage_activity) {
    opd2404_cpufreq_storage_activity ();
  }
}

extern "C" bool padMcqInterrupt (void)
{
  if (__atomic_load_n (&gPadMcq.mode, __ATOMIC_ACQUIRE) == kPadMcqLegacy) return false;
  const uint32_t is = read32 (gHost.hc, 0x20);
  if (!(is & (1U << 20))) {
    if (is & 1U) {
      write32 (gHost.hc, 0x20, 1U);
      __asm__ volatile ("dsb sy" ::: "memory");
    }
    return true;
  }
  __atomic_add_fetch (&gIrqCount, 1, __ATOMIC_RELEASE);
  __atomic_fetch_add (&native_ufs_irqs, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (&gPadMcq.totalIrqs, 1, __ATOMIC_RELAXED);

  // 先清 IS.CQES 再排空各 CQ，排空后复检 CQTP/CQHP 与中断状态，消除高并发下尾延迟丢中断竞态。
  for (unsigned pass = 0; pass < 8U; ++pass) {
    write32 (gHost.hc, 0x20, 1U << 20); // Clear IS.CQES BEFORE draining CQs
    __asm__ volatile ("dsb sy" ::: "memory");

    uint32_t cqMask = gPadMcq.vsBase ? read32 (gPadMcq.vsBase, kPadMcqCqisVsOff) : 0U;
    cqMask &= ((1U << kPadMcqQueues) - 1U);
    for (unsigned i = 0; i < kPadMcqQueues; ++i) {
      PadMcqHwQueue &hwq = gPadMcq.q[i];
      if ((cqMask & (1U << i)) ||
          (read32 (hwq.cqisBase, 0x00) & 1U) ||
          (read32 (hwq.cqdBase, 0x04) != read32 (hwq.cqdBase, 0x00))) {
        cqMask |= (1U << i);
      }
    }
    if (!cqMask) break;

    while (cqMask) {
      const unsigned qid = static_cast<unsigned> (__builtin_ctz (cqMask));
      cqMask &= cqMask - 1U;
      PadMcqHwQueue &hwq = gPadMcq.q[qid];
      write32 (hwq.cqisBase, 0x00, 1U); // Clear CQIS.TEPS before draining
      __asm__ volatile ("dsb sy" ::: "memory");
      if (pass == 0U) __atomic_fetch_add (&hwq.irqs, 1, __ATOMIC_RELAXED);
      (void) padMcqDrainCq (hwq, true);
    }

    bool pending = (read32 (gHost.hc, 0x20) & (1U << 20)) != 0U;
    for (unsigned i = 0; !pending && i < kPadMcqQueues; ++i) {
      PadMcqHwQueue &hwq = gPadMcq.q[i];
      if ((read32 (hwq.cqdBase, 0x04) != read32 (hwq.cqdBase, 0x00)) ||
          (read32 (hwq.cqisBase, 0x00) & 1U)) {
        pending = true;
      }
    }
    if (!pending) break;
  }
  padUfsAsyncIrqFlushWake ();
  return true;
}

// The registers of all queues, from the empty rings in gPadMcq. Also after a reset (PadUfsRecover.inc).
static void padMcqProgram (void)
{
  // 1. Enable MCQ_MODE_SELECT in REG_UFS_MEM_CFG (0x300) first.
  hostWrite (0x300, read32 (gHost.hc, 0x300) | 1U);

  // 2. Program all 4 SQ/CQ pairs (SQLBA/SQUBA/SQDAO/SQISAO/CQLBA/CQUBA/CQDAO/CQISAO/CQIE/CQATTR/SQATTR).
  const uint32_t qsize = kPadMcqDepth * 8U - 1U;
  for (unsigned i = 0; i < kPadMcqQueues; ++i) {
    PadMcqHwQueue &hwq = gPadMcq.q[i];
    write32 (hwq.cfgBase, 0x04, static_cast<uint32_t> (hwq.sqPhys));
    write32 (hwq.cfgBase, 0x08, static_cast<uint32_t> (hwq.sqPhys >> 32));
    write32 (hwq.cfgBase, 0x0c, kPadMcqOprBaseOff + 0x00U + i * kPadMcqOprStride);
    write32 (hwq.cfgBase, 0x10, kPadMcqOprBaseOff + 0x40U + i * kPadMcqOprStride);
    write32 (hwq.cfgBase, 0x24, static_cast<uint32_t> (hwq.cqPhys));
    write32 (hwq.cfgBase, 0x28, static_cast<uint32_t> (hwq.cqPhys >> 32));
    write32 (hwq.cfgBase, 0x2c, kPadMcqOprBaseOff + 0x80U + i * kPadMcqOprStride);
    write32 (hwq.cfgBase, 0x30, kPadMcqOprBaseOff + 0xc0U + i * kPadMcqOprStride);
    write32 (hwq.cqisBase, 0x00, 0xffffffffU); // Clear stale CQIS
    write32 (hwq.cqisBase, 0x04, 1U);          // Enable CQ Tail Entry Push IRQ
    write32 (hwq.cfgBase, 0x20, (1U << 31) | qsize);                // CQATTR: enable CQ
    write32 (hwq.cfgBase, 0x00, (1U << 31) | (i << 16) | qsize);    // SQATTR: enable SQ -> CQ i
    __asm__ volatile ("dsb sy" ::: "memory");
  }

  // 3. Configure MAC = 31 (32 active commands) in REG_UFS_MCQ_CFG (0x380).
  uint32_t mcqCfgReg = read32 (gHost.hc, 0x380);
  mcqCfgReg &= ~(0x1ffU << 8);
  mcqCfgReg |= (31U << 8);
  hostWrite (0x380, mcqCfgReg);
}

static volatile uint32_t gPadMcqInitLock = 0;

static void padMcqInitBackoff (void)
{
#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
  IOSleep (1);
#else
  IODelay (50);
#endif
}

static void padMcqInitLockAcquire (void)
{
  while (__atomic_exchange_n (&gPadMcqInitLock, 1U, __ATOMIC_ACQUIRE) != 0U) {
    padMcqInitBackoff ();
  }
}

static void padMcqInitLockRelease (void)
{
  __atomic_store_n (&gPadMcqInitLock, 0U, __ATOMIC_RELEASE);
}

static void padMcqSetStatus (const char *status)
{
  __atomic_store_n (&gPadMcq.statusStr, status, __ATOMIC_RELEASE);
}

static void padMcqReleaseResourcesLocked (void)
{
  for (unsigned i = kPadMcqQueues; i > 0; --i) {
    PadMcqHwQueue &hwq = gPadMcq.q[i - 1U];
#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
    if (hwq.cqLock) {
      IOSimpleLockFree (hwq.cqLock);
      hwq.cqLock = nullptr;
    }
    if (hwq.sqLock) {
      IOSimpleLockFree (hwq.sqLock);
      hwq.sqLock = nullptr;
    }
#else
    hwq.cqLock = nullptr;
    hwq.sqLock = nullptr;
#endif
    hwq.sqe = nullptr;
    hwq.cqe = nullptr;
    hwq.sqPhys = 0;
    hwq.cqPhys = 0;
    hwq.sqTail = 0;
    hwq.cqHead = 0;
    hwq.cfgBase = 0;
    __atomic_store_n (&hwq.sqdBase, 0, __ATOMIC_RELEASE);
    __atomic_store_n (&hwq.cqdBase, 0, __ATOMIC_RELEASE);
    hwq.cqisBase = 0;
  }
  if (gPadMcq.ringDma) {
#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
    gPadMcq.ringDma->complete ();
    gPadMcq.ringDma->release ();
#endif
    gPadMcq.ringDma = nullptr;
  }
  gPadMcq.ringVirt = nullptr;
  gPadMcq.ringPhys = 0;
#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
  gPadMcq.vsMap.reset ();
  gPadMcq.sqdMap.reset ();
  gPadMcq.cfgMap.reset ();
#else
  gPadMcq.vsMap = {};
  gPadMcq.sqdMap = {};
  gPadMcq.cfgMap = {};
#endif
  gPadMcq.vsBase = 0;
  gPadMcq.sqdBase = 0;
  gPadMcq.cfgBase = 0;
}

// Called with IE masked and gSlotLock held. Never admit commands to a stopped list.
static bool padMcqRestartLegacyLocked (void)
{
  hostWrite (0x60, 1);
  if (hostWaitRegister (0x60, 1, 1)) return true;
  hostWrite (0x34, 0); // Stop the controller if the legacy list cannot take over.
  gHost.poisoned = true;
  gHost.ready = false;
  padMcqSetStatus ("sdb-restore-timeout");
  return false;
}

static void padUfsMcqInitLocked (void)
{
  if (padMcqActive ()) return;
  if (gPadMcq.probed) return;
  gPadMcq.probed = true;
  padMcqSetStatus ("disabled");

  uint32_t mcqArg = 1;
  PE_parse_boot_argn ("opd2404-ufs-mcq", &mcqArg, sizeof (mcqArg));
  if (!mcqArg) return;
  if (!gHost.ready || gHost.poisoned || !gHost.hc || !gSlotLock || !hostInterruptMode ()) {
    padMcqSetStatus ("host-not-ready");
    return;
  }
  const uint32_t cap = read32 (gHost.hc, 0x00);
  const uint32_t mcqCap = read32 (gHost.hc, 0x04);
  const uint32_t ver = read32 (gHost.hc, 0x08);
  const uint32_t maxq = (mcqCap & 0xffU) + 1U;
  const uint32_t qcfgPtr = (mcqCap >> 16) & 0xffU;
  if (ver < 0x400U || !(cap & (1U << 30)) || !(mcqCap & (1U << 8)) || maxq < kPadMcqQueues || !qcfgPtr) {
    padMcqSetStatus ("unsupported");
    return;
  }

  // 先确保旧失败路径无残留资源，再按序映射与分配。
  padMcqReleaseResourcesLocked ();

  // Map MCQ Config (ufs_mem + QCFGPTR * 0x200), SQD/OPR (0x1da5000), and VS (0x1da4000).
  const uint64_t cfgPhys = UFS_HC_BASE + static_cast<uint64_t> (qcfgPtr) * 0x200ULL;
  gPadMcq.cfgBase = mapPhys (cfgPhys, 0x2000, gPadMcq.cfgMap);
  gPadMcq.sqdBase = mapPhys (0x01da5000ULL, 0x2000, gPadMcq.sqdMap);
  gPadMcq.vsBase = mapPhys (0x01da4000ULL, 0x10, gPadMcq.vsMap);
  if (!gPadMcq.cfgBase || !gPadMcq.sqdBase || !gPadMcq.vsBase) {
    padMcqReleaseResourcesLocked ();
    padMcqSetStatus ("mmio-map-fail");
    return;
  }

  // Allocate one physically contiguous 16 KiB DMA buffer holding 4 SQs (4*1 KiB) + 4 CQs (4*1 KiB).
  const bool wide = (cap & 0x01000000U) != 0U;
  __atomic_store_n (&gPadMcq.coherentRings,
                    __atomic_load_n (&opd2404_ufs_coherent_enable, __ATOMIC_ACQUIRE) != 0, __ATOMIC_RELEASE);
  gPadMcq.ringDma = hostContiguous (16384, 0, wide, &gPadMcq.ringVirt, &gPadMcq.ringPhys);
  if (!gPadMcq.ringDma) {
    padMcqReleaseResourcesLocked ();
    padMcqSetStatus ("dma-alloc-fail");
    return;
  }
  for (unsigned i = 0; i < kPadMcqQueues; ++i) {
    PadMcqHwQueue &hwq = gPadMcq.q[i];
    hwq.id = i;
    hwq.cfgBase = gPadMcq.cfgBase + i * kPadMcqQcfgStride;
    __atomic_store_n (&hwq.sqdBase, gPadMcq.sqdBase + i * kPadMcqOprStride, __ATOMIC_RELEASE);
    __atomic_store_n (&hwq.cqdBase, gPadMcq.sqdBase + 0x80U + i * kPadMcqOprStride, __ATOMIC_RELEASE);
    hwq.cqisBase = gPadMcq.sqdBase + 0xc0U + i * kPadMcqOprStride;
    const uint32_t sqOff = i * (kPadMcqDepth * 32U);
    const uint32_t cqOff = 4096U + i * (kPadMcqDepth * 32U);
    hwq.sqe = reinterpret_cast<uint32_t *> (gPadMcq.ringVirt + sqOff);
    hwq.cqe = reinterpret_cast<PadMcqCqe *> (gPadMcq.ringVirt + cqOff);
    hwq.sqPhys = gPadMcq.ringPhys + sqOff;
    hwq.cqPhys = gPadMcq.ringPhys + cqOff;
    hwq.sqTail = 0;
    hwq.cqHead = 0;
    hwq.sqLock = IOSimpleLockAlloc ();
    hwq.cqLock = IOSimpleLockAlloc ();
    if (!hwq.sqLock || !hwq.cqLock) {
      padMcqReleaseResourcesLocked ();
      padMcqSetStatus ("lock-alloc-fail");
      return;
    }
  }

  // Drain all legacy SDB commands while holding gSlotLock so no new slots can be taken during transition.
  IOLockLock (gSlotLock);
  bool drained = false;
  for (unsigned wait = 0; wait < 2000; ++wait) {
    if (gSlotsBusy == 0U && read32 (gHost.hc, 0x58) == 0U) {
      drained = true;
      break;
    }
    IOLockUnlock (gSlotLock);
    IODelay (250);
    IOLockLock (gSlotLock);
  }
  if (!drained) {
    IOLockUnlock (gSlotLock);
    padMcqReleaseResourcesLocked ();
    padMcqSetStatus ("sdb-drain-timeout");
    return;
  }

  // Stop legacy SDB request list & mask legacy UTRCE.
  hostWrite (0x24, 0);
  hostWrite (0x60, 0);
  if (!hostWaitRegister (0x60, 1, 0)) {
    if (padMcqRestartLegacyLocked ()) {
      hostWrite (0x24, 1);
      padMcqSetStatus ("utrl-stop-timeout");
    }
    padMcqReleaseResourcesLocked ();
    IOLockUnlock (gSlotLock);
    return;
  }

  // Follow Linux ufshcd.c exact first-enable order:
  const uint32_t memCfgBefore = read32 (gHost.hc, 0x300);
  padMcqProgram ();

  // Route the NOP interrupt to MCQ without exposing unverified rings to reset or polling.
  __atomic_store_n (&gPadMcq.mode, kPadMcqTesting, __ATOMIC_RELEASE);
  hostWrite (0x20, 0xffffffffU);
  hostWrite (0x24, 1U << 20);

  // 5. Immediate NOP OUT live self-test on SQ0 -> CQ0 while gSlotLock is still held!
  const UfsSlot slot0 = ufsSlot (0);
  bzero (slot0.ucd, kPrdtOffset + 16);
  slot0.ucd[0] = 0x00; // NOP OUT
  slot0.ucd[3] = 0x7a; // test tag
  cacheCivac (slot0.ucd, kPrdtOffset + 16);
  uint32_t w[8] = {};
  w[0] = 0x10000000U | (1U << 24);
  w[2] = 0x0fU;
  w[4] = static_cast<uint32_t> (slot0.ucdPhys);
  w[5] = static_cast<uint32_t> (slot0.ucdPhys >> 32);
  w[6] = (512U >> 2) | ((kRspOffset >> 2) << 16);
  w[7] = ((kPrdtOffset >> 2) << 16);

  padMcqSubmit (0, w);

  bool nopOk = false;
  for (unsigned poll = 0; poll < 50000; ++poll) {
    if (!padMcqSlotBusy (0)) {
      nopOk = true;
      break;
    }
    if ((poll & 0x3f) == 0x3f) (void) padMcqDrainCq (gPadMcq.q[0], false);
    IODelay (2);
  }
  uint32_t ocs = padMcqSlotOcs (0);
  uint32_t rspWord = 0;
  if (nopOk) {
    cacheInvalidate (slot0.ucd, kPrdtOffset);
    const uint8_t *rsp = slot0.ucd + kRspOffset;
    rspWord = loadBe32 (rsp);
    nopOk = (ocs == 0U && rsp[0] == 0x20 && rsp[3] == 0x7a && rsp[6] == 0 && rsp[7] == 0);
  }
  __atomic_store_n (&gPadMcq.nopOcs, ocs, __ATOMIC_RELEASE);
  __atomic_store_n (&gPadMcq.nopResp, rspWord, __ATOMIC_RELEASE);

  if (!nopOk) {
    // A masked interrupt can already be running. Close both gates before
    // waiting for the last register access, then keep them closed through unmap.
    __atomic_store_n (&gPadGateClosed, true, __ATOMIC_SEQ_CST);
    __atomic_store_n (&gPadGateIrqOff, true, __ATOMIC_SEQ_CST);
    (void) armcpu_spi_mask (kUfsIrq, true);
    hostWrite (0x24, 0);
    while (__atomic_load_n (&gPadGateUse[kPadGateIrq].count, __ATOMIC_SEQ_CST) ||
           __atomic_load_n (&gPadGateUse[kPadGateShared].count, __ATOMIC_SEQ_CST)) padMcqInitBackoff ();

    __atomic_store_n (&gPadMcq.mode, kPadMcqLegacy, __ATOMIC_RELEASE);
    __atomic_store_n (&gPadMcq.activeMask, 0U, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < kPadMcqQueues; ++i) {
      write32 (gPadMcq.q[i].cfgBase, 0x00, 0);
      write32 (gPadMcq.q[i].cfgBase, 0x20, 0);
      write32 (gPadMcq.q[i].cqisBase, 0x04, 0);
    }
    hostWrite (0x300, memCfgBefore & ~1U);
    hostWrite (0x20, 0xffffffffU);
    const bool sdbReady = padMcqRestartLegacyLocked ();
    // Retain the DMA allocation if neither SDB takeover nor controller stop is confirmed.
    if (sdbReady || hostWaitRegister (0x34, 1, 0)) padMcqReleaseResourcesLocked ();
    if (sdbReady) {
      __atomic_store_n (&gPadGateIrqOff, false, __ATOMIC_SEQ_CST);
      if (armcpu_spi_mask (kUfsIrq, false) == kIOReturnSuccess) {
        hostWrite (0x24, 1);
        padMcqSetStatus ("nop-selftest-fail");
      } else {
        __atomic_store_n (&gPadGateIrqOff, true, __ATOMIC_SEQ_CST);
        gHost.poisoned = true;
        gHost.ready = false;
        padMcqSetStatus ("irq-restore-fail");
      }
    }
    __atomic_store_n (&gPadGateClosed, false, __ATOMIC_SEQ_CST);
    thread_wakeup ((event_t) (uintptr_t) &gPadGateClosed);
    IOLockUnlock (gSlotLock);
    IOLog ("OPD2404 UFS MCQ: NOP selftest failed ocs=%x rsp=%08x, %s\n",
           ocs, rspWord, gHost.poisoned ? "storage stopped" : "rolled back to SDB");
    return;
  }

  padMcqSetStatus ("active");
  __atomic_store_n (&gPadMcq.mode, kPadMcqOnline, __ATOMIC_RELEASE);
  IOLockUnlock (gSlotLock);
  IOLog ("OPD2404 UFS MCQ: active queues=%u depth=%u mcfg=%08x nop=%08x\n",
         kPadMcqQueues, kPadMcqDepth, read32 (gHost.hc, 0x300), rspWord);
}

static void padUfsMcqInit (void)
{
  padMcqInitLockAcquire ();
  padUfsMcqInitLocked ();
  padMcqInitLockRelease ();
}

extern "C" int opd2404_ufs_mcq_trigger (int mode)
{
  if (mode == 1) {
    padMcqInitLockAcquire ();
    if (padMcqActive ()) {
      padMcqInitLockRelease ();
      return 0;
    }
    gPadMcq.probed = false;
    padUfsMcqInitLocked ();
    const bool active = padMcqActive ();
    padMcqInitLockRelease ();
    return active ? 0 : -5;
  }
  return 0;
}

extern "C" unsigned opd2404_ufs_mcq_report (char *out, size_t size)
{
  if (!out || !size) return 0;
  out[0] = '\0';
  PadUfsRegsGate gate (kPadGateShared);
  if (!gate.open) return 0;
  const bool active = padMcqActive ();
  const char *status = __atomic_load_n (&gPadMcq.statusStr, __ATOMIC_ACQUIRE);
  const uint32_t mcfg = gHost.hc ? read32 (gHost.hc, 0x300) : 0;
  const uint32_t mcqCfg = gHost.hc ? read32 (gHost.hc, 0x380) : 0;
  const uint32_t ie = gHost.hc ? read32 (gHost.hc, 0x24) : 0;
  int n = snprintf (out, size,
                    "OPD2404 UFS MCQ: active=%u status=%s queues=%u depth=%u coh=%u "
                    "mcfg=%08x mcqcfg=%08x ie=%08x nop=(ocs=%x,rsp=%08x) "
                    "irqs=%llu polls=%llu unk=%llu",
                    active ? 1U : 0U,
                    status ? status : "none",
                    kPadMcqQueues, kPadMcqDepth, __atomic_load_n (&gPadMcq.coherentRings, __ATOMIC_ACQUIRE) ? 1U : 0U,
                    mcfg, mcqCfg, ie, __atomic_load_n (&gPadMcq.nopOcs, __ATOMIC_ACQUIRE),
                    __atomic_load_n (&gPadMcq.nopResp, __ATOMIC_ACQUIRE),
                    static_cast<unsigned long long> (__atomic_load_n (&gPadMcq.totalIrqs, __ATOMIC_RELAXED)),
                    static_cast<unsigned long long> (__atomic_load_n (&gPadMcq.totalPolls, __ATOMIC_RELAXED)),
                    static_cast<unsigned long long> (__atomic_load_n (&gPadMcq.unknownCqe, __ATOMIC_RELAXED)));
  if (n <= 0) {
    out[0] = '\0';
    return 0;
  }
  if (static_cast<size_t> (n) >= size) n = static_cast<int> (size - 1);
  for (unsigned i = 0; i < kPadMcqQueues && static_cast<size_t> (n) < size - 1; ++i) {
    const PadMcqHwQueue &hwq = gPadMcq.q[i];
    const uintptr_t sqdBase = active ? __atomic_load_n (&hwq.sqdBase, __ATOMIC_ACQUIRE) : 0;
    const uintptr_t cqdBase = active ? __atomic_load_n (&hwq.cqdBase, __ATOMIC_ACQUIRE) : 0;
    const uint32_t sqhp = sqdBase ? read32 (sqdBase, 0x00) : 0;
    const uint32_t sqtp = sqdBase ? read32 (sqdBase, 0x04) : 0;
    const uint32_t cqhp = cqdBase ? read32 (cqdBase, 0x00) : 0;
    const uint32_t cqtp = cqdBase ? read32 (cqdBase, 0x04) : 0;
    const int w = snprintf (out + n, size - static_cast<size_t> (n),
                            "\n  q%u: sub=%llu cmp=%llu irq=%llu sq=%u/%u cq=%u/%u",
                            i,
                            static_cast<unsigned long long> (__atomic_load_n (&hwq.submits, __ATOMIC_RELAXED)),
                            static_cast<unsigned long long> (__atomic_load_n (&hwq.completes, __ATOMIC_RELAXED)),
                            static_cast<unsigned long long> (__atomic_load_n (&hwq.irqs, __ATOMIC_RELAXED)),
                            sqhp >> 5, sqtp >> 5, cqhp >> 5, cqtp >> 5);
    if (w > 0) {
      const size_t avail = size - 1 - static_cast<size_t> (n);
      n += static_cast<int> (static_cast<size_t> (w) < avail ? static_cast<size_t> (w) : avail);
    }
  }
  if (static_cast<size_t> (n) < size - 1) {
    out[n++] = '\n';
  }
  out[n] = '\0';
  return static_cast<unsigned> (n);
}
