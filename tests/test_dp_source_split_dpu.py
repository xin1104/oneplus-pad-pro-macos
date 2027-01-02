# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for SM8650 4K DP Source-Split DPU pipeline and external UBWC safety."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DP_SRC = (ROOT / "package/PadDp.cpp").read_text(encoding="utf-8")
EXT_SRC = (ROOT / "package/PadExternalDisplay.cpp").read_text(encoding="utf-8")
CXX = os.environ.get("CXX", "c++")


def extract_section(source: str, start_marker: str, end_marker: str) -> str:
    a = source.index(start_marker)
    b = source.index(end_marker, a)
    return source[a:b]


class DpSourceSplitDpuTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which(CXX), "需要 C++17 编译器")
    def test_dp_dpu_source_split_stop_and_cleanup_flush(self):
        dp_dpu_code = extract_section(
            DP_SRC,
            "void dpDpuProgramSspp(",
            "bool dpDpuStartTestBarsLocked()",
        )
        harness = r"""
#include <cassert>
#include <cstdint>
#include <unordered_map>
#include <vector>
#include "PadDpuColor.h"
#include "PadDp.h"

constexpr uint32_t kDpuVig0     = 0x05000u;
constexpr uint32_t kDpuCtl1     = 0x17000u;
constexpr uint32_t kDpuDma4     = 0x2d000u;
constexpr uint32_t kDpuDma5     = 0x2f000u;
constexpr uint32_t kDpuIntf0    = 0x35000u;
constexpr uint32_t kDpuLm4      = 0x49000u;
constexpr uint32_t kDpuLm5      = 0x4a000u;
constexpr uint32_t kDpuMerge3d2 = 0x51000u;
constexpr uint32_t kDpuPp4      = 0x6e000u;
constexpr uint32_t kDpuPp5      = 0x6f000u;
constexpr uint32_t kDpStateCtrl     = 0x008u;
constexpr uint32_t kDpMainlinkReady = 0x040u;
constexpr uint32_t OPD2404_DPU_CLIENT_DP = 1u << 1;

struct RegWrite { uint32_t bank; uint32_t off; uint32_t val; };
static std::unordered_map<uint32_t, uint32_t> gMdssRegs, gLinkRegs;
static std::vector<RegWrite> gWrites;

static bool gBusLive = true;
static bool gPowerRefResult = true;
static bool gConcurrentLift = false;
static uint32_t gLiftGen = 0;
static bool gAutoClearDetachFlush = true;
static int gSmmuRearmCalls = 0, gVbifInitCalls = 0, gQosInvCalls = 0;
static int gPerfCalls = 0, gRmAcqCalls = 0, gRmRelCalls = 0, gQuietCalls = 0;
static bool gDenyQuiet = false, gDowngradeTrain = false, gFailTrain = false;
static unsigned gProgramCalls = 0;
static unsigned gLastPerfLayers = 0;
static bool gLastPerfDpActive = false;
static uint32_t gLastQosPipe[10] = {};
static bool gLastQosUbwc[10] = {};

static uint32_t rd32(uintptr_t base, uint32_t off) {
    auto &m = (base == 1u) ? gMdssRegs : gLinkRegs;
    auto it = m.find(off);
    return it != m.end() ? it->second : 0u;
}

static void wr32(uintptr_t base, uint32_t off, uint32_t val) {
    gWrites.push_back({static_cast<uint32_t>(base), off, val});
    auto &m = (base == 1u) ? gMdssRegs : gLinkRegs;
    m[off] = val;
    if (base == 1u && off == kDpuCtl1 + 0x018u && gAutoClearDetachFlush &&
        gMdssRegs[kDpuIntf0 + 0x000u] != 0u) {
        // Hardware VSYNC latches and clears CTL_FLUSH while INTF_0 is still running.
        m[off] = 0u;
    }
}

static void IODelay(unsigned) {}
static void IOSleep(unsigned) {}
static bool waitMask(uintptr_t base, uint32_t off, uint32_t mask, uint32_t expect, unsigned, unsigned) {
    return (rd32(base, off) & mask) == expect;
}

struct Region { uintptr_t va = 0; };
struct DpState {
    Region mdss{1u}, dpLink{2u};
    bool trained = true, linkClkOn = true, pixelClkOn = true, mainlinkReady = true;
    uint32_t mainlinkReadyRaw = 1u;
    uint32_t linkRateKhz = 540000u;
    uint8_t linkLanes = 4u, altOri = 0u;
    uint8_t dpcd[16] = {0x12, 0x14, 0xc4};
    bool dpcdOk = true;
    bool dpuActive = false, dpuRestarting = false, dpuDual = false, dpuNeedDualCleanup = false;
    inline void setDpuActive(bool v) { dpuActive = v; }
    uint32_t dpuWidth = 0, dpuHeight = 0, dpuIova = 0, dpuStride = 0, dpuFlips = 0;
    bool audioEnabled = false, sinkChanged = false;
    uint32_t audioChannels = 2u;
    uint8_t verifyPendingTicks = 0;
    PadDpTiming modes[4] = {};
    unsigned modeCount = 2;
} gDp;

static bool ensureMapped() { return true; }
static bool dpDpuEnsureMapped() { return true; }
static bool dpQuietLocked() {
    if (!gDp.audioEnabled) return true;
    if (gDenyQuiet) return false;
    gDp.audioEnabled = false;
    ++gQuietCalls;
    return true;
}
static uint32_t linkBudget(uint8_t lanes, uint32_t rate) {
    if (lanes != 1 && lanes != 2 && lanes != 4) return 0;
    if (rate != 162000u && rate != 270000u && rate != 540000u && rate != 810000u) return 0;
    return static_cast<uint32_t>(static_cast<uint64_t>(rate) * lanes * 1000u / 3150u);
}
static bool modeFitsBudget(const PadDpTiming &m, uint8_t lanes, uint32_t rate) {
    if (gDp.sinkChanged || !m.pixelClockKhz || m.pixelClockKhz > linkBudget(lanes, rate)) return false;
    for (unsigned i = 0; i < gDp.modeCount; ++i) {
        const auto &t = gDp.modes[i];
        if (m.pixelClockKhz == t.pixelClockKhz && m.refreshHz == t.refreshHz &&
            m.hActive == t.hActive && m.hBlank == t.hBlank && m.hFrontPorch == t.hFrontPorch &&
            m.hSyncWidth == t.hSyncWidth && m.hSyncNeg == t.hSyncNeg &&
            m.vActive == t.vActive && m.vBlank == t.vBlank && m.vFrontPorch == t.vFrontPorch &&
            m.vSyncWidth == t.vSyncWidth && m.vSyncNeg == t.vSyncNeg) return true;
    }
    return false;
}
static bool streamAllowed(const PadDpTiming &m) {
    return gDp.trained && modeFitsBudget(m, gDp.linkLanes, gDp.linkRateKhz);
}
static bool dpTrainAt(uint32_t rate, uint8_t lanes, bool) {
    if (gFailTrain) { gDp.trained = false; return false; }
    gDp.linkRateKhz = gDowngradeTrain ? 270000u : rate;
    gDp.linkLanes = lanes;
    gDp.trained = true;
    return true;
}
static bool dpProgramStream(const PadDpTiming &m, bool, bool = true) {
    if (!streamAllowed(m)) return false;
    ++gProgramCalls;
    gDp.pixelClkOn = true;
    return true;
}
static void opd2404_ext_vblank_enable(bool) {}
static bool opd2404_dpu_bus_live() { return gBusLive; }
static uint32_t opd2404_dpu_lift_gen() { return gLiftGen; }
static bool opd2404_dpu_power_ref(uint32_t, bool on) {
    if (on && !gPowerRefResult) return false;
    if (on && (!gBusLive || gConcurrentLift)) {
        gBusLive = true;
        gConcurrentLift = false;
        ++gLiftGen;
    }
    return true;
}
static bool native_ufs_dpu_smmu_rearm() { ++gSmmuRearmCalls; return true; }
static bool opd2404_dpu_vbif_init() { ++gVbifInitCalls; return true; }
static void opd2404_dpu_invalidate_qos_cache() { ++gQosInvCalls; }
static void opd2404_dpu_update_perf(unsigned, unsigned layers, bool, bool, bool dpActive, bool) {
    ++gPerfCalls;
    gLastPerfLayers = layers;
    gLastPerfDpActive = dpActive;
}
static bool opd2404_dpu_rm_acquire_dp() { ++gRmAcqCalls; return true; }
static void opd2404_dpu_rm_release_dp() { ++gRmRelCalls; }
static void opd2404_dpu_setup_pipe_qos(unsigned pipeIdx, bool isUbwc, bool, bool, bool) {
    assert(pipeIdx < 10u);
    gLastQosPipe[pipeIdx]++;
    gLastQosUbwc[pipeIdx] = isUbwc;
}
""" + dp_dpu_code + r"""
static int findWrite(uint32_t off, uint32_t val, int after = 0) {
    for (int i = after; i < static_cast<int>(gWrites.size()); ++i) {
        if (gWrites[i].bank == 1u && gWrites[i].off == off && gWrites[i].val == val) return i;
    }
    return -1;
}

static size_t mdssWriteCount() {
    size_t n = 0;
    for (const auto &w : gWrites) {
        if (w.bank == 1u) ++n;
    }
    return n;
}

int main() {
    const PadDpTiming mode1440{241500, 2560, 160, 48, 32, 1440, 41, 3, 5, 60, 0, 0, 0};
    const PadDpTiming mode4k{533250, 3840, 160, 48, 32, 2160, 62, 3, 5, 60, 0, 0, 1};
    const PadDpTiming modeOdd{148500, 1921, 280, 88, 44, 1080, 45, 4, 5, 60, 0, 0, 0};
    const PadDpTiming modeHuge{533250, 5122, 160, 48, 32, 2160, 62, 3, 5, 60, 0, 0, 0};

    gDp.modes[0] = mode1440;
    gDp.modes[1] = mode4k;

    // Seed VIG0 with UBWC CDP=0xf and UBWC fetch bits to prove dpDpuProgramSspp never copies QoS/CDP from VIG0.
    gMdssRegs[kDpuVig0 + 0x048u] = 0x87u | (3u << 18);
    gMdssRegs[kDpuVig0 + 0x060u] = 0xdead0001u;
    gMdssRegs[kDpuVig0 + 0x134u] = 0xfu;
    gMdssRegs[kDpuVig0 + 0x330u] = 0u; // simulate zeroed VIG0 CLK_CTRL -> must fall back to 0x4
    gLinkRegs[kDpMainlinkReady] = 1u;

    // 1. Odd width & width > 5120 must be rejected cleanly before touching DPU or DP link.
    assert(!dpDpuStartLocked(modeOdd, 0x30000000u, 7680u, false));
    assert(!dpDpuStartLocked(modeHuge, 0x30000000u, 20488u, false));
    assert(gWrites.empty());

    // 2. Power ref failure must abort without touching DPU MMIO (bank 1).
    gPowerRefResult = false;
    assert(!dpDpuStartLocked(mode1440, 0x30000000u, 10240u, false));
    assert(mdssWriteCount() == 0u);
    gPowerRefResult = true;

    // 3. Cold boot straight into dual=0 (2560x1440) after MDSS deep sleep:
    //    must rearm SMMU/VBIF/QoS and NOT flush MERGE_3D_2/LM_5/DMA5 (no CTL_FLUSH[23] stuck risk).
    gBusLive = false;
    gDp.dpuNeedDualCleanup = true;
    gWrites.clear();
    assert(dpDpuStartLocked(mode1440, 0x30000000u, 10240u, false));
    assert(gSmmuRearmCalls == 1 && gVbifInitCalls == 1 && gQosInvCalls == 1);
    assert(gPerfCalls == 1 && gLastPerfLayers == 1u && gLastPerfDpActive);
    assert(gMdssRegs[kDpuDma4 + 0x010u] == 0u);
    assert(gMdssRegs[kDpuDma4 + 0x048u] == 0x87u);
    assert(gMdssRegs[kDpuDma4 + 0x330u] == 0x4u);
    assert(gMdssRegs[kDpuDma4 + 0x060u] == 0u);
    assert(gMdssRegs[kDpuDma4 + 0x134u] == 0u);
    assert(gMdssRegs[kDpuDma4 + 0x108u] == ((1440u << 16) | 2560u));
    assert(gMdssRegs[kDpuCtl1 + 0x0c8u] == 2u);
    assert(gMdssRegs[kDpuCtl1 + 0x0ccu] == 0u);
    assert(gMdssRegs[kDpuCtl1 + 0x100u] == 0u);
    const uint32_t expectedColdFlush = (1u << 13) | (1u << 10) | (1u << 31) | (1u << 30) | (1u << 17);
    assert(findWrite(kDpuCtl1 + 0x018u, expectedColdFlush) >= 0);

    // 4. Switch to 4K 3840x2160 (dual=1) with DP audio enabled:
    //    refuse an unacknowledged stop before any DPU writes, then verify Source-Split.
    gDp.audioEnabled = true;
    gWrites.clear();
    gDenyQuiet = true;
    assert(!dpDpuStartLocked(mode4k, 0x30000000u, 15360u, false));
    assert(gDp.audioEnabled && gDp.dpuActive && gWrites.empty());
    gDenyQuiet = false;
    assert(dpDpuStartLocked(mode4k, 0x30000000u, 15360u, false));
    assert(gDp.dpuDual);
    assert(gLastPerfLayers == 2u && gLastPerfDpActive);
    assert(gQuietCalls == 1);
    assert(gMdssRegs[kDpuDma4 + 0x010u] == 0u);
    assert(gMdssRegs[kDpuDma5 + 0x010u] == 1920u);
    assert(gMdssRegs[kDpuLm5 + 0x000u] == (1u << 31));
    assert(gMdssRegs[kDpuCtl1 + 0x0c8u] == 0x22u);
    assert(gMdssRegs[kDpuCtl1 + 0x0ccu] == 0x22u);
    assert(gMdssRegs[kDpuMerge3d2 + 0x000u] == 0u);
    assert(gMdssRegs[kDpuMerge3d2 + 0x004u] == 3u);
    assert(gMdssRegs[kDpuCtl1 + 0x0e4u] == (1u << 2));
    assert(gMdssRegs[kDpuCtl1 + 0x100u] == (1u << 2));
    const uint32_t expectedDualFlush = expectedColdFlush | (1u << 14) | (1u << 20) | (1u << 23);
    assert(findWrite(kDpuCtl1 + 0x018u, expectedDualFlush) >= 0);

    // 5. Flip in dual=1 with hFlip=1 and solidBlack=1:
    //    verify OUT_XY stays 0/1920, hFlip swaps sx cleanly, solidBlack disables UBWC.
    assert(dpDpuFlipLocked(0x34000000u, 15360u, 3840u, 2160u, false, 0x42475241u, 0u, false, 0u, 0u, 0u, 1u));
    assert(gMdssRegs[kDpuDma4 + 0x008u] == 1920u && gMdssRegs[kDpuDma4 + 0x010u] == 0u);
    assert(gMdssRegs[kDpuDma5 + 0x008u] == 0u && gMdssRegs[kDpuDma5 + 0x010u] == 1920u);
    assert(dpDpuFlipLocked(0x34000000u, 15360u, 3840u, 2160u, true, 0x42475241u, 0u, true, 4096u, 256u, 0u, 1u));
    assert(gMdssRegs[kDpuDma4 + 0x038u] == 0x80400000u);
    assert(gMdssRegs[kDpuDma4 + 0x048u] == 0x87u);
    assert(!gLastQosUbwc[8] && !gLastQosUbwc[9]);

    // 6. Stop dual=1 -> verify two-phase detach flushes BEFORE stopping INTF_0,
    //    then transition back to dual=0 (2560x1440) -> verify cleanupDual clears LM_5 and flushes MERGE_3D_2!
    gWrites.clear();
    dpDpuStopLocked();
    const uint32_t detachFlush = (1u << 13) | (1u << 10) | (1u << 17) | (1u << 14) | (1u << 20);
    const int idxDetach = findWrite(kDpuCtl1 + 0x018u, detachFlush);
    const int idxIntfOff = findWrite(kDpuIntf0 + 0x000u, 0u);
    assert(idxDetach >= 0 && idxIntfOff > idxDetach);
    assert(gDp.dpuNeedDualCleanup);
    assert(gMdssRegs[kDpuLm5 + 0x000u] == 0u);
    assert(gMdssRegs[kDpuMerge3d2 + 0x004u] == 0u);

    gWrites.clear();
    assert(dpDpuStartLocked(mode1440, 0x30000000u, 10240u, false));
    assert(!gDp.dpuDual);
    assert(!gDp.dpuNeedDualCleanup);
    assert(gMdssRegs[kDpuLm5 + 0x000u] == 0u);
    assert(gMdssRegs[kDpuMerge3d2 + 0x004u] == 0u);
    assert(gMdssRegs[kDpuCtl1 + 0x100u] == (1u << 2));
    assert(findWrite(kDpuCtl1 + 0x018u, expectedDualFlush) >= 0);

    // 7. Subsequent dual=0 -> dual=0 switch no longer triggers cleanupDual.
    gWrites.clear();
    assert(dpDpuStartLocked(mode1440, 0x30000000u, 10240u, false));
    assert(gMdssRegs[kDpuCtl1 + 0x100u] == 0u);
    assert(findWrite(kDpuCtl1 + 0x018u, expectedColdFlush) >= 0);

    // 8. Mode-switch failure leaves gDp.trained=false while dpuRestarting=true: rollback MUST retrain and recover!
    dpDpuStopLocked();
    gDp.dpuRestarting = true;
    gDp.trained = false;
    assert(dpDpuStartLocked(mode1440, 0x30000000u, 10240u, false));
    assert(gDp.trained && gDp.dpuActive);

    // 9. Concurrent MDSS collapse/lift between bus_live() and power_ref() detected via lift_gen -> rearm SMMU/VBIF!
    gBusLive = true;
    gConcurrentLift = true;
    const int rearmBefore = gSmmuRearmCalls;
    const int vbifBefore = gVbifInitCalls;
    const int qosBefore = gQosInvCalls;
    assert(dpDpuStartLocked(mode1440, 0x30000000u, 10240u, false));
    assert(gSmmuRearmCalls == rearmBefore + 1);
    assert(gVbifInitCalls == vbifBefore + 1);
    assert(gQosInvCalls == qosBefore + 1);

    // 10. Over-budget / downgraded / failed retrain rejection without corrupting active stream.
    gWrites.clear();
    const unsigned progBefore = gProgramCalls;
    gDp.linkRateKhz = 270000u;
    assert(!dpDpuStartLocked(mode4k, 0x30000000u, 15360u, false));
    assert(gWrites.empty() && gDp.dpuActive && gProgramCalls == progBefore);
    gDp.linkRateKhz = 540000u;
    gDowngradeTrain = true;
    assert(!dpDpuStartLocked(mode4k, 0x30000000u, 15360u, false));
    assert(!gDp.dpuActive && gProgramCalls == progBefore);
    gDp.linkRateKhz = 540000u;
    gDp.dpuRestarting = true;
    gDowngradeTrain = false;
    gFailTrain = true;
    assert(!dpDpuStartLocked(mode1440, 0x30000000u, 10240u, false));
    assert(!gDp.trained && !gDp.dpuActive && gProgramCalls == progBefore);
    assert(gDp.verifyPendingTicks == 2u);
    {
        // Verify DPCD 0x0202..0x0205 sink link lock checker on 1, 2, and 4 lanes.
        const uint8_t ok4[4] = {0x77, 0x77, 0x81, 0x01};
        const uint8_t ok2[4] = {0x77, 0x00, 0x01, 0x01};
        const uint8_t ok1[4] = {0x07, 0x00, 0x01, 0x01};
        const uint8_t badPort0[4] = {0x77, 0x77, 0x81, 0x00};
        const uint8_t badAlign[4] = {0x77, 0x77, 0x80, 0x01};
        const uint8_t badLane3[4] = {0x77, 0x17, 0x81, 0x01};
        assert(pad_dp_sink_link_locked(ok4, 4));
        assert(pad_dp_sink_link_locked(ok2, 2));
        assert(pad_dp_sink_link_locked(ok1, 1));
        assert(!pad_dp_sink_link_locked(ok2, 4));
        assert(!pad_dp_sink_link_locked(badPort0, 4));
        assert(!pad_dp_sink_link_locked(badAlign, 4));
        assert(!pad_dp_sink_link_locked(badLane3, 4));
        assert(!pad_dp_sink_link_locked(ok4, 3));
        assert(!pad_dp_sink_link_locked(nullptr, 4));
    }
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "dp_dpu_test"
            subprocess.run(
                [CXX, "-std=c++17", "-Wall", "-Wextra", "-Wno-address", "-Werror",
                 "-I", str(ROOT / "package"), "-x", "c++", "-", "-o", str(exe)],
                input=harness, text=True, check=True,
            )
            subprocess.run([str(exe)], cwd=td, check=True, timeout=5)

    def test_set_digital_out_mode_full_chain_and_atomic_ready_snapshot(self):
        dp_state = extract_section(DP_SRC, "static constexpr unsigned kMaxEdidBytes", "DpState gDp;")
        dp_hw_blocked = extract_section(DP_SRC, "bool dpHardwareBlocked() {", "\n}") + "}\n"
        dp_budget_and_quiet = extract_section(DP_SRC, "uint32_t linkBudget(", "bool dpProgramStream(")
        dp_dpu_code = extract_section(DP_SRC, "void dpDpuProgramSspp(", "bool dpDpuStartTestBarsLocked()")
        dp_ready_and_max = (
            extract_section(DP_SRC, "bool opd2404_dp_is_ready(", "unsigned opd2404_dp_get_edid(")
            + extract_section(DP_SRC, "bool opd2404_dp_dpu_start(", "bool opd2404_dp_dpu_flip(")
            + extract_section(DP_SRC, "void opd2404_dp_dpu_stop(", "bool opd2404_dp_quiet_for_ddr(")
            + extract_section(DP_SRC, "uint32_t opd2404_dp_max_pclk_khz(", "bool opd2404_dp_audio_edid_supported(")
        )
        ext_constants = extract_section(EXT_SRC, "constexpr uint64_t kExtColorID ", "volatile uint32_t gExtStats")
        ext_set_mode = extract_section(EXT_SRC, "    IOReturn setDigitalOutMode(", "    bool validateSwap(")
        harness = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>
#include "PadDp.h"
#include "PadDpuColor.h"

using IOReturn = int;
using IOLock = int;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnBadArgument = -1;
constexpr IOReturn kIOReturnNotReady = -2;
static void IOLockLock(IOLock *) {}
static void IOLockUnlock(IOLock *) {}
static void IOLog(const char *, ...) {}
static void IODelay(unsigned) {}
static void IOSleep(unsigned) {}
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }

constexpr uint32_t kDpuVig0     = 0x05000u;
constexpr uint32_t kDpuCtl1     = 0x17000u;
constexpr uint32_t kDpuDma4     = 0x2d000u;
constexpr uint32_t kDpuDma5     = 0x2f000u;
constexpr uint32_t kDpuIntf0    = 0x35000u;
constexpr uint32_t kDpuLm4      = 0x49000u;
constexpr uint32_t kDpuLm5      = 0x4a000u;
constexpr uint32_t kDpuMerge3d2 = 0x51000u;
constexpr uint32_t kDpuPp4      = 0x6e000u;
constexpr uint32_t kDpuPp5      = 0x6f000u;
constexpr uint32_t kDpStateCtrl     = 0x008u;
constexpr uint32_t kDpMainlinkReady = 0x040u;
constexpr uint32_t OPD2404_DPU_CLIENT_DP = 1u << 1;

struct Region { uintptr_t va = 0; uint64_t pa = 0; size_t size = 0; };
struct GeniI2c {};
struct IOBufferMemoryDescriptor {};
template <typename T> struct OSSharedPtr { T *p = nullptr; explicit operator bool() const { return p != nullptr; } };
using thread_t = void *;
""" + dp_state + r"""
static DpState gDp;
static IOLock gFakeLock = 1;

struct RegWrite { uint32_t bank; uint32_t off; uint32_t val; };
static std::unordered_map<uint32_t, uint32_t> gMdssRegs, gLinkRegs;
static std::vector<RegWrite> gWrites;

static bool gDenyQuiet = false;
static bool gFailTrainOnce = false;
static bool gAudioQuiesceHeld = false;
static unsigned gQuietCalls = 0, gQuietReleaseCalls = 0, gTrainCalls = 0, gMidModesetAudioBlocked = 0;
static bool gAudioQuiesceLinked = true;

static uint32_t rd32(uintptr_t base, uint32_t off) {
    auto &m = (base == 1u) ? gMdssRegs : gLinkRegs;
    auto it = m.find(off);
    return it != m.end() ? it->second : 0u;
}
static void wr32(uintptr_t base, uint32_t off, uint32_t val) {
    gWrites.push_back({static_cast<uint32_t>(base), off, val});
    auto &m = (base == 1u) ? gMdssRegs : gLinkRegs;
    m[off] = val;
    if (base == 1u && off == kDpuCtl1 + 0x018u && gMdssRegs[kDpuIntf0 + 0x000u] != 0u) {
        m[off] = 0u;
    }
}
static bool waitMask(uintptr_t base, uint32_t off, uint32_t mask, uint32_t expect, unsigned, unsigned) {
    return (rd32(base, off) & mask) == expect;
}
static bool opd2404_system_sleep_in_progress() { return false; }
static bool opd2404_usb_port_ready() { return true; }
static bool opd2404_audio_dp_quiesce(bool quiet) {
    if (!quiet) {
        if (gAudioQuiesceHeld) ++gQuietReleaseCalls;
        gAudioQuiesceHeld = false;
        return true;
    }
    ++gQuietCalls;
    if (gDenyQuiet || !gAudioQuiesceLinked) return false;
    gAudioQuiesceHeld = true;
    gDp.audioEnabled = false;
    return true;
}
""" + dp_hw_blocked + dp_budget_and_quiet + r"""
static bool ensureMapped() { return true; }
static bool dpDpuEnsureMapped() { return true; }
static bool dpTrainAt(uint32_t rate, uint8_t lanes, bool) {
    ++gTrainCalls;
    if (gFailTrainOnce) {
        gFailTrainOnce = false;
        gDp.setTrained(false);
        return false;
    }
    gDp.linkRateKhz = rate;
    gDp.linkLanes = lanes;
    gDp.setTrained(true);
    return true;
}
static bool dpProgramStream(const PadDpTiming &m, bool, bool = true) {
    if (!streamAllowed(m) || !dpQuietLocked()) return false;
    gDp.activeMode = m;
    gDp.setActiveModeValid(true);
    gDp.pixelClkOn = true;
    gDp.mainlinkReady = true;
    return true;
}
static void opd2404_ext_vblank_enable(bool) {}
static bool opd2404_dpu_bus_live() { return true; }
static uint32_t opd2404_dpu_lift_gen() { return 1u; }
static bool opd2404_dpu_power_ref(uint32_t, bool) { return true; }
static bool native_ufs_dpu_smmu_rearm() { return true; }
static bool opd2404_dpu_vbif_init() { return true; }
static void opd2404_dpu_invalidate_qos_cache() {}
static void opd2404_dpu_update_perf(unsigned, unsigned, bool, bool, bool, bool) {}
static bool opd2404_dpu_rm_acquire_dp() { return true; }
static void opd2404_dpu_rm_release_dp() {}
static void opd2404_dpu_setup_pipe_qos(unsigned, bool, bool, bool, bool) {}
""" + dp_dpu_code + dp_ready_and_max + ext_constants + r"""
static volatile uint32_t gExtStats[8] = {};
struct OriginalLegacySwapRequest {};
struct FakeTimer { unsigned cancels = 0; void cancelTimeout() { ++cancels; } };
struct FakeIOMFB {
    static void completeCurrentSwap() {}
};
using IOMobileFramebufferLegacy = FakeIOMFB;
static void native_legacy_set_refresh_properties(void *) {}

struct FakeExternalDisplayBase {
    virtual ~FakeExternalDisplayBase() = default;
    virtual IOReturn setDigitalOutMode(uint32_t, uint32_t) { return kIOReturnSuccess; }
};

struct FakeExternalDisplay : FakeExternalDisplayBase {
    bool connected = true;
    PadDpTiming modes[8] = {};
    unsigned modeCount = 0;
    unsigned activeModeIdx = 0;
    PadDpTiming activeMode{};
    uint32_t activeTimingID = kExtTimingBase;
    uint32_t activeColorID = kExtColorID;
    uint32_t activeWidth = 0, activeHeight = 0, vsyncHz = 60;
    uint64_t vsyncInterval = 0;
    FakeTimer fenceTimerObj{}, latchTimerObj{};
    FakeTimer *fenceTimer = &fenceTimerObj;
    FakeTimer *latchTimer = &latchTimerObj;
    const OriginalLegacySwapRequest *fenceFor = nullptr;
    const OriginalLegacySwapRequest *latchRequest = nullptr;
    bool fenceCaptured = false, transferred = true;
    uint32_t scratchIova = 0x30000000u, scratchStride = 0;
    unsigned slotReleases = 0, hotplugDrops = 0, poweredAnnouncements = 0, fallbackArms = 0;

    void installBootDimensions(uint32_t, uint32_t) {}
    void setProperty(const char *, uint32_t, unsigned) {}
    bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *) { return false; }
    void removeValidated(const OriginalLegacySwapRequest *) {}
    void releaseDirectSlots() {
        ++slotReleases;
        // Interleave: audio worker tries to check DP audio availability RIGHT after STOP ACK
        // and dpu_stop(), before dpu_start() finishes. Modeset guard MUST block audio
        // availability in both audio-active and audio-less modesets!
        if (gDp.modeSwitchActive && !opd2404_dp_audio_is_available()) {
            ++gMidModesetAudioBlocked;
        }
    }
    bool ensureScratch(uint32_t w, uint32_t) { scratchStride = w * 4u; return true; }
    void announcePowered(bool) { ++poweredAnnouncements; }
    void armFallbackVsync() { ++fallbackArms; }
    void handleHotplugOnGate(bool on) { if (!on) { connected = false; ++hotplugDrops; } }
""" + ext_set_mode + r"""
};

int main() {
    const PadDpTiming mode1440{241500, 2560, 160, 48, 32, 1440, 41, 3, 5, 60, 0, 0, 0};
    const PadDpTiming mode4k{533250, 3840, 160, 48, 32, 2160, 62, 3, 5, 60, 0, 0, 1};
    const PadDpTiming modeOver{700000, 3840, 160, 48, 32, 2160, 62, 3, 5, 90, 0, 0, 0};

    gDp.lock = &gFakeLock;
    gDp.mdss.va = 1u;
    gDp.dpLink.va = 2u;
    gDp.altSvid = 0xff01u;
    gDp.altMux = 2u;
    gDp.altHpd = 1u;
    gDp.dpcdOk = true;
    gDp.linkClkOn = true;
    gDp.linkRateKhz = 540000u;
    gDp.linkLanes = 4u;
    gDp.modes[0] = mode1440;
    gDp.modes[1] = mode4k;
    gDp.modes[2] = modeOver;
    gDp.modeCount = 3;
    gLinkRegs[kDpMainlinkReady] = 1u;

    // 1. Verify single-word atomic readySnap separates ready (bit 0) and active (bit 1).
    assert(!opd2404_dp_is_ready() && !opd2404_dp_is_active() && gDp.readySnap == 0u);
    gDp.setTrained(true);
    assert(!opd2404_dp_is_ready() && !opd2404_dp_is_active() && gDp.readySnap == 0u);
    gDp.setActiveModeValid(true);
    assert(opd2404_dp_is_ready() && !opd2404_dp_is_active() && gDp.readySnap == 1u);
    gDp.setSinkChanged(true);
    assert(!opd2404_dp_is_ready() && gDp.readySnap == 0u);
    gDp.setSinkChanged(false);
    assert(opd2404_dp_is_ready() && gDp.readySnap == 1u);

    // Bring up initial 1440p60 stream.
    assert(opd2404_dp_dpu_start(&mode1440, 0x30000000u, 10240u));
    assert(gDp.dpuActive && !gDp.dpuDual && opd2404_dp_is_ready() && opd2404_dp_is_active() && gDp.readySnap == 3u);

    FakeExternalDisplay disp;
    disp.modes[0] = mode1440;
    disp.modes[1] = mode4k;
    disp.modes[2] = modeOver;
    disp.modeCount = 3;
    disp.activeModeIdx = 0;
    disp.activeMode = mode1440;
    disp.activeTimingID = kExtTimingBase;
    disp.activeWidth = 2560;
    disp.activeHeight = 1440;

    // 2. Full-chain setDigitalOutMode with DP audio active and STOP ACK refused:
    //    must refuse BEFORE cancelling timers, releasing slots, or touching DPU MMIO,
    //    keeping the running 1440p60 stream completely alive (zero fake unplug).
    gDp.audioEnabled = true;
    gDenyQuiet = true;
    gWrites.clear();
    assert(disp.setDigitalOutMode(kExtColorID, kExtTimingBase + 1u) == kIOReturnNotReady);
    assert(gQuietCalls == 1u);
    assert(gWrites.empty());
    assert(disp.fenceTimerObj.cancels == 0u && disp.latchTimerObj.cancels == 0u);
    assert(disp.slotReleases == 0u && disp.hotplugDrops == 0u);
    assert(disp.connected && gDp.dpuActive && gDp.audioEnabled && opd2404_dp_is_ready());
    assert(disp.activeWidth == 2560u && disp.activeHeight == 1440u);

    // 3. Over-budget mode rejected before stopping active stream.
    gDenyQuiet = false;
    gWrites.clear();
    assert(disp.setDigitalOutMode(kExtColorID, kExtTimingBase + 2u) == kIOReturnNotReady);
    assert(gWrites.empty() && gDp.dpuActive && disp.slotReleases == 0u && disp.activeWidth == 2560u);

    // 4. Audio STOP ACK succeeds -> full-chain switch 1440p60 -> 4K60 succeeds with Source-Split,
    //    and mid-modeset audio restart attempt was blocked while guard stayed held until exit.
    gDp.audioEdidSupported = true;
    gMidModesetAudioBlocked = 0u;
    gWrites.clear();
    assert(disp.setDigitalOutMode(kExtColorID, kExtTimingBase + 1u) == kIOReturnSuccess);
    assert(gMidModesetAudioBlocked == 1u);
    assert(!gDp.modeSwitchActive && !gAudioQuiesceHeld);
    assert(!gDp.audioEnabled && gDp.dpuActive && gDp.dpuDual && opd2404_dp_is_ready() && opd2404_dp_is_active());
    assert(opd2404_dp_audio_is_available());
    assert(disp.activeWidth == 3840u && disp.activeHeight == 2160u && disp.hotplugDrops == 0u);

    // 5. Switch 4K60 -> 1440p60 where first retrain fails (drops gDp.trained & readySnap=0):
    //    setDigitalOutMode must roll back cleanly via canRollbackRetrain and restore 4K60, NOT fake-unplug,
    //    AND release modeset guard on rollback exit.
    gFailTrainOnce = true;
    assert(disp.setDigitalOutMode(kExtColorID, kExtTimingBase) == kIOReturnNotReady);
    assert(!gDp.modeSwitchActive && !gAudioQuiesceHeld);
    assert(disp.connected && disp.hotplugDrops == 0u);
    assert(gDp.dpuActive && gDp.dpuDual && gDp.trained && opd2404_dp_is_ready() && opd2404_dp_is_active());
    assert(disp.activeWidth == 3840u && disp.activeHeight == 2160u);
    assert(disp.activeTimingID == kExtTimingBase + 1u);

    // 6. Audio-less modeset (gDp.audioEnabled == false) while PadAudio is booting/failed
    //    (gDenyQuiet == true): must SUCCEED without invoking opd2404_audio_dp_quiesce(true),
    //    while still blocking mid-modeset opd2404_dp_audio_is_available().
    gDp.audioEnabled = false;
    gDenyQuiet = true;
    const unsigned quietCallsBefore = gQuietCalls;
    gMidModesetAudioBlocked = 0u;
    assert(disp.setDigitalOutMode(kExtColorID, kExtTimingBase) == kIOReturnSuccess);
    assert(gQuietCalls == quietCallsBefore);
    assert(gMidModesetAudioBlocked == 1u);
    assert(!gDp.modeSwitchActive && !gAudioQuiesceHeld);
    assert(gDp.dpuActive && !gDp.dpuDual && disp.activeWidth == 2560u && disp.activeHeight == 1440u);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "dp_full_chain_test"
            flags = [CXX, "-std=c++17", "-Wall", "-Wextra", "-Wno-address", "-Wno-unused-const-variable", "-Werror"]
            if os.environ.get("PAD_DP_SANITIZE"):
                flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
            subprocess.run(
                flags + ["-I", str(ROOT / "package"), "-x", "c++", "-", "-o", str(exe)],
                input=harness, text=True, check=True,
            )
            subprocess.run([str(exe)], cwd=td, check=True, timeout=5)

    def test_external_display_ubwc_companion_and_4k_contracts(self):
        self.assertIn('#include "PadDpuUbwc.h"', EXT_SRC)
        self.assertIn("opd2404_dpu_ubwc_ready()", EXT_SRC)
        self.assertIn("opd2404_retain_ubwc_companion(", EXT_SRC)
        self.assertIn("opd2404_ubwc_companion_matches(", EXT_SRC)
        self.assertIn("pad_dpu::ubwcCovers(", EXT_SRC)
        self.assertIn("if (s.ubwcActive && !useUbwc)", EXT_SRC)
        self.assertIn("if (slotIdx == -2)", EXT_SRC)
        self.assertIn("if (!started)", EXT_SRC)
        self.assertIn("stride <= 0xffffu && (stride & 3u) == 0u", EXT_SRC)
        self.assertIn("extIsHalf(fmt, planes) ? 8u : 4u", EXT_SRC)
        self.assertIn("isTen ? fmt : 0u", EXT_SRC)
        self.assertIn("!(cur.hActive & 1u)", EXT_SRC)


if __name__ == "__main__":
    unittest.main()
