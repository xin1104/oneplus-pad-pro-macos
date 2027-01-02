# SPDX-License-Identifier: BSD-2-Clause-Patent
"""v0.6.72 WCN7850 Wi-Fi 高吞吐优化、BAR0 MMIO 防冗余读与上游安全防护回归测试。"""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

from scripts import compose_pad_wifi

ROOT = Path(__file__).resolve().parents[1]
CXX = next((shutil.which(name) for name in ("g++", "clang++", "c++") if shutil.which(name)), None)


def _synthetic_wifi_probe() -> str:
    return (
        "constexpr unsigned kArenaBlocks = 16384;\n"
        "struct Arena { uint8_t *va; uint64_t iova; size_t bytes; struct { uint32_t off, size; bool used; } blocks[16384]; unsigned count; size_t used, peak; unsigned failures; } gArena;\n"
        "bool arenaInit() {\n"
        "    if (&native_ufs_extra_va == nullptr || !native_ufs_extra_va || !native_ufs_extra_bytes) return false;\n"
        "    gArena.va = native_ufs_extra_va; gArena.iova = native_ufs_extra_iova; gArena.bytes = native_ufs_extra_bytes;\n"
        "    gArena.blocks[0] = {4096, (uint32_t)(gArena.bytes - 4096), false}; gArena.count = 1;   // the first page is the interrupt sink\n"
        "    gArena.used = gArena.peak = 4096; gArena.failures = 0;\n"
        "    bzero(gArena.va, gArena.bytes);\n"
        "    return true;\n"
        "}\n"
        "void *arenaAlloc(size_t n, uint64_t *bus) {\n"
        "    n = (n + 63) & ~(size_t)63;\n"
        "    if (0) {\n"
        "        void *p = nullptr; uint32_t start = 0;\n"
        "        bzero(p, n);\n"
        "        if (bus) *bus = gArena.iova + start;\n"
        "        return p;\n"
        "    }\n"
        "    ++gArena.failures;\n"
        "    uint32_t freeTotal = 0, freeMax = 0;\n"
        "    for (unsigned i = 0; i < gArena.count; ++i) if (!gArena.blocks[i].used) {freeTotal += gArena.blocks[i].size; if (gArena.blocks[i].size > freeMax) freeMax = gArena.blocks[i].size;}\n"
        "    char line[96];\n"
        '    snprintf(line, sizeof line, "dma window full: want %zu free %u largest %u blocks %u", n, freeTotal, freeMax, gArena.count);\n'
        "    pLog(3, line);\n"
        "    // used blocks by size class: up to 4 KiB, 64 KiB, 512 KiB, larger (count and KiB)\n"
        "    uint32_t cnt[4] = {0, 0, 0, 0}, kib[4] = {0, 0, 0, 0}, big[4] = {0, 0, 0, 0};\n"
        "    for (unsigned i = 0; i < gArena.count; ++i) if (gArena.blocks[i].used) {\n"
        "        const uint32_t sz = gArena.blocks[i].size;\n"
        "        const unsigned c = sz <= 4096 ? 0 : sz <= 65536 ? 1 : sz <= 524288 ? 2 : 3;\n"
        "        ++cnt[c]; kib[c] += sz / 1024;\n"
        "        for (unsigned k = 0; k < 4; ++k) if (sz > big[k]) {for (unsigned m = 3; m > k; --m) big[m] = big[m - 1]; big[k] = sz; break;}\n"
        "    }\n"
        '    snprintf(line, sizeof line, "dma used: <=4K %u/%uK <=64K %u/%uK <=512K %u/%uK more %u/%uK", cnt[0], kib[0], cnt[1], kib[1], cnt[2], kib[2], cnt[3], kib[3]);\n'
        "    pLog(3, line);\n"
        '    snprintf(line, sizeof line, "dma largest used: %u %u %u %u", big[0], big[1], big[2], big[3]);\n'
        "    pLog(3, line);\n"
        "    return nullptr;\n"
        "}\n"
        "void arenaFree(void *p) {\n"
        "    (void)p;\n"
        "}\n"
        "bool gMsiAttached;\n"
        "void pPoll() { nw_wifi_irq_mode(gMsiAttached); }\n"
        "// Each line carries\n"
        "void pHalt() {}\n"
        "// Data-backed firmware files\n"
        "struct FwCache {};\n"
        "// Configuration space of the endpoint\n"
        "uint32_t gPcieCap, gMsiCap;\n"
        "// The network side (WifiNet.cpp)\n"
        "struct ControlClient {};\n"
        "void wifiStack(volatile int) {}\n"
    )


class V0672WifiAndUpstreamSyncTests(unittest.TestCase):
    def test_version_and_notice_attribution(self):
        version = (ROOT / "VERSION").read_text(encoding="utf-8").strip()
        self.assertRegex(version, r"^[0-9]+\.[0-9]+\.[0-9]+$")
        self.assertGreaterEqual(tuple(map(int, version.split("."))), (0, 6, 74))
        notice = (ROOT / "NOTICE").read_text(encoding="utf-8")
        for token in (
            "yigui-ly/UniXNU-caihong",
            "a4cc7ebedefb84b8c198710064d1b755073df534",
            "olivezane/UniXNU-caihong",
            "27e624b",
            "05864e7",
        ):
            self.assertIn(token, notice)

    def test_ath12k_rxdma_pool_and_no_forced_rddm(self):
        ath = (ROOT / "scripts/build_pad_ath12k.py").read_text(encoding="utf-8")
        self.assertIn("DP_RXDMA_BUF_RING_SIZE", ath)
        self.assertIn("DP_RX_MAC_BUF_RING_SIZE", ath)
        self.assertRegex(ath, r"HAL_RXDMA_BUF, 0, 0,\n(?:\\t| )+4096")
        self.assertRegex(ath, r"HAL_RXDMA_BUF, 1,\n(?:\\t| )+i, 2048")
        self.assertIn("nw_wifi_buffer_pool_configure(16 * 1024 * 1024);", ath)
        self.assertIn("skipping forced RDDM", ath)
        self.assertIn("opd2404_wmi_stuck_streak", ath)
        self.assertIn("mhi_force_rddm_mode(ath12k_pci_priv(ab)->mhi_ctrl)", ath)
        self.assertIn('dp_h_path = Path("out/ath12k-src/dp.h")', ath)
        self.assertIn(".replace(old_refill_ring, new_refill_ring, 1)", ath)
        self.assertIn(".replace(old_mac_ring, new_mac_ring, 1)", ath)
        self.assertIn(".replace(old_pool_cfg, new_pool_cfg, 1)", ath)
        self.assertIn(".replace(old_wmi_rddm, new_wmi_rddm, 1)", ath)
        main_patch = (ROOT / "patches/wifi/nw_mainline.patch").read_text(encoding="utf-8")
        self.assertIn("static u64 ui_seq;", main_patch)
        self.assertIn("static bool ui_wake;", main_patch)
        self.assertIn("ui.operation == pending.operation && ui.seq == pending.seq", main_patch)

    def test_compose_pad_wifi_injects_arena_spinlock(self):
        with tempfile.TemporaryDirectory() as tmp:
            device = Path(tmp) / "dev"
            donor = device / "sources/UniXNU-sheng/package"
            out = device / "out"
            donor.mkdir(parents=True)
            out.mkdir(parents=True)
            (donor / "WifiProbe.cpp").write_text(_synthetic_wifi_probe(), encoding="utf-8")

            from unittest.mock import patch
            synthetic_net = (
                "    int e = apple80211(cmd == SIOCSA80211, *rq);\n"
                '  static unsigned shown[2]; if (shown[out]++ < 24 && bl >= 240)\n'
                "  lastIn = stats.packets_in; lastFrames = gRxFrames;\n"
                "    seen = b[0] && b[0] != 127 && b[0] < 224 && !(b[0] == 169 && b[1] == 254);\n"
                "    // Where the interface's input thread stands\n  }\n"
                "  if (stalled > 3) return;\n}\n"
            )
            with patch.object(compose_pad_wifi, "network_source", return_value=synthetic_net):
                compose_pad_wifi.compose(device, out)

            inc = (out / "PadAth12kCallbacks.inc").read_text(encoding="utf-8")
            self.assertNotIn("ml_set_interrupts_enabled", inc)
            self.assertIn("static IOLock *gArenaLock;", inc)
            self.assertIn("static inline void arenaLock() { if (gArenaLock) IOLockLock(gArenaLock); }", inc)
            self.assertIn("static inline void arenaUnlock() { if (gArenaLock) IOLockUnlock(gArenaLock); }", inc)
            self.assertIn("arenaUnlock();\n    bzero(initVa, initBytes);", inc)
            self.assertIn("static void *arenaAllocLocked(size_t n, uint64_t *bus, size_t *outLen, ArenaFailDiag &diag)", inc)
            self.assertIn("arenaUnlock();\n    if (r) {\n        bzero(r, allocLen);\n        return r;\n    }", inc)
            self.assertIn("static void arenaFreeLocked(void *p)", inc)
            self.assertIn("void arenaFree(void *p) { arenaLock(); arenaFreeLocked(p); arenaUnlock(); }", inc)
            self.assertIn("nw_wifi_irq_mode(__atomic_load_n(&gMsiState, __ATOMIC_ACQUIRE) == kMsiAttached);", inc)

    def test_wifi_runtime_rddm_fix_and_zero_hotloop_mmio(self):
        rt = (ROOT / "package/PadWifiRuntime.cpp").read_text(encoding="utf-8")
        # MHI_EE_RDDM 应为 3，不应残留误判的 4
        self.assertIsNone(re.search(r"\b(?:curEe|liveEe)\s*[=!]=\s*4u?\b", rt))
        self.assertIn("curEe == 3u || curEe >= 8u", rt)
        self.assertIn("liveEe == 3u || liveEe >= 8u", rt)
        self.assertIn("liveEe != 3u", rt)

        # 日志容量扩容与 SRNG/CE 刷屏过滤
        self.assertIn("constexpr unsigned kBootMsgCap = 256;", rt)
        for spam in ('"dst srng id "', '"src srng id "', '"CE_id "', '"group_id "'):
            self.assertIn(spam, rt)

        # maybeActivateMsiMode 常态短路，零 BAR0 MMIO 读（且原子读取 gMsiState 并 CAS 跃迁）
        msi_fn = rt[rt.index("void maybeActivateMsiMode() {"):rt.index("\n}\n", rt.index("void maybeActivateMsiMode() {"))]
        guard_pos = msi_fn.index("if (!gMsiLineAttached || __atomic_load_n(&gMsiState, __ATOMIC_ACQUIRE) != kMsiIdle) return;")
        ee_guard_pos = msi_fn.index("if (__atomic_load_n(&reportEe, __ATOMIC_ACQUIRE) != 2u) return;")
        debounce_pos = msi_fn.index("if (msiNow - gMsiResumeCount < 4u) return;")
        mmio_pos = msi_fn.index("bootRegs[(bhiOffset + 0x28) / 4]")
        cas_pos = msi_fn.index("__atomic_compare_exchange_n(&gMsiState, &expected, kMsiAttached")
        self.assertLess(guard_pos, ee_guard_pos)
        self.assertLess(ee_guard_pos, debounce_pos)
        self.assertLess(debounce_pos, mmio_pos)
        self.assertLess(mmio_pos, cas_pos)

        # 启动等待循环对 BAR0 EE 采样节流，避免每轮忙等读写
        boot_loop = rt[rt.index("uint64_t nextBootEeCheck = bootStartMs + 5000;"):rt.index("if (busy) {")]
        self.assertIn("if (elapsed >= 5000 && nowMs >= nextBootEeCheck)", boot_loop)
        self.assertIn("nextBootEeCheck = nowMs + 100;", boot_loop)
        self.assertIn("const uint32_t curBhi = curEe < 8u ? bootRegs[(bhiOffset + 0x2c) / 4] : 0xffffffffu;", boot_loop)

        # 运行期主循环仅在 nextDpSnap 节流窗口读取 liveEe，且链路失效时不读诊断寄存器
        snap_start = rt.index("if (nowSnap >= nextDpSnap) {")
        snap_body = rt[snap_start:rt.index("if (restarting || liveEe == 3u || liveEe >= 8u)", snap_start)]
        self.assertIn("const bool linkMapped = liveEe < 8u;", snap_body)
        self.assertIn("linkMapped ? bootRegs[(bhiOffset + 0x2c) / 4] : 0xffffffffu", snap_body)
        self.assertIn("runtime ee transition", snap_body)
        self.assertIn("runtime ee recovered", snap_body)

    def test_battery_heat_and_backlight_floor_static(self):
        heat_h = (ROOT / "package/PadBatteryHeat.h").read_text(encoding="utf-8")
        glink = (ROOT / "package/PadPmicGlink.cpp").read_text(encoding="utf-8")
        backlight = (ROOT / "package/PadBacklight.cpp").read_text(encoding="utf-8")

        for token in ("kHigh = 720", "kEmergency = 770", "kHighLooks = 18", "kEmergencyLooks = 6", "kPauseMs = 5000"):
            self.assertIn(token, heat_h)
        self.assertIn('#include "PadBatteryHeat.h"', glink)
        self.assertIn("opd2404-heat-off", glink)
        self.assertIn("watchHeat(s, s->reading)", glink)
        self.assertIn("hot ? 2500u : ((online || needBoost) ? 5000u : 10000u)", glink)
        # 确保未破坏 test_wave9 对 evaluateFastCharge..otgAck 的切片
        eval_idx = glink.index("void evaluateFastCharge(Session *s, const PadBatteryReading &r) {")
        otg_idx = glink.index("void otgAck(Session *s, bool ok)")
        self.assertLess(glink.index("bool watchHeat("), eval_idx)
        self.assertGreater(otg_idx, eval_idx)

        self.assertIn("constexpr uint32_t kMinLevel = 2u;", backlight)
        self.assertIn("const uint32_t shown = (clamped == 0u) ? 0u : (clamped < kMinLevel ? kMinLevel : clamped);", backlight)
        self.assertIn("if (clamped > 0) {\n                        awake = desired;", backlight)

    @unittest.skipUnless(CXX, "需要 C++17 编译器")
    def test_battery_heat_cpp17_boundaries(self):
        harness = r"""
#include <cassert>
#include <cstdint>
#include "package/PadBatteryHeat.h"

int main() {
    PadBatteryHeat h;
    // 刚好等于 72.0 C（7200 centi）不触发高温计数
    for (uint64_t i = 0; i < 20; ++i) {
        assert(!h.look(i * 5000ULL, 5000ULL, 7200));
        assert(h.high == 0 && h.emergency == 0);
    }
    // 节流窗口 5 s 内高频采样不得重复累加
    assert(!h.look(100000ULL, 5000ULL, 7210));
    assert(h.high == 1);
    assert(!h.look(104999ULL, 5000ULL, 7210));
    assert(h.high == 1);
    // 连续 18 次（第 1 次已计）后触发，中途降温归零
    for (uint64_t i = 1; i < 17; ++i) assert(!h.look(100000ULL + i * 5000ULL, 5000ULL, 7210));
    assert(!h.look(100000ULL + 17 * 5000ULL, 5000ULL, 7200));
    assert(h.high == 0);
    for (uint64_t i = 0; i < 17; ++i) assert(!h.look(200000ULL + i * 5000ULL, 5000ULL, 7210));
    assert(h.look(200000ULL + 17 * 5000ULL, 5000ULL, 7210));

    // 77.1 C（7710 centi）连续 6 次触发紧急关机
    PadBatteryHeat e;
    for (uint64_t i = 0; i < 5; ++i) assert(!e.look(i * 5000ULL, 5000ULL, 7710));
    assert(e.look(5 * 5000ULL, 5000ULL, 7710));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "heat_test"
            subprocess.run(
                [CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT), "-x", "c++", "-", "-o", str(exe)],
                input=harness,
                text=True,
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
