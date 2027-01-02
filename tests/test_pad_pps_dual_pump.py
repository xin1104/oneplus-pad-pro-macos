# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host C11/C++17 freestanding, source-contract, and 5-scenario physics replay tests
for OPD2404 USB-PD SPR PPS dual-SC8547A 2:1 charge-pump charging."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HEADER_TEST = r"""
#include <assert.h>
#include <string.h>
#include "PadPps.h"
#include "PadChargePolicy.h"

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void make_pdo_reply(uint8_t buf[528], const uint32_t *pdos, unsigned n) {
    memset(buf, 0, 528);
    put32(buf + 0, 0x800au);
    put32(buf + 4, 1u);
    put32(buf + 8, 0x10004u);
    for (unsigned i = 0; i < n && i < 7u; ++i) put32(buf + 20u + 4u * i, pdos[i]);
    put32(buf + 524u, (2u + n) * 4u);
}

int main(void) {
    /* 1. 100W SPR PPS brick: Fixed 5V pdo0=0x0a01912c (DRD=1, UsbCommCapable=0) + 5-21V/5A APDO */
    uint8_t pkt[528];
    const uint32_t brick100[] = {
        0x0a01912cu, /* 5V 3A: Unconstrained=1, DRD=1, UsbCommCapable=0 -> wall brick */
        0x0002d12cu, /* 9V 3A */
        0x0003c12cu, /* 12V 3A */
        0x0004b12cu, /* 15V 3A */
        0x000641f4u, /* 20V 5A = 100W */
        0xc9a43264u  /* SPR PPS 5000..21000mV 5000mA powerLimited=1 */
    };
    make_pdo_reply(pkt, brick100, 6u);
    PadPpsApdo apdo;
    assert(padPpsParsePdoReply(pkt, sizeof(pkt), &apdo));
    assert(apdo.valid && apdo.hasFixed5v && !apdo.usbCommOrDrd && apdo.rawLen == 32u);
    assert(apdo.pos == 6 && apdo.minMv == 5000u && apdo.maxMv == 21000u);
    assert(apdo.maxMa == 5000u && apdo.powerLimited && apdo.ratedWatts == 100u);
    /* Full 512-byte SM8650 ADSP reply length */
    put32(pkt + 524u, 512u);
    assert(padPpsParsePdoReply(pkt, sizeof(pkt), &apdo) && apdo.rawLen == 512u &&
           apdo.pdoCount == 6u && !apdo.usbCommOrDrd);

    /* 1b. 5-PDO reply (data_size = 28) & USB-C DP monitor/hub Fixed 5V (bit 26 UsbCommCapable=1) */
    const uint32_t brick5[] = {0x0a01912cu, 0x0002d12cu, 0x0004b12cu, 0x000641f4u, 0xc9a43264u};
    make_pdo_reply(pkt, brick5, 5u);
    assert(padPpsParsePdoReply(pkt, sizeof(pkt), &apdo) && apdo.rawLen == 28u &&
           apdo.pos == 5 && !apdo.usbCommOrDrd);
    const uint32_t dockPdos[] = {0x2f01912cu, 0xc9a43264u};
    make_pdo_reply(pkt, dockPdos, 2u);
    assert(padPpsParsePdoReply(pkt, sizeof(pkt), &apdo) && apdo.usbCommOrDrd);

    /* 1c. padPpsWallSink accepts DFP (partner=1) & post-UOR UFP (partner=2), rejects Source/AltMode */
    assert(padPpsWallSink(0x202a0804u));
    assert(padPpsWallSink(0x402a0804u));
    assert(!padPpsWallSink(0x201a0804u));
    assert(!padPpsWallSink(0x204a0804u));
    assert(!padPpsWallSink(0x602a0804u));

    /* Reject malformed size / opcode / short (< 12) / unaligned length */
    make_pdo_reply(pkt, brick100, 6u);
    assert(!padPpsParsePdoReply(pkt, 524u, &apdo));
    pkt[8] = 0x05;
    assert(!padPpsParsePdoReply(pkt, sizeof(pkt), &apdo));
    pkt[8] = 0x04;
    put32(pkt + 524u, 8u);
    assert(!padPpsParsePdoReply(pkt, sizeof(pkt), &apdo));
    put32(pkt + 524u, 29u);
    assert(!padPpsParsePdoReply(pkt, sizeof(pkt), &apdo));
    put32(pkt + 524u, 32u);
    assert(padPpsParsePdoReply(pkt, sizeof(pkt), &apdo));

    /* 2. 3A PPS cable (3000mA) -> 2500mA pump target after 500mA buck reserve */
    const uint32_t cable3a[] = {0x0801912cu, 0x0002d12cu, 0xc0dc323cu};
    make_pdo_reply(pkt, cable3a, 3u);
    PadPpsApdo apdo3a;
    assert(padPpsParsePdoReply(pkt, sizeof(pkt), &apdo3a));
    assert(apdo3a.maxMa == 3000u && apdo3a.maxMv == 11000u);
    uint32_t ceil3a = 0;
    assert(padPpsComputeTargetMa(&apdo3a, 50, 300, 3900, 450, 8800, &ceil3a) == 2500u);

    /* 3. 20W 2.2A PPS -> rejected (< 3000 mA minimum APDO) */
    const uint32_t pps20w[] = {0x0801912cu, 0xc0dc322cu};
    make_pdo_reply(pkt, pps20w, 2u);
    PadPpsApdo badApdo;
    assert(!padPpsParsePdoReply(pkt, sizeof(pkt), &badApdo));

    /* 4. 45W powerLimited=1 5A APDO at 10V -> 4500mA total - 500mA buck = 4000mA */
    const uint32_t pps45w[] = {0x0801912cu, 0x0004b12cu, 0xc8dc3264u};
    make_pdo_reply(pkt, pps45w, 3u);
    PadPpsApdo apdo45;
    assert(padPpsParsePdoReply(pkt, sizeof(pkt), &apdo45));
    assert(apdo45.ratedWatts == 45u);
    uint32_t ceil45 = 0;
    assert(padPpsComputeTargetMa(&apdo45, 50, 300, 3900, 450, 10000, &ceil45) == 4000u);

    /* 5. 100W SOC / temperature / cell-voltage / monotonic session ceiling tiers */
    uint32_t ceil = 0;
    assert(padPpsComputeTargetMa(&apdo, 55, 300, 3950, 450, 9800, &ceil) == 4500u);
    ceil = 0;
    assert(padPpsComputeTargetMa(&apdo, 78, 300, 4100, 450, 9600, &ceil) == 4000u);
    ceil = 0;
    assert(padPpsComputeTargetMa(&apdo, 78, 300, 4330, 450, 9400, &ceil) == 3000u);
    ceil = 0;
    assert(padPpsComputeTargetMa(&apdo, 84, 300, 4300, 450, 9400, &ceil) == 3000u);
    ceil = 0;
    assert(padPpsComputeTargetMa(&apdo, 88, 300, 4300, 450, 9200, &ceil) == 2000u);
    ceil = 0;
    assert(padPpsComputeTargetMa(&apdo, 95, 300, 4300, 450, 9200, &ceil) == 2000u);
    ceil = 0;
    assert(padPpsComputeTargetMa(&apdo, 98, 300, 4300, 450, 9200, &ceil) == 0u);
    ceil = 0;
    assert(padPpsComputeTargetMa(&apdo, 55, 150, 3950, 450, 9200, &ceil) == 0u);
    ceil = 0;
    assert(padPpsComputeTargetMa(&apdo, 55, 485, 3950, 450, 9200, &ceil) == 0u);
    ceil = 0;
    assert(padPpsComputeTargetMa(&apdo, 55, 300, 3950, 450, 9600, &ceil) == 4500u);
    assert(padPpsComputeTargetMa(&apdo, 55, 430, 3950, 450, 9600, &ceil) == 3000u);
    assert(padPpsComputeTargetMa(&apdo, 55, 320, 3950, 450, 9600, &ceil) == 3000u);

    /* 6. Quantization supports 20 mV / 50 mA steps up to 10000 mV */
    assert(padPpsQuantizeMv(&apdo, 9875u) == 9860u);
    assert(padPpsQuantizeMv(&apdo, 10200u) == 10000u);
    assert(padPpsQuantizeMa(&apdo, 5000u) == 5000u);

    /* 7. PadChargePolicy integration */
    assert(strcmp(opd2404_charge_protocol_name(PAD_CHARGE_PROTO_PPS_CP), "pps-cp") == 0);
    PadChargeLimitState lst;
    memset(&lst, 0, sizeof(lst));
    PadChargePolicyDecision dec = opd2404_charge_policy_evaluate(
        &lst, 60, 100, 300, PAD_CHARGE_PROTO_PPS_CP, 8600, true);
    assert(dec.allow_charging && dec.allow_charge_pump);
    return 0;
}
"""

REPLAY_HARNESS = r"""
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <algorithm>
#include "PadBattery.h"
#include "PadChargePolicy.h"
#include "PadSvoocProto.h"
#include "PadPps.h"
#include "PadWcdUsbss.h"

constexpr unsigned kIOPMDriverAssertionCPUBit = 1, kIOPMDriverAssertionLevelOn = 255;
constexpr unsigned kMillisecondScale = 1;
constexpr unsigned kUsbSet = 0x33, kUsbPropIcl = 5, kBatterySet = 0x31;
constexpr unsigned kBattPropFv = 8, kBattPropFcc = 10, kBattPropChgEnable = 24, kBattPropPdConfig = 25;
constexpr unsigned kHvIdle = 0, kHvActive9V = 3;

typedef unsigned IOPMDriverAssertionID;

uint64_t gNow = 1000;
uint64_t mach_absolute_time() { return gNow; }
void clock_interval_to_deadline(unsigned ms, unsigned, uint64_t *d) { *d = gNow + ms; }
void absolutetime_to_nanoseconds(uint64_t dt, uint64_t *ns) { *ns = dt * 1000000ULL; }
void IOSleep(unsigned ms) { gNow += ms; }

struct IOService {
    static IOService *getPMRootDomain() { static IOService r; return &r; }
    unsigned createPMAssertion(int, int, IOService *, const char *) { return 77; }
    void releasePMAssertion(unsigned id) { assert(id == 77); }
};

struct Plant {
    uint32_t sourceMv = 5000;
    uint32_t sourceMa = 3000;
    uint32_t cellOcvMv = 3950;
    uint32_t buckIclUa = 2000000;
    uint32_t cableMohm = 260;
    uint32_t pumpLegMohm = 210;
    uint32_t pathDropBonusMv = 0;
    uint32_t leg0BiasMa = 0;
    uint32_t dieDeciC = 340;
    int selfClearLeft = 2;
    bool ucsiConnected = true;
    uint32_t ucsiGen = 1;
    uint32_t ucsiStatus = 0x202a0804;
    bool usbData = false;
    bool dpActive = false;
    bool otgSource = false;
    bool sawIclZero = false;
    bool sawPdqcAfterStop = false;
    uint32_t keepaliveCount = 0;
    uint32_t pd5vAfterStopCount = 0;
    uint8_t regs[2][256] = {};

    void resetRegs() {
        memset(regs, 0, sizeof(regs));
        for (int i = 0; i < 2; ++i) {
            regs[i][0x04] = 0x36;
            regs[i][0x06] = 0x20;
            regs[i][0x07] = i ? 0x05 : 0x04;
            regs[i][0x08] = 0x0c;
            regs[i][0x0f] = 0x40;
        }
    }

    void updateAdc() {
        const bool mOn = (regs[0][0x07] & 0x80) != 0;
        const bool sOn = (regs[1][0x07] & 0x80) != 0;
        const uint32_t buckMa = (buckIclUa >= 500000) ? 450 : (buckIclUa / 1000);
        const uint32_t nLegs = (mOn ? 1u : 0u) + (sOn ? 1u : 0u);
        const uint32_t rEsr = 12u;
        const int32_t vOpen = int32_t(sourceMv) - int32_t((buckMa * cableMohm) / 1000u);
        const int32_t vBat0 = int32_t(cellOcvMv) + int32_t((buckMa * rEsr) / 1000u);
        uint32_t im = 0, is = 0;
        if (nLegs > 0 && vOpen > 2 * vBat0) {
            const uint32_t rEq = cableMohm + (pumpLegMohm / nLegs) + 4u * rEsr;
            uint32_t iTot = uint32_t((int64_t(vOpen - 2 * vBat0) * 1000LL) / int64_t(rEq));
            const uint32_t avail = sourceMa > buckMa ? (sourceMa - buckMa) : 0u;
            if (iTot > avail) iTot = avail;
            if (mOn && sOn) { im = iTot / 2u + leg0BiasMa; is = iTot - iTot / 2u; }
            else if (mOn) { im = iTot + leg0BiasMa; }
            else { is = iTot; }
        }
        const uint32_t iTotActual = im + is;
        const uint32_t drop = ((buckMa + iTotActual) * cableMohm) / 1000u;
        const uint32_t vbus = (sourceMv > drop) ? (sourceMv - drop) : 0u;
        const uint32_t vbatM = cellOcvMv + ((2u * iTotActual + buckMa) * rEsr) / 1000u;
        const uint32_t vsysM = vbatM + 35u;
        const uint32_t vsysS = vbatM + ((im + is) * 22u) / 1000u + pathDropBonusMv;
        auto set12 = [&](int leg, uint8_t reg, uint32_t raw) {
            regs[leg][reg] = uint8_t((raw >> 8) & 0x0f);
            regs[leg][reg + 1] = uint8_t(raw & 0xff);
        };
        for (int i = 0; i < 2; ++i) {
            const uint32_t legI = i ? is : im;
            const uint32_t legVbat = i ? 7u : vbatM;
            const uint32_t legVsys = i ? vsysS : vsysM;
            regs[i][0x06] = (mOn || sOn) ? 0x04 : 0x20;
            set12(i, 0x15, (vbus * 100u) / 375u);
            set12(i, 0x13, (legI * 1000u) / 1875u);
            set12(i, 0x1b, (legVbat * 100u) / 125u);
            set12(i, 0x19, (legVsys * 100u) / 125u);
            set12(i, 0x1f, dieDeciC / 5u);
        }
    }

    uint32_t chipVbusMv() const {
        uint16_t raw = uint16_t(((regs[0][0x15] & 0x0f) << 8) | regs[0][0x16]);
        return raw * 375u / 100u;
    }
    uint32_t legIbusMa(int i) const {
        uint16_t raw = uint16_t(((regs[i][0x13] & 0x0f) << 8) | regs[i][0x14]);
        return (raw * 1875u + 999u) / 1000u;
    }
} gPlant;

struct IOLock { bool held = false; };
IOLock gScLockObj;
void IOLockLock(IOLock *l) { assert(l && !l->held); l->held = true; }
void IOLockUnlock(IOLock *l) { assert(l && l->held); l->held = false; }

bool qcom_ucsi_connection(uint32_t *g, uint32_t *st) {
    if (!gPlant.ucsiConnected) return false;
    *g = gPlant.ucsiGen; *st = gPlant.ucsiStatus; return true;
}
bool qcom_ucsi_ready() { return true; }
bool qcom_ucsi_power_source() { return gPlant.otgSource; }
bool opd2404_usb_device_enumerated() { return gPlant.usbData; }
bool opd2404_dp_is_active() { return gPlant.dpActive; }
int opd2404_charge_limit_pct = 100;
volatile int fastchgEnabled = 1;
volatile int ppsEnabled = 1;

bool scReadReg(unsigned i, uint8_t reg, uint8_t &val) {
    if (reg == 0x13 || reg == 0x15 || reg == 0x19 || reg == 0x1b || reg == 0x1f || reg == 0x06)
        gPlant.updateAdc();
    val = gPlant.regs[i][reg];
    if (reg == 0x0f) gPlant.regs[i][0x0f] = 0;
    return true;
}
bool scWriteReg(unsigned i, uint8_t reg, uint8_t val) {
    if (reg == 0x07 && (val & 0x80)) {
        assert((gPlant.regs[i][0x2b] & 0x80) == 0);
        assert(gPlant.regs[i][0x09] == kPadPpsScWatchdog5s);
        if (i == 1) {
            assert((gPlant.regs[0][0x05] & 0x80) != 0);
        }
        gPlant.regs[i][reg] = val;
        if (i == 0 && gPlant.selfClearLeft > 0) {
            --gPlant.selfClearLeft;
            gPlant.regs[0][0x07] &= ~0x80u;
        }
        return true;
    }
    gPlant.regs[i][reg] = val;
    return true;
}
bool scReadWord(unsigned i, uint8_t reg, uint16_t &w) {
    gPlant.updateAdc();
    w = uint16_t(gPlant.regs[i][reg] | (uint16_t(gPlant.regs[i][reg + 1]) << 8));
    return true;
}
bool scUpdateBits(unsigned i, uint8_t reg, uint8_t mask, uint8_t val) {
    uint8_t tmp = 0;
    return scReadReg(i, reg, tmp) && scWriteReg(i, reg, uint8_t((tmp & ~mask) | (val & mask)));
}
bool verifiedMask(unsigned i, uint8_t reg, uint8_t val, uint8_t mask) {
    uint8_t rd = 0;
    return scWriteReg(i, reg, val) && scReadReg(i, reg, rd) && ((rd & mask) == (val & mask));
}
bool applyPdqcLocked() {
    for (int i = 0; i < 2; ++i) {
        gPlant.regs[i][0x04] = 0x36;
        gPlant.regs[i][0x07] = i ? 0x05 : 0x04;
        gPlant.regs[i][0x2b] = 0x00;
    }
    gPlant.sawPdqcAfterStop = true;
    return true;
}

struct ScMock {
    IOLock *lock = &gScLockObj;
    bool ready = true, session = false, stopFailed = false;
    bool present[2] = {true, true};
    uint8_t reg04[2] = {}, reg07[2] = {}, reg2b[2] = {};
    uint32_t activePowerMw = 0, activeSessionPeakMw = 0, peakPowerMw = 0;
    struct PpsScState {
        bool active = false, masterOn = false, slaveOn = false, ucpArmed[2] = {};
        uint8_t armStep = 0, restarts = 0, slaveRestarts = 0, lastReason = 0, highWaterPhase = 0;
        uint8_t lastR06[2] = {}, lastR0f[2] = {};
        uint32_t generation = 0, polls = 0, maxPowerMw = 0, maxLegMa[2] = {}, maxPathDropMv = 0;
        IOPMDriverAssertionID assertion = 0;
        PadPumpAdc leg[2] = {};
    } pps;
} gSc;

@SC8547_PPS@

bool opd2404_svooc_stopped(bool) { return true; }
bool opd2404_sc8547_eval_policy(int soc, int tempDc, uint8_t, uint32_t, uint32_t) {
    return soc < opd2404_charge_limit_pct && tempDc >= 0 && tempDc <= 480;
}

struct SetCmd { uint32_t op, id, value; };
struct Session {
    SetCmd cmdQueue[16] = {};
    uint8_t cmdHead = 0, cmdTail = 0;
    bool cmdWaiting = false;
    SetCmd activeCmd = {};
    bool changed = false, fastPollNeeded = false;
    uint32_t fastPollMs = 2000;
    bool pumpAttempt = false, pumpIcl = false, recovering = false, pumpFailed = false;
    bool prepareSleep = false, bypassActive = false, weSuspendedCharger = false, fccInitialized = false;
    bool otgOnline = false, otgInitPending = false;
    PadBatteryReading reading = {};
    PadChargerState chg = {};
    bool ppsAttempt = false, ppsRecovering = false, ppsFailed = false, ppsUnsupported = false, ppsWallBrick = false;
    bool ppsPdoQueryPending = false, ppsPdoWaiting = false, ppsStepDownSent = false, ppsRecoverSent = false, ppsPrepCmdsSent = false;
    uint8_t ppsCenterSteps = 0, ppsLastScStep = 0;
    uint32_t ppsGeneration = 0, ppsSessionCeilingMa = 0, ppsErrors = 0;
    uint64_t ppsPdoDeadline = 0, ppsSettleUntil = 0, ppsKeepaliveAt = 0, ppsStartedAt = 0, ppsRetryAt = 0, ppsRecoverDeadline = 0, ppsLastMonitorAt = 0;
    PadPpsApdo ppsApdo = {};
    PadPpsRegState ppsReg = {};
    PadPumpAdc ppsLegs[2] = {};
};

bool enqueueSetCmd(Session *s, uint32_t op, uint32_t id, uint32_t value) {
    uint8_t next = uint8_t((s->cmdTail + 1u) & 15u);
    if (next == s->cmdHead) return false;
    s->cmdQueue[s->cmdTail] = {op, id, value};
    s->cmdTail = next;
    return true;
}

@GLINK_PPS@

static void put32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}
static void makeBrick100Pdo(uint8_t buf[528]) {
    memset(buf, 0, 528);
    put32(buf + 0, 0x800au); put32(buf + 4, 1u); put32(buf + 8, 0x10004u);
    const uint32_t pdos[] = {0x0a01912cu, 0x0002d12cu, 0x0003c12cu, 0x0004b12cu, 0x000641f4u, 0xc9a43264u};
    for (unsigned i = 0; i < 6; ++i) put32(buf + 20u + 4u * i, pdos[i]);
    put32(buf + 524u, 512u);
}
static void makeFixedOnlyPdo(uint8_t buf[528]) {
    memset(buf, 0, 528);
    put32(buf + 0, 0x800au); put32(buf + 4, 1u); put32(buf + 8, 0x10004u);
    const uint32_t pdos[] = {0x0801912cu, 0x0002d0c8u};
    for (unsigned i = 0; i < 2; ++i) put32(buf + 20u + 4u * i, pdos[i]);
    put32(buf + 524u, 16u);
}

PadBatteryReading makeReading(int socPct, int tempDeciC, int32_t adapterType = 8) {
    gPlant.updateAdc();
    PadBatteryReading r{};
    r.valid = (1u << FieldCount) - 1u;
    auto *v = r.value;
    v[Online] = 1; v[Present] = 1; v[Status] = 1;
    v[Capacity] = socPct * 100;
    v[Temperature] = tempDeciC * 10;
    const uint32_t totPumpMa = gPlant.legIbusMa(0) + gPlant.legIbusMa(1);
    const uint32_t buckMa = (gPlant.buckIclUa >= 500000) ? 450 : (gPlant.buckIclUa / 1000);
    const uint32_t cellMv = gPlant.cellOcvMv + ((totPumpMa * 2u + buckMa) * 12u) / 1000u;
    v[Voltage] = int32_t(cellMv * 1000u);
    v[Current] = -int32_t((totPumpMa * 2u + buckMa) * 1000u);
    v[UsbVoltage] = int32_t(gPlant.chipVbusMv() * 1000u);
    v[UsbCurrent] = int32_t(buckMa * 1000u);
    v[UsbLimit] = int32_t(gPlant.buckIclUa);
    v[UsbMax] = 5000000;
    v[ChargerEnabled] = 1;
    v[AdapterType] = adapterType;
    v[AdapterSubtype] = 0;
    v[TypecMode] = 0;
    v[CidStatus] = 1;
    v[TypecCcOrientation] = 1;
    v[BatteryVoltageMax] = 4455000;
    return r;
}

void drainGlink(Session &s, const uint8_t *pdoReply, bool injectNotif = true) {
    if (s.ppsPdoQueryPending) {
        s.ppsPdoQueryPending = false;
        ppsOnPdoReply(&s, pdoReply, pdoReply ? 528u : 0u);
    }
    while (s.cmdHead != s.cmdTail) {
        s.activeCmd = s.cmdQueue[s.cmdHead];
        s.cmdHead = uint8_t((s.cmdHead + 1u) & 15u);
        const auto &cmd = s.activeCmd;
        if (cmd.op == kUsbSet && cmd.id == kUsbPropIcl) {
            if (cmd.value == 0) gPlant.sawIclZero = true;
            gPlant.buckIclUa = cmd.value;
        } else if (cmd.op == kBatterySet && cmd.id == kBattPropFcc) {
            /* SM8650 ADSP rejects PM8550B buck FCC > 4000000 uA with rc=514. */
            assert(cmd.value <= 4000000u);
        } else if (cmd.op == kBatterySet && cmd.id == kBattPropPdConfig) {
            if (cmd.value == 5000 && s.ppsRecovering) {
                assert(opd2404_pps_stopped());
                assert((gPlant.regs[0][0x07] & 0x80) == 0 && (gPlant.regs[1][0x07] & 0x80) == 0);
                assert(gPlant.regs[0][0x04] == 0x36 && gPlant.regs[1][0x04] == 0x36);
                ++gPlant.pd5vAfterStopCount;
            }
            gPlant.sourceMv = cmd.value;
        } else if (cmd.op == kUsbSet && cmd.id == kPadUsbPropPpsVolt) {
            const uint32_t prev = gPlant.sourceMv;
            gPlant.sourceMv = cmd.value;
            if (cmd.value == prev) ++gPlant.keepaliveCount;
            if (injectNotif) {
                uint32_t ng = 0, ns = 0;
                const bool keepPpsSink = qcom_ucsi_connection(&ng, &ns) &&
                                         ng == s.ppsGeneration && padPpsWallSink(ns);
                assert(keepPpsSink);
            }
        } else if (cmd.op == kUsbSet && cmd.id == kPadUsbPropPpsCurr) {
            gPlant.sourceMa = cmd.value;
        }
        ppsAck(&s, true);
    }
}

int main() {
    uint8_t brick100Pdo[528];
    makeBrick100Pdo(brick100Pdo);

    /* Scenario 1: 100W PPS brick starting at AdapterType=6 + 9V PD + post-UOR partner=2,
     * 260 mOhm cable, 2x Master CHG_EN transient self-clear */
    gPlant = Plant{};
    gPlant.resetRegs();
    gPlant.sourceMv = 9000;
    gPlant.ucsiStatus = 0x402a0804;
    gSc = ScMock{};
    Session s{};
    for (int step = 0; step < 110; ++step) {
        auto r = makeReading(58, 300, step < 3 ? 6 : 8);
        s.reading = r;
        assert(ppsControl(&s, r, false));
        drainGlink(s, brick100Pdo);
        gNow += (s.fastPollMs ? s.fastPollMs : 100u);
    }
    assert(!gPlant.sawIclZero);
    assert(s.ppsWallBrick);
    assert(s.chg.ppsActive == 1 && s.chg.ppsPhase == PadPpsHold);
    assert(s.chg.ppsHighWaterPhase == PadPpsHold && s.chg.ppsPdoBytes == 512u && s.chg.ppsPdoCount == 6u);
    assert(s.chg.mode == PAD_CHARGE_PROTO_PD9V);
    assert(s.chg.adapterRatedWatts == 100u);
    assert(s.chg.ppsTargetMa == 4500u);
    assert(s.chg.ppsRequestedMv > 9000u && s.chg.ppsRequestedMv <= 10000u);
    assert(gPlant.chipVbusMv() <= 9400u);
    const uint32_t pumpMa = gPlant.legIbusMa(0) + gPlant.legIbusMa(1);
    assert(pumpMa >= 4250u && pumpMa <= 4650u);
    assert(gSc.pps.restarts == 2);
    assert(gSc.pps.ucpArmed[0] && gSc.pps.ucpArmed[1]);
    assert(gPlant.keepaliveCount >= 1u);

    /* Scenario 2: Path-drop 175 mV soft taper (-100 mV), then 200 mV hard stop -> 5V */
    const uint32_t beforeTaperMv = s.chg.ppsRequestedMv;
    gPlant.pathDropBonusMv = 90;
    gNow += 500;
    {
        auto r = makeReading(58, 300);
        assert(ppsControl(&s, r, false));
        drainGlink(s, brick100Pdo);
        assert(s.chg.ppsActive == 1 && s.ppsReg.outputTaper && s.chg.ppsRequestedMv == beforeTaperMv - 100u);
    }
    gPlant.pathDropBonusMv = 140;
    gNow += 500;
    {
        auto r = makeReading(58, 300);
        assert(ppsControl(&s, r, false));
        assert(!s.ppsAttempt && s.ppsRecovering && s.chg.ppsFault == PadPpsPathDrop);
        assert(opd2404_pps_stopped());
        assert(ppsControl(&s, r, false));
        drainGlink(s, brick100Pdo);
        assert(gPlant.pd5vAfterStopCount >= 1u);
    }

    /* Scenario 3: SOC 78% 4A tier, emergency leg backoff, and prepareSleep 5V drain */
    gPlant = Plant{};
    gPlant.resetRegs();
    gPlant.cellOcvMv = 4080;
    gPlant.selfClearLeft = 0;
    gSc = ScMock{};
    s = Session{};
    for (int step = 0; step < 100; ++step) {
        auto r = makeReading(78, 300, 6);
        s.reading = r;
        assert(ppsControl(&s, r, false));
        drainGlink(s, brick100Pdo);
        gNow += (s.fastPollMs ? s.fastPollMs : 100u);
    }
    assert(s.chg.ppsActive == 1 && s.chg.ppsTargetMa == 4000u);
    const uint32_t preEmergMv = s.chg.ppsRequestedMv;
    gPlant.leg0BiasMa = 850;
    gNow += 500;
    {
        auto r = makeReading(78, 300);
        assert(ppsControl(&s, r, false));
        drainGlink(s, brick100Pdo);
        assert(s.chg.ppsActive == 1 && s.ppsReg.emergSteps == 1 && s.chg.ppsRequestedMv == preEmergMv - 100u);
    }
    gPlant.leg0BiasMa = 0;
    s.prepareSleep = true;
    gNow += 500;
    {
        auto r = makeReading(78, 300);
        assert(ppsControl(&s, r, false));
        assert(!s.ppsAttempt && s.ppsRecovering && opd2404_pps_stopped());
        assert(ppsControl(&s, r, false));
        drainGlink(s, brick100Pdo);
        auto r5 = makeReading(78, 300);
        assert(!ppsControl(&s, r5, false) && !s.ppsRecovering);
        assert(gPlant.sourceMv == 5000u && gPlant.pd5vAfterStopCount >= 1u);
    }

    /* Scenario 4: Fixed-PD-only adapter hands off cleanly without disturbing VBUS */
    {
        uint8_t fixedPdo[528];
        makeFixedOnlyPdo(fixedPdo);
        gPlant = Plant{};
        gPlant.resetRegs();
        gPlant.sourceMv = 5000;
        gSc = ScMock{};
        Session sf{};
        auto r = makeReading(50, 300, 6);
        sf.reading = r;
        assert(ppsControl(&sf, r, false));
        assert(sf.chg.ppsPhase == PadPpsQueryPdo);
        assert(ppsControl(&sf, r, false));
        drainGlink(sf, fixedPdo);
        assert(sf.ppsUnsupported && sf.pumpFailed && sf.ppsWallBrick && sf.chg.ppsLastFault == PadPpsNoApdo);
        assert(gPlant.sourceMv == 5000u && !ppsControl(&sf, r, false));
    }

    /* Scenario 5: SOC 95% enters 2000 mA dual-pump CV tail tier cleanly */
    {
        gPlant = Plant{};
        gPlant.resetRegs();
        gPlant.cellOcvMv = 4280;
        gPlant.selfClearLeft = 0;
        gSc = ScMock{};
        Session sh{};
        for (int step = 0; step < 80; ++step) {
            auto r = makeReading(95, 300, 6);
            sh.reading = r;
            assert(ppsControl(&sh, r, false));
            drainGlink(sh, brick100Pdo);
            gNow += (sh.fastPollMs ? sh.fastPollMs : 100u);
        }
        const uint32_t tailMa = gPlant.legIbusMa(0) + gPlant.legIbusMa(1);
        assert(sh.chg.ppsActive == 1 && sh.chg.ppsTargetMa == 2000u && tailMa >= 1600u);
    }
    return 0;
}
"""


def _pick_compiler(env_key, fallbacks):
    cand = os.environ.get(env_key)
    if cand:
        return cand
    for name in fallbacks:
        if shutil.which(name):
            return name
    raise unittest.SkipTest(f"no host compiler found for {env_key}")


class PadPpsDualPumpTests(unittest.TestCase):
    def _compile_and_run(self, compiler, std, suffix, src):
        with tempfile.TemporaryDirectory() as tmp:
            src_path = Path(tmp) / ("pps_test" + suffix)
            exe_path = Path(tmp) / "pps_test.exe"
            src_path.write_text(src, encoding="utf-8")
            cmd = [
                compiler,
                f"-std={std}",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(ROOT / "package"),
                str(src_path),
                "-o",
                str(exe_path),
            ]
            if suffix == ".cpp":
                # Weak-function address checks trigger tautological-pointer warnings in standalone host mocks.
                res_probe = subprocess.run([compiler, "--version"], capture_output=True, text=True)
                if "clang" in (res_probe.stdout + res_probe.stderr).lower():
                    cmd.insert(5, "-Wno-pointer-bool-conversion")
                else:
                    cmd.insert(5, "-Wno-address")
            subprocess.run(cmd, check=True, cwd=tmp)
            res = subprocess.run([str(exe_path)], cwd=tmp, capture_output=True, text=True, timeout=15)
            if res.returncode != 0:
                self.fail(f"replay exited {res.returncode}\nstdout:\n{res.stdout}\nstderr:\n{res.stderr}")

    def test_pps_header_c11_and_cpp17(self):
        cc = _pick_compiler("CC", ("cc", "gcc", "clang"))
        cxx = _pick_compiler("CXX", ("c++", "g++", "clang++"))
        self._compile_and_run(cc, "c11", ".c", HEADER_TEST)
        self._compile_and_run(cxx, "c++17", ".cpp", HEADER_TEST)

    def test_pps_source_contracts(self):
        ks = (ROOT / "package/KernelSupport.c").read_text(encoding="utf-8")
        self.assertIn("opd2404_pps_enable", ks)
        self.assertIn("opd2404_pps_get_enable", ks)
        self.assertIn("opd2404_pps_set_enable", ks)

        batt_h = (ROOT / "package/PadBattery.h").read_text(encoding="utf-8")
        for token in ("ppsActive", "ppsPhase", "ppsFault", "ppsPending", "ppsRequestedMv", "ppsTargetMa"):
            self.assertIn(token, batt_h)

        batt_cpp = (ROOT / "package/PadBattery.cpp").read_text(encoding="utf-8")
        self.assertIn("USB-C PD PPS Fast Charger", batt_cpp)
        self.assertIn("chg.pumpIbusMa + buckMa", batt_cpp)

        pol = (ROOT / "package/PadChargePolicy.h").read_text(encoding="utf-8")
        self.assertIn("PAD_CHARGE_PROTO_PPS_CP", pol)
        self.assertIn('"pps-cp"', pol)

        glink = (ROOT / "package/PadPmicGlink.cpp").read_text(encoding="utf-8")
        self.assertIn("c.ppsPending", glink)
        self.assertIn("opd2404_pps_stop(", glink)
        self.assertNotIn("enqueueSetCmd(s, kBatterySet, kBattPropFcc, 6000000u)", glink)

        sc = (ROOT / "package/PadSc8547.cpp").read_text(encoding="utf-8")
        self.assertIn("opd2404_pps_prepare(", sc)
        self.assertIn("opd2404_pps_enable_master(", sc)
        self.assertIn("opd2404_pps_enable_slave(", sc)
        self.assertIn("opd2404_pps_sample(", sc)
        self.assertIn("opd2404_pps_stop(", sc)

    def test_pps_dual_pump_replay(self):
        cxx = _pick_compiler("CXX", ("c++", "g++", "clang++"))
        sc = (ROOT / "package/PadSc8547.cpp").read_text(encoding="utf-8")
        sc_pps = "namespace {\n\n" + sc[sc.index("bool ppsPortClearLocked()"):]
        glink = (ROOT / "package/PadPmicGlink.cpp").read_text(encoding="utf-8")
        glink_pps = glink[glink.index("void ppsSetPhase(Session *s, uint8_t phase)"):glink.index("void state(void *ctx,")]
        code = REPLAY_HARNESS.replace("@SC8547_PPS@", sc_pps).replace("@GLINK_PPS@", glink_pps)
        self._compile_and_run(cxx, "c++17", ".cpp", code)


if __name__ == "__main__":
    unittest.main()
