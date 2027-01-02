// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 / SM8650 CPU hardware deep idle:
//   Stage A: Per-core PSCI CPU_SUSPEND C4 rail-pc (0x40000004) + CNTBase0 virtual
//            timer broadcast (frame@17421000 SPI 6 = GIC INTID 38).
//   Stage B: PSCI 1.1 OS-Initiated (OSI) mode (PSCI_SET_SUSPEND_MODE 0x8400000f = 1)
//            + 8-core DSU cluster-pd collapse:
//              - cluster-d4 (l3-off):   0x41000044, min=9144us,  exit=2350us
//              - cluster-e3 (llcc-off): 0x4100c344, min=10150us, exit=4400us
//            + qcom,rpmh-stats-v4 (sram@c3f0000) AOSD/CXSD telemetry.

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include <pexpert/pexpert.h>
#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
#include <machine/machine_routines.h>
#endif
#include <stdint.h>
#include "PadCpuIdlePolicy.h"

extern "C" volatile uint32_t armcpu_cpu_init_completed __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" void armcpu_idle_restore_gic(uint32_t core) __attribute__((weak_import));
extern "C" void armcpu_wake_core_ipi(uint32_t core) __attribute__((weak_import));
extern "C" boolean_t (*arm64_platform_idle_hook)(int cpu_num, uint64_t delta_ns) __attribute__((weak_import));
extern "C" void (*arm64_platform_idle_resume_hook)(int cpu_num, boolean_t from_reset) __attribute__((weak_import));
extern "C" uint64_t opd2404_cpu_prepare_deep_idle(void) __attribute__((weak_import));
extern "C" volatile int opd2404_lpm_mode __attribute__((weak_import));
extern "C" volatile int opd2404_perf_profile __attribute__((weak_import));

static inline bool cpuIdleEcoOrLpmActive(void)
{
    const bool lpm = (&opd2404_lpm_mode != nullptr) &&
                     __atomic_load_n(&opd2404_lpm_mode, __ATOMIC_RELAXED) != 0;
    const bool eco = (&opd2404_perf_profile != nullptr) &&
                     __atomic_load_n(&opd2404_perf_profile, __ATOMIC_RELAXED) == 0;
    return lpm || eco;
}

namespace {

constexpr uint64_t kCntCtlPhys = 0x17420000ULL;
constexpr uint64_t kCntBase0Phys = 0x17421000ULL;
constexpr uint64_t kRpmhSramPhys = 0x0c3f0000ULL;
constexpr uint32_t kBcastPhysSpi = 32U + 8U; // SPI 8 = GIC INTID 40
constexpr uint32_t kBcastVirtSpi = 32U + 6U; // SPI 6 = GIC INTID 38

constexpr uint64_t kPsciCpuSuspend64    = 0xc4000001ULL;
constexpr uint64_t kPsciSetSuspendMode  = 0x8400000fULL;
constexpr uint64_t kPsciStateRailPc     = 0x40000004ULL; // core rail-pc (C4)
constexpr uint64_t kPsciStateClusterD4  = 0x41000044ULL; // cluster l3-off (D4)
constexpr uint64_t kPsciStateClusterE3  = 0x4100c344ULL; // cluster llcc-off (E3)

constexpr uint64_t kClusterD4MinNs = 9144000ULL;
constexpr uint64_t kClusterE3MinNs = 10150000ULL;
constexpr int32_t  kPsciDenied     = -3;

enum IdleWakeMode : uint32_t {
    kModeNone = 0,
    kModeBcastCntp = 1,   // CNTBase0 physical timer (SPI 40)
    kModeBcastCntv = 2,   // CNTBase0 virtual timer (SPI 38)
    kModeAlwaysOn  = 3,   // Per-core architectural CNTV_CVAL_EL0 (`always-on` in FDT)
};

// Exact FDT min-residency-us & exit-latency-us per logical CPU (0..7)
constexpr uint64_t kMinResidencyNs[8] = {
    6700000ULL, 6700000ULL,
    7951000ULL, 7951000ULL, 7951000ULL,
    7951000ULL, 7951000ULL,
    7480000ULL,
};
constexpr uint64_t kExitLeadNs[8] = {
    750000ULL, 750000ULL,
    1050000ULL, 1050000ULL, 1050000ULL,
    1050000ULL, 1050000ULL,
    1350000ULL,
};

// Keep CPU 0 waking within 4s so the 12s cpu0Stuck watchdog guard never triggers.
constexpr uint64_t kCpu0MaxSleepNs = 4000000000ULL;

OSSharedPtr<IOMemoryMap> gCntCtlMap;
OSSharedPtr<IOMemoryMap> gCntBaseMap;
OSSharedPtr<IOMemoryMap> gRpmhSramMap;

uintptr_t gCntCtl = 0;
uintptr_t gCntBase = 0;
uintptr_t gRpmhSram = 0;

uint64_t gCntFreq = 0;
uint64_t gMinResTicks[8] = {};
uint64_t gActiveBurstTicks = 0;
uint64_t gInputHoldTicks = 0;
uint64_t gWfiNudgeTicks = 0;
volatile uint64_t gLastInputCnt = 0;
volatile uint64_t gInputWfiSkips = 0;
uint64_t gClusterD4MinTicks = 0;
uint64_t gClusterE3MinTicks = 0;
uint64_t gResetEntryPa = 0;
uint32_t gCntAcr0Before = 0;
uint32_t gSpi40Rb = 0;
uint32_t gSpi38Rb = 0;
uint32_t gProbePctl = 0;
uint32_t gProbePtval = 0;
uint32_t gProbeVctl = 0;
uint32_t gProbeVtval = 0;
uint32_t gProbePTestIrqs = 0;
uint32_t gProbeVTestIrqs = 0;

volatile uint32_t gStartOnce = 0;
volatile uint32_t gStage = 0;
volatile uint32_t gMode = kModeNone;
volatile uint32_t gEnabled = 0;
volatile uint32_t gSleepPaused = 0;
// A conservative WFI-only ceiling while any latency-sensitive client is live.
uint32_t gLatencyHolds;
volatile uint32_t gCoreMask = 0xFFU;
volatile uint32_t gOsiActive = 0;
volatile int32_t  gOsiRc = -999;
// bit 0 = cluster-d4 (CLUSTER_PWR_DN / l3-off, safe during awake OSI idle)
// bit 1 = cluster-e3 (APSS_OFF / llcc-off, reserved for coordinated IOCPUSleepKernel S2idle)
volatile uint32_t gClusterFlags = 1U;
volatile uint32_t gSelfTestActive = 0;
volatile uint32_t gSelfTestIrqs = 0;
volatile uint32_t gRescueIpis = 0;
const char *volatile gStatus = "init";

// Raw spinlock protected by masking local IRQs (DAIFSet) on acquire.
volatile uint32_t gBcastLock = 0;

inline boolean_t bcastLock()
{
#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
    const boolean_t prev = ml_set_interrupts_enabled(FALSE);
#else
    const boolean_t prev = FALSE;
#endif
    while (__atomic_exchange_n(&gBcastLock, 1U, __ATOMIC_ACQUIRE) != 0U) {
        while (__atomic_load_n(&gBcastLock, __ATOMIC_RELAXED) != 0U) {
            __asm__ volatile("yield" ::: "memory");
        }
    }
    return prev;
}

inline void bcastUnlock(boolean_t prev)
{
    __atomic_store_n(&gBcastLock, 0U, __ATOMIC_RELEASE);
#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
    ml_set_interrupts_enabled(prev);
#else
    (void)prev;
#endif
}

inline uint32_t mmioRd32(uintptr_t base, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

inline void mmioWr32(uintptr_t base, uint32_t off, uint32_t val)
{
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
}

inline uint64_t readArchCnt()
{
    uint64_t v = 0;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}

inline uint64_t nsToTicks(uint64_t ns, uint64_t freq)
{
    // Both counter frequency sources fit in 32 bits, so the fractional product fits in 64.
    constexpr uint64_t nsPerSec = 1000000000ULL;
    return (ns / nsPerSec) * freq + ((ns % nsPerSec) * freq) / nsPerSec;
}

inline uint64_t readMmioCnt(bool virt)
{
    const uint32_t loOff = virt ? 0x08U : 0x00U;
    const uint32_t hiOff = virt ? 0x0cU : 0x04U;
    uint32_t hi1, lo, hi2;
    do {
        hi1 = mmioRd32(gCntBase, hiOff);
        lo = mmioRd32(gCntBase, loOff);
        hi2 = mmioRd32(gCntBase, hiOff);
    } while (hi1 != hi2);
    return (static_cast<uint64_t>(hi1) << 32) | lo;
}

inline void writeMmioCval(bool virt, uint64_t cval)
{
    const uint32_t off = virt ? 0x30U : 0x20U;
    mmioWr32(gCntBase, off, static_cast<uint32_t>(cval & 0xffffffffULL));
    mmioWr32(gCntBase, off + 4U, static_cast<uint32_t>(cval >> 32));
}

inline uint64_t readMmioCval(bool virt)
{
    const uint32_t off = virt ? 0x30U : 0x20U;
    const uint32_t lo = mmioRd32(gCntBase, off);
    const uint32_t hi = mmioRd32(gCntBase, off + 4U);
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

inline void writeMmioCtl(bool virt, uint32_t ctl)
{
    mmioWr32(gCntBase, virt ? 0x3cU : 0x2cU, ctl);
    __asm__ volatile("dsb sy" ::: "memory");
}

inline int64_t psciSmc4(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
    register uint64_t x0 __asm__("x0") = fn;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    __asm__ volatile(
        "dsb sy\n\tsmc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        :
        : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
    return static_cast<int64_t>(x0);
}

uint64_t gDeadline[8] = {};
uint64_t gEnterCnt[8] = {};
volatile uint32_t gInC4Mask = 0;
uint64_t gBcastArmedCval = 0;
bool gBcastEnabled = false;

// Cluster-level (all-8-cores) OSI state tracking (protected by gBcastLock)
uint32_t gClusterActiveState = 0; // 0=none, 1=d4, 2=e3
uint64_t gClusterEnterCnt = 0;

// Per-CPU cache-line-aligned TEO/menu actual-residency predictor & telemetry (lock-free).
// Isolating per-core counters in dedicated 128B-aligned slots eliminates 8-core cache-line
// false sharing across 7M+ short WFI skips and C4 transitions.
struct alignas(128) CpuIdlePred {
    uint64_t enterCnt;
    uint64_t lastWakeCnt;
    uint64_t emaTicks;
    uint32_t shortStreak;
    volatile uint32_t inWfi;
    uint64_t c4Attempts;
    uint64_t c4Cold;
    uint64_t c4Warm;
    uint64_t c4Err;
    uint64_t c4ResTicks;
    uint64_t c4ShortSkip;
    uint64_t c4PredSkip;
    int32_t  c4LastRc;
};
CpuIdlePred gIdlePred[8] = {};

inline void recordIdleOutcome(uint32_t ucpu, uint64_t nowCnt)
{
    CpuIdlePred &p = gIdlePred[ucpu];
    const uint64_t enter = p.enterCnt;
    p.enterCnt = 0ULL;
    p.lastWakeCnt = nowCnt;
    if (enter == 0ULL || nowCnt < enter) {
        return;
    }
    const uint64_t actual = nowCnt - enter;
    const uint64_t minT = gMinResTicks[ucpu];
    if (minT == 0ULL) {
        return;
    }
    if (actual < minT) {
        if (p.shortStreak < 8U) {
            ++p.shortStreak;
        }
        p.emaTicks = (p.emaTicks * 3ULL + actual) >> 2;
    } else {
        p.shortStreak = 0U;
        const uint64_t cap = minT * 2ULL;
        const uint64_t clamped = (actual > cap) ? cap : actual;
        uint64_t nextEma = (p.emaTicks * 3ULL + clamped) >> 2;
        if (nextEma < minT) {
            nextEma = minT;
        }
        p.emaTicks = nextEma;
    }
}
volatile uint64_t gBcastIrqs = 0;
volatile uint64_t gBcastIpis = 0;
volatile uint64_t gStartCnt = 0;

volatile uint64_t gClusterD4Att = 0;
volatile uint64_t gClusterD4Cold = 0;
volatile uint64_t gClusterD4Warm = 0;
volatile uint64_t gClusterD4ResTicks = 0;
volatile uint64_t gClusterE3Att = 0;
volatile uint64_t gClusterE3Cold = 0;
volatile uint64_t gClusterE3Warm = 0;
volatile uint64_t gClusterE3ResTicks = 0;
volatile uint64_t gClusterDenied = 0;
volatile uint64_t gClusterErr = 0;
volatile int32_t  gClusterLastRc = 0;
volatile uint64_t gAll8IdleHits = 0;
volatile uint64_t gAll8ShortSkips = 0;

uint64_t earliestDeadlineLocked()
{
    uint64_t earliest = UINT64_MAX;
    for (unsigned c = 0; c < 8; ++c) {
        const uint64_t dl = gDeadline[c];
        if (dl != 0 && dl < earliest) {
            earliest = dl;
        }
    }
    return earliest;
}

void reprogramBroadcastLocked(uint64_t nowCnt, bool virt, bool forceWrite = false)
{
    uint64_t earliest = earliestDeadlineLocked();
    if (earliest == UINT64_MAX) {
        if (gBcastEnabled || forceWrite) {
            gBcastEnabled = false;
            gBcastArmedCval = 0;
            writeMmioCtl(virt, 2U);
        }
        return;
    }
    if (forceWrite && earliest <= nowCnt) {
        earliest = nowCnt + 192ULL;
    }
    if (!gBcastEnabled || forceWrite || earliest != gBcastArmedCval) {
        gBcastArmedCval = earliest;
        gBcastEnabled = true;
        writeMmioCval(virt, earliest);
        writeMmioCtl(virt, 1U);
    }
}

void broadcastIrq(void *ctx)
{
    const bool virt = (ctx != nullptr);
    if (__atomic_load_n(&gSelfTestActive, __ATOMIC_ACQUIRE) != 0U) {
        writeMmioCtl(virt, 2U);
        __atomic_fetch_add(&gSelfTestIrqs, 1U, __ATOMIC_RELEASE);
        return;
    }
    if (!gCntBase || !gCntFreq) {
        return;
    }
    const uint64_t nowCnt = readMmioCnt(virt);
    const uint64_t horizon = nowCnt + (gCntFreq / 20000ULL);
    uint32_t wakeMask = 0;

    const boolean_t irqPrev = bcastLock();
    for (unsigned c = 0; c < 8; ++c) {
        if (gDeadline[c] != 0 && gDeadline[c] <= horizon) {
            wakeMask |= (1U << c);
            gDeadline[c] = 0;
        }
    }
    reprogramBroadcastLocked(nowCnt, virt, true);
    bcastUnlock(irqPrev);

    __atomic_fetch_add(&gBcastIrqs, 1ULL, __ATOMIC_RELAXED);

    if (wakeMask && &armcpu_wake_core_ipi) {
        for (unsigned c = 0; c < 8; ++c) {
            if (wakeMask & (1U << c)) {
                armcpu_wake_core_ipi(c);
                __atomic_fetch_add(&gBcastIpis, 1ULL, __ATOMIC_RELAXED);
            }
        }
    }
}

boolean_t idleEnterHook(int cpu, uint64_t deltaNs)
{
    if (cpu < 0 || cpu >= 8) {
        return FALSE;
    }
    if (__atomic_load_n(&gLatencyHolds, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&gEnabled, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gSleepPaused, __ATOMIC_ACQUIRE) != 0U) {
        return FALSE;
    }
    const uint32_t ucpu = static_cast<uint32_t>(cpu);
    if ((__atomic_load_n(&gCoreMask, __ATOMIC_ACQUIRE) & (1U << ucpu)) == 0U) {
        return FALSE;
    }
    CpuIdlePred &pred = gIdlePred[ucpu];
    if (deltaNs < kMinResidencyNs[ucpu]) {
        // Known timer-bounded short idle: stay in WFI without pipeline-flushing
        // readArchCnt() (isb+cntvct), redundant STLR, or predictor poisoning.
        pred.enterCnt = 0ULL;
        if (pred.inWfi != 0U) {
            __atomic_store_n(&pred.inWfi, 0U, __ATOMIC_RELEASE);
        }
        pred.c4ShortSkip += 1ULL;
        return FALSE;
    }
    const uint64_t nowArch = readArchCnt();
    pred.enterCnt = nowArch;
    const uint64_t minT = gMinResTicks[ucpu];
    const bool ecoOrLpm = cpuIdleEcoOrLpmActive();
    const uint64_t lastInputCnt = ecoOrLpm ? 0ULL : __atomic_load_n(&gLastInputCnt, __ATOMIC_ACQUIRE);
    const uint64_t inputHold = ecoOrLpm ? 0ULL : __atomic_load_n(&gInputHoldTicks, __ATOMIC_ACQUIRE);
    const bool inputHoldSkip = pad_cpuidle::isInputHoldActive(ucpu, nowArch, lastInputCnt, inputHold);
    if (pad_cpuidle::shouldStayInWfi(ucpu, nowArch, pred.lastWakeCnt, lastInputCnt,
                                     pred.emaTicks, minT, pred.shortStreak,
                                     gActiveBurstTicks, inputHold)) {
        if (pred.inWfi == 0U) {
            __atomic_store_n(&pred.inWfi, 1U, __ATOMIC_RELEASE);
        }
        if (inputHoldSkip) {
            __atomic_add_fetch(&gInputWfiSkips, 1ULL, __ATOMIC_RELAXED);
        } else {
            pred.c4PredSkip += 1ULL;
        }
        return FALSE;
    }
    if (pred.inWfi != 0U) {
        __atomic_store_n(&pred.inWfi, 0U, __ATOMIC_RELEASE);
    }

    const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
    const bool useBcast = (mode == kModeBcastCntp || mode == kModeBcastCntv);
    const bool virt = (mode == kModeBcastCntv);

    uint64_t psciState = kPsciStateRailPc;
    uint32_t chosenCluster = 0U; // 0=core-only, 1=d4, 2=e3

    if (useBcast) {
        uint64_t waitNs = 0;
        bool needTimer = false;
        if (deltaNs != UINT64_MAX) {
            waitNs = (deltaNs > kExitLeadNs[ucpu]) ? (deltaNs - kExitLeadNs[ucpu]) : 0ULL;
            if (ucpu == 0 && waitNs > kCpu0MaxSleepNs) {
                waitNs = kCpu0MaxSleepNs;
            }
            needTimer = true;
        } else if (ucpu == 0) {
            waitNs = kCpu0MaxSleepNs;
            needTimer = true;
        }

        const uint64_t nowCnt = readMmioCnt(virt);
        uint64_t targetCnt = 0;
        if (needTimer) {
            const uint64_t ticks = nsToTicks(waitNs, gCntFreq);
            targetCnt = nowCnt + (ticks ? ticks : 192ULL);
        }

        const boolean_t irqPrev = bcastLock();
        if (__atomic_load_n(&gSleepPaused, __ATOMIC_ACQUIRE) != 0U) {
            bcastUnlock(irqPrev);
            return FALSE;
        }
        gEnterCnt[ucpu] = nowCnt;
        gDeadline[ucpu] = targetCnt;
        const uint32_t newMask = gInC4Mask | (1U << ucpu);
        __atomic_store_n(&gInC4Mask, newMask, __ATOMIC_RELEASE);

        // OSI last-man-standing: all 8 cores are entering/in C4 simultaneously!
        const uint32_t cflags = __atomic_load_n(&gClusterFlags, __ATOMIC_ACQUIRE);
        if (newMask == 0xFFU && __atomic_load_n(&gOsiActive, __ATOMIC_ACQUIRE) != 0U && cflags != 0U) {
            __atomic_fetch_add(&gAll8IdleHits, 1ULL, __ATOMIC_RELAXED);
            const uint64_t earliest = earliestDeadlineLocked();
            const uint64_t clusterWaitTicks = (earliest == UINT64_MAX)
                ? UINT64_MAX
                : ((earliest > nowCnt) ? (earliest - nowCnt) : 0ULL);
            if ((cflags & 2U) && clusterWaitTicks >= gClusterE3MinTicks) {
                psciState = kPsciStateClusterE3;
                chosenCluster = 2U;
                gClusterActiveState = 2U;
                gClusterEnterCnt = nowCnt;
            } else if ((cflags & 1U) && clusterWaitTicks >= gClusterD4MinTicks) {
                psciState = kPsciStateClusterD4;
                chosenCluster = 1U;
                gClusterActiveState = 1U;
                gClusterEnterCnt = nowCnt;
            } else {
                __atomic_fetch_add(&gAll8ShortSkips, 1ULL, __ATOMIC_RELAXED);
            }
        }

        if (needTimer) {
            reprogramBroadcastLocked(nowCnt, virt);
        }
        bcastUnlock(irqPrev);

        const uint64_t maskVal = 2ULL;
        __asm__ volatile("msr cntv_ctl_el0, %0\n\tisb" :: "r"(maskVal) : "memory");
    } else if (mode == kModeAlwaysOn) {
        // Serialize C4 entry with the pause snapshot even without a broadcast timer.
        const boolean_t irqPrev = bcastLock();
        if (__atomic_load_n(&gSleepPaused, __ATOMIC_ACQUIRE) != 0U) {
            bcastUnlock(irqPrev);
            return FALSE;
        }
        const uint64_t nowCnt = readArchCnt();
        uint64_t expectWake = 0;
        if (deltaNs != UINT64_MAX) {
            const uint64_t clampedNs = (ucpu == 0 && deltaNs > kCpu0MaxSleepNs) ? kCpu0MaxSleepNs : deltaNs;
            const uint64_t ticks = nsToTicks(clampedNs, gCntFreq);
            expectWake = nowCnt + (ticks ? ticks : 192ULL);
            if (ucpu == 0 && deltaNs > kCpu0MaxSleepNs) {
                __asm__ volatile("msr cntv_cval_el0, %0\n\tisb" :: "r"(expectWake) : "memory");
            }
        } else if (ucpu == 0) {
            expectWake = nowCnt + 4ULL * gCntFreq;
            __asm__ volatile("msr cntv_cval_el0, %0\n\tisb" :: "r"(expectWake) : "memory");
        }
        __atomic_store_n(&gEnterCnt[ucpu], nowCnt, __ATOMIC_RELAXED);
        __atomic_store_n(&gDeadline[ucpu], expectWake, __ATOMIC_RELAXED);
        __atomic_fetch_or(&gInC4Mask, (1U << ucpu), __ATOMIC_RELEASE);
        bcastUnlock(irqPrev);
    } else {
        return FALSE;
    }

    pred.c4Attempts += 1ULL;
    if (chosenCluster == 1U) {
        __atomic_fetch_add(&gClusterD4Att, 1ULL, __ATOMIC_RELAXED);
    } else if (chosenCluster == 2U) {
        __atomic_fetch_add(&gClusterE3Att, 1ULL, __ATOMIC_RELAXED);
    }

    int32_t rc = static_cast<int32_t>(psciSmc4(kPsciCpuSuspend64, psciState, gResetEntryPa, 0ULL));

    // In PSCI 1.1 OSI mode, PSCI_DENIED (-3) means a peer core exited C4 before EL3 committed
    // the parent domain state. Retry core-only rail-pc once unless sleep has paused idle.
    if (chosenCluster != 0U && rc == kPsciDenied) {
        __atomic_fetch_add(&gClusterDenied, 1ULL, __ATOMIC_RELAXED);
        const boolean_t irqPrev = bcastLock();
        gClusterActiveState = 0U;
        const bool paused = __atomic_load_n(&gSleepPaused, __ATOMIC_ACQUIRE) != 0U;
        bcastUnlock(irqPrev);
        chosenCluster = 0U;
        if (!paused) {
            rc = static_cast<int32_t>(psciSmc4(kPsciCpuSuspend64, kPsciStateRailPc, gResetEntryPa, 0ULL));
        }
    }

    // Warm return: EL3 aborted power-down (pending IRQ/IPI) or returned error.
    if (useBcast) {
        const uint64_t enVal = 1ULL;
        __asm__ volatile("msr cntv_ctl_el0, %0\n\tisb" :: "r"(enVal) : "memory");
        const uint64_t exitCnt = readMmioCnt(virt);
        const boolean_t irqPrev = bcastLock();
        __atomic_store_n(&gInC4Mask, gInC4Mask & ~(1U << ucpu), __ATOMIC_RELEASE);
        if (chosenCluster != 0U) {
            gClusterActiveState = 0U;
        }
        const bool hadDl = (gDeadline[ucpu] != 0);
        gDeadline[ucpu] = 0;
        if (hadDl) {
            reprogramBroadcastLocked(exitCnt, virt);
        }
        bcastUnlock(irqPrev);
    } else {
        __atomic_fetch_and(&gInC4Mask, ~(1U << ucpu), __ATOMIC_RELEASE);
        __atomic_store_n(&gDeadline[ucpu], 0ULL, __ATOMIC_RELAXED);
    }

    if (chosenCluster != 0U) {
        __atomic_store_n(&gClusterLastRc, rc, __ATOMIC_RELAXED);
        if (rc == 0) {
            if (chosenCluster == 1U) __atomic_fetch_add(&gClusterD4Warm, 1ULL, __ATOMIC_RELAXED);
            else __atomic_fetch_add(&gClusterE3Warm, 1ULL, __ATOMIC_RELAXED);
        } else {
            const uint64_t errs = __atomic_add_fetch(&gClusterErr, 1ULL, __ATOMIC_RELAXED);
            if (errs >= 5ULL) {
                // Auto-disable cluster collapse on unexpected PSCI errors; keep core C4 active.
                __atomic_store_n(&gClusterFlags, 0U, __ATOMIC_RELEASE);
            }
        }
    }

    __atomic_store_n(&pred.c4LastRc, rc, __ATOMIC_RELAXED);
    if (rc == 0) {
        pred.c4Warm += 1ULL;
        recordIdleOutcome(ucpu, readArchCnt());
    } else {
        pred.c4Err += 1ULL;
    }
    return TRUE;
}

void idleResumeHook(int cpu, boolean_t fromReset)
{
    if (cpu < 0 || cpu >= 8) {
        return;
    }
    const uint32_t ucpu = static_cast<uint32_t>(cpu);
    if (!fromReset) {
        if (gIdlePred[ucpu].inWfi != 0U &&
            __atomic_exchange_n(&gIdlePred[ucpu].inWfi, 0U, __ATOMIC_ACQ_REL) != 0U) {
            recordIdleOutcome(ucpu, readArchCnt());
        }
        return;
    }
    if (gIdlePred[ucpu].inWfi != 0U) {
        __atomic_store_n(&gIdlePred[ucpu].inWfi, 0U, __ATOMIC_RELEASE);
    }

    if (&armcpu_idle_restore_gic) {
        armcpu_idle_restore_gic(ucpu);
    }

    const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
    uint64_t nowCnt = 0;
    uint64_t enterCnt = 0;
    uint32_t wokenCluster = 0U;
    uint64_t clusterDur = 0ULL;

    if (mode == kModeBcastCntp || mode == kModeBcastCntv) {
        const bool virt = (mode == kModeBcastCntv);
        nowCnt = readMmioCnt(virt);
        const boolean_t irqPrev = bcastLock();
        enterCnt = gEnterCnt[ucpu];
        __atomic_store_n(&gInC4Mask, gInC4Mask & ~(1U << ucpu), __ATOMIC_RELEASE);
        if (gClusterActiveState != 0U) {
            wokenCluster = gClusterActiveState;
            if (nowCnt >= gClusterEnterCnt) {
                clusterDur = nowCnt - gClusterEnterCnt;
            }
            gClusterActiveState = 0U;
        }
        const bool hadDl = (gDeadline[ucpu] != 0);
        gDeadline[ucpu] = 0;
        if (hadDl) {
            reprogramBroadcastLocked(nowCnt, virt);
        }
        bcastUnlock(irqPrev);
    } else {
        nowCnt = readArchCnt();
        enterCnt = __atomic_load_n(&gEnterCnt[ucpu], __ATOMIC_RELAXED);
        __atomic_fetch_and(&gInC4Mask, ~(1U << ucpu), __ATOMIC_RELEASE);
        __atomic_store_n(&gDeadline[ucpu], 0ULL, __ATOMIC_RELAXED);
    }

    if (wokenCluster == 1U) {
        __atomic_fetch_add(&gClusterD4Cold, 1ULL, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gClusterD4ResTicks, clusterDur, __ATOMIC_RELAXED);
    } else if (wokenCluster == 2U) {
        __atomic_fetch_add(&gClusterE3Cold, 1ULL, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gClusterE3ResTicks, clusterDur, __ATOMIC_RELAXED);
    }

    gIdlePred[ucpu].c4Cold += 1ULL;
    if (enterCnt != 0 && nowCnt >= enterCnt) {
        gIdlePred[ucpu].c4ResTicks += (nowCnt - enterCnt);
    }
    recordIdleOutcome(ucpu, readArchCnt());
}

OSSharedPtr<IOMemoryMap> mapMmio(uint64_t phys, size_t bytes, bool readOnly = false)
{
    OSSharedPtr<IOMemoryDescriptor> desc(
        IOMemoryDescriptor::withPhysicalAddress(phys, bytes, readOnly ? kIODirectionIn : kIODirectionInOut),
        OSNoRetain);
    if (!desc) return nullptr;
    return OSSharedPtr<IOMemoryMap>(
        desc->map(kIOMapInhibitCache | (readOnly ? kIOMapReadOnly : 0)),
        OSNoRetain);
}

bool probeMmioTimer(bool virt, uint32_t spiIntid, uint32_t *rbOut,
                    uint32_t *ctlOut, uint32_t *tvalOut, uint32_t *irqsOut)
{
    writeMmioCtl(virt, 2U);
    writeMmioCval(virt, UINT64_MAX);

    uint32_t rb = 0;
    uint64_t router = 0;
    if (armcpu_spi_attach(spiIntid, false, &broadcastIrq,
                          virt ? reinterpret_cast<void *>(1) : nullptr,
                          &rb, &router) != kIOReturnSuccess) {
        *rbOut = 0xdead0001U;
        return false;
    }
    *rbOut = rb;

    __atomic_store_n(&gSelfTestIrqs, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&gSelfTestActive, 1U, __ATOMIC_RELEASE);

    const uint32_t tvalOff = virt ? 0x38U : 0x28U;
    const uint32_t ctlOff = virt ? 0x3cU : 0x2cU;
    mmioWr32(gCntBase, tvalOff, static_cast<uint32_t>(gCntFreq / 500ULL));
    writeMmioCtl(virt, 1U);

    for (unsigned i = 0; i < 20; ++i) {
        if (__atomic_load_n(&gSelfTestIrqs, __ATOMIC_ACQUIRE) != 0U) {
            break;
        }
        IOSleep(2);
    }
    *ctlOut = mmioRd32(gCntBase, ctlOff);
    *tvalOut = mmioRd32(gCntBase, tvalOff);
    *irqsOut = __atomic_load_n(&gSelfTestIrqs, __ATOMIC_ACQUIRE);

    writeMmioCtl(virt, 2U);
    __atomic_store_n(&gSelfTestActive, 0U, __ATOMIC_RELEASE);
    return *irqsOut > 0U;
}

void initWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "caihong-cpuidle");
    __atomic_store_n(&gStage, 1U, __ATOMIC_RELEASE);

    unsigned enableArg = 1U;
    PE_parse_boot_argn("opd2404-cpu-c4", &enableArg, sizeof(enableArg));
    unsigned wantMask = 0xFFU;
    PE_parse_boot_argn("opd2404-cpu-c4-mask", &wantMask, sizeof(wantMask));
    wantMask &= 0xFFU;
    unsigned clusterArg = 1U; // bit 0 = cluster-d4 (CLUSTER_PWR_DN); bit 1 = cluster-e3 (APSS_OFF, reserved for S2idle)
    PE_parse_boot_argn("opd2404-cpu-cluster", &clusterArg, sizeof(clusterArg));
    __atomic_store_n(&gClusterFlags, clusterArg & 3U, __ATOMIC_RELEASE);

    gRpmhSramMap = mapMmio(kRpmhSramPhys, 0x1000, true);
    if (gRpmhSramMap) {
        gRpmhSram = static_cast<uintptr_t>(gRpmhSramMap->getVirtualAddress());
    }

    if (enableArg == 0U || wantMask == 0U) {
        gStatus = "disabled_by_bootarg";
        __atomic_store_n(&gStage, 2U, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    if (!&arm64_platform_idle_hook || !&arm64_platform_idle_resume_hook ||
        !&opd2404_cpu_prepare_deep_idle || !&armcpu_spi_attach ||
        !&armcpu_idle_restore_gic || !&armcpu_wake_core_ipi) {
        gStatus = "missing_symbols";
        __atomic_store_n(&gStage, 3U, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    for (unsigned i = 0; i < 300; ++i) {
        if (&armcpu_cpu_init_completed &&
            __atomic_load_n(&armcpu_cpu_init_completed, __ATOMIC_ACQUIRE) != 0U) {
            break;
        }
        IOSleep(50);
    }
    if (!&armcpu_cpu_init_completed ||
        __atomic_load_n(&armcpu_cpu_init_completed, __ATOMIC_ACQUIRE) == 0U) {
        gStatus = "smp_timeout";
        __atomic_store_n(&gStage, 4U, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(gCntFreq));
    if (gCntFreq < 1000000ULL || gCntFreq > 1000000000ULL) {
        gCntFreq = 19200000ULL;
    }
    auto refreshIdleThresholds = [](uint64_t freq) {
        for (unsigned c = 0; c < 8; ++c) {
            gMinResTicks[c] = nsToTicks(kMinResidencyNs[c], freq);
            gIdlePred[c].emaTicks = gMinResTicks[c];
        }
        gActiveBurstTicks = (freq * pad_cpuidle::kActiveBurstMs) / 1000ULL;
        gInputHoldTicks = (freq * pad_cpuidle::kInputWfiHoldMs) / 1000ULL;
        gWfiNudgeTicks = (freq * pad_cpuidle::kWfiNudgeMs) / 1000ULL;
    };
    refreshIdleThresholds(gCntFreq);

    gResetEntryPa = opd2404_cpu_prepare_deep_idle();
    if (gResetEntryPa == 0) {
        gStatus = "prepare_reset_fail";
        __atomic_store_n(&gStage, 5U, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    // Switch PSCI 1.1 into OS-Initiated (OSI) mode BEFORE enabling any CPU_SUSPEND hooks,
    // while all 8 cores are online and active (PSCI spec requirement).
    if ((clusterArg & 3U) != 0U && wantMask == 0xFFU) {
        const int32_t osiRc = static_cast<int32_t>(psciSmc4(kPsciSetSuspendMode, 1ULL, 0ULL, 0ULL));
        __atomic_store_n(&gOsiRc, osiRc, __ATOMIC_RELEASE);
        if (osiRc == 0) {
            __atomic_store_n(&gOsiActive, 1U, __ATOMIC_RELEASE);
        }
    }

    uint32_t chosenMode = kModeNone;
    gCntCtlMap = mapMmio(kCntCtlPhys, 0x1000, false);
    gCntBaseMap = mapMmio(kCntBase0Phys, 0x1000, false);
    if (gCntCtlMap && gCntBaseMap) {
        gCntCtl = static_cast<uintptr_t>(gCntCtlMap->getVirtualAddress());
        gCntBase = static_cast<uintptr_t>(gCntBaseMap->getVirtualAddress());
        (void)mmioRd32(gCntCtl, 0x08U);
        gCntAcr0Before = mmioRd32(gCntCtl, 0x40U);
        if ((gCntAcr0Before & 0x3FU) != 0x3FU) {
            mmioWr32(gCntCtl, 0x40U, gCntAcr0Before | 0x3FU);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        (void)mmioRd32(gCntCtl, 0x40U);
        const uint32_t mmioFreq = mmioRd32(gCntBase, 0x10U);
        if (mmioFreq >= 1000000U && mmioFreq != 0xffffffffU) {
            gCntFreq = mmioFreq;
            refreshIdleThresholds(gCntFreq);
        }
        gClusterD4MinTicks = (kClusterD4MinNs / 1000ULL) * (gCntFreq / 1000000ULL) +
                             ((kClusterD4MinNs / 1000ULL) * (gCntFreq % 1000000ULL)) / 1000000ULL;
        gClusterE3MinTicks = (kClusterE3MinNs / 1000ULL) * (gCntFreq / 1000000ULL) +
                             ((kClusterE3MinNs / 1000ULL) * (gCntFreq % 1000000ULL)) / 1000000ULL;
        if (probeMmioTimer(false, kBcastPhysSpi, &gSpi40Rb, &gProbePctl, &gProbePtval, &gProbePTestIrqs)) {
            chosenMode = kModeBcastCntp;
        } else if (probeMmioTimer(true, kBcastVirtSpi, &gSpi38Rb, &gProbeVctl, &gProbeVtval, &gProbeVTestIrqs)) {
            chosenMode = kModeBcastCntv;
        }
    }

    if (chosenMode != kModeNone) {
        __atomic_store_n(&gMode, chosenMode, __ATOMIC_RELEASE);
        __atomic_store_n(&gCoreMask, wantMask, __ATOMIC_RELEASE);
        __atomic_store_n(&gStartCnt, readArchCnt(), __ATOMIC_RELEASE);
        __atomic_store_n(&arm64_platform_idle_resume_hook, &idleResumeHook, __ATOMIC_RELEASE);
        __atomic_store_n(&gEnabled, 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&arm64_platform_idle_hook, &idleEnterHook, __ATOMIC_RELEASE);
        if (__atomic_load_n(&gOsiActive, __ATOMIC_ACQUIRE)) {
            gStatus = (chosenMode == kModeBcastCntp) ? "active_osi_cntp_spi40" : "active_osi_cntv_spi38";
        } else {
            gStatus = (chosenMode == kModeBcastCntp) ? "active_c4_cntp_spi40" : "active_c4_cntv_spi38";
        }
        __atomic_store_n(&gStage, 11U, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    // Fallback: supervised single-core always-on test.
    // Pick the test canary strictly from secondary cores permitted by wantMask (bits 1..7)
    // so a core excluded via opd2404-cpu-c4-mask (such as CPU1) is never enabled.
    unsigned testCore = 8U;
    for (unsigned c = 1U; c < 8U; ++c) {
        if (wantMask & (1U << c)) {
            testCore = c;
            break;
        }
    }
    if (testCore >= 8U) {
        __atomic_store_n(&gCoreMask, 0U, __ATOMIC_RELEASE);
        gStatus = "always_on_no_secondary_core";
        __atomic_store_n(&gStage, 13U, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    const uint32_t testBit = (1U << testCore);

    __atomic_store_n(&gStage, 9U, __ATOMIC_RELEASE);
    __atomic_store_n(&gMode, kModeAlwaysOn, __ATOMIC_RELEASE);
    __atomic_store_n(&gCoreMask, testBit, __ATOMIC_RELEASE);
    __atomic_store_n(&gStartCnt, readArchCnt(), __ATOMIC_RELEASE);
    __atomic_store_n(&arm64_platform_idle_resume_hook, &idleResumeHook, __ATOMIC_RELEASE);
    __atomic_store_n(&gEnabled, 1U, __ATOMIC_RELEASE);
    __atomic_store_n(&arm64_platform_idle_hook, &idleEnterHook, __ATOMIC_RELEASE);

    bool passed = false;
    bool failed = false;
    const uint64_t graceTicks = (gCntFreq * 40ULL) / 1000ULL;
    for (unsigned iter = 0; iter < 750; ++iter) {
        IOSleep(20);
        const uint32_t inMask = __atomic_load_n(&gInC4Mask, __ATOMIC_ACQUIRE);
        if (inMask & testBit) {
            const uint64_t dl = __atomic_load_n(&gDeadline[testCore], __ATOMIC_RELAXED);
            const uint64_t now = readArchCnt();
            if (dl != 0 && now > dl + graceTicks) {
                __atomic_store_n(&gEnabled, 0U, __ATOMIC_RELEASE);
                __atomic_store_n(&arm64_platform_idle_hook, nullptr, __ATOMIC_RELEASE);
                armcpu_wake_core_ipi(testCore);
                __atomic_fetch_add(&gRescueIpis, 1U, __ATOMIC_RELAXED);
                failed = true;
                break;
            }
        }
        if (__atomic_load_n(&gIdlePred[testCore].c4Err, __ATOMIC_RELAXED) >= 5ULL) {
            __atomic_store_n(&gEnabled, 0U, __ATOMIC_RELEASE);
            __atomic_store_n(&arm64_platform_idle_hook, nullptr, __ATOMIC_RELEASE);
            failed = true;
            break;
        }
        if (__atomic_load_n(&gIdlePred[testCore].c4Cold, __ATOMIC_RELAXED) >= 2ULL) {
            passed = true;
            break;
        }
    }

    if (passed && !failed) {
        __atomic_store_n(&gCoreMask, wantMask, __ATOMIC_RELEASE);
        gStatus = "active_c4_always_on";
        __atomic_store_n(&gStage, 12U, __ATOMIC_RELEASE);
    } else if (failed) {
        __atomic_store_n(&gCoreMask, 0U, __ATOMIC_RELEASE);
        gStatus = "always_on_test_fail";
        __atomic_store_n(&gStage, 13U, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&gCoreMask, testBit, __ATOMIC_RELEASE);
        gStatus = (testCore == 1U) ? "always_on_cpu1_only" : "always_on_single_core_only";
        __atomic_store_n(&gStage, 14U, __ATOMIC_RELEASE);
    }

    thread_terminate(current_thread());
}

} // namespace

extern "C" void opd2404_cpu_idle_note_input(void)
{
    if (__atomic_load_n(&gSleepPaused, __ATOMIC_ACQUIRE) != 0U || cpuIdleEcoOrLpmActive()) {
        return;
    }
    __atomic_store_n(&gLastInputCnt, readArchCnt(), __ATOMIC_RELEASE);
}

extern "C" uint32_t opd2404_cpu_idle_c4_mask(void)
{
    return __atomic_load_n(&gInC4Mask, __ATOMIC_RELAXED);
}

// Nudge any CPU parked in predicted-WFI past gWfiNudgeTicks (32 ms) during quiet
// periods so it wakes once, records a long idle residency, and promotes into C4/D4.
extern "C" void opd2404_cpu_idle_nudge_wfi_cores(void)
{
    if (!__atomic_load_n(&gEnabled, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gSleepPaused, __ATOMIC_ACQUIRE) != 0U ||
        !&armcpu_wake_core_ipi || gWfiNudgeTicks == 0ULL) {
        return;
    }
    const uint64_t now = readArchCnt();
    const bool ecoOrLpm = cpuIdleEcoOrLpmActive();
    const uint64_t lastInputCnt = ecoOrLpm ? 0ULL : __atomic_load_n(&gLastInputCnt, __ATOMIC_ACQUIRE);
    const uint64_t inputHold = ecoOrLpm ? 0ULL : __atomic_load_n(&gInputHoldTicks, __ATOMIC_ACQUIRE);
    for (unsigned c = 0; c < 8; ++c) {
        if (pad_cpuidle::isInputHoldActive(c, now, lastInputCnt, inputHold)) {
            continue;
        }
        if (__atomic_load_n(&gIdlePred[c].inWfi, __ATOMIC_ACQUIRE) != 0U) {
            const uint64_t enter = __atomic_load_n(&gIdlePred[c].enterCnt, __ATOMIC_RELAXED);
            if (enter != 0ULL && now >= enter && (now - enter) >= gWfiNudgeTicks) {
                armcpu_wake_core_ipi(c);
            }
        }
    }
}

extern "C" void opd2404_cpu_idle_set_sleep_pause(bool pause)
{
    if (pause) {
        __atomic_store_n(&gSleepPaused, 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&gLastInputCnt, 0ULL, __ATOMIC_RELEASE);
        uint32_t c4Mask = 0U;
        const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
        const bool useBcast = gCntBase && (mode == kModeBcastCntp || mode == kModeBcastCntv);
        if (useBcast || mode == kModeAlwaysOn) {
            const boolean_t irqPrev = bcastLock();
            if (useBcast) {
                const bool virt = (mode == kModeBcastCntv);
                for (unsigned c = 0; c < 8; ++c) gDeadline[c] = 0ULL;
                gBcastEnabled = false;
                gBcastArmedCval = 0ULL;
                writeMmioCtl(virt, 2U);
            }
            c4Mask = __atomic_load_n(&gInC4Mask, __ATOMIC_ACQUIRE);
            bcastUnlock(irqPrev);
        }
        if (c4Mask && &armcpu_wake_core_ipi) {
            for (unsigned c = 0; c < 8; ++c) {
                if (c4Mask & (1U << c)) {
                    armcpu_wake_core_ipi(c);
                }
            }
        }
    } else {
        if (&opd2404_cpu_prepare_deep_idle && __atomic_load_n(&gEnabled, __ATOMIC_ACQUIRE)) {
            const uint64_t pa = opd2404_cpu_prepare_deep_idle();
            if (pa != 0ULL) gResetEntryPa = pa;
        }
        __atomic_store_n(&gSleepPaused, 0U, __ATOMIC_RELEASE);
    }
}

extern "C" uint32_t opd2404_bcast_sleep_irq()
{
    if (!gCntBase || !gCntFreq) return 0;
    const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
    return mode == kModeBcastCntp ? kBcastPhysSpi : mode == kModeBcastCntv ? kBcastVirtSpi : 0u;
}

extern "C" uint64_t opd2404_bcast_sleep_freq(void)
{
    return gCntBase ? gCntFreq : 0ULL;
}

extern "C" bool opd2404_bcast_sleep_istatus(void)
{
    if (!gCntBase) return false;
    const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
    const bool virt = (mode != kModeBcastCntp);
    // Per ARMv8 arch spec, CNTV/CNTP CTL.ISTATUS is only architecturally defined
    // when ENABLE=1 (bit 0) and IMASK=0 (bit 1).
    const uint32_t ctl = mmioRd32(gCntBase, virt ? 0x3cU : 0x2cU);
    return ((ctl & 3U) == 1U) && ((ctl & 4U) != 0U);
}

extern "C" bool opd2404_bcast_sleep_diag(uint64_t *cntOut, uint64_t *cvalOut, uint32_t *ctlOut)
{
    if (!gCntBase) return false;
    const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
    const bool virt = (mode != kModeBcastCntp);
    if (cntOut) *cntOut = readMmioCnt(virt);
    if (cvalOut) *cvalOut = readMmioCval(virt);
    if (ctlOut) *ctlOut = mmioRd32(gCntBase, virt ? 0x3cU : 0x2cU);
    return true;
}

extern "C" bool opd2404_bcast_sleep_program_masked(uint64_t delayTicks)
{
    if (!gCntBase || !gCntFreq) return false;
    const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
    const bool virt = (mode != kModeBcastCntp);
    const uint32_t ctlOff = virt ? 0x3cU : 0x2cU;
    writeMmioCtl(virt, 2U);
    if ((mmioRd32(gCntBase, ctlOff) & 3U) != 2U) return false;
    const uint64_t now = readMmioCnt(virt);
    const uint64_t delta = delayTicks ? delayTicks : 192ULL;
    if (now > UINT64_MAX - delta) return false;
    const uint64_t target = now + delta;
    writeMmioCval(virt, target);
    __asm__ volatile("dsb sy" ::: "memory");
    if (readMmioCval(virt) != target) return false;
    if (readMmioCnt(virt) >= target) return false;
    return (mmioRd32(gCntBase, ctlOff) & 3U) == 2U;
}

extern "C" bool opd2404_bcast_sleep_enable_output(void)
{
    if (!gCntBase || !gCntFreq) return false;
    const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
    const bool virt = (mode != kModeBcastCntp);
    const uint32_t ctlOff = virt ? 0x3cU : 0x2cU;
    writeMmioCtl(virt, 1U);
    return (mmioRd32(gCntBase, ctlOff) & 3U) == 1U;
}

extern "C" bool opd2404_bcast_sleep_disarm_checked(void)
{
    if (!gCntBase) return false;
    const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
    const bool virt = (mode != kModeBcastCntp);
    const uint32_t ctlOff = virt ? 0x3cU : 0x2cU;
    // Mask output wire first, push compare value to infinity, then read back CTL
    // so the MMIO write reaches AOSS CNTBase0 and deasserts SPI 38/40 before GIC clear.
    writeMmioCtl(virt, 2U);
    writeMmioCval(virt, UINT64_MAX);
    writeMmioCtl(virt, 2U);
    const uint32_t rb = mmioRd32(gCntBase, ctlOff);
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    return (rb & 3U) == 2U;
}

extern "C" bool opd2404_bcast_sleep_arm(uint64_t delayTicks)
{
    return opd2404_bcast_sleep_program_masked(delayTicks) && opd2404_bcast_sleep_enable_output();
}

extern "C" void opd2404_bcast_sleep_disarm(void)
{
    (void)opd2404_bcast_sleep_disarm_checked();
}

static inline uint64_t ticksToScaled64(uint64_t ticks, uint64_t freq, uint64_t scale)
{
    if (freq == 0ULL || scale == 0ULL) return 0ULL;
    const uint64_t q = ticks / freq;
    const uint64_t r = ticks % freq;
    if (q > UINT64_MAX / scale) return UINT64_MAX;
    const uint64_t hi = q * scale;
    const uint64_t lo = (r <= UINT64_MAX / scale)
        ? ((r * scale) / freq)
        : (r / (freq / scale));
    return (lo > UINT64_MAX - hi) ? UINT64_MAX : (hi + lo);
}

static inline uint64_t ticksToMs64(uint64_t ticks, uint64_t freq)
{
    return ticksToScaled64(ticks, freq, 1000ULL);
}

static inline uint64_t ticksAvgUs64(uint64_t resTicks, uint64_t freq, uint64_t count)
{
    if (freq == 0ULL || count == 0ULL) return 0ULL;
    const uint64_t q = resTicks / freq;
    const uint64_t r = resTicks % freq;
    if (q <= UINT64_MAX / 1000000ULL) {
        const uint64_t hi = q * 1000000ULL;
        const uint64_t lo = (r <= UINT64_MAX / 1000000ULL)
            ? ((r * 1000000ULL) / freq)
            : (r / (freq / 1000000ULL));
        if (lo <= UINT64_MAX - hi) {
            return (hi + lo) / count;
        }
    }
    return ticksToScaled64(resTicks / count, freq, 1000000ULL);
}

extern "C" bool opd2404_rpmh_sleep_stats_read(uint32_t *aosdCnt, uint64_t *aosdMs,
                                              uint32_t *cxsdCnt, uint64_t *cxsdMs)
{
    if (!gRpmhSram) return false;
    const uint64_t freq = gCntFreq ? gCntFreq : 19200000ULL;
    const volatile uint32_t *p = reinterpret_cast<const volatile uint32_t *>(gRpmhSram);
    uint32_t startOff = p[1] & 0xfffU;
    uint32_t endOff = p[2] & 0xfffU;
    if (startOff < 0x20U || endOff <= startOff || endOff > 0x400U) {
        startOff = 0x48U;
        endOff = 0xa8U;
    }
    uint32_t ac = 0, cc = 0;
    uint64_t am = 0, cm = 0;
    bool ok = false;
    for (uint32_t off = startOff; off + 0x30U <= endOff; off += 0x30U) {
        const uint32_t w = off / 4U;
        const uint32_t tag = p[w];
        const uint32_t cnt = p[w + 1U];
        const uint64_t acc = static_cast<uint64_t>(p[w + 6U]) |
                             (static_cast<uint64_t>(p[w + 7U]) << 32);
        const uint64_t ms = ticksToMs64(acc, freq);
        if (tag == 0x64736f61U || tag == 0x44534f41U) { // "aosd" / "AOSD"
            ac = cnt; am = ms; ok = true;
        } else if (tag == 0x64737863U || tag == 0x44535843U) { // "cxsd" / "CXSD"
            cc = cnt; cm = ms; ok = true;
        }
    }
    if (aosdCnt) *aosdCnt = ac;
    if (aosdMs) *aosdMs = am;
    if (cxsdCnt) *cxsdCnt = cc;
    if (cxsdMs) *cxsdMs = cm;
    return ok;
}

extern "C" void opd2404_cpu_idle_start(void)
{
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gStartOnce, &expected, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(initWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    }
}

extern "C" unsigned opd2404_cpu_idle_report(char *out, size_t size)
{
    if (!out || size == 0) return 0;
    const uint64_t freq = gCntFreq ? gCntFreq : 19200000ULL;
    const uint64_t nowCnt = readArchCnt();
    const uint64_t startCnt = __atomic_load_n(&gStartCnt, __ATOMIC_ACQUIRE);
    const uint64_t elapsedMs = (startCnt && nowCnt > startCnt)
        ? ticksToMs64(nowCnt - startCnt, freq) : 0ULL;

    const uint64_t d4Ms = ticksToMs64(__atomic_load_n(&gClusterD4ResTicks, __ATOMIC_RELAXED), freq);
    const uint64_t e3Ms = ticksToMs64(__atomic_load_n(&gClusterE3ResTicks, __ATOMIC_RELAXED), freq);

    int n = snprintf(out, size,
        "OPD2404 cpuidle: status=%s stage=%u mode=%u en=%u mask=0x%02x osi=%u(rc=%d,fl=%u) freq=%llu "
        "bcast=%llu/%llu rescue=%u in_skip=%llu up_ms=%llu\n"
        "  cluster: all8=%llu(short=%llu) d4(att=%llu,cold=%llu,warm=%llu,res_ms=%llu) "
        "e3(att=%llu,cold=%llu,warm=%llu,res_ms=%llu) denied=%llu err=%llu rc=%d\n",
        gStatus,
        __atomic_load_n(&gStage, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gMode, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEnabled, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gCoreMask, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gOsiActive, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gOsiRc, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gClusterFlags, __ATOMIC_ACQUIRE),
        static_cast<unsigned long long>(gCntFreq),
        static_cast<unsigned long long>(__atomic_load_n(&gBcastIrqs, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gBcastIpis, __ATOMIC_RELAXED)),
        __atomic_load_n(&gRescueIpis, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&gInputWfiSkips, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(elapsedMs),
        static_cast<unsigned long long>(__atomic_load_n(&gAll8IdleHits, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gAll8ShortSkips, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gClusterD4Att, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gClusterD4Cold, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gClusterD4Warm, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(d4Ms),
        static_cast<unsigned long long>(__atomic_load_n(&gClusterE3Att, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gClusterE3Cold, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gClusterE3Warm, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(e3Ms),
        static_cast<unsigned long long>(__atomic_load_n(&gClusterDenied, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gClusterErr, __ATOMIC_RELAXED)),
        __atomic_load_n(&gClusterLastRc, __ATOMIC_RELAXED));
    if (n < 0) return 0;

    for (unsigned c = 0; c < 8 && static_cast<size_t>(n) < size; ++c) {
        const uint64_t att = __atomic_load_n(&gIdlePred[c].c4Attempts, __ATOMIC_RELAXED);
        const uint64_t cold = __atomic_load_n(&gIdlePred[c].c4Cold, __ATOMIC_RELAXED);
        const uint64_t warm = __atomic_load_n(&gIdlePred[c].c4Warm, __ATOMIC_RELAXED);
        const uint64_t err = __atomic_load_n(&gIdlePred[c].c4Err, __ATOMIC_RELAXED);
        const uint64_t skip = __atomic_load_n(&gIdlePred[c].c4ShortSkip, __ATOMIC_RELAXED);
        const uint64_t pskip = __atomic_load_n(&gIdlePred[c].c4PredSkip, __ATOMIC_RELAXED);
        const uint64_t resTicks = __atomic_load_n(&gIdlePred[c].c4ResTicks, __ATOMIC_RELAXED);
        const uint64_t resMs = ticksToMs64(resTicks, freq);
        const uint64_t avgUs = ticksAvgUs64(resTicks, freq, cold);
        const unsigned pct = elapsedMs ? static_cast<unsigned>((resMs * 100ULL) / elapsedMs) : 0U;
        const int32_t rc = __atomic_load_n(&gIdlePred[c].c4LastRc, __ATOMIC_RELAXED);
        const int w = snprintf(out + n, size - static_cast<size_t>(n),
            "  cpu%u: att=%llu cold=%llu warm=%llu err=%llu rc=%d skip=%llu pred=%llu res_ms=%llu (%u%%, avg=%lluus)\n",
            c,
            static_cast<unsigned long long>(att),
            static_cast<unsigned long long>(cold),
            static_cast<unsigned long long>(warm),
            static_cast<unsigned long long>(err),
            rc,
            static_cast<unsigned long long>(skip),
            static_cast<unsigned long long>(pskip),
            static_cast<unsigned long long>(resMs),
            pct,
            static_cast<unsigned long long>(avgUs));
        if (w > 0) {
            const size_t avail = size - static_cast<size_t>(n);
            n += (static_cast<size_t>(w) < avail) ? w : static_cast<int>(avail);
        }
    }

    // Parse SM8650 qcom,rpmh-stats-v4 (sram@c3f0000: 48-byte lowercase "aosd" / "cxsd" records).
    if (gRpmhSram && static_cast<size_t>(n) < size) {
        uint32_t ac = 0, cc = 0;
        uint64_t am = 0, cm = 0;
        if (opd2404_rpmh_sleep_stats_read(&ac, &am, &cc, &cm)) {
            const int w = snprintf(out + n, size - static_cast<size_t>(n),
                "  rpmh_sleep: aosd(cnt=%u,acc_ms=%llu) cxsd(cnt=%u,acc_ms=%llu)\n",
                ac, static_cast<unsigned long long>(am),
                cc, static_cast<unsigned long long>(cm));
            if (w > 0) {
            const size_t avail = size - static_cast<size_t>(n);
            n += (static_cast<size_t>(w) < avail) ? w : static_cast<int>(avail);
        }
        }
    }

    return static_cast<size_t>(n) < size ? static_cast<unsigned>(n) : static_cast<unsigned>(size - 1);
}

extern "C" void opd2404_cpuidle_latency_hold(uint32_t maxExitUs)
{
    if (__atomic_fetch_add(&gLatencyHolds, 1u, __ATOMIC_ACQ_REL) || !&armcpu_wake_core_ipi) return;
    // A core already in C4 must leave it before the first PHY frame.
    for (unsigned i = 0; i < 8; ++i)
        if (maxExitUs < kExitLeadNs[i] / 1000u) armcpu_wake_core_ipi(i);
}

extern "C" void opd2404_cpuidle_latency_release()
{
    uint32_t n = __atomic_load_n(&gLatencyHolds, __ATOMIC_ACQUIRE);
    while (n && !__atomic_compare_exchange_n(&gLatencyHolds, &n, n-1, false,
                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
}
