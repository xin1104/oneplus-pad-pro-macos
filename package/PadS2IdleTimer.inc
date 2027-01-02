// SPDX-License-Identifier: BSD-2-Clause-Patent
// Appended to the board ArmCpu overlay. WFI must have a local wake path on
// every participant. Never borrow an unverified PPI, or change its routing.
extern "C" bool opd2404_m1_timer_ready(unsigned cpu) {
    if (cpu >= 8 || __atomic_load_n(&gCoreOnlineMask, __ATOMIC_ACQUIRE) != 0xffu) return false;
    uintptr_t rd = __atomic_load_n(&gCoreRedist[cpu], __ATOMIC_ACQUIRE);
    if (!rd) return false;
    uint64_t pmr, group;
    __asm__ volatile("mrs %0, icc_pmr_el1\n\tmrs %1, icc_igrpen1_el1" : "=r"(pmr), "=r"(group));
    const auto sgi = rd + 0x10000;
    const unsigned priority = (read32(sgi, 0x400 + (kVirtualTimerPpi & ~3u)) >>
                               (8 * (kVirtualTimerPpi & 3u))) & 255u;
    return (group & 1) && priority < pmr && (read32(sgi, 0x100) & (1u << kVirtualTimerPpi));
}

namespace {
struct S2GicSavedState {
    bool active;
    bool mutedPpi27;
    uint32_t bootCpu;
    uint32_t words;
    uint32_t savedCtlr;
    uint32_t savedEnable[32];
    uint32_t savedGicrEnable;
    uint32_t trackedCount;
    uint32_t trackedId[16];
    uint64_t savedRouter[16];
    uint8_t savedPrio[16];
};
S2GicSavedState gS2GicSaved = {};

bool s2GicRestoreUnlocked() {
    if (!gS2GicSaved.active || !gDist || !armcpu_gic_ready) return false;
    bool ok = true;
    const uint32_t bootCpu = gS2GicSaved.bootCpu;
    if (gS2GicSaved.mutedPpi27 && bootCpu < 8U) {
        __atomic_fetch_and(&gS2IdlePpi27MuteMask, ~(1U << bootCpu), __ATOMIC_RELEASE);
    }
    const uint32_t words = gS2GicSaved.words;
    for (uint32_t w = 1U; w < words; ++w) {
        write32(gDist, 0x180 + 4U * w, 0xffffffffU);
    }
    if (!waitClear(gDist, 0, 1U << 31)) ok = false;
    for (uint32_t i = 0; i < gS2GicSaved.trackedCount; ++i) {
        const uint32_t id = gS2GicSaved.trackedId[i];
        write8(gDist, 0x400 + id, gS2GicSaved.savedPrio[i]);
        write64(gDist, 0x6000 + 8U * id, gS2GicSaved.savedRouter[i]);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t w = 1U; w < words; ++w) {
        if (gS2GicSaved.savedEnable[w]) {
            write32(gDist, 0x100 + 4U * w, gS2GicSaved.savedEnable[w]);
        }
    }
    // Restore exact original GICD_CTLR without forcing extra control bits.
    write32(gDist, 0, gS2GicSaved.savedCtlr);
    if (!waitClear(gDist, 0, 1U << 31)) ok = false;
    if (gS2GicSaved.mutedPpi27 && bootCpu < 8U) {
        const uintptr_t rd = __atomic_load_n(&gCoreRedist[bootCpu], __ATOMIC_ACQUIRE);
        if (rd != 0) {
            const uintptr_t sgi = rd + 0x10000;
            const uint32_t restoreBits =
                gS2GicSaved.savedGicrEnable & ((1U << kVirtualTimerPpi) | (1U << kPmuPpi) | 1U);
            write32(sgi, 0x100, restoreBits);
            if (!waitClear(rd, 0x00, 1U << 3)) ok = false;
            if ((read32(sgi, 0x100) & restoreBits) != restoreBits) ok = false;
        } else {
            ok = false;
        }
    }
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    gS2GicSaved.active = false;
    gS2GicSaved.mutedPpi27 = false;
    gS2GicSaved.trackedCount = 0;
    return ok;
}

void s2GicTrackSpi(uint32_t id) {
    if (id < 32U || id >= 1020U || gS2GicSaved.trackedCount >= 16U) return;
    for (uint32_t i = 0; i < gS2GicSaved.trackedCount; ++i) {
        if (gS2GicSaved.trackedId[i] == id) return;
    }
    const uint32_t idx = gS2GicSaved.trackedCount++;
    gS2GicSaved.trackedId[idx] = id;
    gS2GicSaved.savedRouter[idx] = read64(gDist, 0x6000 + 8U * id);
    gS2GicSaved.savedPrio[idx] = read8(gDist, 0x400 + id);
}
} // namespace

// Full transactional GIC sleep entry:
//   - Saves GICD_CTLR, GICD_ISENABLER, wake/bcast IROUTER & IPRIORITYR, and boot GICR_ISENABLER0
//   - Disables all non-wake SPIs (with RWP check)
//   - Migrates EVERY wake SPI (e.g. 513 Power, 240 Hall, 261 IPCC, 173 WoW) to bootCpu MPIDR
//     with explicit priorities (wake sources strictly higher than timers) and readback verify
//   - Optionally mutes PPI 27 & PMU PPI 23 in bootCpu GICR so stale local timer cannot mask SPIs
extern "C" bool opd2404_s2idle_gic_enter(uint32_t bootCpu,
                                         const uint32_t *wakeSpis,
                                         const uint8_t *wakePrios,
                                         uint32_t wakeCount,
                                         uint32_t bcastSpi,
                                         bool mutePpi27) {
    if (!gDist || !armcpu_gic_ready || bootCpu >= 8U || wakeCount > 12U || gS2GicSaved.active) {
        return false;
    }
    const uintptr_t rd = __atomic_load_n(&gCoreRedist[bootCpu], __ATOMIC_ACQUIRE);
    if (!rd) return false;
    const uint64_t bootAff = __atomic_load_n(&gCoreAff[bootCpu], __ATOMIC_ACQUIRE);
    uint32_t words = (read32(gDist, 0x04) & 0x1fU) + 1U;
    if (words < 2U) return false;
    if (words > 32U) words = 32U;

    gS2GicSaved.active = true;
    gS2GicSaved.mutedPpi27 = false;
    gS2GicSaved.bootCpu = bootCpu;
    gS2GicSaved.words = words;
    gS2GicSaved.savedCtlr = read32(gDist, 0);
    gS2GicSaved.trackedCount = 0;
    const uintptr_t sgi = rd + 0x10000;
    gS2GicSaved.savedGicrEnable = read32(sgi, 0x100);

    for (uint32_t w = 1U; w < words; ++w) {
        gS2GicSaved.savedEnable[w] = read32(gDist, 0x100 + 4U * w);
    }
    for (uint32_t i = 0; i < wakeCount; ++i) {
        if (wakeSpis) s2GicTrackSpi(wakeSpis[i]);
    }
    if (bcastSpi >= 32U && bcastSpi < 1020U) {
        s2GicTrackSpi(bcastSpi);
    }

    for (uint32_t w = 1U; w < words; ++w) {
        write32(gDist, 0x180 + 4U * w, 0xffffffffU);
    }
    if (!waitClear(gDist, 0, 1U << 31)) {
        s2GicRestoreUnlocked();
        return false;
    }

    uint32_t keep[32] = {};
    for (uint32_t i = 0; i < wakeCount; ++i) {
        const uint32_t id = wakeSpis ? wakeSpis[i] : 0U;
        if (id < 32U || (id / 32U) >= words) continue;
        const uint8_t prio = wakePrios ? wakePrios[i] : 0x40U;
        write8(gDist, 0x400 + id, prio);
        write64(gDist, 0x6000 + 8U * id, bootAff);
        keep[id / 32U] |= (1U << (id % 32U));
    }
    if (bcastSpi >= 32U && (bcastSpi / 32U) < words) {
        write8(gDist, 0x400 + bcastSpi, 0x80U);
        write64(gDist, 0x6000 + 8U * bcastSpi, bootAff);
        write32(gDist, 0x280 + 4U * (bcastSpi / 32U), 1U << (bcastSpi % 32U));
    }
    if (gSpiIpi && !__atomic_load_n(&armcpu_hw_sgi_enabled, __ATOMIC_ACQUIRE)) {
        for (uint32_t c = 0; c < 8U; ++c) {
            const uint32_t id = kIpiSpiBase + c;
            if ((id / 32U) < words) keep[id / 32U] |= (1U << (id % 32U));
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t w = 1U; w < words; ++w) {
        if (keep[w]) write32(gDist, 0x100 + 4U * w, keep[w]);
    }
    write32(gDist, 0, gS2GicSaved.savedCtlr);
    if ((gS2GicSaved.savedCtlr & 0x12U) != 0x12U || !waitClear(gDist, 0, 1U << 31)) {
        (void)s2GicRestoreUnlocked();
        return false;
    }
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");

    // Readback-verify every wake SPI is routed to bootCpu and enabled in GICD.
    for (uint32_t i = 0; i < wakeCount; ++i) {
        const uint32_t id = wakeSpis ? wakeSpis[i] : 0U;
        if (id < 32U || (id / 32U) >= words) continue;
        const uint64_t rbAff = read64(gDist, 0x6000 + 8U * id) & 0xff00ffffffULL;
        const uint32_t rbEn = read32(gDist, 0x100 + 4U * (id / 32U)) & (1U << (id % 32U));
        if (rbAff != (bootAff & 0xff00ffffffULL) || rbEn == 0U) {
            s2GicRestoreUnlocked();
            return false;
        }
    }

    if (mutePpi27) {
        __atomic_fetch_or(&gS2IdlePpi27MuteMask, 1U << bootCpu, __ATOMIC_RELEASE);
        gS2GicSaved.mutedPpi27 = true;
        write32(sgi, 0x180, (1U << kVirtualTimerPpi) | (1U << kPmuPpi));
        write32(sgi, 0x280, (1U << kVirtualTimerPpi) | (1U << kPmuPpi));
        if (!waitClear(rd, 0x00, 1U << 3)) {
            s2GicRestoreUnlocked();
            return false;
        }
        __asm__ volatile("dsb sy\n\tisb" ::: "memory");
        if ((read32(sgi, 0x100) & (1U << kVirtualTimerPpi)) != 0U) {
            s2GicRestoreUnlocked();
            return false;
        }
    }
    return true;
}

extern "C" bool opd2404_s2idle_gic_exit(void) {
    return s2GicRestoreUnlocked();
}

// Capture-before-clear read-only GIC snapshot for wake arbitration & diagnostics.
extern "C" bool opd2404_s2idle_gic_snapshot(uint32_t bootCpu,
                                            const uint32_t *spis,
                                            uint32_t count,
                                            uint32_t *pendMaskOut,
                                            uint32_t *actMaskOut,
                                            uint32_t *gicrPendOut) {
    if (!gDist || !armcpu_gic_ready || bootCpu >= 8U || count > 32U) return false;
    const uint32_t words = (read32(gDist, 0x04) & 0x1fU) + 1U;
    uint32_t pm = 0, am = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t id = spis ? spis[i] : 0U;
        if (id < 32U || (id / 32U) >= words) continue;
        const uint32_t bit = 1U << (id % 32U);
        if (read32(gDist, 0x200 + 4U * (id / 32U)) & bit) pm |= (1U << i);
        if (read32(gDist, 0x300 + 4U * (id / 32U)) & bit) am |= (1U << i);
    }
    uint32_t rp = 0;
    const uintptr_t rd = __atomic_load_n(&gCoreRedist[bootCpu], __ATOMIC_ACQUIRE);
    if (rd != 0) {
        rp = read32(rd + 0x10000, 0x200);
    }
    if (pendMaskOut) *pendMaskOut = pm;
    if (actMaskOut) *actMaskOut = am;
    if (gicrPendOut) *gicrPendOut = rp;
    return true;
}

// Awake diagnostic probe: read live GICD routing, priority, and flags for any SPI (e.g. INTID 513).
extern "C" bool opd2404_s2idle_gic_probe_spi(uint32_t intid,
                                             int32_t *cpuOut,
                                             uint64_t *routerOut,
                                             uint32_t *prioOut,
                                             uint32_t *flagsOut) {
    if (!gDist || !armcpu_gic_ready || intid < 32U || intid >= 1020U) return false;
    const uint32_t words = (read32(gDist, 0x04) & 0x1fU) + 1U;
    if ((intid / 32U) >= words) return false;
    const uint32_t woff = 4U * (intid / 32U);
    const uint32_t bit = 1U << (intid % 32U);
    const uint64_t router = read64(gDist, 0x6000 + 8U * intid);
    const uint64_t aff = router & 0xff00ffffffULL;
    int32_t matchedCpu = -1;
    for (uint32_t c = 0; c < 8U; ++c) {
        if ((__atomic_load_n(&gCoreAff[c], __ATOMIC_ACQUIRE) & 0xff00ffffffULL) == aff) {
            matchedCpu = static_cast<int32_t>(c);
            break;
        }
    }
    const uint32_t prio = read8(gDist, 0x400 + intid);
    const uint32_t cfg = read32(gDist, 0xc00 + (intid / 16U) * 4U);
    const uint32_t shift = (intid % 16U) * 2U + 1U;
    uint32_t fl = 0;
    if (read32(gDist, 0x100 + woff) & bit) fl |= 1U; // enabled
    if (read32(gDist, 0x200 + woff) & bit) fl |= 2U; // pending
    if (read32(gDist, 0x300 + woff) & bit) fl |= 4U; // active
    if ((cfg >> shift) & 1U) fl |= 8U;               // edge
    if (read32(gDist, 0x80 + woff) & bit) fl |= 16U; // group1
    if (cpuOut) *cpuOut = matchedCpu;
    if (routerOut) *routerOut = router;
    if (prioOut) *prioOut = prio;
    if (flagsOut) *flagsOut = fl;
    return true;
}

extern "C" void opd2404_s2idle_gic_clear_pending_spi(uint32_t intid) {
    if (!gDist || !armcpu_gic_ready || intid < 32U || intid >= 1020U) return;
    write32(gDist, 0x280 + 4U * (intid / 32U), 1U << (intid % 32U));
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
}

extern "C" bool opd2404_s2idle_gic_disable_spi(uint32_t intid) {
    if (!gDist || !armcpu_gic_ready || intid < 32U || intid >= 1020U) return false;
    const uint32_t words = (read32(gDist, 0x04) & 0x1fU) + 1U;
    if ((intid / 32U) >= words) return false;
    const uint32_t woff = 4U * (intid / 32U);
    const uint32_t bit = 1U << (intid % 32U);
    // 1. Disable SPI and wait for distributor RWP.
    write32(gDist, 0x180 + woff, bit); // GICD_ICENABLER
    if (!waitClear(gDist, 0, 1U << 31)) return false;
    if ((read32(gDist, 0x100 + woff) & bit) != 0U) return false;
    // 2. Clear clearable pending state (never blindly write ICACTIVER on unknown owner).
    // Allow bounded cross-clock-domain sync (AOSS 19.2 MHz -> GIC) up to ~50 us before failing.
    for (unsigned attempt = 0; attempt < 25U; ++attempt) {
        write32(gDist, 0x280 + woff, bit); // GICD_ICPENDR
        __asm__ volatile("dsb sy\n\tisb" ::: "memory");
        if ((read32(gDist, 0x200 + woff) & bit) == 0U) break;
        IODelay(2);
    }
    // 3. Re-check both pending and active; fail explicitly if line remains latched/active.
    if ((read32(gDist, 0x200 + woff) & bit) != 0U) return false;
    if ((read32(gDist, 0x300 + woff) & bit) != 0U) return false;
    return true;
}

// Re-verify GICD_CTLR, GICD_IROUTER, GICD_ISENABLER, and inactive state for a
// critical wake SPI (such as CNTBase0 broadcast timer SPI 38/40) before boot CPU
// enters C4/D4 or WFI. Caller keeps timer output masked until this returns true.
extern "C" bool opd2404_s2idle_gic_ensure_spi_enabled(uint32_t intid, uint32_t cpu) {
    if (!gDist || !armcpu_gic_ready || intid < 32U || intid >= 1020U || cpu >= 8U) return false;
    const uint32_t words = (read32(gDist, 0x04) & 0x1fU) + 1U;
    if ((intid / 32U) >= words) return false;
    const uint32_t woff = 4U * (intid / 32U);
    const uint32_t bit = 1U << (intid % 32U);
    if ((read32(gDist, 0x300 + woff) & bit) != 0U) return false;
    const uint64_t targetAff = __atomic_load_n(&gCoreAff[cpu], __ATOMIC_ACQUIRE);
    write64(gDist, 0x6000 + 8U * intid, targetAff);
    write32(gDist, 0x100 + woff, bit);
    if (!waitClear(gDist, 0, 1U << 31)) return false;
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    if ((read32(gDist, 0) & 0x12U) != 0x12U) return false;
    const uint64_t rbAff = read64(gDist, 0x6000 + 8U * intid) & 0xff00ffffffULL;
    const uint32_t rbEn = read32(gDist, 0x100 + woff) & bit;
    const uint32_t rbAct = read32(gDist, 0x300 + woff) & bit;
    return (rbAff == (targetAff & 0xff00ffffffULL)) && (rbEn != 0U) && (rbAct == 0U);
}
