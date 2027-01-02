// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PadA750DcvsSource.h"
#include "PadA750DcvsPolicy.h"

// Four latches can be ordinary 60 fps playback in a 64-80 ms sample.
// Keep the fast path for short bursts, rendering pressure and missed fences.
static bool padHighRateWindow(unsigned hz, unsigned latches, uint64_t ns,
                              unsigned busy, bool missed)
{
    if (hz < 90u || latches < 4u) return false;
    if (missed || busy >= 35u || ns < 64000000ULL || ns > 250000000ULL) return true;
    return uint64_t(latches) * 3000000000ULL > ns * uint64_t(hz) * 2ULL;
}

// The OnePlus Gen7 driver selects countable 0x20 for XO counter 0. It ticks
// at 19.2 MHz while the GPU is busy, independently of its current GX clock.
static constexpr uint32_t padBusyMask = 0x23b0e, padCounterSelect = 0x1f841;
static constexpr uint32_t padCounterEnable = 0x1f840, padBusyLow = 0x1f844;
static constexpr unsigned padTopLevel = sizeof(padGpuMHz) / sizeof(padGpuMHz[0]) - 1;
static uint32_t padDcvsState, padDcvsPeakMHz, padDcvsBusy;
static uint32_t padDcvsExitReason, padDcvsRestarts, padDcvsVoteFails;
static uint32_t padDcvsDynamicCap;
static uint32_t padDcvsRanStably;
static uint32_t padDcvsLastFailStage, padDcvsLastFailLevel, padDcvsLastFailBusVote;
static uint32_t padDcvsLastFailStatus, padDcvsLastFailError;
static uint64_t padDcvsHfiTotalSent;
static uint32_t padDcvsTicks, padVoteAckWithoutIrq;
static uint32_t padVoteFirstFailure, padVoteFirstFwError;
static uint64_t padDcvsLastSampleAbs;
static uint64_t padTotalObservedNs, padTotalGpuBusyNs;
static uint64_t padPendingInputWake;
static uint32_t padGpuInputBoosts;
static pad_a750::GpuInputBoostWindow gGpuInputBoost{};
extern "C" volatile int opd2404_lpm_mode __attribute__((weak_import));
extern "C" volatile int opd2404_perf_profile __attribute__((weak_import));
extern "C" volatile uint32_t opd2404_gpu_busy_pct;
volatile uint32_t opd2404_gpu_busy_pct;
static uint64_t padGpuObservedBusyMs;
static uint32_t padDcvsBcl, padDcvsBclError;
static uint64_t padLastDisplayWait;
static uint32_t padDisplayBoosts;
extern "C" int opd2404_gpu_display_wake;
extern "C" int opd2404_gpu_measured_bw;
extern "C" int opd2404_gpu_ifpc_pause;
extern "C" int opd2404_gpu_min_level;
extern "C" int opd2404_gpu_max_level;
extern "C" int opd2404_gpu_bcl;
static uint64_t padPendingDisplayWait;
static uint64_t padPendingSubmitWake;
static uint32_t padGovernorArmed, padGovernorEarlyWakes, padGovernorEarlyRaises, padGovernorSubmitWakes;
static uint32_t padGovernorHintSamples, padGovernorHintRaises;
static uint64_t padGovernorHintDelayUs;
static uint32_t padRbbmCyclesMHz, padRbbmPeakMHz, padRbbmActiveSamples, padRbbmLastLevel, padRbbmLastBusyPct;
static uint32_t padGpuAverageBwState, padGpuAverageBwVotes;
static uint32_t padBusMeterState, padBusWindows, padBusRejected, padBusMeasuredMBps;
static uint32_t padBusAppliedMBps, padBusOnlyVotes, padBusVoteFailures;
static int padDcvsTemperature, padDcvsTemp0, padDcvsTempMin;
static uint32_t padWarmLimitSamples, padCoolingSamples;
static uint32_t padSensorRetriesRecovered, padInvalidSensors, padInvalidBusySamples, padHotSamples;

extern "C" volatile uint32_t native_adreno_job_time[8];
extern volatile int32_t opd2404_thermal_now[8] __attribute__((weak_import));
extern "C" uint32_t opd2404_display_cadence[11] __attribute__((weak_import));
extern "C" uint32_t opd2404_direct_latches __attribute__((weak_import));
extern "C" int opd2404_panel_active_hz __attribute__((weak_import));
extern "C" void opd2404_display_input_activity(uint32_t sourceMask) __attribute__((weak_import));
extern "C" volatile uint64_t native_adreno_fence_wake[8];
extern "C" volatile uint32_t native_adreno_vm_fail[4];
extern "C" volatile uint32_t opd2404_smmu_observe_diag[15];
extern "C" volatile uint32_t native_adreno_recovery[8];
extern "C" volatile uint32_t native_adreno_recover_trace[4];
extern "C" volatile uint32_t native_adreno_unstick[15];

static uint32_t padGpuParked, padGpuParks, padGpuSleepRequest, padGpuProxyErrors;

// padRestartA750Gpu permanently holds OOB_GPU after disabling IFPC. Never
// release that hold from PM or race the reset owner with another OOB request.
static bool padGpuCanCollapse()
{
    return !__atomic_load_n(&padA750ResetInProgress, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&padA750IfpcActive, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&padA750ResetOobHeld, __ATOMIC_ACQUIRE);
}

static bool padGpuResumeReady()
{
    if (__atomic_load_n(&padA750ResetInProgress, __ATOMIC_ACQUIRE)) return false;
    if (__atomic_load_n(&padA750IfpcActive, __ATOMIC_ACQUIRE)) return true;
    // With IFPC enabled at startup but inactive now, only the reset owner
    // can establish the permanent hold. A boot without IFPC holds it already.
    if (__atomic_load_n(&padA750IfpcState, __ATOMIC_ACQUIRE) == 2u &&
        !__atomic_load_n(&padA750ResetOobHeld, __ATOMIC_ACQUIRE)) return false;
    // padA750HfiHealthy() may clear interrupt status. PM only consumes the
    // owner's health indication and observes the live power and fence bits.
    return !__atomic_load_n(&padA750HfiPrevUnhealthy, __ATOMIC_ACQUIRE) && padA750GxAwakeRaw() &&
           !__atomic_load_n(&padA750ResetInProgress, __ATOMIC_ACQUIRE);
}

extern "C" bool opd2404_gpu_sleep_ready()
{
    if (!padA750GraphicsLive) return true;
    if (!padGpuCanCollapse()) return false;
    const uint32_t state = __atomic_load_n(&padDcvsState, __ATOMIC_SEQ_CST);
    const bool govInactive = (state != 1u && state != 2u && state != 3u);
    if (govInactive) {
        return padA750IdleSnapshot(false);
    }
    const bool govParked = __atomic_load_n(&padGpuParked, __ATOMIC_SEQ_CST) != 0u;
    return govParked &&
           !__atomic_load_n(&padPendingSubmitWake, __ATOMIC_SEQ_CST) &&
           !__atomic_load_n(&padPendingInputWake, __ATOMIC_SEQ_CST) &&
           !__atomic_load_n(&padPendingDisplayWait, __ATOMIC_SEQ_CST) && padA750IdleSnapshot(false);
}

extern "C" bool opd2404_gpu_system_sleep(bool sleep)
{
    if (!padA750GraphicsLive) {
        __atomic_store_n(&padGpuSleepRequest, 0u, __ATOMIC_SEQ_CST);
        return true;
    }
    if (sleep && !padGpuCanCollapse()) {
        __atomic_store_n(&padGpuSleepRequest, 0u, __ATOMIC_SEQ_CST);
        thread_wakeup(event_t(&padGovernorArmed));
        return false;
    }
    __atomic_store_n(&padGpuSleepRequest, sleep ? 1u : 0u, __ATOMIC_SEQ_CST);
    if (!sleep) {
        const uint32_t st = __atomic_load_n(&padDcvsState, __ATOMIC_SEQ_CST);
        if (st == 1u || st == 2u || st == 3u) {
            // Wake a parked worker even if the display did not need a flip.
            __atomic_store_n(&padPendingDisplayWait, mach_absolute_time(), __ATOMIC_SEQ_CST);
        }
        thread_wakeup(event_t(&padGovernorArmed));
        for (unsigned i = 0; i < 200u && !padGpuResumeReady(); ++i) IOSleep(1);
        return padGpuResumeReady();
    }
    // This runs on the PM workloop with interrupts enabled. Leave HFI to
    // its single owner. The boot CPU will check both rings again at freeze.
    const uint32_t initSt = __atomic_load_n(&padDcvsState, __ATOMIC_SEQ_CST);
    if (initSt != 1u && initSt != 2u && initSt != 3u) {
        __atomic_store_n(&padPendingDisplayWait, uint64_t(0), __ATOMIC_SEQ_CST);
        __atomic_store_n(&padPendingSubmitWake, uint64_t(0), __ATOMIC_SEQ_CST);
        __atomic_store_n(&padPendingInputWake, uint64_t(0), __ATOMIC_SEQ_CST);
    }
    if (opd2404_gpu_sleep_ready()) return true;
    thread_wakeup(event_t(&padGovernorArmed));
    for (unsigned i = 0; i < 100; ++i) {
        if (opd2404_gpu_sleep_ready()) return true;
        const uint32_t st = __atomic_load_n(&padDcvsState, __ATOMIC_SEQ_CST);
        if (st != 1u && st != 2u && st != 3u) {
            __atomic_store_n(&padPendingDisplayWait, uint64_t(0), __ATOMIC_SEQ_CST);
            __atomic_store_n(&padPendingSubmitWake, uint64_t(0), __ATOMIC_SEQ_CST);
            __atomic_store_n(&padPendingInputWake, uint64_t(0), __ATOMIC_SEQ_CST);
        }
        // The last frame can still be draining into IFPC during governor backoff.
        IOSleep(5);
    }
    if (opd2404_gpu_sleep_ready()) return true;
    // Cancel even for callers that never get a WillNotSleep notification.
    __atomic_store_n(&padGpuSleepRequest, 0u, __ATOMIC_SEQ_CST);
    thread_wakeup(event_t(&padGovernorArmed));
    return false;
}

static bool padParkGpuGovernor(bool forSystemSleep)
{
    if ((forSystemSleep && !padGpuCanCollapse()) || !padA750IdleSnapshot(false)) return false;
    if (!opd2404_rpmh_gpu_vote(0x40u)) {
        __atomic_add_fetch(&padGpuProxyErrors, 1u, __ATOMIC_RELAXED);
        return false;
    }
    // Register first, then publish and recheck pending work. This pairs
    // with both producers' CAS-before-armed check, including a raced wake.
    bool slept = false;
    if (assert_wait(event_t(&padGovernorArmed), THREAD_UNINT) == THREAD_WAITING) {
        const bool sleepReq = __atomic_load_n(&padGpuSleepRequest, __ATOMIC_SEQ_CST) != 0u;
        if (sleepReq) {
            __atomic_store_n(&padPendingDisplayWait, uint64_t(0), __ATOMIC_SEQ_CST);
            __atomic_store_n(&padPendingInputWake, uint64_t(0), __ATOMIC_SEQ_CST);
        }
        __atomic_store_n(&padGovernorArmed, 1u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&padGpuParked, 1u, __ATOMIC_SEQ_CST);
        const bool hasWakeWork = (forSystemSleep && !sleepReq) ||
            __atomic_load_n(&padPendingSubmitWake, __ATOMIC_SEQ_CST) != 0u ||
            (!sleepReq && (__atomic_load_n(&padPendingDisplayWait, __ATOMIC_SEQ_CST) != 0u ||
                           __atomic_load_n(&padPendingInputWake, __ATOMIC_SEQ_CST) != 0u)) ||
            !padA750IdleSnapshot(false);
        if (hasWakeWork) {
            clear_wait(current_thread(), THREAD_AWAKENED);
        } else {
            __atomic_add_fetch(&padGpuParks, 1u, __ATOMIC_RELAXED);
            thread_block(THREAD_CONTINUE_NULL);
            slept = true;
        }
        __atomic_store_n(&padGpuParked, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&padGovernorArmed, 0u, __ATOMIC_SEQ_CST);
    }
    if (!opd2404_rpmh_gpu_vote(0x80u))
        __atomic_add_fetch(&padGpuProxyErrors, 1u, __ATOMIC_RELAXED);
    return slept;
}

// Only the governor submits HFI votes. The display workloop coalesces retries
// for its current sampling interval and wakes the governor if it can accelerate.
static void padSignalDisplayWait()
{
    const uint64_t now = mach_absolute_time();
    __atomic_store_n(&padLastDisplayWait, now, __ATOMIC_RELAXED);
    uint64_t empty = 0;
    if (__atomic_compare_exchange_n(&padPendingDisplayWait, &empty, now, false,
            __ATOMIC_SEQ_CST, __ATOMIC_RELAXED) && __atomic_load_n(&padGovernorArmed, __ATOMIC_SEQ_CST))
        thread_wakeup(event_t(&padGovernorArmed));
}

// Fast cold-start wakeup when a GPU submission arrives while GX is parked at idle
// clocks (<= level 5 / 500 MHz). Zero overhead once GPU is already >= level 6 (578+ MHz).
static void padNotifyGpuSubmit()
{
    if (opd2404_display_input_activity) opd2404_display_input_activity(1u << 2);
    if (!__atomic_load_n(&padA750GraphicsReady, __ATOMIC_RELAXED)) return;
    if (__atomic_load_n(&native_gpu_dcvs[1], __ATOMIC_RELAXED) > 5u) return;
    const uint64_t now = mach_absolute_time();
    uint64_t empty = 0;
    if (__atomic_compare_exchange_n(&padPendingSubmitWake, &empty, now, false,
            __ATOMIC_SEQ_CST, __ATOMIC_RELAXED) && __atomic_load_n(&padGovernorArmed, __ATOMIC_SEQ_CST))
        thread_wakeup(event_t(&padGovernorArmed));
}

// Human-input (touch/pen/keyboard/trackpad) GPU pre-boost matching 144 Hz frame budgets.
// Strictly ignores bit 2 (GPU submit wakeup) and stays quiet in Low Power Mode.
extern "C" void opd2404_gpu_input_activity(uint32_t sourceMask)
{
    if ((sourceMask & pad_a750::kGpuInputHumanMask) == 0u) return;
    if (&opd2404_lpm_mode && __atomic_load_n(&opd2404_lpm_mode, __ATOMIC_RELAXED) != 0) return;
    if (&opd2404_perf_profile && __atomic_load_n(&opd2404_perf_profile, __ATOMIC_RELAXED) == 0) return;
    const uint64_t now = mach_absolute_time();
    uint64_t nowNs = 0;
    absolutetime_to_nanoseconds(now, &nowNs);
    if (!gGpuInputBoost.onActivity(sourceMask, nowNs)) return;
    __atomic_add_fetch(&padGpuInputBoosts, 1u, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&padA750GraphicsReady, __ATOMIC_RELAXED)) return;
    if (__atomic_load_n(&native_gpu_dcvs[1], __ATOMIC_RELAXED) >= 8u) return;
    uint64_t empty = 0;
    if (__atomic_compare_exchange_n(&padPendingInputWake, &empty, now, false,
            __ATOMIC_SEQ_CST, __ATOMIC_RELAXED) && __atomic_load_n(&padGovernorArmed, __ATOMIC_SEQ_CST))
        thread_wakeup(event_t(&padGovernorArmed));
}

static bool padWaitForDisplayDemand(bool eligible, unsigned intervalMs, uint64_t previousTime)
{
    if (!eligible || !__atomic_load_n(&opd2404_gpu_display_wake, __ATOMIC_RELAXED)) {
        IOSleep(intervalMs);
        return false;
    }
    uint64_t deadline;
    clock_interval_to_deadline(intervalMs, kMillisecondScale, &deadline);
    if (assert_wait_deadline(event_t(&padGovernorArmed), THREAD_UNINT, deadline) != THREAD_WAITING)
        return false;
    __atomic_store_n(&padGovernorArmed, 1u, __ATOMIC_SEQ_CST);
    bool early = true;
    if (__atomic_load_n(&padPendingDisplayWait, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&padPendingSubmitWake, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&padPendingInputWake, __ATOMIC_SEQ_CST))
        clear_wait(current_thread(), THREAD_AWAKENED);
    else
        early = thread_block(THREAD_CONTINUE_NULL) == THREAD_AWAKENED;
    __atomic_store_n(&padGovernorArmed, 0u, __ATOMIC_RELEASE);
    if (!early || mach_absolute_time() >= deadline) return false;
    // Cold-start submit or human-input wakeup needs immediate HFI boost (skip the 2 ms integration delay).
    if (__atomic_load_n(&padPendingSubmitWake, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&padPendingInputWake, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&padGovernorSubmitWakes, 1u, __ATOMIC_RELAXED);
        return true;
    }
    // Preserve a useful integration interval for the 19.2 MHz busy counter,
    // waking immediately if a submit or human input arrives during that short hold.
    uint64_t minimum;
    nanoseconds_to_absolutetime(2000000, &minimum);
    if (mach_absolute_time() - previousTime < minimum &&
        assert_wait_deadline(event_t(&padGovernorArmed), THREAD_UNINT, previousTime + minimum) == THREAD_WAITING) {
        __atomic_store_n(&padGovernorArmed, 1u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&padPendingSubmitWake, __ATOMIC_SEQ_CST) ||
            __atomic_load_n(&padPendingInputWake, __ATOMIC_SEQ_CST))
            clear_wait(current_thread(), THREAD_AWAKENED);
        else
            thread_block(THREAD_CONTINUE_NULL);
        __atomic_store_n(&padGovernorArmed, 0u, __ATOMIC_RELEASE);
        if (__atomic_load_n(&padPendingSubmitWake, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&padPendingInputWake, __ATOMIC_ACQUIRE)) {
            __atomic_add_fetch(&padGovernorSubmitWakes, 1u, __ATOMIC_RELAXED);
            return true;
        }
    }
    __atomic_add_fetch(&padGovernorEarlyWakes, 1u, __ATOMIC_RELAXED);
    return true;
}

static bool padSerializeGovernor(void *, void *, OSSerialize *serializer)
{
    OSSharedPtr<OSDictionary> sample(OSDictionary::withCapacity(80), OSNoRetain);
    if (!sample) return false;
    uint32_t pst[26]{};
    const bool pstValid = native_adreno_preempt_stats(pst);
    const struct { const char *name; uint64_t value; } fields[] = {
        {"DisplayWakeEnabled", uint64_t(__atomic_load_n(&opd2404_gpu_display_wake, __ATOMIC_RELAXED))},
        {"DcvsState", __atomic_load_n(&padDcvsState, __ATOMIC_RELAXED)},
        {"GovernorTicks", __atomic_load_n(&padDcvsTicks, __ATOMIC_RELAXED)},
        {"InvalidBusySamples", __atomic_load_n(&padInvalidBusySamples, __ATOMIC_RELAXED)},
        {"InvalidSensors", __atomic_load_n(&padInvalidSensors, __ATOMIC_RELAXED)},
        {"VoteAckWithoutIrq", __atomic_load_n(&padVoteAckWithoutIrq, __ATOMIC_RELAXED)},
        {"FirstVoteFailure", __atomic_load_n(&padVoteFirstFailure, __ATOMIC_ACQUIRE)},
        {"FirstVoteFwError", __atomic_load_n(&padVoteFirstFwError, __ATOMIC_RELAXED)},
        {"DcvsRestarts", __atomic_load_n(&padDcvsRestarts, __ATOMIC_RELAXED)},
        {"DcvsExitReason", __atomic_load_n(&padDcvsExitReason, __ATOMIC_RELAXED)},
        {"DcvsVoteFails", __atomic_load_n(&padDcvsVoteFails, __ATOMIC_RELAXED)},
        {"DcvsLastHfiStatus", __atomic_load_n(&padA750HfiLastStatus, __ATOMIC_RELAXED)},
        {"DcvsLastHfiError", __atomic_load_n(&padA750HfiLastError, __ATOMIC_RELAXED)},
        {"DcvsHfiTimeouts", __atomic_load_n(&padA750HfiTimeouts, __ATOMIC_RELAXED)},
        {"DcvsHfiSeq", uint64_t(padA750GmuDevice.hfi.sequence)},
        {"DcvsHfiTotalSent", __atomic_load_n(&padDcvsHfiTotalSent, __ATOMIC_RELAXED)},
        {"DcvsDynamicCap", __atomic_load_n(&padDcvsDynamicCap, __ATOMIC_RELAXED)},
        {"DcvsLastUnhealthy", __atomic_load_n(&padA750HfiUnhealthyMask, __ATOMIC_RELAXED)},
        {"DcvsLastAo", __atomic_load_n(&padA750HfiLastAo, __ATOMIC_RELAXED)},
        {"DcvsLastCm3", __atomic_load_n(&padA750HfiLastCm3, __ATOMIC_RELAXED)},
        {"DcvsLastReady", __atomic_load_n(&padA750HfiLastReady, __ATOMIC_RELAXED)},
        {"DcvsLastFailStage", __atomic_load_n(&padDcvsLastFailStage, __ATOMIC_RELAXED)},
        {"DcvsLastFailLevel", __atomic_load_n(&padDcvsLastFailLevel, __ATOMIC_RELAXED)},
        {"DcvsLastFailBusVote", __atomic_load_n(&padDcvsLastFailBusVote, __ATOMIC_RELAXED)},
        {"DcvsLastFailStatus", __atomic_load_n(&padDcvsLastFailStatus, __ATOMIC_RELAXED)},
        {"DcvsLastFailError", __atomic_load_n(&padDcvsLastFailError, __ATOMIC_RELAXED)},
        {"SubmitWakes", __atomic_load_n(&padGovernorSubmitWakes, __ATOMIC_RELAXED)},
        {"InputBoosts", __atomic_load_n(&padGpuInputBoosts, __ATOMIC_RELAXED)},
        {"IrqFenceClosed", __atomic_load_n(&padA750GpuIrqFenceClosed, __ATOMIC_RELAXED)},
        {"GovernorParked", __atomic_load_n(&padGpuParked, __ATOMIC_RELAXED)},
        {"GovernorParks", __atomic_load_n(&padGpuParks, __ATOMIC_RELAXED)},
        {"ProxyErrors", __atomic_load_n(&padGpuProxyErrors, __ATOMIC_RELAXED)},
        {"EarlyWakes", __atomic_load_n(&padGovernorEarlyWakes, __ATOMIC_RELAXED)},
        {"EarlyRaises", __atomic_load_n(&padGovernorEarlyRaises, __ATOMIC_RELAXED)},
        {"HintSamples", __atomic_load_n(&padGovernorHintSamples, __ATOMIC_RELAXED)},
        {"HintRaises", __atomic_load_n(&padGovernorHintRaises, __ATOMIC_RELAXED)},
        {"HintDelayUS", __atomic_load_n(&padGovernorHintDelayUs, __ATOMIC_RELAXED)},
        {"MeasuredBandwidthEnabled", uint64_t(__atomic_load_n(&opd2404_gpu_measured_bw, __ATOMIC_RELAXED))},
        {"BusMeterState", __atomic_load_n(&padBusMeterState, __ATOMIC_RELAXED)},
        {"BusWindows", __atomic_load_n(&padBusWindows, __ATOMIC_RELAXED)},
        {"BusRejectedWindows", __atomic_load_n(&padBusRejected, __ATOMIC_RELAXED)},
        {"BusMeasuredMBps", __atomic_load_n(&padBusMeasuredMBps, __ATOMIC_RELAXED)},
        {"BusAppliedMBps", __atomic_load_n(&padBusAppliedMBps, __ATOMIC_RELAXED)},
        {"BusOnlyVotes", __atomic_load_n(&padBusOnlyVotes, __ATOMIC_RELAXED)},
        {"BusVoteFailures", __atomic_load_n(&padBusVoteFailures, __ATOMIC_RELAXED)},
        {"AcdState", __atomic_load_n(&padA750AcdState, __ATOMIC_RELAXED)},
        {"AcdQmpStage", __atomic_load_n(&padA750AcdQmpStage, __ATOMIC_RELAXED)},
        {"AcdHfiError", __atomic_load_n(&padA750AcdHfiError, __ATOMIC_RELAXED)},
        {"IfpcState", __atomic_load_n(&padA750IfpcState, __ATOMIC_RELAXED)},
        {"IfpcHfiError", __atomic_load_n(&padA750IfpcHfiError, __ATOMIC_RELAXED)},
        {"IfpcActive", __atomic_load_n(&padA750IfpcActive, __ATOMIC_RELAXED)},
        {"IfpcPaused", __atomic_load_n(&padA750IfpcPaused, __ATOMIC_RELAXED)},
        {"IfpcCount", __atomic_load_n(&padA750IfpcCount, __ATOMIC_RELAXED)},
        {"GfxPwrClkStatus", __atomic_load_n(&padA750GfxPwrClkStatus, __ATOMIC_RELAXED)},
        {"WptrFenceDrops", uint64_t(native_adreno_wptr_fence[1])},
        {"WptrFenceRetries", uint64_t(native_adreno_wptr_fence[2])},
        {"WptrFenceGaveUp", uint64_t(native_adreno_wptr_fence[3])},
        {"RecoverHangs", uint64_t(native_adreno_recovery[0])},
        {"RecoverRestarts", uint64_t(native_adreno_recovery[1])},
        {"RecoverFails", uint64_t(native_adreno_recovery[2])},
        {"RecoverStep", uint64_t(native_adreno_recover_trace[0])},
        {"RecoverStatus", uint64_t(native_adreno_recover_trace[1])},
        {"UnstickKicks", uint64_t(native_adreno_unstick[0])},
        {"UnstickDrains", uint64_t(native_adreno_unstick[4])},
        {"FenceErrCleared", __atomic_load_n(&padA750FenceErrCleared, __ATOMIC_RELAXED)},
        {"LlccGpuStage", uint64_t(padGpuCache.stage)},
        {"LlccHtwStage", uint64_t(padGpuHtwCache.stage)},
        {"LlccWrscEn", uint64_t(padGpuCache.wrscEn)},
        {"LlccWrscCacheEn", uint64_t(padGpuCache.writeMask)},
        {"GbifCxBefore", __atomic_load_n(&padA750GbifCxBefore, __ATOMIC_ACQUIRE)},
        {"GbifCxAfter", __atomic_load_n(&padA750GbifCxAfter, __ATOMIC_ACQUIRE)},
        {"GbifQsb0Before", __atomic_load_n(&padA750GbifQsb0Before, __ATOMIC_ACQUIRE)},
        {"GbifQsb0After", __atomic_load_n(&padA750GbifQsb0After, __ATOMIC_ACQUIRE)},
        {"GpuActlrBefore", __atomic_load_n(&padA750GpuActlrBefore, __ATOMIC_ACQUIRE)},
        {"GpuActlr", __atomic_load_n(&padA750GpuActlr, __ATOMIC_ACQUIRE)},
        {"GpuMair0", __atomic_load_n(&padA750GpuMair0, __ATOMIC_ACQUIRE)},
        {"RbbmCyclesMHz", __atomic_load_n(&padRbbmCyclesMHz, __ATOMIC_RELAXED)},
        {"RbbmLastLevel", __atomic_load_n(&padRbbmLastLevel, __ATOMIC_RELAXED)},
        {"RbbmLastBusyPct", __atomic_load_n(&padRbbmLastBusyPct, __ATOMIC_RELAXED)},
        {"BclState", __atomic_load_n(&padDcvsBcl, __ATOMIC_RELAXED)},
        {"RbbmActiveSamples", __atomic_load_n(&padRbbmActiveSamples, __ATOMIC_RELAXED)},
        {"PreemptWanted", uint64_t(padA750PreemptWanted ? 1u : 0u)},
        {"PreemptMode", uint64_t(padA750PreemptMode)},
        {"PreemptSetupStatus", uint64_t(padA750PreemptSetupStatus)},
        {"PreemptIrqs", uint64_t(__atomic_load_n(&padA750PreemptIrqs, __ATOMIC_RELAXED))},
        {"PreemptTriggers", uint64_t(pstValid ? pst[0] : 0u)},
        {"PreemptCompleted", uint64_t(pstValid ? pst[1] : 0u)},
        {"PreemptSkipped", uint64_t(pstValid ? pst[2] : 0u)},
        {"PreemptFaulted", uint64_t(pstValid ? pst[3] : 0u)},
        {"PreemptDisjointSkips", uint64_t(pstValid ? pst[4] : 0u)},
        {"PreemptRestoredWptr", uint64_t(pstValid ? pst[5] : 0u)},
        {"PreemptLastUS", uint64_t(pstValid ? pst[6] : 0u)},
        {"PreemptLoadedRing", uint64_t(pstValid ? pst[7] : 0u)},
        {"PreemptInFlight", uint64_t(pstValid ? pst[8] : 0u)},
        {"PreemptDeadReason", uint64_t(pstValid ? pst[16] : 0u)},
        {"PreemptRescues", uint64_t(pstValid ? pst[17] : 0u)}
    };
    for (const auto &field : fields) {
        OSSharedPtr<OSNumber> value(OSNumber::withNumber(field.value, 64), OSNoRetain);
        if (!value || !sample->setObject(field.name, value.get())) return false;
    }
    return sample->serialize(serializer);
}

static bool padSerializeFenceTiming(void *, void *, OSSerialize *serializer)
{
    // Sample existing native completion counters on demand, including the
    // periodic recovery pass that may wake a user waiting for a fence.
    uint64_t uptime;
    absolutetime_to_nanoseconds(mach_absolute_time(), &uptime);
    const struct { const char *key; uint64_t value; } fields[] = {
        {"UptimeNS", uptime},
        {"FenceIRQs", native_adreno_fence_wake[1]},
        {"CompletionPasses", native_adreno_fence_wake[2]},
        {"IRQWaitersWoken", native_adreno_fence_wake[3]},
        {"WaitsSlept", native_adreno_fence_wake[4]},
        {"DeadlineExpiries", native_adreno_fence_wake[5]},
        {"PeriodicWaitersWoken", native_adreno_fence_wake[6]},
        {"RingWakeCalls", __atomic_load_n(&padGpuIdleWakeGeneration, __ATOMIC_RELAXED)},
        {"RingSleeps", __atomic_load_n(&padGpuIdleSleeps, __ATOMIC_RELAXED)},
        {"RingTimeouts", __atomic_load_n(&padGpuIdleTimeouts, __ATOMIC_RELAXED)},
    };
    OSSharedPtr<OSDictionary> sample(OSDictionary::withCapacity(sizeof(fields) / sizeof(fields[0])), OSNoRetain);
    if (!sample) return false;
    for (const auto &field : fields) {
        OSSharedPtr<OSNumber> value(OSNumber::withNumber(field.value, 64), OSNoRetain);
        if (!value || !sample->setObject(field.key, value.get())) return false;
    }
    return sample->serialize(serializer);
}

static bool padSerializeGpuTiming(void *, void *, OSSerialize *serializer)
{
    auto *sample = OSDictionary::withCapacity(32);
    if (!sample) return false;
    auto setNumber = [&](const char *key, uint64_t value, unsigned bits) {
        auto *number = OSNumber::withNumber(value, bits);
        if (!number) return false;
        const bool stored = sample->setObject(key, number);
        number->release();
        return stored;
    };
    // The governor publishes validated wall and busy milliseconds in the same word.
    // Retirement counts include software-timed jobs when a CP timestamp is missing.
    const uint64_t activity = __atomic_load_n(&padGpuObservedBusyMs, __ATOMIC_RELAXED);
    const uint32_t currentLevel = native_gpu_dcvs[1];
    const uint32_t currentMHz = currentLevel <= padTopLevel ? padGpuMHz[currentLevel] : 0;
    const int tempDeciC = __atomic_load_n(&padDcvsTemperature, __ATOMIC_RELAXED);
    uint32_t jobs[5];
    for (unsigned i = 0; i < 5; ++i) jobs[i] = native_adreno_job_time[i];
    uint64_t uptime = 0, lastSampleAgeMs = 0;
    const uint64_t nowAbs = mach_absolute_time();
    absolutetime_to_nanoseconds(nowAbs, &uptime);
    const uint64_t lastSampleAbs = __atomic_load_n(&padDcvsLastSampleAbs, __ATOMIC_RELAXED);
    if (lastSampleAbs && nowAbs >= lastSampleAbs) {
        uint64_t ageNs = 0;
        absolutetime_to_nanoseconds(nowAbs - lastSampleAbs, &ageNs);
        lastSampleAgeMs = ageNs / 1000000ull;
    }
    const bool ok = setNumber("UptimeNS", uptime, 64) &&
        setNumber("DcvsState", __atomic_load_n(&padDcvsState, __ATOMIC_RELAXED), 32) &&
        setNumber("LastSampleAgeMS", lastSampleAgeMs, 64) &&
        setNumber("ObservedMS", uint32_t(activity >> 32), 32) &&
        setNumber("BusyMS", uint32_t(activity), 32) &&
        setNumber("TimedJobs", jobs[0], 32) &&
        setNumber("CPStampedJobs", jobs[1], 32) &&
        setNumber("JobsOver8MS", jobs[2], 32) &&
        setNumber("JobsOver16MS", jobs[3], 32) &&
        setNumber("JobsOver33MS", jobs[4], 32) &&
        setNumber("CoolingSamples", __atomic_load_n(&padCoolingSamples, __ATOMIC_RELAXED), 32) &&
        setNumber("WarmLimitedSamples", __atomic_load_n(&padWarmLimitSamples, __ATOMIC_RELAXED), 32) &&
        setNumber("HotSamples", __atomic_load_n(&padHotSamples, __ATOMIC_RELAXED), 32) &&
        setNumber("CurrentLevel", currentLevel, 32) &&
        setNumber("CurrentMHz", currentMHz, 32) &&
        setNumber("PeakMHz", __atomic_load_n(&padDcvsPeakMHz, __ATOMIC_RELAXED), 32) &&
        setNumber("BusyPct", __atomic_load_n(&padDcvsBusy, __ATOMIC_RELAXED), 32) &&
        setNumber("TempDeciC", uint64_t(int64_t(tempDeciC)), 64) &&
        setNumber("Temp0DeciC", uint64_t(int64_t(__atomic_load_n(&padDcvsTemp0, __ATOMIC_RELAXED))), 64) &&
        setNumber("TempMinDeciC", uint64_t(int64_t(__atomic_load_n(&padDcvsTempMin, __ATOMIC_RELAXED))), 64) &&
        setNumber("IrqFaultStatus", __atomic_load_n(&padA750GpuIrqFaultStatus, __ATOMIC_RELAXED), 32) &&
        setNumber("IrqCpStatus", __atomic_load_n(&padA750GpuIrqCpStatus, __ATOMIC_RELAXED), 32) &&
        setNumber("IrqCpProtect", __atomic_load_n(&padA750GpuIrqCpProtect, __ATOMIC_RELAXED), 32) &&
        setNumber("IrqCpHwFault", __atomic_load_n(&padA750GpuIrqCpHwFault, __ATOMIC_RELAXED), 32) &&
        setNumber("IrqRbbmStatus", __atomic_load_n(&padA750GpuIrqRbbmStatus, __ATOMIC_RELAXED), 32) &&
        setNumber("IrqStormMasked", __atomic_load_n(&padA750GpuIrqStormMasked, __ATOMIC_RELAXED), 32) &&
        setNumber("ContextFault", __atomic_load_n(&padA750GpuContextFault, __ATOMIC_RELAXED), 32) &&
        setNumber("ContextFaultCount", __atomic_load_n(&padA750GpuContextFaultCount, __ATOMIC_RELAXED), 32) &&
        setNumber("ContextFaultFar", __atomic_load_n(&padA750GpuContextFaultFar, __ATOMIC_RELAXED), 64) &&
        setNumber("ContextFaultSyn0", __atomic_load_n(&padA750GpuContextFaultSyn0, __ATOMIC_RELAXED), 32) &&
        setNumber("ContextFaultSyn1", __atomic_load_n(&padA750GpuContextFaultSyn1, __ATOMIC_RELAXED), 32) &&
        setNumber("ContextFaultFence", __atomic_load_n(&padA750GpuContextFaultFence, __ATOMIC_RELAXED), 32) &&
        setNumber("VmFailCount", native_adreno_vm_fail[0], 32) &&
        setNumber("VmFailStatus", native_adreno_vm_fail[1], 32) &&
        setNumber("VmFailLine", native_adreno_vm_fail[2], 32) &&
        setNumber("VmFailDetached", native_adreno_vm_fail[3], 32) &&
        setNumber("SmmuTransientRetries", opd2404_smmu_observe_diag[0], 32) &&
        setNumber("SmmuTransientCtxRetries", opd2404_smmu_observe_diag[12], 32) &&
        setNumber("SmmuTransientMaxAttempts", opd2404_smmu_observe_diag[2], 32) &&
        setNumber("SmmuTransientLastTcr", opd2404_smmu_observe_diag[4] ? opd2404_smmu_observe_diag[4] : opd2404_smmu_observe_diag[13], 32) &&
        setNumber("SmmuTransientLastSctlr", opd2404_smmu_observe_diag[6] ? opd2404_smmu_observe_diag[6] : opd2404_smmu_observe_diag[14], 32) &&
        setNumber("SmmuTransientLastScr0", opd2404_smmu_observe_diag[3], 32) &&
        sample->serialize(serializer);
    sample->release();
    return ok;
}

static bool padGpuTemperature(uintptr_t base, int &hottest)
{
    hottest = -400;
    int coolest = 1500;
    int temp0 = -400;
    // Signed deci-Celsius. The bound stock thermal zones use TSENS2 IDs 1..8 (gpuss-0..7).
    for (unsigned id = 1; id <= 8; ++id) {
        const unsigned offset = 0xa0 + 4 * id;
        constexpr uint32_t valid = 1u << 21;
        uint32_t value = read32(base, offset);
        // The stock TSENS2 driver can catch a conversion in progress. It
        // samples the same status register up to three times. Require VALID
        // on the accepted sample, including the last attempt.
        const bool retry = !(value & valid);
        for (unsigned attempt = 1; !(value & valid) && attempt < 3; ++attempt)
            value = read32(base, offset);
        if (value == UINT32_MAX || !(value & valid)) return false;
        int temperature = value & 0xfff;
        if (temperature & 0x800) temperature -= 4096;
        if (temperature < -400 || temperature > 1500) return false;
        if (retry) __atomic_fetch_add(&padSensorRetriesRecovered, 1u, __ATOMIC_RELAXED);
        if (id == 1) temp0 = temperature;
        if (temperature > hottest) hottest = temperature;
        if (temperature < coolest) coolest = temperature;
    }
    __atomic_store_n(&padDcvsTemperature, hottest, __ATOMIC_RELAXED);
    __atomic_store_n(&padDcvsTemp0, temp0, __ATOMIC_RELAXED);
    __atomic_store_n(&padDcvsTempMin, coolest, __ATOMIC_RELAXED);
    return true;
}

static constexpr unsigned padDdrLevels = sizeof(padGpuDdrKbps) / sizeof(padGpuDdrKbps[0]);
static constexpr uint64_t padFullDdrKbps = uint64_t(padGpuDdrKbps[padDdrLevels - 1]) * 4;

// Unified GX MMIO domain & reset barrier guard shared by RBBM sampling and PadGpuBusMeter.
// Publishes padA750DcvsInGx=1 (SEQ_CST) before verifying !padA750ResetInProgress (SEQ_CST)
// and live GX power/AHB-fence state so GPU recovery waits for in-flight GX reads/writes and
// IFPC power collapses never incur FENCE_ERR / 0xdeadbeef bus faults.
struct PadA750GxMmioScope {
    bool ok = false;
    explicit PadA750GxMmioScope(bool ifpcSteadyAwake) {
        if (!ifpcSteadyAwake ||
            __atomic_load_n(&padA750ResetInProgress, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&padA750GraphicsReady, __ATOMIC_ACQUIRE) ||
            !padA750Accelerator) {
            return;
        }
        __atomic_store_n(&padA750DcvsInGx, 1u, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&padA750ResetInProgress, __ATOMIC_SEQ_CST) &&
            padA750GxAwakeRaw()) {
            ok = true;
        } else {
            __atomic_store_n(&padA750DcvsInGx, 0u, __ATOMIC_SEQ_CST);
        }
    }
    ~PadA750GxMmioScope() {
        if (ok) {
            __atomic_store_n(&padA750DcvsInGx, 0u, __ATOMIC_SEQ_CST);
        }
    }
    PadA750GxMmioScope(const PadA750GxMmioScope &) = delete;
    PadA750GxMmioScope &operator=(const PadA750GxMmioScope &) = delete;
    explicit operator bool() const { return ok; }
};

enum class PadBusMeterStatus : uint8_t {
    Ok = 0,
    GxUnavailable = 1,
    HardwareError = 2,
};

// Gen7.9.1 GBIF PERF slots on this tablet count AXI1/0 writes and AXI1/0
// reads. The separate GBIF power counters share the enable register.
struct PadGpuBusMeter {
    static constexpr unsigned enableReg = 0x3cc0, selectReg = 0x3cc2, low0 = 0x3cc4;
    static constexpr unsigned beatSelectors = 47 | (46u << 8) | (35u << 16) | (34u << 24);
    uint32_t savedSelect = 0, previous[4]{};
    uint64_t start = 0, blockEpoch = 0;
    bool owned = false, valid = false;
    uint32_t mbps = 0;

    static bool isGxPoison(uint32_t value) {
        return value == UINT32_MAX || value == 0xdeadbeefu;
    }
    bool read(unsigned reg, uint32_t &value) {
        auto &io = padA750GmuDevice.io;
        return !io.read32(io.cookie, ShengGmuGpu, reg * 4, &value);
    }
    bool write(unsigned reg, uint32_t value) {
        auto &io = padA750GmuDevice.io;
        return !io.write32(io.cookie, ShengGmuGpu, reg * 4, value) && !io.barrier(io.cookie);
    }
    void abandonSoftwareState() {
        owned = false;
        valid = false;
        start = 0;
    }
    void release(bool ifpcSteadyAwake) {
        if (owned) {
            PadA750GxMmioScope gxScope(ifpcSteadyAwake);
            if (gxScope) {
                uint32_t enabled = 0, selection = 0;
                if (read(selectReg, selection) && selection == beatSelectors &&
                    read(enableReg, enabled) && !isGxPoison(enabled) &&
                    write(enableReg, enabled & ~15u)) {
                    (void)write(selectReg, savedSelect);
                }
            }
        }
        abandonSoftwareState();
    }
    PadBusMeterStatus prepare(bool ifpcSteadyAwake) {
        PadA750GxMmioScope gxScope(ifpcSteadyAwake);
        if (!gxScope) {
            abandonSoftwareState();
            return PadBusMeterStatus::GxUnavailable;
        }
        uint32_t enabled = 0, selection = 0;
        if (!read(enableReg, enabled) || isGxPoison(enabled) ||
            !read(selectReg, selection) || isGxPoison(selection)) {
            abandonSoftwareState();
            const bool gxStillAwake = !__atomic_load_n(&padA750ResetInProgress, __ATOMIC_SEQ_CST) &&
                                      padA750GxAwakeRaw();
            return (gxStillAwake && enabled != 0xdeadbeefu && selection != 0xdeadbeefu)
                ? PadBusMeterStatus::HardwareError : PadBusMeterStatus::GxUnavailable;
        }
        const bool reuse = (enabled & 15u) == 15u && selection == beatSelectors;
        if ((enabled & 15u) && !reuse) {
            abandonSoftwareState();
            return PadBusMeterStatus::HardwareError;
        }
        // A software abandon can leave our selectors live. Preserve the original for release().
        if (!owned && selection != beatSelectors) savedSelect = selection;
        owned = true;
        blockEpoch = __atomic_load_n(&padBlockEpoch, __ATOMIC_ACQUIRE);
        valid = false;
        start = 0;
        if (reuse) return PadBusMeterStatus::Ok;
        // Use deltas from a fresh baseline. No counter reset is needed.
        if (!write(selectReg, beatSelectors) || !write(enableReg, enabled | 15u)) {
            const bool gxStillAwake = !__atomic_load_n(&padA750ResetInProgress, __ATOMIC_SEQ_CST) &&
                                      padA750GxAwakeRaw();
            if (gxStillAwake) {
                uint32_t curEn = 0;
                if (read(enableReg, curEn) && !isGxPoison(curEn))
                    (void)write(enableReg, curEn & ~15u);
                (void)write(selectReg, savedSelect);
            }
            abandonSoftwareState();
            return gxStillAwake ? PadBusMeterStatus::HardwareError : PadBusMeterStatus::GxUnavailable;
        }
        return PadBusMeterStatus::Ok;
    }
    PadBusMeterStatus sample(uint64_t now, bool ifpcSteadyAwake) {
        uint64_t ns = 0;
        if (start) absolutetime_to_nanoseconds(now - start, &ns);
        if (start && ns < 50000000 && blockEpoch == __atomic_load_n(&padBlockEpoch, __ATOMIC_ACQUIRE))
            return PadBusMeterStatus::Ok;
        PadA750GxMmioScope gxScope(ifpcSteadyAwake);
        // A soft reset invalidates the baseline even when GX is already awake again.
        if (!gxScope || blockEpoch != __atomic_load_n(&padBlockEpoch, __ATOMIC_ACQUIRE)) {
            abandonSoftwareState();
            return PadBusMeterStatus::GxUnavailable;
        }
        uint32_t enabled = 0, selection = 0;
        if (!read(enableReg, enabled) || isGxPoison(enabled) ||
            !read(selectReg, selection) || isGxPoison(selection)) {
            abandonSoftwareState();
            const bool gxStillAwake = !__atomic_load_n(&padA750ResetInProgress, __ATOMIC_SEQ_CST) &&
                                      padA750GxAwakeRaw();
            return (gxStillAwake && enabled != 0xdeadbeefu && selection != 0xdeadbeefu)
                ? PadBusMeterStatus::HardwareError : PadBusMeterStatus::GxUnavailable;
        }
        if ((enabled & 15u) != 15u || selection != beatSelectors) {
            const bool ifpcResetZero = __atomic_load_n(&padA750IfpcActive, __ATOMIC_ACQUIRE) != 0u &&
                                       (enabled & 15u) == 0u && selection == 0u;
            const bool gxStillAwake = !__atomic_load_n(&padA750ResetInProgress, __ATOMIC_SEQ_CST) &&
                                      padA750GxAwakeRaw();
            if (gxStillAwake && !ifpcResetZero) {
                return PadBusMeterStatus::HardwareError;
            }
            abandonSoftwareState();
            return PadBusMeterStatus::GxUnavailable;
        }
        uint64_t beats = 0;
        uint32_t nextPrev[4]{};
        for (unsigned i = 0; i < 4; ++i) {
            uint32_t current = 0;
            if (!read(low0 + i, current) || current == 0xdeadbeefu) {
                abandonSoftwareState();
                const bool gxStillAwake = !__atomic_load_n(&padA750ResetInProgress, __ATOMIC_SEQ_CST) &&
                                          padA750GxAwakeRaw();
                return (gxStillAwake && current != 0xdeadbeefu)
                    ? PadBusMeterStatus::HardwareError : PadBusMeterStatus::GxUnavailable;
            }
            beats += uint32_t(current - previous[i]);
            nextPrev[i] = current;
        }
        for (unsigned i = 0; i < 4; ++i) previous[i] = nextPrev[i];
        start = now;
        // At 66 GB/s even one channel cannot wrap its low word in 200 ms.
        // A domain reset or scheduling gap invalidates the affected window.
        valid = ns && ns <= 200000000 && beats * 32 <= (ns / 1000 + 1) * padFullDdrKbps / 1000;
        if (valid) {
            const uint64_t wholeBeatsPerUs = beats / (ns / 1000);
            const uint32_t measured = uint32_t((wholeBeatsPerUs * 32 * 1000000) >> 20);
            mbps = ((measured + 249) / 250) * 250;
            __atomic_store_n(&padBusMeasuredMBps, mbps, __ATOMIC_RELAXED);
            __atomic_add_fetch(&padBusWindows, 1u, __ATOMIC_RELAXED);
        } else if (ns) __atomic_add_fetch(&padBusRejected, 1u, __ATOMIC_RELAXED);
        return PadBusMeterStatus::Ok;
    }
};

static bool padGpuVote(unsigned level, uint32_t measuredMBps = 0, bool boostIb = false,
                       uint32_t *outFailStage = nullptr, uint32_t *outHfiError = nullptr)
{
    if (outFailStage) *outFailStage = 0u;
    if (outHfiError) *outHfiError = 0u;
    auto recordFail = [&](uint32_t stage, uint32_t busVote, uint32_t st, uint32_t err) {
        __atomic_store_n(&padDcvsLastFailStage, stage, __ATOMIC_RELAXED);
        __atomic_store_n(&padDcvsLastFailLevel, level, __ATOMIC_RELAXED);
        __atomic_store_n(&padDcvsLastFailBusVote, busVote, __ATOMIC_RELAXED);
        __atomic_store_n(&padDcvsLastFailStatus, st, __ATOMIC_RELAXED);
        __atomic_store_n(&padDcvsLastFailError, err, __ATOMIC_RELAXED);
        if (outFailStage) *outFailStage = stage;
        if (outHfiError) *outHfiError = err;
    };
    unsigned bandwidth = 0;
    if (ShengGmuPerfVote(level, &bandwidth) != level || !bandwidth) {
        recordFail(1u, bandwidth, 0u, 0u);
        return false;
    }
    // Stock SM8650 FDT (qcom,gpu-pwrlevels-0) allows qcom,bus-max = 9 (66.0 GB/s + ACV)
    // across OPPs 8..12 (680..903 MHz). Escalate IB to bus-max when thermally/yield capped
    // or under heavy memory traffic so dropping 903 -> 834/770/680 MHz does not starve LPDDR5X.
    if (boostIb && level >= 8u && padDdrLevels > 1u && bandwidth < padDdrLevels - 1u) {
        bandwidth = padDdrLevels - 1u;
    }
    uint32_t busVote = bandwidth;
    if (padGpuAverageBwState == 2) {
        if (bandwidth >= padDdrLevels) {
            recordFail(2u, bandwidth, 0u, 0u);
            return false;
        }
        // kgsl_bus uses 25% of IB for a zero/default measurement.
        if (!measuredMBps) measuredMBps = uint32_t(uint64_t(padGpuDdrKbps[bandwidth]) * 25 / 100000);
        const uint32_t quantized = measuredMBps >= padFullDdrKbps / 1000 ? 0xfffe :
            uint32_t(uint64_t(measuredMBps) * 1000 * 65536 / padFullDdrKbps);
        busVote |= ((quantized ? quantized : 1) << 16) | 0x100;
    }
    const uint32_t vote[] = {1, level, busVote};
    uint32_t header = 0, error = 0;
    __atomic_add_fetch(&padDcvsHfiTotalSent, 1ull, __ATOMIC_RELAXED);
    const auto rc = padA750HfiExchange(30, vote, 3, header, error, nullptr, &padVoteAckWithoutIrq);
    if (rc != AdrenoHfiSuccess || error) {
        // The governor is the only writer. Retain the first cause across retries.
        if (!__atomic_load_n(&padVoteFirstFailure, __ATOMIC_RELAXED)) {
            __atomic_store_n(&padVoteFirstFwError, error, __ATOMIC_RELAXED);
            __atomic_store_n(&padVoteFirstFailure, uint32_t(rc == AdrenoHfiSuccess ?
                             AdrenoHfiFirmwareError : rc), __ATOMIC_RELEASE);
        }
        recordFail(3u, busVote, uint32_t(rc), error);
        return false;
    }
    __atomic_store_n(&padA750HfiVoteResyncPending, 0u, __ATOMIC_RELEASE);
    if (padGpuAverageBwState == 2) {
        ++padGpuAverageBwVotes;
        __atomic_store_n(&padBusAppliedMBps, measuredMBps, __ATOMIC_RELAXED);
    }
    native_gpu_dcvs[1] = level;
    native_gpu_dcvs[2] = native_gpu_dcvs[2] + 1;
    if (padGpuMHz[level] > __atomic_load_n(&padDcvsPeakMHz, __ATOMIC_RELAXED))
        __atomic_store_n(&padDcvsPeakMHz, padGpuMHz[level], __ATOMIC_RELAXED);
    return true;
}

static void padGovernA750()
{
    auto thermal = padMapA750Mmio(padGpuThermalBase, 0x100);
    int temperature = 0;
    if (!thermal) {
        __atomic_store_n(&padDcvsState, 5u, __ATOMIC_SEQ_CST);
        return;
    }
    // TSENS may start converting after GX becomes available. Keep the boot
    // vote until all eight stock zones have supplied valid temperatures.
    // Slice sleeps to <= 25 ms so a system sleep handshake (500 ms budget)
    // or shutdown stops the governor promptly even during exponential backoff.
    for (unsigned delayMs = 32u; !padGpuTemperature(thermal->getVirtualAddress(), temperature);) {
        for (unsigned sleptMs = 0u; sleptMs < delayMs; ) {
            if (__atomic_load_n(&padGpuSleepRequest, __ATOMIC_SEQ_CST) != 0u ||
                !padA750GraphicsLive || padA750GmuDevice.hfi.poisoned) {
                __atomic_store_n(&padDcvsState, 4u, __ATOMIC_SEQ_CST);
                return;
            }
            const unsigned stepMs = (delayMs - sleptMs < 25u) ? (delayMs - sleptMs) : 25u;
            IOSleep(stepMs);
            sleptMs += stepMs;
        }
        if (__atomic_load_n(&padGpuSleepRequest, __ATOMIC_SEQ_CST) != 0u ||
            !padA750GraphicsLive || padA750GmuDevice.hfi.poisoned) {
            __atomic_store_n(&padDcvsState, 4u, __ATOMIC_SEQ_CST);
            return;
        }
        if (delayMs < 1024u) delayMs *= 2u;
    }
    __atomic_store_n(&padDcvsState, 2u, __ATOMIC_SEQ_CST);
    uint32_t selected = 0, enabled = 0, mask = 0, previous = 0;
    if (!padA750HfiHealthy() || padReadA750HfiCore(padCounterSelect, selected) ||
        padReadA750HfiCore(padCounterEnable, enabled) || padReadA750HfiCore(padBusyMask, mask) ||
        enabled == UINT32_MAX || selected == UINT32_MAX || mask == UINT32_MAX) {
        __atomic_store_n(&padDcvsExitReason, 6u, __ATOMIC_RELAXED);
        __atomic_store_n(&padDcvsState, 4u, __ATOMIC_SEQ_CST);
        return;
    }
    if ((enabled & 1) && ((selected & 0xff) != 0x20 || mask != 0xff000000)) {
        __atomic_store_n(&padDcvsExitReason, 6u, __ATOMIC_RELAXED);
        __atomic_store_n(&padDcvsState, 4u, __ATOMIC_SEQ_CST);
        return;
    }
    if (!(enabled & 1) && (padWriteA750HfiCore(padBusyMask, 0xff000000) ||
        padWriteA750HfiCore(padCounterSelect, (selected & ~0xffu) | 0x20) ||
        padWriteA750HfiCore(padCounterEnable, enabled | 1))) {
        __atomic_store_n(&padDcvsExitReason, 6u, __ATOMIC_RELAXED);
        __atomic_store_n(&padDcvsState, 4u, __ATOMIC_SEQ_CST);
        return;
    }
    if (padReadA750HfiCore(padBusyLow, previous)) {
        __atomic_store_n(&padDcvsExitReason, 6u, __ATOMIC_RELAXED);
        __atomic_store_n(&padDcvsState, 4u, __ATOMIC_SEQ_CST);
        return;
    }
    uint32_t prevIfpc = 0;
    (void)padReadA750HfiCore(kPadGmuRegPwrCntXo4Low, prevIfpc);
    uint64_t previousTime = mach_absolute_time(), quiet = 0, window = 0, busyWindow = 0;
    uint64_t stepCooldownNs = 0;
    uint64_t lastRbbmSampleNs = 0;
    constexpr unsigned kRingCap = 32u;
    uint64_t ringBusy[kRingCap] = {}, ringNs[kRingCap] = {};
    uint32_t ringOver8[kRingCap] = {};
    uint32_t ringFenceMiss[kRingCap] = {};
    uint32_t ringBeforeMiss[kRingCap] = {};
    uint32_t ringLatches[kRingCap] = {};
    uint32_t prevOver8 = native_adreno_job_time[2];
    uint32_t prevBeforeMiss = &opd2404_display_cadence
        ? __atomic_load_n(&opd2404_display_cadence[6], __ATOMIC_RELAXED) : 0u;
    uint32_t prevFenceMiss = &opd2404_display_cadence
        ? __atomic_load_n(&opd2404_display_cadence[7], __ATOMIC_RELAXED) : 0u;
    uint32_t prevLatches = &opd2404_direct_latches
        ? __atomic_load_n(&opd2404_direct_latches, __ATOMIC_RELAXED) : 0u;
    uint64_t lastSwapAbs = 0, uiAnimHoldUntil = 0, uiAnimHoldAbs = 0;
    nanoseconds_to_absolutetime(400000000ull, &uiAnimHoldAbs);
    unsigned ringIdx = 0;
    uint64_t residency[padTopLevel + 1] = {};
    uint32_t previousCycles = 0;
    unsigned previousLevel = 0;
    bool haveCycles = false;
    bool cooling = false;
    const unsigned hwTop = ShengGmuPerfVote(padTopLevel, nullptr);
    const unsigned hfiMaxLevel = __atomic_load_n(&padA750HfiMaxGpuLevel, __ATOMIC_ACQUIRE);
    unsigned effTopLevel = (hwTop >= 1u && hwTop < padTopLevel) ? hwTop : padTopLevel;
    if (hfiMaxLevel >= 1u && hfiMaxLevel < effTopLevel) effTopLevel = hfiMaxLevel;
    const unsigned tableTop = effTopLevel;
    unsigned thermalCap = effTopLevel;
    uint64_t thermalHotNs = 0;
    uint64_t thermalCoolNs = 0;
    uint64_t thermalTrendNs = 0;
    int thermalRefTemp = 0;
    unsigned cpuYieldCap = effTopLevel;
    uint64_t cpuYieldHotNs = 0;
    uint64_t cpuYieldCoolNs = 0;
    unsigned level = native_gpu_dcvs[1];
    if (level < 1u || level > effTopLevel) level = 1u;
    unsigned ceiling = effTopLevel < 4u ? effTopLevel : 4u, extended = 0, average = 0;
    PE_get_default("opd2404-gpu-stock-dvfs", &extended, sizeof(extended));
    PE_get_default("opd2404-gpu-average-bw", &average, sizeof(average));
    __atomic_store_n(&native_gpu_dcvs[0], 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&padDcvsState, 3u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&padDcvsExitReason, 0u, __ATOMIC_RELAXED);
    if (padGpuMHz[level] > __atomic_load_n(&padDcvsPeakMHz, __ATOMIC_RELAXED))
        __atomic_store_n(&padDcvsPeakMHz, padGpuMHz[level], __ATOMIC_RELAXED);
    bool eligible = false;
    bool ifpcPaused = false;
    bool autoIfpcPause = false;
    uint64_t ifpcIdleNs = 0;
    unsigned ifpcSteadyTicks = 0;
    PadGpuBusMeter meter{};
    pad_a750::BusMeterBackoff busBackoff{};
    pad_a750::GovernorVoteBackoff voteBackoff{};
    __atomic_store_n(&padDcvsDynamicCap, 0u, __ATOMIC_RELAXED);
    uint32_t lastMeasured = 0;
    bool lastBoostIb = false;
    bool forceVoteResync = (__atomic_load_n(&padA750HfiVoteResyncPending, __ATOMIC_ACQUIRE) != 0u);
    uint64_t fullBusyNs = 0, noWorkNs = 0;
    uint64_t hrFenceHold8Until = 0, hrFenceHold10Until = 0;
    for (;;) {
        const bool suspend = __atomic_load_n(&padGpuSleepRequest, __ATOMIC_SEQ_CST) != 0;
        if (suspend) {
            autoIfpcPause = false;
            ifpcIdleNs = 0;
            __atomic_store_n(&padPendingDisplayWait, uint64_t(0), __ATOMIC_SEQ_CST);
            __atomic_store_n(&padPendingSubmitWake, uint64_t(0), __ATOMIC_SEQ_CST);
            __atomic_store_n(&padPendingInputWake, uint64_t(0), __ATOMIC_SEQ_CST);
        }
        const bool manualPause = __atomic_load_n(&opd2404_gpu_ifpc_pause, __ATOMIC_RELAXED) != 0;
        const bool wantPause = !suspend && (manualPause || autoIfpcPause);
        if (wantPause != ifpcPaused) {
            if (!wantPause) {
                if (padBusMeterState == 1u) {
                    const bool gxAwakeForRelease = !__atomic_load_n(&padA750IfpcActive, __ATOMIC_ACQUIRE) ||
                        (__atomic_load_n(&padA750IfpcPaused, __ATOMIC_ACQUIRE) && padA750GxAwake());
                    meter.release(gxAwakeForRelease);
                    __atomic_store_n(&padBusMeterState, 0u, __ATOMIC_RELAXED);
                }
                __atomic_store_n(&padA750IfpcPaused, 0u, __ATOMIC_RELEASE);
                ifpcSteadyTicks = 0;
            }
            padA750KeepaliveSet(wantPause);
            ifpcPaused = wantPause;
            if (wantPause) ifpcSteadyTicks = 0;
        }
        if (__atomic_load_n(&padA750HfiVoteResyncPending, __ATOMIC_ACQUIRE) != 0u) {
            forceVoteResync = true;
        }
        if (suspend && (forceVoteResync || level != 1u || lastMeasured != 0u || lastBoostIb) && padA750HfiHealthy()) {
            if (padBusMeterState == 1u) {
                meter.abandonSoftwareState();
                __atomic_store_n(&padBusMeterState, 0u, __ATOMIC_RELAXED);
            }
            if (padGpuVote(1u, 0u, false)) {
                level = 1u;
                lastMeasured = 0u;
                lastBoostIb = false;
                forceVoteResync = false;
            } else if (__atomic_load_n(&padA750HfiVoteResyncPending, __ATOMIC_ACQUIRE) != 0u) {
                forceVoteResync = true;
            }
        }
        bool parked = false;
        if (level == 1 && !ifpcPaused && (suspend || noWorkNs >= 3000000000ull) &&
            padA750IdleSnapshot(suspend)) {
            if (padBusMeterState == 1u) {
                meter.abandonSoftwareState();
                __atomic_store_n(&padBusMeterState, 0u, __ATOMIC_RELAXED);
            }
            parked = padParkGpuGovernor(suspend);
            noWorkNs = 0;
            if (parked) {
                // Rebase counters after an unbounded wait (possibly a CNTVCT
                // discontinuity). Keep the pending submit for the boost below.
                if (padReadA750HfiCore(padBusyLow, previous)) {
                    __atomic_store_n(&padDcvsExitReason, 1u, __ATOMIC_RELAXED);
                    break;
                }
                previousTime = mach_absolute_time();
                haveCycles = false;
            }
        }
        const bool early = parked || padWaitForDisplayDemand(eligible, extended ? 12 : 32, previousTime);
        uint32_t ticks = 0;
        if (!padA750HfiHealthy()) {
            __atomic_store_n(&padDcvsExitReason, 2u, __ATOMIC_RELAXED);
            break;
        }
        if (padReadA750HfiCore(padBusyLow, ticks)) {
            __atomic_store_n(&padDcvsExitReason, 3u, __ATOMIC_RELAXED);
            break;
        }
        __atomic_add_fetch(&padDcvsTicks, 1u, __ATOMIC_RELAXED);
        const uint64_t firstHint = __atomic_exchange_n(&padPendingDisplayWait, uint64_t(0), __ATOMIC_ACQ_REL);
        const uint64_t submitWake = __atomic_exchange_n(&padPendingSubmitWake, uint64_t(0), __ATOMIC_ACQ_REL);
        const uint64_t inputWake = __atomic_exchange_n(&padPendingInputWake, uint64_t(0), __ATOMIC_ACQ_REL);
        const uint64_t now = mach_absolute_time();
        uint64_t nowNs = 0;
        absolutetime_to_nanoseconds(now, &nowNs);
        const bool lpmActive = &opd2404_lpm_mode && __atomic_load_n(&opd2404_lpm_mode, __ATOMIC_RELAXED) != 0;
        const int perfProfile = (&opd2404_perf_profile != nullptr)
            ? __atomic_load_n(&opd2404_perf_profile, __ATOMIC_RELAXED) : 1;
        const bool ecoOrLpm = lpmActive || (perfProfile == 0);
        const bool gpuInputActive = !ecoOrLpm && gGpuInputBoost.isActive(nowNs);
        if (firstHint) {
            uint64_t delay;
            absolutetime_to_nanoseconds(now - firstHint, &delay);
            __atomic_add_fetch(&padGovernorHintDelayUs, delay / 1000, __ATOMIC_RELAXED);
            __atomic_add_fetch(&padGovernorHintSamples, 1u, __ATOMIC_RELAXED);
        }
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(now - previousTime, &ns);
        const uint64_t busyNs = uint64_t(uint32_t(ticks - previous)) * 625 / 12;
        previous = ticks;
        previousTime = now;
        // Drop to the stock floor on a missing sensor or an anomalous counter.
        if (parked && ns < 1000) ns = 1000;
        const bool validBusy = ns && ns <= 1000000000 && busyNs <= ns + 1000000;
        const bool observed = validBusy && padGpuTemperature(thermal->getVirtualAddress(), temperature);
        // Match stock OPD2404 Android step_wise thermal governor on thermal_zone41..48:
        // - Stock 95.0 C trip (`padGpuTrip`) steps ceiling down 1 OPP level per 150 ms
        //   (903 -> 834 -> 770 -> 720 -> ... MHz) while preserving active DRAM BW voting,
        //   instead of bang-bang slamming to 231 MHz / 534 MB/s and oscillating back to 903 MHz.
        // - Emergency hard cutoff on missing sensor or >= 105.0 C (still 10 C below 115 C HW crit).
        constexpr int coolingTemperature = padGpuTrip;
        constexpr int resumeTemperature = coolingTemperature - padGpuHysteresis;
        constexpr int emergencyTemperature = padGpuTrip + 100;
        if (!validBusy) __atomic_fetch_add(&padInvalidBusySamples, 1u, __ATOMIC_RELAXED);
        else if (!observed) __atomic_fetch_add(&padInvalidSensors, 1u, __ATOMIC_RELAXED);
        else if (temperature >= coolingTemperature)
            __atomic_fetch_add(&padHotSamples, 1u, __ATOMIC_RELAXED);
        if (!observed || temperature >= emergencyTemperature) {
            cooling = true;
            thermalCap = 1u;
            thermalHotNs = 0;
            thermalCoolNs = 0;
            thermalTrendNs = 0;
            thermalRefTemp = temperature;
            cpuYieldCap = ceiling;
            cpuYieldHotNs = 0;
            cpuYieldCoolNs = 0;
        } else {
            if (cooling && temperature <= resumeTemperature) {
                cooling = false;
                thermalCap = ceiling >= 2u ? ceiling - 1u : 1u;
                thermalHotNs = 0;
                thermalCoolNs = 0;
                thermalTrendNs = 0;
                thermalRefTemp = temperature;
            }
            if (!cooling && extended) {
                if (thermalRefTemp == 0) thermalRefTemp = temperature;
                if (temperature >= coolingTemperature) {
                    __atomic_fetch_add(&padCoolingSamples, 1u, __ATOMIC_RELAXED);
                    thermalCoolNs = 0;
                    // Match stock OPD2404 Android gov_step_wise.c trend-aware control on
                    // tj_cfg = 95.0 C / hysteresis = 5.0 C:
                    // - First step from ceiling drops 1 OPP after 24 ms sustained >= 95.0 C.
                    // - Subsequent steps ONLY drop 1 OPP per 150 ms (100 ms if >= 98.0 C) when
                    //   temperature is rising or flat (>= thermalRefTemp). If temperature is
                    //   actively dropping while >= 95.0 C, HOLD thermalCap instead of slamming
                    //   down to 578 MHz on transient hot-spot spikes.
                    if (thermalCap >= ceiling) {
                        thermalHotNs += ns;
                        if (thermalHotNs >= 24000000ull) {
                            if (thermalCap > 1u) --thermalCap;
                            thermalHotNs = 0;
                            thermalTrendNs = 0;
                            thermalRefTemp = temperature;
                        }
                    } else if (temperature >= thermalRefTemp) {
                        thermalHotNs += ns;
                        thermalTrendNs = 0;
                        const uint64_t downWindow =
                            (temperature >= coolingTemperature + 30) ? 100000000ull : 150000000ull;
                        if (thermalHotNs >= downWindow) {
                            if (thermalCap > 1u) --thermalCap;
                            thermalHotNs = 0;
                            thermalRefTemp = temperature;
                        }
                    } else {
                        // Actively cooling while still >= 95.0 C: hold current OPP cap.
                        thermalHotNs = 0;
                        thermalTrendNs += ns;
                        if (thermalTrendNs >= 150000000ull) {
                            thermalRefTemp = temperature;
                            thermalTrendNs = 0;
                        }
                    }
                } else if (temperature <= resumeTemperature) {
                    // Below stock 5.0 C hysteresis (<= 90.0 C): release thermal ceiling fully.
                    thermalHotNs = 0;
                    thermalCoolNs = 0;
                    thermalTrendNs = 0;
                    thermalRefTemp = temperature;
                    thermalCap = ceiling;
                } else {
                    // 90.1..94.9 C: below trip. Match Android step_wise recovery by stepping
                    // UP +1 OPP every 100 ms when <= 94.0 C or actively dropping (< thermalRefTemp),
                    // tracking stock Android's 903 <-> 834 <-> 770 MHz equilibrium at 93.4-94.6 C.
                    thermalHotNs = 0;
                    thermalTrendNs += ns;
                    if (temperature <= coolingTemperature - 10 || temperature < thermalRefTemp) {
                        thermalCoolNs += ns;
                        if (thermalCap < ceiling && thermalCoolNs >= 100000000ull) {
                            ++thermalCap;
                            thermalCoolNs = 0;
                            thermalTrendNs = 0;
                            thermalRefTemp = temperature;
                        }
                    } else {
                        thermalCoolNs = 0;
                    }
                    if (thermalTrendNs >= 100000000ull) {
                        thermalRefTemp = temperature;
                        thermalTrendNs = 0;
                    }
                    if (thermalCap > ceiling) thermalCap = ceiling;
                }
            }
        }
        const uint64_t busy = observed ? (busyNs < ns ? busyNs : ns) : 0;
        const unsigned percent = observed ? unsigned(busy * 100 / ns) : 0;
        // True ~64 ms time-windowed rolling average (matching Android KGSL msm-adreno-tz)
        // across up to 32 ticks so early display wakes (~2-4 ms) cannot shrink the window
        // down to a single 60 FPS busy burst and falsely pin 903 MHz at 40% real load!
        const uint32_t curOver8 = native_adreno_job_time[2];
        const uint32_t over8Delta = uint32_t(curOver8 - prevOver8);
        prevOver8 = curOver8;
        const uint32_t curBeforeMiss = &opd2404_display_cadence
            ? __atomic_load_n(&opd2404_display_cadence[6], __ATOMIC_RELAXED) : 0u;
        const uint32_t beforeMissDelta = uint32_t(curBeforeMiss - prevBeforeMiss);
        prevBeforeMiss = curBeforeMiss;
        const uint32_t curFenceMiss = &opd2404_display_cadence
            ? __atomic_load_n(&opd2404_display_cadence[7], __ATOMIC_RELAXED) : 0u;
        const uint32_t fenceMissDelta = uint32_t(curFenceMiss - prevFenceMiss);
        prevFenceMiss = curFenceMiss;
        const uint32_t curLatches = &opd2404_direct_latches
            ? __atomic_load_n(&opd2404_direct_latches, __ATOMIC_RELAXED) : 0u;
        const uint32_t latchDelta = uint32_t(curLatches - prevLatches);
        prevLatches = curLatches;
        if (latchDelta) lastSwapAbs = now;
        if (observed) {
            ringBusy[ringIdx] = busy;
            ringNs[ringIdx] = ns;
            ringOver8[ringIdx] = over8Delta;
            ringFenceMiss[ringIdx] = fenceMissDelta;
            ringBeforeMiss[ringIdx] = beforeMissDelta;
            ringLatches[ringIdx] = latchDelta;
            ringIdx = (ringIdx + 1u) & (kRingCap - 1u);
            stepCooldownNs += ns;
        }
        uint64_t sumBusy = 0, sumNs = 0;
        uint32_t sumOver8 = 0, sumFenceMiss = 0, sumBeforeMiss = 0, sumLatches = 0;
        for (unsigned r = 0; r < kRingCap; ++r) {
            const unsigned idx = (ringIdx - 1u - r) & (kRingCap - 1u);
            if (!ringNs[idx]) break;
            sumBusy += ringBusy[idx];
            sumNs += ringNs[idx];
            sumOver8 += ringOver8[idx];
            sumFenceMiss += ringFenceMiss[idx];
            sumBeforeMiss += ringBeforeMiss[idx];
            sumLatches += ringLatches[idx];
            if (sumNs >= 64000000ull) break;
        }
        const unsigned avgPct = (observed && sumNs) ? unsigned(sumBusy * 100 / sumNs) : percent;
        if (observed && percent >= 92) fullBusyNs += ns;
        else fullBusyNs = 0;
        __atomic_store_n(&padDcvsBusy, avgPct, __ATOMIC_RELAXED);
        __atomic_store_n(&opd2404_gpu_busy_pct, avgPct, __ATOMIC_RELAXED);
        // Observe CX-domain IFPC collapse count (XOCLK_4) and GX power/clock state.
        uint32_t curIfpc = 0, curPwrClk = 0, ifpcDelta = 0;
        if (!padReadA750HfiCore(kPadGmuRegPwrCntXo4Low, curIfpc)) {
            ifpcDelta = uint32_t(curIfpc - prevIfpc);
            prevIfpc = curIfpc;
            if (ifpcDelta) __atomic_add_fetch(&padA750IfpcCount, uint64_t(ifpcDelta), __ATOMIC_RELAXED);
        }
        if (!padReadA750HfiCore(kPadGmuRegGfxPwrClkStatus, curPwrClk))
            __atomic_store_n(&padA750GfxPwrClkStatus, curPwrClk, __ATOMIC_RELAXED);
        const int activePanelHz = &opd2404_panel_active_hz
            ? __atomic_load_n(&opd2404_panel_active_hz, __ATOMIC_RELAXED) : 120;
        const bool highRefreshPanel = activePanelHz >= 90;
        const bool fastCadence = highRefreshPanel && padHighRateWindow(
            static_cast<unsigned>(activePanelHz), sumLatches, sumNs, avgPct,
            sumOver8 || sumBeforeMiss || sumFenceMiss);
        // Active-load IFPC suppression: hold GMU keepalive whenever the GPU is under sustained
        // 3D/compute load or high-rate 120 Hz UI animation to avoid GX power-collapse +
        // AHB fence stalls (200-400 us each), releasing back to full IFPC after 200 ms of low
        // load so loading screens (15-22% busy, <60 Hz) and idle desktop stay cool like Android.
        const bool ifpcWantPause = observed &&
            (avgPct >= 35u || percent >= 50u || gpuInputActive ||
             (fastCadence && (avgPct >= 6u || percent >= 12u)) ||
             (highRefreshPanel && now < uiAnimHoldUntil && (sumLatches >= 1u || latchDelta >= 1u)) ||
             (submitWake != 0 && (level <= 2u || avgPct >= 25u || (highRefreshPanel && sumLatches >= 2u))));
        if (ifpcWantPause) {
            autoIfpcPause = true;
            ifpcIdleNs = 0;
        } else if (autoIfpcPause) {
            if (!observed || ((!highRefreshPanel ? sumLatches < 4u : !fastCadence) &&
                              !(now < uiAnimHoldUntil && sumLatches >= 1u) &&
                              avgPct < 22u && percent < 28u)) {
                ifpcIdleNs += ns;
                if (ifpcIdleNs >= 200000000ull) {
                    autoIfpcPause = false;
                    ifpcIdleNs = 0;
                }
            } else {
                ifpcIdleNs = 0;
            }
        }
        if (ifpcPaused && ifpcDelta == 0 && padA750GxAwake()) {
            if (ifpcSteadyTicks < 2u) ++ifpcSteadyTicks;
            if (ifpcSteadyTicks >= 2u) {
                __atomic_store_n(&padA750IfpcPaused, 1u, __ATOMIC_RELEASE);
            }
        } else {
            ifpcSteadyTicks = 0;
            __atomic_store_n(&padA750IfpcPaused, 0u, __ATOMIC_RELEASE);
        }
        // A7xx RBBM ALWAYS_COUNT counts GX cycles (slot selector zero).
        // Under IFPC, only sample while GX is actively busy and awake under keepalive,
        // and require ifpcDelta == 0 so a mid-tick GX collapse never corrupts the delta.
        auto &io = padA750GmuDevice.io;
        uint32_t selector = UINT32_MAX, cycles = 0;
        bool counted = false;
        // Under IFPC, only sample GX RBBM ALWAYS_COUNT while active-load IFPC pause has
        // steadily held keepalive across >= 2 DCVS ticks with zero collapse and GX awake.
        const bool ifpcSteadyAwake = !__atomic_load_n(&padA750IfpcActive, __ATOMIC_ACQUIRE) ||
            (__atomic_load_n(&padA750IfpcPaused, __ATOMIC_ACQUIRE) && ifpcDelta == 0 && padA750GxAwake());
        const bool rbbmPeriodicDue = observed && busyNs > 0 && nowNs >= lastRbbmSampleNs &&
            (nowNs - lastRbbmSampleNs) >= 250000000ull;
        if (extended && (percent >= 50 || rbbmPeriodicDue)) {
            PadA750GxMmioScope gxScope(ifpcSteadyAwake);
            if (gxScope) {
                counted = !io.read32(io.cookie, ShengGmuGpu, 0x507 * 4, &selector) &&
                    !selector && !io.read32(io.cookie, ShengGmuGpu, 0x31c * 4, &cycles);
            }
        }
        if (counted && haveCycles && ifpcDelta == 0 && previousLevel == level && observed &&
            (percent >= 85 || (busyNs >= 1000000ull && rbbmPeriodicDue))) {
            const uint64_t denomNs = (percent >= 85) ? ns : busyNs;
            const unsigned mhz = denomNs ? unsigned(uint64_t(uint32_t(cycles - previousCycles)) * 1000 / denomNs) : 0u;
            if (mhz && mhz <= 1000) {
                __atomic_store_n(&padRbbmCyclesMHz, mhz, __ATOMIC_RELAXED);
                __atomic_store_n(&padRbbmLastLevel, level, __ATOMIC_RELAXED);
                __atomic_store_n(&padRbbmLastBusyPct, percent, __ATOMIC_RELAXED);
                if (mhz > padRbbmPeakMHz) __atomic_store_n(&padRbbmPeakMHz, mhz, __ATOMIC_RELAXED);
                __atomic_add_fetch(&padRbbmActiveSamples, 1u, __ATOMIC_RELAXED);
                lastRbbmSampleNs = nowNs;
            }
        }
        previousCycles = cycles;
        previousLevel = level;
        haveCycles = counted;
        if (extended && __atomic_load_n(&padA750GraphicsReady, __ATOMIC_ACQUIRE) &&
            padA750Accelerator && !cooling && observed) {
            const bool ceilingExpanded = (ceiling < effTopLevel);
            if (ceilingExpanded) {
                ceiling = effTopLevel;
                if (temperature <= resumeTemperature) {
                    thermalCap = ceiling;
                    cpuYieldCap = ceiling;
                }
            }
            const bool wantBcl = __atomic_load_n(&opd2404_gpu_bcl, __ATOMIC_RELAXED) != 0;
            const uint32_t curBcl = __atomic_load_n(&padDcvsBcl, __ATOMIC_RELAXED);
            if (wantBcl && curBcl != 1u && curBcl != 2u) {
                // Optional GMU BCL feature control (off by default on macOS without bcl_pmic5.ko
                // to prevent unconfigured PM8550B BCL pulses from clamping GX to 209/288 MHz).
                const uint32_t command[] = {11, 1, 1};
                uint32_t header = 0, error = 0;
                const auto result = padA750HfiExchange(11, command, 3, header, error);
                const bool accepted = result == AdrenoHfiSuccess && !error;
                __atomic_store_n(&padDcvsBclError, result == AdrenoHfiSuccess ? error : uint32_t(result), __ATOMIC_RELAXED);
                __atomic_store_n(&padDcvsBcl, accepted ? 1u : 2u, __ATOMIC_RELAXED);
            } else if (!wantBcl && curBcl == 1u) {
                const uint32_t command[] = {11, 0, 0};
                uint32_t header = 0, error = 0;
                const auto result = padA750HfiExchange(11, command, 3, header, error);
                if (result == AdrenoHfiSuccess && !error) {
                    __atomic_store_n(&padDcvsBcl, 3u, __ATOMIC_RELAXED);
                }
            }
        }
        if (extended && average == 1 && !padGpuAverageBwState &&
            __atomic_load_n(&padA750GraphicsReady, __ATOMIC_ACQUIRE) && padA750Accelerator) {
            const uint32_t query[] = {122, 0};  // HFI_VALUE_GMU_AB_VOTE
            uint32_t header = 0, error = 0, capability = 0;
            const auto rc = padA750HfiExchange(12, query, 2, header, error, &capability);
            padGpuAverageBwState = rc == AdrenoHfiSuccess && !error && capability == 1 ? 2 : 1;
        }
        const uint64_t wait = __atomic_load_n(&padLastDisplayWait, __ATOMIC_RELAXED);
        uint64_t ageNs = UINT64_MAX;
        if (wait && now >= wait) absolutetime_to_nanoseconds(now - wait, &ageNs);
        uint64_t swapAgeNs = UINT64_MAX;
        if (lastSwapAbs && now >= lastSwapAbs) absolutetime_to_nanoseconds(now - lastSwapAbs, &swapAgeNs);
        // Track active display swap cadence (opd2404_direct_latches) in addition to fence waits
        // so 120 Hz UI animations with UntilFenceReady==0 (e.g. Finder Genie, WindowMove_Opaque,
        // Sheet, SmoothScroll) never lose displayBound and sawtooth down to 231-578 MHz.
        const unsigned instantPct = percent > avgPct ? percent : avgPct;
        const bool activeDisplaySwaps = (swapAgeNs <= 300000000ull) && (sumLatches >= 2u || latchDelta >= 1u);
        const bool highRateAnim = fastCadence && activeDisplaySwaps;
        const bool displayBound = extended && ceiling == effTopLevel && observed &&
            (avgPct >= 3 || percent >= 12 || fenceMissDelta >= 1u || beforeMissDelta >= 1u) &&
            (ageNs <= 300000000ull || activeDisplaySwaps);
        const bool gpuLoadedForBoost = (avgPct >= 42u);
        const bool uiAnimNeedsBoost = highRateAnim && (avgPct >= 6u || percent >= 10u);
        if (displayBound &&
            (((gpuLoadedForBoost || uiAnimNeedsBoost || (highRefreshPanel && activeDisplaySwaps)) &&
              (fenceMissDelta >= 1u || (highRefreshPanel && (over8Delta >= 1u || beforeMissDelta >= 1u)))) ||
             (highRateAnim && beforeMissDelta >= 1u && (avgPct >= 6u || percent >= 10u)))) {
            uiAnimHoldUntil = now + uiAnimHoldAbs;
        }
        const bool uiAnimBoostActive = displayBound && (now < uiAnimHoldUntil) &&
            (avgPct >= 38u || activeDisplaySwaps);
        const unsigned lightFloor = (extended && ceiling == effTopLevel) ? 2u : 1u;
        unsigned target = level;
        if (cooling) {
            target = 1;
            quiet = 0;
            hrFenceHold8Until = 0;
            hrFenceHold10Until = 0;
        } else if ((avgPct >= 92 && sumNs >= 48000000ull) || (fullBusyNs >= 24000000ull && avgPct >= 55u)) {
            // Saturated heavy GPU load (Cyberpunk / 3DMark / Geekbench / llama): full 903 MHz
            // within 24 ms without letting 2-ms early-wake loading bursts blast to 903 MHz.
            target = ceiling;
            quiet = 0;
            stepCooldownNs = 0;
        } else if (displayBound && (fenceMissDelta >= 1u || sumFenceMiss >= 1u)) {
            // DPU missed 120 Hz VSync waiting on a GPU producer fence:
            // - For genuine high-rate UI animations even at
            //   10-25% GPU utilization (Mission Control, Genie, Settings), boost to 629-720 MHz
            //   so GPU finishes well inside the remaining post-CPU frame budget.
            // - For low-rate 20-60 FPS 3D loading screens (`!gpuLoadedForBoost && !highRateAnim`),
            //   keep the Android-like 366 MHz (lvl 3) cap to prevent thermal pre-heat.
            const bool uiHeavyAnim = highRateAnim ||
                (activeDisplaySwaps && (sumOver8 >= 1u || over8Delta >= 1u || avgPct >= 15u));
            const unsigned hrTarget = (gpuLoadedForBoost || uiHeavyAnim)
                ? pad_a750::highRefreshFenceMissTarget(
                    activePanelHz, temperature, ecoOrLpm, level, ceiling,
                    fenceMissDelta, sumFenceMiss, sumOver8, avgPct)
                : 0u;
            if (hrTarget > 0u && fenceMissDelta >= 1u) {
                hrFenceHold8Until = now + uiAnimHoldAbs;
                if (hrTarget >= 10u) {
                    hrFenceHold10Until = now + uiAnimHoldAbs;
                }
            }
            if (!gpuLoadedForBoost && !uiHeavyAnim) {
                const unsigned lightMissCap = ceiling >= 3u ? 3u : ceiling;
                if (level < lightMissCap) {
                    __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                    target = lightMissCap;
                    stepCooldownNs = 0;
                }
            } else if (!gpuLoadedForBoost && uiHeavyAnim) {
                const unsigned baseUiTarget = ((sumOver8 >= 1u || sumFenceMiss >= 2u) && ceiling >= 10u)
                    ? 10u
                    : (ceiling >= 8u ? 8u : ceiling);
                const unsigned uiTarget = hrTarget > baseUiTarget ? hrTarget : baseUiTarget;
                if (level < uiTarget) {
                    __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                    target = uiTarget;
                    stepCooldownNs = 0;
                }
            } else if (fenceMissDelta >= 1u) {
                const unsigned baseBump = (level < 8u && ceiling >= 8u)
                    ? 8u
                    : ((sumFenceMiss >= 2u) ? ceiling : (level + 2u <= ceiling ? level + 2u : ceiling));
                const unsigned bump = hrTarget > baseBump ? hrTarget : baseBump;
                if (level < bump) __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                target = bump > level ? bump : level;
                stepCooldownNs = 0;
            } else if (level < (hrTarget > 8u ? hrTarget : (ceiling >= 8u ? 8u : ceiling))) {
                const unsigned minMissLvl = hrTarget > 8u ? hrTarget : (ceiling >= 8u ? 8u : ceiling);
                __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                target = minMissLvl;
                stepCooldownNs = 0;
            } else if (level < ceiling && stepCooldownNs >= 24000000ull && sumFenceMiss >= 2u) {
                __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                target = level + 1u <= ceiling ? level + 1u : ceiling;
                stepCooldownNs = 0;
            }
            quiet = 0;
        } else if (displayBound && over8Delta >= 1u &&
                   (gpuLoadedForBoost || (highRefreshPanel && activeDisplaySwaps)) && level < ceiling) {
            // A >8 ms GPU job just completed while display is actively animating or loaded:
            // jump to ceiling (903 MHz) on sustained >8 ms frames or >=62% busy, or 770 MHz (lvl 10)
            // on the first >8 ms 3000x2120 UI animation frame (e.g. Finder Zoom / Mission Control).
            const unsigned over8Target = (avgPct >= 62u || sumOver8 >= 2u)
                ? ceiling
                : (ceiling >= 10u ? 10u : ceiling);
            if (level < over8Target) {
                __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                target = over8Target;
                stepCooldownNs = 0;
            }
            quiet = 0;
        } else if (displayBound && beforeMissDelta >= 1u &&
                   (avgPct >= 38u || (activeDisplaySwaps && (avgPct >= 8u || sumOver8 >= 1u))) &&
                   level < (sumOver8 >= 1u ? 9u : 7u) && ceiling >= 7u) {
            // CPU-side VSync miss (BeforeFenceQuery): lift GPU to 629-720 MHz so late-arriving
            // frames (e.g. AppKit window zoom steps) finish as fast as possible.
            const unsigned beforeTarget = (sumOver8 >= 1u && ceiling >= 9u) ? 9u : 7u;
            __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
            target = beforeTarget;
            stepCooldownNs = 0;
            quiet = 0;
        } else if ((submitWake != 0 || inputWake != 0) && extended && observed && ceiling >= 6u &&
                   (level < ((gpuInputActive && activePanelHz >= 120 && temperature < 750 && ceiling >= 8u) ? 8u : 6u)) &&
                   (gpuLoadedForBoost || gpuInputActive || (highRateAnim && avgPct >= 8u) ||
                    (level <= 2u && temperature < 750))) {
            // Cold-start interactive burst waking from 231..299 MHz idle (level <= 2) or active
            // 120 Hz UI animation: lift directly to 578 MHz (lvl 6) within 50 us of CP_RB_WPTR
            // so Frame 1 of green-button fullscreen / Mission Control / Genie never stalls at
            // 231 MHz (eliminating >16/33 ms cold-wake spikes), while 3D loading screens sitting
            // at level 3 (366 MHz) remain untouched and idle cursor blinks drop back in 200-400 ms.
            const unsigned desiredWake = (activePanelHz >= 120 && temperature < 750 && (highRateAnim || gpuInputActive))
                ? (ceiling >= 8u ? 8u : ceiling) : 6u;
            const unsigned wakeLvl = (avgPct >= 38u || highRateAnim || gpuInputActive || level <= 2u) ? desiredWake : 3u;
            if (level < wakeLvl) {
                __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                target = wakeLvl;
                stepCooldownNs = 0;
            }
            quiet = 0;
        } else if (displayBound && level < 6u && ceiling >= 6u && (avgPct >= 38u || (highRateAnim && avgPct >= 10u))) {
            // Cold-start 120 Hz animation burst waking from idle: step directly to efficient
            // 578 MHz (lvl 6); heavier load ramps smoothly to 680-903 MHz via busy thresholds.
            __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
            target = 6u;
            stepCooldownNs = 0;
            quiet = 0;
        } else if (avgPct >= 86 || (displayBound && gpuLoadedForBoost && instantPct >= 82)) {
            // Approaching frame budget: step up smoothly (+2 levels) with hysteresis.
            const uint64_t minCool = displayBound ? 24000000ull : 48000000ull;
            if (stepCooldownNs >= minCool || level <= 5u) {
                if (displayBound && level < ceiling)
                    __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                target = level + 2 <= ceiling ? level + 2 : ceiling;
                stepCooldownNs = 0;
            }
            quiet = 0;
        } else if (avgPct >= 78 || (displayBound && gpuLoadedForBoost && (instantPct >= 68 ||
                                    (sumOver8 >= 2u && instantPct >= 52 && level < 6u)))) {
            // Target the 58..68% GPU efficiency sweet-spot while eliminating 231->578 MHz ramp lag
            // on bursty 120 Hz UI/Maps frames.
            if (displayBound && level < 6u && ceiling >= 6u) {
                __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                target = 6u;
                stepCooldownNs = 0;
            } else {
                const uint64_t minCool = (instantPct >= 68) ? 32000000ull : 64000000ull;
                if (stepCooldownNs >= minCool || level <= 2u) {
                    if (level < ceiling)
                        __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                    target = level + 1 <= ceiling ? level + 1 : ceiling;
                    stepCooldownNs = 0;
                }
            }
            quiet = 0;
        } else if (displayBound && sumOver8 >= 1u && avgPct >= 38u && level <= 6u) {
            // Hold >= 578 MHz (lvl 6) whenever display is actively waiting on >8 ms 60 FPS frames
            // so GPU never dips to 500 MHz and misses 60 Hz VSync.
            if (level < 6u && ceiling >= 6u) {
                __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                target = 6u;
                stepCooldownNs = 0;
            }
            quiet = 0;
        } else if (avgPct < 3 && percent < 10 && !uiAnimBoostActive) {
            // Prompt two-stage idle drop: step down to low-voltage 422 MHz (lvl 4) after 200 ms,
            // then drop to level 1 (231 MHz) + full IFPC after 200 ms more (400 ms total idle).
            quiet += ns;
            if (level > 4u && ceiling >= 4u && quiet >= 200000000) {
                target = 4u;
                quiet = 0;
            } else if (level <= 4u && quiet >= 200000000) {
                target = 1;
                quiet = 0;
            }
        } else if (avgPct < (displayBound ? 58u : 66u)) {
            // While display is actively compositing (displayBound), keep GPU in the cool
            // 500-680 MHz efficiency band proportional to actual load rather than pinning
            // 770-903 MHz during light desktop scrolling.
            const unsigned baseUiFloor = uiAnimBoostActive
                ? ((avgPct >= 45u && ceiling >= 10u)
                    ? 10u
                    : ((sumOver8 >= 1u && ceiling >= 9u)
                        ? 9u
                        : ((avgPct >= 30u && ceiling >= 8u)
                            ? 8u
                            : ((sumFenceMiss >= 1u && ceiling >= 7u)
                                ? 7u
                                : (ceiling >= 6u ? 6u : ceiling)))))
                : ((highRateAnim && avgPct >= 10u && ceiling >= 6u)
                    ? 6u
                    : ((sumOver8 >= 1u && avgPct >= 38u && ceiling >= 6u)
                        ? 6u
                        : ((avgPct >= 36u && ceiling >= 5u)
                            ? 5u
                            : (((avgPct >= 24u || percent >= 40u) && ceiling >= 3u) ? 3u : lightFloor))));
            const unsigned hrFenceFloor = (uiAnimBoostActive && highRefreshPanel &&
                                           temperature < 750 && !ecoOrLpm)
                ? ((now < hrFenceHold10Until)
                    ? (ceiling >= 10u ? 10u : ceiling)
                    : ((now < hrFenceHold8Until) ? (ceiling >= 8u ? 8u : ceiling) : 0u))
                : 0u;
            const unsigned uiFloor = hrFenceFloor > baseUiFloor ? hrFenceFloor : baseUiFloor;
            const unsigned floorLvl = displayBound ? uiFloor : 1u;
            const uint64_t downHoldNs = displayBound
                ? ((uiAnimBoostActive || highRateAnim)
                    ? 180000000ull
                    : ((avgPct < 32u && level >= 6u) ? 60000000ull : ((level >= 7u) ? 180000000ull : 120000000ull)))
                : 100000000ull;
            if (level < floorLvl) {
                if (displayBound) __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                target = floorLvl;
                quiet = 0;
                stepCooldownNs = 0;
            } else if (level > floorLvl) {
                quiet += ns;
                if (quiet >= downHoldNs) {
                    target = level - 1;
                    quiet = 0;
                }
            } else {
                quiet = 0;
            }
        } else {
            // Efficiency sweet-spot 66..76% (non-displayBound 66..82%): hold clock rock-solid.
            if (displayBound && level < lightFloor) {
                __atomic_add_fetch(&padDisplayBoosts, 1u, __ATOMIC_RELAXED);
                target = lightFloor;
                stepCooldownNs = 0;
            }
            quiet = 0;
        }
        // Match bound stock OPD2404 FDT thermal_zone41..48 (tj_cfg = 95.0 C, no pre-trip):
        // - Strictly honor step_wise thermalCap governed at stock 95.0 C (`padGpuTrip`).
        unsigned activeCap = ceiling;
        if (cooling) {
            cpuYieldCap = ceiling;
            cpuYieldHotNs = 0;
            cpuYieldCoolNs = 0;
            activeCap = 1u;
            __atomic_fetch_add(&padCoolingSamples, 1u, __ATOMIC_RELAXED);
        } else if (extended && observed) {
            // CPU-thermal-aware GPU yielding (within stock 903 MHz / 95 C limits):
            // Only engage once BOTH the GPU die is warm (>= 70 C) AND CPU is thermally constrained
            // (>= 92 C on d0..d3/cpuss) AND the GPU is actively running but not saturated
            // (25% <= avgPct < 75%), stepping 903 -> 834 -> 770 MHz (lvl 12..10) at 400 ms/step.
            // Immediately resets to `ceiling` on cold loads, idle/loading transitions (< 20%), or
            // >= 88%-saturated GPU workloads (3DMark/Geekbench/llama-bench).
            const unsigned cpuYieldFloor = ceiling >= 10u ? 10u : ceiling;
            if (cpuYieldCap > ceiling) cpuYieldCap = ceiling;
            int32_t maxCpuMc = 0;
            if (&opd2404_thermal_now) {
                for (unsigned ti = 0; ti < 5u; ++ti) {
                    const int32_t tmc = __atomic_load_n(&opd2404_thermal_now[ti], __ATOMIC_RELAXED);
                    if (tmc > maxCpuMc && tmc < 150000) maxCpuMc = tmc;
                }
            }
            if (temperature >= 780 && maxCpuMc >= 93500 && avgPct >= 25u && avgPct < 72u) {
                cpuYieldHotNs += ns;
                cpuYieldCoolNs = 0;
                if (cpuYieldHotNs >= 400000000ull) {
                    if (cpuYieldCap > cpuYieldFloor) --cpuYieldCap;
                    cpuYieldHotNs = 0;
                }
            } else if (maxCpuMc <= 89000 || avgPct >= 88u || avgPct < 20u || temperature <= 720) {
                cpuYieldCap = ceiling;
                cpuYieldHotNs = 0;
                cpuYieldCoolNs = 0;
            } else if (maxCpuMc <= 91000 || avgPct >= 82u || temperature <= 750) {
                cpuYieldCoolNs += ns;
                cpuYieldHotNs = 0;
                if (cpuYieldCoolNs >= 250000000ull) {
                    if (cpuYieldCap < ceiling) ++cpuYieldCap;
                    cpuYieldCoolNs = 0;
                }
            } else {
                cpuYieldHotNs = 0;
                cpuYieldCoolNs = 0;
            }
            unsigned effCap = thermalCap < ceiling ? thermalCap : ceiling;
            if (cpuYieldCap < effCap) effCap = cpuYieldCap;
            activeCap = effCap;
            if (target > effCap) {
                target = effCap;
                __atomic_fetch_add(&padWarmLimitSamples, 1u, __ATOMIC_RELAXED);
            }
        }
        if (!cooling && observed && gpuInputActive && !ecoOrLpm) {
            const unsigned ibFloor = pad_a750::gpuInputBoostFloorLevel(activePanelHz, temperature, activeCap);
            if (target < ibFloor) target = ibFloor;
        }
        if (!cooling && observed) {
            const int minLvl = __atomic_load_n(&opd2404_gpu_min_level, __ATOMIC_RELAXED);
            const int maxLvl = __atomic_load_n(&opd2404_gpu_max_level, __ATOMIC_RELAXED);
            if (maxLvl >= 1 && unsigned(maxLvl) < activeCap) activeCap = unsigned(maxLvl);
            const unsigned wantMin = (minLvl >= 1) ? (unsigned(minLvl) > ceiling ? ceiling : unsigned(minLvl)) : 0u;
            if (target < wantMin) target = wantMin;
            // 温控硬上限始终优先于 minLvl 与人工输入提频下限。
            if (target > activeCap) target = activeCap;
        }
        const unsigned unclampedTarget = target;
        target = voteBackoff.clampTarget(target);
        const bool clampedByDynamicCap = (voteBackoff.dynamicMaxLevel > 0u && unclampedTarget > voteBackoff.dynamicMaxLevel);
        const bool sleepNow = __atomic_load_n(&padGpuSleepRequest, __ATOMIC_SEQ_CST) != 0;
        if (sleepNow) {
            target = 1u;
            quiet = 0;
            hrFenceHold8Until = 0;
            hrFenceHold10Until = 0;
        }
        if (observed) {
            window += ns;
            if (window >= 1000000000ull) {
                __atomic_store_n(&padDcvsRanStably, 1u, __ATOMIC_RELAXED);
            }
            residency[level] += ns;
            busyWindow += busy;
            padTotalObservedNs += ns;
            padTotalGpuBusyNs += busy;
            // Publish both millisecond counters in one snapshot across restarts (never regresses).
            const uint64_t pair = (padTotalObservedNs / 1000000 << 32) | uint32_t(padTotalGpuBusyNs / 1000000);
            __atomic_store_n(&padGpuObservedBusyMs, pair, __ATOMIC_RELAXED);
            __atomic_store_n(&padDcvsLastSampleAbs, now, __ATOMIC_RELAXED);
        }
        if (window >= 10000000000ull) {
            native_gpu_dcvs[4] = uint32_t(100 * busyWindow / window);
            for (unsigned i = 1; i <= padTopLevel; ++i) {
                if (4+i < sizeof(native_gpu_dcvs) / sizeof(native_gpu_dcvs[0]))
                    native_gpu_dcvs[4+i] = uint32_t(100 * residency[i] / window);
                residency[i] = 0;
            }
            window = busyWindow = 0;
        }
        if (padBusMeterState == 1u && !ifpcSteadyAwake) {
            meter.abandonSoftwareState();
            __atomic_store_n(&padBusMeterState, 0u, __ATOMIC_RELAXED);
        }
        bool sampleHwError = false;
        if (padGpuAverageBwState == 2 && ifpcSteadyAwake &&
            (!padBusMeterState || (padBusMeterState == 2u && busBackoff.canRetry(nowNs)))) {
            const auto prepRc = meter.prepare(ifpcSteadyAwake);
            if (prepRc == PadBusMeterStatus::Ok) {
                __atomic_store_n(&padBusMeterState, 1u, __ATOMIC_RELAXED);
            } else if (prepRc == PadBusMeterStatus::HardwareError) {
                sampleHwError = true;
                meter.release(ifpcSteadyAwake);
                __atomic_store_n(&padBusMeterState, busBackoff.onFailure(nowNs) ? 2u : 3u, __ATOMIC_RELAXED);
            } else {
                meter.abandonSoftwareState();
                __atomic_store_n(&padBusMeterState, 0u, __ATOMIC_RELAXED);
            }
        }
        if (padBusMeterState == 1u) {
            const uint32_t prevWindows = __atomic_load_n(&padBusWindows, __ATOMIC_RELAXED);
            const auto sampleRc = meter.sample(now, ifpcSteadyAwake);
            if (sampleRc == PadBusMeterStatus::HardwareError) {
                sampleHwError = true;
                meter.release(ifpcSteadyAwake);
                __atomic_store_n(&padBusMeterState, busBackoff.onFailure(nowNs) ? 2u : 3u, __ATOMIC_RELAXED);
            } else if (sampleRc == PadBusMeterStatus::GxUnavailable) {
                meter.abandonSoftwareState();
                __atomic_store_n(&padBusMeterState, 0u, __ATOMIC_RELAXED);
            } else if (meter.valid && __atomic_load_n(&padBusWindows, __ATOMIC_RELAXED) != prevWindows) {
                busBackoff.onSampleSuccess();
            }
        }
        // Keep GBIF measured average-BW voting active throughout the non-cooling warm band;
        // zeroing it above resumeTemperature starved GMU AB down to 534-1518 MB/s against 16 GB/s load.
        uint32_t measured = (!sleepNow && meter.valid && observed && !cooling &&
            __atomic_load_n(&opd2404_gpu_measured_bw, __ATOMIC_RELAXED)) ? meter.mbps : 0;
        const bool perfBoostGpu = (!ecoOrLpm && perfProfile == 2);
        const unsigned boostIbPct = perfBoostGpu ? 75u : 85u;
        bool boostIb = !sleepNow && !cooling && observed && target >= 8u && target < effTopLevel &&
            avgPct >= boostIbPct && thermalCap < ceiling && cpuYieldCap == ceiling;
        if (__atomic_load_n(&padA750HfiVoteResyncPending, __ATOMIC_ACQUIRE) != 0u) {
            forceVoteResync = true;
        }
        if (!forceVoteResync && level == target && measured == lastMeasured && boostIb == lastBoostIb) {
            if (!sleepNow && !cooling && observed && !sampleHwError && padA750HfiHealthy() &&
                voteBackoff.onStableCycle(level, effTopLevel, clampedByDynamicCap)) {
                __atomic_store_n(&padDcvsDynamicCap, voteBackoff.dynamicMaxLevel, __ATOMIC_RELAXED);
                target = voteBackoff.clampTarget(unclampedTarget);
                boostIb = !sleepNow && !cooling && observed && target >= 8u && target < effTopLevel &&
                    avgPct >= boostIbPct && thermalCap < ceiling && cpuYieldCap == ceiling;
            }
        }
        if (forceVoteResync || level != target || measured != lastMeasured || boostIb != lastBoostIb) {
            uint32_t failStage = 0u, hfiErr = 0u;
            bool accepted = padGpuVote(target, measured, boostIb, &failStage, &hfiErr);
            if (!accepted && measured) {
                __atomic_add_fetch(&padBusVoteFailures, 1u, __ATOMIC_RELAXED);
                meter.release(ifpcSteadyAwake);
                __atomic_store_n(&padBusMeterState, busBackoff.onFailure(nowNs, true) ? 2u : 3u, __ATOMIC_RELAXED);
                measured = 0;
                if (padA750HfiHealthy()) accepted = padGpuVote(target, 0, boostIb, &failStage, &hfiErr);
            }
            if (!accepted) {
                if (__atomic_load_n(&padA750HfiVoteResyncPending, __ATOMIC_ACQUIRE) != 0u) {
                    forceVoteResync = true;
                }
                native_gpu_dcvs[3] = native_gpu_dcvs[3] + 1;
                __atomic_add_fetch(&padDcvsVoteFails, 1u, __ATOMIC_RELAXED);
                const bool healthy = padA750HfiHealthy();
                // 仅频表硬越界（stage 1）触发单次降档；瞬态 HFI/带宽错误须同档连续失败达阈值才降档。
                const bool hardReject = (failStage == 1u);
                const auto act = voteBackoff.onFailure(healthy, target, hardReject);
                __atomic_store_n(&padDcvsDynamicCap, voteBackoff.dynamicMaxLevel, __ATOMIC_RELAXED);
                if (act.shouldExit) {
                    __atomic_store_n(&padDcvsExitReason, healthy ? 4u : 5u, __ATOMIC_RELAXED);
                    break;
                }
                if (act.triggerResync) {
                    forceVoteResync = true;
                    lastMeasured = 0;
                    lastBoostIb = false;
                    if (padBusMeterState == 1u) {
                        meter.release(ifpcSteadyAwake);
                        __atomic_store_n(&padBusMeterState, 0u, __ATOMIC_RELAXED);
                    }
                }
                IOSleep(act.sleepMs);
            } else {
                forceVoteResync = false;
                const bool capProbeEligible = !sleepNow && !cooling && !sampleHwError && clampedByDynamicCap;
                voteBackoff.onSuccess(capProbeEligible ? target : 0u, effTopLevel);
                __atomic_store_n(&padDcvsDynamicCap, voteBackoff.dynamicMaxLevel, __ATOMIC_RELAXED);
                if (measured) busBackoff.onSuccess();
                if (level == target) __atomic_add_fetch(&padBusOnlyVotes, 1u, __ATOMIC_RELAXED);
                lastMeasured = measured;
                lastBoostIb = boostIb;
                if (target > level && firstHint) {
                    __atomic_add_fetch(&padGovernorHintRaises, 1u, __ATOMIC_RELAXED);
                    if (early) __atomic_add_fetch(&padGovernorEarlyRaises, 1u, __ATOMIC_RELAXED);
                }
                level = target;
            }
        }
        if (observed && !busyNs && !submitWake && !inputWake && !firstHint && !ifpcPaused && !gpuInputActive && level == 1)
            noWorkNs += ns;
        else noWorkNs = 0;
        // Arm early display-fence wakeup from idle/desktop clocks (<= 422 MHz, level <= 4)
        // OR whenever a recent VSync fence miss or >8 ms job occurred below ceiling so 120 Hz
        // animations wake immediately without causing an early-wake storm during steady 60 FPS gaming.
        eligible = extended && observed && !cooling && temperature < resumeTemperature &&
                   ceiling == effTopLevel && level < activeCap &&
                   (level <= 6u ||
                    fenceMissDelta >= 1u || sumFenceMiss >= 1u || over8Delta >= 1u ||
                    highRateAnim || uiAnimBoostActive ||
                    ((beforeMissDelta >= 1u || sumBeforeMiss >= 1u) &&
                     (avgPct >= 10u || percent >= 18u)));
    }
    // Stop advertising the last busy sample before issuing the final idle vote.
    // Release GBIF perf counters BEFORE dropping GMU keepalive while GX is still awake;
    // once keepalive is dropped, only touch software state (zero GX MMIO).
    __atomic_store_n(&native_gpu_dcvs[0], 0u, __ATOMIC_RELEASE);
    if (padBusMeterState == 1u) {
        const bool gxSteadyBeforeDrop = !__atomic_load_n(&padA750IfpcActive, __ATOMIC_ACQUIRE) ||
            (__atomic_load_n(&padA750IfpcPaused, __ATOMIC_ACQUIRE) && padA750GxAwake());
        if (gxSteadyBeforeDrop && padA750HfiHealthy()) {
            meter.release(true);
        } else {
            meter.abandonSoftwareState();
        }
        __atomic_store_n(&padBusMeterState, 0u, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&padA750IfpcPaused, 0u, __ATOMIC_RELEASE);
    if (ifpcPaused) padA750KeepaliveSet(false);
    meter.abandonSoftwareState();
    if (padA750HfiHealthy()) {
        const bool sleeping = __atomic_load_n(&padGpuSleepRequest, __ATOMIC_SEQ_CST) != 0;
        const int maxLvl = __atomic_load_n(&opd2404_gpu_max_level, __ATOMIC_RELAXED);
        const unsigned safeExitLvl = pad_a750::GovernorVoteBackoff::clampSafeExitLevel(
            cooling, sleeping, ceiling, tableTop, voteBackoff.dynamicMaxLevel, maxLvl);
        if (forceVoteResync || level != safeExitLvl || lastMeasured) (void)padGpuVote(safeExitLvl);
    }
    __atomic_store_n(&padPendingDisplayWait, uint64_t(0), __ATOMIC_SEQ_CST);
    __atomic_store_n(&padPendingSubmitWake, uint64_t(0), __ATOMIC_SEQ_CST);
    __atomic_store_n(&padPendingInputWake, uint64_t(0), __ATOMIC_SEQ_CST);
    __atomic_store_n(&padDcvsState, 4u, __ATOMIC_SEQ_CST);
}

static void padA750DcvsWorker(void *, wait_result_t)
{
    static constexpr unsigned kBackoffsMs[] = { 200u, 500u, 1000u, 2000u };
    unsigned backoffIdx = 0;
    for (;;) {
        // 入场前与系统休眠建立单向互斥握手：避免重启期间并发访问 GMU/TSENS/HFI。
        while (__atomic_load_n(&padGpuSleepRequest, __ATOMIC_SEQ_CST) != 0u) {
            if (!padA750GraphicsLive || padA750GmuDevice.hfi.poisoned) {
                thread_terminate(current_thread());
                return;
            }
            IOSleep(50);
        }
        __atomic_store_n(&padDcvsState, 1u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&padGpuSleepRequest, __ATOMIC_SEQ_CST) != 0u) {
            __atomic_store_n(&padDcvsState, 4u, __ATOMIC_SEQ_CST);
            continue;
        }
        __atomic_store_n(&padDcvsRanStably, 0u, __ATOMIC_RELAXED);
        padGovernA750();
        if (!padA750GraphicsLive || padA750GmuDevice.hfi.poisoned) break;
        if (__atomic_load_n(&padDcvsRanStably, __ATOMIC_RELAXED) != 0u) {
            backoffIdx = 0u;
        }
        bool aborted = false;
        for (;;) {
            const unsigned waitMs = kBackoffsMs[backoffIdx < 4u ? backoffIdx : 3u];
            if (backoffIdx < 4u) ++backoffIdx;
            for (unsigned waited = 0u; waited < waitMs; waited += 50u) {
                IOSleep(waitMs - waited < 50u ? waitMs - waited : 50u);
                if (!padA750GraphicsLive || padA750GmuDevice.hfi.poisoned) {
                    aborted = true;
                    break;
                }
            }
            if (aborted) break;
            if (__atomic_load_n(&padGpuSleepRequest, __ATOMIC_SEQ_CST) != 0u) {
                continue;
            }
            // 进入活跃保护区（padDcvsState = 1, SEQ_CST）并二次确认无休眠请求后，才访问 GMU CX。
            __atomic_store_n(&padDcvsState, 1u, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&padGpuSleepRequest, __ATOMIC_SEQ_CST) != 0u) {
                __atomic_store_n(&padDcvsState, 4u, __ATOMIC_SEQ_CST);
                continue;
            }
            const bool healthy = padA750HfiHealthy();
            __atomic_store_n(&padDcvsState, 4u, __ATOMIC_SEQ_CST);
            if (!healthy) {
                continue;
            }
            break;
        }
        if (aborted) break;
        __atomic_add_fetch(&padDcvsRestarts, 1u, __ATOMIC_RELAXED);
    }
    thread_terminate(current_thread());
}

static void padStartA750Dcvs()
{
    unsigned enabled = 1;
    PE_parse_boot_argn("gpu-dcvs", &enabled, sizeof(enabled));
    if (!enabled) return;
    __atomic_store_n(&padDcvsState, 1u, __ATOMIC_SEQ_CST);
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(padA750DcvsWorker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else __atomic_store_n(&padDcvsState, 6u, __ATOMIC_SEQ_CST);
}
