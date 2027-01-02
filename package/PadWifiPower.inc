// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifdef XNU_PAD_IRIS33
#include "PadPlatformLock.h"
#endif
#include "PadWifiSleep.h"
#include "PadWifiWow.h"
struct PadWifiRail { const char *name; uint32_t millivolts; };
struct PadWifiPhyWord { uint32_t offset, value, delay; };
#include "PadWifiProfile.inc"

struct PadWifiPower {
    unsigned attempts, step, rails, phy, ltssm, root, suspends;
    uint32_t core, domain, clocks, endpoint, bar, version, bhi, ee, bank, slot;
    uint32_t sidRoot, sidRadio, sidConfig;
};
static PadWifiPower padWifiPower;
static unsigned padWifiPowerReady;
// The worker owns this state across both failed votes and suspend (step 0).
static bool padWifiRailsReady;
#if defined(XNU_PAD_WIFI_STACK)
extern "C" void opd2404_wifi_start(bool trained);
extern "C" bool opd2404_wifi_begin_power(void);
extern "C" bool opd2404_wifi_sleep_pending(void);
extern "C" void opd2404_wifi_end_power(bool stopped);
extern "C" void opd2404_bluetooth_start() __attribute__((weak_import));
extern "C" unsigned opd2404_wifi_report(char *, size_t);
#endif

static void padWifiBits(uintptr_t base, unsigned offset, uint32_t mask, uint32_t value)
{
    const uint32_t old = read32(base, offset);
    write32(base, offset, (old & ~mask) | value);
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool padWifiWait(uintptr_t base, unsigned offset, uint32_t mask, uint32_t value, unsigned attempts)
{
    while (attempts--) {
        const uint32_t reg = read32(base, offset);
        if (reg != UINT32_MAX && (reg & mask) == value) return true;
        IODelay(10);
    }
    return false;
}

static bool padWifiVotes(PadWifiPower &state)
{
#ifdef XNU_PAD_IRIS33
    PadPlatformGuard guard(PadPlatformResource::Rpmh);
    if (!guard) return false;
#endif
    constexpr unsigned length = 0x20000, slot = 1, bit = 1u << slot;
    auto db = padMapA750Mmio(0x81c60000, length);
    auto rsc = padMapA750Mmio(0x17a20000, 0x10000, true);
    if (!db || !rsc) return false;
    auto *copy = static_cast<uint8_t *>(IOMallocData(length));
    if (!copy) return false;
    for (unsigned i = 0; i < length; i += 4) {
        const uint32_t word = read32(db->getVirtualAddress(), i);
        memcpy(copy + i, &word, 4);
    }
    uint32_t bases[sizeof(padWifiRails) / sizeof(padWifiRails[0])]{};
    bool valid = true;
    for (unsigned i = 0; i < sizeof(bases) / sizeof(bases[0]); ++i) {
        QcomRpmhResource resource{};
        if (qcom_cmd_db_find(copy, length, padWifiRails[i].name, &resource) ||
            ((resource.address >> 16) & 7) != 4) valid = false;  // CMD_DB_HW_VRM
        bases[i] = resource.address;
    }
    IOFreeData(copy, length);
    auto root = rsc->getVirtualAddress();
    const auto id = read32(root, 0);
    if (!valid || id != 0x00030200 || read32(root, 0xc) != 0x800c8104) return false;
    const auto l = qcom_rsc_layout(id);
    const auto tcs = root + 0xd00, own = tcs + slot * l.tcs_stride;
    // Only finish a late request that this worker actually issued. Never
    // reset a busy TCS or clear an IRQ belonging to another requester.
    static bool pending = false;
    auto finish = [&]() -> bool {
        const uint32_t status = read32(tcs, l.irq_status);
        if (status == UINT32_MAX || !(status & bit) || read32(own, l.status) != 1) return false;
        QcomRpmhWrite writes[16]{};
        const unsigned end = qcom_rpmh_finish(&l, slot, writes, 16);
        if (!end) return false;
        write32(own, l.control, 1u << 16);
        for (unsigned j = 0; j < end; ++j) write32(tcs, writes[j].offset, writes[j].value);
        write32(own, l.wait_for_cmpl, 0);
        __asm__ volatile("dsb sy" ::: "memory");
        pending = false;
        return true;
    };
    if (pending && !finish()) return false;
    const uint32_t irq = read32(tcs, 0);
    if (irq == UINT32_MAX || read32(tcs, l.irq_status) & bit ||
        read32(own, l.status) != 1 || read32(own, l.cmd_enable) || read32(own, l.control)) return false;
    padWifiBits(tcs, 0, bit, bit);
    state.step = 2;
    for (unsigned i = 0; i < sizeof(bases) / sizeof(bases[0]); ++i) {
        const uint32_t addresses[] = {bases[i], bases[i] + 4};
        const uint32_t values[] = {padWifiRails[i].millivolts, 1};
        QcomRpmhWrite writes[16]{};
        const unsigned count = qcom_rpmh_active_request(&l, slot, addresses, values, 2, writes, 16);
        if (!count) { padWifiBits(tcs, 0, bit, irq & bit); return false; }
        pending = true;
        for (unsigned j = 0; j < count; ++j) write32(tcs, writes[j].offset, writes[j].value);
        __asm__ volatile("dsb sy" ::: "memory");
        if (!padWifiWait(tcs, l.irq_status, bit, bit, 2000) || read32(own, l.status) != 1) {
            (void)finish();
            padWifiBits(tcs, 0, bit, irq & bit);
            return false;
        }
        const uint32_t response = (1u << 16) | (1u << 8);
        bool completed = padWifiWait(own, 0x40, response, response, 1) &&
                         padWifiWait(own, 0x40 + l.cmd_stride, response, response, 1);
        if (!finish() || !completed) { padWifiBits(tcs, 0, bit, irq & bit); return false; }
        ++state.rails;
    }
    padWifiBits(tcs, 0, bit, irq & bit);
    return true;
}

static bool padWifiOutbound(uintptr_t atu, unsigned region, uint32_t base, uint32_t bytes,
                            uint32_t target, uint32_t type)
{
    const uintptr_t r = atu + region * 0x200;
    write32(r, 4, 0);
    if (!padWifiWait(r, 4, 1u << 31, 0, 100)) return false;
    write32(r, 8, base); write32(r, 0xc, 0);
    write32(r, 0x10, base + bytes - 1); write32(r, 0x20, 0);
    write32(r, 0x14, target); write32(r, 0x18, 0);
    write32(r, 0, type); write32(r, 4, 1u << 31);
    __asm__ volatile("dsb sy" ::: "memory");
    return padWifiWait(r, 4, 1u << 31, 1u << 31, 100);
}

#include "PadWifiDma.inc"

static void padWifiEnumerate(uintptr_t root, uintptr_t parf, PadWifiPower &s)
{
    // FDT PCIe0 iATU, type-0 configuration and the stock WCN7850 BAR0.
    constexpr uint32_t config = 0x60100000, bar = 0x60400000, bytes = 0x200000;
    auto atu = padMapA750Mmio(0x60001000, 0x1000, true);
    auto cfg = padMapA750Mmio(config, 0x1000, true);
    if (!atu || !cfg) return;
    const uintptr_t a = atu->getVirtualAddress(), c = cfg->getVirtualAddress();
    write32(root, 0x18, (read32(root, 0x18) & 0xff000000) | 0x00010100);
    if (!padWifiOutbound(a, 0, config, 0x100000, 0x01000000, 4)) return;
    s.step = 10;
    // Wait up to 200 ms for endpoint config space (CRS after link training).
    for (unsigned i = 0; i < 40; ++i) {
        s.endpoint = read32(c, 0);
        if (s.endpoint == 0x110717cb) break;
        IOSleep(5);
    }
    if (s.endpoint != 0x110717cb) return;
    uint32_t command = read32(c, 4) & 0xffff;
    if (command & 4) {
        write32(c, 4, command & ~7u);
        __asm__ volatile("dsb sy" ::: "memory");
        command = read32(c, 4) & 0xffff;
    }
    const uint32_t origBar = read32(c, 0x10);
    if ((command & 4) || (origBar & 1) || ((origBar >> 1) & 3) == 1) return;
    write32(c, 4, command & ~3u);
    write32(c, 0x10, UINT32_MAX);
    const uint32_t mask = read32(c, 0x10);
    write32(c, 0x10, origBar);
    if ((mask & ~15u) != ~(bytes - 1) || (mask & 1) ||
        !padWifiOutbound(a, 1, bar, bytes, bar, 0)) {
        write32(c, 4, command);
        return;
    }
    s.step = 11;
    write32(root, 0x20, ((bar + bytes - 1) & 0xfff00000) | (bar >> 16));
    write32(root, 4, (read32(root, 4) & 0xffff) | 6);
    write32(c, 0x10, bar | (mask & 15));
    if ((mask & 6) == 4) write32(c, 0x14, 0);
    s.bar = read32(c, 0x10);
    if ((s.bar & ~15u) != bar) return;
    write32(c, 4, (command & ~4u) | 2); // Permit MMIO. DMA needs its own domain.
    if ((read32(c, 4) & 6) != 2) return;
    auto registers = padMapA750Mmio(bar, 0x20000);
    if (!registers) return;
    s.step = 12;
    const auto m = registers->getVirtualAddress();
    // Boot ROM exposes BHI before running firmware initializes MHIVER; wait up
    // to 500 ms for BHI_OFFSET and a valid Boot ROM EE (< 8) after reset.
    bool bhiReady = false;
    for (unsigned i = 0; i < 100; ++i) {
        s.version = read32(m, 8);
        s.bhi = read32(m, 0x28);
        if (s.bhi && !(s.bhi & 3) && s.bhi <= 0x20000 - 0x40) {
            s.ee = read32(m, s.bhi + 0x28);
            if (s.ee < 8) { bhiReady = true; break; }
        } else {
            s.ee = UINT32_MAX;
        }
        IOSleep(5);
    }
    if (!bhiReady) return;
    s.step = 13;
    unsigned mode = 0;
    if (PE_get_default("opd2404-wifi-pcie", &mode, sizeof(mode)) && mode >= 3)
        padWifiDmaDomain(s, c, parf);
}

static void padWifiTrain(PadWifiPower &s, bool isRetry)
{
    s.step = 3;
    s.clocks = 0; s.phy = 0; s.ltssm = 0; s.root = 0;
    s.endpoint = 0; s.bar = 0; s.version = 0; s.bhi = 0; s.ee = 0;
    s.sidRoot = 0; s.sidRadio = 0; s.sidConfig = 0;
    auto gpio = padMapA750Mmio(0x0f110000, 0x1000, true);
    auto pins = padMapA750Mmio(0x0f15e000, 0x3000, true);
    auto gcc = padMapA750Mmio(0x00100000, 0x70000, true);
    auto ref = padMapA750Mmio(0x01ff1000, 0x1000, true);
    if (!gpio || !pins || !gcc || !ref) return;
    const auto w = gpio->getVirtualAddress(), p = pins->getVirtualAddress(), g = gcc->getVirtualAddress();
    // Keep PERST# asserted while discharging and enabling the radio; leave BT_EN alone.
    padWifiBits(p, 4, 2, 0);
    padWifiBits(p, 0, 0x3ff, 0x201);
    padWifiBits(p, 0x1000, 0x3ff, 7);  // GPIO95 is PCIe0 CLKREQ_N function 1.
    padWifiBits(p, 0x2000, 0x3ff, 3);
    padWifiBits(w, 4, 2, 0);
    padWifiBits(w, 0, 0x3ff, (1u << 9) | (7u << 6) | 3);
    IOSleep(isRetry ? 100 : 60);
    padWifiBits(w, 4, 2, 2);
    IOSleep(isRetry ? 100 : 80);
    s.step = 4;
    padWifiBits(g, 0x5214c, 9, 0);
    padWifiBits(g, 0x6b004, 1, 0);
    padWifiBits(g, 0x6c000, 1, 0);
    const bool coreOn = padWifiWait(g, 0x6b004, 1u << 31, 1u << 31, 2000);
    const bool phyOn = padWifiWait(g, 0x6c000, 1u << 31, 1u << 31, 2000);
    s.core = read32(g, 0x6b004); s.domain = read32(g, 0x6c000);
    if (!coreOn || !phyOn) return;
    s.step = 5;
    // SM8650 GCC aux is XO, the PHY rate-change source is GPLL0-even / 3.
    padWifiBits(g, 0x6b078, 0x71f, 0); padWifiBits(g, 0x6b074, 1, 1);
    padWifiBits(g, 0x6b05c, 0x71f, 0x605); padWifiBits(g, 0x6b058, 1, 1);
    if (!padWifiWait(g, 0x6b074, 1, 0, 500) || !padWifiWait(g, 0x6b058, 1, 0, 500)) return;
    padWifiBits(g, 0x6b070, 3, 2);
    padWifiBits(g, 0x52008, 0x7f, 0x7f);
    constexpr uint32_t vote0 = (1u << 12) | (1u << 19) | (1u << 22);
    padWifiBits(g, 0x52000, vote0, vote0);
    padWifiBits(ref->getVirtualAddress(), 0x100, 1, 1);
    constexpr unsigned branches[] = {0x6b020, 0x6b02c, 0x6b038, 0x6b03c};
    for (unsigned i = 0; i < 4; ++i) {
        if (padWifiWait(g, branches[i], 1u << 31, 0, 1000)) s.clocks |= 1u << i;
    }
    if (s.clocks != 15) return;
    s.step = 6;
    constexpr unsigned resetOffsets[] = {0x6b000, 0x6c01c};
    for (unsigned offset : resetOffsets) {
        padWifiBits(g, offset, 1, 1); IOSleep(1); padWifiBits(g, offset, 1, 0); IOSleep(1);
    }
    auto parf = padMapA750Mmio(0x1c00000, 0x3000, true);
    auto phy = padMapA750Mmio(0x1c06000, 0x2000, true);
    auto dbi = padMapA750Mmio(0x60000000, 0x1000, true);
    if (!parf || !phy || !dbi) return;
    const auto f = parf->getVirtualAddress(), q = phy->getVirtualAddress(), d = dbi->getVirtualAddress();
    padWifiBits(f, 0x1b0, 1u << 8, 0);
    write32(f, 0x1000, 4); padWifiBits(f, 0x40, 1, 0);
    write32(f, 0x350, 0); write32(f, 0, 0x365e);
    padWifiBits(f, 0x174, 1u << 4, 1u << 4);
    write32(f, 0x358, 0x4000000);  // qcom,slv-addr-space-size on this RC
    for (const auto &word : padWifiPhySequence) {
        write32(q, word.offset, word.value);
        __asm__ volatile("dsb sy" ::: "memory");
        if (word.delay) IOSleep(word.delay);
    }
    const bool ready = padWifiWait(q, 0x214, 1u << 6, 0, 2000);
    s.phy = read32(q, 0x214);
    if (!ready) return;
    s.step = 7;
    padWifiBits(g, 0x6b070, 3, 0);
    if (!padWifiWait(g, 0x6b048, 1u << 31, 0, 1000)) return;
    s.root = read32(d, 0);
    if ((s.root & 0xffff) != 0x17cb) return;
    padWifiBits(p, 4, 2, 2);
    IOSleep(20);
    padWifiBits(f, 0x1b0, 1u << 8, 1u << 8);
    s.step = 8;
    for (unsigned i = 0; i < 1000; ++i) {
        s.ltssm = read32(d, 0x728) & 63;
        if (s.ltssm == 0x11 && (read32(d, 0x72c) & 16)) { s.step = 9; break; }
        IOSleep(1);
    }
    if (s.step == 9) padWifiEnumerate(d, f, s);
}

extern "C" unsigned opd2404_wifi_power_report(char *text, size_t room)
{
    if (!text || !room) return 0;
    unsigned used = padReportWifiPcie(text, room);
    const unsigned ready = __atomic_load_n(&padWifiPowerReady, __ATOMIC_ACQUIRE);
    const PadWifiPower w = padWifiPower;
    const int n = snprintf(text + used, room - used,
        "OPD2404 WiFi power: ready=%u attempts=%u suspends=%u step=%u rails=%u gdsc=%08x,%08x clocks=%x phy=%x root=%08x ltssm=%x ep=%08x bar=%08x mhi=%08x bhi=%x ee=%x bank=%u slot=%u sid=%08x,%08x,%08x\n",
        ready, w.attempts, w.suspends, w.step, w.rails, w.core, w.domain, w.clocks, w.phy, w.root, w.ltssm,
        w.endpoint, w.bar, w.version, w.bhi, w.ee, w.bank, w.slot, w.sidRoot, w.sidRadio, w.sidConfig);
    if (n > 0 && static_cast<size_t>(n) < room - used) used += static_cast<unsigned>(n);
    return used;
}

extern "C" int get_preemption_level(void);

namespace {
struct PadWifiSuspendCtx {
    uintptr_t bases[7];
};
static volatile uintptr_t gWifiGccBase = 0;

static uintptr_t padWifiEnsureGccBase(bool allowMap)
{
    uintptr_t base = __atomic_load_n(&gWifiGccBase, __ATOMIC_ACQUIRE);
    if (base || !allowMap) return base;
    if (!ml_get_interrupts_enabled() || ml_at_interrupt_context() || get_preemption_level() != 0) return 0;
    auto gcc = padMapA750Mmio(0x00100000, 0x70000, true);
    if (!gcc) return 0;
    base = gcc->getVirtualAddress();
    uintptr_t expected = 0;
    if (__atomic_compare_exchange_n(&gWifiGccBase, &expected, base, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        gcc->retain();
        return base;
    }
    return expected;
}

static uint32_t padWifiSuspendRead(void *raw, int space, uint32_t offset)
{
    auto *ctx = static_cast<PadWifiSuspendCtx *>(raw);
    if (space < 0 || space >= 7 || !ctx->bases[space]) return 0xffffffffu;
    return read32(ctx->bases[space], offset);
}
static void padWifiSuspendWrite(void *raw, int space, uint32_t offset, uint32_t value)
{
    auto *ctx = static_cast<PadWifiSuspendCtx *>(raw);
    if (space < 0 || space >= 7 || !ctx->bases[space]) return;
    write32(ctx->bases[space], offset, value);
    __asm__ volatile("dsb sy" ::: "memory");
}
static void padWifiSuspendSleep(void *, uint32_t ms)
{
    if (ms) IOSleep(ms);
}

static const opd2404_wifi_pci_hw_ops kPadWifiHwOps = {
    padWifiSuspendRead,
    padWifiSuspendWrite,
    padWifiSuspendSleep,
};

enum PadWifiMmioMask : uint32_t {
    kWifiMapCfg    = 1u << kOpdWifiMmioCfg,
    kWifiMapDbi    = 1u << kOpdWifiMmioDbi,
    kWifiMapParf   = 1u << kOpdWifiMmioParf,
    kWifiMapGcc    = 1u << kOpdWifiMmioGcc,
    kWifiMapRef    = 1u << kOpdWifiMmioRef,
    kWifiMapWlanEn = 1u << kOpdWifiMmioWlanEn,
    kWifiMapPerst  = 1u << kOpdWifiMmioPerst,
};

struct PadWifiMmioBundle {
    OSSharedPtr<IOMemoryMap> cfg, dbi, parf, ref, gpio, pins;
    PadWifiSuspendCtx ctx{};

    bool map(uint32_t requiredMask, uint32_t optionalMask = 0u)
    {
        const uint32_t want = requiredMask | optionalMask;
        if (want & kWifiMapGcc) {
            ctx.bases[kOpdWifiMmioGcc] = padWifiEnsureGccBase(true);
            if ((requiredMask & kWifiMapGcc) && !ctx.bases[kOpdWifiMmioGcc]) return false;
        }
        auto mapOne = [&](uint32_t bit, int space, uint64_t phys, uint64_t len,
                          OSSharedPtr<IOMemoryMap> &slot) -> bool {
            if (!(want & bit)) return true;
            slot = padMapA750Mmio(phys, len, true);
            if (!slot) return !(requiredMask & bit);
            ctx.bases[space] = slot->getVirtualAddress();
            return true;
        };
        return mapOne(kWifiMapCfg, kOpdWifiMmioCfg, 0x60100000, 0x1000, cfg) &&
               mapOne(kWifiMapDbi, kOpdWifiMmioDbi, 0x60000000, 0x1000, dbi) &&
               mapOne(kWifiMapParf, kOpdWifiMmioParf, 0x01c00000, 0x3000, parf) &&
               mapOne(kWifiMapRef, kOpdWifiMmioRef, 0x01ff1000, 0x1000, ref) &&
               mapOne(kWifiMapWlanEn, kOpdWifiMmioWlanEn, 0x0f110000, 0x1000, gpio) &&
               mapOne(kWifiMapPerst, kOpdWifiMmioPerst, 0x0f15e000, 0x3000, pins);
    }
};
} // namespace

extern "C" bool opd2404_wifi_suspend_pci(void)
{
    PadWifiMmioBundle mmio;
    if (!mmio.map(kWifiMapGcc | kWifiMapRef | kWifiMapWlanEn | kWifiMapPerst | kWifiMapParf | kWifiMapDbi,
                  kWifiMapCfg)) {
        return false;
    }

    const bool mmioReady = opd2404_wifi_pcie_mmio_ready(&kPadWifiHwOps, &mmio.ctx);
    const uint32_t liveDbg = mmioReady
        ? read32(mmio.ctx.bases[kOpdWifiMmioDbi], OPD2404_WIFI_DBI_PORT_DEBUG0_OFF)
        : 0u;
    const bool endpointLive = (mmioReady && padWifiPower.step >= 10 && mmio.cfg != nullptr &&
                               liveDbg != UINT32_MAX && (liveDbg & 0x3fu) == 0x11u);
    const bool ok = opd2404_wifi_pci_suspend_sequence(&kPadWifiHwOps, &mmio.ctx, endpointLive);
    padWifiPower.core = read32(mmio.ctx.bases[kOpdWifiMmioGcc], OPD2404_WIFI_GCC_PCIE0_GDSC_OFF);
    padWifiPower.domain = read32(mmio.ctx.bases[kOpdWifiMmioGcc], OPD2404_WIFI_GCC_PHY_GDSC_OFF);
    // Once reset has been asserted, a retry must not access endpoint config.
    padWifiPower.ltssm = 0;
    if (ok) {
        padWifiPower.clocks = 0;
        padWifiPower.step = 0;
    }
    ++padWifiPower.suspends;
    IOLog("OPD2404 WiFi suspend: ok=%d suspends=%u gdsc=%08x,%08x\n",
          ok ? 1 : 0, padWifiPower.suspends, padWifiPower.core, padWifiPower.domain);
    return ok;
}

extern "C" bool opd2404_wifi_pcie_mmio_active(void)
{
    const uintptr_t gccBase = padWifiEnsureGccBase(true);
    if (!gccBase) return false;
    PadWifiSuspendCtx ctx{};
    ctx.bases[kOpdWifiMmioGcc] = gccBase;
    return opd2404_wifi_pcie_mmio_ready(&kPadWifiHwOps, &ctx);
}

extern "C" bool opd2404_wifi_wow_probe_pcie(struct opd2404_wifi_wow_pcie_probe *out)
{
    if (!out) return false;
    PadWifiMmioBundle mmio;
    if (!mmio.map(kWifiMapGcc | kWifiMapPerst | kWifiMapParf | kWifiMapDbi, kWifiMapCfg)) {
        return false;
    }
    return opd2404_wifi_wow_probe_pcie_seq(&kPadWifiHwOps, &mmio.ctx, out);
}

extern "C" bool opd2404_wifi_keeplink_suspend_hw(
    bool enter_d3hot, bool enable_aspm_l1,
    struct opd2404_wifi_keeplink_pci_state *saved)
{
    if (!saved) return false;
    PadWifiMmioBundle mmio;
    if (!mmio.map(kWifiMapCfg | kWifiMapDbi | kWifiMapParf | kWifiMapGcc)) {
        return false;
    }
    const bool ok = opd2404_wifi_keeplink_pci_suspend(
        &kPadWifiHwOps, &mmio.ctx, enter_d3hot, enable_aspm_l1, saved);
    IOLog("OPD2404 WiFi keep-link suspend: ok=%d d3=%d l1=%d\n",
          ok ? 1 : 0, saved->entered_d3hot ? 1 : 0, saved->enabled_aspm_l1 ? 1 : 0);
    return ok;
}

extern "C" bool opd2404_wifi_keeplink_resume_hw(
    const struct opd2404_wifi_keeplink_pci_state *saved)
{
    if (!saved || !saved->valid) return false;
    PadWifiMmioBundle mmio;
    if (!mmio.map(kWifiMapCfg | kWifiMapDbi | kWifiMapParf | kWifiMapGcc)) {
        return false;
    }
    const bool ok = opd2404_wifi_keeplink_pci_resume(&kPadWifiHwOps, &mmio.ctx, saved);
    IOLog("OPD2404 WiFi keep-link resume: ok=%d d3=%d l1=%d\n",
          ok ? 1 : 0, saved->entered_d3hot ? 1 : 0, saved->enabled_aspm_l1 ? 1 : 0);
    return ok;
}

extern "C" bool opd2404_wifi_keeplink_ensure_d0_hw(
    const struct opd2404_wifi_keeplink_pci_state *saved)
{
    PadWifiMmioBundle mmio;
    if (!mmio.map(kWifiMapCfg | kWifiMapDbi | kWifiMapParf | kWifiMapGcc)) {
        return false;
    }
    const bool ok = opd2404_wifi_keeplink_pci_ensure_d0(&kPadWifiHwOps, &mmio.ctx, saved);
    IOLog("OPD2404 WiFi keep-link ensure-D0: ok=%d d3w=%d d3=%d\n",
          ok ? 1 : 0, (saved && saved->d3hot_written) ? 1 : 0,
          (saved && saved->entered_d3hot) ? 1 : 0);
    return ok;
}

extern "C" bool opd2404_wifi_wow_gpio96_is_high(void)
{
    PadWifiMmioBundle mmio;
    if (!mmio.map(kWifiMapPerst)) return false;
    const uint32_t io = read32(mmio.ctx.bases[kOpdWifiMmioPerst], OPD2404_WIFI_WOW_GPIO96_IO_OFF);
    return io != UINT32_MAX && (io & 1u) != 0u;
}

extern "C" bool opd2404_wifi_retrain_pci(void)
{
    PadWifiPower state = padWifiPower;
    if (!padWifiRailsReady) {
        state.rails = 0;
        if (!padWifiVotes(state)) return false;
        padWifiRailsReady = true;
    }
#if defined(XNU_PAD_WIFI_STACK)
    if (opd2404_wifi_sleep_pending()) return false;
    // A sleep request may have interrupted cold boot after the shared votes
    // succeeded but before the one-time Bluetooth start.
    if (opd2404_bluetooth_start) opd2404_bluetooth_start();
    if (opd2404_wifi_sleep_pending()) return false;
#endif
    ++state.attempts;
    padWifiTrain(state, true);
    padWifiPower = state;
    __atomic_store_n(&padWifiPowerReady, 1u, __ATOMIC_RELEASE);
    IOLog("OPD2404 WiFi retrain: attempts=%u step=%u ltssm=%x ep=%08x bar=%08x bhi=%x ee=%x bank=%u slot=%u\n",
          state.attempts, state.step, state.ltssm, state.endpoint, state.bar, state.bhi, state.ee,
          state.bank, state.slot);
    return state.step == 18;
}

static void padWifiPowerThread(void *, wait_result_t)
{
    PadWifiPower state{};
    unsigned gpu = 0, activate = 0;
    if (PE_parse_boot_argn("opd2404-a750-clock-observe", &gpu, sizeof(gpu)) && gpu &&
        PE_parse_boot_argn("opd2404-a750-cx-activate", &activate, sizeof(activate)) && activate) {
        // Let CX/MX establish the GPU boot vote first on the shared RPMh DRV.
        // The two consumers own separate TCS slots.
        for (unsigned i = 0; i < 500 && !__atomic_load_n(&padA750CxReady, __ATOMIC_ACQUIRE); ++i) IOSleep(2);
    }
#if defined(XNU_PAD_WIFI_STACK)
    unsigned mode = 0;
    const bool managed = (PE_get_default("opd2404-wifi-pcie", &mode, sizeof(mode)) ||
                          PE_parse_boot_argn("opd2404-wifi-pcie", &mode, sizeof(mode))) && mode == 4;
    if (managed) {
        while (!opd2404_wifi_begin_power()) IOSleep(100);
        padObserveWifiPcie();
    }
    auto stopping = [managed]() { return managed && opd2404_wifi_sleep_pending(); };
#else
    auto stopping = []() { return false; };
#endif
    state.step = 1;
    padWifiRailsReady = false;
    for (unsigned v = 0; v < 3 && !stopping(); ++v) {
        state.rails = 0;
        if (padWifiVotes(state)) { padWifiRailsReady = true; break; }
        IOSleep(10);
    }
    if (padWifiRailsReady) {
        for (unsigned attempt = 1; attempt <= 3 && !stopping(); ++attempt) {
            state.attempts = attempt;
            padWifiTrain(state, attempt > 1);
            if (state.step == 18) break;
            IOLog("OPD2404 WiFi power: attempt %u failed at step=%u clocks=%x phy=%x ltssm=%x ep=%08x bhi=%x ee=%x%s\n",
                  attempt, state.step, state.clocks, state.phy, state.ltssm, state.endpoint, state.bhi, state.ee,
                  attempt < 3 ? ", retrying" : "");
        }
    }
    padWifiPower = state;
    __atomic_store_n(&padWifiPowerReady, 1u, __ATOMIC_RELEASE);
    IOLog("OPD2404 WiFi power: rails=%u attempts=%u step=%u gdsc=%08x,%08x clocks=%x phy=%x ltssm=%x ep=%08x bar=%08x bhi=%x ee=%x bank=%u slot=%u\n",
          state.rails, state.attempts, state.step, state.core, state.domain, state.clocks, state.phy,
          state.ltssm, state.endpoint, state.bar, state.bhi, state.ee, state.bank, state.slot);
#if defined(XNU_PAD_WIFI_STACK)
    if (managed) {
        if (padWifiRailsReady && opd2404_bluetooth_start && !stopping()) opd2404_bluetooth_start();
        // A failed cold train must enter recovery too. The worker will not
        // access endpoint registers until a successful retrain.
        bool trained = padWifiRailsReady && state.step == 18;
        for (;;) {
            opd2404_wifi_start(trained);
            // Only a failed mapping or control registration returns here.
            bool stopped = opd2404_wifi_suspend_pci();
            opd2404_wifi_end_power(stopped);
            while (!stopped) {
                // Keep reporting an incomplete suspend. Never train a new
                // endpoint over a previous one whose teardown is uncertain.
                IOLog("OPD2404 WiFi: retrying incomplete PCIe teardown\n");
                IOSleep(1000);
                stopped = opd2404_wifi_suspend_pci();
                opd2404_wifi_end_power(stopped);
            }
            IOSleep(10000);
            while (!opd2404_wifi_begin_power()) IOSleep(100);
            trained = false;
        }
    }
#endif
    thread_terminate(current_thread());
}
