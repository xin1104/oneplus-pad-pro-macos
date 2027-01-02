// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pad_m1 {
enum Phase : unsigned { Disabled, Gathering, Freezing, Waiting, Releasing, Done };
enum Result : unsigned { None, Denied, Spawn, ParkTimeout, FreezeTimeout, Quiesce,
                         Disk, Interrupt, Timer, Restore, Missing, Consumed, Cancelled, Fault };

// Stage 1 (M1) strict one-shot contract (preserved for test_s2idle_stage1.py).
inline bool eligible(unsigned experiment, unsigned platform, unsigned ms, unsigned blocked) {
    return experiment == 1 && platform == 1 && ms && ms <= 5000 && !blocked;
}

// Extended S2idle modes:
//   experiment == 1: M1 one-shot WFI probe (ms in 1..5000)
//   experiment == 2: M2 real dwell + secondary CPUs C4 rail-pc (0x40000004), boot CPU WFI (ms == 0 means wake-driven indefinite)
//   experiment == 3: M3a real dwell + all 8 CPUs C4 rail-pc (0x40000004, L3 ON)
//   experiment == 4: M3b real dwell + all 8 CPUs C4 + boot CPU OSI Cluster D4 (0x41000044, L3 OFF, CX ON)
inline bool eligibleMode(unsigned experiment, unsigned platform, unsigned ms, unsigned blocked) {
    if (blocked || platform != 1) return false;
    if (experiment == 1) return ms >= 1u && ms <= 5000u;
    if (experiment >= 2u && experiment <= 4u) return ms <= 86400000u;
    return false;
}

template <class Ops>
inline auto emitTrace(Ops &io, uint16_t step, uint32_t a0, uint32_t a1, uint32_t a2, bool flush, int)
    -> decltype(io.trace(step, a0, a1, a2, flush), void()) {
    io.trace(step, a0, a1, a2, flush);
}
template <class Ops>
inline void emitTrace(Ops &, uint16_t, uint32_t, uint32_t, uint32_t, bool, long) {}

template <class Ops>
inline auto callPrepareWait(Ops &io, int) -> decltype(io.prepareWait(), bool()) {
    return io.prepareWait();
}
template <class Ops>
inline bool callPrepareWait(Ops &, long) { return true; }

template <class Ops>
inline auto callFinishWait(Ops &io, int) -> decltype(io.finishWait(), void()) {
    io.finishWait();
}
template <class Ops>
inline void callFinishWait(Ops &, long) {}

template <class Ops>
inline auto callSecondaryWait(Ops &io, unsigned cpu, int) -> decltype(io.secondaryWait(cpu), bool()) {
    io.secondaryWait(cpu);
    return true;
}
template <class Ops>
inline bool callSecondaryWait(Ops &, unsigned, long) { return false; }

template <class Ops>
inline auto callBootWait(Ops &io, unsigned boot, unsigned ms, uint64_t *waitedUs, int)
    -> decltype(io.bootWait(boot, ms, waitedUs), unsigned()) {
    return io.bootWait(boot, ms, waitedUs);
}
template <class Ops>
inline unsigned callBootWait(Ops &, unsigned, unsigned, uint64_t *, long) { return None; }

template <class Ops>
inline auto callWakeSecondary(Ops &io, unsigned cpu, int) -> decltype(io.wakeSecondary(cpu), void()) {
    io.wakeSecondary(cpu);
}
template <class Ops>
inline void callWakeSecondary(Ops &, unsigned, long) {}

// Static coordinator state. A timed-out worker never points at a coordinator
// stack frame, nor can its reply be reused by a later generation.
struct Round {
    unsigned generation, phase, launched, parked, frozen, returned, abort, result;
    uint64_t waitUs;
    static unsigned load(const unsigned &v) { return __atomic_load_n(&v, __ATOMIC_ACQUIRE); }
    static void set(unsigned &v, unsigned n) { __atomic_store_n(&v,n,__ATOMIC_RELEASE); }
    static unsigned add(unsigned &v, unsigned bit) {
        return __atomic_fetch_or(&v, bit, __ATOMIC_ACQ_REL);
    }
    template<class Ops> bool secondary(Ops &io, unsigned cpu, unsigned gen) {
        if (!gen || cpu >= 8 || gen != load(generation)) return false;
        const unsigned bit = 1u << cpu;
        if (!(load(launched) & bit) || load(phase) == Done || (add(parked,bit) & bit))
            return false;
        while (load(phase)==Gathering) io.poll(false);
        if (load(phase)==Freezing) {
            if (io.freeze(cpu)) {
                add(frozen,bit);
                // Wait until Waiting (or Releasing on abort) before entering deep core C4.
                while (load(phase)==Freezing) {
                    if (io.pending()) set(abort,1);
                    io.poll(true);
                }
                if (load(phase)==Waiting) {
                    if (!callSecondaryWait(io, cpu, 0)) {
                        while (load(phase)<Releasing) {
                            if (io.pending()) set(abort,1);
                            io.idle(cpu,io.now()+2000);
                        }
                    }
                }
                io.restore(cpu);
            } else set(abort,1);
        }
        add(returned,bit);
        return true;
    }

    template<class Ops> unsigned run(Ops &io, unsigned boot, unsigned ms, unsigned stageCap = 0,
                                     bool multiCycle = false) {
        unsigned gen = 0;
        if (!multiCycle) {
            unsigned old = 0;
            if (!__atomic_compare_exchange_n(&generation,&old,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
                return Consumed;
            gen = 1u;
        } else {
            // Only start a new cycle when idle (Disabled or Done) and previous round was healthy.
            const unsigned prevPhase = load(phase);
            if (prevPhase != Disabled && prevPhase != Done) return Consumed;
            const unsigned prevResult = load(result);
            if (load(generation) != 0 &&
                (prevResult == Restore || prevResult == Missing || prevResult == Disk || prevResult == Fault))
                return Consumed;
            gen = __atomic_add_fetch(&generation, 1u, __ATOMIC_ACQ_REL);
            set(launched, 0u);
            set(parked, 0u);
            set(frozen, 0u);
            set(returned, 0u);
            set(abort, 0u);
            set(result, None);
            __atomic_store_n(&waitUs, 0ULL, __ATOMIC_RELEASE);
        }
        emitTrace(io, 31, boot, ms, stageCap, true, 0);
        const bool validMs = multiCycle ? (ms <= 86400000u) : (ms && ms <= 5000u);
        const bool isOnline = (boot < 8 && validMs && io.online());
        emitTrace(io, 32, isOnline ? 1u : 0u, boot, stageCap, true, 0);
        if (!isOnline) {
            set(result,Denied); set(phase,Done); return Denied;
        }
        if (stageCap == 1) {
            set(result,Timer);
            set(phase,Done);
            emitTrace(io, 40, Timer, 0, 0, true, 0);
            return Timer;
        }
        const unsigned bit = 1u << boot;
        set(phase,Gathering);
        set(parked,bit);
        unsigned reason = None;
        const uint64_t gatherBy = io.now()+1000000;
        for (unsigned i=0; i<8; ++i) {
            if (i==boot) continue;
            add(launched,1u<<i);
            if (!io.launch(i,gen)) {
                __atomic_fetch_and(&launched,~(1u<<i),__ATOMIC_RELEASE);
                reason=Spawn;
                break;
            }
        }
        while (!reason && load(parked)!=255) {
            if (load(abort)) reason=Cancelled;
            else if (io.now()>=gatherBy) reason=ParkTimeout;
            else io.poll(false);
        }
        emitTrace(io, 33, load(parked), load(launched), reason, true, 0);
        if (!reason && stageCap == 2) {
            reason = Timer;
        } else {
            if (!reason && (!io.online() || !io.freeze(boot))) reason=Denied;
            if (!reason) {
                set(frozen,bit);
                set(phase,Freezing);
                const uint64_t freezeBy=io.now()+100000;
                while (load(frozen)!=255 && !load(abort) && io.now()<freezeBy) io.poll(true);
                emitTrace(io, 34, load(frozen), load(abort), reason, false, 0);
                if (load(abort)) reason=Interrupt;
                else if (load(frozen)!=255) reason=FreezeTimeout;
                else if (stageCap == 3) {
                    reason = Timer;
                } else {
                    // No allocation, scheduler lock or process-context I/O until release.
                    const bool qOk = io.quiesce();
                    emitTrace(io, 35, qOk ? 1u : 0u, 0, 0, false, 0);
                    if (!qOk) reason=Quiesce;
                    else if (stageCap == 4) {
                        reason = Timer;
                    } else if (!multiCycle && (io.pending() || load(abort))) reason=Interrupt;
                    else {
                        const bool hOk = io.hold();
                        emitTrace(io, 36, hOk ? 1u : 0u, 0, 0, false, 0);
                        if (!hOk) reason=Disk;
                        else {
                            if (stageCap == 5) {
                                reason = Timer;
                                emitTrace(io, 37, reason, 0, stageCap, false, 0);
                            } else if (!callPrepareWait(io, 0)) {
                                reason = Cancelled;
                                emitTrace(io, 37, reason, 0, 1, false, 0);
                            } else {
                                set(phase,Waiting);
                                uint64_t waited = 0;
                                unsigned customReason = callBootWait(io, boot, ms, &waited, 0);
                                if (customReason != None) {
                                    reason = customReason;
                                    __atomic_store_n(&waitUs, waited, __ATOMIC_RELEASE);
                                } else {
                                    uint64_t start=io.now(), deadline=start+uint64_t(ms)*1000u;
                                    do {
                                        if (io.pending() || load(abort)) { reason=Interrupt; break; }
                                        io.idle(boot,deadline);
                                    } while (io.now()<deadline);
                                    waited = io.now()-start;
                                    __atomic_store_n(&waitUs,waited,__ATOMIC_RELEASE);
                                    if (!reason) reason=(io.pending() || load(abort)) ? Interrupt : Timer;
                                }
                                callFinishWait(io, 0);
                                emitTrace(io, 37, reason, static_cast<uint32_t>(waited), 0, false, 0);
                            }
                            const bool tOk = io.thaw();
                            emitTrace(io, 38, tOk ? 1u : 0u, 0, 0, false, 0);
                            if (!tOk) reason=Restore;
                        }
                    }
                    const bool aOk = io.activate();
                    emitTrace(io, 39, aOk ? 1u : 0u, 0, 0, false, 0);
                    if (!aOk) reason=Restore;
                }
            }
        }
        set(phase,Releasing);
        io.signal();
        const unsigned needWake = load(launched);
        for (unsigned i=0; i<8; ++i) {
            if (needWake & (1u<<i)) callWakeSecondary(io, i, 0);
        }
        if (load(frozen)&bit) io.restore(boot);
        add(returned,bit);
        const uint64_t returnBy=io.now()+500000;
        uint64_t nextKick = io.now()+2000;
        while ((load(returned)&needWake)!=needWake && io.now()<returnBy) {
            const uint64_t t = io.now();
            if (t >= nextKick) {
                const unsigned missingMask = needWake & ~load(returned);
                for (unsigned i=0; i<8; ++i) {
                    if (missingMask & (1u<<i)) callWakeSecondary(io, i, 0);
                }
                nextKick = t + 2000;
            }
            io.poll(false);
        }
        if ((load(returned)&needWake)!=needWake) reason=Missing;
        set(result,reason);
        set(phase,Done);
        emitTrace(io, 40, reason, load(returned), static_cast<uint32_t>(__atomic_load_n(&waitUs, __ATOMIC_ACQUIRE)), true, 0);
        return reason;
    }
};
} // namespace pad_m1

// Option C Unified Board Wake Controller (header-only so kernel and host sim
// execute the exact same capture-before-clear arbitration, storm breaker, and
// progress-gated watchdog policy).
namespace pad_s2wake {

// Fixed bit positions in Snapshot::gicdPendMask / gicdActMask.
constexpr uint32_t kSlotPower   = 0u; // INTID 513 (SPMI periph_irq)
constexpr uint32_t kSlotHall    = 1u; // INTID 240 (TLMM summary)
constexpr uint32_t kSlotIpcc    = 2u; // INTID 261 (IPCC)
constexpr uint32_t kSlotWifi    = 3u; // INTID 173 (PCIe0 iMSI, optional)
constexpr uint32_t kSlotBcast   = 4u; // INTID 38 or 40 (CNTBase0)

constexpr uint32_t kBitPower    = 1u << kSlotPower;
constexpr uint32_t kBitHall     = 1u << kSlotHall;
constexpr uint32_t kBitIpcc     = 1u << kSlotIpcc;
constexpr uint32_t kBitWifi     = 1u << kSlotWifi;
constexpr uint32_t kBitBcast    = 1u << kSlotBcast;

enum WakeReason : uint32_t {
    kWakeNone        = 0u,
    kWakePower       = 1u,
    kWakeHall        = 2u,
    kWakeWifi        = 3u,
    kWakeCharger     = 4u,
    kWakeTimer       = 5u,
    kWakeRescue      = 6u,
    kWakeAbort       = 7u,
    kWakeStorm       = 8u,
    kWakeWdtError    = 9u,
    kWakeQuantumFail = 10u,
};

enum BcastClearStatus : uint32_t {
    kBcastClearOk        = 0u,
    kBcastClearPreempted = 1u,
    kBcastClearFailed    = 2u,
};

struct Config {
    uint32_t bootCpu = 0u;
    uint32_t ms = 0u;             // 0 = indefinite wake-driven wait
    uint32_t rescueSec = 0u;      // 0 = disabled; >0 = non-pettable rescue deadline
    uint32_t powerIntid = 513u;
    uint32_t hallIntid = 240u;
    uint32_t ipccIntid = 261u;
    uint32_t wifiIntid = 0u;
    uint32_t bcastIntid = 0u;
    bool wifiWakeArmed = false;
    bool mutePpi27 = false;
    uint64_t maxQuantumUs = 10000000ULL;
    uint64_t wdtMinIntervalUs = 4000000ULL;
    uint64_t noProgressTimeoutUs = 15000000ULL;
    uint32_t stormLimit = 16u;
};

struct Snapshot {
    uint64_t nowUs = 0ULL;
    uint32_t hppir = 1023u;
    uint32_t gicdPendMask = 0u;
    uint32_t gicdActMask = 0u;
    uint32_t gicrPend = 0u;
    bool bcastIstatus = false;
    bool ponLatched = false;
    bool ponRaw = false;
    bool hallOpened = false;
    bool wifiGpio96 = false;
    bool wifiMsiPending = false;
    bool chargerPlugged = false;
    bool rtcFired = false;
};

struct Stats {
    WakeReason reason = kWakeNone;
    uint32_t lastWakeIntid = 0u;
    uint32_t wakeDirectIrq = 0u;
    uint32_t wakeLatchFallback = 0u;
    uint32_t maintTicks = 0u;
    uint32_t bcastTicks = 0u;
    uint32_t ppi27Ticks = 0u;
    uint32_t rtcTicks = 0u;
    uint32_t ipccDrains = 0u;
    uint32_t spuriousIrqs = 0u;
    uint32_t sgiDrains = 0u;
    uint32_t stormExits = 0u;
    uint32_t lastStormIntid = 0u;
    uint32_t rescueExits = 0u;
    uint32_t wdtPets = 0u;
    uint32_t wdtErrors = 0u;
    uint32_t totalQuantums = 0u;
    uint32_t quantumFails = 0u;
    uint64_t waitedUs = 0ULL;
    uint64_t lastQuantumUs = 0ULL;
    uint32_t lastPreClearHppir = 1023u;
    uint32_t lastPreClearPend = 0u;
    uint32_t lastPreClearBcast = 0u;
};

// Shift a saved pre-sleep CNTV_CVAL_EL0 forward by the hardware counter delta
// accumulated while mach_absolute_time() was paused across S2idle.
inline uint64_t shiftCvalBySleepDelta(uint64_t savedCval, uint64_t deltaTicks) {
    if (deltaTicks == 0ULL || savedCval == UINT64_MAX) return savedCval;
    if (savedCval > UINT64_MAX - deltaTicks) return UINT64_MAX;
    return savedCval + deltaTicks;
}

template <class Ops>
inline unsigned runWaitLoop(Ops &ops, const Config &cfg, Stats &st) {
    const uint64_t startUs = ops.nowUs();
    const uint64_t deadlineUs = (cfg.ms == 0u) ? UINT64_MAX
                                               : (startUs + static_cast<uint64_t>(cfg.ms) * 1000ULL);
    const uint64_t rescueDeadlineUs = (cfg.rescueSec == 0u) ? UINT64_MAX
                                                            : (startUs + static_cast<uint64_t>(cfg.rescueSec) * 1000000ULL);
    uint64_t lastPetUs = startUs;
    uint64_t lastWdtAttemptUs = startUs;
    uint64_t lastProgressUs = startUs;
    uint64_t lastQuantumUs = 0ULL;
    bool ranQuantum = false;
    bool hadProgressQuantum = false;
    uint32_t noProgressStreak = 0u;
    uint32_t rescanStreak = 0u;
    uint32_t consecutiveWdtErrors = 0u;
    unsigned ret = pad_m1::None;

    for (;;) {
        Snapshot snap{};
        ops.captureSnapshot(snap);
        st.lastPreClearHppir = snap.hppir;
        st.lastPreClearPend = snap.gicdPendMask;
        st.lastPreClearBcast = snap.bcastIstatus ? 1u : 0u;

        // 1. Real hardware wake sources ALWAYS take precedence over maintenance
        //    timers and HPPIR1 priority ordering.
        if (snap.ponLatched || snap.ponRaw) {
            const bool directIrq = ((snap.gicdPendMask & kBitPower) != 0u) || (snap.hppir == cfg.powerIntid);
            ops.ackPowerWake();
            st.reason = kWakePower;
            st.lastWakeIntid = cfg.powerIntid;
            if (directIrq) ++st.wakeDirectIrq;
            else ++st.wakeLatchFallback;
            ret = pad_m1::Interrupt;
            break;
        }
        if (snap.hallOpened) {
            const bool directIrq = ((snap.gicdPendMask & kBitHall) != 0u) || (snap.hppir == cfg.hallIntid);
            ops.ackHallWake();
            st.reason = kWakeHall;
            st.lastWakeIntid = cfg.hallIntid;
            if (directIrq) ++st.wakeDirectIrq;
            else ++st.wakeLatchFallback;
            ret = pad_m1::Interrupt;
            break;
        }
        if (cfg.wifiWakeArmed && (snap.wifiGpio96 || snap.wifiMsiPending)) {
            ops.ackWifiWake(snap.wifiGpio96, snap.wifiMsiPending);
            st.reason = kWakeWifi;
            st.lastWakeIntid = snap.wifiGpio96 ? cfg.hallIntid : cfg.wifiIntid;
            ++st.wakeDirectIrq;
            ret = pad_m1::Interrupt;
            break;
        }
        if (((snap.gicdPendMask & kBitPower) != 0u || snap.hppir == cfg.powerIntid) && snap.chargerPlugged) {
            ops.ackChargerWake();
            st.reason = kWakeCharger;
            st.lastWakeIntid = cfg.powerIntid;
            ++st.wakeDirectIrq;
            ret = pad_m1::Interrupt;
            break;
        }

        // Bounded preemption rescan shared across all broadcast-clear and SGI
        // misclaim paths:
        //   - First preemption immediately re-scans Section 1 so a concurrent real
        //     wake (Power/Hall/WoW/Charger) always wins without interference.
        //   - If still preempted on a fresh snapshot after Section 1 proved no real
        //     wake, clear clearly-owned non-wake preemptors (RTC/IPCC/SGI/PPI27/SPI)
        //     so benign events (e.g. Hall lid-close 1->0) resolve cleanly.
        //   - Exhausting cfg.stormLimit aborts with Fault (never pets WDT, never sleeps).
        auto handlePreemptRescan = [&](bool allowHousekeeping) -> bool {
            ++st.spuriousIrqs;
            if (++rescanStreak >= cfg.stormLimit) {
                st.reason = kWakeStorm;
                st.lastStormIntid = (snap.hppir < 1020u ? snap.hppir : 0u);
                st.lastWakeIntid = st.lastStormIntid | 0x80000000u;
                ++st.stormExits;
                ret = pad_m1::Fault;
                return false;
            }
            if (allowHousekeeping && rescanStreak >= 2u) {
                if (snap.rtcFired) {
                    ops.rearmRtc();
                    ++st.rtcTicks;
                }
                if (cfg.ipccIntid >= 32u &&
                    ((snap.gicdPendMask & kBitIpcc) != 0u || snap.hppir == cfg.ipccIntid)) {
                    ops.drainIpcc();
                    ++st.ipccDrains;
                }
                if (snap.hppir < 16u) {
                    const uint32_t acked = ops.drainOneSgi();
                    if (acked < 16u) {
                        ++st.sgiDrains;
                    }
                } else if (snap.hppir == 27u) {
                    ops.muteLocalCntv();
                    ++st.ppi27Ticks;
                    ++st.maintTicks;
                } else if (snap.hppir < 1020u && snap.hppir != cfg.bcastIntid && snap.hppir != cfg.ipccIntid) {
                    ops.clearSpuriousSpi(snap.hppir);
                }
            }
            return true;
        };

        // 2. External aborts & deadlines. Check abortRequested() first so a secondary
        //    core abort is never blocked behind a preempted deadline broadcast clear.
        //    Account and disarm CNTBase0 if it just fired before breaking out.
        if (ops.abortRequested()) {
            st.reason = kWakeAbort;
            ret = pad_m1::Interrupt;
            break;
        }
        const bool bcastFired = (cfg.bcastIntid >= 32u) &&
            (snap.bcastIstatus || (snap.gicdPendMask & kBitBcast) != 0u || snap.hppir == cfg.bcastIntid);
        if (snap.nowUs >= deadlineUs) {
            if (bcastFired) {
                const BcastClearStatus cs = ops.clearBcastTimer();
                if (cs == kBcastClearPreempted) {
                    if (!handlePreemptRescan(true)) break;
                    continue;
                }
                ++st.bcastTicks;
                ++st.maintTicks;
                if (cs != kBcastClearOk) {
                    ++st.quantumFails;
                    st.reason = kWakeQuantumFail;
                    ret = pad_m1::Fault;
                    break;
                }
            }
            st.reason = kWakeTimer;
            ret = pad_m1::Timer;
            break;
        }
        if (rescueDeadlineUs != UINT64_MAX && snap.nowUs >= rescueDeadlineUs) {
            if (bcastFired) {
                const BcastClearStatus cs = ops.clearBcastTimer();
                if (cs == kBcastClearPreempted) {
                    if (!handlePreemptRescan(true)) break;
                    continue;
                }
                ++st.bcastTicks;
                ++st.maintTicks;
                if (cs != kBcastClearOk) {
                    ++st.quantumFails;
                    st.reason = kWakeQuantumFail;
                    ret = pad_m1::Fault;
                    break;
                }
            }
            st.reason = kWakeRescue;
            ++st.rescueExits;
            ret = pad_m1::Timer;
            break;
        }

        // 3. Maintenance & non-wake source housekeeping (only after all real
        //    wake sources checked negative).
        bool handledMaintenance = false;
        if (bcastFired) {
            const BcastClearStatus cs = ops.clearBcastTimer();
            if (cs == kBcastClearPreempted) {
                if (!handlePreemptRescan(true)) break;
                continue;
            }
            ++st.bcastTicks;
            ++st.maintTicks;
            if (cs != kBcastClearOk) {
                ++st.quantumFails;
                st.reason = kWakeQuantumFail;
                ret = pad_m1::Fault;
                break;
            }
            handledMaintenance = true;
        }
        if (snap.rtcFired) {
            ops.rearmRtc();
            ++st.rtcTicks;
            handledMaintenance = true;
        }
        if (cfg.ipccIntid >= 32u && ((snap.gicdPendMask & kBitIpcc) != 0u || snap.hppir == cfg.ipccIntid)) {
            ops.drainIpcc();
            ++st.ipccDrains;
            handledMaintenance = true;
        }
        if (snap.hppir < 16u) {
            const uint32_t acked = ops.drainOneSgi();
            if (acked < 16u) {
                ++st.sgiDrains;
            } else if (acked < 1020u) {
                // Another interrupt preempted between HPPIR1 and IAR1; bounded re-scan!
                if (!handlePreemptRescan(false)) break;
                continue;
            }
        } else if (snap.hppir == 27u) {
            ops.muteLocalCntv();
            ++st.ppi27Ticks;
            ++st.maintTicks;
            handledMaintenance = true;
        } else if (snap.hppir < 1020u && snap.hppir != cfg.bcastIntid && snap.hppir != cfg.ipccIntid) {
            // Unclaimed SPI (including non-wake level-high 513/240/173 or unexpected SPI).
            ops.clearSpuriousSpi(snap.hppir);
            ++st.spuriousIrqs;
        }

        // 4. Global storm & no-progress circuit breaker covering ALL interrupt IDs.
        if (ranQuantum) {
            if (lastQuantumUs >= 500ULL) {
                noProgressStreak = 0u;
                lastProgressUs = snap.nowUs;
                hadProgressQuantum = true;
            } else {
                ++noProgressStreak;
                if (noProgressStreak >= cfg.stormLimit ||
                    (snap.nowUs >= lastProgressUs && (snap.nowUs - lastProgressUs) >= cfg.noProgressTimeoutUs)) {
                    st.reason = kWakeStorm;
                    st.lastStormIntid = (snap.hppir < 1020u ? snap.hppir : 0u);
                    st.lastWakeIntid = st.lastStormIntid | 0x80000000u;
                    ++st.stormExits;
                    ret = pad_m1::Fault;
                    break;
                }
            }
        }

        // 5. Progress-gated watchdog petting: NEVER pet during a storm or spin!
        //    After any pet failure, shorten subsequent retry quantums to <=1s so 3
        //    consecutive failures (or >=18s without a successful pet) exit cleanly
        //    well before the 28s Gunyah Bark / 32s Bite deadline.
        const bool progressHealthy = (noProgressStreak < 8u);
        const bool petDue = (consecutiveWdtErrors > 0u)
            ? (snap.nowUs >= lastWdtAttemptUs + 1000000ULL)
            : ((snap.nowUs >= lastPetUs + cfg.wdtMinIntervalUs) ||
               (hadProgressQuantum && handledMaintenance && snap.nowUs >= lastPetUs + 1000000ULL));
        if (progressHealthy && petDue) {
            hadProgressQuantum = false;
            lastWdtAttemptUs = snap.nowUs;
            if (ops.petWatchdogs()) {
                ++st.wdtPets;
                consecutiveWdtErrors = 0u;
                lastPetUs = snap.nowUs;
            } else {
                ++st.wdtErrors;
                if (++consecutiveWdtErrors >= 3u ||
                    (snap.nowUs >= lastPetUs && (snap.nowUs - lastPetUs) >= 18000000ULL)) {
                    st.reason = kWakeWdtError;
                    ret = pad_m1::Fault;
                    break;
                }
            }
        }

        // 6. Compute bounded next quantum and sleep. Any quantum arming/routing
        //    failure aborts the wait loop immediately so we never enter an
        //    un-waked WFI with PPI 27 muted.
        const uint64_t nextHardDeadline = (deadlineUs < rescueDeadlineUs) ? deadlineUs : rescueDeadlineUs;
        if (snap.nowUs >= nextHardDeadline) {
            continue;
        }
        const uint64_t quantumCapUs = (consecutiveWdtErrors > 0u && cfg.maxQuantumUs > 1000000ULL)
            ? 1000000ULL : cfg.maxQuantumUs;
        uint64_t stepUs = nextHardDeadline - snap.nowUs;
        if (stepUs > quantumCapUs) stepUs = quantumCapUs;
        if (stepUs < 500ULL) stepUs = 500ULL;

        const uint64_t qStart = ops.nowUs();
        const bool qOk = ops.sleepQuantum(stepUs);
        const uint64_t qEnd = ops.nowUs();
        ++st.totalQuantums;
        lastQuantumUs = (qEnd >= qStart) ? (qEnd - qStart) : 0ULL;
        st.lastQuantumUs = lastQuantumUs;
        if (!qOk) {
            ++st.quantumFails;
            st.reason = kWakeQuantumFail;
            ret = pad_m1::Fault;
            break;
        }
        ranQuantum = true;
        rescanStreak = 0u;
    }

    const uint64_t endUs = ops.nowUs();
    st.waitedUs = (endUs >= startUs) ? (endUs - startUs) : 0ULL;
    return ret;
}

} // namespace pad_s2wake
