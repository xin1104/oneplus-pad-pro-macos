// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 Option C Unified S2idle Board Controller:
//   - Single generation-scoped wake engine (pad_s2wake::runWaitLoop) shared with host sim
//   - Transactional GIC routing migration (513/240/261/173 -> boot CPU) + PPI 27 mute
//   - Capture-before-clear hardware arbitration (PON 0x18/PIC/RT + Hall + WoW + GICD_ISPENDR)
//   - Progress-only hardware WDT petting + independent non-pettable rescue timer
//   - Paired capability preflight, reverse rollback, late-core trampoline safety, timebase CVAL shift
// Never programs RPMh CXPC deep sleep sets here (CX stays ON for Wi-Fi 2b-1 WoW).
#include "PadS2Idle.h"
#include <machine/machine_routines.h>
extern "C" {
bool opd2404_m1_timer_ready(unsigned) __attribute__((weak_import));
bool opd2404_m1_launch(unsigned, unsigned) __attribute__((weak_import));
bool opd2404_m1_platform(bool) __attribute__((weak_import));
bool opd2404_m1_ufs(bool) __attribute__((weak_import));
uint32_t opd2404_cpu_idle_c4_mask(void) __attribute__((weak_import));
uint32_t opd2404_usb_m1_blockers(void) __attribute__((weak_import));
void opd2404_sleep_trace_preserve_prev(void) __attribute__((weak_import));
void opd2404_sleep_trace_enable(uint32_t stageCap) __attribute__((weak_import));
void opd2404_sleep_trace_record(uint16_t step, uint32_t arg0, uint32_t arg1, uint32_t arg2, bool flushNow) __attribute__((weak_import));
uint64_t opd2404_cpu_prepare_deep_idle(void) __attribute__((weak_import));
extern void (*opd2404_s2idle_core_hook)(int cpu_num) __attribute__((weak_import));
extern void (*opd2404_s2idle_resume_hook)(int cpu_num, boolean_t from_reset) __attribute__((weak_import));
extern uint32_t opd2404_s2idle_core_mask __attribute__((weak_import));
void opd2404_s2idle_enter_idle_context(void) __attribute__((weak_import));
void opd2404_s2idle_timebase_sleep(void) __attribute__((weak_import));
uint64_t opd2404_s2idle_timebase_wake(void) __attribute__((weak_import));
void opd2404_s2idle_resync_timer(void) __attribute__((weak_import));
void armcpu_idle_restore_gic(uint32_t core) __attribute__((weak_import));
void armcpu_wake_core_ipi(uint32_t core) __attribute__((weak_import));
bool opd2404_s2idle_gic_enter(uint32_t bootCpu, const uint32_t *wakeSpis, const uint8_t *wakePrios,
                              uint32_t wakeCount, uint32_t bcastSpi, bool mutePpi27) __attribute__((weak_import));
bool opd2404_s2idle_gic_exit(void) __attribute__((weak_import));
bool opd2404_s2idle_gic_snapshot(uint32_t bootCpu, const uint32_t *spis, uint32_t count,
                                 uint32_t *pendMaskOut, uint32_t *actMaskOut, uint32_t *gicrPendOut) __attribute__((weak_import));
bool opd2404_s2idle_gic_probe_spi(uint32_t intid, int32_t *cpuOut, uint64_t *routerOut,
                                  uint32_t *prioOut, uint32_t *flagsOut) __attribute__((weak_import));
void opd2404_s2idle_gic_clear_pending_spi(uint32_t intid) __attribute__((weak_import));
bool opd2404_s2idle_gic_disable_spi(uint32_t intid) __attribute__((weak_import));
bool opd2404_s2idle_gic_ensure_spi_enabled(uint32_t intid, uint32_t cpu) __attribute__((weak_import));
uint32_t opd2404_bcast_sleep_irq(void) __attribute__((weak_import));
uint64_t opd2404_bcast_sleep_freq(void) __attribute__((weak_import));
bool opd2404_bcast_sleep_istatus(void) __attribute__((weak_import));
bool opd2404_bcast_sleep_diag(uint64_t *cntOut, uint64_t *cvalOut, uint32_t *ctlOut) __attribute__((weak_import));
bool opd2404_bcast_sleep_program_masked(uint64_t delayTicks) __attribute__((weak_import));
bool opd2404_bcast_sleep_enable_output(void) __attribute__((weak_import));
bool opd2404_bcast_sleep_disarm_checked(void) __attribute__((weak_import));
bool opd2404_bcast_sleep_arm(uint64_t delayTicks) __attribute__((weak_import));
void opd2404_bcast_sleep_disarm(void) __attribute__((weak_import));
bool opd2404_wdt_s2idle_hw_verified(void) __attribute__((weak_import));
bool opd2404_wdt_sleep_tick_checked(void) __attribute__((weak_import));
bool opd2404_power_button_irq_latched(void) __attribute__((weak_import));
void opd2404_power_button_pon_diag(uint8_t *rtOut, uint8_t *latOut, uint32_t *arbOut, uint32_t *chStsOut) __attribute__((weak_import));
bool opd2404_wifi_wow_wake_armed(void) __attribute__((weak_import));
uint32_t opd2404_wifi_wow_wake_intid(void) __attribute__((weak_import));
bool opd2404_wifi_wow_check_and_clear_msi(void) __attribute__((weak_import));
bool opd2404_wifi_wow_wake_triggered(void) __attribute__((weak_import));
void opd2404_wifi_wow_note_gpio96_wake(void) __attribute__((weak_import));
void opd2404_wifi_wow_kick_worker(void) __attribute__((weak_import));
}

namespace {
constexpr uint64_t kS2PsciCpuSuspend64  = 0xc4000001ULL;
constexpr uint64_t kS2PsciStateRailPc   = 0x40000004ULL; // SM8650 C4 core rail-pc
constexpr uint64_t kS2PsciStateClusterD4 = 0x41000044ULL; // SM8650 OSI D4 cluster/L3 off, CX ON
constexpr int32_t  kS2PsciDenied        = -3;
constexpr uint32_t kWifiWakeGpio        = 96U; // WCN7850 WAKE# (active low)

inline int64_t s2PsciSmc(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3) {
    register uint64_t x0 __asm__("x0") = fn;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    __asm__ volatile("dsb sy\n\tsmc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                       "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
    return static_cast<int64_t>(x0);
}

pad_m1::Round m1{};
unsigned m1Duration, m1Mode, m1Experiment, m1LastDeny, m1StageCap, m1TraceEnabled;
unsigned s2C4MaskCfg = 0xfeU; // overridden by opd2404-s2idle-c4-mask (0 = pure WFI)
unsigned s2UseUfsPark = 0U;   // boot-arg opd2404-s2idle-ufs=1 enables full UFS Hibern8 + clock gate
unsigned s2RescueSec = 0U;    // boot-arg opd2404-s2idle-rescue-s=<sec> independent non-pettable rescue

// Live M2/M3 telemetry (read-only via hw.opd2404_sleep_status).
uint64_t s2ResetEntryPa = 0;
uint32_t s2GicMasked = 0;
uint32_t s2TlmmMasked = 0;
uint32_t s2WdtPaused = 0;
uint32_t s2RtcArmed = 0;
uint32_t s2TimebasePaused = 0;
uint64_t s2TimebaseDeltaTicks = 0;
uint64_t s2SleepStartCntvct = 0;
uint64_t s2SleepCntvctDelta = 0;
volatile uint32_t s2DeltaGen = 0;
uint32_t s2WifiWakeArmed = 0;
uint32_t s2WifiWakeIntid = 0;
uint32_t s2WifiGpio96Baseline = 0;
uint32_t s2BcastIrqActive = 0;
uint64_t s2BcastFreqHz = 0;
bool     s2Ppi27Muted = false;
bool     s2BcastTouched = false;
bool     s2GicExitFailed = false;
volatile uint32_t s2BootCpu = 0;
volatile uint32_t s2InC4Mask = 0;
volatile uint32_t s2LateMissingMask = 0; // non-zero if a core timed out on Missing; keeps resume hook alive
volatile uint32_t s2C4Att[8] = {};
volatile uint32_t s2C4Cold[8] = {};
volatile uint32_t s2C4Warm[8] = {};
volatile uint32_t s2C4Err[8] = {};
volatile int32_t  s2C4LastRc[8] = {};
volatile uint32_t s2D4Att = 0;
volatile uint32_t s2D4Cold = 0;
volatile uint32_t s2D4Warm = 0;
volatile uint32_t s2D4Denied = 0;
volatile uint32_t s2BootInD4 = 0;
volatile uint32_t s2LastWakeIntid = 0;
volatile uint32_t s2SpuriousIrqs = 0;
volatile uint32_t s2MaintTicks = 0;
volatile uint32_t s2BcastTicks = 0;
volatile uint32_t s2Ppi27Ticks = 0;
volatile uint32_t s2WifiWakes = 0;
volatile uint32_t s2Gpio96Wakes = 0;
volatile uint32_t s2SecWfiFallbacks = 0;
volatile uint32_t s2BootWfiFallbacks = 0;
volatile uint32_t s2SecLocalDrains = 0;
volatile uint32_t s2WakeDirectIrq = 0;
volatile uint32_t s2WakeLatchFallback = 0;
volatile uint32_t s2StormExits = 0;
volatile uint32_t s2LastStormIntid = 0;
volatile uint32_t s2IpccDrains = 0;
volatile uint32_t s2RescueExits = 0;
volatile uint32_t s2WdtErrors = 0;
volatile uint32_t s2TotalQuantums = 0;
volatile uint32_t s2QuantumFails = 0;
volatile uint32_t s2PrepFailStep = 0;
volatile uint64_t s2LastQuantumUs = 0;
volatile uint32_t s2LastPreClearHppir = 1023u;
volatile uint32_t s2LastPreClearPend = 0u;
volatile uint32_t s2LastPreClearBcast = 0u;
volatile uint64_t s2TotalAsleepUs = 0;
volatile uint32_t s2Cycles = 0;

// Bounded in-memory diagnostic ring buffer for single-generation broadcast/D4
// register forensics (no heap allocation, no disk I/O inside frozen section).
enum S2DiagTag : uint8_t {
    kDiagBeforeArm    = 1u,
    kDiagAfterArm     = 2u,
    kDiagArmFail      = 3u,
    kDiagColdPreGic   = 4u,
    kDiagColdPostGic  = 5u,
    kDiagAfterReturn  = 6u,
    kDiagBeforeDisarm = 7u,
    kDiagAfterDisarm  = 8u,
    kDiagAfterGicDis  = 9u,
    kDiagDisarmFail   = 10u,
};

struct S2DiagEvent {
    uint32_t gen;
    uint8_t  tag;
    uint8_t  cpu;
    uint8_t  ponRt;
    uint8_t  ponLat;
    int32_t  rc;
    uint32_t hppir;
    uint32_t spiFlags;
    uint32_t mmioCtl;
    uint64_t cntvct;
    uint64_t mmioCnt;
    uint64_t mmioCval;
    uint64_t spiRouter;
};

constexpr uint32_t kS2DiagCap = 16u;
S2DiagEvent s2DiagRing[kS2DiagCap] = {};
volatile uint32_t s2DiagWriteIdx = 0u;

inline void s2RecordDiag(uint8_t tag, uint8_t cpu, int32_t rc, bool readPon = false) {
    const uint32_t slot = __atomic_fetch_add(&s2DiagWriteIdx, 1u, __ATOMIC_RELAXED) % kS2DiagCap;
    S2DiagEvent &ev = s2DiagRing[slot];
    ev = {};
    ev.gen = m1.load(m1.generation);
    ev.tag = tag;
    ev.cpu = cpu;
    ev.rc = rc;
    uint64_t c = 0;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(c));
    ev.cntvct = c;
    if (tag != kDiagColdPreGic) {
        uint64_t h = 1023u;
        __asm__ volatile("mrs %0, icc_hppir1_el1" : "=r"(h));
        ev.hppir = static_cast<uint32_t>(h & 0xffffffu);
    } else {
        ev.hppir = 1023u;
    }
    if (&opd2404_bcast_sleep_diag) {
        (void)opd2404_bcast_sleep_diag(&ev.mmioCnt, &ev.mmioCval, &ev.mmioCtl);
    }
    const uint32_t irq = s2BcastIrqActive;
    if (irq >= 32u && &opd2404_s2idle_gic_probe_spi) {
        (void)opd2404_s2idle_gic_probe_spi(irq, nullptr, &ev.spiRouter, nullptr, &ev.spiFlags);
    }
    if (readPon && &opd2404_power_button_pon_diag) {
        opd2404_power_button_pon_diag(&ev.ponRt, &ev.ponLat, nullptr, nullptr);
    }
}

// Drain local SGI (0..15) and CNTV PPI (27) on secondary CPUs while DAIF.I is masked
// so stale reschedule/timer interrupts cannot cause PSCI CPU_SUSPEND warm-return spins.
// Never acknowledges SPIs (>= 32); if IAR1 returns an unexpected SPI, flags m1.abort
// instead of silently swallowing it.
inline void s2DrainSecondaryLocalIrqs() {
    for (unsigned n = 0; n < 8u; ++n) {
        uint64_t hppir = 0;
        __asm__ volatile("mrs %0, icc_hppir1_el1" : "=r"(hppir));
        const uint32_t id = static_cast<uint32_t>(hppir & 0xffffffu);
        if (id >= 16u && id != 27u) break;
        if (id == 27u) {
            const uint64_t maxCval = UINT64_MAX;
            const uint64_t maskCtl = 2ULL;
            __asm__ volatile("msr cntv_cval_el0, %0\n\tmsr cntv_ctl_el0, %1\n\tisb"
                             :: "r"(maxCval), "r"(maskCtl) : "memory");
        }
        uint64_t iar = 0;
        __asm__ volatile("mrs %0, icc_iar1_el1\n\tisb" : "=r"(iar));
        const uint32_t ackId = static_cast<uint32_t>(iar & 0xffffffu);
        if (ackId >= 1020u) break;
        __asm__ volatile("msr icc_eoir1_el1, %0\n\tisb" :: "r"(iar) : "memory");
        if (ackId >= 32u) {
            m1.set(m1.abort, 1u);
            break;
        }
        __atomic_fetch_add(&s2SecLocalDrains, 1u, __ATOMIC_RELAXED);
    }
}

void s2IdleCoreHook(int cpu) {
    if (cpu < 0 || cpu >= 8) return;
    const uint32_t ucpu = static_cast<uint32_t>(cpu);
    const uint32_t bootCpu = __atomic_load_n(&s2BootCpu, __ATOMIC_ACQUIRE);
    const uint64_t entryPa = __atomic_load_n(&s2ResetEntryPa, __ATOMIC_ACQUIRE);
    if (!entryPa) return;

    // Re-check release right before SMC to avoid a lost-IPI race.
    if (ucpu != bootCpu && m1.load(m1.phase) >= pad_m1::Releasing) {
        return;
    }

    uint64_t state = kS2PsciStateRailPc;
    bool tryingD4 = false;
    // opd2404-s2idle=3 is M3a (8-core C4, L3 ON); opd2404-s2idle=4 is M3b (8-core C4 + OSI Cluster D4, L3 OFF).
    if (ucpu == bootCpu && m1Experiment >= 4u) {
        const uint32_t wantSec = s2C4MaskCfg & ~(1u << bootCpu);
        if (wantSec == (0xffu & ~(1u << bootCpu)) &&
            (__atomic_load_n(&s2InC4Mask, __ATOMIC_ACQUIRE) & wantSec) == wantSec) {
            state = kS2PsciStateClusterD4;
            tryingD4 = true;
            __atomic_fetch_add(&s2D4Att, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&s2BootInD4, 1u, __ATOMIC_RELEASE);
        }
    }

    __atomic_fetch_add(&s2C4Att[ucpu], 1u, __ATOMIC_RELAXED);
    __atomic_fetch_or(&s2InC4Mask, 1u << ucpu, __ATOMIC_RELEASE);
    int32_t rc = static_cast<int32_t>(s2PsciSmc(kS2PsciCpuSuspend64, state, entryPa, 0ULL));
    if (tryingD4 && rc == kS2PsciDenied) {
        __atomic_fetch_add(&s2D4Denied, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&s2BootInD4, 0u, __ATOMIC_RELEASE);
        tryingD4 = false;
        rc = static_cast<int32_t>(s2PsciSmc(kS2PsciCpuSuspend64, kS2PsciStateRailPc, entryPa, 0ULL));
    }
    // Warm return: EL3 aborted power-down (pending IRQ/IPI) or returned error.
    __atomic_fetch_and(&s2InC4Mask, ~(1u << ucpu), __ATOMIC_RELEASE);
    __atomic_store_n(&s2C4LastRc[ucpu], rc, __ATOMIC_RELEASE);
    if (tryingD4) {
        __atomic_store_n(&s2BootInD4, 0u, __ATOMIC_RELEASE);
        if (rc == 0) __atomic_fetch_add(&s2D4Warm, 1u, __ATOMIC_RELAXED);
    }
    if (rc == 0) {
        __atomic_fetch_add(&s2C4Warm[ucpu], 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&s2C4Err[ucpu], 1u, __ATOMIC_RELAXED);
    }
}

void s2IdleResumeHook(int cpu, boolean_t fromReset) {
    if (cpu < 0 || cpu >= 8 || !fromReset) return;
    const uint32_t ucpu = static_cast<uint32_t>(cpu);
    const uint32_t bootCpu = __atomic_load_n(&s2BootCpu, __ATOMIC_ACQUIRE);
    if (ucpu == bootCpu) {
        s2RecordDiag(kDiagColdPreGic, static_cast<uint8_t>(ucpu), 0, false);
    }
    if (&armcpu_idle_restore_gic) {
        armcpu_idle_restore_gic(ucpu);
    }
    if (ucpu == bootCpu) {
        s2RecordDiag(kDiagColdPostGic, static_cast<uint8_t>(ucpu), 0, false);
    }
    __atomic_fetch_and(&s2InC4Mask, ~(1u << ucpu), __ATOMIC_RELEASE);
    __atomic_fetch_add(&s2C4Cold[ucpu], 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&s2C4LastRc[ucpu], 0, __ATOMIC_RELEASE);
    if (ucpu == bootCpu && __atomic_exchange_n(&s2BootInD4, 0u, __ATOMIC_ACQ_REL) != 0u) {
        __atomic_fetch_add(&s2D4Cold, 1u, __ATOMIC_RELAXED);
    }
    // If this core was a late returner after Missing timeout, retire its own bit now.
    const uint32_t bit = 1u << ucpu;
    if ((__atomic_fetch_and(&s2LateMissingMask, ~bit, __ATOMIC_ACQ_REL) & bit) != 0u) {
        if (&opd2404_s2idle_core_mask) {
            __atomic_fetch_and(&opd2404_s2idle_core_mask, ~bit, __ATOMIC_RELEASE);
        }
    }
}

struct M1Hardware {
    uint64_t savedCtl[8], savedCval[8], frequency;
    unsigned onlineMask, failedStep;
    bool ufsFullParked;

    void trace(uint16_t step, uint32_t a0, uint32_t a1, uint32_t a2, bool flushNow) {
        if (&opd2404_sleep_trace_record) {
            opd2404_sleep_trace_record(step, a0, a1, a2, flushNow);
        }
    }

    uint64_t ticks() {
        uint64_t t;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t));
        return t;
    }
    uint64_t now() {
        const uint64_t t = ticks();
        return (t / frequency)*1000000 + (t % frequency)*1000000/frequency;
    }

    // Paired capability preflight before freezing any CPU (Codex P0 #1).
    bool pairedCapabilitiesReady() const {
        if (m1Experiment < 2u) return true;
        if (!&opd2404_s2idle_gic_enter || !&opd2404_s2idle_gic_exit ||
            !&opd2404_s2idle_gic_snapshot || !&opd2404_s2idle_gic_clear_pending_spi ||
            !&armcpu_wake_core_ipi ||
            !&opd2404_s2idle_timebase_sleep || !&opd2404_s2idle_timebase_wake ||
            !&opd2404_wdt_s2idle_prepare || !&opd2404_wdt_s2idle_resume ||
            !&opd2404_wdt_s2idle_hw_verified || !&opd2404_wdt_sleep_tick_checked) {
            return false;
        }
        const bool needC4Hooks = (s2C4MaskCfg != 0u) || (m1Experiment >= 3u);
        if (needC4Hooks) {
            if (!&opd2404_cpu_prepare_deep_idle || !&opd2404_s2idle_core_hook ||
                !&opd2404_s2idle_resume_hook || !&opd2404_s2idle_core_mask ||
                !&opd2404_s2idle_enter_idle_context || !&armcpu_idle_restore_gic) {
                return false;
            }
        }
        if (m1Experiment >= 3u) {
            if (!&opd2404_bcast_sleep_irq || !&opd2404_bcast_sleep_freq ||
                !&opd2404_bcast_sleep_istatus || !&opd2404_bcast_sleep_program_masked ||
                !&opd2404_bcast_sleep_enable_output || !&opd2404_bcast_sleep_disarm_checked ||
                !&opd2404_s2idle_gic_ensure_spi_enabled || !&opd2404_s2idle_gic_disable_spi) {
                return false;
            }
        }
        return true;
    }

    bool online() {
        // Preserve short-circuiting: later drivers may not yet be suspended.
        unsigned step = 0;
        if (m1.load(onlineMask)!=255) step=1;
        else if (!gClientsReady || gClientRestoreFailed) step=2;
        else if (!__atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) || gButtonIrqRc) step=3;
        else if (!&opd2404_cpu_idle_c4_mask || opd2404_cpu_idle_c4_mask()) step=4;
        else if (!&opd2404_usb_sleep_ready || !opd2404_usb_sleep_ready()) step=5;
        else if (!&opd2404_gpu_sleep_ready || !opd2404_gpu_sleep_ready()) step=6;
        else if (!&opd2404_gop_asleep || !opd2404_gop_asleep()) step=7;
        else if (!&opd2404_ufs_sleep_ready || !opd2404_ufs_sleep_ready()) step=8;
        else if (!__atomic_load_n(&opd2404_sleep_ready,__ATOMIC_ACQUIRE) || !gRtcAvailable) step=9;
        else if (!&opd2404_m1_launch || !&opd2404_m1_platform || !&opd2404_m1_ufs ||
                 !&opd2404_m1_timer_ready) step=10;
        else if (!pairedCapabilitiesReady()) step=11;
        else if (__atomic_load_n(&s2LateMissingMask, __ATOMIC_ACQUIRE) != 0u) step=12;
        m1.set(failedStep,step);
        return step==0;
    }
    bool launch(unsigned cpu, unsigned gen) { return opd2404_m1_launch(cpu,gen); }
    void poll(bool frozen) {
        if (frozen) __asm__ volatile("yield" ::: "memory");
        else IOSleep(1);
    }
    bool freeze(unsigned cpu) {
        const boolean_t was = ml_set_interrupts_enabled(FALSE);
        if (!was || ml_get_cpu_number_local()!=cpu || !opd2404_m1_timer_ready(cpu)) {
            ml_set_interrupts_enabled(was);
            return false;
        }
        __asm__ volatile("mrs %0, cntv_ctl_el0\n\tmrs %1, cntv_cval_el0\n\tmsr cntv_ctl_el0,xzr\n\tisb"
                         : "=r"(savedCtl[cpu]), "=r"(savedCval[cpu]) :: "memory");
        return true;
    }
    void restore(unsigned cpu) {
        // Shift saved pre-sleep CNTV_CVAL_EL0 ONLY by the delta settled for THIS
        // generation so an aborted freeze/quiesce/hold cycle can never re-apply
        // a previous generation's sleep duration.
        const uint32_t curGen = m1.load(m1.generation);
        const uint32_t deltaGen = __atomic_load_n(&s2DeltaGen, __ATOMIC_ACQUIRE);
        const uint64_t rawDelta = (curGen != 0u && deltaGen == curGen)
            ? __atomic_load_n(&s2SleepCntvctDelta, __ATOMIC_ACQUIRE)
            : 0ULL;
        const uint64_t shiftedCval = pad_s2wake::shiftCvalBySleepDelta(savedCval[cpu], rawDelta);
        __asm__ volatile("msr cntv_cval_el0,%0\n\tmsr cntv_ctl_el0,%1\n\tisb"
                         :: "r"(shiftedCval), "r"(savedCtl[cpu]&3u) : "memory");
        if (&opd2404_s2idle_resync_timer) {
            opd2404_s2idle_resync_timer();
        }
        ml_set_interrupts_enabled(TRUE);
    }
    bool pending() {
        uint64_t id;
        __asm__ volatile("mrs %0,icc_hppir1_el1" : "=r"(id));
        return (id & 0xffffffu) < 1020; // leave every line pending for its normal driver
    }
    uint32_t pendingIntid() {
        uint64_t id;
        __asm__ volatile("mrs %0,icc_hppir1_el1" : "=r"(id));
        return static_cast<uint32_t>(id & 0xffffffu);
    }
    void idle(unsigned, uint64_t end) {
        uint64_t t = now();
        if (t>=end) return;
        uint64_t us=end-t;
        if (us>2000) us=2000;
        uint64_t limit=ticks() + (frequency*us+999999)/1000000;
        __asm__ volatile("msr cntv_cval_el0,%0\n\tmsr cntv_ctl_el0,%1\n\tisb\n\tdsb sy\n\twfi\n\tisb\n\tmsr cntv_ctl_el0,xzr\n\tisb"
                         :: "r"(limit),"r"(1ull) : "memory");
    }
    bool quiesce() { return opd2404_m1_platform(true); }
    bool activate() { return opd2404_m1_platform(false); }
    bool hold() {
        ufsFullParked = false;
        if (m1Experiment >= 2u && s2UseUfsPark && &opd2404_ufs_sleep_park) {
            if (!opd2404_ufs_sleep_park()) return false;
            ufsFullParked = true;
            return true;
        }
        return opd2404_m1_ufs(true);
    }
    bool thaw() {
        if (ufsFullParked) {
            ufsFullParked = false;
            return &opd2404_ufs_sleep_unpark && opd2404_ufs_sleep_unpark();
        }
        return opd2404_m1_ufs(false);
    }
    void signal() { __asm__ volatile("dsb ish\n\tsev" ::: "memory"); }

    static inline void muteLocalCntvRegs() {
        const uint64_t maxCval = UINT64_MAX;
        const uint64_t maskCtl = 2ULL;
        __asm__ volatile("msr cntv_cval_el0, %0\n\tmsr cntv_ctl_el0, %1\n\tisb"
                         :: "r"(maxCval), "r"(maskCtl) : "memory");
    }

    // Reverse-unwind strictly the resources acquired by this generation.
    void unwindWaitSetup() {
        if (s2TimebasePaused) {
            const uint64_t nowCnt = ticks();
            const uint64_t rawDelta = (nowCnt > s2SleepStartCntvct) ? (nowCnt - s2SleepStartCntvct) : 0ULL;
            __atomic_store_n(&s2SleepCntvctDelta, rawDelta, __ATOMIC_RELEASE);
            __atomic_store_n(&s2DeltaGen, m1.load(m1.generation), __ATOMIC_RELEASE);
            const uint64_t delta = opd2404_s2idle_timebase_wake();
            __atomic_store_n(&s2TimebaseDeltaTicks, delta, __ATOMIC_RELEASE);
            s2TimebasePaused = 0u;
        }
        if (s2RtcArmed) {
            opd2404_sleep_rtc_disarm();
            s2RtcArmed = 0u;
            gRtcArmed = false;
        }
        if (s2GicMasked && s2BcastTouched) {
            if (&opd2404_bcast_sleep_disarm_checked) {
                (void)opd2404_bcast_sleep_disarm_checked();
            } else if (&opd2404_bcast_sleep_disarm) {
                opd2404_bcast_sleep_disarm();
            }
            if (s2BcastIrqActive && &opd2404_s2idle_gic_disable_spi) {
                (void)opd2404_s2idle_gic_disable_spi(s2BcastIrqActive);
            }
            s2BcastTouched = false;
        }
        if (s2GicMasked) {
            if (!opd2404_s2idle_gic_exit()) {
                s2GicExitFailed = true;
            }
            s2GicMasked = 0u;
            s2Ppi27Muted = false;
        }
        if (s2TlmmMasked && gTlmm) {
            for (uint32_t i = 0; i < kGpioCount; ++i) {
                if (!pinUsable(i)) continue;
                if (gAsleepIntrCfg[i] != gSavedIntrCfg[i]) {
                    *tlmmReg(i, kRegIntrCfg) = gSavedIntrCfg[i];
                }
            }
            __asm__ volatile("dsb sy" ::: "memory");
            s2TlmmMasked = 0u;
        }
        if (s2WdtPaused) {
            opd2404_wdt_s2idle_resume();
            s2WdtPaused = 0u;
        }
    }

    // --- Option C Transactional Prepare ---
    bool prepareWait() {
        if (m1Experiment < 2u) return true;
        __atomic_store_n(&gWakeSource, kWakeNone, __ATOMIC_RELEASE);
        __atomic_store_n(&gChargerOnlineAtSleep, readChargerOnline() ? 1U : 0U, __ATOMIC_RELEASE);
        __atomic_store_n(&s2LastWakeIntid, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s2InC4Mask, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s2BootInD4, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s2TimebaseDeltaTicks, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&s2SleepCntvctDelta, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&s2DeltaGen, 0u, __ATOMIC_RELEASE);
        s2SleepStartCntvct = 0ULL;
        s2GicMasked = 0u;
        s2TlmmMasked = 0u;
        s2WdtPaused = 0u;
        s2RtcArmed = 0u;
        s2TimebasePaused = 0u;
        s2Ppi27Muted = false;
        s2BcastTouched = false;
        s2GicExitFailed = false;
        __atomic_store_n(&s2PrepFailStep, 0u, __ATOMIC_RELEASE);
        s2WifiWakeArmed = (&opd2404_wifi_wow_wake_armed && opd2404_wifi_wow_wake_armed()) ? 1u : 0u;
        s2WifiWakeIntid = (&opd2404_wifi_wow_wake_intid) ? opd2404_wifi_wow_wake_intid() : 0u;
        s2WifiGpio96Baseline = 0u;

        // Check if user already pressed the power button during the SystemWillSleep ->
        // IOCPUSleepKernel handoff window (~6.6s) or is currently holding the key.
        // Atomically consume gPendingWakePressEpoch so a DarkWake re-entry without a new
        // kIOMessageSystemWillSleep can never re-trigger on a stale press.
        const uint32_t curEpoch = __atomic_load_n(&gSleepEpoch, __ATOMIC_ACQUIRE);
        uint32_t expectedEpoch = curEpoch;
        const bool entryPress = (curEpoch != 0u) &&
            __atomic_compare_exchange_n(&gPendingWakePressEpoch, &expectedEpoch, 0U,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        const bool livePress = (&opd2404_power_button_pressed_raw && opd2404_power_button_pressed_raw() != 0) ||
                               (&opd2404_power_button_irq_latched && opd2404_power_button_irq_latched());
        if (entryPress || livePress) {
            if (gButtonIrqRc == 0) (void)opd2404_power_button_irq_clear();
            __atomic_store_n(&gWakeSource, kWakePower, __ATOMIC_RELEASE);
            __atomic_store_n(&s2LastWakeIntid, kSpmiPeriphIntid, __ATOMIC_RELEASE);
            __atomic_fetch_add(&gPowerWakes, 1U, __ATOMIC_RELAXED);
            if (&opd2404_power_button_swallow) opd2404_power_button_swallow();
            return false;
        }

        // Single-consume generation-scoped Wi-Fi WoW handoff check (B-P0-1 / B-P0-3):
        // Catch MSI wake latched during SystemWillSleep -> IOCPUSleepKernel (whether the
        // worker already consumed gWowWakeTriggered into gPendingWifiWakeEpoch or has not
        // yet run), as well as a WAKE# GPIO 96 1->0 transition after gateIn verified high.
        uint32_t expectedWifiEpoch = curEpoch;
        const bool entryWifiEpoch = (curEpoch != 0u) &&
            __atomic_compare_exchange_n(&gPendingWifiWakeEpoch, &expectedWifiEpoch, 0U,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        const bool entryWifiTriggered = (&opd2404_wifi_wow_wake_triggered && opd2404_wifi_wow_wake_triggered());
        const bool entryWifiGpio96 = (s2WifiWakeArmed != 0u) && gTlmm &&
                                     ((*tlmmReg(kWifiWakeGpio, kRegIo) & 1U) == 0U);
        if (entryWifiEpoch || entryWifiTriggered || entryWifiGpio96) {
            if (entryWifiGpio96) {
                *tlmmReg(kWifiWakeGpio, kRegIntrStatus) = 0U;
                __asm__ volatile("dsb sy" ::: "memory");
                if (&opd2404_wifi_wow_note_gpio96_wake) opd2404_wifi_wow_note_gpio96_wake();
                __atomic_fetch_add(&s2Gpio96Wakes, 1u, __ATOMIC_RELAXED);
            }
            __atomic_fetch_add(&s2WifiWakes, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gWakeSource, kWakeWifi, __ATOMIC_RELEASE);
            __atomic_store_n(&s2LastWakeIntid,
                             entryWifiGpio96 ? kTlmmSummaryIntid : s2WifiWakeIntid,
                             __ATOMIC_RELEASE);
            return false;
        }
        if (s2WifiWakeArmed && gTlmm) {
            s2WifiGpio96Baseline = (*tlmmReg(kWifiWakeGpio, kRegIo) & 1U);
        }

        // Validate C4/D4 cold-reset trampoline when C4/D4 is requested.
        uint64_t pa = 0;
        if ((s2C4MaskCfg != 0u || m1Experiment >= 3u) && &opd2404_cpu_prepare_deep_idle) {
            pa = opd2404_cpu_prepare_deep_idle();
            if (pa == 0ULL && m1Experiment >= 3u) {
                __atomic_store_n(&s2PrepFailStep, 1u, __ATOMIC_RELEASE);
                return false;
            }
        }
        __atomic_store_n(&s2ResetEntryPa, pa, __ATOMIC_RELEASE);
        if (pa != 0ULL) {
            __atomic_store_n(&opd2404_s2idle_core_mask, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&opd2404_s2idle_resume_hook, &s2IdleResumeHook, __ATOMIC_RELEASE);
            __atomic_store_n(&opd2404_s2idle_core_hook, &s2IdleCoreHook, __ATOMIC_RELEASE);
        }

        // Resolve broadcast timer SPI + MMIO frequency. Require the full checked
        // masked-program / enable / disarm / GIC contract before muting PPI 27.
        s2BcastIrqActive = (&opd2404_bcast_sleep_irq) ? opd2404_bcast_sleep_irq() : 0u;
        s2BcastFreqHz = (&opd2404_bcast_sleep_freq) ? opd2404_bcast_sleep_freq() : 0ULL;
        const bool haveBcast = (s2BcastIrqActive == kBcastVirtIntid || s2BcastIrqActive == kBcastPhysIntid) &&
                               (s2BcastFreqHz >= 1000000ULL && s2BcastFreqHz <= 1000000000ULL) &&
                               &opd2404_bcast_sleep_istatus && &opd2404_bcast_sleep_program_masked &&
                               &opd2404_bcast_sleep_enable_output && &opd2404_bcast_sleep_disarm_checked &&
                               &opd2404_s2idle_gic_clear_pending_spi &&
                               &opd2404_s2idle_gic_ensure_spi_enabled && &opd2404_s2idle_gic_disable_spi;
        if (!haveBcast) {
            s2BcastIrqActive = 0u;
            s2BcastFreqHz = 0ULL;
            if (m1Experiment >= 3u) {
                __atomic_store_n(&s2PrepFailStep, 2u, __ATOMIC_RELEASE);
                return false;
            }
        }

        // Pause ONLY Layer 1 software timer WDT; keep Gunyah + PMIC hardware WDT armed.
        opd2404_wdt_s2idle_prepare();
        s2WdtPaused = 1u;

        // Arm TLMM Hall GPIO 66 (dual-edge) + optional GPIO 96 (WCN7850 WAKE#, falling/low).
        if (gTlmm) {
            const uint32_t curHall = readHallRaw();
            __atomic_store_n(&gHallRawAtSleep, curHall, __ATOMIC_RELEASE);
            for (uint32_t i = 0; i < kGpioCount; ++i) {
                if (!pinUsable(i)) continue;
                const uint32_t cfg = *tlmmReg(i, kRegIntrCfg);
                gSavedIntrCfg[i] = cfg;
                if (i == kHallGpio) {
                    gAsleepIntrCfg[i] = (cfg & ~(kIntrDetectMask | kIntrTargetMask | kIntrPolHigh)) |
                                        kIntrEnable | kIntrDetectDual | kIntrRawStatus | kIntrTargetApps;
                } else if (i == kWifiWakeGpio && s2WifiWakeArmed) {
                    gAsleepIntrCfg[i] = (cfg & ~(kIntrDetectMask | kIntrTargetMask | kIntrPolHigh)) |
                                        kIntrEnable | (2U << 2) | kIntrRawStatus | kIntrTargetApps;
                } else {
                    gAsleepIntrCfg[i] = cfg & ~kIntrEnable;
                }
                if (gAsleepIntrCfg[i] != cfg) {
                    *tlmmReg(i, kRegIntrCfg) = gAsleepIntrCfg[i];
                }
            }
            *tlmmReg(kHallGpio, kRegIntrStatus) = 0U;
            if (s2WifiWakeArmed) *tlmmReg(kWifiWakeGpio, kRegIntrStatus) = 0U;
            __asm__ volatile("dsb sy" ::: "memory");
            s2TlmmMasked = 1u;
        }

        // Transactional GIC setup:
        //   - Migrate 513 (Power), 240 (Hall), optional 173 (WoW) to bootCpu MPIDR!
        //   - Leave IPCC (261) MASKED during S2idle: non-MPROC IPCC channels can hold
        //     INTID 261 level-high (causing 16x 0us storm exits); APSS MPROC doorbells
        //     are still drained on sleep entry, exit, and each 10s maintenance WDT tick.
        //   - When CNTBase0 broadcast timer is verified, mute PPI 27 & PMU 23 in bootCpu GICR!
        uint32_t wakeList[8] = {};
        uint8_t  wakePrios[8] = {};
        uint32_t wakeCount = 0;
        wakeList[wakeCount] = kSpmiPeriphIntid;  wakePrios[wakeCount++] = 0x40U; // 513: Power/RTC/Chg
        wakeList[wakeCount] = kTlmmSummaryIntid; wakePrios[wakeCount++] = 0x40U; // 240: Hall/GPIO96
        if (s2WifiWakeArmed && s2WifiWakeIntid >= 32u && s2WifiWakeIntid < 1020u) {
            wakeList[wakeCount] = s2WifiWakeIntid; wakePrios[wakeCount++] = 0x40U; // 173: WoW MSI
        }
        const uint32_t bootCpu = __atomic_load_n(&s2BootCpu, __ATOMIC_ACQUIRE);
        muteLocalCntvRegs();
        const bool wantMutePpi27 = haveBcast;
        if (!opd2404_s2idle_gic_enter(bootCpu, wakeList, wakePrios, wakeCount,
                                      s2BcastIrqActive, wantMutePpi27)) {
            __atomic_store_n(&s2PrepFailStep, 3u, __ATOMIC_RELEASE);
            unwindWaitSetup();
            return false;
        }
        s2GicMasked = 1u;
        s2Ppi27Muted = wantMutePpi27;

        drainDoorbells();
        const bool hwWdtOk = opd2404_wdt_s2idle_hw_verified();
        if (gRtcAvailable) {
            s2RtcArmed = opd2404_sleep_rtc_arm() ? 1u : 0u;
            gRtcArmed = (s2RtcArmed != 0u);
        }
        // Require at least one verified independent hardware rescue (PMK8550 40s
        // PMIC WDT / Gunyah 28s WDT verified, or PMIC RTC alarm armed) before
        // entering M2/M3 deep states. Do not hard-require s2RtcArmed alone since
        // OPD2404 UEFI/PMIC RTC alarm ownership is unavailable on this board.
        if (!hwWdtOk && !s2RtcArmed) {
            __atomic_store_n(&s2PrepFailStep, 4u, __ATOMIC_RELEASE);
            unwindWaitSetup();
            return false;
        }
        s2SleepStartCntvct = ticks();
        opd2404_s2idle_timebase_sleep();
        s2TimebasePaused = 1u;
        __atomic_fetch_add(&s2Cycles, 1u, __ATOMIC_RELAXED);
        return true;
    }

    void secondaryWait(unsigned cpu) {
        if (m1Experiment < 2u) {
            while (m1.load(m1.phase) < pad_m1::Releasing) {
                if (pending()) m1.set(m1.abort, 1);
                idle(cpu, now() + 2000);
            }
            return;
        }
        const uint32_t bit = 1u << cpu;
        const bool allowC4 = ((s2C4MaskCfg & bit) != 0u) &&
                             (__atomic_load_n(&s2ResetEntryPa, __ATOMIC_ACQUIRE) != 0ULL) &&
                             &opd2404_s2idle_enter_idle_context && &opd2404_s2idle_core_mask;
        unsigned c4Errors = 0;
        unsigned warmStreak = 0;
        s2DrainSecondaryLocalIrqs();
        while (m1.load(m1.phase) < pad_m1::Releasing) {
            if (allowC4 && c4Errors < 3u && warmStreak < 4u) {
                const uint32_t coldBefore = __atomic_load_n(&s2C4Cold[cpu], __ATOMIC_RELAXED);
                __atomic_fetch_or(&opd2404_s2idle_core_mask, bit, __ATOMIC_RELEASE);
                opd2404_s2idle_enter_idle_context();
                __atomic_fetch_and(&opd2404_s2idle_core_mask, ~bit, __ATOMIC_RELEASE);
                if (__atomic_load_n(&s2C4Cold[cpu], __ATOMIC_RELAXED) != coldBefore) {
                    warmStreak = 0;
                } else {
                    ++warmStreak;
                    s2DrainSecondaryLocalIrqs();
                    if (warmStreak == 4u) {
                        __atomic_fetch_add(&s2SecWfiFallbacks, 1u, __ATOMIC_RELAXED);
                    }
                }
                if (__atomic_load_n(&s2C4LastRc[cpu], __ATOMIC_ACQUIRE) != 0) {
                    ++c4Errors;
                }
            } else {
                // Quiet WFI fallback until boot CPU wakes this core via SGI 0 / SPI-IPI.
                s2DrainSecondaryLocalIrqs();
                if (pending()) {
                    // An unexpected SPI landed on a secondary core despite migration:
                    // signal boot CPU via m1.abort instead of spinning blindly!
                    const uint32_t pid = pendingIntid();
                    if (pid >= 32u && pid < 1020u) {
                        m1.set(m1.abort, 1u);
                    }
                    IODelay(200);
                    __asm__ volatile("yield" ::: "memory");
                } else {
                    __asm__ volatile("dsb sy\n\twfi\n\tisb" ::: "memory");
                }
            }
        }
    }

    // Kernel adapter passed into pad_s2wake::runWaitLoop().
    struct BootWaitOps {
        M1Hardware &hw;
        unsigned boot;
        uint32_t bcastIrq;
        uint64_t bcastFreq;
        bool bootCanC4;
        bool useBcastForWfi;
        unsigned bootC4Errors = 0;
        unsigned bootWarmStreak = 0;

        uint64_t nowUs() { return hw.now(); }
        bool abortRequested() { return m1.load(m1.abort) != 0u; }

        void captureSnapshot(pad_s2wake::Snapshot &snap) {
            snap.nowUs = hw.now();
            snap.hppir = hw.pendingIntid();
            const uint32_t spis[5] = {
                kSpmiPeriphIntid,
                kTlmmSummaryIntid,
                0u, // INTID 261 (IPCC) is intentionally masked during S2idle
                (s2WifiWakeArmed && s2WifiWakeIntid >= 32u) ? s2WifiWakeIntid : 0u,
                bcastIrq,
            };
            uint32_t pm = 0, am = 0, rp = 0;
            if (opd2404_s2idle_gic_snapshot(boot, spis, 5u, &pm, &am, &rp)) {
                snap.gicdPendMask = pm;
                snap.gicdActMask = am;
                snap.gicrPend = rp;
            }
            snap.bcastIstatus = (bcastIrq >= 32u && &opd2404_bcast_sleep_istatus)
                                ? opd2404_bcast_sleep_istatus() : false;
            // Unconditionally inspect real power-button hardware latch & raw pin.
            snap.ponLatched = (gButtonIrqRc == 0 && &opd2404_power_button_irq_latched)
                              ? opd2404_power_button_irq_latched() : false;
            snap.ponRaw = (&opd2404_power_button_pressed_raw)
                          ? (opd2404_power_button_pressed_raw() != 0) : false;
            // Unconditionally inspect Hall lid state transition (0 -> 1 = opened).
            if (gTlmm) {
                const uint32_t curHall = readHallRaw();
                const uint32_t prevHall = __atomic_load_n(&gHallRawAtSleep, __ATOMIC_ACQUIRE);
                if (curHall != 0U && prevHall == 0U) {
                    IODelay(250);
                    if (readHallRaw() != 0U) {
                        snap.hallOpened = true;
                    }
                } else if (curHall != prevHall) {
                    IODelay(250);
                    if (readHallRaw() == curHall) {
                        __atomic_store_n(&gHallRawAtSleep, curHall, __ATOMIC_RELEASE);
                    }
                }
            }
            // Wi-Fi WoW wake sources (only when armed; GPIO 96 requires high baseline).
            if (s2WifiWakeArmed) {
                if (gTlmm && s2WifiGpio96Baseline == 1u) {
                    const uint32_t sts96 = *tlmmReg(kWifiWakeGpio, kRegIntrStatus) & 1U;
                    const uint32_t io96  = *tlmmReg(kWifiWakeGpio, kRegIo) & 1U;
                    snap.wifiGpio96 = (sts96 != 0U || io96 == 0U);
                }
                if (((snap.gicdPendMask & pad_s2wake::kBitWifi) != 0u || snap.hppir == s2WifiWakeIntid) &&
                    &opd2404_wifi_wow_check_and_clear_msi) {
                    snap.wifiMsiPending = opd2404_wifi_wow_check_and_clear_msi();
                }
            }
            // Charger plug edge check when SPI 513 is pending.
            if ((snap.gicdPendMask & pad_s2wake::kBitPower) != 0u || snap.hppir == kSpmiPeriphIntid) {
                const uint32_t chgBefore = __atomic_load_n(&gChargerOnlineAtSleep, __ATOMIC_ACQUIRE);
                int rawOnline = 0;
                if (&opd2404_sleep_usbin_online_raw && opd2404_sleep_usbin_online_raw(&rawOnline)) {
                    const bool chgNow = (rawOnline != 0);
                    if (chgNow != (chgBefore != 0u)) {
                        int confirm = 0;
                        bool sampled = false;
                        for (unsigned i = 0; i < 3u && !sampled; ++i) {
                            IODelay(500);
                            sampled = opd2404_sleep_usbin_online_raw(&confirm);
                        }
                        if (!sampled || (confirm != 0) == chgNow) {
                            __atomic_store_n(&gChargerOnlineAtSleep, chgNow ? 1U : 0U, __ATOMIC_RELEASE);
                            if (!chgBefore && chgNow) snap.chargerPlugged = true;
                        }
                    }
                }
            }
            snap.rtcFired = (s2RtcArmed != 0u) && opd2404_sleep_rtc_fired();
        }

        void ackPowerWake() {
            __atomic_fetch_add(&gButtonIrqs, 1U, __ATOMIC_RELAXED);
            if (gButtonIrqRc == 0) (void)opd2404_power_button_irq_clear();
            __atomic_store_n(&gWakeSource, kWakePower, __ATOMIC_RELEASE);
        }
        void ackHallWake() {
            if (gTlmm) {
                *tlmmReg(kHallGpio, kRegIntrStatus) = 0U;
                __asm__ volatile("dsb sy" ::: "memory");
                __atomic_store_n(&gHallRawAtSleep, 1U, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&gWakeSource, kWakeHall, __ATOMIC_RELEASE);
        }
        void ackWifiWake(bool gpio96, bool) {
            if (gpio96 && gTlmm) {
                *tlmmReg(kWifiWakeGpio, kRegIntrStatus) = 0U;
                __asm__ volatile("dsb sy" ::: "memory");
                if (&opd2404_wifi_wow_note_gpio96_wake) opd2404_wifi_wow_note_gpio96_wake();
                __atomic_fetch_add(&s2Gpio96Wakes, 1u, __ATOMIC_RELAXED);
            }
            __atomic_fetch_add(&s2WifiWakes, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&gWakeSource, kWakeWifi, __ATOMIC_RELEASE);
        }
        void ackChargerWake() {
            __atomic_store_n(&gWakeSource, kWakeCharger, __ATOMIC_RELEASE);
        }
        pad_s2wake::BcastClearStatus clearBcastTimer() {
            // Evidence-proven source-first + preemption-safe ack/EOI sequence:
            //   1. Mask CNTBase0 output (CTL=2), push CVAL to UINT64_MAX, verify CTL readback
            //   2. On SM8650 (Gunyah vGIC/PDC), GICD_ICPENDR cannot clear hardware-forwarded
            //      SPI 38/40 pending state (proven by s2_diag #49-#50: fl=0x12 after 25x ICPENDR).
            //      Complete one IAR1/EOIR1 cycle ONLY when HPPIR1 == bcastIrq (wake SPIs at 0x40
            //      outrank bcastIrq at 0x80). If another IRQ preempts, EOI it and return Preempted
            //      so runWaitLoop() immediately re-scans real wake sources without losing the event.
            //   3. Disable SPI in GICD_ICENABLER, wait RWP, clear ICPENDR, verify pending==0 & active==0.
            s2RecordDiag(kDiagBeforeDisarm, static_cast<uint8_t>(boot), 0, false);
            const bool disarmOk = (&opd2404_bcast_sleep_disarm_checked)
                ? opd2404_bcast_sleep_disarm_checked()
                : false;
            s2RecordDiag(kDiagAfterDisarm, static_cast<uint8_t>(boot), disarmOk ? 0 : -1, false);
            if (!disarmOk) {
                s2RecordDiag(kDiagDisarmFail, static_cast<uint8_t>(boot), -1, true);
                return pad_s2wake::kBcastClearFailed;
            }
            if (bcastIrq >= 32u) {
                const uint32_t topId = hw.pendingIntid();
                if (topId == bcastIrq) {
                    uint64_t iar = 0;
                    __asm__ volatile("mrs %0, icc_iar1_el1\n\tisb" : "=r"(iar));
                    const uint32_t ackId = static_cast<uint32_t>(iar & 0xffffffu);
                    if (ackId < 1020u) {
                        __asm__ volatile("msr icc_eoir1_el1, %0\n\tisb" :: "r"(iar) : "memory");
                    }
                    if (ackId < 1020u && ackId != bcastIrq) {
                        s2RecordDiag(kDiagAfterGicDis, static_cast<uint8_t>(boot),
                                     static_cast<int32_t>(ackId), true);
                        return pad_s2wake::kBcastClearPreempted;
                    }
                } else if (topId < 1020u) {
                    return pad_s2wake::kBcastClearPreempted;
                }
                const bool gicOk = (&opd2404_s2idle_gic_disable_spi)
                    ? opd2404_s2idle_gic_disable_spi(bcastIrq)
                    : false;
                s2RecordDiag(kDiagAfterGicDis, static_cast<uint8_t>(boot), gicOk ? 0 : -2, false);
                if (!gicOk) {
                    s2RecordDiag(kDiagDisarmFail, static_cast<uint8_t>(boot), -2, true);
                    return pad_s2wake::kBcastClearFailed;
                }
            }
            return pad_s2wake::kBcastClearOk;
        }
        void rearmRtc() {
            ++gAlarmTicks;
            s2RtcArmed = opd2404_sleep_rtc_arm() ? 1u : 0u;
            gRtcArmed = (s2RtcArmed != 0u);
        }
        void drainIpcc() {
            drainDoorbells();
            if (&opd2404_s2idle_gic_clear_pending_spi) {
                opd2404_s2idle_gic_clear_pending_spi(kIpccIntid);
            }
        }
        uint32_t drainOneSgi() {
            uint64_t iar = 0;
            __asm__ volatile("mrs %0, icc_iar1_el1\n\tisb" : "=r"(iar));
            const uint32_t ackId = static_cast<uint32_t>(iar & 0xffffffu);
            if (ackId < 1020u) {
                __asm__ volatile("msr icc_eoir1_el1, %0\n\tisb" :: "r"(iar) : "memory");
            }
            return ackId;
        }
        void muteLocalCntv() {
            muteLocalCntvRegs();
        }
        void clearSpuriousSpi(uint32_t id) {
            if (id == kTlmmSummaryIntid && gTlmm) {
                *tlmmReg(kHallGpio, kRegIntrStatus) = 0U;
                __asm__ volatile("dsb sy" ::: "memory");
            }
            if (&opd2404_s2idle_gic_clear_pending_spi) {
                opd2404_s2idle_gic_clear_pending_spi(id);
            }
        }
        bool petWatchdogs() {
            drainDoorbells();
            return opd2404_wdt_sleep_tick_checked();
        }

        bool armBcastQuantum(uint64_t stepUs) {
            s2BcastTouched = true;
            s2RecordDiag(kDiagBeforeArm, static_cast<uint8_t>(boot), 0, false);
            const uint64_t bcastTicks = (bcastFreq * stepUs + 999999ULL) / 1000000ULL;
            if (!opd2404_bcast_sleep_program_masked(bcastTicks)) {
                (void)opd2404_bcast_sleep_disarm_checked();
                (void)opd2404_s2idle_gic_disable_spi(bcastIrq);
                s2RecordDiag(kDiagArmFail, static_cast<uint8_t>(boot), -1, true);
                return false;
            }
            opd2404_s2idle_gic_clear_pending_spi(bcastIrq);
            if (!opd2404_s2idle_gic_ensure_spi_enabled(bcastIrq, boot)) {
                (void)opd2404_bcast_sleep_disarm_checked();
                (void)opd2404_s2idle_gic_disable_spi(bcastIrq);
                s2RecordDiag(kDiagArmFail, static_cast<uint8_t>(boot), -2, true);
                return false;
            }
            if (!opd2404_bcast_sleep_enable_output()) {
                (void)opd2404_bcast_sleep_disarm_checked();
                (void)opd2404_s2idle_gic_disable_spi(bcastIrq);
                s2RecordDiag(kDiagArmFail, static_cast<uint8_t>(boot), -3, true);
                return false;
            }
            s2RecordDiag(kDiagAfterArm, static_cast<uint8_t>(boot), 0, false);
            return true;
        }

        bool sleepQuantum(uint64_t stepUs) {
            // 1. M3a / M3b boot C4/D4 path (only when experiment >= 3 and healthy).
            if (bootCanC4 && bootC4Errors < 3u && bootWarmStreak < 4u) {
                if (!armBcastQuantum(stepUs)) {
                    return false;
                }
                muteLocalCntvRegs();
                const uint32_t bootBit = 1u << boot;
                const uint32_t coldBefore = __atomic_load_n(&s2C4Cold[boot], __ATOMIC_RELAXED);
                __atomic_fetch_or(&opd2404_s2idle_core_mask, bootBit, __ATOMIC_RELEASE);
                opd2404_s2idle_enter_idle_context();
                __atomic_fetch_and(&opd2404_s2idle_core_mask, ~bootBit, __ATOMIC_RELEASE);
                const int32_t lastRc = __atomic_load_n(&s2C4LastRc[boot], __ATOMIC_ACQUIRE);
                if (lastRc != 0) {
                    ++bootC4Errors;
                }
                if (__atomic_load_n(&s2C4Cold[boot], __ATOMIC_RELAXED) != coldBefore) {
                    bootWarmStreak = 0;
                } else if (++bootWarmStreak == 4u) {
                    __atomic_fetch_add(&s2BootWfiFallbacks, 1u, __ATOMIC_RELAXED);
                }
                s2RecordDiag(kDiagAfterReturn, static_cast<uint8_t>(boot), lastRc, false);
                // Leave CNTBase0 ISTATUS intact for captureSnapshot() at top of loop;
                // captureSnapshot() runs BEFORE clearBcastTimer()!
                return true;
            }

            // 2. Option C preferred WFI path: use CNTBase0 (SPI 38/40) while PPI 27 stays muted!
            if (useBcastForWfi) {
                if (!armBcastQuantum(stepUs)) {
                    return false;
                }
                __asm__ volatile("dsb sy\n\twfi\n\tisb" ::: "memory");
                s2RecordDiag(kDiagAfterReturn, static_cast<uint8_t>(boot), 0, false);
                return true;
            }

            // 3. Hard guard: NEVER fall into local CNTV WFI while GICR PPI 27 is muted.
            if (s2Ppi27Muted) {
                return false;
            }

            // 4. Fallback when CNTBase0 is unavailable (only reached when s2Ppi27Muted == false):
            //    bounded local CNTV WFI.
            const uint64_t archTicks = (hw.frequency * stepUs + 999999ULL) / 1000000ULL;
            const uint64_t limit = hw.ticks() + archTicks;
            const uint64_t maxCvalWfi = UINT64_MAX;
            const uint64_t maskCtlWfi = 2ULL;
            __asm__ volatile("msr cntv_cval_el0,%0\n\tmsr cntv_ctl_el0,%1\n\tisb\n\tdsb sy\n\twfi\n\tisb\n\tmsr cntv_cval_el0,%2\n\tmsr cntv_ctl_el0,%3\n\tisb"
                             :: "r"(limit), "r"(1ULL), "r"(maxCvalWfi), "r"(maskCtlWfi) : "memory");
            return true;
        }
    };

    unsigned bootWait(unsigned boot, unsigned ms, uint64_t *waitedUs) {
        if (m1Experiment < 2u) return pad_m1::None; // fall back to original M1 loop
        const bool haveBcast = (s2BcastIrqActive == kBcastVirtIntid || s2BcastIrqActive == kBcastPhysIntid) &&
                               (s2BcastFreqHz >= 1000000ULL);
        const bool bootCanC4 = (m1Experiment >= 3u) && haveBcast &&
                               (__atomic_load_n(&s2ResetEntryPa, __ATOMIC_ACQUIRE) != 0ULL) &&
                               &opd2404_s2idle_enter_idle_context && &opd2404_s2idle_core_mask;
        BootWaitOps ops{*this, boot, s2BcastIrqActive, s2BcastFreqHz, bootCanC4, haveBcast && s2Ppi27Muted};

        pad_s2wake::Config cfg{};
        cfg.bootCpu = boot;
        cfg.ms = ms;
        cfg.rescueSec = s2RescueSec;
        cfg.powerIntid = kSpmiPeriphIntid;
        cfg.hallIntid = kTlmmSummaryIntid;
        cfg.ipccIntid = 0u; // IPCC (261) masked in GICD during S2idle; drained on 10s WDT ticks
        cfg.wifiIntid = s2WifiWakeIntid;
        cfg.bcastIntid = s2BcastIrqActive;
        cfg.wifiWakeArmed = (s2WifiWakeArmed != 0u);
        cfg.mutePpi27 = s2Ppi27Muted;

        pad_s2wake::Stats st{};
        const unsigned reason = pad_s2wake::runWaitLoop(ops, cfg, st);

        __atomic_store_n(&s2LastWakeIntid, st.lastWakeIntid, __ATOMIC_RELEASE);
        __atomic_fetch_add(&s2WakeDirectIrq, st.wakeDirectIrq, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s2WakeLatchFallback, st.wakeLatchFallback, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s2MaintTicks, st.maintTicks, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s2BcastTicks, st.bcastTicks, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s2Ppi27Ticks, st.ppi27Ticks, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s2SpuriousIrqs, st.spuriousIrqs, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s2SecLocalDrains, st.sgiDrains, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s2IpccDrains, st.ipccDrains, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s2StormExits, st.stormExits, __ATOMIC_RELAXED);
        if (st.stormExits != 0u) {
            __atomic_store_n(&s2LastStormIntid, st.lastStormIntid, __ATOMIC_RELEASE);
        }
        __atomic_fetch_add(&s2RescueExits, st.rescueExits, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s2WdtErrors, st.wdtErrors, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s2TotalQuantums, st.totalQuantums, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s2QuantumFails, st.quantumFails, __ATOMIC_RELAXED);
        if (reason == pad_m1::Fault) {
            __atomic_store_n(&s2LastFaultReason, static_cast<uint32_t>(st.reason), __ATOMIC_RELEASE);
        }
        __atomic_store_n(&s2LastQuantumUs, st.lastQuantumUs, __ATOMIC_RELEASE);
        __atomic_store_n(&s2LastPreClearHppir, st.lastPreClearHppir, __ATOMIC_RELEASE);
        __atomic_store_n(&s2LastPreClearPend, st.lastPreClearPend, __ATOMIC_RELEASE);
        __atomic_store_n(&s2LastPreClearBcast, st.lastPreClearBcast, __ATOMIC_RELEASE);
        __atomic_fetch_add(&s2TotalAsleepUs, st.waitedUs, __ATOMIC_RELAXED);
        if (waitedUs) *waitedUs = st.waitedUs;
        return reason;
    }

    void finishWait() {
        if (m1Experiment < 2u) return;
        unwindWaitSetup();
        const int32_t src = __atomic_load_n(&gWakeSource, __ATOMIC_ACQUIRE);
        if (src == kWakeHall) __atomic_fetch_add(&gHallWakes, 1U, __ATOMIC_RELAXED);
        if (src == kWakePower) __atomic_fetch_add(&gPowerWakes, 1U, __ATOMIC_RELAXED);
        if (src == kWakeCharger) __atomic_fetch_add(&gChargerWakes, 1U, __ATOMIC_RELAXED);
        if ((src == kWakePower || src == kWakeHall) && &opd2404_power_button_swallow) {
            opd2404_power_button_swallow();
        }
    }

    void wakeSecondary(unsigned cpu) {
        if (&armcpu_wake_core_ipi) armcpu_wake_core_ipi(cpu);
    }
} m1Hardware{};

void configureM1() {
    unsigned experiment=0, platform=0, blocked=0, ms=0, stageCap=0, traceFlag=0, rescueSec=0;
    const bool requested=PE_parse_boot_argn("opd2404-s2idle-ms",&ms,sizeof(ms));
    const bool selected=PE_parse_boot_argn("opd2404-s2idle",&experiment,sizeof(experiment));
    PE_parse_boot_argn("opd2404-m1-stage",&stageCap,sizeof(stageCap));
    PE_parse_boot_argn("opd2404-sleep-trace",&traceFlag,sizeof(traceFlag));
    if (PE_parse_boot_argn("opd2404-s2idle-rescue-s", &rescueSec, sizeof(rescueSec))) {
        s2RescueSec = (rescueSec <= 3600u) ? rescueSec : 3600u;
    }
    unsigned c4Mask = 0xfeU;
    if (PE_parse_boot_argn("opd2404-s2idle-c4-mask", &c4Mask, sizeof(c4Mask))) {
        s2C4MaskCfg = c4Mask & 0xffU;
    }
    unsigned ufsPark = 0U;
    if (PE_parse_boot_argn("opd2404-s2idle-ufs", &ufsPark, sizeof(ufsPark))) {
        s2UseUfsPark = ufsPark ? 1U : 0U;
    }
    if (stageCap <= 6u) m1StageCap = stageCap;
    // Explicit opd2404-s2idle=0 disables S2idle and falls back to non-S2idle sleep
    // (m1Mode=0) even when PE_builtin_boot_args enables S2idle by default.
    if ((!requested && !selected) || (selected && experiment == 0u)) {
        if (traceFlag) __atomic_store_n(&m1TraceEnabled, 1u, __ATOMIC_RELEASE);
        return;
    }
    PE_parse_boot_argn("platform-sleep",&platform,sizeof(platform));
    PE_parse_boot_argn("opd2404-no-sleep",&blocked,sizeof(blocked));
    __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(m1Hardware.frequency));
    m1Duration = ms;
    m1Experiment = experiment;
    bool allowed = pad_m1::eligibleMode(experiment, platform, ms, blocked) &&
        m1Hardware.frequency>=1000000 && m1Hardware.frequency<=1000000000;
    __atomic_store_n(&m1Mode, allowed ? 1u : 2u, __ATOMIC_RELEASE);
    // Keep persistent NVRAM slot-16 flight recorder opt-in (opd2404-sleep-trace=1)
    // so normal S2idle sleeps do not incur synchronous UFS writes.
    if (traceFlag) __atomic_store_n(&m1TraceEnabled, 1u, __ATOMIC_RELEASE);
}
void armSleepTraceIfRequested() {
    if (&opd2404_sleep_trace_preserve_prev) {
        opd2404_sleep_trace_preserve_prev();
    }
    if (__atomic_load_n(&m1TraceEnabled, __ATOMIC_ACQUIRE) && &opd2404_sleep_trace_enable) {
        opd2404_sleep_trace_enable(m1StageCap);
    }
}
unsigned m1Blockers(unsigned mode) {
    unsigned b=0;
    if (mode!=1) b|=1u;
    if (m1Experiment <= 1u && m1.load(m1.generation)) b|=2u;
    if (m1Experiment >= 2u && !__atomic_load_n(&opd2404_sleep_ready, __ATOMIC_ACQUIRE)) b|=2u;
    if (gButtonIrqRc) b|=4u;
    if (!gRtcAvailable) b|=8u;
    if (!&opd2404_dp_is_ready || opd2404_dp_is_ready()) b|=16u;
    if (!&opd2404_usb_active || opd2404_usb_active()) b|=32u;
    return b;
}
} // namespace

extern "C" int opd2404_m1_policy() {
    const unsigned mode=__atomic_load_n(&m1Mode,__ATOMIC_ACQUIRE);
    if (!mode) return 0;
    const unsigned blocked=m1Blockers(mode);
    if (blocked) {
        m1.set(m1LastDeny,blocked);
        return -1;
    }
    return 1;
}

extern "C" void opd2404_m1_secondary(unsigned cpu, unsigned gen) {
    (void)m1.secondary(m1Hardware,cpu,gen);
}

extern "C" void opd2404_m1_run(unsigned boot, unsigned mask) {
    if (opd2404_m1_policy()!=1) return;
    // Clear per-generation timebase delta before freezing any CPU so an aborted
    // freeze/quiesce/hold cycle can never apply a prior generation's delta.
    __atomic_store_n(&s2DeltaGen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s2SleepCntvctDelta, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s2TimebaseDeltaTicks, 0ULL, __ATOMIC_RELEASE);
    s2SleepStartCntvct = 0ULL;
    s2GicExitFailed = false;
    __atomic_store_n(&s2BootCpu, boot, __ATOMIC_RELEASE);
    m1.set(m1Hardware.onlineMask,mask);
    const bool multiCycle = (m1Experiment >= 2u);
    unsigned rc = m1.run(m1Hardware, boot, m1Duration, m1StageCap, multiCycle);
    // Late-secondary-core safety (Codex P0 #2):
    // Only clear S2idle resume hooks once EVERY launched secondary core has returned.
    // If any core timed out (Missing), keep s2IdleResumeHook and its bit in
    // opd2404_s2idle_core_mask armed so a late cold return restores GIC/context safely,
    // while permanently disabling further sleep cycles.
    if (multiCycle && &opd2404_s2idle_core_hook && &opd2404_s2idle_resume_hook && &opd2404_s2idle_core_mask) {
        const unsigned missingMask = m1.load(m1.launched) & ~m1.load(m1.returned);
        if (missingMask == 0u) {
            __atomic_store_n(&opd2404_s2idle_core_hook, nullptr, __ATOMIC_RELEASE);
            __atomic_store_n(&opd2404_s2idle_resume_hook, nullptr, __ATOMIC_RELEASE);
            __atomic_store_n(&opd2404_s2idle_core_mask, 0u, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&opd2404_s2idle_core_hook, nullptr, __ATOMIC_RELEASE);
            __atomic_fetch_or(&s2LateMissingMask, missingMask, __ATOMIC_RELEASE);
            __atomic_store_n(&opd2404_s2idle_core_mask, missingMask, __ATOMIC_RELEASE);
        }
    }
    const uint32_t prepFail = __atomic_load_n(&s2PrepFailStep, __ATOMIC_ACQUIRE);
    if (rc == pad_m1::Fault || rc == pad_m1::Restore || rc == pad_m1::Missing || s2GicExitFailed ||
        (rc == pad_m1::Cancelled && prepFail != 0u) ||
        (rc == pad_m1::Disk && (!&opd2404_ufs_sleep_ready || !opd2404_ufs_sleep_ready()))) {
        if (__atomic_load_n(&s2LastFaultReason, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_store_n(&s2LastFaultReason,
                             (rc == pad_m1::Cancelled && prepFail != 0u) ? (0x100u | prepFail) : rc,
                             __ATOMIC_RELEASE);
        }
        __atomic_store_n(&opd2404_sleep_ready, 0, __ATOMIC_RELEASE);
    }
}

extern "C" unsigned opd2404_s2idle_diag_report(char *out, size_t size) {
    if (!out || size < 32) return 0;
    const uint32_t total = __atomic_load_n(&s2DiagWriteIdx, __ATOMIC_ACQUIRE);
    const uint32_t count = (total < kS2DiagCap) ? total : kS2DiagCap;
    const uint32_t start = total - count;
    int n = snprintf(out, size, "s2_diag total=%u showing=%u fault=%u q_tot=%u q_fail=%u\n",
                     total, count,
                     __atomic_load_n(&s2LastFaultReason, __ATOMIC_ACQUIRE),
                     __atomic_load_n(&s2TotalQuantums, __ATOMIC_RELAXED),
                     __atomic_load_n(&s2QuantumFails, __ATOMIC_RELAXED));
    if (n < 0 || static_cast<size_t>(n) >= size) return 0;
    size_t used = static_cast<size_t>(n);
    for (uint32_t i = 0; i < count && used + 1 < size; ++i) {
        const S2DiagEvent &ev = s2DiagRing[(start + i) % kS2DiagCap];
        const int len = snprintf(out + used, size - used,
            "  #%u g=%u tag=%u cpu=%u rc=%d hppir=%u fl=0x%x r=0x%llx ctl=0x%x cnt=%llu cval=%llu cv=%llu pon=%02x/%02x\n",
            start + i, ev.gen, ev.tag, ev.cpu, ev.rc, ev.hppir, ev.spiFlags,
            static_cast<unsigned long long>(ev.spiRouter), ev.mmioCtl,
            static_cast<unsigned long long>(ev.mmioCnt),
            static_cast<unsigned long long>(ev.mmioCval),
            static_cast<unsigned long long>(ev.cntvct),
            ev.ponRt, ev.ponLat);
        if (len <= 0) break;
        used += (static_cast<size_t>(len) < size - used) ? static_cast<size_t>(len) : (size - used - 1);
    }
    return static_cast<unsigned>(used);
}
