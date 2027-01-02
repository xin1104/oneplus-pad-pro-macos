# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host simulation, state-machine, and wiring contract tests for Option C Unified S2idle."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HOST = r"""
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <functional>
#include <thread>
#include "PadS2Idle.h"
using namespace pad_m1;

struct M2Host {
    Round r{};
    std::thread threads[8];
    unsigned leader = 0;
    unsigned mask = 255;
    unsigned c4Mask = 0xfe;
    bool failPrepareWait = false;
    bool failDisk = false;
    bool failBootWaitFault = false;
    bool wakeByWifi = false;
    bool wakeByPower = false;
    bool simulateD4 = false;
    unsigned prepareCalls = 0, finishCalls = 0;
    unsigned holds = 0, thaws = 0, quiesces = 0, active = 0;
    uint64_t savedCval[8] = {1000,1000,1000,1000,1000,1000,1000,1000};
    uint64_t restoredCval[8] = {};
    uint64_t deltaTicks = 0;
    unsigned deltaGen = 0;
    std::atomic<unsigned> irq{0};
    std::atomic<unsigned> c4Entries[8]{};
    std::atomic<unsigned> wakeKicks[8]{};
    std::atomic<unsigned> inC4{0};
    unsigned bootD4Calls = 0;

    uint64_t now() {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void poll(bool) { std::this_thread::yield(); }
    bool launch(unsigned cpu, unsigned gen) {
        threads[cpu] = std::thread([this, cpu, gen] {
            r.secondary(*this, cpu, gen);
        });
        return true;
    }
    bool freeze(unsigned cpu) { irq.fetch_or(1u << cpu); return true; }
    void restore(unsigned cpu) {
        assert(irq.fetch_and(~(1u << cpu)) & (1u << cpu));
        const unsigned curGen = r.load(r.generation);
        const uint64_t applied = (curGen != 0u && deltaGen == curGen) ? deltaTicks : 0ULL;
        restoredCval[cpu] = pad_s2wake::shiftCvalBySleepDelta(savedCval[cpu], applied);
    }
    bool online() { return mask == 255; }
    bool pending() { return false; }
    bool quiesce() { ++quiesces; return true; }
    bool activate() { ++active; return true; }
    bool hold() { ++holds; assert(irq == 255); return !failDisk; }
    bool thaw() { ++thaws; assert(irq == 255); return true; }
    void idle(unsigned, uint64_t) { std::this_thread::yield(); }
    void signal() {}

    bool prepareWait() {
        ++prepareCalls;
        return !failPrepareWait;
    }
    void finishWait() {
        ++finishCalls;
        deltaTicks = 50000ULL;
        deltaGen = r.load(r.generation);
    }
    void secondaryWait(unsigned cpu) {
        const unsigned bit = 1u << cpu;
        while (r.load(r.phase) < Releasing) {
            if (c4Mask & bit) {
                inC4.fetch_or(bit);
                c4Entries[cpu].fetch_add(1u);
                while (r.load(r.phase) < Releasing && wakeKicks[cpu].load() == 0) {
                    std::this_thread::yield();
                }
                inC4.fetch_and(~bit);
            } else {
                std::this_thread::yield();
            }
        }
    }
    unsigned bootWait(unsigned boot, unsigned ms, uint64_t *waitedUs) {
        const uint64_t start = now();
        const unsigned wantSec = c4Mask & ~(1u << boot);
        while ((inC4.load() & wantSec) != wantSec && (now() - start) < 200000ULL) {
            std::this_thread::yield();
        }
        assert((inC4.load() & wantSec) == wantSec);
        if (simulateD4) {
            ++bootD4Calls;
        }
        if (failBootWaitFault) {
            *waitedUs = now() - start;
            return Fault;
        }
        if (wakeByWifi || wakeByPower) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            *waitedUs = now() - start;
            return Interrupt;
        }
        const uint64_t target = start + uint64_t(ms) * 1000ULL;
        while (now() < target) std::this_thread::yield();
        *waitedUs = now() - start;
        return Timer;
    }
    void wakeSecondary(unsigned cpu) {
        wakeKicks[cpu].fetch_add(1u);
    }

    unsigned runCycle(unsigned ms = 5) {
        for (unsigned c = 0; c < 8; ++c) wakeKicks[c].store(0u);
        auto status = r.run(*this, leader, ms, 0, true);
        for (auto &t : threads) {
            if (t.joinable()) t.join();
        }
        assert(irq == 0 && quiesces == active && inC4.load() == 0);
        return status;
    }
};

// Deterministic fake-clock harness driving the EXACT production pad_s2wake::runWaitLoop!
struct SimWakeOps {
    uint64_t clkUs = 1000000ULL;
    bool abortFlag = false;
    bool wdtShouldFail = false;
    bool clearBcastShouldFail = false;
    bool clearBcastPreemptOnce = false;
    bool clearBcastPreemptAlways = false;
    unsigned powerAcks = 0, hallAcks = 0, wifiAcks = 0, chgAcks = 0;
    unsigned bcastClears = 0, rtcRearms = 0, ipccDrains = 0, cntvMutes = 0, spurClears = 0;
    unsigned quantums = 0;
    uint32_t nextSgiIar = 0u;
    std::function<void(unsigned iter, pad_s2wake::Snapshot &)> onCapture;
    std::function<bool(uint64_t stepUs)> onSleep;
    std::function<bool()> onPetWdt;
    std::function<void(uint32_t id)> onClearSpurious;
    unsigned iter = 0;

    uint64_t nowUs() { return clkUs; }
    bool abortRequested() { return abortFlag; }
    void captureSnapshot(pad_s2wake::Snapshot &s) {
        s = {};
        s.nowUs = clkUs;
        if (onCapture) onCapture(iter, s);
        ++iter;
    }
    void ackPowerWake() { ++powerAcks; }
    void ackHallWake() { ++hallAcks; }
    void ackWifiWake(bool, bool) { ++wifiAcks; }
    void ackChargerWake() { ++chgAcks; }
    pad_s2wake::BcastClearStatus clearBcastTimer() {
        ++bcastClears;
        if (clearBcastPreemptAlways) {
            return pad_s2wake::kBcastClearPreempted;
        }
        if (clearBcastPreemptOnce) {
            clearBcastPreemptOnce = false;
            return pad_s2wake::kBcastClearPreempted;
        }
        return clearBcastShouldFail ? pad_s2wake::kBcastClearFailed : pad_s2wake::kBcastClearOk;
    }
    bool sleepQuantumShouldFail = false;
    void rearmRtc() { ++rtcRearms; }
    void drainIpcc() { ++ipccDrains; }
    uint32_t drainOneSgi() { return nextSgiIar; }
    void muteLocalCntv() { ++cntvMutes; }
    void clearSpuriousSpi(uint32_t id) {
        ++spurClears;
        if (onClearSpurious) onClearSpurious(id);
    }
    bool petWatchdogs() {
        if (onPetWdt) return onPetWdt();
        return !wdtShouldFail;
    }
    bool sleepQuantum(uint64_t stepUs) {
        ++quantums;
        if (sleepQuantumShouldFail) return false;
        if (onSleep) return onSleep(stepUs);
        clkUs += stepUs;
        return true;
    }
};

static void testWakeControllerInvariants() {
    using namespace pad_s2wake;

    // A. Sticky PPI 27 in HPPIR1 MUST NOT hide Power Button (INTID 513) in GICD_ISPENDR + PON latch.
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        cfg.bcastIntid = 38;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it == 1) {
                s.hppir = 27u;                 // Higher-priority PPI 27 occupies HPPIR1!
                s.gicdPendMask = kBitPower;    // SPI 513 is pending in GICD
                s.ponLatched = true;           // Hardware PON latch set
            }
        };
        ops.onSleep = [&](uint64_t) { ops.clkUs += 2000000ULL; return true; };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Interrupt);
        assert(st.reason == kWakePower);
        assert(st.lastWakeIntid == 513u);
        assert(st.wakeDirectIrq == 1u && st.wakeLatchFallback == 0u);
        assert(st.ppi27Ticks == 0u && ops.powerAcks == 1u);
    }

    // B. Wrong-core routing / missing GICD 513: PON latch still caught unconditionally on maintenance tick!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        cfg.bcastIntid = 38;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it == 1) {
                s.hppir = 38u;                 // Only broadcast timer reached CPU 0
                s.gicdPendMask = kBitBcast;    // SPI 513 never reached CPU 0
                s.bcastIstatus = true;
                s.ponLatched = true;           // User pressed power button during quantum!
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Interrupt);
        assert(st.reason == kWakePower);
        assert(st.wakeDirectIrq == 0u && st.wakeLatchFallback == 1u);
        assert(ops.powerAcks == 1u && ops.bcastClears == 0u);
    }

    // C. Short power press simultaneous with deadline expiry & RTC alarm: Power wins!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 15000;
        cfg.bcastIntid = 38;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it == 1) {
                s.nowUs = 1000000ULL + 15000000ULL;
                ops.clkUs = s.nowUs;
                s.rtcFired = true;
                s.ponLatched = true;
                s.gicdPendMask = kBitPower;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Interrupt);
        assert(st.reason == kWakePower && ops.powerAcks == 1u);
    }

    // D. Unclaimed level-high SPI 513 storm (0us quantums): circuit-breaks cleanly & NEVER pets WDT!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        cfg.bcastIntid = 38;
        ops.onCapture = [&](unsigned, Snapshot &s) {
            s.hppir = 513u;
            s.gicdPendMask = kBitPower;
            s.ponLatched = false;
            s.ponRaw = false;
            s.chargerPlugged = false;
        };
        ops.onSleep = [&](uint64_t) { /* 0us immediate return from level-high SPI */ return true; };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Fault);
        assert(st.reason == kWakeStorm);
        assert(st.stormExits == 1u);
        assert(st.wdtPets == 0u);
        assert(st.lastWakeIntid == (513u | 0x80000000u));
        assert(ops.quantums == cfg.stormLimit && st.totalQuantums == cfg.stormLimit);
    }

    // E. Independent non-pettable rescue deadline (ms=0, rescueSec=30): pets WDT on healthy quantums, exits at 30s!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        cfg.rescueSec = 30;
        cfg.bcastIntid = 38;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it > 0) {
                s.hppir = 38u;
                s.gicdPendMask = kBitBcast;
                s.bcastIstatus = true;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Timer);
        assert(st.reason == kWakeRescue);
        assert(st.rescueExits == 1u);
        assert(st.bcastTicks == 3u);
        assert(ops.bcastClears == 3u);
        assert(st.wdtPets == 2u);
        assert(st.waitedUs == 30000000ULL);
    }

    // E2. Bounded ms=15000 deadline woken by CNTBase0 (SPI 38) after intermediate IPCC wakes:
    //     both ipccDrains and deadline bcastTicks/bcastClears must be accurately accounted!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 15000;
        cfg.bcastIntid = 38;
        ops.onSleep = [&](uint64_t stepUs) {
            if (ops.clkUs < 13000000ULL) ops.clkUs += 4000000ULL; // IPCC wakes every 4s
            else ops.clkUs += stepUs;                             // final 3s quantum woken by SPI 38
            return true;
        };
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it == 1 || it == 2 || it == 3) {
                s.hppir = cfg.ipccIntid;
                s.gicdPendMask = kBitIpcc;
            } else if (it >= 4) {
                s.hppir = 38u;
                s.gicdPendMask = kBitBcast;
                s.bcastIstatus = true;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Timer);
        assert(st.reason == kWakeTimer);
        assert(st.ipccDrains == 3u);
        assert(st.bcastTicks == 1u && ops.bcastClears == 1u);
        assert(st.waitedUs == 15000000ULL);
    }

    // E3. Masked IPCC (cfg.ipccIntid == 0): quiet 60s M2 sleep with 10s CNTBase0 ticks
    //     produces 0 IPCC drains, 0 storm exits, and clean rescue exit.
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        cfg.rescueSec = 60;
        cfg.ipccIntid = 0u;
        cfg.bcastIntid = 38u;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it > 0) {
                s.hppir = 38u;
                s.gicdPendMask = kBitBcast | kBitIpcc; // stale disabled IPCC bit ignored
                s.bcastIstatus = true;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Timer);
        assert(st.reason == kWakeRescue && st.ipccDrains == 0u && st.stormExits == 0u);
        assert(st.bcastTicks == 6u && ops.bcastClears == 6u && st.wdtPets == 5u);
    }

    // F. SGI HPPIR->IAR race: if IAR1 returns non-SGI (513), re-scan catches Power wake without sleeping!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        ops.nextSgiIar = 513u;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it == 0) {
                s.hppir = 0u; // Looked like SGI on HPPIR1, preempted by 513 on IAR1
            } else {
                s.hppir = 513u;
                s.gicdPendMask = kBitPower;
                s.ponLatched = true;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Interrupt);
        assert(st.reason == kWakePower && ops.quantums == 0u && st.spuriousIrqs == 1u);
    }

    // G. Watchdog pet failure circuit breaker (A-P0-2): after first failure at t=10s,
    //    subsequent quantums shorten to <=1s so 3 consecutive failures exit at t=12s
    //    (well before the 28s Gunyah Bark / 32s Bite deadline)!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        cfg.bcastIntid = 38;
        ops.wdtShouldFail = true;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it > 0) {
                s.hppir = 38u;
                s.gicdPendMask = kBitBcast;
                s.bcastIstatus = true;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Fault);
        assert(st.reason == kWakeWdtError && st.wdtErrors == 3u && st.wdtPets == 0u);
        assert(st.waitedUs == 12000000ULL && ops.quantums == 3u);
    }

    // G2. Transient WDT pet failure recovers: fail at 10s -> retry 1s later at 11s succeeds ->
    //     quantum cap restores to 10s (next tick at 21s) and exits cleanly at 30s rescue!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        cfg.rescueSec = 30;
        cfg.bcastIntid = 38;
        unsigned petCalls = 0;
        uint64_t secondStep = 0, thirdStep = 0;
        ops.onPetWdt = [&]() {
            ++petCalls;
            return petCalls != 1u; // Only fail the first pet at t=10s
        };
        ops.onSleep = [&](uint64_t stepUs) {
            if (ops.quantums == 2u) secondStep = stepUs;
            if (ops.quantums == 3u) thirdStep = stepUs;
            ops.clkUs += stepUs;
            return true;
        };
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it > 0) {
                s.hppir = 38u;
                s.gicdPendMask = kBitBcast;
                s.bcastIstatus = true;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Timer);
        assert(st.reason == kWakeRescue && st.wdtErrors == 1u && st.wdtPets >= 2u);
        assert(secondStep == 1000000ULL && thirdStep == 10000000ULL);
        assert(st.waitedUs == 30000000ULL);
    }

    // L1. Persistent 38 + 240 preemption during maintenance tick (A-P0-1):
    //     MUST hit stormLimit with Fault, NEVER pet WDT, NEVER re-sleep, and NEVER
    //     reset rescanStreak using prior 10s lastQuantumUs!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        cfg.bcastIntid = 38;
        ops.clearBcastPreemptAlways = true;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it >= 1) {
                s.hppir = 240u;
                s.gicdPendMask = kBitBcast | kBitHall;
                s.bcastIstatus = true;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Fault);
        assert(st.reason == kWakeStorm && st.stormExits == 1u);
        assert(st.lastStormIntid == 240u && st.wdtPets == 0u);
        assert(ops.quantums == 1u && ops.bcastClears == cfg.stormLimit);
        assert(ops.spurClears == cfg.stormLimit - 2u);
    }

    // L2. Benign Hall lid-close (38 + 240) concurrent with maintenance tick (A-P0-1):
    //     first rescan checks Section 1, second clears SPI 240, third clears SPI 38 cleanly!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 20000;
        cfg.bcastIntid = 38;
        bool spi240Pending = true;
        ops.onClearSpurious = [&](uint32_t id) {
            if (id == 240u) {
                spi240Pending = false;
                ops.clearBcastPreemptAlways = false;
            }
        };
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it >= 1 && ops.clkUs == 11000000ULL) {
                s.bcastIstatus = true;
                s.gicdPendMask = kBitBcast | (spi240Pending ? kBitHall : 0u);
                s.hppir = spi240Pending ? 240u : 38u;
                ops.clearBcastPreemptAlways = spi240Pending;
            } else if (ops.clkUs >= 21000000ULL) {
                s.bcastIstatus = true;
                s.gicdPendMask = kBitBcast;
                s.hppir = 38u;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Timer);
        assert(st.reason == kWakeTimer && st.stormExits == 0u);
        assert(ops.spurClears == 1u && st.bcastTicks == 2u && st.wdtPets == 1u);
    }

    // L3. Persistent 38 + 513 preemption at deadlineUs AND rescueDeadlineUs (A-P0-1):
    //     both deadline branches MUST be bounded by stormLimit -> Fault (zero livelock)!
    for (int mode = 0; mode < 2; ++mode) {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = (mode == 0) ? 10000u : 0u;
        cfg.rescueSec = (mode == 1) ? 10u : 0u;
        cfg.bcastIntid = 38;
        ops.clearBcastPreemptAlways = true;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it >= 1) {
                s.hppir = 513u;
                s.gicdPendMask = kBitBcast | kBitPower;
                s.bcastIstatus = true;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Fault);
        assert(st.reason == kWakeStorm && st.lastStormIntid == 513u);
        assert(ops.bcastClears == cfg.stormLimit && st.wdtPets == 0u);
    }

    // L4. Abort requested while deadline broadcast clear is preempted (A-P0-1):
    //     MUST exit immediately with kWakeAbort (Interrupt), never stuck in deadline branch!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 10000;
        cfg.bcastIntid = 38;
        ops.clearBcastPreemptAlways = true;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it >= 1) {
                if (it == 2) ops.abortFlag = true;
                s.hppir = 240u;
                s.gicdPendMask = kBitBcast | kBitHall;
                s.bcastIstatus = true;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Interrupt);
        assert(st.reason == kWakeAbort && ops.bcastClears == 1u);
    }

    // L5. Persistent SGI HPPIR->IAR misclaim without a real wake (A-P0-1):
    //     MUST hit stormLimit with Fault instead of looping forever!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        ops.nextSgiIar = 513u;
        ops.onCapture = [&](unsigned, Snapshot &s) {
            s.hppir = 0u;
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Fault);
        assert(st.reason == kWakeStorm && st.stormExits == 1u);
        assert(ops.quantums == 0u && st.wdtPets == 0u && st.spuriousIrqs == cfg.stormLimit);
    }

    // I. Broadcast quantum arm/route failure MUST abort immediately with Fault (never enter muted-PPI27 WFI)!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        cfg.bcastIntid = 38;
        cfg.mutePpi27 = true;
        ops.sleepQuantumShouldFail = true;
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Fault);
        assert(st.reason == kWakeQuantumFail && st.quantumFails == 1u && st.totalQuantums == 1u);
    }

    // J. Strict clearBcastTimer failure (e.g. SPI 38 still pending/active after disable+clear) aborts with Fault!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 0;
        cfg.bcastIntid = 38;
        ops.clearBcastShouldFail = true;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it == 1) {
                s.hppir = 38u;
                s.gicdPendMask = kBitBcast;
                s.bcastIstatus = true;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Fault);
        assert(st.reason == kWakeQuantumFail && st.quantumFails == 1u && ops.bcastClears == 1u);
    }

    // K. Preemption during clearBcastTimer() right at deadline MUST force immediate re-scan
    //    so a concurrent Power Button wake wins instead of exiting with Timer!
    {
        SimWakeOps ops;
        Config cfg{};
        cfg.ms = 10000;
        cfg.bcastIntid = 38;
        ops.clearBcastPreemptOnce = true;
        ops.onCapture = [&](unsigned it, Snapshot &s) {
            if (it == 1) {
                s.hppir = 38u;
                s.gicdPendMask = kBitBcast;
                s.bcastIstatus = true;
            } else if (it == 2) {
                s.hppir = 513u;
                s.gicdPendMask = kBitPower;
                s.ponLatched = true;
            }
        };
        Stats st{};
        assert(runWaitLoop(ops, cfg, st) == Interrupt);
        assert(st.reason == kWakePower && ops.powerAcks == 1u && ops.bcastClears == 1u && st.spuriousIrqs == 1u);
    }

    // H. Timebase CVAL shift helper: normal shift, zero delta, UINT64_MAX, and overflow saturation.
    assert(shiftCvalBySleepDelta(1000ULL, 500ULL) == 1500ULL);
    assert(shiftCvalBySleepDelta(1000ULL, 0ULL) == 1000ULL);
    assert(shiftCvalBySleepDelta(UINT64_MAX, 500ULL) == UINT64_MAX);
    assert(shiftCvalBySleepDelta(UINT64_MAX - 10ULL, 50ULL) == UINT64_MAX);
}

int main() {
    // 1. Mode eligibility gates
    assert(eligibleMode(1, 1, 100, 0));
    assert(!eligibleMode(1, 1, 0, 0));
    assert(!eligibleMode(1, 1, 5001, 0));
    assert(eligibleMode(2, 1, 0, 0));
    assert(eligibleMode(2, 1, 600000, 0));
    assert(eligibleMode(3, 1, 0, 0));
    assert(eligibleMode(4, 1, 1000, 0));
    assert(!eligibleMode(5, 1, 1000, 0));
    assert(!eligibleMode(2, 0, 1000, 0));
    assert(!eligibleMode(2, 1, 1000, 1));

    // 2. Option C Unified Wake Controller deterministic tests
    testWakeControllerInvariants();

    // 3. Multi-cycle M2 secondary C4 (all 7 secondary cores) + Wi-Fi WoW / Power / Timer wake
    {
        M2Host h;
        assert(h.runCycle(5) == Timer);
        assert(h.r.generation == 1 && h.prepareCalls == 1 && h.finishCalls == 1);
        for (unsigned c = 1; c < 8; ++c) assert(h.c4Entries[c].load() >= 1);
        assert(h.c4Entries[0].load() == 0);

        h.wakeByWifi = true;
        assert(h.runCycle(0) == Interrupt);
        assert(h.r.generation == 2 && h.prepareCalls == 2 && h.finishCalls == 2);
        for (unsigned c = 1; c < 8; ++c) assert(h.c4Entries[c].load() >= 2);

        h.wakeByWifi = false;
        h.wakeByPower = true;
        h.simulateD4 = true;
        assert(h.runCycle(0) == Interrupt);
        assert(h.r.generation == 3 && h.bootD4Calls == 1);
        assert(!h.r.secondary(h, 1, 2));
        assert(!h.r.secondary(h, 1, 4));
    }

    // 4. Single-core CPU1 C4 canary (c4Mask=0x02) + pure WFI dwell (c4Mask=0x00)
    {
        M2Host h;
        h.c4Mask = 0x02;
        assert(h.runCycle(4) == Timer);
        assert(h.c4Entries[1].load() >= 1);
        for (unsigned c = 2; c < 8; ++c) assert(h.c4Entries[c].load() == 0);

        h.c4Mask = 0x00;
        assert(h.runCycle(4) == Timer);
        assert(h.r.generation == 2);
    }

    // 5. prepareWait failure cancels cleanly without calling finishWait, still thaws UFS,
    //    AND two-generation isolation prevents gen 1's sleep delta from leaking into aborted gen 2!
    {
        M2Host h;
        assert(h.runCycle(5) == Timer);
        assert(h.r.generation == 1 && h.deltaGen == 1 && h.restoredCval[0] == 51000ULL);
        h.failPrepareWait = true;
        assert(h.runCycle(5) == Cancelled);
        assert(h.r.generation == 2 && h.prepareCalls == 2 && h.finishCalls == 1 && h.holds == 2 && h.thaws == 2);
        // Gen 2 aborted before finishWait: deltaGen is still 1 != 2, so CVAL MUST remain 1000ULL!
        assert(h.restoredCval[0] == 1000ULL);
    }

    // 6. Disk failure and Wait Fault both poison subsequent multi-cycle attempts (no auto-retry)
    {
        M2Host h;
        h.failDisk = true;
        assert(h.runCycle(5) == Disk);
        assert(h.runCycle(5) == Consumed);
    }
    {
        M2Host h;
        h.failBootWaitFault = true;
        assert(h.runCycle(5) == Fault);
        assert(h.runCycle(5) == Consumed);
    }
    return 0;
}
"""


class TestS2IdleM2M3(unittest.TestCase):
    def _run_host(self, cxx, extra_flags):
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "m2m3"
            subprocess.run(
                [cxx, "-std=c++17", "-pthread", "-Wall", "-Wextra", "-Werror", "-O2",
                 *extra_flags, "-I", str(ROOT / "package"), "-x", "c++", "-", "-o", str(exe)],
                input=HOST, text=True, check=True,
            )
            subprocess.run([str(exe)], check=True, timeout=20)

    def test_m2_m3_host_simulation(self):
        self._run_host(os.getenv("CXX", "c++"), [])

    def test_m2_m3_host_asan_ubsan(self):
        if sys.platform == "darwin":
            llvm_cxx = Path("/opt/homebrew/opt/llvm/bin/clang++")
            if not llvm_cxx.is_file():
                self.skipTest("Homebrew LLVM clang++ not available")
            sdk = subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()
            self._run_host(str(llvm_cxx), ["-isysroot", sdk, "-fsanitize=address,undefined", "-fno-omit-frame-pointer"])
        else:
            self._run_host(os.getenv("CXX", "c++"), ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"])

    def test_wiring_and_safety_invariants(self):
        patch = (ROOT / "patches/xnu/opd2404-s2idle.patch").read_text()
        for sym in (
            "opd2404_s2idle_core_hook",
            "opd2404_s2idle_resume_hook",
            "opd2404_s2idle_core_mask",
            "opd2404_s2idle_enter_idle_context",
            "clean_dcache((vm_offset_t)&opd2404_s2idle_core_hook",
            "clean_dcache((vm_offset_t)&opd2404_s2idle_resume_hook",
            "clean_dcache((vm_offset_t)&opd2404_s2idle_core_mask",
            "Idle_context()",
            "Idle_load_context()",
            "rootDomain->stop_watchdog_timer();",
            "rootDomain->start_watchdog_timer();",
            "opd2404_s2idle_timebase_sleep",
            "+uint64_t\n+opd2404_s2idle_timebase_wake",
            "+opd2404_s2idle_resync_timer",
            "ml_set_reset_time(UINT64_MAX);",
            "ml_set_reset_time(now_hw);",
            "timer_resync_deadlines();",
            "commpage_update_timebase();",
            "S2idle cold resume: keep CNTV masked",
        ):
            self.assertIn(sym, patch)

        armcpu_patch = (ROOT / "patches/armcpu/opd2404-spi-ipi-routes.patch").read_text()
        self.assertIn("gS2IdlePpi27MuteMask", armcpu_patch)

        inc = (ROOT / "package/PadS2Idle.inc").read_text()
        self.assertNotIn("opd2404_rpmh_program_sleep_wake", inc)
        # Hardware WDTs (Gunyah 28s + PMIC 40s) must stay ARMED during M2/M3; never call full sleep_prepare.
        self.assertNotIn("opd2404_wdt_sleep_prepare", inc)
        # INTID 261 (IPCC) must stay masked during S2idle to prevent level-high non-MPROC storms.
        self.assertNotIn("wakeList[wakeCount] = kIpccIntid", inc)
        self.assertIn("cfg.ipccIntid = 0u;", inc)
        # clearBcastTimer() must disarm CNTBase0 FIRST, ack/EOI only when topId == bcastIrq,
        # and propagate kBcastClearPreempted on any non-bcast preemption before disabling SPI.
        clear_fn = inc.split("pad_s2wake::BcastClearStatus clearBcastTimer()", 1)[1].split("void rearmRtc()", 1)[0]
        self.assertLess(clear_fn.index("opd2404_bcast_sleep_disarm_checked()"), clear_fn.index("icc_iar1_el1"))
        self.assertIn("kBcastClearPreempted", clear_fn)
        self.assertLess(clear_fn.index("icc_eoir1_el1"), clear_fn.index("opd2404_s2idle_gic_disable_spi"))
        for token in (
            "kS2PsciStateRailPc",
            "kS2PsciStateClusterD4",
            "opd2404_wdt_s2idle_prepare",
            "opd2404_wdt_s2idle_resume",
            "opd2404_wdt_s2idle_hw_verified",
            "opd2404_wdt_sleep_tick_checked",
            "s2DrainSecondaryLocalIrqs",
            "pairedCapabilitiesReady",
            "unwindWaitSetup",
            "opd2404_s2idle_gic_enter",
            "opd2404_s2idle_gic_exit",
            "opd2404_s2idle_gic_snapshot",
            "opd2404_s2idle_gic_probe_spi",
            "opd2404_power_button_irq_latched",
            "opd2404_bcast_sleep_freq",
            "opd2404_bcast_sleep_istatus",
            "opd2404_bcast_sleep_diag",
            "opd2404_bcast_sleep_program_masked",
            "opd2404_bcast_sleep_enable_output",
            "opd2404_bcast_sleep_disarm_checked",
            "pad_s2wake::runWaitLoop",
            "pad_s2wake::shiftCvalBySleepDelta",
            "s2SleepCntvctDelta",
            "s2DeltaGen",
            "s2BcastTouched",
            "s2GicExitFailed",
            "s2PrepFailStep",
            "s2DiagRing",
            "opd2404_s2idle_diag_report",
            "opd2404_s2idle_resync_timer",
            "s2LastStormIntid",
            "s2IpccDrains",
            "if (s2Ppi27Muted)",
            "if (!hwWdtOk && !s2RtcArmed)",
            "__atomic_compare_exchange_n(&gPendingWakePressEpoch",
            "__atomic_compare_exchange_n(&gPendingWifiWakeEpoch",
            "opd2404_wifi_wow_wake_triggered",
            "opd2404_wifi_wow_note_gpio96_wake",
            "s2WifiGpio96Baseline",
            "s2LateMissingMask",
            "opd2404_sleep_trace_preserve_prev",
            "opd2404-s2idle-rescue-s",
            "kWifiWakeGpio",
        ):
            self.assertIn(token, inc)
        # Never hard-require PMIC RTC alarm ownership when dual hw WDTs are verified.
        self.assertNotIn("!hwWdtOk || !s2RtcArmed", inc)

        btn_cpp = (ROOT / "package/PadPowerButton.cpp").read_text()
        swallow_blk = btn_cpp.split("__atomic_exchange_n(&gSwallow, 0u", 1)[1].split("// Power key handling", 1)[0]
        # During DarkWake (sysSleepActive=1), power button promotes via requestUserActive ONLY
        # and never touches display_sleep_request before HasPoweredOn restores clients.
        self.assertIn('root->requestUserActive(display, "OPD2404 Power Button")', swallow_blk)
        self.assertLess(swallow_blk.index("if (sysSleepActive)"), swallow_blk.index("opd2404_display_sleep_request"))
        pwr_blk = btn_cpp.split("// Power key handling", 1)[1].split("// Volume Up", 1)[0]
        self.assertIn("if (sysSleepActive)", pwr_blk)
        self.assertIn('root->requestUserActive(display, "PowerButton")', pwr_blk)

        timer_inc = (ROOT / "package/PadS2IdleTimer.inc").read_text()
        # Never blindly clear active bits on unknown owner; restore exact savedCtlr.
        self.assertNotIn("0x380 + woff", timer_inc)
        self.assertNotIn("savedCtlr | 0x12U", timer_inc)
        for token in (
            "opd2404_s2idle_gic_enter",
            "opd2404_s2idle_gic_exit",
            "opd2404_s2idle_gic_snapshot",
            "opd2404_s2idle_gic_probe_spi",
            "opd2404_s2idle_gic_clear_pending_spi",
            "opd2404_s2idle_gic_disable_spi",
            "opd2404_s2idle_gic_ensure_spi_enabled",
            "0x6000 + 8U * id",
            "gS2IdlePpi27MuteMask",
            "waitClear(rd, 0x00, 1U << 3)",
        ):
            self.assertIn(token, timer_inc)

        boot_trace = (ROOT / "package/PadUfsBootTrace.inc").read_text()
        for token in (
            "opd2404_wdt_s2idle_prepare",
            "opd2404_wdt_s2idle_resume",
            "opd2404_wdt_sleep_tick_checked",
            "gWdtS2GunyahExpected",
            "PadGunyahWatchdog::queryEnabled()",
            "PadGunyahWatchdog::evalSleepTickOk(",
            "opd2404_sleep_trace_preserve_prev",
            "gSleepTraceLockedPrev",
            "opd2404_watchdog_last_extend_tick",
        ):
            self.assertIn(token, boot_trace)

        ks = (ROOT / "package/KernelSupport.c").read_text()
        # Verified M3b Cluster D4 default: 7-core secondary C4 + OSI Cluster D4
        # + 3600s non-pettable rescue + Wi-Fi cold power-down (wow=0).
        for token in (
            "opd2404-s2idle=4",
            "opd2404-s2idle-ms=0",
            "opd2404-s2idle-c4-mask=0xfe",
            "opd2404-s2idle-rescue-s=3600",
            "opd2404-wifi-wow=0",
            "platform-sleep=1",
        ):
            self.assertIn(token, ks)
        self.assertNotIn("opd2404-s2idle-rescue-s=0", ks)
        self.assertIn("pad_sysctl_heap_report(req, 2048, opd2404_sleep_report", ks)

        sleep_cpp = (ROOT / "package/PadSleep.cpp").read_text()
        will_sleep = sleep_cpp.split("case kIOMessageSystemWillSleep:", 1)[1].split("case kIOMessageSystemWillNotSleep:", 1)[0]
        self.assertIn("opd2404_power_button_irq_clear()", will_sleep)
        self.assertLess(
            will_sleep.index("opd2404_power_button_irq_clear()"),
            will_sleep.index("armcpu_spi_mask(kSpmiPeriphIntid, false)"),
        )
        will_on = sleep_cpp.split("case kIOMessageSystemWillPowerOn:", 1)[1].split("break;", 1)[0]
        self.assertIn("root->requestUserActive(root, reason)", will_on)
        self.assertIn("src == kWakeWifi", will_on)
        self.assertIn("opd2404_wifi_wow_kick_worker()", will_on)
        self.assertIn("gPendingWifiWakeEpoch", sleep_cpp)
        self.assertIn("gWifiWakeReportedEpoch", sleep_cpp)
        disp_cpp = (ROOT / "package/PadLegacyDisplay.cpp").read_text()
        disp_req = disp_cpp.split('extern "C" void opd2404_display_sleep_request(', 1)[1].split("\n}\n", 1)[0]
        self.assertLess(disp_req.index("requestUserActive"), disp_req.index("fn(display"))

    def test_configure_m1_opt_out_and_trace_default_off(self):
        inc = (ROOT / "package/PadS2Idle.inc").read_text()
        a = inc.index("void configureM1() {")
        b = inc.index("void armSleepTraceIfRequested() {", a)
        cfg_fn = inc[a:b].replace(
            '__asm__ volatile("mrs %0,cntfrq_el0" : "=r"(m1Hardware.frequency));',
            "m1Hardware.frequency = 24000000ULL;",
        )
        src = (
            r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include "PadS2Idle.h"
static unsigned m1StageCap = 0, m1Mode = 0, m1TraceEnabled = 0, m1Duration = 0, m1Experiment = 0;
static unsigned s2C4MaskCfg = 0xfeU, s2UseUfsPark = 0U, s2RescueSec = 0U;
struct { uint64_t frequency = 0; } m1Hardware;
struct ArgCase {
    bool hasS2 = true, hasMs = true, hasPlatform = true, hasTrace = false, hasNoSleep = false, hasRescue = false, hasC4 = false;
    unsigned s2 = 2, ms = 15000, platform = 1, trace = 0, noSleep = 0, rescue = 0, c4 = 0;
} gArgs;
static bool PE_parse_boot_argn(const char *name, void *out, size_t len) {
    assert(len == sizeof(unsigned));
    unsigned *u = static_cast<unsigned *>(out);
    if (!strcmp(name, "opd2404-s2idle") && gArgs.hasS2) { *u = gArgs.s2; return true; }
    if (!strcmp(name, "opd2404-s2idle-ms") && gArgs.hasMs) { *u = gArgs.ms; return true; }
    if (!strcmp(name, "platform-sleep") && gArgs.hasPlatform) { *u = gArgs.platform; return true; }
    if (!strcmp(name, "opd2404-sleep-trace") && gArgs.hasTrace) { *u = gArgs.trace; return true; }
    if (!strcmp(name, "opd2404-no-sleep") && gArgs.hasNoSleep) { *u = gArgs.noSleep; return true; }
    if (!strcmp(name, "opd2404-s2idle-rescue-s") && gArgs.hasRescue) { *u = gArgs.rescue; return true; }
    if (!strcmp(name, "opd2404-s2idle-c4-mask") && gArgs.hasC4) { *u = gArgs.c4; return true; }
    return false;
}
"""
            + cfg_fn
            + r"""
static void resetState() {
    m1StageCap = m1Mode = m1TraceEnabled = m1Duration = m1Experiment = 0;
    s2C4MaskCfg = 0xfeU; s2UseUfsPark = 0U; s2RescueSec = 0U;
    m1Hardware.frequency = 0;
}
int main() {
    // 1. Option C safe defaults (s2idle=2, ms=15000, c4=0, platform-sleep=1) with NVRAM trace OFF.
    resetState();
    gArgs = {};
    gArgs.hasC4 = true; gArgs.c4 = 0;
    configureM1();
    assert(m1Mode == 1u && m1Experiment == 2u && m1Duration == 15000u && s2C4MaskCfg == 0u && m1TraceEnabled == 0u);

    // 2. Explicit opd2404-s2idle=0 falls back cleanly to m1Mode=0 (NOT m1Mode=2 veto).
    resetState();
    gArgs = {};
    gArgs.s2 = 0;
    gArgs.ms = 0;
    configureM1();
    assert(m1Mode == 0u && m1Experiment == 0u && m1TraceEnabled == 0u);

    // 3. Explicit opd2404-sleep-trace=1 + opd2404-s2idle-rescue-s=60 enables both cleanly.
    resetState();
    gArgs = {};
    gArgs.s2 = 2; gArgs.ms = 0;
    gArgs.hasTrace = true; gArgs.trace = 1;
    gArgs.hasRescue = true; gArgs.rescue = 60;
    configureM1();
    assert(m1Mode == 1u && m1TraceEnabled == 1u && s2RescueSec == 60u);

    // 4. Explicit opd2404-no-sleep=1 vetoes S2idle (m1Mode=2) without enabling trace.
    resetState();
    gArgs = {};
    gArgs.hasNoSleep = true; gArgs.noSleep = 1;
    configureM1();
    assert(m1Mode == 2u && m1TraceEnabled == 0u);
    return 0;
}
"""
        )
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "cfg_m1"
            subprocess.run(
                [os.getenv("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2",
                 "-I", str(ROOT / "package"), "-x", "c++", "-", "-o", str(exe)],
                input=src, text=True, check=True,
            )
            subprocess.run([str(exe)], check=True, timeout=10)

    def test_power_button_darkwake_state_machine(self):
        btn_cpp = (ROOT / "package/PadPowerButton.cpp").read_text()
        a = btn_cpp.index("        const bool sysSleepActive = opd2404_system_sleep_in_progress")
        b = btn_cpp.index("        // Volume Up & Volume Down handling", a)
        step_body = btn_cpp[a:b]
        src = (
            r"""
#include <cassert>
#include <cstdint>
using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0;
struct IOService {
    static unsigned userActiveCalls;
    static IOService *getPMRootDomain() { static IOService s; return &s; }
    void requestUserActive(IOService *, const char *) { ++userActiveCalls; }
};
unsigned IOService::userActiveCalls = 0;
static bool gSysSleep = false, gGopAsleep = false;
static unsigned gDispOnCalls = 0, gDispOffCalls = 0;
static unsigned gSwallow = 0, presses = 0, wakes = 0, sleeps = 0, hidDowns = 0, hidUps = 0;
static bool (*opd2404_system_sleep_in_progress)() = +[]() -> bool { return gSysSleep; };
static bool (*opd2404_gop_asleep)() = +[]() -> bool { return gGopAsleep; };
static void (*opd2404_display_sleep_request)(bool) = +[](bool s) { if (s) ++gDispOffCalls; else ++gDispOnCalls; };
static IOReturn (*opd2404_wake_key_send)(bool) = +[](bool) -> IOReturn { return kIOReturnSuccess; };
static void IOSleep(unsigned) {}

int main() {
    IOService *display = IOService::getPMRootDomain();
    int prevPwr = -1;
    bool pwrArmed = false, hidPwrDown = false;
    auto tick = [&](int pwrDown) {
"""
            + step_body
            + r"""
    };

    // 1. DarkWake (sysSleepActive=1, display asleep) with gSwallow=1 from S2idle power wake:
    //    MUST call requestUserActive() to promote DarkWake->FullWake, NEVER touch display_sleep_request!
    gSysSleep = true; gGopAsleep = true; gSwallow = 1;
    tick(0);
    assert(IOService::userActiveCalls == 1 && gDispOnCalls == 0 && gDispOffCalls == 0 && wakes == 1);

    // 2. DarkWake (sysSleepActive=1, display asleep) with fresh physical power button press (0,0 -> 1,1):
    //    MUST promote via requestUserActive() ONLY without touching display_sleep_request!
    tick(0); tick(0); tick(1); tick(1);
    assert(IOService::userActiveCalls == 2 && gDispOnCalls == 0 && gDispOffCalls == 0 && wakes == 2 && presses == 1);

    // 3. Normal awake desktop (sysSleepActive=0, display awake): press requests display sleep.
    gSysSleep = false; gGopAsleep = false;
    tick(0); tick(0); tick(1); tick(1);
    assert(gDispOffCalls == 1 && sleeps == 1 && gDispOnCalls == 0);

    // 4. Normal display-asleep (sysSleepActive=0, display asleep): press wakes display + requestUserActive.
    gGopAsleep = true;
    tick(0); tick(0); tick(1); tick(1);
    assert(gDispOnCalls == 1 && IOService::userActiveCalls == 3 && wakes == 3);
    return 0;
}
"""
        )
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "pwr_btn_sm"
            subprocess.run(
                [os.getenv("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2",
                 "-x", "c++", "-", "-o", str(exe)],
                input=src, text=True, check=True,
            )
            subprocess.run([str(exe)], check=True, timeout=10)

    def test_gunyah_wdt_sleep_tick_eval(self):
        # Verify A-P0-2 Gunyah status-query error semantics directly against PadGunyahWatchdog.h
        src = r"""
#include <cassert>
#include <cstddef>
#include <cstdint>
#include "PadGunyahWatchdog.h"

int main() {
    using PadGunyahWatchdog::QueryStatus;
    using PadGunyahWatchdog::evalSleepTickOk;

    // 1. Both PMIC and Gunyah healthy -> ok
    assert(evalSleepTickOk(true, true, true, QueryStatus::kEnabled, true));
    // 2. Single-dog PMIC failure while Gunyah refreshed -> MUST fail
    assert(!evalSleepTickOk(true, false, true, QueryStatus::kEnabled, true));
    // 3. Single-dog Gunyah refresh failure while PMIC ok -> MUST fail
    assert(!evalSleepTickOk(true, true, true, QueryStatus::kEnabled, false));
    // 4. Gunyah status query error (kError) MUST NEVER be misclassified as disabled!
    assert(!evalSleepTickOk(true, true, true, QueryStatus::kError, false));
    assert(!evalSleepTickOk(true, true, false, QueryStatus::kError, false));
    assert(!evalSleepTickOk(false, false, true, QueryStatus::kError, false));
    // 5. Gunyah unexpectedly disabled when armed at sleep entry -> MUST fail
    assert(!evalSleepTickOk(true, true, true, QueryStatus::kDisabled, false));
    // 6. Gunyah genuinely not armed at sleep entry and still disabled, PMIC ok -> ok
    assert(evalSleepTickOk(true, true, false, QueryStatus::kDisabled, false));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            inc_dir = Path(td) / "pexpert"
            inc_dir.mkdir()
            (inc_dir / "pexpert.h").write_text(
                "#pragma once\n"
                "#include <stddef.h>\n"
                "static inline bool PE_get_default(const char *, void *, size_t) { return false; }\n"
                "static inline bool PE_parse_boot_argn(const char *, void *, size_t) { return false; }\n"
            )
            exe = Path(td) / "gunyah_wdt_eval"
            subprocess.run(
                [os.getenv("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2",
                 "-I", str(td), "-I", str(ROOT / "package"), "-x", "c++", "-", "-o", str(exe)],
                input=src, text=True, check=True,
            )
            subprocess.run([str(exe)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
