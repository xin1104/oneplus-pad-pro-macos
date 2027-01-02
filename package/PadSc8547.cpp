// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 Dual SC8547A Charge-Pump / VOOCPHY I2C Controller (Master SE2 @ 0x988000, Slave SE0 @ 0x980000).
// Matches stock oplus_chg_v2.ko sc8547_voocphy_hw_setting(SETTING_REASON_PDQC) and
// sc8547_slave_hw_setting(SETTING_REASON_PDQC) so PM8550B 9V PD/QC negotiation never trips SC8547A OVP
// or conflicts with VOOCPHY D+/D- lines.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/libkern.h>
#include <stdint.h>
#include "GeniI2c.h"
#include "PadQupSerialVote.h"
#include "PadChargePolicy.h"
#include "PadBattery.h"
#include "PadSvoocProto.h"
#include "PadPps.h"
#include "PadWcdUsbss.h"
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <mach/mach_time.h>

extern "C" {
IOReturn armcpu_spi_share(uint32_t, void (*)(void *), void *) __attribute__((weak_import));
void opd2404_cpuidle_latency_hold(uint32_t);
void opd2404_cpuidle_latency_release();
bool opd2404_usb_active(void) __attribute__((weak_import));
bool opd2404_usb_device_enumerated(void) __attribute__((weak_import));
bool opd2404_dp_is_active(void) __attribute__((weak_import));
bool qcom_ucsi_power_source(void) __attribute__((weak_import));
bool qcom_ucsi_connection(uint32_t *, uint32_t *) __attribute__((weak_import));
}

extern "C" int opd2404_charge_limit_pct __attribute__((weak_import));

namespace {

// SM8650 (OPD2404) stock FDT + gcc-pineapple.c constants for QUP I2C Hub SE2 (Master) and SE0 (Slave)
constexpr uint64_t kGcc = 0x00100000ULL;
constexpr uint64_t kTlmm = 0x0f100000ULL;
constexpr uint64_t kSe[2] = { 0x00988000ULL, 0x00980000ULL }; // [0]=Master (SE2), [1]=Slave (SE0)
constexpr uint64_t kSeSize = 0x4000ULL;
constexpr uint8_t kSc8547Addr = 0x6fu;

// GCC_QUPV3_I2C_S_AHB (BIT 7), CORE (BIT 8), S0 (BIT 10, 0x17004/0x17008), S2 (BIT 12, 0x1703c/0x17040)
constexpr uint32_t kGccVoteOff = 0x52008u;
constexpr uint32_t kGccVoteBits = (1u << 7) | (1u << 8) | (1u << 10) | (1u << 12);
constexpr uint32_t kGccRcg[2] = { 0x17040u, 0x17008u };
constexpr uint32_t kGccHalts[4] = { 0x23000u, 0x23004u, 0x1703cu, 0x17004u };

// GENI I2C Hub 400 kHz timing from stock i2c-msm-geni.ko (verified on OPD2404 PadAudio.cpp)
constexpr uint32_t kHubClkCfg = (2u << 4) | 1u;                      // 0x21
constexpr uint32_t kHubSclCounters = (7u << 20) | (10u << 10) | 24u; // 0x00702818

struct Region {
    OSSharedPtr<IOMemoryMap> keep;
    uintptr_t va = 0;
};

struct Sc8547State {
    IOLock *lock = nullptr;
    Region gcc17, gcc23, gccVote;
    Region pins[4], irqPin;
    uint32_t irqCount = 0;
    bool irqAttached = false;
    Region se[2];
    GeniI2c bus[2];
    bool initialized = false;
    bool ready = false;
    bool workerStarted = false, session = false, pumps = false, latency = false;
    bool pollPhy = true, retried = false;
    bool slavePumps = false;
    bool ucpArmed[2] = {};
    uint8_t slaveLowStreak = 0;
    uint8_t restarts = 0, slaveRestarts = 0;
    bool switchingGrace = false;
    uint64_t slaveSettleUntil = 0;
    uint8_t armStep = 0;
    uint8_t lastR0f[2] = {};
    uint8_t lastErrRx = 0, lastErrFlags = 0;
    bool giveBack = false, stopFailed = false, routeRequested = false;
    IOPMDriverAssertionID assertion = 0;
    PadSvoocState phy{};
    PadSvoocInputs input{};
    uint64_t derateUntil = 0, gaugeUntil = 0, rxUntil = 0, adcAt = 0, feedAt = 0;
    uint32_t frames = 0, cutoffs = 0, generation = 0;
    uint64_t identifyUntil = 0;
    PadVoocFault fault = PadVoocOk;
    bool present[2] = {};
    uint8_t devId[2] = {};
    uint8_t reg04[2] = {};
    uint8_t reg07[2] = {};
    uint8_t reg2b[2] = {};
    uint32_t pdqcCalls = 0;
    uint32_t i2cFail = 0;
    int stage = 0;
    PadChargeLimitState limitState = { false, OPD2404_CHARGE_LIMIT_DEFAULT_PCT };
    PadChargePolicyDecision lastPolicy = {};
    uint8_t activeProtocol = PAD_CHARGE_PROTO_NONE;
    uint8_t lastSessionProtocol = PAD_CHARGE_PROTO_NONE;
    uint32_t activePowerMw = 0;
    uint32_t activeSessionPeakMw = 0;
    uint32_t peakPowerMw = 0;
    uint32_t lastSessionPeakMw = 0;
    int lastSocPct = -1;
    int lastTempDeciC = 250;
    struct PpsScState {
        bool active = false;
        bool masterOn = false;
        bool slaveOn = false;
        bool ucpArmed[2] = {};
        uint8_t armStep = 0;
        uint8_t restarts = 0;
        uint8_t slaveRestarts = 0;
        uint8_t lastReason = 0;
        uint8_t highWaterPhase = 0;
        uint8_t lastR06[2] = {};
        uint8_t lastR0f[2] = {};
        uint32_t generation = 0;
        uint32_t polls = 0;
        uint32_t maxPowerMw = 0;
        uint32_t maxLegMa[2] = {};
        uint32_t maxPathDropMv = 0;
        IOPMDriverAssertionID assertion = 0;
        PadPumpAdc leg[2] = {};
    } pps;
};

Sc8547State gSc;

bool mapRegion(uint64_t phys, uint64_t length, Region &region)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(phys, length);
    if (!memory) return false;
    region.keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    memory->release();
    region.va = region.keep ? static_cast<uintptr_t>(region.keep->getVirtualAddress()) : 0;
    return region.va != 0;
}

inline uint32_t rd32(uintptr_t base, uint32_t reg) { return *reinterpret_cast<volatile uint32_t *>(base + reg); }
inline void wr32(uintptr_t base, uint32_t reg, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t ioRd(void *ctx, uint32_t reg) { return rd32(reinterpret_cast<uintptr_t>(ctx), reg); }
void ioWr(void *ctx, uint32_t reg, uint32_t value)
{
    if (reg == GENI_SE_IRQ_EN) value &= ~GENI_SE_M_IRQ_EN;
    wr32(reinterpret_cast<uintptr_t>(ctx), reg, value);
}

int geniPoll(GeniI2c &g)
{
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        for (unsigned i = 0; i < (gSc.latency ? 500u : 4000u); ++i) {
            const int r = geni_i2c_poll(&g);
            if (r == GeniDone) return 0;
            if (r == GeniFailed) { ++gSc.i2cFail; return -1; }
            IODelay(gSc.latency ? 3 : 10);
        }
        if (geni_i2c_timeout(&g) == GeniDone) return 0;
    }
    ++gSc.i2cFail;
    return -2;
}

bool scReadReg(unsigned idx, uint8_t reg, uint8_t &val)
{
    if (idx >= 2 || !gSc.se[idx].va) return false;
    if (geni_i2c_start_read(&gSc.bus[idx], reg) != 0) { ++gSc.i2cFail; return false; }
    if (geniPoll(gSc.bus[idx]) != 0) return false;
    val = gSc.bus[idx].data;
    return true;
}

bool scWriteReg(unsigned idx, uint8_t reg, uint8_t val)
{
    if (idx >= 2 || !gSc.se[idx].va) return false;
    if (geni_i2c_start_write(&gSc.bus[idx], reg, val) != 0) { ++gSc.i2cFail; return false; }
    return geniPoll(gSc.bus[idx]) == 0;
}

bool scReadWord(unsigned idx, uint8_t reg, uint16_t &value)
{
    if (geni_i2c_start_read_bytes(&gSc.bus[idx], &reg, 1, 2) || geniPoll(gSc.bus[idx])) return false;
    value = uint16_t(gSc.bus[idx].rx);
    return true;
}

bool scWriteWord(uint8_t reg, uint16_t value)
{
    const uint8_t data[] = {reg, uint8_t(value), uint8_t(value >> 8)};
    return !geni_i2c_start_write_bytes(&gSc.bus[0], data, sizeof(data)) && !geniPoll(gSc.bus[0]);
}

// 原机 GPIO59 接主泵低有效中断。共享汇总线只应答本引脚，I2C 留给工作线程。
void phyInterrupt(void *)
{
    const uintptr_t pin = gSc.irqPin.va;
    if (!(rd32(pin, 12) & 1)) return;
    wr32(pin, 12, 0);
    __atomic_add_fetch(&gSc.irqCount, 1u, __ATOMIC_RELAXED);
    thread_wakeup(event_t(&gSc.session));
}

void phyInterruptEnable(bool enable)
{
    if (!gSc.irqAttached) return;
    const uintptr_t pin = gSc.irqPin.va;
    const uint32_t cfg = (rd32(pin, 8) & ~0x71fu) | (3u << 8) | (2u << 2) | (1u << 4);
    wr32(pin, 8, cfg);
    wr32(pin, 12, 0);
    if (enable) wr32(pin, 8, cfg | 1u);
}

bool setupPins()
{
    // Master SE2: gpio68 (SDA), gpio69 (SCL); Slave SE0: gpio64 (SDA), gpio65 (SCL).
    // Stock FDT: function i2chub0_se{0,2} = mux 1, 2 mA drive (0<<6), internal pull-up (3).
    const unsigned i2cPins[4] = { 68, 69, 64, 65 };
    for (unsigned i = 0; i < 4; ++i) {
        if (!mapRegion(kTlmm + static_cast<uint64_t>(i2cPins[i]) * 0x1000ULL, 0x1000, gSc.pins[i]))
            return false;
        wr32(gSc.pins[i].va, 0, (1u << 2) | 3u);
    }
    return true;
}

bool setupClocks()
{
    if (!mapRegion(kGcc + 0x17000ULL, 0x1000, gSc.gcc17) ||
        !mapRegion(kGcc + 0x23000ULL, 0x1000, gSc.gcc23) ||
        !mapRegion(kGcc + 0x52000ULL, 0x1000, gSc.gccVote))
        return false;

    for (uint32_t rcg : kGccRcg) {
        const uint32_t off = rcg & 0xfffu;
        wr32(gSc.gcc17.va, off + 4u, 0u); // 19.2 MHz BI_TCXO
        wr32(gSc.gcc17.va, off, rd32(gSc.gcc17.va, off) | 1u);
        for (unsigned i = 0; i < 1000 && (rd32(gSc.gcc17.va, off) & 1u); ++i) IODelay(5);
    }

    auto *voteReg = reinterpret_cast<volatile uint32_t *>(gSc.gccVote.va + (kGccVoteOff & 0xfffu));
    if (padUpdateQupSerialVotes(voteReg, kGccVoteBits, kGccVoteBits) == UINT32_MAX) return false;

    bool ok = false;
    for (unsigned i = 0; i < 2000 && !ok; ++i) {
        ok = true;
        for (uint32_t reg : kGccHalts) {
            const uintptr_t page = ((reg >> 12) == 0x23u) ? gSc.gcc23.va : gSc.gcc17.va;
            const uint32_t v = rd32(page, reg & 0xfffu);
            if ((v & (1u << 31)) && !(v & 2u)) ok = false;
        }
        if (!ok) IODelay(10);
    }
    return ok;
}

bool setupBus(unsigned b)
{
    if (!mapRegion(kSe[b], kSeSize, gSc.se[b])) return false;
    const uintptr_t se = gSc.se[b].va;
    const uint32_t proto = (rd32(se, GENI_FW_REVISION) >> 8) & 0xffu;
    if (proto != GENI_PROTO_I2C) return false;

    wr32(se, 0x28u, rd32(se, 0x28u) | 0x7fu);   // GENI_CGC_CTRL
    wr32(se, 0xe30u, rd32(se, 0xe30u) | 0xfu);  // SE_DMA_GENERAL_CFG
    wr32(se, 0x24u, 0x7fu);                     // GENI_OUTPUT_CTRL
    wr32(se, 0x20u, 1u);                        // GENI_FORCE_DEFAULT_REG
    wr32(se, 0xe18u, 0u);                       // SE_GSI_EVENT_EN
    wr32(se, GENI_SE_IRQ_EN, rd32(se, GENI_SE_IRQ_EN) & ~GENI_SE_M_IRQ_EN);
    wr32(se, GENI_CLK_CFG, kHubClkCfg);
    wr32(se, GENI_SCL_COUNTERS, kHubSclCounters);

    const GeniIo io = { ioRd, ioWr, reinterpret_cast<void *>(se) };
    uint32_t cfg = 0;
    return geni_i2c_prepare(&gSc.bus[b], &io, kSc8547Addr, &cfg) == 0;
}

void refreshRegsLocked(unsigned idx)
{
    if (!gSc.present[idx]) return;
    scReadReg(idx, 0x04u, gSc.reg04[idx]);
    scReadReg(idx, 0x07u, gSc.reg07[idx]);
    scReadReg(idx, 0x2bu, gSc.reg2b[idx]);
}

bool applyPdqcLocked()
{
    bool any = false;
    bool safe = true;
    // Master SC8547A (oplus_chg_v2.ko sc8547_voocphy_hw_setting case 5 = SETTING_REASON_PDQC)
    // ovp_reg from OPD2404 stock FDT = 0x36 (12V VAC/VBUS OVP), VOOCPHY off (0x2b = 0x00).
    if (gSc.present[0]) {
        bool ok = scWriteReg(0, 0x00u, 0x2eu) &&
                  scWriteReg(0, 0x04u, 0x36u) &&
                  scWriteReg(0, 0x02u, 0x01u) &&
                  scWriteReg(0, 0x07u, 0x04u) &&
                  scWriteReg(0, 0x09u, 0x10u) &&
                  scWriteReg(0, 0x11u, 0x00u) &&
                  scWriteReg(0, 0x2bu, 0x00u);
        refreshRegsLocked(0);
        safe = safe && ok;
        any = true;
    }
    // Slave SC8547A (oplus_chg_v2.ko sc8547_slave_hw_setting case 5 = SETTING_REASON_PDQC)
    if (gSc.present[1]) {
        bool ok = scWriteReg(1, 0x02u, 0x01u) &&
                  scWriteReg(1, 0x04u, 0x36u) &&
                  scWriteReg(1, 0x07u, 0x05u) &&
                  scWriteReg(1, 0x09u, 0x00u) &&
                  scWriteReg(1, 0x11u, 0x00u) &&
                  scWriteReg(1, 0x2bu, 0x00u);
        refreshRegsLocked(1);
        safe = safe && ok;
        any = true;
    }
    ++gSc.pdqcCalls;
    return any && safe;
}

bool verifiedMask(unsigned i, uint8_t reg, uint8_t val, uint8_t mask);

void initLocked()
{
    if (gSc.initialized) return;
    gSc.initialized = true;
    gSc.stage = 1;
    if (!setupPins()) { gSc.stage = -1; return; }
    gSc.stage = 2;
    if (!setupClocks()) { gSc.stage = -2; return; }
    gSc.stage = 3;

    unsigned found = 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (!setupBus(i)) continue;
        uint8_t id = 0;
        // REG31/32 are predata. Only REG36 identifies SC8547A.
        if (scReadReg(i, 0x36u, id) && id == kSc8547A) {
            gSc.present[i] = true;
            gSc.devId[i] = id;
            refreshRegsLocked(i);
            ++found;
        }
    }
    if (!found) { gSc.stage = -3; return; }
    if (gSc.present[0] && gSc.present[1] && &armcpu_spi_share &&
        mapRegion(kTlmm + 59u * 0x1000u, 0x1000, gSc.irqPin) &&
        !(rd32(gSc.irqPin.va, 8) & 1u) &&
        armcpu_spi_share(240, phyInterrupt, nullptr) == kIOReturnSuccess) {
        wr32(gSc.irqPin.va, 0, (rd32(gSc.irqPin.va, 0) & ~0x3ffu) | 3u);
        gSc.irqAttached = true;
        phyInterruptEnable(false);
    }
    gSc.ready = true;
    gSc.stage = 4;
    // Boot GiveBack: disable inherited CPs independently before changing any limit.
    for (unsigned i = 0; i < 2; ++i) {
        if (!gSc.present[i]) continue;
        if ((gSc.reg07[i] | gSc.reg2b[i]) & 0x80) gSc.giveBack = true;
        const bool off = verifiedMask(i, 0x07u, i ? 0x05u : 0x04u, 0x80u);
        if (!verifiedMask(i, 0x2bu, 0x00u, 0x80u) || !off) gSc.stopFailed = true;
    }
    if (!gSc.stopFailed && !applyPdqcLocked()) gSc.stopFailed = true;
    if (gSc.stopFailed) gSc.ready = false;
}


bool portClear()
{
    uint32_t status = 0, generation = 0;
    return &qcom_ucsi_connection && qcom_ucsi_connection(&generation,&status) &&
        padWallSink(status) && generation == gSc.generation &&
        &opd2404_usb_device_enumerated && !opd2404_usb_device_enumerated() &&
        &opd2404_dp_is_active && !opd2404_dp_is_active() &&
        &qcom_ucsi_power_source && !qcom_ucsi_power_source();
}

bool scUpdateBits(unsigned i, uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t tmp = 0;
    return scReadReg(i, reg, tmp) &&
           scWriteReg(i, reg, uint8_t((tmp & ~mask) | (val & mask)));
}

bool verifiedMask(unsigned i, uint8_t reg, uint8_t val, uint8_t mask)
{
    uint8_t rd = 0;
    return scWriteReg(i, reg, val) && scReadReg(i, reg, rd) &&
           ((rd & mask) == (val & mask));
}

bool sampleLeg(unsigned i, PadPumpAdc &adc, bool *legEnabledOut = nullptr)
{
    const bool legOn = i ? gSc.slavePumps : gSc.pumps;
    // Ignore REG_0E live levels and check REG_0F only while this leg is enabled.
    if (legOn) {
        uint8_t r0f = 0;
        if (!scReadReg(i, 0x0fu, r0f)) return false;
        gSc.lastR0f[i] = r0f;
        if (r0f & 0xf8u) return false;
    }
    uint8_t ctrl, wd;
    if (!scReadReg(i, 0x07u, ctrl)) return false;
    const bool chgEn = (ctrl & 0x80u) != 0;
    if (!legOn) {
        if (chgEn) return false;
    } else if (legEnabledOut) {
        *legEnabledOut = chgEn;
    } else if (!chgEn) {
        return false;
    }
    if (!scReadReg(i, 0x09u, wd) || (legOn && !(wd & 0x07u))) return false;
    auto readPair = [&](uint8_t reg, uint8_t highMask, uint16_t &value) {
        // A continuous conversion can roll the high byte during a two-byte read.
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            uint16_t pair;
            uint8_t check;
            if (!scReadWord(i, reg, pair) || !scReadReg(i, reg, check)) return false;
            if ((check & highMask) == (uint8_t(pair) & highMask)) {
                value = uint16_t(((uint8_t(pair) & highMask) << 8) | uint8_t(pair >> 8));
                return true;
            }
        }
        return false;
    };
    uint16_t bus, current, cell, die, vsysRaw;
    if (!readPair(0x13u, 0x0fu, current) || !readPair(0x15u, 0x0fu, bus) ||
        !readPair(0x1bu, 0x0fu, cell)) return false;
    if (!readPair(0x1fu, 0x01u, die) || die > 511) die = 0;
    adc = padScAdc(bus, current, cell, die);
    if (readPair(0x19u, 0x0fu, vsysRaw)) adc.vsys = (vsysRaw * 125u + 99u) / 100u;
    return true;
}

// 调压帧专用极速采样：仅读主片 VBUS 与 VBAT（< 0.25 ms），确保不超时错过 VOOCPHY 硬件回传窗口。
bool sampleMasterFast(PadPumpAdc &master, PadPumpAdc &slave)
{
    auto readFastPair = [&](uint8_t reg, uint16_t &value) {
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            uint16_t pair = 0;
            uint8_t check = 0;
            if (!scReadWord(0, reg, pair) || !scReadReg(0, reg, check)) return false;
            if ((check & 0x0fu) == (uint8_t(pair) & 0x0fu)) {
                value = uint16_t(((uint8_t(pair) & 0x0fu) << 8) | uint8_t(pair >> 8));
                return true;
            }
        }
        return false;
    };
    uint16_t bus = 0, cell = 0;
    if (!readFastPair(0x15u, bus) || !readFastPair(0x1bu, cell)) return false;
    master.vbus = bus * 375u / 100u;
    master.vbat = (cell * 125u + 99u) / 100u;
    slave.vbus = master.vbus;
    return true;
}

void resetSlaveAndUcp()
{
    gSc.slavePumps = false;
    gSc.slaveSettleUntil = 0;
    gSc.ucpArmed[0] = gSc.ucpArmed[1] = false;
    gSc.slaveLowStreak = 0;
    gSc.slaveRestarts = 0;
}

void giveBackLocked()
{
    // Never let an I2C failure on one leg skip the other leg. Stop feeding
    // both watchdogs first, even when PHY or port restoration fails.
    phyInterruptEnable(false);
    gSc.session = false;
    gSc.giveBack = true;
    gSc.activePowerMw = 0;
    if (gSc.fault == PadVoocOk) gSc.fault = PadVoocPort;
    ++gSc.cutoffs;
    padVoocAbort(&gSc.phy);
    bool off = true;
    for (unsigned i = 0; i < 2; ++i) {
        if (!gSc.present[i]) continue;
        if (!verifiedMask(i, 0x07u, i ? 0x01u : 0x00u, 0x80u)) off = false;
    }
    gSc.pumps = false;
    resetSlaveAndUcp();
    if (gSc.present[0]) {
        (void)scWriteReg(0, 0x30u, 0x7fu);
        (void)scWriteWord(0x2c, gSc.phy.reply);
        if (!verifiedMask(0, 0x2bu, 0x00u, 0x80u)) off = false;
        (void)scWriteWord(0x31u, 0u);
        (void)scWriteReg(0, 0x21u, 0xc0u);
    }
    if (gSc.routeRequested && !opd2404_wcd_route_dpdm(false)) off = false;
    else gSc.routeRequested = false;
    if (off) off = applyPdqcLocked();
    gSc.stopFailed = !off;
    if (!off) gSc.fault = PadVoocStop;
    if (gSc.latency) opd2404_cpuidle_latency_release();
    gSc.latency = false;
    if (gSc.assertion) {
        if (auto *root = IOService::getPMRootDomain()) root->releasePMAssertion(gSc.assertion);
        gSc.assertion = 0;
    }
}

bool beginLocked()
{
    uint32_t status = 0;
    gSc.lastR0f[0] = gSc.lastR0f[1] = 0;
    gSc.lastErrRx = gSc.lastErrFlags = 0;
    gSc.slaveSettleUntil = 0;
    gSc.fault = PadVoocArm;
    gSc.armStep = 1;
    if (!&qcom_ucsi_connection || !qcom_ucsi_connection(&gSc.generation,&status) ||
        !padWallSink(status) || !portClear() || !gSc.workerStarted || !gSc.ready ||
        !gSc.present[0] || !gSc.present[1] || gSc.stopFailed) return false;
    gSc.armStep = 2;
    auto *root = IOService::getPMRootDomain();
    if (!root) return false;
    gSc.assertion = root->createPMAssertion(kIOPMDriverAssertionCPUBit,
        kIOPMDriverAssertionLevelOn, root, "SC8547A CP");
    if (!gSc.assertion) return false;
    opd2404_cpuidle_latency_hold(44);
    gSc.latency = true;
    gSc.phy = {};
    gSc.phy.challenge = uint16_t(mach_absolute_time() & 0x7f7fu);
    if (!gSc.phy.challenge) gSc.phy.challenge = 1;
    gSc.derateUntil = 0;
    gSc.pollPhy = true;
    gSc.pumps = false;
    gSc.restarts = 0;
    gSc.switchingGrace = false;
    resetSlaveAndUcp();
    gSc.armStep = 3;
    // REG_08 keeps its low five bits. REG_0D includes live, read-only comparator bits.
    // 对齐 SC8547A 硬件初始化：禁用未接分流电阻的 IBAT_OCP (0x01=0xbf) 并补齐 0x10/0x3a/0x3b。
    for (unsigned i = 0; i < 2; ++i) {
        if (!verifiedMask(i, 0x07u, i ? 0x01u : 0x00u, 0x80u) ||
            !scWriteReg(i, 0x11u, 0x00u) ||
            !scWriteReg(i, 0x00u, kScVbatOvp) || !scWriteReg(i, 0x01u, 0xbfu) ||
            !scWriteReg(i, 0x02u, 0x01u) || !scWriteReg(i, 0x04u, 0x50u) ||
            !scWriteReg(i, 0x05u, uint8_t(0x80u | kScIbusOcp)) ||
            !scUpdateBits(i, 0x08u, 0xe0u, 0x00u) || !scWriteReg(i, 0x0du, 0x70u) ||
            !scWriteReg(i, 0x09u, kScWatchdog) || !scWriteReg(i, 0x10u, 0x02u) ||
            !scWriteReg(i, 0x12u, 0x00u) || !scWriteReg(i, 0x3au, 0x60u) ||
            !scWriteReg(i, 0x3bu, 0x04u) ||
            (i && !scWriteReg(1, 0x3cu, 0x40u)) || !scWriteReg(i, 0x11u, 0x80u)) return false;
    }
    gSc.armStep = 4;
    IOSleep(25);
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t latched = 0;
        if (!scReadReg(i, 0x0fu, latched)) return false;
    }
    gSc.armStep = 5;
    if (!sampleLeg(0, gSc.input.leg[0])) return false;
    gSc.armStep = 6;
    if (!sampleLeg(1, gSc.input.leg[1])) return false;
    gSc.armStep = 7;
    // Allow residual charge from 9 V QC to drain before taking ownership of DP/DM.
    for (unsigned n = 0; n < 6 && (gSc.input.leg[0].vbus > 5500 || gSc.input.leg[1].vbus > 5500); ++n) {
        IOSleep(25);
        if (!sampleLeg(0, gSc.input.leg[0]) || !sampleLeg(1, gSc.input.leg[1])) return false;
    }
    if (gSc.input.leg[0].vbus > 5600 || gSc.input.leg[1].vbus > 5600) {
        gSc.fault = PadVoocProtection;
        return false;
    }
    gSc.armStep = 8;
    if (!padVoocCeiling(&gSc.input) || !portClear()) return false;
    gSc.armStep = 9;
    gSc.routeRequested = true;
    if (!opd2404_wcd_route_dpdm(true) || !portClear()) return false;
    gSc.armStep = 10;
    uint16_t stale;
    if (!verifiedMask(0, 0x2bu, 0x00u, 0x80u) || !scWriteWord(0x31,0) ||
        !scUpdateBits(0, 0x3au, 0x40u, 0x40u) || !scWriteReg(0,0x21,0x21) ||
        !scWriteReg(0,0x22,0) || !scWriteReg(0,0x33,0xd1) ||
        !scWriteWord(0x2c,0) || !scWriteReg(0,0x30,0x05) ||
        !scReadWord(0,0x2e,stale)) return false;
    if (gSc.retried) {
        gSc.retried = false;
        IOSleep(120);
        if (!portClear() || !scReadWord(0, 0x2eu, stale)) return false;
    }
    gSc.armStep = 11;
    phyInterruptEnable(true);
    if (!scWriteReg(0, 0x2bu, 0x81u)) return false;
    gSc.armStep = 12;
    gSc.session = true;
    gSc.fault = PadVoocOk;
    gSc.reg04[0] = gSc.reg04[1] = 0x50u;
    gSc.reg2b[0] = 0x81u;
    clock_interval_to_deadline(kScIdentifyMs,kMillisecondScale,&gSc.identifyUntil);
    gSc.rxUntil = gSc.identifyUntil;
    clock_interval_to_deadline(20,kMillisecondScale,&gSc.adcAt);
    clock_interval_to_deadline(200,kMillisecondScale,&gSc.feedAt);
    return true;
}

bool serviceLocked()
{
    const uint64_t now = mach_absolute_time();
    auto stop = [](PadVoocFault reason) { gSc.fault = reason; return false; };
    if (!portClear() || !opd2404_wcd_pump_owned() || !gSc.input.wall) return stop(PadVoocPort);
    if (now >= gSc.rxUntil || (!gSc.pumps && now >= gSc.identifyUntil)) return stop(PadVoocTimeout);
    if (now >= gSc.gaugeUntil) return stop(PadVoocGauge);
    if (!&opd2404_charge_limit_pct ||
        gSc.input.soc >= __atomic_load_n(&opd2404_charge_limit_pct,__ATOMIC_ACQUIRE)) return stop(PadVoocLimit);
    uint16_t frame = 0;
    uint8_t flags = 0;
    if (gSc.pollPhy) {
        if (!scReadWord(0, 0x2eu, frame)) return stop(PadVoocIo);
        flags = uint8_t(frame >> 8);
    }
    const bool adjustFrame = (flags & 2u) && gSc.phy.allowed && !gSc.pumps;
    if (adjustFrame) {
        if (!sampleMasterFast(gSc.input.leg[0], gSc.input.leg[1]) || !padVoocCeiling(&gSc.input))
            return stop(PadVoocProtection);
    } else if (now >= gSc.adcAt) {
        bool masterEn = false, slaveEn = false;
        if (!sampleLeg(0,gSc.input.leg[0],&masterEn) || !sampleLeg(1,gSc.input.leg[1],&slaveEn))
            return stop(PadVoocProtection);
        // 授权升压后未开泵斜坡期，主从顺序采样时差可能大于 500 mV，重采主片并对齐斜坡采样。
        if (gSc.phy.allowed && !gSc.pumps &&
            gSc.input.leg[0].vbus >= 4000u && gSc.input.leg[0].vbus <= 10500u &&
            gSc.input.leg[1].vbus >= 4000u && gSc.input.leg[1].vbus <= 10500u &&
            (gSc.input.leg[0].vbus > gSc.input.leg[1].vbus + 500u ||
             gSc.input.leg[1].vbus > gSc.input.leg[0].vbus + 500u)) {
            if (!sampleLeg(0, gSc.input.leg[0], &masterEn)) return stop(PadVoocProtection);
            gSc.input.leg[1].vbus = gSc.input.leg[0].vbus;
        }
        const auto &a = gSc.input;
        uint8_t cap = padVoocCeiling(&a);
        if (!cap) return stop(PadVoocProtection);
        const uint8_t modelCap = padVoocAdapterCap(gSc.phy.model);
        if (modelCap && cap > modelCap) cap = modelCap;
        // A lower thermal code must reach the adapter promptly, even when
        // it continues sending voltage queries but stops requesting current.
        // 降额还需核对两路实测总电流，并预留恒流环路稳流容差与软降流窗口。
        if (gSc.phy.code > cap || (gSc.pumps && a.leg[0].ibus + a.leg[1].ibus > cap * 100u + kScCurrentMarginMa)) {
            if (!gSc.derateUntil) clock_interval_to_deadline(450,kMillisecondScale,&gSc.derateUntil);
            if (now >= gSc.derateUntil) return stop(PadVoocProtection);
        } else gSc.derateUntil = 0;
        if (!gSc.phy.allowed && (a.leg[0].vbus > 5500 || a.leg[1].vbus > 5500))
            return stop(PadVoocProtection);
        const bool slaveWasOn = gSc.slavePumps;
        if (gSc.pumps) {
            const auto &master = a.leg[0];
            const auto &slave = a.leg[1];
            // CHG_EN 自清零时在健康压差窗口内尝试自愈恢复，避免瞬态掉电误杀整场直充。
            if (!masterEn) {
                const int margin = int(master.vbus) - 2 * int(master.vbat);
                uint8_t stale0 = 0;
                if (margin < 60 || margin > 700 || gSc.restarts >= 3 ||
                    !scWriteReg(0, 0x05u, uint8_t(0x80u | kScIbusOcp)) ||
                    !scUpdateBits(0, 0x08u, 0xe0u, 0x00u) ||
                    !scWriteReg(0, 0x09u, kScWatchdog) || !scWriteReg(0, 0x11u, 0x80u) ||
                    !scReadReg(0, 0x0fu, stale0) || !scWriteReg(0, 0x07u, 0x80u))
                    return stop(PadVoocProtection);
                gSc.ucpArmed[0] = false;
                gSc.switchingGrace = true;
                ++gSc.restarts;
            }
            if (gSc.slavePumps && !slaveEn) {
                const uint32_t sRef = (slave.vbat >= 500u) ? slave.vbat : master.vbat;
                const int sMargin = int(slave.vbus) - 2 * int(sRef);
                uint8_t stale1 = 0;
                if (sMargin < 50 || sMargin > 700 || gSc.slaveRestarts >= 2 ||
                    !scWriteReg(1, 0x05u, uint8_t(0x80u | kScIbusOcp)) ||
                    !scUpdateBits(1, 0x08u, 0xe0u, 0x00u) ||
                    !scWriteReg(1, 0x09u, kScWatchdog) || !scWriteReg(1, 0x11u, 0x80u) ||
                    !scReadReg(1, 0x0fu, stale1) || !scWriteReg(1, 0x07u, 0x81u))
                    return stop(PadVoocProtection);
                gSc.ucpArmed[1] = false;
                ++gSc.slaveRestarts;
            }
            for (unsigned i = 0; i < (gSc.slavePumps ? 2u : 1u); ++i) {
                const auto &leg = a.leg[i];
                const uint32_t refVbat = (leg.vbat >= 500u) ? leg.vbat : master.vbat;
                if (leg.vbus + 100u < 2u * refVbat || leg.vbus > 10500u) return stop(PadVoocProtection);
                if (!gSc.ucpArmed[i] && leg.ibus > 600) {
                    if (!scUpdateBits(i, 0x05u, 0x80u, 0x00u) ||
                        !scUpdateBits(i, 0x08u, 0xe0u, 0xe0u)) return stop(PadVoocIo);
                    gSc.ucpArmed[i] = true;
                }
            }
            const uint32_t slaveRefVbat = (slave.vbat >= 500u) ? slave.vbat : master.vbat;
            if (!gSc.slavePumps && cap >= 30 && master.ibus > 1400 &&
                slave.vbus + 50u >= 2u * slaveRefVbat && slave.vbus <= 10500u) {
                uint8_t stale1 = 0;
                // 从泵并联切入瞬间临时挂起主泵硬件 UCP 40 ms，吸收分流阶跃防甩负荷跳闸。
                if (!scWriteReg(0, 0x05u, uint8_t(0x80u | kScIbusOcp)) ||
                    !scWriteReg(1, 0x05u, uint8_t(0x80u | kScIbusOcp)) ||
                    !scUpdateBits(1, 0x08u, 0xe0u, 0x00u) ||
                    !scWriteReg(1, 0x09u, kScWatchdog) || !scWriteReg(1, 0x11u, 0x80u) ||
                    !scReadReg(1, 0x0fu, stale1) ||
                    !scWriteReg(1, 0x07u, 0x81u)) return stop(PadVoocIo);
                gSc.ucpArmed[0] = false;
                gSc.slavePumps = true;
                gSc.reg07[1] = 0x81u;
                gSc.ucpArmed[1] = false;
                gSc.slaveLowStreak = 0;
                gSc.slaveRestarts = 0;
                clock_interval_to_deadline(250, kMillisecondScale, &gSc.slaveSettleUntil);
            } else if (gSc.slavePumps) {
                if (master.ibus + slave.ibus >= 1100) gSc.slaveLowStreak = 0;
                else if (++gSc.slaveLowStreak >= 4) {
                    if (!verifiedMask(1, 0x07u, 0x01u, 0x80u)) return stop(PadVoocIo);
                    gSc.slavePumps = false;
                    gSc.reg07[1] = 0x01u;
                    gSc.slaveSettleUntil = 0;
                    gSc.ucpArmed[1] = false;
                    gSc.slaveLowStreak = 0;
                    gSc.slaveRestarts = 0;
                }
            }
            gSc.activePowerMw = padPumpPowerMw(a.leg);
            if (gSc.activeSessionPeakMw < gSc.activePowerMw) gSc.activeSessionPeakMw = gSc.activePowerMw;
            gSc.peakPowerMw = gSc.activeSessionPeakMw;
        }
        clock_interval_to_deadline((gSc.pumps && gSc.phy.code && !gSc.slavePumps) ? 15 : 40,kMillisecondScale,&gSc.adcAt);
        if (now >= gSc.feedAt) {
            if (gSc.pumps) {
                uint8_t converter;
                if (!scReadReg(0,0x06,converter)) return stop(PadVoocIo);
                if (!(converter & 4u)) {
                    if (!gSc.phy.code && gSc.switchingGrace) gSc.switchingGrace = false;
                    else return stop(PadVoocProtection);
                } else {
                    gSc.switchingGrace = false;
                }
                // Never judge a newly enabled slave from its pre-enable sample.
                if (slaveWasOn && gSc.slavePumps) {
                    if (!scReadReg(1, 0x06u, converter)) return stop(PadVoocIo);
                    const uint32_t m = a.leg[0].ibus, s = a.leg[1].ibus;
                    if ((converter & 4u) && m <= s + 1000 && s <= m + 1000)
                        gSc.slaveSettleUntil = 0;
                    else if (now >= gSc.slaveSettleUntil) return stop(PadVoocProtection);
                }
            }
            if (!scWriteReg(0, 0x09u, kScWatchdog) ||
                !scWriteReg(1, 0x09u, kScWatchdog)) return stop(PadVoocIo);
            clock_interval_to_deadline(200,kMillisecondScale,&gSc.feedAt);
        }
    }
    if (gSc.derateUntil && now >= gSc.derateUntil && gSc.phy.code > padVoocCeiling(&gSc.input))
        return stop(PadVoocProtection);
    if (!(flags & 2)) return true;
    const bool wasAllowed = gSc.phy.allowed;
    const uint8_t prevCode = gSc.phy.code;
    gSc.phy.buckReady = gSc.input.buckReady;
    if (!padVoocStep(&gSc.phy,&gSc.input,uint8_t(frame),flags)) {
        gSc.lastErrRx = uint8_t(frame);
        gSc.lastErrFlags = flags;
        return stop(PadVoocFrame);
    }
    if (!portClear() || !opd2404_wcd_pump_owned()) return stop(PadVoocPort);
    if (!scWriteWord(0x2c,gSc.phy.reply) || (gSc.phy.predata && !scWriteWord(0x31,gSc.phy.predata)))
        return stop(PadVoocIo);
    if (!wasAllowed && gSc.phy.allowed && !scWriteReg(0, 0x3au, 0x60u))
        return stop(PadVoocIo);
    if (gSc.phy.phase == PadVoocRun && !gSc.pumps) {
        const auto &master = gSc.input.leg[0];
        if (master.vbus < 2*master.vbat + 50 || master.vbus > 2*master.vbat + 400)
            return stop(PadVoocProtection);
        uint8_t stale0 = 0;
        if (!gSc.input.buckReady ||
            !scWriteReg(0, 0x05u, uint8_t(0x80u | kScIbusOcp)) ||
            !scUpdateBits(0, 0x08u, 0xe0u, 0x00u) ||
            !scWriteReg(0, 0x09u, kScWatchdog) || !scWriteReg(0, 0x11u, 0x80u) ||
            !scReadReg(0, 0x0fu, stale0) ||
            !scWriteReg(0, 0x07u, 0x80u)) return stop(PadVoocIo);
        gSc.pumps = true;
        gSc.restarts = 0;
        gSc.switchingGrace = true;
        gSc.reg07[0] = 0x80u;
        resetSlaveAndUcp();
        clock_interval_to_deadline(40,kMillisecondScale,&gSc.adcAt);
        clock_interval_to_deadline(200,kMillisecondScale,&gSc.feedAt);
    }
    if (!prevCode && gSc.phy.code && gSc.pumps && !gSc.slavePumps)
        clock_interval_to_deadline(15,kMillisecondScale,&gSc.adcAt);
    ++gSc.frames;
    if (padVoocIdentified(&gSc.phy) && !gSc.phy.allowed && gSc.identifyUntil > now) {
        gSc.rxUntil = gSc.identifyUntil;
    } else {
        clock_interval_to_deadline(kScFrameTimeoutMs, kMillisecondScale, &gSc.rxUntil);
    }
    return true;
}

void phyWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "opd2404-voocphy");
    uint32_t lastIrq = __atomic_load_n(&gSc.irqCount, __ATOMIC_ACQUIRE);
    uint64_t nextPhyCheck = 0;
    for (;;) {
        IOLockLock(gSc.lock);
        while (!gSc.session) {
            nextPhyCheck = 0;
            IOLockSleep(gSc.lock, &gSc.session, THREAD_UNINT);
            lastIrq = __atomic_load_n(&gSc.irqCount, __ATOMIC_ACQUIRE);
        }
        const uint64_t now = mach_absolute_time();
        const uint32_t curIrq = __atomic_load_n(&gSc.irqCount, __ATOMIC_ACQUIRE);
        const bool intLow = gSc.irqAttached && !(rd32(gSc.irqPin.va, 4) & 1u);
        gSc.pollPhy = !gSc.irqAttached || (curIrq != lastIrq) || intLow ||
                      !nextPhyCheck || (now >= nextPhyCheck);
        if (gSc.pollPhy) {
            lastIrq = curIrq;
            clock_interval_to_deadline(60, kMillisecondScale, &nextPhyCheck);
        }
        if (!serviceLocked()) giveBackLocked();
        if (gSc.session) {
            const uint32_t afterIrq = __atomic_load_n(&gSc.irqCount, __ATOMIC_ACQUIRE);
            const bool stillLow = gSc.irqAttached && !(rd32(gSc.irqPin.va, 4) & 1u);
            if (afterIrq == lastIrq && !stillLow) {
                uint64_t deadline = gSc.adcAt;
                auto earlier = [&](uint64_t t) { if (t && (!deadline || t < deadline)) deadline = t; };
                earlier(gSc.feedAt);
                earlier(gSc.rxUntil);
                earlier(gSc.gaugeUntil);
                earlier(gSc.derateUntil);
                if (gSc.irqAttached) earlier(nextPhyCheck);
                else clock_interval_to_deadline(2, kMillisecondScale, &deadline);
                IOLockSleepDeadline(gSc.lock, &gSc.session, deadline, THREAD_UNINT);
            }
        }
        IOLockUnlock(gSc.lock);
    }
}
} // namespace

extern "C" bool opd2404_sc8547_init(void)
{
    if (!gSc.lock) {
        IOLock *l = IOLockAlloc();
        if (!l) return false;
        IOLock *expected = nullptr;
        if (!__atomic_compare_exchange_n(&gSc.lock, &expected, l, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            IOLockFree(l);
        }
    }
    IOLockLock(gSc.lock);
    initLocked();
    const bool ok = gSc.ready;
    if (ok && !gSc.workerStarted && gSc.present[0] && gSc.present[1]) {
        thread_t worker = THREAD_NULL;
        if (kernel_thread_start(phyWorker, nullptr, &worker) == KERN_SUCCESS) {
            gSc.workerStarted = true;
            thread_deallocate(worker);
        }
    }
    IOLockUnlock(gSc.lock);
    return ok;
}

extern "C" bool opd2404_sc8547_set_pdqc_config(void)
{
    if (!gSc.lock && !opd2404_sc8547_init()) return false;
    IOLockLock(gSc.lock);
    if (!gSc.initialized) initLocked();
    const bool ok = gSc.ready && !gSc.session && !gSc.pps.active && !gSc.stopFailed && applyPdqcLocked();
    IOLockUnlock(gSc.lock);
    return ok;
}

extern "C" bool opd2404_sc8547_eval_policy(int socPct, int tempDeciC, uint8_t protocol,
                                           uint32_t vbusMv, uint32_t ibusMa)
{
    const int limitPct = (&opd2404_charge_limit_pct != nullptr)
        ? __atomic_load_n(&opd2404_charge_limit_pct, __ATOMIC_ACQUIRE)
        : OPD2404_CHARGE_LIMIT_DEFAULT_PCT;
    IOLock *l = __atomic_load_n(&gSc.lock, __ATOMIC_ACQUIRE);
    if (l) IOLockLock(l);
    const bool dualCpReady = gSc.ready && gSc.present[0] && gSc.present[1];
    gSc.lastSocPct = socPct;
    gSc.lastTempDeciC = tempDeciC;
    const bool ppsRunning = (protocol == PAD_CHARGE_PROTO_PPS_CP);
    const bool cpRunning = gSc.pumps || ppsRunning;
    gSc.activeProtocol = gSc.pumps ? uint8_t(PAD_CHARGE_PROTO_SVOOC_CP) : protocol;
    gSc.lastPolicy = opd2404_charge_policy_evaluate(
        &gSc.limitState, socPct, limitPct, tempDeciC, gSc.activeProtocol, vbusMv, dualCpReady);
    const uint32_t curPowerMw = static_cast<uint32_t>((static_cast<uint64_t>(vbusMv) * ibusMa) / 1000ULL);
    if (!cpRunning) gSc.activePowerMw = curPowerMw;
    if (!cpRunning && curPowerMw > gSc.activeSessionPeakMw) {
        gSc.activeSessionPeakMw = curPowerMw;
    }
    gSc.peakPowerMw = gSc.activeSessionPeakMw;
    const bool allowCharging = gSc.lastPolicy.allow_charging;
    if (l) IOLockUnlock(l);
    return allowCharging;
}

extern "C" void opd2404_sc8547_on_unplug(int socPct, int tempDeciC)
{
    IOLock *l = __atomic_load_n(&gSc.lock, __ATOMIC_ACQUIRE);
    if (l) IOLockLock(l);
    if (gSc.activeProtocol != PAD_CHARGE_PROTO_NONE || gSc.activeSessionPeakMw > 0u) {
        gSc.lastSessionProtocol = gSc.activeProtocol;
        gSc.lastSessionPeakMw = gSc.activeSessionPeakMw;
    }
    gSc.activeProtocol = PAD_CHARGE_PROTO_NONE;
    gSc.activePowerMw = 0u;
    gSc.activeSessionPeakMw = 0u;
    gSc.peakPowerMw = 0u;
    gSc.lastSocPct = socPct;
    gSc.lastTempDeciC = tempDeciC;
    gSc.lastPolicy.allow_charging = false;
    gSc.lastPolicy.allow_charge_pump = false;
    gSc.lastPolicy.max_current_ma = 0u;
    gSc.lastPolicy.max_power_mw = 0u;
    if (l) IOLockUnlock(l);
}

extern "C" unsigned opd2404_sc8547_policy_report(char *out, size_t room)
{
    if (!out || !room) return 0;
    const int limitPct = (&opd2404_charge_limit_pct != nullptr)
        ? __atomic_load_n(&opd2404_charge_limit_pct, __ATOMIC_ACQUIRE)
        : OPD2404_CHARGE_LIMIT_DEFAULT_PCT;
    IOLock *l = __atomic_load_n(&gSc.lock, __ATOMIC_ACQUIRE);
    if (l) IOLockLock(l);
    const int n = snprintf(out, room,
        "charge_policy: limit=%d%% suspended=%u allow_chg=%u allow_cp=%u tier=%u "
        "proto=%s max_ma=%u max_mw=%u cur_mw=%u peak_mw=%u last_proto=%s last_peak_mw=%u soc=%d temp_dc=%d\n",
        opd2404_charge_limit_clamp(limitPct),
        gSc.lastPolicy.suspended_by_limit ? 1u : 0u,
        gSc.lastPolicy.allow_charging ? 1u : 0u,
        gSc.lastPolicy.allow_charge_pump ? 1u : 0u,
        static_cast<unsigned>(gSc.lastPolicy.thermal_tier),
        opd2404_charge_protocol_name(gSc.activeProtocol),
        gSc.lastPolicy.max_current_ma,
        gSc.lastPolicy.max_power_mw,
        gSc.activePowerMw,
        gSc.peakPowerMw,
        opd2404_charge_protocol_name(gSc.lastSessionProtocol),
        gSc.lastSessionPeakMw,
        gSc.lastSocPct,
        gSc.lastTempDeciC);
    if (l) IOLockUnlock(l);
    return n > 0 && static_cast<size_t>(n) < room ? static_cast<unsigned>(n) : 0;
}

extern "C" unsigned opd2404_sc8547_report(char *out, size_t room)
{
    if (!out || !room) return 0;
    if (!gSc.lock) {
        const int n = snprintf(out, room, "sc8547=uninit");
        return n > 0 && static_cast<size_t>(n) < room ? static_cast<unsigned>(n) : 0;
    }
    IOLockLock(gSc.lock);
    const int n = snprintf(out, room,
        "sc8547: st=%d m=%u(id=0x%02x,r04=0x%02x,r07=0x%02x,r2b=0x%02x) "
        "s=%u(id=0x%02x,r04=0x%02x,r07=0x%02x,r2b=0x%02x) pdqc=%u fail=%u "
        "phy=%u code=%u pumps=%u frames=%u cutoffs=%u off_err=%u reason=%u model=%#x irq=%u/%u"
        " arm=%u slv=%u vb=%u/%u vc=%u/%u ib=%u/%u f=0x%02x/0x%02x c2=%u c3=%u rst=%u er=0x%02x/0x%02x"
        " pps_sc(act=%u,m=%u,s=%u,step=%u,rst=%u/%u,r06=0x%02x/0x%02x,r0f=0x%02x/0x%02x,vs=%u/%u,pk=%u,rsn=%u)",
        gSc.stage,
        gSc.present[0] ? 1u : 0u, gSc.devId[0], gSc.reg04[0], gSc.reg07[0], gSc.reg2b[0],
        gSc.present[1] ? 1u : 0u, gSc.devId[1], gSc.reg04[1], gSc.reg07[1], gSc.reg2b[1],
        gSc.pdqcCalls, gSc.i2cFail, unsigned(gSc.phy.phase), unsigned(gSc.phy.code),
        (gSc.pumps || (gSc.pps.active && gSc.pps.masterOn)) ? 1u : 0u, gSc.frames, gSc.cutoffs, gSc.stopFailed ? 1u : 0u,
        unsigned(gSc.fault), unsigned(gSc.phy.model), unsigned(gSc.irqAttached),
        __atomic_load_n(&gSc.irqCount, __ATOMIC_RELAXED),
        gSc.armStep, (gSc.slavePumps || (gSc.pps.active && gSc.pps.slaveOn)) ? 1u : 0u,
        gSc.pps.active ? gSc.pps.leg[0].vbus : gSc.input.leg[0].vbus,
        gSc.pps.active ? gSc.pps.leg[1].vbus : gSc.input.leg[1].vbus,
        gSc.pps.active ? gSc.pps.leg[0].vbat : gSc.input.leg[0].vbat,
        gSc.pps.active ? gSc.pps.leg[1].vbat : gSc.input.leg[1].vbat,
        gSc.pps.active ? gSc.pps.leg[0].ibus : gSc.input.leg[0].ibus,
        gSc.pps.active ? gSc.pps.leg[1].ibus : gSc.input.leg[1].ibus,
        gSc.lastR0f[0], gSc.lastR0f[1],
        unsigned(gSc.phy.askVbusCount), unsigned(gSc.phy.askCurrentCount),
        unsigned(gSc.restarts), unsigned(gSc.lastErrRx), unsigned(gSc.lastErrFlags),
        gSc.pps.active ? 1u : 0u, gSc.pps.masterOn ? 1u : 0u, gSc.pps.slaveOn ? 1u : 0u,
        unsigned(gSc.pps.armStep), unsigned(gSc.pps.restarts), unsigned(gSc.pps.slaveRestarts),
        gSc.pps.lastR06[0], gSc.pps.lastR06[1], gSc.pps.lastR0f[0], gSc.pps.lastR0f[1],
        gSc.pps.leg[0].vsys, gSc.pps.leg[1].vsys, gSc.pps.maxPowerMw, unsigned(gSc.pps.lastReason));
    IOLockUnlock(gSc.lock);
    return n > 0 && static_cast<size_t>(n) < room ? static_cast<unsigned>(n) : 0;
}

// Serialized with the PHY worker. The GLINK owner alone issues and verifies
// USB ICL commands. No calls into GLINK from the pump lock.
extern "C" bool opd2404_svooc_update(const PadSvoocInputs *in, PadChargerState *out)
{
    if (!gSc.lock) return false;
    IOLockLock(gSc.lock);
    if (!in || !in->wall || !in->fresh || !in->limitOk) {
        if (gSc.session || gSc.stopFailed) {
            if (gSc.fault == PadVoocOk && in)
                gSc.fault = !in->wall ? PadVoocPort : !in->fresh ? PadVoocGauge : PadVoocLimit;
            giveBackLocked();
        }
    } else if (!gSc.giveBack) {
        PadPumpAdc cached[2] = {gSc.input.leg[0],gSc.input.leg[1]};
        gSc.input = *in;
        gSc.input.leg[0] = cached[0];
        gSc.input.leg[1] = cached[1];
        clock_interval_to_deadline(6000,kMillisecondScale,&gSc.gaugeUntil);
        if (!gSc.session && !beginLocked()) giveBackLocked();
        IOLockWakeup(gSc.lock,&gSc.session,false);
    }
    if (out) {
        out->voocIdentified = gSc.session &&
            (padVoocIdentified(&gSc.phy) || padVoocAdapterVerified(&gSc.phy));
        out->voocFault = gSc.fault;
        out->voocPhase = gSc.phy.phase;
        out->voocCode = gSc.phy.code;
        out->voocModel = gSc.phy.model;
    }
    if (out && gSc.pumps && gSc.session) {
        const auto &a = gSc.input.leg;
        out->mode = PadModeSupervooc;
        out->pumpVbusMv = (a[0].vbus + a[1].vbus)/2;
        out->pumpIbusMa = a[0].ibus + a[1].ibus;
        out->pumpPowerMw = padPumpPowerMw(a);
        const uint8_t watts = padVoocAdapterWatts(gSc.phy.model);
        out->adapterRatedWatts = watts ? watts : 67;
    }
    bool active = gSc.session;
    IOLockUnlock(gSc.lock);
    return active;
}

extern "C" bool opd2404_svooc_retry()
{
    if (!gSc.lock) return false;
    IOLockLock(gSc.lock);
    const bool ok = gSc.giveBack && !gSc.session && !gSc.stopFailed &&
                    (gSc.fault == PadVoocTimeout || gSc.fault == PadVoocArm || gSc.fault == PadVoocFrame);
    if (ok) {
        gSc.giveBack = false;
        gSc.retried = true;
    }
    IOLockUnlock(gSc.lock);
    return ok;
}

extern "C" bool opd2404_svooc_available()
{
    if (!gSc.lock) return false;
    IOLockLock(gSc.lock);
    const bool ok = gSc.ready && gSc.workerStarted && !gSc.stopFailed &&
                    !gSc.session && !gSc.pps.active && !gSc.giveBack &&
                    gSc.present[0] && gSc.present[1];
    IOLockUnlock(gSc.lock);
    return ok;
}

extern "C" bool opd2404_svooc_stopped(bool detached)
{
    if (!gSc.lock) return true;
    IOLockLock(gSc.lock);
    const bool ok = !gSc.session && !gSc.stopFailed;
    if (detached && ok) {
        gSc.giveBack = false;
        gSc.retried = false;
    }
    IOLockUnlock(gSc.lock);
    return ok;
}

extern "C" void opd2404_svooc_irq()
{
    // PMIC port notification. The worker also checks PHY RX_DONE every
    // 2 ms during negotiation, so a missing notification cannot strand it.
    if (!gSc.lock) return;
    IOLockLock(gSc.lock);
    if (gSc.session) IOLockWakeup(gSc.lock,&gSc.session,false);
    IOLockUnlock(gSc.lock);
}

namespace {

bool ppsPortClearLocked()
{
    uint32_t status = 0, generation = 0;
    return &qcom_ucsi_connection && qcom_ucsi_connection(&generation, &status) &&
        padPpsWallSink(status) && generation == gSc.pps.generation &&
        &opd2404_usb_device_enumerated && !opd2404_usb_device_enumerated() &&
        &opd2404_dp_is_active && !opd2404_dp_is_active() &&
        &qcom_ucsi_power_source && !qcom_ucsi_power_source();
}

bool ppsSampleLegLocked(unsigned i, PadPumpAdc &adc, bool *chgEnOut)
{
    const bool legOn = i ? gSc.pps.slaveOn : gSc.pps.masterOn;
    uint8_t r06 = 0, r07 = 0, r0f = 0;
    if (!scReadReg(i, 0x06u, r06)) return false;
    gSc.pps.lastR06[i] = r06;
    if (!legOn) {
        // Pre-start: explicitly ignore bit 0x20 (VBUS_ERRORLO_STAT); only 0x58 are fatal.
        if (r06 & 0x58u) return false;
    } else {
        if (!scReadReg(i, 0x0fu, r0f)) return false;
        gSc.pps.lastR0f[i] = r0f;
        if (r0f & 0xf8u) return false;
    }
    if (!scReadReg(i, 0x07u, r07)) return false;
    gSc.reg07[i] = r07;
    const bool chgEn = (r07 & 0x80u) != 0;
    if (!legOn) {
        if (chgEn) return false;
    } else if (chgEnOut) {
        *chgEnOut = chgEn;
    }
    uint8_t wd = 0;
    if (!scReadReg(i, 0x09u, wd) || (legOn && !(wd & 0x07u))) return false;
    auto readPair = [&](uint8_t reg, uint8_t highMask, uint16_t &value) {
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            uint16_t pair = 0;
            uint8_t check = 0;
            if (!scReadWord(i, reg, pair) || !scReadReg(i, reg, check)) return false;
            if ((check & highMask) == (uint8_t(pair) & highMask)) {
                value = uint16_t(((uint8_t(pair) & highMask) << 8) | uint8_t(pair >> 8));
                return true;
            }
        }
        return false;
    };
    uint16_t bus = 0, current = 0, cell = 0, die = 0, vsysRaw = 0;
    if (!readPair(0x13u, 0x0fu, current) || !readPair(0x15u, 0x0fu, bus) ||
        !readPair(0x1bu, 0x0fu, cell)) return false;
    if (!readPair(0x1fu, 0x01u, die) || die > 511u) die = 0;
    adc = padScAdc(bus, current, cell, die);
    if (readPair(0x19u, 0x0fu, vsysRaw)) adc.vsys = (vsysRaw * 125u + 99u) / 100u;
    return true;
}

bool ppsStopLocked(uint8_t reason)
{
    gSc.pps.lastReason = reason;
    gSc.activePowerMw = 0;
    bool off = true;
    for (unsigned i = 0; i < 2; ++i) {
        if (!gSc.present[i]) continue;
        if (!verifiedMask(i, 0x07u, i ? 0x01u : 0x00u, 0x80u)) off = false;
        if (!verifiedMask(i, 0x2bu, 0x00u, 0x80u)) off = false;
    }
    gSc.pps.masterOn = false;
    gSc.pps.slaveOn = false;
    gSc.pps.ucpArmed[0] = gSc.pps.ucpArmed[1] = false;
    gSc.pps.active = false;
    if (off) off = applyPdqcLocked();
    gSc.stopFailed = !off;
    if (gSc.pps.assertion) {
        if (auto *root = IOService::getPMRootDomain()) root->releasePMAssertion(gSc.pps.assertion);
        gSc.pps.assertion = 0;
    }
    return off;
}

} // namespace

extern "C" bool opd2404_pps_available(void)
{
    if (!gSc.lock) return false;
    IOLockLock(gSc.lock);
    const bool ok = gSc.ready && !gSc.stopFailed && !gSc.session && !gSc.pps.active &&
                    gSc.present[0] && gSc.present[1];
    IOLockUnlock(gSc.lock);
    return ok;
}

extern "C" bool opd2404_pps_stopped(void)
{
    if (!gSc.lock) return true;
    IOLockLock(gSc.lock);
    const bool ok = !gSc.pps.active && !gSc.pps.masterOn && !gSc.pps.slaveOn && !gSc.stopFailed;
    IOLockUnlock(gSc.lock);
    return ok;
}

extern "C" bool opd2404_pps_prepare(uint32_t ucsiGen, PadPumpAdc outLeg[2], uint8_t *outStep)
{
    if (!gSc.lock) return false;
    IOLockLock(gSc.lock);
    gSc.pps.armStep = 1;
    gSc.pps.generation = ucsiGen;
    gSc.pps.lastR06[0] = gSc.pps.lastR06[1] = 0;
    gSc.pps.lastR0f[0] = gSc.pps.lastR0f[1] = 0;
    gSc.pps.restarts = gSc.pps.slaveRestarts = 0;
    gSc.pps.ucpArmed[0] = gSc.pps.ucpArmed[1] = false;
    gSc.pps.masterOn = gSc.pps.slaveOn = false;
    gSc.pps.polls = 0;
    gSc.pps.maxPowerMw = 0;
    gSc.pps.maxLegMa[0] = gSc.pps.maxLegMa[1] = 0;
    gSc.pps.maxPathDropMv = 0;
    gSc.pps.lastReason = PadPpsOk;

    auto fail = [&](uint8_t stepNo) {
        gSc.pps.armStep = stepNo;
        if (outStep) *outStep = stepNo;
        (void)ppsStopLocked(PadPpsScPrep);
        IOLockUnlock(gSc.lock);
        return false;
    };

    if (!gSc.ready || gSc.stopFailed || gSc.session || gSc.pps.active ||
        !gSc.present[0] || !gSc.present[1] || !ppsPortClearLocked()) {
        return fail(1);
    }
    auto *root = IOService::getPMRootDomain();
    if (!root) return fail(2);
    gSc.pps.assertion = root->createPMAssertion(kIOPMDriverAssertionCPUBit,
        kIOPMDriverAssertionLevelOn, root, "SC8547A PPS");
    if (!gSc.pps.assertion) return fail(2);

    gSc.pps.armStep = 3;
    // Never claim WCD DP/DM during PPS; keep VOOCPHY disabled (0x2b = 0x00) on both chips.
    for (unsigned i = 0; i < 2; ++i) {
        if (!verifiedMask(i, 0x07u, i ? 0x01u : 0x00u, 0x80u) ||
            !verifiedMask(i, 0x2bu, 0x00u, 0x80u) ||
            !scWriteReg(i, 0x11u, 0x00u) ||
            !scWriteReg(i, 0x00u, kScVbatOvp) ||
            !scWriteReg(i, 0x01u, 0xbfu) ||
            !scWriteReg(i, 0x02u, 0x01u) ||
            !scWriteReg(i, 0x04u, 0x50u) ||
            !scWriteReg(i, 0x05u, uint8_t(0x80u | kScIbusOcp)) ||
            !scUpdateBits(i, 0x08u, 0xe0u, 0x00u) ||
            !scWriteReg(i, 0x0du, 0x70u) ||
            !scWriteReg(i, 0x09u, kPadPpsScWatchdog5s) ||
            !scWriteReg(i, 0x10u, 0x02u) ||
            !scWriteReg(i, 0x12u, 0x00u) ||
            !scWriteReg(i, 0x3au, 0x60u) ||
            !scWriteReg(i, 0x3bu, 0x04u) ||
            (!i && !scWriteReg(0, 0x33u, 0xd1u)) ||
            (i && (!scWriteReg(1, 0x30u, 0x7fu) || !scWriteReg(1, 0x3cu, 0x40u))) ||
            !scWriteReg(i, 0x11u, 0x80u)) {
            return fail(3);
        }
    }
    gSc.reg04[0] = gSc.reg04[1] = 0x50u;
    gSc.reg2b[0] = gSc.reg2b[1] = 0x00u;
    gSc.pps.armStep = 4;
    IOSleep(25);
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t st06 = 0, latched = 0;
        if (!scReadReg(i, 0x06u, st06) || !scReadReg(i, 0x0fu, latched)) return fail(4);
    }
    gSc.pps.armStep = 5;
    bool sampled = false;
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        if (ppsSampleLegLocked(0, gSc.pps.leg[0], nullptr) &&
            ppsSampleLegLocked(1, gSc.pps.leg[1], nullptr) &&
            gSc.pps.leg[0].vbus >= 4000u && gSc.pps.leg[1].vbus >= 4000u &&
            gSc.pps.leg[0].vbat >= 3300u) {
            sampled = true;
            break;
        }
        if (attempt + 1u < 3u) IOSleep(20);
    }
    if (!sampled) return fail(5);
    gSc.pps.armStep = 6;
    if (gSc.pps.leg[0].vbus < 4000u || gSc.pps.leg[0].vbus > 5800u ||
        gSc.pps.leg[1].vbus < 4000u || gSc.pps.leg[1].vbus > 5800u ||
        gSc.pps.leg[0].vbat < 3300u || gSc.pps.leg[0].vbat >= 4455u ||
        !ppsPortClearLocked()) {
        return fail(6);
    }
    gSc.pps.active = true;
    gSc.pps.armStep = 7;
    if (outStep) *outStep = gSc.pps.armStep;
    if (outLeg) { outLeg[0] = gSc.pps.leg[0]; outLeg[1] = gSc.pps.leg[1]; }
    IOLockUnlock(gSc.lock);
    return true;
}

extern "C" bool opd2404_pps_enable_master(void)
{
    if (!gSc.lock) return false;
    IOLockLock(gSc.lock);
    uint8_t stale0 = 0;
    const bool ok = gSc.pps.active && !gSc.pps.masterOn && !gSc.session && !gSc.stopFailed &&
                    ppsPortClearLocked() &&
                    scWriteReg(0, 0x05u, uint8_t(0x80u | kScIbusOcp)) &&
                    scUpdateBits(0, 0x08u, 0xe0u, 0x00u) &&
                    scUpdateBits(0, 0x09u, 0x07u, 0x04u) &&
                    scUpdateBits(1, 0x09u, 0x07u, 0x04u) &&
                    scReadReg(0, 0x0fu, stale0) &&
                    scWriteReg(0, 0x07u, 0x80u);
    if (ok) {
        gSc.pps.masterOn = true;
        gSc.pps.ucpArmed[0] = false;
        gSc.reg07[0] = 0x80u;
    }
    IOLockUnlock(gSc.lock);
    return ok;
}

extern "C" bool opd2404_pps_enable_slave(void)
{
    if (!gSc.lock) return false;
    IOLockLock(gSc.lock);
    uint8_t stale1 = 0;
    // Temporarily mask Master UCP during Slave parallel switch-in so the 50% load split never trips Master UCP.
    const bool ok = gSc.pps.active && gSc.pps.masterOn && !gSc.pps.slaveOn && !gSc.session && !gSc.stopFailed &&
                    ppsPortClearLocked() &&
                    scWriteReg(0, 0x05u, uint8_t(0x80u | kScIbusOcp)) &&
                    scWriteReg(1, 0x05u, uint8_t(0x80u | kScIbusOcp)) &&
                    scUpdateBits(1, 0x08u, 0xe0u, 0x00u) &&
                    scUpdateBits(0, 0x09u, 0x07u, 0x04u) &&
                    scUpdateBits(1, 0x09u, 0x07u, 0x04u) &&
                    scReadReg(1, 0x0fu, stale1) &&
                    scWriteReg(1, 0x07u, 0x81u);
    if (ok) {
        gSc.pps.ucpArmed[0] = false;
        gSc.pps.ucpArmed[1] = false;
        gSc.pps.slaveOn = true;
        gSc.reg07[1] = 0x81u;
    }
    IOLockUnlock(gSc.lock);
    return ok;
}

extern "C" bool opd2404_pps_sample(uint32_t buckMw, PadPumpAdc outLeg[2], uint8_t *outFault)
{
    if (outFault) *outFault = PadPpsOk;
    if (!gSc.lock) { if (outFault) *outFault = PadPpsScPrep; return false; }
    IOLockLock(gSc.lock);
    if (!gSc.pps.active || gSc.session || gSc.stopFailed) {
        if (outFault) *outFault = PadPpsPort;
        IOLockUnlock(gSc.lock);
        return false;
    }
    if (!ppsPortClearLocked()) {
        if (outFault) *outFault = PadPpsPort;
        IOLockUnlock(gSc.lock);
        return false;
    }
    // Feed both 5s watchdogs on every poll (preserving 2:1 mode bits configured at 5V).
    if (!scUpdateBits(0, 0x09u, 0x07u, 0x04u) ||
        !scUpdateBits(1, 0x09u, 0x07u, 0x04u)) {
        if (outFault) *outFault = PadPpsScPrep;
        IOLockUnlock(gSc.lock);
        return false;
    }
    bool masterEn = false, slaveEn = false;
    if (!ppsSampleLegLocked(0, gSc.pps.leg[0], &masterEn) ||
        !ppsSampleLegLocked(1, gSc.pps.leg[1], &slaveEn)) {
        if (outFault) *outFault = PadPpsOutputOvp;
        IOLockUnlock(gSc.lock);
        return false;
    }
    const auto &m = gSc.pps.leg[0];
    const auto &s = gSc.pps.leg[1];
    // Bounded CHG_EN self-healing matching real-silicon v0.6.88 behavior.
    // Under load (e.g., sibling pump drawing current across cable IR), VBUS-2*VBAT can dip near 0 mV.
    if (gSc.pps.masterOn && !masterEn) {
        const int margin = int(m.vbus) - 2 * int(m.vbat);
        uint8_t stale0 = 0;
        if (margin < -50 || margin > 750 || gSc.pps.restarts >= 3 ||
            !scWriteReg(0, 0x05u, uint8_t(0x80u | kScIbusOcp)) ||
            !scUpdateBits(0, 0x08u, 0xe0u, 0x00u) ||
            !scUpdateBits(0, 0x09u, 0x07u, 0x04u) ||
            !scReadReg(0, 0x0fu, stale0) ||
            !scWriteReg(0, 0x07u, 0x80u)) {
            if (outFault) *outFault = PadPpsMasterStart;
            IOLockUnlock(gSc.lock);
            return false;
        }
        gSc.pps.ucpArmed[0] = false;
        ++gSc.pps.restarts;
    }
    if (gSc.pps.slaveOn && !slaveEn) {
        const uint32_t sRef = (s.vbat >= 500u) ? s.vbat : m.vbat;
        const int sMargin = int(s.vbus) - 2 * int(sRef);
        uint8_t stale1 = 0;
        if (sMargin < -50 || sMargin > 750 || gSc.pps.slaveRestarts >= 2 ||
            !scWriteReg(1, 0x05u, uint8_t(0x80u | kScIbusOcp)) ||
            !scUpdateBits(1, 0x08u, 0xe0u, 0x00u) ||
            !scUpdateBits(1, 0x09u, 0x07u, 0x04u) ||
            !scReadReg(1, 0x0fu, stale1) ||
            !scWriteReg(1, 0x07u, 0x81u)) {
            if (outFault) *outFault = PadPpsSlaveStart;
            IOLockUnlock(gSc.lock);
            return false;
        }
        gSc.pps.ucpArmed[1] = false;
        ++gSc.pps.slaveRestarts;
    }
    if (gSc.pps.masterOn && gSc.pps.slaveOn) {
        for (unsigned i = 0; i < 2; ++i) {
            if (!gSc.pps.ucpArmed[i] && gSc.pps.leg[i].ibus > 600u) {
                if (!scUpdateBits(i, 0x05u, 0x80u, 0x00u) ||
                    !scUpdateBits(i, 0x08u, 0xe0u, 0xe0u)) {
                    if (outFault) *outFault = PadPpsScPrep;
                    IOLockUnlock(gSc.lock);
                    return false;
                }
                gSc.pps.ucpArmed[i] = true;
            }
        }
        const uint32_t totalMw = padPumpPowerMw(gSc.pps.leg) + buckMw;
        gSc.activePowerMw = totalMw;
        if (totalMw > gSc.activeSessionPeakMw) gSc.activeSessionPeakMw = totalMw;
        gSc.peakPowerMw = gSc.activeSessionPeakMw;
        if (totalMw > gSc.pps.maxPowerMw) gSc.pps.maxPowerMw = totalMw;
        for (unsigned i = 0; i < 2; ++i) {
            if (gSc.pps.leg[i].ibus > gSc.pps.maxLegMa[i]) gSc.pps.maxLegMa[i] = gSc.pps.leg[i].ibus;
        }
        const uint32_t drop = (s.vsys > m.vbat && m.vbat >= 3000u) ? (s.vsys - m.vbat) : 0u;
        if (drop > gSc.pps.maxPathDropMv) gSc.pps.maxPathDropMv = drop;
    }
    ++gSc.pps.polls;
    if (outLeg) { outLeg[0] = gSc.pps.leg[0]; outLeg[1] = gSc.pps.leg[1]; }
    IOLockUnlock(gSc.lock);
    return true;
}

extern "C" bool opd2404_pps_stop(uint8_t reason)
{
    if (!gSc.lock) return true;
    IOLockLock(gSc.lock);
    const bool ok = (gSc.pps.active || gSc.pps.masterOn || gSc.pps.slaveOn || gSc.stopFailed)
        ? ppsStopLocked(reason)
        : true;
    IOLockUnlock(gSc.lock);
    return ok;
}
