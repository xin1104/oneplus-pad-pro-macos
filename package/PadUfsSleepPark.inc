// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included in NativeUfs.cpp. No runtime AHIT (qcom,broken-ahit-wa).
#include "PadUfsSleepPark.h"

static PadParkState gPadPark = {};
static unsigned gPadUfsHold, gPadUfsUsers;
static bool gPadParkReady;
static OSSharedPtr<IOMemoryMap> gParkGccMap;
static uintptr_t gParkGcc;
static uint32_t gParkS2cr, gParkSlot, gParkIe;
static bool gParkMasked;
static constexpr uint32_t kParkCbcr[] = {0x68, 0x74, 0x18, 0x24}; // UniPro, ICE, AXI, AHB
static uint32_t gParkVotes[4];

struct PadUfsUse {
  bool admitted;
  PadUfsUse () {
    __atomic_add_fetch (&gPadUfsUsers, 1U, __ATOMIC_SEQ_CST);
    admitted = !__atomic_load_n (&gPadUfsHold, __ATOMIC_SEQ_CST);
  }
  ~PadUfsUse () { __atomic_sub_fetch (&gPadUfsUsers, 1U, __ATOMIC_SEQ_CST); }
};

static void padUfsParkInit ()
{
  // Reuse the native driver's Apps SMMU @ 0x15000000 mapping, not a second CB.
  if (!gHost.smmu || !gHost.cb) return;
  gParkGcc = mapPhys (GCC_BASE + 0x77000ULL, 0x1000, gParkGccMap);
  if (!gParkGcc) return;
  const unsigned n = read32 (gHost.smmu, 0x20) & 255U;
  for (unsigned i = 0; i < n && i < 128; ++i) {
    if (read32 (gHost.smmu, 0x800 + 4*i) != 0x80000060U) continue;
    gParkSlot = i;
    gParkS2cr = read32 (gHost.smmu, 0xc00 + 4*i);
    const uint32_t id1 = read32 (gHost.smmu, 0x24);
    const unsigned pages = 1U << (((id1 >> 28) & 7U) + 1U);
    const unsigned bank = gParkS2cr & 255U;
    if ((gParkS2cr & 0x30000U) || (id1 >> 31) || bank >= (id1 & 255U) ||
        gHost.cb != gHost.smmu + (pages + bank) * 4096U ||
        !padUfsIdentityContext (read32 (gHost.smmu, 0x1000 + 4*bank),
                                read32 (gHost.smmu, 0x1800 + 4*bank), read32 (gHost.cb, 0))) return;
    __atomic_store_n (&gPadParkReady, true, __ATOMIC_RELEASE);
    return;
  }
}

extern "C" bool opd2404_ufs_sleep_ready ()
{
  return __atomic_load_n (&gPadParkReady, __ATOMIC_ACQUIRE) && gHost.ready && !gHost.poisoned;
}

static bool padParkRestoreRoute ()
{
  const uintptr_t base = gHost.smmu;
  const unsigned off = 0xc00 + 4*gParkSlot;
  const bool match = read32 (base, 0x800 + 4*gParkSlot) == 0x80000060U;
  const uint32_t prior = read32 (base, off);
  if (match && prior != gParkS2cr) {
    write32 (base, off, gParkS2cr);
    __asm__ volatile ("dsb sy" ::: "memory");
  }
  const uint32_t got = read32 (base, off);
  const unsigned bank = gParkS2cr & 255U;
  const bool identity = match &&
    padUfsIdentityContext (read32 (base, 0x1000 + 4*bank),
                           read32 (base, 0x1800 + 4*bank), read32 (gHost.cb, 0));
  const PadRouteState route = padParkRoute (match, identity, gParkS2cr, prior, got);
  if (route != PadRouteCoherent) {
    __atomic_store_n (&opd2404_ufs_coherent_enable, 0, __ATOMIC_RELEASE);
    gPadMcq.coherentRings = false;
    if (padMcqActive ()) {
      for (auto &q : gPadMcq.q) {
        cacheCivac (q.sqe, kPadMcqDepth * 32U);
        cacheCivac (q.cqe, kPadMcqDepth * 32U);
      }
    }
  }
  return route != PadRouteUnsafe;
}

static bool padParkClock (bool on)
{
  for (unsigned i = 0; i < 4; ++i) {
    unsigned j = on ? 3-i : i;
    unsigned off = kParkCbcr[j];
    uint32_t cur = read32 (gParkGcc, off);
    if (!on) gParkVotes[j] = cur & 3U;
    write32 (gParkGcc, off, (cur & ~3U) | (on ? gParkVotes[j] : 0U));
    __asm__ volatile ("dsb sy" ::: "memory");
  }
  for (unsigned i = 0; i < 4; ++i) {
    unsigned tries = 500;
    while (tries--) {
      const uint32_t v = read32 (gParkGcc, kParkCbcr[i]);
      if ((v & 3U) == (on ? gParkVotes[i] : 0U) &&
          // HW_CTL can report CLK_OFF until the next bus access.
          (!on || (v & 2U) || !(v & 1U) || !(v & (1U<<31)))) break;
      if (!tries) return false;
      IODelay (2);
    }
  }
  return true;
}

static bool padSleepUic (uint32_t op)
{
  const uint32_t done = (1U << 10) | (op == 0x17 ? 1U << 6 : op == 0x18 ? 1U << 5 : 0);
  if (!hostWaitRegister (0x30, 8, 8)) return false;
  hostWrite (0x20, done);
  hostWrite (0x94, 0); hostWrite (0x98, 0); hostWrite (0x9c, 0);
  hostWrite (0x90, op);
  for (unsigned i = 0; i < 50000; ++i) {
    if ((read32 (gHost.hc, 0x20) & done) == done) {
      hostWrite (0x20, done);
      uint32_t hcs = read32 (gHost.hc, 0x30);
      return !(read32 (gHost.hc, 0x98) & 255U) &&
             (op == 0x16 ? (hcs & 1U) != 0 : ((hcs >> 8) & 7U) == 1U);
    }
    IODelay (5);
  }
  return false;
}

// All other CPUs and the UFS IRQ are parked. Use the drained slot 0 directly.
// No IOLock, thread sleeps or interrupt-dependent hostSlotTake in this path.
static bool padParkCommand (bool sync)
{
  const UfsSlot slot = ufsSlot (0);
  if (!hostClearUcd (slot)) return false;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  slot.ucd[3] = tag;
  if (sync) {
    slot.ucd[0] = 1;
    slot.ucd[16] = 0x35; // SYNCHRONIZE CACHE (10), LUN 0
  }
  uint32_t ocs = 15;
  uint64_t deadline = 0;
  if (hostIssue (slot, 0, 0, sync ? 3000000U : 200000U, &deadline, &ocs) != kIOReturnSuccess)
    return false;
  // The common wait path may WFE. Poll both transports to completion or
  // expiry first, since no completion IRQ is routed during the handoff.
  while (mach_absolute_time () < deadline) {
    if (padMcqActive ()) {
      (void)padMcqDrainCq (gPadMcq.q[0], false);
      if (!padMcqSlotBusy (0)) break;
    } else if (!(read32 (gHost.hc, 0x58) & slot.bit)) break;
    IODelay (2);
  }
  if (hostAwait (slot, 0, deadline, &ocs) != kIOReturnSuccess || ocs ||
      hostResponseHeader (slot, sync ? 0x21 : 0x20, 0, tag) != kIOReturnSuccess) return false;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  return !rsp[6] && !rsp[7] && !rsp[10] && !rsp[11];
}

static bool padParkAction (void *, PadParkStep step)
{
  switch (step) {
    case PadHold:
      return opd2404_ufs_sleep_ready () && !gHostPanic &&
             !__atomic_exchange_n (&gPadUfsHold, 1U, __ATOMIC_SEQ_CST);
    case PadDrain:
      for (unsigned i = 0; i < 20000; ++i) {
        if (!__atomic_load_n (&gPadUfsUsers, __ATOMIC_SEQ_CST) &&
            !__atomic_load_n (&gSlotsBusy, __ATOMIC_ACQUIRE) &&
            !read32 (gHost.hc, 0x58) && padMcqSleepIdle () &&
            !__atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE)) {
          gParkIe = read32 (gHost.hc, 0x24);
          hostWrite (0x24, 0);
          gParkMasked = true;
          return read32 (gHost.hc, 0x24) == 0;
        }
        IODelay (5);
      }
      return false;
    case PadSync10: return padParkCommand (true);
    case PadEnter: return padSleepUic (0x17); // DME_HIBERNATE_ENTER
    case PadGate: return padParkClock (false);
    case PadUngate: return padParkClock (true);
    case PadRoute: return padParkRestoreRoute ();
    case PadKeys:
      if (gPadIce.ready) {
        for (unsigned i = 0; i < gPadIce.numKeyslots; ++i) {
          auto &e = gPadIce.slots[i];
          if (e.valid && padUfsIceProgramSlotLocked (i, e.keyRaw, e.keyLen, e.cipher, e.dusize512))
            return false;
        }
      }
      return true;
    case PadExit: return padSleepUic (0x18); // DME_HIBERNATE_EXIT
    case PadNop: return padParkCommand (false);
    case PadRestart:
      // DME_LINK_STARTUP. Never recycle a descriptor still owned by the controller.
      if (read32 (gHost.hc, 0x58) || !padMcqSleepIdle () ||
          !padSleepUic (0x16) || read32 (gHost.hc, 0x58) || !padMcqSleepIdle () ||
          (read32 (gHost.hc, 0x20) & kUfsFatalStatus)) return false;
      // No in-flight transfer may be discarded or its DMA buffer reused.
      // The sole exception is a positively completed late NOP.
      if (gHost.poisoned) {
        const UfsSlot slot = ufsSlot (0);
        cacheInvalidate (slot.ucd, kPrdtOffset);
        const uint8_t *rsp = slot.ucd + kRspOffset;
        if (rsp[0] != 0x20 || rsp[3] != slot.entry || rsp[6] || rsp[7]) return false;
        __atomic_and_fetch (&gOutstanding, ~slot.bit, __ATOMIC_RELEASE);
        gHost.poisoned = false;
        gHost.ready = true;
      }
      return true;
    case PadThaw:
      if (!gHost.ready || gHost.poisoned) return false;
      if (gParkMasked) {
        hostWrite (0x24, gParkIe);
        if (read32 (gHost.hc, 0x24) != gParkIe) return false;
      }
      gParkMasked = false;
      __atomic_store_n (&gPadUfsHold, 0U, __ATOMIC_RELEASE);
      return true;
    case PadQuarantine:
      gHost.ready = false;
      gHost.poisoned = true;
      __atomic_store_n (&gPadParkReady, false, __ATOMIC_RELEASE);
      return true;
  }
  return false;
}

extern "C" bool opd2404_ufs_sleep_park () {
  return padUfsPark (&gPadPark, padParkAction, nullptr);
}
extern "C" bool opd2404_ufs_sleep_unpark () {
  return padUfsUnpark (&gPadPark, padParkAction, nullptr);
}

// M1/M2/M3 S2idle keeps the controller, ICE, clocks and mappings powered.
// The final owner may hold/drain/sync, but must never send Hibern8 or gate clocks.
extern "C" bool opd2404_m1_ufs(bool hold) {
  if (hold) {
    if (__atomic_load_n(&gPadUfsHold, __ATOMIC_ACQUIRE) != 0U) return false;
    if (!padParkAction (nullptr, PadHold)) return false;
    if (padParkAction (nullptr, PadDrain)) {
      if (padParkAction (nullptr, PadSync10)) return true;
      // An unconfirmed direct command may still own slot zero. Never
      // allow a writer to reuse its descriptor after an ambiguous timeout.
      (void)padParkAction (nullptr, PadQuarantine);
      return false;
    }
  } else if (__atomic_load_n(&gPadUfsHold, __ATOMIC_ACQUIRE) == 0U) {
    return false;
  }
  if (!padParkAction (nullptr, PadThaw)) {
    (void)padParkAction (nullptr, PadQuarantine);
    return false;
  }
  return !hold;
}
