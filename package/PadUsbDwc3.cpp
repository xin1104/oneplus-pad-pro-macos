// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 (SM8650 / caihong) DWC3 Dual-Role USB 3.x Controller Driver behind
// Apple's stock AppleUSBXDCI (device) and AppleUSBXHCI (host) stacks on macOS 27.3.
//
// Hardware inputs verified from bound OPD2404 stock FDT (opd2404-stock.dts) and
// SM8650 GCC/TCSR definitions:
//   - DWC3 core:      0x0a600000 (xHCI 0x0000..0x7fff, Apple XDCI window +0xc000, QSCRATCH +0xf8800)
//   - IRQ:            GIC SPI 133 -> INTID 165 (level-high)
//   - Apps SMMU:      0x15000000, stream ID 0x40 (dma-coherent Stage-1 1 GiB WB-ISH identity map)
//   - GCC:            0x00100000 (USB30_PRIM_GDSC 0x39004, USB3_PHY_GDSC 0x50018, resets 0x39000/0x12000/0x50000/0x50008)
//   - TCSR clkref:    0x01ff1000 (USB3_CLKREF_EN +0x108, USB2_CLKREF_EN +0x118)
//   - eUSB2 HS PHY:   0x088e3000 + PM8550B repeater (SPMI SID 7, 0xfd00)
//   - QMP USB3 PHY:   0x088e8000 (165-pair OPD2404 init table; orientation via PMIC GLINK altmode)
//   - RPMh rails:     ldoi1 (880 mV), ldoi3 (1200 mV), ldog3 (880 mV), ldob15 (1800 mV), ldob5 (3104 mV), xo.lvl (3), SN2
#include "OriginalUsbXdciABI.h"
#include "OriginalUsbXhciABI.h"
#include "PadUsbPhyTables.h"
#include "PadWcdUsbss.h"
#include "QcomUcsi.h"
#include "QcomRpmh.h"
#include "PadPlatformLock.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);
boolean_t ml_at_interrupt_context(void);
bool opd2404_dp_phy_active(void) __attribute__((weak_import));
bool opd2404_system_sleep_in_progress(void);
volatile uint32_t native_usb_stats[54];
}

namespace {
constexpr uint64_t kCore        = 0x0a600000ULL;
constexpr uint64_t kAppleWindow = kCore + 0xc000ULL;
constexpr uint64_t kQscratch    = kCore + 0xf8800ULL;
constexpr uint64_t kGcc         = 0x00100000ULL;
constexpr uint64_t kTcsr        = 0x01ff1000ULL; // SM8650 TCSR clkref page (0x1fc0000 + 0x31000)
constexpr uint64_t kPhy         = 0x088e3000ULL; // eUSB2 HS PHY
constexpr uint64_t kQmpPhy      = 0x088e8000ULL; // QMP USB3/DP combo PHY
constexpr uint64_t kSmmu        = 0x15000000ULL;
constexpr uint64_t kRsc         = 0x17a20000ULL;
constexpr uint64_t kCmdDb       = 0x81c60000ULL;
constexpr uint32_t kCmdDbSize   = 0x00020000u;
constexpr uint32_t kIrq         = 133u + 32u;    // GIC SPI 133 -> INTID 165
constexpr uint32_t kSid         = 0x40u;
constexpr unsigned kOwnedTcs    = 2u;

struct Region {
    IOMemoryMap *map;
    volatile uint32_t *va;
};

Region gGcc, gScratch, gPhy, gTcsrMap, gSmmu;
bool gSuperSpeed = false;
int gOrientation = -1; // -1 unknown, 0 normal (CC1), 1 reverse (CC2)
uint32_t gAltmodeNotifyCount = 0;
uint32_t gCcOriCount = 0;
uint32_t gAltmodeLastMux = 0;
uint32_t gAltmodeLastSvid = 0;
uint32_t gAltmodeW[4] = {};
uint32_t gHostPowerRequests = 0;
uint32_t gHostFault = 0, gHostPmErrors = 0, gHostBudgetMa = 0;
bool gHostResources = false;
uint32_t gHostPortsPowered = 0;
uint32_t gHostHubsPowered = 0;
uint32_t gHostDevsPowered = 0;
uint32_t gHostClassPowered = 0;
uint32_t gHostDevIds[8] = {};
uint32_t gHostDevIdCount = 0;
uint32_t gQmpReinitCount = 0;
uint32_t gXdciPowerForced = 0;
uint32_t gGpio29State = 0;
uint32_t gQmpTypecStatus = 0;
uint32_t gSmmuIdr2 = 0, gSmmuTcr2 = 0, gSmmuSctlr = 0;
uint64_t gSmmuTablePa = 0;
volatile uint32_t gNubReg = 0, gNubEn = 0, gNubDis = 0;
uint64_t gXhciDcbaap = 0, gXhciCrcr = 0, gXhciErstba = 0, gXhciErdp = 0;
uint32_t gXhciIman = 0, gXhciErstsz = 0, gXhciPagesize = 0, gXhciDbOff = 0, gXhciRtsOff = 0, gXhciHcc1 = 0;
uint32_t gDwc3Ver = 0;

void stage(int value) {
    __atomic_store_n(&native_usb_stats[0], static_cast<uint32_t>(value), __ATOMIC_RELEASE);
}

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes) {
    IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
    r.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
    return r.va != nullptr;
}

inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

bool waitBits(volatile uint32_t *reg, uint32_t mask, uint32_t value, unsigned ms) {
    for (unsigned i = 0; i < ms * 10u; ++i) {
        if ((*reg & mask) == value) return true;
        IODelay(100);
    }
    return (*reg & mask) == value;
}

bool gccUpdate32(volatile uint32_t *reg, uint32_t clearMask, uint32_t setMask) {
    if (!reg) return false;
    const uint32_t v = (*reg & ~clearMask) | setMask;
    *reg = v;
    barrier();
    return true;
}

// SM8650 OPD2404 USB power rails & interconnect vote via RPMh active TCS 2.
bool powerRails() {
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db) return false;
    Region dbw = {}, rsc = {};
    bool ok = mapRegion(dbw, kCmdDb, kCmdDbSize) && mapRegion(rsc, kRsc, 0x10000);
    if (ok) {
        for (uint32_t i = 0; i < kCmdDbSize; i += 4) {
            const uint32_t w = dbw.va[i / 4];
            memcpy(db + i, &w, 4);
        }
        const QcomRscLayout layout = qcom_rsc_layout(rsc.va[0]);
        PadPlatformGuard guard(PadPlatformResource::Rpmh);
        if (!guard) {
            ok = false;
        } else {
            auto send = [&](uint32_t address, uint32_t value) {
                const unsigned own = 0xd00 + kOwnedTcs * layout.tcs_stride;
                const uint32_t bit = 1u << kOwnedTcs;
                auto *irq = rsc.va + (0xd00 + layout.irq_status) / 4;
                auto *status = rsc.va + (own + layout.status) / 4;
                auto *mask = rsc.va + 0xd00 / 4;
                const uint32_t saved = *mask;
                if (saved == UINT32_MAX || (*irq & bit) || *status != 1) return false;
                QcomRpmhWrite writes[16];
                const unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, &address, &value, 1, writes, 16);
                if (!n) return false;
                *mask = saved | bit;
                for (unsigned i = 0; i < n; ++i) rsc.va[(0xd00 + writes[i].offset) / 4] = writes[i].value;
                barrier();
                const bool done = waitBits(irq,bit,bit,30) && waitBits(status,UINT32_MAX,1,5);
                rsc.va[(own + layout.control) / 4] = 1u << 16;
                const unsigned m = qcom_rpmh_finish(&layout, kOwnedTcs, writes, 16);
                for (unsigned i = 0; i < m; ++i) rsc.va[(0xd00 + writes[i].offset) / 4] = writes[i].value;
                // qcom_rpmh_finish leaves this mask set; the video driver takes a slot with a mask for a busy one and gets no power.
                rsc.va[(0xd00 + kOwnedTcs * layout.tcs_stride + layout.wait_for_cmpl) / 4] = 0;
                *mask = (*mask & ~bit) | (saved & bit);
                barrier();
                return done && m != 0;
            };
            // OPD2404 stock FDT rails:
            //   hsphy@88e3000:  vdd=ldoi1 (880 mV), vdda12=ldoi3 (1200 mV)
            //   ssphy@88e8000:  vdd=ldog3 (880 mV), core=ldoi3 (1200 mV)
            //   repeater@fd00:  vdd18=ldob15 (1800 mV), vdd3=ldob5 (3104 mV)
            static const struct { const char *name; uint32_t mv; } rails[] = {
                {"ldoi1", 880},
                {"ldoi3", 1200},
                {"ldog3", 912},
                {"ldob15", 1800},
                {"ldob5", 3104},
            };
            for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]) && ok; ++i) {
                QcomRpmhResource res{};
                if (qcom_cmd_db_find(db, kCmdDbSize, rails[i].name, &res)) {
                    ok = false;
                    break;
                }
                ok = send(res.address + 8, 7) && send(res.address, rails[i].mv) && send(res.address + 4, 1);
                if (!ok) break;
                native_usb_stats[9] = native_usb_stats[9] | (1u << i);
            }
            QcomRpmhResource res{};
            if (ok && !qcom_cmd_db_find(db, kCmdDbSize, "xo.lvl", &res)) {
                ok = send(res.address, 3);
                if (ok) native_usb_stats[9] = native_usb_stats[9] | (1u << 8);
            } else {
                ok = false;
            }
            // SN2 carries qnm_aggre1_noc (usb-ddr path): 2500 MB/s peak.
            if (ok && !qcom_cmd_db_find(db, kCmdDbSize, "SN2", &res)) {
                uint32_t vote = 0x400;
                if (res.level_count >= 3 && (res.levels[0] | (uint32_t)res.levels[1] << 16) && res.levels[2]) {
                    const uint64_t unit = res.levels[0] | ((uint64_t)res.levels[1] << 16);
                    const uint64_t x = (((2500000ULL * res.levels[2] + 15ULL) / 16ULL) * 1000ULL + unit - 1ULL) / unit;
                    vote = x < 1 ? 1u : (x > 0x3fff ? 0x3fffu : static_cast<uint32_t>(x));
                }
                ok = send(res.address, (1u << 30) | (1u << 29) | (vote << 14) | vote);
                if (ok) native_usb_stats[9] = native_usb_stats[9] | 0x80000000u;
            } else if (ok) {
                // Non-fatal if SN2 alias differs; keep proceeding with rails up.
                native_usb_stats[9] = native_usb_stats[9] | 0x40000000u;
            }
        }
    }
    if (dbw.map) dbw.map->release();
    if (rsc.map) rsc.map->release();
    IOFreeData(db, kCmdDbSize);
    return ok;
}

bool gdsc(uint32_t offset, unsigned statIndex) {
    volatile uint32_t *reg = gGcc.va + offset / 4;
    // Clear SW_COLLAPSE (bit 0), set RETAIN_FF_ENABLE (bit 11).
    if (!gccUpdate32(reg, 1u, 1u << 11)) return false;
    const bool ok = waitBits(reg, 0x80000000u, 0x80000000u, 100);
    native_usb_stats[statIndex] = *reg;
    return ok;
}

bool branch(uint32_t offset) {
    volatile uint32_t *reg = gGcc.va + offset / 4;
    if (!gccUpdate32(reg, 0u, 1u)) return false;
    return waitBits(reg, 0x80000000u, 0u, 100);
}

bool rcg(uint32_t cmd, uint32_t cfg) {
    volatile uint32_t *c = gGcc.va + cmd / 4;
    if ((c[1] & 0x71fu) == cfg) return true;
    c[1] = (c[1] & ~0x71fu) | cfg;
    barrier();
    c[0] = c[0] | 1u;
    barrier();
    return waitBits(c, 1u, 0u, 10);
}

bool clocksAndResets() {
    // SM8650 gcc-sm8650.c: USB30_PRIM_BCR 0x39000, QUSB2PHY_PRIM_BCR 0x12000.
    volatile uint32_t *core = gGcc.va + 0x39000 / 4;
    volatile uint32_t *phy  = gGcc.va + 0x12000 / 4;
    *core = *core | 1u; barrier(); IODelay(20);
    *core = *core & ~1u; barrier();
    // Master 200 MHz from GPLL0_OUT_MAIN (src=1, hid_div=5 -> /3), mock UTMI 19.2 MHz from XO (0).
    if (!rcg(0x3902c, (1u << 8) | 5u) || !rcg(0x39044, 0u)) return false;
    // cfg_noc_usb3_prim_axi, usb30_prim_master, aggre_usb3_prim_axi, usb30_prim_sleep, usb30_prim_mock_utmi
    if (!branch(0x39088) || !branch(0x39018) || !branch(0x3908c) || !branch(0x39024) || !branch(0x39028)) return false;
    // SM8650 TCSR clkref: 0x01ff1000 + 0x118 (TCSR_USB2_CLKREF_EN), + 0x108 (TCSR_USB3_CLKREF_EN)
    gTcsrMap.va[0x118 / 4] = gTcsrMap.va[0x118 / 4] | 1u;
    gTcsrMap.va[0x108 / 4] = gTcsrMap.va[0x108 / 4] | 1u;
    barrier();
    *phy = *phy | 1u; barrier(); IODelay(150);
    *phy = *phy & ~1u; barrier();
    return true;
}

// SPMI arbiter v7 (spmi@c400000, EE 0) for PM8550B eUSB2 repeater (SID 7, peripheral 0xfd).
struct Spmi {
    volatile uint32_t *core, *cnfg, *obs, *chn;
    int apid;
};

uint32_t spmiCmd(uint8_t op, uint8_t addr) {
    return (static_cast<uint32_t>(op) << 27) | (static_cast<uint32_t>(addr) << 4);
}

bool spmiWait(volatile uint32_t *ch) {
    for (unsigned i = 0; i < 100; ++i) {
        const uint32_t status = ch[2];
        if (status) return status == 1u;
        IODelay(10);
    }
    return false;
}

bool spmiRead(const Spmi &s, uint8_t addr, uint8_t *out) {
    if (!s.obs) return false;
    volatile uint32_t *ch = s.obs;
    ch[0] = spmiCmd(1, addr);
    if (!spmiWait(ch)) return false;
    if (out) *out = static_cast<uint8_t>(ch[6] & 0xffu);
    return true;
}

bool spmiWrite(const Spmi &s, uint8_t addr, uint8_t value) {
    if (!s.chn) return false;
    volatile uint32_t *ch = s.chn;
    ch[4] = value;
    barrier();
    ch[0] = spmiCmd(0, addr);
    return spmiWait(ch);
}

bool repeater(bool init, bool host, bool probing = false) {
    Region core = {}, cnfg = {}, obs = {}, chn = {};
    if (!mapRegion(core, 0xc400000, 0x3000) || !mapRegion(cnfg, 0xc42d000, 0x1000)) {
        if (core.map) core.map->release();
        if (cnfg.map) cnfg.map->release();
        return false;
    }
    Spmi s = {core.va, cnfg.va, nullptr, nullptr, -1};
    int bestOwner = -1;
    const uint32_t count = core.va[0x4 / 4] & 0x7ffu;
    for (uint32_t i = 0; i < count && i < 1024; ++i) {
        const uint32_t map = core.va[(0x2000 + 4 * i) / 4];
        if (((map >> 8) & 0xfffu) != 0x7fdu) continue; // PM8550B SID 7, 0xfd00
        const int owner = static_cast<int>(cnfg.va[i] & 7u);
        if (s.apid < 0 || owner == 0) {
            s.apid = static_cast<int>(i);
            bestOwner = owner;
        }
    }
    bool ok = false;
    if (s.apid >= 0) {
        const uint64_t obsPa = 0x0c440000ULL + 0x20ULL * static_cast<uint32_t>(s.apid);
        const uint64_t obsBase = obsPa & ~0xfffULL;
        const uint32_t obsOffWords = static_cast<uint32_t>((obsPa - obsBase) / sizeof(uint32_t));
        const bool hasObs = mapRegion(obs, obsBase, 0x1000ULL);
        if (hasObs) {
            s.obs = obs.va + obsOffWords;
        }
        if (bestOwner != 0) {
            // 非 EE 0 拥有的 eUSB2 Repeater 由 ADSP / Charger 固件托管，仅走只读 Observer 采样，绝不映射或直写 0x0c500000。
            uint8_t status = 0;
            if (hasObs && spmiRead(s, kPadRepeaterStatus, &status)) {
                native_usb_stats[8] = static_cast<uint32_t>(status) |
                                      (static_cast<uint32_t>(bestOwner & 0xff) << 8) |
                                      (static_cast<uint32_t>(s.apid) << 16);
            } else {
                native_usb_stats[8] = (static_cast<uint32_t>(bestOwner & 0xff) << 8) |
                                      (static_cast<uint32_t>(s.apid) << 16);
            }
            // 固件托管的中继器可能等到接入才上电，冷启动先注册角色线程。
            // 切换角色时仍要求状态回读成功，未就绪时由角色线程重试。
            ok = probing || (status & kPadRepeaterOk) != 0;
        } else if (hasObs && mapRegion(chn, 0x0c500000ULL + 0x1000ULL * static_cast<uint32_t>(s.apid), 0x1000ULL)) {
            s.chn = chn.va;
            ok = true;
            if (init) {
                ok = spmiWrite(s, kPadRepeaterEnable, kPadRepeaterEnableBit);
            }
            const auto *tune = host ? kPadRepeaterTuneHost : kPadRepeaterTuneDevice;
            const size_t tuneCount = host ? (sizeof(kPadRepeaterTuneHost) / sizeof(kPadRepeaterTuneHost[0]))
                                          : (sizeof(kPadRepeaterTuneDevice) / sizeof(kPadRepeaterTuneDevice[0]));
            for (size_t i = 0; i < tuneCount && ok; ++i) {
                ok = spmiWrite(s, tune[i].offset, tune[i].value);
            }
            const uint8_t force = host ? static_cast<uint8_t>(1u << 6) : 0u; // F_CLK_19P2M_EN / V_CLK_19P2M_EN
            ok = ok && spmiWrite(s, kPadRepeaterForceEn5, force) && spmiWrite(s, kPadRepeaterForceVal5, force);
            if (init) {
                IODelay(50);
                uint8_t status = 0;
                ok = ok && spmiRead(s, kPadRepeaterStatus, &status);
                native_usb_stats[8] = static_cast<uint32_t>(status) | (static_cast<uint32_t>(s.apid) << 16);
                ok = ok && ((status & kPadRepeaterOk) != 0);
            }
        }
    }
    Region *regions[] = {&core, &cnfg, &obs, &chn};
    for (Region *r : regions) {
        if (r->map) r->map->release();
    }
    return ok;
}

void phyInit() {
    for (const auto &w : kPadEusb2Init) {
        volatile uint32_t *reg = gPhy.va + w.offset / 4;
        *reg = (*reg & ~static_cast<uint32_t>(w.mask)) | w.value;
        barrier();
    }
}

static bool gUtmiPipeSelected = false;

// PM closes admission before checking for in-flight work. A racing entry
// either sees the closed gate or vetoes sleep until all accesses have left.
static bool gUsbBlocked;
static uint32_t gUsbUsers;
struct UsbPhyAccess {
    UsbPhyAccess() { __atomic_add_fetch(&gUsbUsers, 1u, __ATOMIC_SEQ_CST); }
    ~UsbPhyAccess() { __atomic_sub_fetch(&gUsbUsers, 1u, __ATOMIC_SEQ_CST); }
    bool allowed() const { return !__atomic_load_n(&gUsbBlocked, __ATOMIC_SEQ_CST); }
};

static bool gUsbClocksReady = false;
static IOLock *gQmpLock = nullptr;

// 串行化 QMP USB3/DP COM 模式切换、PHY 重初始化与 QSCRATCH UTMI/PIPE 时钟切换，
// 防止 dpWorker 与 usb-role 线程交错写寄存器导致 COM/PIPE 时钟状态撕裂。
static IOLock *qmpLock() {
    IOLock *l = __atomic_load_n(&gQmpLock, __ATOMIC_ACQUIRE);
    if (l) return l;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *empty = nullptr;
    if (!__atomic_compare_exchange_n(&gQmpLock, &empty, fresh, false,
                                     __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
        return empty;
    }
    return fresh;
}

struct QmpGuard {
    IOLock *lock;
    QmpGuard() : lock(qmpLock()) { if (lock) IOLockLock(lock); }
    ~QmpGuard() { if (lock) IOLockUnlock(lock); }
};

// Mainline Linux drivers/usb/dwc3/dwc3-qcom.c: dwc3_qcom_select_utmi_clk().
// QSCRATCH_GENERAL_CFG (+0x08): bit 8 = PIPE_UTMI_CLK_DIS, bit 0 = PIPE_UTMI_CLK_SEL,
// bit 3 = PIPE3_PHYSTATUS_SW. Required whenever QMP USB3 PHY PIPE clock is unavailable
// (including 4-lane DisplayPort Pin Assignment C/E where QMP powers down USB3 PCS).
void selectUtmiClockLocked() {
    if (!gScratch.va) return;
    volatile uint32_t *cfg = gScratch.va + 0x8 / 4;
    *cfg = *cfg | (1u << 8); barrier(); IOSleep(1);
    *cfg = *cfg | 1u | (1u << 3); barrier(); IOSleep(1);
    *cfg = *cfg & ~(1u << 8); barrier();
    __atomic_store_n(&gUtmiPipeSelected, true, __ATOMIC_RELEASE);
}

void selectPipeClockLocked() {
    if (!gScratch.va) return;
    volatile uint32_t *cfg = gScratch.va + 0x8 / 4;
    *cfg = *cfg | (1u << 8); barrier(); IOSleep(1);
    *cfg = *cfg & ~(1u | (1u << 3)); barrier(); IOSleep(1);
    *cfg = *cfg & ~(1u << 8); barrier();
    __atomic_store_n(&gUtmiPipeSelected, false, __ATOMIC_RELEASE);
}

void vbusOverride(bool on) {
    volatile uint32_t *ss = gScratch.va + 0x30 / 4;
    volatile uint32_t *hs = gScratch.va + 0x10 / 4;
    const uint32_t ssBits = (1u << 24);
    const uint32_t hsBits = (1u << 20) | (1u << 28);
    if (on) {
        *ss = *ss | ssBits;
        *hs = *hs | hsBits;
    } else {
        *ss = *ss & ~ssBits;
        *hs = *hs & ~hsBits;
    }
    barrier();
    native_usb_stats[10] = *hs;
}

// SM8650 QMP USB3/DP combo PHY at 0x088e8000 in USB3-only mode (no external retimer on OPD2404).
// OPD2404 stock DTS wires GPIO29 as function "usb_phy" (hardware TYPEC portselect).
// When PMIC GLINK altmode explicitly provides orientation (useSwOri == true), drive SW_PORTSELECT;
// otherwise leave SW_PORTSELECT_MUX=0 so QMP follows the hardware GPIO29 usb_phy pin directly.
// Must be called with gQmpLock held.
bool qmpInitLocked(bool useSwOri, bool reverse) {
    Region tlmm = {};
    if (mapRegion(tlmm, 0x0f100000ULL, 0x20000)) {
        const uint32_t cfg = tlmm.va[(29u * 0x1000u) / 4];
        const uint32_t io  = tlmm.va[(29u * 0x1000u + 4u) / 4];
        gGpio29State = (cfg & 0xffffu) | ((io & 0x3u) << 16);
        tlmm.map->release();
    }
    Region phy = {};
    if (!mapRegion(phy, kQmpPhy, 0x3000)) return false;
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(phy.va);
    auto rd = [&](uint32_t o) -> uint32_t { return *reinterpret_cast<volatile uint32_t *>(base + o); };
    auto wr = [&](uint32_t o, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(base + o) = v; barrier(); };

    volatile uint32_t *reset  = gGcc.va + 0x50000 / 4; // GCC_USB3_PHY_PRIM_BCR
    volatile uint32_t *common = gGcc.va + 0x50008 / 4; // GCC_USB3_DP_PHY_PRIM_BCR
    // Never hard-reset the shared QMP USB3+DP COM block while DisplayPort is active on it!
    const bool dpActive = (&opd2404_dp_phy_active && opd2404_dp_phy_active());
    *reset = *reset | 1u;
    if (!dpActive) *common = *common | 1u;
    barrier();
    IODelay(20);
    *reset = *reset & ~1u;
    if (!dpActive) *common = *common & ~1u;
    barrier();

    if (!rcg(0x39070, 0u) || !branch(0x39060) || !branch(0x39064)) {
        phy.map->release();
        return false;
    }
    // Select PHY pipe clock (mux 0x3906c = 0) and enable gcc_usb3_prim_phy_pipe_clk (0x39068).
    gccUpdate32(gGcc.va + 0x3906c / 4, 3u, 0u);
    gccUpdate32(gGcc.va + 0x39068 / 4, 0u, 1u);

    if (!dpActive) {
        wr(kPadQmpComPower, rd(kPadQmpComPower) | 1u);
        wr(kPadQmpComResetOvrd, rd(kPadQmpComResetOvrd) | 0xfu);
        if (useSwOri) {
            wr(kPadQmpComTypec, (1u << 1) | (reverse ? 1u : 0u));
        } else {
            wr(kPadQmpComTypec, 0u); // hardware usb_phy portselect via GPIO29
        }
        wr(kPadQmpComMode, 3u); // USB3_MODE | DP_MODE (concurrent combo PHY)
        wr(kPadQmpComResetOvrd, rd(kPadQmpComResetOvrd) & ~0xfu);
        wr(kPadQmpComSwi, rd(kPadQmpComSwi) & ~3u);
        wr(kPadQmpComReset, rd(kPadQmpComReset) & ~1u);
    }
    wr(kPadQmpPowerDown, rd(kPadQmpPowerDown) | 1u);
    for (const auto &w : kPadQmpUsb3Init) {
        wr(w.offset, w.value);
    }
    wr(kPadQmpReset, rd(kPadQmpReset) & ~1u);
    wr(kPadQmpStart, rd(kPadQmpStart) | 3u);
    bool ok = false;
    for (unsigned i = 0; i < 1000 && !ok; ++i) {
        ok = (rd(kPadQmpStatus) & (1u << 6)) == 0;
        if (!ok) IODelay(200);
    }
    native_usb_stats[33] = rd(kPadQmpStatus);
    native_usb_stats[34] = useSwOri ? (reverse ? 1u : 0u) : 2u;
    gQmpTypecStatus = rd(kPadQmpComTypec + 0x4u);
    phy.map->release();
    return ok;
}

// Apps SMMU Stage-1 coherent identity map (1 GiB blocks, Normal WB Inner-Shareable, 2 GiB..64 GiB) for SID 0x40.
IOBufferMemoryDescriptor *gSmmuTable = nullptr;
unsigned gSmmuBank = 0, gSmmuPages = 0;
constexpr uint32_t kCbSctlr = 0x0, kCbTcr2 = 0x10, kCbTtbr0 = 0x20, kCbTtbr1 = 0x28, kCbTcr = 0x30,
                   kCbMair0 = 0x38, kCbMair1 = 0x3c, kCbFsr = 0x58, kCbFar = 0x60, kCbFsynr0 = 0x68,
                   kCbTlbiAsid = 0x610, kCbTlbSync = 0x7f0, kCbTlbStatus = 0x7f4;

bool smmuIdentity() {
    if (!mapRegion(gSmmu, kSmmu, 0x100000)) return false;
    PadPlatformGuard guard(PadPlatformResource::AppsSmmu);
    if (!guard) return false;
    const uint32_t idr0 = gSmmu.va[0x20 / 4];
    const uint32_t idr1 = gSmmu.va[0x24 / 4];
    const uint32_t idr2 = gSmmu.va[0x28 / 4];
    const uint32_t oas  = (idr2 >> 4) & 7u; // SM8650 Apps SMMU reports OAS=1 (36-bit = 64 GiB)
    gSmmuIdr2 = idr2;
    unsigned groups = idr0 & 255u;
    if (groups > 128u) groups = 128u;
    const unsigned banks = idr1 & 255u;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if ((idr1 >> 31) || !groups || banks < 2 || banks > 128 || pages > 128 || (pages + banks) * 4096u > 0x100000u)
        return false;

    uint64_t used[2] = {};
    unsigned slot = 0xffffffffu;
    unsigned existingSlot = 0xffffffffu;
    for (unsigned i = 0; i < groups; ++i) {
        const uint32_t smr = gSmmu.va[(0x800 + 4 * i) / 4];
        if (!(smr & 0x80000000u)) {
            if (slot == 0xffffffffu) slot = i;
            continue;
        }
        const uint32_t s2cr = gSmmu.va[(0xc00 + 4 * i) / 4];
        if (((smr ^ kSid) & 0xffffu & ~((smr >> 16) & 0x7fffu)) == 0) {
            if ((smr & 0x7fff7fffu) == kSid && existingSlot == 0xffffffffu) {
                existingSlot = i;
            } else {
                IOLog("pad-usb: stream 0x40 overlaps SMR[%u]=0x%x S2CR=0x%x\n", i, smr, s2cr);
                return false;
            }
        }
        if (((s2cr >> 16) & 3u) == 0) {
            used[(s2cr & 127u) / 64u] |= 1ULL << ((s2cr & 127u) % 64u);
        }
    }
    if (existingSlot != 0xffffffffu) slot = existingSlot;
    if (slot == 0xffffffffu) return false;

    // Pick a free bank not referenced by any SMR and untouched by firmware (prefer clean cbar==0 && cba2r==0).
    unsigned bank = 0xffffffffu;
    for (unsigned pass = 0; pass < 2 && bank == 0xffffffffu; ++pass) {
        for (unsigned b = banks - 1; b-- > 0;) {
            if ((used[b / 64u] >> (b % 64u)) & 1ULL) continue;
            if (gSmmu.va[(pages + b) * 1024u] & 1u) continue;
            if (pass == 0 && (gSmmu.va[(0x1000 + 4 * b) / 4] != 0u || gSmmu.va[(0x1800 + 4 * b) / 4] != 0u)) continue;
            bank = b;
            break;
        }
    }
    if (bank == 0xffffffffu) return false;

    gSmmuTable = IOBufferMemoryDescriptor::withOptions(
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        4096, 4096);
    if (!gSmmuTable || gSmmuTable->prepare() != kIOReturnSuccess) return false;
    uint64_t *table = static_cast<uint64_t *>(gSmmuTable->getBytesNoCopy());
    bzero(table, 4096);
    // T0SZ=28 -> 64 GiB VA space, L1 walk (1 GiB blocks). Map 2 GiB .. 64 GiB as Normal WB-ISH.
    for (uint64_t i = 2; i < 64; ++i) {
        table[i] = (i << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
    }
    for (uintptr_t at = reinterpret_cast<uintptr_t>(table);
         at < reinterpret_cast<uintptr_t>(table) + 4096u; at += 64u) {
        __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    }
    barrier();
    const uint64_t tablePa = gSmmuTable->getPhysicalSegment(0, nullptr, 0);
    gSmmuTablePa = tablePa;
    volatile uint32_t *cb = gSmmu.va + (pages + bank) * 1024u;
    gSmmu.va[(0x1800 + 4 * bank) / 4] = 1u;                                        // CBA2R: AArch64
    gSmmu.va[(0x1000 + 4 * bank) / 4] = (1u << 16) | (0xfu << 12) | (3u << 8);     // CBAR: S1 + S2 bypass, WB-ISH
    cb[kCbTcr2 / 4] = oas | (7u << 15);                                            // PA matches IDR2.OAS (36-bit on SM8650), SEP=7
    cb[kCbTcr / 4]  = 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);      // 4 KiB granule, WB-ISH walk, EPD1
    cb[kCbTtbr0 / 4]     = static_cast<uint32_t>(tablePa);
    cb[kCbTtbr0 / 4 + 1] = static_cast<uint32_t>(tablePa >> 32);
    cb[kCbTtbr1 / 4]     = 0u;
    cb[kCbTtbr1 / 4 + 1] = 0u;
    cb[kCbMair0 / 4]     = 0xffu; // Attr0 = Normal WB-RWA
    cb[kCbMair1 / 4]     = 0u;
    barrier();
    cb[kCbTlbiAsid / 4] = 0u;
    cb[kCbTlbSync / 4]  = 0u;
    barrier();
    for (unsigned i = 0; i < 1000 && (cb[kCbTlbStatus / 4] & 1u); ++i) IODelay(10);
    cb[kCbFsr / 4] = cb[kCbFsr / 4];
    cb[kCbSctlr / 4] = 1u | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12); // M, TRE, AFE, CFRE, ASIDPNE
    barrier();
    gSmmu.va[(0xc00 + 4 * slot) / 4] = bank;
    barrier();
    gSmmu.va[(0x800 + 4 * slot) / 4] = 0x80000000u | kSid;
    barrier();
    native_usb_stats[7] = slot | (bank << 16);
    gSmmuBank = bank;
    gSmmuPages = pages;
    gSmmuTcr2 = cb[kCbTcr2 / 4];
    gSmmuSctlr = cb[kCbSctlr / 4];
    const bool ok = ((cb[kCbSctlr / 4] & 1u) != 0) &&
                    ((gSmmu.va[(0xc00 + 4 * slot) / 4] & 255u) == bank) &&
                    (gSmmu.va[(0x800 + 4 * slot) / 4] == (0x80000000u | kSid));
    if (!ok) {
        IOLog("pad-usb: SMMU readback failed sctlr=%x s2cr=%x smr=%x\n",
              cb[kCbSctlr / 4], gSmmu.va[(0xc00 + 4 * slot) / 4], gSmmu.va[(0x800 + 4 * slot) / 4]);
    }
    return ok;
}
} // namespace

static Region gGlobals = {}, gXhciRegs = {};

static uint32_t xhciRuntimeOffset() {
    if (!gXhciRegs.va) return 0;
    const uint32_t rts = gXhciRegs.va[0x18 / 4] & ~0x1fu;
    // 三个中断寄存器组必须完整落在 32 KiB 窗口内，先减后比避免加法回绕。
    return rts != 0 && rts <= 0x8000u - 0x80u ? rts : 0;
}

// Provider nub for both device and host roles; routes shared GIC SPI 133 (INTID 165) to active role.
class QcomDwc3Nub;
static QcomDwc3Nub *gActiveNub = nullptr, *gHostNub = nullptr;
static bool gLineAttached = false;
static IOSimpleLock *gIrqLock = nullptr;
static thread_t gPrimary = nullptr, gServing = nullptr;
static thread_call_t gPollCall = nullptr;
static uint32_t gSecCalls = 0, gPolls = 0, gXhciIman1 = 0, gXhciIman2 = 0;

class QcomDwc3Nub : public IOService {
    OSDeclareDefaultStructors(QcomDwc3Nub)
    struct Source {
        IOInterruptAction action;
        OSObject *target;
        void *refcon;
        bool enabled;
    };
    static constexpr int kSources = 3;
    Source fSrc[kSources] = {};
    bool fHost = false;
    uint32_t fSeenIrqs = 0;
    uint64_t fBusyUntil = 0;

    // 锁只保护路由、回调快照和轮询排队。回调可同步 disableInterrupt，必须在锁外执行。
    struct IrqGuard {
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(gIrqLock);
        ~IrqGuard() { IOSimpleLockUnlockEnableInterrupt(gIrqLock, state); }
    };
    static void waitFor(thread_t *serving) {
        thread_t owner;
        while ((owner = __atomic_load_n(serving, __ATOMIC_ACQUIRE)) && owner != current_thread())
            __asm__ volatile("yield" ::: "memory");
    }
    bool valid(int source) const { return source >= 0 && source < (fHost ? kSources : 1); }
    bool hasSecondary() const { return fSrc[1].action || fSrc[2].action; }
    void applyMask() {
        if (gActiveNub == this) armcpu_spi_mask(kIrq, !fSrc[0].enabled || !fSrc[0].action);
    }
    void armPollMs(uint32_t ms) {
        if (gActiveNub != this || gHostNub != this || !hasSecondary()) return;
        uint64_t deadline;
        clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
        thread_call_enter_delayed(__atomic_load_n(&gPollCall, __ATOMIC_ACQUIRE), deadline);
    }
    static void pollSecondary(thread_call_param_t, thread_call_param_t);

    void secondary() {
        thread_t idle = nullptr;
        if (!__atomic_compare_exchange_n(&gServing, &idle, current_thread(), false,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
        for (int s = 1; s < kSources; ++s) {
            Source src;
            {
                IrqGuard guard;
                if (gActiveNub != this) break;
                src = fSrc[s];
            }
            if (src.enabled && src.action) {
                __atomic_fetch_add(&gSecCalls, 1u, __ATOMIC_RELAXED);
                src.action(src.target, src.refcon, this, s);
            }
        }
        __atomic_store_n(&gServing, nullptr, __ATOMIC_RELEASE);
    }

    static void primary(void *) {
        QcomDwc3Nub *self;
        Source src;
        {
            IrqGuard guard;
            self = gActiveNub;
            native_usb_stats[11] = native_usb_stats[11] + 1;
            if (!self || !self->fSrc[0].enabled || !self->fSrc[0].action) {
                armcpu_spi_mask(kIrq, true);
                return;
            }
            __atomic_store_n(&gPrimary, current_thread(), __ATOMIC_RELEASE);
            src = self->fSrc[0];
        }
        src.action(src.target, src.refcon, self, 0);
        if (self->fHost) self->secondary();
        __atomic_store_n(&gPrimary, nullptr, __ATOMIC_RELEASE);
    }
public:
    void setHost() { fHost = true; }
    void stop(IOService *provider) override {
        PMstop();
        IOService::stop(provider);
    }
    static void route(QcomDwc3Nub *nub) {
        thread_call_t poll;
        {
            IrqGuard guard;
            armcpu_spi_mask(kIrq, true);
            gActiveNub = nub;
            gHostNub = nub && nub->fHost ? nub : nullptr;
            if (nub) {
                nub->applyMask();
                nub->armPollMs(4u);
                return;
            }
            poll = __atomic_load_n(&gPollCall, __ATOMIC_ACQUIRE);
        }
        // 断开路由后不能再排队。轮询和物理中断都退出后才可释放 Nub。
        if (poll) thread_call_cancel_wait(poll);
        waitFor(&gPrimary);
    }
    IOReturn getInterruptType(int source, int *type) override {
        if (!valid(source) || !type) return kIOReturnNoInterrupt;
        *type = source == 0 ? kIOInterruptTypeLevel : kIOInterruptTypeEdge;
        return kIOReturnSuccess;
    }
    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        if (!valid(source) || !handler) return kIOReturnNoInterrupt;
        if (source != 0 && !__atomic_load_n(&gPollCall, __ATOMIC_ACQUIRE)) {
            // 与物理 SPI 一样跨插拔复用。ONCE 保证取消时也等待正在执行的回调。
            thread_call_t call = thread_call_allocate_with_options(pollSecondary, nullptr,
                THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
            if (!call) return kIOReturnNoResources;
            thread_call_t empty = nullptr;
            if (!__atomic_compare_exchange_n(&gPollCall, &empty, call, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
                thread_call_free(call);
        }
        if (source == 0 && !__atomic_load_n(&gLineAttached, __ATOMIC_ACQUIRE)) {
            if (armcpu_spi_attach(kIrq, false, primary, nullptr, nullptr, nullptr) != kIOReturnSuccess)
                return kIOReturnNoResources;
            __atomic_store_n(&gLineAttached, true, __ATOMIC_RELEASE);
        }
        IrqGuard guard;
        if (fSrc[source].action) return kIOReturnNoResources;
        fSrc[source] = {handler, owner, context, false};
        gNubReg = gNubReg + 1;
        if (source == 0) applyMask();
        else armPollMs(4u);
        return kIOReturnSuccess;
    }
    IOReturn unregisterInterrupt(int source) override {
        if (!valid(source)) return kIOReturnNoInterrupt;
        {
            IrqGuard guard;
            fSrc[source].enabled = false;
            if (source == 0) applyMask();
            __asm__ volatile("dmb ish" ::: "memory");
            fSrc[source] = {};
        }
        waitFor(source == 0 ? &gPrimary : &gServing);
        return kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int source) override {
        if (!valid(source)) return kIOReturnNoInterrupt;
        IrqGuard guard;
        fSrc[source].enabled = true;
        gNubEn = gNubEn + 1;
        if (source == 0) applyMask();
        return kIOReturnSuccess;
    }
    IOReturn disableInterrupt(int source) override {
        if (!valid(source)) return kIOReturnNoInterrupt;
        IrqGuard guard;
        fSrc[source].enabled = false;
        gNubDis = gNubDis + 1;
        if (source == 0) applyMask();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(QcomDwc3Nub, IOService)

static volatile bool gDeviceStackAllowed = true;

class QcomDwc3Xdci : public AppleUSBXDCI {
    OSDeclareDefaultStructors(QcomDwc3Xdci)
    uint32_t read(uint32_t offset) {
        return (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4];
    }
    void write(uint32_t offset, uint32_t value) {
        (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4] = value;
        barrier();
    }
public:
    bool start(IOService *provider) override {
        uint8_t *self = reinterpret_cast<uint8_t *>(this);
        IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
        if (!map) return false;
        *reinterpret_cast<IOMemoryMap **>(self + 0x448) = map;
        *reinterpret_cast<uint64_t *>(self + 0x450) = map->getVirtualAddress();
        return AppleUSBXDCI::start(provider);
    }
    bool XDCI_KEEP_CONFIGURATIONS() override { return false; }
    bool XDCI_TRANSPORT_ACTIVE() override { return true; }
    uint32_t XDCI_DESIRED_POWER() override { return gDeviceStackAllowed ? AppleUSBXDCI::XDCI_DESIRED_POWER() : 0u; }
    IOReturn XDCI_POWER_ON() override {
        if (!gDeviceStackAllowed) return kIOReturnNotReady;
        native_usb_stats[12] = native_usb_stats[12] + 1;
        vbusOverride(true);
        native_usb_stats[15] = read(0x70c);
        return kIOReturnSuccess;
    }
    IOReturn XDCI_POWER_OFF() override {
        native_usb_stats[13] = native_usb_stats[13] + 1;
        vbusOverride(false);
        return kIOReturnSuccess;
    }
    void XDCI_PARAMETERS() override {
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        fields[0] = 1;
        fields[1] = 0;
        fields[2] = 4;
        fields[3] = 4;
    }
    IOReturn XDCI_CONTROLLER_RESET() override {
        if (!gDeviceStackAllowed) return kIOReturnNotReady;
        const IOReturn result = AppleUSBXDCI::XDCI_CONTROLLER_RESET();
        native_usb_stats[14] = static_cast<uint32_t>(result);
        if (result != kIOReturnSuccess) return result;
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        const uint32_t gctl = read(0x110);
        fields[1] = gctl >> 19;
        // snps,disable-clk-gating (bit 0 = DSBLCLKGTNG) + PRTCAPDIR = Device (2 << 12)
        write(0x110, (gctl & ~(3u << 12)) | (2u << 12) | 1u);
        const uint32_t hw0 = read(0x140), hw6 = read(0x158), hw7 = read(0x15c);
        const uint32_t mdwidth = ((hw0 >> 8) & 0xffu) | (((hw6 >> 8) & 3u) << 8);
        const uint32_t ram2 = hw7 >> 16;
        uint32_t nump = (ram2 * mdwidth / 8u > 40u) ? ((ram2 * mdwidth / 8u - 40u) / 1024u) : 1u;
        fields[2] = nump > 16u ? 16u : (nump ? nump : 1u);
        native_usb_stats[2] = hw0;
        native_usb_stats[3] = read(0x14c);
        native_usb_stats[4] = hw7;
        // snps,dis_u2_susphy_quirk, snps,dis_enblslpm_quirk, snps,dis_u3_susphy
        write(0x200, read(0x200) & ~((1u << 6) | (1u << 8)));
        write(0x2c0, read(0x2c0) & ~(1u << 17));
        if (!__atomic_load_n(&gSuperSpeed, __ATOMIC_ACQUIRE)) write(0x700, read(0x700) & ~7u); // High Speed fallback
        native_usb_stats[16] = read(0x700);
        native_usb_stats[17] = read(0x110);
        native_usb_stats[18] = read(0x200);
        return result;
    }
    IOReturn cable(bool connected) { return changePowerStateTo(connected ? 4 : 0); }
    uint32_t XDCI_PERIODIC_USAGE() override {
        return *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x58c) != 0;
    }
    void XDCI_PERIODIC_SET(uint32_t) override {}
};
OSDefineMetaClassAndStructors(QcomDwc3Xdci, AppleUSBXDCI)

class QcomDwc3Xhci : public AppleUSBXHCI {
    OSDeclareDefaultStructors(QcomDwc3Xhci)
public:
    uint32_t XHCI_DESIRED_POWER() override { return 3u; } // kPowerStateOn
    // DWC3 读低再读高，写高再写低，避免提交低位时仍带着旧的高 32 位 DMA 地址。
    uint64_t XHCI_READ64(void *base, uint32_t offset) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        const uint64_t low = at[0];
        return low | (static_cast<uint64_t>(at[1]) << 32);
    }
    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        at[1] = static_cast<uint32_t>(value >> 32);
        barrier();
        at[0] = static_cast<uint32_t>(value);
        barrier();
    }
};
OSDefineMetaClassAndStructors(QcomDwc3Xhci, AppleUSBXHCI)

namespace {
bool bringUp() {
    stage(1);
    Region scratch = {};
    if (!mapRegion(gGcc, kGcc, 0x1f0000) ||
        !mapRegion(gTcsrMap, kTcsr, 0x1000) ||
        !mapRegion(gPhy, kPhy, 0x1000) ||
        !mapRegion(scratch, kQscratch & ~0xfffULL, 0x1000)) {
        if (scratch.map) scratch.map->release();
        stage(-1);
        return false;
    }
    scratch.va += (kQscratch & 0xfffu) / 4u;
    stage(2);
    if (!powerRails()) { scratch.map->release(); stage(-2); return false; }
    stage(3);
    if (!gdsc(0x50018, 6) || !gdsc(0x39004, 5)) { scratch.map->release(); stage(-3); return false; }
    stage(4);
    if (!clocksAndResets()) { scratch.map->release(); stage(-4); return false; }
    {
        // 仅在电源轨、GDSC 与 USB 主时钟完全就绪后，在 QmpGuard 下统一发布 gScratch 与就绪标志，
        // 防止并发 DP 初始化在 USB 控制器未上电时提前访问 QSCRATCH 或 GCC USB3 时钟寄存器。
        QmpGuard qmpGuard;
        gScratch = scratch;
        __atomic_store_n(&gUsbClocksReady, true, __ATOMIC_RELEASE);
    }
    stage(5);
    if (!smmuIdentity()) { stage(-5); return false; }
    stage(6);
    if (!repeater(true, false, true)) { stage(-6); return false; }
    stage(7);
    phyInit();
    IOSleep(2);
    {
        QmpGuard qmpGuard;
        const int ori = __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE);
        const bool ss = qmpInitLocked(ori >= 0, ori == 1);
        __atomic_store_n(&gSuperSpeed, ss, __ATOMIC_RELEASE);
        if (!ss) selectUtmiClockLocked();
    }
    stage(8);
    Region window = {};
    if (!mapRegion(window, kAppleWindow, 0x1000)) { stage(-8); return false; }
    const uint32_t id = window.va[0x120 / 4];
    native_usb_stats[1] = id;
    window.map->release();
    if ((id & 0xffff0000u) != 0x55330000u &&
        (id & 0xffff0000u) != 0x33310000u &&
        (id & 0xffff0000u) != 0x33320000u) {
        stage(-9);
        return false;
    }
    stage(9);
    return true;
}
} // namespace

static QcomDwc3Xdci *gController = nullptr;
static int gVbusOn = -1;
static int gOtgHint = 0;
static QcomUcsi gUcsi{};
// Published only by the UCSI owner. An unknown port is never idle for M1.
static bool gM1Detached = false;
enum Role { kRoleNone = 0, kRoleDevice = 1, kRoleHost = 2 };
static IOLock *gRoleLock = nullptr;
static int gRoleWanted = kRoleNone, gRoleApplied = kRoleNone, gCoreRole = kRoleDevice;
static int gRoleOverride = 0; // 0=auto(UCSI/VBUS), 1=force device, 2=force host, 3=force none
static QcomDwc3Nub *gDeviceNub = nullptr;
static QcomDwc3Xhci *gHost = nullptr;
static bool gAudioAccAttached = false;

extern "C" void opd2404_audio_usb_headset_notify(bool connected, uint8_t orientation) __attribute__((weak_import));

// A new UCSI connection can select the same role as the previous one.
static uint32_t gRoleEpoch;
enum PortRefresh : uint32_t { kCurrent, kNeedStatus, kReadingStatus, kAckingStatus };
static uint32_t gRefresh;
static bool gConnectionChanging;

static bool usbClocksReady() {
    if (!gGcc.va || !gTcsrMap.va) return false;
    // Do not reset the shared PHY to test it. Check the same power domains,
    // branches and clock references that bringUp() enabled.
    constexpr uint32_t domains[] = {0x39004u, 0x50018u};
    for (uint32_t off : domains) {
        const uint32_t state = gGcc.va[off / 4];
        if ((state & 0x80000001u) != 0x80000000u) return false;
    }
    constexpr uint32_t branches[] = {0x39088u, 0x39018u, 0x3908cu, 0x39024u, 0x39028u};
    for (uint32_t off : branches) {
        if ((gGcc.va[off / 4] & 0x80000001u) != 1u) return false;
    }
    constexpr uint32_t refs[] = {0x108u, 0x118u};
    for (uint32_t off : refs) {
        const uint32_t ref = gTcsrMap.va[off / 4];
        if (ref == UINT32_MAX || !(ref & 1u)) return false;
    }
    return true;
}

extern "C" bool opd2404_usb_port_ready() {
    return !opd2404_system_sleep_in_progress() &&
           !__atomic_load_n(&gUsbBlocked, __ATOMIC_SEQ_CST) &&
           !__atomic_load_n(&gConnectionChanging, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&gRefresh, __ATOMIC_ACQUIRE) == kCurrent;
}

extern "C" bool opd2404_usb_sleep_ready() {
    return __atomic_load_n(&gUsbBlocked, __ATOMIC_SEQ_CST) &&
           !__atomic_load_n(&gUsbUsers, __ATOMIC_SEQ_CST) &&
           __atomic_load_n(&gRoleWanted, __ATOMIC_ACQUIRE) == kRoleNone &&
           __atomic_load_n(&gRoleApplied, __ATOMIC_ACQUIRE) == kRoleNone;
}

extern "C" bool opd2404_usb_system_sleep(bool sleep) {
    if (sleep) {
        __atomic_store_n(&gUsbBlocked, true, __ATOMIC_SEQ_CST);
        // No xHCI/xDCI suspend contract yet. Never collapse a live controller.
        return opd2404_usb_sleep_ready();
    }
    if (gRoleLock) {
        unsigned i = 0;
        while (!usbClocksReady()) {
            if (++i >= 100) return false;
            IOSleep(1);
        }
        // Only require a UCSI connector refresh when UCSI is initialized and healthy;
        // if UCSI never started or died (e.g. ADSP SSR), do not permanently lock USB/DP.
        if (gUcsi.buffer_bytes && gUcsi.state != kUcsiFailed) {
            __atomic_store_n(&gRefresh, kNeedStatus, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&gRefresh, kCurrent, __ATOMIC_RELEASE);
        }
    }
    __atomic_store_n(&gUsbBlocked, false, __ATOMIC_SEQ_CST);
    return true;
}

static bool roleCurrent(int role, uint32_t epoch) {
    return opd2404_usb_port_ready() &&
           epoch == __atomic_load_n(&gRoleEpoch, __ATOMIC_ACQUIRE) &&
           role == __atomic_load_n(&gRoleWanted, __ATOMIC_ACQUIRE) && usbClocksReady();
}

static void wantRole(int role) {
    if (!gRoleLock) return;
    IOLockLock(gRoleLock);
    if (role != gRoleWanted) __atomic_add_fetch(&gRoleEpoch, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gRoleWanted, role, __ATOMIC_RELEASE);
    IOLockWakeup(gRoleLock, &gRoleWanted, false);
    IOLockUnlock(gRoleLock);
}

static int autoRole(bool valid, uint32_t status, bool boost, bool vbus) {
    if (!valid || !(status & (1u << 19))) return boost ? kRoleHost : (!valid && vbus ? kRoleDevice : kRoleNone);
    const unsigned partner = status >> 29;
    const bool source = (status & (1u << 20)) != 0;
    if (partner == kUcsiPartnerUfp || partner == kUcsiPartnerCableUfp)
        return (source ? boost : vbus) ? kRoleHost : kRoleNone;
    if (partner == kUcsiPartnerDfp && (status & (1u << 21))) return kRoleDevice;
    return !partner && source && boost ? kRoleHost : kRoleNone;
}

static void cableChanged() {
    const int ov = __atomic_load_n(&gRoleOverride, __ATOMIC_ACQUIRE);
    if (ov == 1) { wantRole(kRoleDevice); return; }
    if (ov == 2) { wantRole(kRoleHost);   return; }
    if (ov == 3) { wantRole(kRoleNone);   return; }

    const int otg = __atomic_load_n(&gOtgHint, __ATOMIC_ACQUIRE);
    const bool audioAcc = gUcsi.status_valid && gUcsi.connected && gUcsi.partner == 6;
    const int role = autoRole(gUcsi.status_valid, gUcsi.status, otg > 0, gVbusOn > 0);
    if (audioAcc != gAudioAccAttached) {
        gAudioAccAttached = audioAcc;
        if (opd2404_audio_usb_headset_notify)
            opd2404_audio_usb_headset_notify(audioAcc, 0u);
    }
    wantRole(role);
}

static void forceHostThread(void *seconds, wait_result_t) {
    IOSleep(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(seconds)) * 1000u);
    __atomic_store_n(&gRoleOverride, 2, __ATOMIC_RELEASE);
    cableChanged();
    unsigned back = 0;
    if (PE_parse_boot_argn("usb-back", &back, sizeof(back)) && back) {
        IOSleep(back * 1000u);
        __atomic_store_n(&gRoleOverride, 0, __ATOMIC_RELEASE);
        cableChanged();
    }
    thread_terminate(current_thread());
}

// Manually attached nubs may never receive stop(), including partial PM registration.
static void retireNub(QcomDwc3Nub *nub) {
    if (!nub) return;
    if (gActiveNub == nub) QcomDwc3Nub::route(nullptr);
    nub->PMstop();
    if (nub->getProvider()) nub->terminate(kIOServiceSynchronous);
    nub->release();
}

static void leaveRole(int role) {
    if (role == kRoleDevice && gController) {
        IOService::getResourceService()->removeProperty("AppleUSBCableType");
        const uint32_t before = native_usb_stats[13];
        native_usb_stats[20] = static_cast<uint32_t>(gController->cable(false));
        for (unsigned i = 0; i < 15 && native_usb_stats[13] == before; ++i) IOSleep(10);
        if (native_usb_stats[13] == before && native_usb_stats[12] > native_usb_stats[13]) {
            (void)gController->powerStateWillChangeTo(0, 0, gController);
            native_usb_stats[20] = static_cast<uint32_t>(gController->setPowerState(0, gController));
            (void)gController->powerStateDidChangeTo(0, 0, gController);
        }
    } else if (role == kRoleHost && gHostNub) {
        __atomic_store_n(&gHost, nullptr, __ATOMIC_RELEASE);
        retireNub(gHostNub);
        gHostPortsPowered = 0;
        gHostHubsPowered = 0;
        gHostDevsPowered = 0;
        gHostClassPowered = 0;
        gHostDevIdCount = 0;
    }
}

static bool setCoreRole(int role) {
    if (role == kRoleHost) {
        vbusOverride(false);
        if (!opd2404_wcd_usb_host()) { gHostFault = 1; return false; }
    }
    if (!repeater(true, role == kRoleHost)) { gHostFault = 2; return false; }
    if (gCoreRole == role) {
        gDeviceStackAllowed = role == kRoleDevice;
        return true;
    }
    volatile uint32_t *gctl = gGlobals.va + 0x110 / 4;
    const uint32_t id = native_usb_stats[1];
    gDwc3Ver = gGlobals.va[0x1a0 / 4];
    QcomDwc3Nub::route(nullptr);
    // Mainline Linux __dwc3_set_mode(): only assert GCTL.CORESOFTRESET on DWC3 or DWC31 < 1.90a.
    // On DWC31 >= 1.90a (SM8650), switch PRTCAPDIR directly without CORESOFTRESET.
    const bool isDwc3 = (id & 0xffff0000u) == 0x55330000u;
    const bool isDwc31Prior190a = ((id & 0xffff0000u) == 0x33310000u) && (gDwc3Ver < 0x31393061u);
    if (isDwc3 || isDwc31Prior190a) {
        *gctl = *gctl | (1u << 11);
        barrier();
        IOSleep(100);
        *gctl = *gctl & ~(1u << 11);
        barrier();
    }
    // OPD2404 DTS: snps,disable-clk-gating (GCTL bit 0 = DSBLCLKGTNG)
    *gctl = (*gctl & ~(3u << 12)) | ((role == kRoleHost ? 1u : 2u) << 12) | 1u;
    barrier();
    gGlobals.va[0x200 / 4] = gGlobals.va[0x200 / 4] & ~((1u << 6) | (1u << 8));
    gGlobals.va[0x2c0 / 4] = gGlobals.va[0x2c0 / 4] & ~(1u << 17);
    barrier();
    gCoreRole = role;
    gDeviceStackAllowed = (role == kRoleDevice);
    return true;
}

static void followOrientation() {
    QmpGuard qmpGuard;
    const int ori = __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE);
    // If DisplayPort already owns the QMP combo PHY, PadDp::phyEnsureComDpMode() already
    // configured kComTypecCtrl orientation & kComPhyModeCtrl; do not tear down the combo PHY.
    if (&opd2404_dp_phy_active && opd2404_dp_phy_active()) return;
    const uint32_t reverse = ori < 0 ? 2u : uint32_t(ori == 1);
    if (__atomic_load_n(&gSuperSpeed, __ATOMIC_ACQUIRE) && reverse != native_usb_stats[34]) {
        const bool ss = qmpInitLocked(ori >= 0, ori == 1);
        __atomic_store_n(&gSuperSpeed, ss, __ATOMIC_RELEASE);
        ++gQmpReinitCount;
        if (!ss) selectUtmiClockLocked();
    }
}

static bool attachNubPower(QcomDwc3Nub *nub) {
    static IOPMPowerState kStates[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    IOService *platform = IOService::getPlatform();
    if (!nub || !platform || !IOService::getPMRootDomain()) return false;
    nub->PMinit();
    platform->joinPMtree(nub);
    return nub->registerPowerDriver(nub, kStates, 2) == kIOReturnSuccess &&
           nub->changePowerStateTo(1) == kIOReturnSuccess;
}

static bool hostDomainOn() {
    auto *root = IOService::getPMRootDomain();
    return __atomic_load_n(&gRoleWanted, __ATOMIC_ACQUIRE) == kRoleHost &&
           !opd2404_system_sleep_in_progress() && root && root->getPowerState() &&
           (root->currentCapability() & kIOPMPowerOn);
}

// PM runs on a different work loop. Compare identity only, never dereference a retiring host.
extern "C" bool opd2404_pm_usb_host_active(const IOService *provider) {
    return provider && provider == __atomic_load_n(&gHost, __ATOMIC_ACQUIRE) && hostDomainOn();
}

// 26C62 marks the controller/port (3) and device (2) usable in their on states.
// IOPM owns the callbacks and acknowledgements. A queued request is still pending.
static bool powerHostChild(IOService *svc, unsigned long target, bool rootPort = false) {
    if (!target || svc->isInactive() || !hostDomainOn()) return false;
    const auto state = svc->getPowerState();
    if (state >= target && (svc->currentCapability() & kIOPMDeviceUsable)) {
        if (svc->getProperty("OPD2404PowerPending")) svc->removeProperty("OPD2404PowerPending");
        if (svc->getProperty("OPD2404PowerError")) svc->removeProperty("OPD2404PowerError");
        return true;
    }
    // A queued request can still read back as 0/0. Re-arm only after usable power.
    if (state || svc->getDesiredPowerState() || svc->getProperty("OPD2404PowerPending") ||
        !svc->setProperty("OPD2404PowerPending", true)) return false;
    // A root port needs a Device vote (also expires a stale override ceiling),
    // not a permanent Driver vote that PowerOverrideOn ignores.
    const auto rc = rootPort ? svc->makeUsable() : svc->changePowerStateTo(target);
    if (rc != kIOReturnSuccess) {
        svc->removeProperty("OPD2404PowerPending");
        ++gHostPmErrors;
        gHostFault = 5;
        svc->setProperty("OPD2404PowerError", uint32_t(rc), 32);
    } else {
        ++gHostPowerRequests;
    }
    return false;
}

static void setHostProperties(IOService *service);

static void walkHostTreePower(IOService *parent, unsigned depth,
                              uint32_t &ports, uint32_t &hubs, uint32_t &devs, uint32_t &clsPm,
                              uint32_t *devIds, uint32_t &devIdCount) {
    if (!parent || depth > 16u) return;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return;
    while (OSObject *obj = it->getNextObject()) {
        IOService *svc = OSDynamicCast(IOService, obj);
        if (!svc || svc->isInactive() || svc->metaCast("IOUserClient")) continue;

        const bool hasPm = (svc->getProperty("IOPowerManagement") != nullptr);
        if (svc->metaCast("AppleUSBHostPort")) {
            if (!depth) setHostProperties(svc);
            if (hasPm && powerHostChild(svc, 3, !depth)) ++ports;
        } else if (svc->metaCast("IOUSBHostDevice")) {
            if (hasPm && powerHostChild(svc, 2)) ++devs;
            if (devIdCount < 8u) {
                OSNumber *v = OSDynamicCast(OSNumber, svc->getProperty("idVendor"));
                OSNumber *p = OSDynamicCast(OSNumber, svc->getProperty("idProduct"));
                if (v && p) {
                    devIds[devIdCount++] = (v->unsigned32BitValue() << 16) | (p->unsigned32BitValue() & 0xffffu);
                }
            }
        } else if (hasPm && (svc->currentCapability() & kIOPMDeviceUsable)) {
            if (svc->metaCast("AppleUSBHub") || svc->metaCast("AppleUSBHostHub")) ++hubs;
            else ++clsPm;
        }
        walkHostTreePower(svc, depth + 1u, ports, hubs, devs, clsPm, devIds, devIdCount);
    }
    it->release();
}

static void ensureHostTreePower(QcomDwc3Xhci *host) {
    if (!host) return;
    uint32_t ports = 0, hubs = 0, devs = 0, clsPm = 0, ids[8] = {}, idCount = 0;
    walkHostTreePower(host, 0, ports, hubs, devs, clsPm, ids, idCount);
    host->setProperty("OPD2404PoweredPorts", ports, 32);
    host->setProperty("OPD2404PoweredHubs", hubs, 32);
    host->setProperty("OPD2404PowerErrors", gHostPmErrors, 32);
    host->setProperty("OPD2404HostFault", gHostFault, 32);
    gHostPortsPowered = ports;
    gHostHubsPowered = hubs;
    gHostDevsPowered = devs;
    gHostClassPowered = clsPm;
    for (uint32_t i = 0; i < idCount; ++i) gHostDevIds[i] = ids[i];
    gHostDevIdCount = idCount;
    native_usb_stats[52] = devs;
    if (idCount > 0) native_usb_stats[53] = ids[idCount - 1u];
}

static void hostStats();

// 仅向本端口分配标准总线电流，沿用系统已声明的较低限额。
static uint32_t hostBudget() {
    uint32_t ma = __atomic_load_n(&gSuperSpeed, __ATOMIC_ACQUIRE) ? 900u : 500u;
    gHostResources = false;
    OSDictionary *match = IOService::serviceMatching("AppleUSBHostResources");
    OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (it) {
        while (auto *obj = it->getNextObject()) {
            auto *svc = OSDynamicCast(IOService, obj);
            if (!svc || svc->isInactive()) continue;
            gHostResources = true;
            const char *keys[] = {"kUSBWakePortCurrentLimit", "kUSBWakePowerSupply"};
            for (const char *key : keys) {
                OSObject *value = svc->copyProperty(key);
                auto *limit = OSDynamicCast(OSNumber, value);
                if (limit && limit->unsigned32BitValue() < ma) ma = limit->unsigned32BitValue();
                OSSafeReleaseNULL(value);
            }
        }
        it->release();
    }
    return ma;
}

static void setHostProperties(IOService *service) {
    // 本板没有 Apple IOPort 控制器。注入 port-type 和 port-number 会让 AppleUSBHostPort
    // 的 _portMatchingNotifier 一直等待匹配，触发传输限制并默认拒绝设备识别。
    auto cap = [service](const char *key, uint32_t ma) {
        OSObject *value = service->copyProperty(key);
        auto *limit = OSDynamicCast(OSNumber, value);
        if (!value || (limit && limit->unsigned64BitValue() > ma)) service->setProperty(key, ma, 32);
        OSSafeReleaseNULL(value);
    };
    cap("kUSBWakePortCurrentLimit", gHostBudgetMa);
    cap("kUSBWakePowerSupply", gHostBudgetMa);
    cap("kUSBWakeExtraCurrentLimit", 0);
    cap("kUSBSleepPortCurrentLimit", 0);
    cap("kUSBSleepPowerSupply", 0);
}

static bool gHostDriverReady;

void QcomDwc3Nub::pollSecondary(thread_call_param_t, thread_call_param_t) {
    QcomDwc3Nub *self;
    uint32_t irqs;
    {
        IrqGuard guard;
        self = gActiveNub;
        if (!self || self != gHostNub || !self->hasSecondary()) return;
        irqs = native_usb_stats[11];
    }
    if (hostDomainOn()) {
        __atomic_fetch_add(&gPolls, 1u, __ATOMIC_RELAXED);
        const uint32_t rts = xhciRuntimeOffset();
        const uint32_t iman1 = rts ? gXhciRegs.va[(rts + 0x40u) / 4] : 0;
        const uint32_t iman2 = rts ? gXhciRegs.va[(rts + 0x60u) / 4] : 0;
        __atomic_store_n(&gXhciIman1, iman1, __ATOMIC_RELAXED);
        __atomic_store_n(&gXhciIman2, iman2, __ATOMIC_RELAXED);
        if (irqs != self->fSeenIrqs || ((iman1 | iman2) & 1u))
            clock_interval_to_deadline(250u, kMillisecondScale, &self->fBusyUntil);
        self->fSeenIrqs = irqs;
        // IP 只决定轮询间隔。完成事件可能已清 IP，仍交给驱动检查事件环。
        const boolean_t was = ml_set_interrupts_enabled(FALSE);
        self->secondary();
        ml_set_interrupts_enabled(was);
    }
    IrqGuard guard;
    self->armPollMs(mach_absolute_time() < self->fBusyUntil ? 4u : 20u);
}

static void enterHost() {
    if (!gHostDriverReady) { gHostFault = 6; return; }
    gHostBudgetMa = hostBudget();
    if (!gHostBudgetMa) { gHostFault = 3; return; }
    QcomDwc3Nub *nub = OSTypeAlloc(QcomDwc3Nub);
    IODeviceMemory *range = IODeviceMemory::withRange(kCore, 0x8000);
    const OSObject *rangeObj = range;
    OSArray *ranges = range ? OSArray::withObjects(&rangeObj, 1) : nullptr;
    OSData *zero = OSData::withBytes("\0\0\0\0", 4);
    bool done = false;
    if (nub && !nub->init()) OSSafeReleaseNULL(nub);
    if (nub && ranges && zero) {
        nub->setHost();
        nub->setDeviceMemory(ranges);
        nub->setName("usb-host0");
        nub->setProperty("bus-number", zero);
        setHostProperties(nub);
        if (nub->attach(IOService::getPlatform()) && attachNubPower(nub)) {
            nub->registerService();
            QcomDwc3Nub::route(nub);
            QcomDwc3Xhci *host = OSTypeAlloc(QcomDwc3Xhci);
            if (host && host->init() && host->attach(nub)) {
                setHostProperties(host);
                // start() can synchronously publish root ports and register their PM drivers.
                __atomic_store_n(&gHost, host, __ATOMIC_RELEASE);
                done = host->start(nub);
                if (!done) {
                    __atomic_store_n(&gHost, nullptr, __ATOMIC_RELEASE);
                    QcomDwc3Nub::route(nullptr);
                    host->detach(nub);
                } else {
                    if (hostDomainOn() && powerHostChild(host, 3)) ensureHostTreePower(host);
                }
            }
            OSSafeReleaseNULL(host);
        }
    }
    native_usb_stats[46] = (native_usb_stats[46] & 0xffff0000u) | (done ? 1u : 2u);
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(range);
    OSSafeReleaseNULL(zero);
    if (!done) {
        gHostFault = 4;
        retireNub(nub);
    }
}

static bool enterRole(int role, uint32_t epoch) {
    if (role == kRoleNone) return true;
    if (!roleCurrent(role, epoch)) return false;
    gHostFault = 0;
    if (role == kRoleHost && __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE) < 0) {
        // Give Altmode/CC orientation up to 300 ms to settle before QMP init & xHCI bring-up.
        for (unsigned w = 0; w < 15 && __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE) < 0; ++w) {
            IOSleep(20);
        }
    }
    if (!roleCurrent(role, epoch)) return false;
    followOrientation();
    if (!roleCurrent(role, epoch) || !setCoreRole(role) || !roleCurrent(role, epoch)) return false;
    if (role == kRoleHost) {
        enterHost();
        return gHostNub != nullptr;
    } else if (gController) {
        QcomDwc3Nub::route(gDeviceNub);
        IOService::getResourceService()->setProperty("AppleUSBCableType", "USBHost");
        const uint32_t before = native_usb_stats[12];
        native_usb_stats[20] = static_cast<uint32_t>(gController->cable(true));
        for (unsigned w = 0; w < 15 && native_usb_stats[12] == before; ++w) IOSleep(10);
        if (native_usb_stats[12] == before) {
            (void)gController->powerStateWillChangeTo(kIOPMPowerOn, 4, gController);
            native_usb_stats[20] = static_cast<uint32_t>(gController->setPowerState(4, gController));
            (void)gController->powerStateDidChangeTo(kIOPMPowerOn, 4, gController);
            gXdciPowerForced++;
        }
    }
    return gController != nullptr;
}

static unsigned hostRetryMs(unsigned failures) {
    if (!failures) return 1000;
    return 1000u << (failures < 5 ? failures - 1 : 4);
}

static void maintainHostPower(unsigned &retries, uint64_t &deadline) {
    if (!hostDomainOn()) return;
    if (gHostFault == 5) {
        if (retries >= 3) return;
        if (!deadline) clock_interval_to_deadline(250, kMillisecondScale, &deadline);
        if (mach_absolute_time() < deadline) return;
        clock_interval_to_deadline(500u << retries++, kMillisecondScale, &deadline);
        gHostFault = 0;
    }
    if (!powerHostChild(gHost, 3)) return;
    ensureHostTreePower(gHost);
    if (!gHostFault) { retries = 0; deadline = 0; }
}

static void hostStats() {
    if (gHost && (gHostFault == 5 || !hostDomainOn() || gHost->getPowerState() < 3)) {
        gHost->setProperty("OPD2404HostFault", gHostFault, 32);
        return;
    }
    if (gCoreRole != kRoleHost || !gXhciRegs.va) return;
    const uint32_t cap = gXhciRegs.va[0];
    const volatile uint32_t *op = gXhciRegs.va + (cap & 0xffu) / 4;
    native_usb_stats[47] = op[0];
    native_usb_stats[48] = op[1];
    native_usb_stats[49] = op[0x400 / 4];
    native_usb_stats[50] = op[0x410 / 4];
    native_usb_stats[51] = gXhciRegs.va[1];
    if (gHost) {
        // 只读两个根端口的 PORTSC.PP，保留控制器驱动对变化位的所有权。
        const uint32_t ports = native_usb_stats[51] >> 24;
        uint32_t mask = 0;
        for (unsigned i = 0; i < ports && i < 2; ++i)
            if (native_usb_stats[49+i] & (1u << 9)) mask |= 1u << i;
        gHost->setProperty("OPD2404RootPortPowerMask", mask, 32);
        gHost->setProperty("OPD2404HostFault", gHostFault, 32);
    }
    gXhciPagesize = op[0x08 / 4];
    gXhciHcc1     = gXhciRegs.va[0x10 / 4];
    gXhciCrcr     = static_cast<uint64_t>(op[0x18 / 4]) | (static_cast<uint64_t>(op[0x1c / 4]) << 32);
    gXhciDcbaap   = static_cast<uint64_t>(op[0x30 / 4]) | (static_cast<uint64_t>(op[0x34 / 4]) << 32);
    gXhciDbOff    = gXhciRegs.va[0x14 / 4] & ~3u;
    gXhciRtsOff   = xhciRuntimeOffset();
    if (gXhciRtsOff) {
        const volatile uint32_t *ir0 = gXhciRegs.va + (gXhciRtsOff + 0x20u) / 4;
        gXhciIman   = ir0[0];
        gXhciErstsz = ir0[2];
        gXhciErstba = static_cast<uint64_t>(ir0[4]) | (static_cast<uint64_t>(ir0[5]) << 32);
        gXhciErdp   = static_cast<uint64_t>(ir0[6]) | (static_cast<uint64_t>(ir0[7]) << 32);
    }
    if (gHost) {
        native_usb_stats[46] = (native_usb_stats[46] & 0xffff00ffu) | (static_cast<uint32_t>(gHost->getPowerState()) << 8);
    }
}

static void roleThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "caihong-usb-role");
    unsigned failures = 0, powerRetries = 0;
    uint32_t appliedEpoch = 0;
    uint64_t nextPower = 0;
    for (;;) {
        IOLockLock(gRoleLock);
        while (gRoleWanted == gRoleApplied &&
               (gRoleApplied == kRoleNone || appliedEpoch == __atomic_load_n(&gRoleEpoch, __ATOMIC_ACQUIRE))) {
            if (gRoleApplied != kRoleHost) {
                IOLockSleep(gRoleLock, &gRoleWanted, THREAD_UNINT);
            } else {
                uint64_t deadline;
                clock_interval_to_deadline(250, kMillisecondScale, &deadline);
                IOLockSleepDeadline(gRoleLock, &gRoleWanted, deadline, THREAD_UNINT);
                if (gRoleWanted != kRoleHost || appliedEpoch != __atomic_load_n(&gRoleEpoch, __ATOMIC_ACQUIRE)) break;
                IOLockUnlock(gRoleLock);
                UsbPhyAccess access;
                if (!access.allowed() || !opd2404_usb_port_ready() || !usbClocksReady()) {
                    IOLockLock(gRoleLock);
                    continue;
                }
                // If CC/Altmode orientation arrived after Host mode started and SuperSpeed port
                // has not trained yet (CCS == 0), re-orient the QMP PHY so USB 3.x works either way.
                const int ori = __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE);
                if (hostDomainOn() && ori >= 0 && __atomic_load_n(&gSuperSpeed, __ATOMIC_ACQUIRE) &&
                    static_cast<uint32_t>(ori == 1 ? 1u : 0u) != native_usb_stats[34] &&
                    (native_usb_stats[50] & 1u) == 0u) {
                    followOrientation();
                }
                if (gHost) maintainHostPower(powerRetries, nextPower);
                hostStats();
                IOLockLock(gRoleLock);
            }
        }
        const int role = gRoleWanted;
        const uint32_t epoch = __atomic_load_n(&gRoleEpoch, __ATOMIC_ACQUIRE);
        IOLockUnlock(gRoleLock);
        bool enterOk = false;
        bool admitted = false;
        {
            UsbPhyAccess access;
            if (access.allowed() && roleCurrent(role, epoch)) {
                admitted = true;
                if (role == kRoleHost) gDeviceStackAllowed = false;
                leaveRole(gRoleApplied);
                __atomic_store_n(&gRoleApplied, kRoleNone, __ATOMIC_RELEASE);
                if (role == kRoleNone) {
                    __atomic_store_n(&gOrientation, -1, __ATOMIC_RELEASE);
                }
                enterOk = enterRole(role, epoch);
            }
        }
        if (!admitted) {
            IOSleep(50);
            continue;
        }
        if (!enterOk) {
            if (role != kRoleHost) failures = 0;
            else if (failures < 0xffffffffu) ++failures;
            const unsigned delay = hostRetryMs(failures);
            if (!failures || !(failures & (failures - 1)))
                IOLog("OPD2404 USB role=%d power_error=%u rep=%#x retry_ms=%u\n",
                      role, gHostFault, native_usb_stats[8], delay);
            uint64_t deadline;
            clock_interval_to_deadline(delay, kMillisecondScale, &deadline);
            IOLockLock(gRoleLock);
            while (gRoleWanted == role && epoch == __atomic_load_n(&gRoleEpoch, __ATOMIC_ACQUIRE) &&
                   !opd2404_system_sleep_in_progress() && mach_absolute_time() < deadline)
                IOLockSleepDeadline(gRoleLock, &gRoleWanted, deadline, THREAD_UNINT);
            if (gRoleWanted != role) failures = 0;
            IOLockUnlock(gRoleLock);
            continue;
        }
        failures = powerRetries = 0;
        nextPower = 0;
        appliedEpoch = epoch;
        __atomic_store_n(&gRoleApplied, role, __ATOMIC_RELEASE);
        if (role == kRoleHost) hostStats();
        native_usb_stats[44] = static_cast<uint32_t>(role) |
                               (static_cast<uint32_t>(gRoleWanted) << 8) |
                               (static_cast<uint32_t>(gCoreRole) << 16);
        native_usb_stats[45] = native_usb_stats[45] + 1;
        native_usb_stats[35] = ((native_usb_stats[35] & 0xffffu) + 1u) | (static_cast<uint32_t>(role == kRoleDevice) << 16);
    }
}

extern "C" void qcom_dwc3_vbus(int online) {
    __atomic_store_n(&gVbusOn, (online != 0) ? 1 : 0, __ATOMIC_RELEASE);
    cableChanged();
}

extern "C" void qcom_dwc3_otg_hint(int online) {
    __atomic_store_n(&gOtgHint, (online != 0) ? 1 : 0, __ATOMIC_RELEASE);
    cableChanged();
}

extern "C" void qcom_dwc3_altmode(uint16_t svid, uint8_t, uint8_t, uint8_t,
                                  uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
    __atomic_store_n(&gAltmodeLastSvid, static_cast<uint32_t>(svid), __ATOMIC_RELAXED);
    gAltmodeW[0] = w0;
    gAltmodeW[1] = w1;
    gAltmodeW[2] = w2;
    gAltmodeW[3] = w3;
}

extern "C" void qcom_qmp_set_dp_mode(bool dpActive, bool fourLane, bool reverse) {
    UsbPhyAccess access;
    if (!access.allowed()) return;
    QmpGuard qmpGuard;
    // 4-lane DisplayPort (mode=2) dedicates all four QMP lanes to DP and stops the
    // QMP USB3 PCS PIPE clock. Switch DWC3 QSCRATCH to UTMI-as-PIPE BEFORE switching
    // QMP COM mode so USB 2.0 hubs/peripherals stay alive and xHCI HCRST/CNR never hangs.
    if (dpActive && fourLane) {
        selectUtmiClockLocked();
        __atomic_store_n(&gSuperSpeed, false, __ATOMIC_RELEASE);
    }
    Region phy = {};
    if (!mapRegion(phy, kQmpPhy, 0x3000)) return;
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(phy.va);
    auto rd = [&](uint32_t o) -> uint32_t { return *reinterpret_cast<volatile uint32_t *>(base + o); };
    auto wr = [&](uint32_t o, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(base + o) = v; barrier(); };
    wr(kPadQmpComPower, rd(kPadQmpComPower) | 1u);
    if (dpActive) {
        wr(kPadQmpComTypec, (1u << 1) | (reverse ? 1u : 0u));
        native_usb_stats[34] = reverse ? 1u : 0u;
    }
    const uint32_t mode = dpActive ? (fourLane ? 2u : 3u) : 1u;
    wr(kPadQmpComMode, mode);
    const uint32_t clr = dpActive ? (fourLane ? 0x3u : 0xfu) : 0xcu;
    wr(kPadQmpComResetOvrd, rd(kPadQmpComResetOvrd) & ~clr);
    wr(kPadQmpComSwi, rd(kPadQmpComSwi) & ~3u);
    wr(kPadQmpComReset, rd(kPadQmpComReset) & ~1u);
    bool usb3Ready = (rd(kPadQmpStatus) & (1u << 6)) == 0u;
    phy.map->release();

    const bool usbReady = gGcc.va && __atomic_load_n(&gUsbClocksReady, __ATOMIC_ACQUIRE);
    bool reinitDone = false;
    if (__atomic_load_n(&gUtmiPipeSelected, __ATOMIC_ACQUIRE)) {
        if (!dpActive && usbReady && !(&opd2404_dp_phy_active && opd2404_dp_phy_active())) {
            const int ori = __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE);
            const bool ss = qmpInitLocked(ori >= 0, ori == 1);
            reinitDone = true;
            __atomic_store_n(&gSuperSpeed, ss, __ATOMIC_RELEASE);
            if (ss) selectPipeClockLocked();
        } else if (dpActive && !fourLane) {
            // 从 4-lane DP 切回 2-lane DP+USB3 时 USB3 PCS 先前已被关闭，须先确认或重建 USB3 PCS，
            // 重建成功后以新的 PHY 就绪状态刷新 usb3Ready，严禁在 gSuperSpeed==false 时切回死的 PIPE 时钟。
            bool ss = __atomic_load_n(&gSuperSpeed, __ATOMIC_ACQUIRE);
            if (!ss && usbReady) {
                const int ori = __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE);
                ss = qmpInitLocked(ori >= 0, ori == 1);
                usb3Ready = ss;
                __atomic_store_n(&gSuperSpeed, ss, __ATOMIC_RELEASE);
            }
            if (ss && usb3Ready) selectPipeClockLocked();
        }
    }
    if (!dpActive && !reinitDone) {
        // 卸载 DP 切回纯 USB 模式但本次未重建 QMP 时，标记方向缓存为哨兵值，促使后续 followOrientation() 重新校准。
        native_usb_stats[34] = 3u;
    }
}

extern "C" void qcom_dwc3_orientation(int orientation, uint32_t muxCtrl) {
    if (!opd2404_usb_port_ready()) return;
    if (muxCtrl == 0x100u) {
        __atomic_fetch_add(&gCcOriCount, 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&gAltmodeNotifyCount, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&gAltmodeLastMux, muxCtrl, __ATOMIC_RELAXED);
    }
    const int prev = __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE);
    if (orientation == 0 || orientation == 1 || (orientation == -1 && muxCtrl == 0x100u)) {
        __atomic_store_n(&gOrientation, orientation, __ATOMIC_RELEASE);
        if (orientation != prev && orientation >= 0 && gRoleLock) {
            IOLockLock(gRoleLock);
            IOLockWakeup(gRoleLock, &gRoleWanted, false);
            IOLockUnlock(gRoleLock);
        }
    }
}

extern "C" void qcom_dwc3_host_load(int result, bool ready) {
    gHostDriverReady = ready;
    native_usb_stats[46] = static_cast<uint32_t>(result) << 16;
}

static bool gUcsiSuppressDataHost = false;
static uint32_t gBoardUcsiGen = 0;
static uint32_t gLastUcsiRoleBits = 0;
static bool gLastUcsiConnected = false;
static bool gLastUcsiValid = false;

static void syncBoardUcsiGen() {
    if (!gUcsi.status_valid || gUcsi.state == kUcsiFailed) return;
    const bool conn = (gUcsi.status & (1u << 19)) != 0;
    const uint32_t roleBits = gUcsi.status & ((1u << 20) | (1u << 22) | (7u << 29));
    if (!gLastUcsiValid || conn != gLastUcsiConnected || (conn && roleBits != gLastUcsiRoleBits)) {
        ++gBoardUcsiGen;
    }
    gLastUcsiValid = true;
    gLastUcsiConnected = conn;
    if (conn) gLastUcsiRoleBits = roleBits;
}

static void ucsiStats() {
    syncBoardUcsiGen();
    const bool detached = gUcsi.state == kUcsiReady && !gUcsi.polling &&
        gUcsi.status_valid && !gUcsi.connected && !(gUcsi.status & (1u << 19));
    __atomic_store_n(&gM1Detached, detached, __ATOMIC_RELEASE);
    native_usb_stats[40] = static_cast<uint32_t>(gUcsi.state) | (gUcsi.version << 16);
    native_usb_stats[41] = gUcsi.status;
    native_usb_stats[42] = gUcsi.cci;
    native_usb_stats[43] = gUcsi.changes | (gUcsi.errors << 16);
}

static void resetUcsiHostState(bool preserveBuffer, bool clearSuppressDataHost) {
    gLastUcsiValid = false;
    gLastUcsiConnected = false;
    gLastUcsiRoleBits = 0;
    if (clearSuppressDataHost) gUcsiSuppressDataHost = false;
    const uint32_t previous = gUcsi.connection_generation;
    if (preserveBuffer) {
        const uint32_t bufferBytes = gUcsi.buffer_bytes;
        const uint32_t version = gUcsi.version;
        const uint32_t changes = gUcsi.changes;
        const uint32_t errors = gUcsi.errors + 1u;
        memset(&gUcsi, 0, sizeof(gUcsi));
        gUcsi.buffer_bytes = bufferBytes;
        gUcsi.version = version;
        gUcsi.changes = changes;
        gUcsi.errors = errors;
    }
    gUcsi.connection_generation = previous;
    __atomic_store_n(&gConnectionChanging, false, __ATOMIC_RELEASE);
    if (__atomic_load_n(&gRefresh, __ATOMIC_ACQUIRE) != kCurrent)
        __atomic_store_n(&gRefresh, kNeedStatus, __ATOMIC_RELEASE);
}

static void finishUcsiHostReset() {
    __atomic_add_fetch(&gRoleEpoch, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gOrientation, -1, __ATOMIC_RELEASE);
    ucsiStats();
}

extern "C" uint32_t qcom_ucsi_start(uint8_t *out) {
    const uint32_t previous = gUcsi.connection_generation;
    resetUcsiHostState(false, true);
    const uint32_t n = ucsi_start(&gUcsi, out);
    gUcsi.connection_generation = previous;
    finishUcsiHostReset();
    return n;
}

// Only the GLINK worker touches the UCSI command machine. Wait for any
// existing command to drain before asking for the current connector state.
extern "C" bool qcom_ucsi_can_pause() {
    return gUcsi.state == kUcsiReady && !gUcsi.polling &&
           __atomic_load_n(&gRefresh, __ATOMIC_ACQUIRE) == kCurrent;
}

extern "C" uint32_t qcom_ucsi_resume_scan(uint8_t *out) {
    if (opd2404_system_sleep_in_progress() || gUcsi.state != kUcsiReady ||
        !gUcsi.buffer_bytes || __atomic_load_n(&gUsbBlocked, __ATOMIC_ACQUIRE)) return 0;
    uint32_t expected = kNeedStatus;
    if (!__atomic_compare_exchange_n(&gRefresh, &expected, kReadingStatus, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    const uint32_t n = ucsi_command(&gUcsi, kUcsiAskStatus, out, kUcsiStatus);
    if (!n) {
        uint32_t stuck = kReadingStatus;
        __atomic_compare_exchange_n(&gRefresh, &stuck, kNeedStatus, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    return n;
}

extern "C" uint32_t qcom_ucsi_receive(const uint8_t *data, uint32_t length, uint8_t *out) {
    const uint32_t previous = gUcsi.connection_generation;
    const int state = gUcsi.state;
    const uint32_t n = ucsi_receive(&gUcsi, data, length, out);
    ucsiStats();
    if (previous != gUcsi.connection_generation) {
        __atomic_store_n(&gConnectionChanging, true, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gRoleEpoch, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gOrientation, -1, __ATOMIC_RELEASE);
    }
    if (gUcsi.state == kUcsiFailed) {
        __atomic_store_n(&gRefresh, kCurrent, __ATOMIC_RELEASE);
        return n;
    }
    if (state == kUcsiAskStatus && gUcsi.state == kUcsiAckStatus) {
        uint32_t expected = __atomic_load_n(&gRefresh, __ATOMIC_ACQUIRE);
        if (expected == kReadingStatus || expected == kAckingStatus) {
            const uint32_t next = (gUcsi.cci & kUcsiCciError) ? kNeedStatus : kAckingStatus;
            __atomic_compare_exchange_n(&gRefresh, &expected, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
    } else if (state == kUcsiAckStatus && (gUcsi.cci & kUcsiCciError)) {
        uint32_t expected = kAckingStatus;
        __atomic_compare_exchange_n(&gRefresh, &expected, kNeedStatus, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    if (gUcsi.state == kUcsiReady && !n) {
        if (gUcsiSuppressDataHost) {
            gUcsiSuppressDataHost = false;
            // After recovering from a SET_UOR timeout, suppress repeating SET_UOR
            // while a PD-DFP partner remains attached without AltMode (PPM_RESET
            // itself latches bit 14 connect_change on the first status read).
            // Unplugging clears data_host_error automatically in ucsi_advance().
            if (gUcsi.status_valid && gUcsi.connected &&
                ((gUcsi.status >> 16) & 7u) == 3u && gUcsi.partner == kUcsiPartnerDfp &&
                !(gUcsi.status & (1u << 22))) {
                gUcsi.data_host_requested = 1;
                gUcsi.data_host_error = 1;
            }
        }
        cableChanged();
        __atomic_store_n(&gConnectionChanging, false, __ATOMIC_RELEASE);
        uint32_t expected = kAckingStatus;
        if (!__atomic_compare_exchange_n(&gRefresh, &expected, kCurrent, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED) &&
            expected == kReadingStatus) {
            __atomic_compare_exchange_n(&gRefresh, &expected, kNeedStatus, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
    }
    return n;
}

extern "C" uint32_t qcom_ucsi_tick(uint8_t *out) {
    const int prevState = gUcsi.state;
    const uint32_t n = ucsi_tick(&gUcsi, out);
    ucsiStats();
    if (gUcsi.state == kUcsiFailed) {
        if (prevState == kUcsiSetDataHost || prevState == kUcsiAckDataHost)
            gUcsiSuppressDataHost = true;
        __atomic_store_n(&gRefresh, kCurrent, __ATOMIC_RELEASE);
    } else if (gUcsi.state == kUcsiReady && !n) {
        const uint32_t cur = __atomic_load_n(&gRefresh, __ATOMIC_ACQUIRE);
        if (cur == kReadingStatus || cur == kAckingStatus) {
            uint32_t expected = cur;
            __atomic_compare_exchange_n(&gRefresh, &expected, kNeedStatus, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
    }
    return n;
}

extern "C" bool qcom_ucsi_polling(void) { return gUcsi.polling != 0; }

extern "C" bool qcom_ucsi_failed(void) { return gUcsi.state == kUcsiFailed; }

// Recover from kUcsiFailed (e.g. a PD peer leaving CCI BUSY on SET_UOR).
// When the UCSI mailbox size is already known, send PPM_RESET directly so we do
// not spin in kUcsiFirstRead while PPM still reports kUcsiCciBusy.
extern "C" uint32_t qcom_ucsi_recover(uint8_t *out) {
    if (gUcsi.state != kUcsiFailed) return 0;
    if (!gUcsi.buffer_bytes) {
        return qcom_ucsi_start(out);
    }
    // Preserve mailbox geometry/counters and gUcsiSuppressDataHost across BUSY recovery.
    resetUcsiHostState(true, false);
    const uint32_t n = ucsi_command(&gUcsi, kUcsiResetting, out, kUcsiReset);
    finishUcsiHostReset();
    return n;
}

extern "C" uint32_t qcom_ucsi_request_data_host(uint8_t *out) {
    const uint32_t bytes = ucsi_request_data_host(&gUcsi, out);
    ucsiStats();
    return bytes;
}

extern "C" int qcom_ucsi_data_host(void) { return ucsi_data_host(&gUcsi); }

extern "C" bool qcom_ucsi_connection(uint32_t *generation, uint32_t *status) {
    if (!gUcsi.status_valid || gUcsi.state == kUcsiFailed) return false;
    if (generation) *generation = gBoardUcsiGen;
    if (status) *status = gUcsi.status;
    return true;
}

// Physical attach/detach generation (gUcsi.connection_generation). Unlike
// qcom_ucsi_connection() (which bumps gBoardUcsiGen on PD role/AltMode bit
// transitions on the same cable), this only advances on physical connect/detach
// or UCSI reset.
extern "C" bool qcom_ucsi_phys_connection(uint32_t *generation, uint32_t *status) {
    if (!gUcsi.status_valid || gUcsi.state == kUcsiFailed) return false;
    if (generation) *generation = gUcsi.connection_generation;
    if (status) *status = gUcsi.status;
    return true;
}

extern "C" bool qcom_ucsi_ready(void) {
    return gUcsi.status_valid != 0 && gUcsi.state == kUcsiReady &&
           !gUcsi.change_pending && !gUcsi.change_read;
}

extern "C" bool qcom_ucsi_power_source(void) {
    // UCSI GET_CONNECTOR_STATUS bit 19 = Connect Status, bit 20 = Power Direction (1 = Provider/Source).
    return gUcsi.status_valid != 0 && gUcsi.connected != 0 && ((gUcsi.status & (1u << 20)) != 0);
}

extern "C" uint32_t opd2404_usb_m1_blockers(void) {
    // Stage 12 means that the controller is published, including when unplugged.
    // Never touch MMIO here. The later USB prepare step blocks new users and
    // independently rechecks the two roles and in-flight access count.
    uint32_t b = 0;
    if (__atomic_load_n(&native_usb_stats[0], __ATOMIC_ACQUIRE) != 12u) b |= 1u;
    if (!__atomic_load_n(&gM1Detached, __ATOMIC_ACQUIRE)) b |= 2u;
    if (__atomic_load_n(&gVbusOn, __ATOMIC_ACQUIRE) != 0 ||
        __atomic_load_n(&gOtgHint, __ATOMIC_ACQUIRE) != 0) b |= 4u;
    if (__atomic_load_n(&gRoleWanted, __ATOMIC_ACQUIRE) != kRoleNone ||
        __atomic_load_n(&gRoleApplied, __ATOMIC_ACQUIRE) != kRoleNone ||
        __atomic_load_n(&gRoleOverride, __ATOMIC_ACQUIRE) != 0) b |= 8u;
    if (__atomic_load_n(&gConnectionChanging, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gRefresh, __ATOMIC_ACQUIRE) != kCurrent) b |= 16u;
    if (__atomic_load_n(&gUsbUsers, __ATOMIC_SEQ_CST)) b |= 32u;
    return b;
}

extern "C" bool opd2404_usb_active(void) {
    return opd2404_usb_m1_blockers() != 0;
}

extern "C" bool opd2404_usb_device_enumerated(void) {
    // True ONLY when xDCI is actively in Device mode AND a real USB host PC has assigned
    // a non-zero USB device address in DWC3 DCFG[9:3] (0x0a60c700). Never blocks UCSI
    // SET_UOR(DFP) for single-cable PD-Source DisplayPort monitors/docks!
    UsbPhyAccess access;
    if (!access.allowed() || !opd2404_usb_port_ready() ||
        gCoreRole != kRoleDevice || gRoleApplied != kRoleDevice || !gGlobals.va || !usbClocksReady()) return false;
    if (native_usb_stats[12] <= native_usb_stats[13]) return false;
    const uint32_t dcfg = gGlobals.va[0x700 / 4];
    const uint32_t devAddr = (dcfg >> 3) & 0x7fu;
    return devAddr != 0u;
}

extern "C" bool qcom_dwc3_bring_up(void) { return bringUp(); }

extern "C" void qcom_dwc3_publish(void) {
    QcomDwc3Nub *nub = OSTypeAlloc(QcomDwc3Nub);
    QcomDwc3Xdci *controller = nullptr;
    if (nub && !nub->init()) OSSafeReleaseNULL(nub);
    do {
        if (!gIrqLock) gIrqLock = IOSimpleLockAlloc();
        if (!gIrqLock) { stage(-12); break; }
        OSData *zero = OSData::withBytes("\0\0\0\0", 1);
        IOService *platform = IOService::getPlatform();
        IODeviceMemory *range = IODeviceMemory::withRange(kAppleWindow, 0x1000);
        const OSObject *rangeObj = range;
        OSArray *ranges = range ? OSArray::withObjects(&rangeObj, 1) : nullptr;
        if (!nub || !ranges || !zero) {
            OSSafeReleaseNULL(ranges);
            OSSafeReleaseNULL(range);
            OSSafeReleaseNULL(zero);
            stage(-12);
            break;
        }
        nub->setDeviceMemory(ranges);
        nub->setName("usb-drd0");
        nub->setProperty("bus-number", zero);
        nub->setProperty("configuration-string", const_cast<char *>("standardMuxOnly"), 16);
        nub->setProperty("u1-init-disable", true);
        nub->setProperty("u2-init-disable", true);
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(range);
        OSSafeReleaseNULL(zero);
        if (!platform || !nub->attach(platform) || !attachNubPower(nub)) {
            stage(-13);
            break;
        }
        nub->registerService();
        stage(10);

        controller = OSTypeAlloc(QcomDwc3Xdci);
        if (!controller || !controller->init()) { stage(-14); break; }
        if (!controller->attach(nub)) { stage(-15); break; }
        const bool started = controller->start(nub);
        native_usb_stats[19] = started ? 1u : 0u;
        if (!started) { controller->detach(nub); stage(-16); break; }
        stage(11);
        gController = controller;
        gDeviceNub = nub;
        QcomDwc3Nub::route(nub);

        thread_t thread = nullptr;
        unsigned forced = 0;
        PE_parse_boot_argn("usb-host", &forced, sizeof(forced));
        gRoleLock = IOLockAlloc();
        if (!gRoleLock ||
            !mapRegion(gGlobals, kAppleWindow, 0x1000) ||
            !mapRegion(gXhciRegs, kCore, 0x8000) ||
            kernel_thread_start(roleThread, nullptr, &thread) != KERN_SUCCESS) {
            gController = nullptr;
            gDeviceNub = nullptr;
            stage(-17);
            break;
        }
        gDwc3Ver = gGlobals.va[0x1a0 / 4];
        thread_deallocate(thread);
        if (forced && kernel_thread_start(forceHostThread, reinterpret_cast<void *>(static_cast<uintptr_t>(forced)), &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        cableChanged();
        stage(12);
        return;
    } while (false);
    retireNub(nub);
    OSSafeReleaseNULL(controller);
}

extern "C" int opd2404_usb_get_role(void) {
    return __atomic_load_n(&gRoleOverride, __ATOMIC_ACQUIRE);
}

extern "C" int opd2404_usb_set_role(int mode) {
    if (mode < 0 || mode > 3) return 22; // EINVAL
    __atomic_store_n(&gRoleOverride, mode, __ATOMIC_RELEASE);
    cableChanged();
    return 0;
}

extern "C" unsigned opd2404_usb_report(char *out, size_t room) {
    UsbPhyAccess access;
    if (!out || room < 64 || !access.allowed() || !opd2404_usb_port_ready()) return 0;
    uint32_t gfsr = 0, cbfsr = 0, fsynr0 = 0;
    uint64_t cbfar = 0;
    if (gSmmu.va) {
        gfsr = gSmmu.va[0x48 / 4];
        const volatile uint32_t *cb = gSmmu.va + (gSmmuPages + gSmmuBank) * 1024u;
        cbfsr = cb[kCbFsr / 4];
        cbfar = static_cast<uint64_t>(cb[kCbFar / 4]) | (static_cast<uint64_t>(cb[kCbFar / 4 + 1]) << 32);
        fsynr0 = cb[kCbFsynr0 / 4];
    }
    uint32_t dsts = 0, gctl = 0, ltssm = 0;
    if (gGlobals.va) {
        gctl = gGlobals.va[0x110 / 4];
        ltssm = gGlobals.va[0x164 / 4];
        dsts = gGlobals.va[0x70c / 4];
    }
    uint32_t xdciDesc = 0, xdciPend = 0, xdciPs = 0;
    if (gController) {
        const uint8_t *raw = reinterpret_cast<const uint8_t *>(gController);
        xdciDesc = (*reinterpret_cast<const uint64_t *>(raw + 360) != 0) ? 1u : 0u;
        xdciPend = (*reinterpret_cast<const uint64_t *>(raw + 384) != 0) ? 1u : 0u;
        xdciPs   = static_cast<uint32_t>(gController->getPowerState());
    }
    char devList[128] = "none";
    if (gHostDevIdCount > 0) {
        size_t pos = 0;
        for (uint32_t i = 0; i < gHostDevIdCount && i < 8u && pos + 11 < sizeof(devList); ++i) {
            pos += static_cast<size_t>(snprintf(devList + pos, sizeof(devList) - pos, "%s%04x:%04x",
                                                i ? "," : "", gHostDevIds[i] >> 16, gHostDevIds[i] & 0xffffu));
        }
    }
    int n = snprintf(out, room,
        "OPD2404 usb: stage=%d id=0x%x(ver=0x%x) ss=%u rails=0x%x gdsc=0x%x/0x%x smmu=0x%x(id2=0x%x,tcr2=0x%x) flt=0x%x/0x%x(far=0x%llx,syn=0x%x) rep=0x%x qmp=0x%x(ori=%u,re=%u) ori=%d(alt=%u,cc=%u,svid=0x%x,mux=%u,w=%x/%x,g29=0x%x,tc=0x%x)\n"
        "  role: applied=%d wanted=%d core=%d override=%d chg=%u vbus=%d otg=%d irqs=%u(reg=%u,en=%u,dis=%u) kext=0x%x/0x%x\n"
        "  ucsi: st=%u ver=0x%x conn=%d usb=%d partner=%d status=0x%x cci=0x%x chg=%u err=%u\n"
        "  xdci: start=%u pwr_on=%u pwr_off=%u forced=%u rc=0x%x ps=%u desc=%u/%u rst=0x%x dsts=0x%x gctl=0x%x ltssm=0x%x\n"
        "  xhci: fault=%u pm_err=%u budget_ma=%u resources=%u st=0x%x pm_req=%u ports=%u hubs=%u devs=%u(%s) cls_pm=%u cmd=0x%x sts=0x%x pg=0x%x rts=0x%x db=0x%x p1=0x%x p2=0x%x hcs1=0x%x iman=0x%x crcr=0x%llx erdp=0x%llx sec=%u polls=%u iman1=0x%x iman2=0x%x\n",
        static_cast<int>(native_usb_stats[0]), native_usb_stats[1], gDwc3Ver,
        __atomic_load_n(&gSuperSpeed, __ATOMIC_ACQUIRE) ? 1u : 0u,
        native_usb_stats[9], native_usb_stats[5], native_usb_stats[6],
        native_usb_stats[7], gSmmuIdr2, gSmmuTcr2,
        gfsr, cbfsr, (unsigned long long)cbfar, fsynr0, native_usb_stats[8], native_usb_stats[33],
        native_usb_stats[34], gQmpReinitCount,
        __atomic_load_n(&gOrientation, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gAltmodeNotifyCount, __ATOMIC_RELAXED),
        __atomic_load_n(&gCcOriCount, __ATOMIC_RELAXED),
        __atomic_load_n(&gAltmodeLastSvid, __ATOMIC_RELAXED),
        __atomic_load_n(&gAltmodeLastMux, __ATOMIC_RELAXED),
        gAltmodeW[0], gAltmodeW[1],
        gGpio29State, gQmpTypecStatus,
        gRoleApplied, gRoleWanted, gCoreRole, __atomic_load_n(&gRoleOverride, __ATOMIC_ACQUIRE),
        native_usb_stats[45], gVbusOn, __atomic_load_n(&gOtgHint, __ATOMIC_ACQUIRE),
        native_usb_stats[11], gNubReg, gNubEn, gNubDis, native_usb_stats[21], native_usb_stats[46],
        static_cast<unsigned>(gUcsi.state), gUcsi.version, gUcsi.connected, gUcsi.usb, gUcsi.partner,
        gUcsi.status, gUcsi.cci, gUcsi.changes, gUcsi.errors,
        native_usb_stats[19], native_usb_stats[12], native_usb_stats[13], gXdciPowerForced,
        native_usb_stats[20], xdciPs, xdciDesc, xdciPend, native_usb_stats[14],
        dsts, gctl, ltssm,
        gHostFault, gHostPmErrors, gHostBudgetMa, unsigned(gHostResources), native_usb_stats[46], gHostPowerRequests, gHostPortsPowered, gHostHubsPowered, gHostDevsPowered, devList,
        gHostClassPowered,
        native_usb_stats[47], native_usb_stats[48],
        gXhciPagesize, gXhciRtsOff, gXhciDbOff,
        native_usb_stats[49], native_usb_stats[50], native_usb_stats[51],
        gXhciIman, (unsigned long long)gXhciCrcr, (unsigned long long)gXhciErdp,
        __atomic_load_n(&gSecCalls, __ATOMIC_RELAXED), __atomic_load_n(&gPolls, __ATOMIC_RELAXED),
        __atomic_load_n(&gXhciIman1, __ATOMIC_RELAXED), __atomic_load_n(&gXhciIman2, __ATOMIC_RELAXED));
    return (n > 0 && static_cast<size_t>(n) < room) ? static_cast<unsigned>(n) : 0u;
}
