# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Wi-Fi 自然断联后切网重连、开机快速探测、两阶段扫描与多隐藏 SSID 合并扫描回归测试。"""

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CXX = next((shutil.which(n) for n in ("g++", "clang++", "c++") if shutil.which(n)), None)
CC = next((shutil.which(n) for n in ("gcc", "clang", "cc") if shutil.which(n)), None)

# 与 build_pad_ath12k.py 和 build_pad_wifi_addon.py 中的应用顺序一致。
MODULE = Path("drivers/Ath12kWifi")
WIFI_PATCHES = (
    (MODULE / "src", "nw_mainline.patch"),
    (MODULE / "src", "nw_cfg80211_control.patch"),
    (MODULE / "src", "module/30-power-save.patch"),
    (MODULE / "src", "module/40-restart.patch"),
    (MODULE / "userspace", "nw_supplicant_frontend.patch"),
    (MODULE / "userspace", "driver_sheng.patch"),
    (Path("package"), "WifiNet.patch"),
)


def _postimage_hunks(patch_path: Path) -> list[str]:
    """逐段还原补丁的新侧，保留未改动的上下文，绝不拼接不连续的函数片段。"""
    lines = patch_path.read_text(encoding="utf-8").splitlines()
    i = 0
    hunks = []
    while i < len(lines):
        m = re.match(r"^@@ -(\d+),(\d+) \+(\d+),(\d+) @@", lines[i])
        if m:
            old_exp, new_exp = int(m.group(2)), int(m.group(4))
            old_c = 0
            postimage = []
            j = i + 1
            while j < len(lines) and not lines[j].startswith(("@@ ", "diff --git ", "--- ", "+++ ")):
                c = lines[j][:1]
                if c in (" ", "-"):
                    old_c += 1
                if c in (" ", "+"):
                    postimage.append(lines[j][1:])
                j += 1
            if (old_c, len(postimage)) != (old_exp, new_exp):
                raise AssertionError(
                    f"{patch_path.name}:{i + 1}: expected -{old_exp}/+{new_exp}, got -{old_c}/+{len(postimage)}"
                )
            hunks.append("\n".join(postimage))
            i = j
        else:
            i += 1
    return hunks


def _extract_one(hunks: list[str], pattern: str) -> str:
    matches = [m[0] for hunk in hunks for m in re.finditer(pattern, hunk, re.M | re.S)]
    if len(matches) != 1:
        raise AssertionError(f"期望补丁中唯一的 {pattern}，实际找到 {len(matches)} 处")
    return matches[0] + "\n"


def _scan_function(hunks: list[str], name: str) -> str:
    return _extract_one(hunks, rf"^(?:static\s+)?(?:bool|void|size_t|int)\s+{name}\s*\([^;{{}}]*\)\s*{{.*?^}}")


class WifiReconnectAndScanTests(unittest.TestCase):
    def test_wifi_patches_hunks_valid(self):
        for _, name in WIFI_PATCHES:
            self.assertTrue(_postimage_hunks(ROOT / "patches/wifi" / name), name)

    def test_seven_wifi_patches_zero_fuzz_and_compose(self):
        source = Path(
            os.environ.get("UNIXNU_SHENG_SOURCE") or "/var/tmp/opd2404-build-v0671/repo/sources/UniXNU-sheng"
        ).expanduser()
        if not source.is_dir():
            self.skipTest(f"缺少 UniXNU-sheng 参考树: {source}")
        patch = shutil.which("patch")
        if not patch:
            self.skipTest("PATH 中没有 patch")

        from scripts import compose_pad_wifi

        with tempfile.TemporaryDirectory() as tmp:
            device = Path(tmp)
            donor = device / "sources/UniXNU-sheng"
            patches = device / "patches/wifi"
            shutil.copytree(ROOT / "patches/wifi", patches)
            for folder, names in (
                (MODULE / "src", ("nw_mainline.c", "nw_cfg80211_control.c", "nw_control.c", "nw_wifi.c")),
                (MODULE / "userspace", ("nw_supplicant_frontend.c", "driver_sheng.c")),
                (Path("package"), ("WifiProbe.cpp", "WifiNet.cpp", "WifiFirmware.c")),
            ):
                (device / folder).mkdir(parents=True)
                for name in names:
                    # Windows 检出可能为 CRLF，只在副本上统一补丁上下文的换行。
                    data = (source / folder / name).read_bytes()
                    (device / folder / name).write_bytes(data.replace(b"\r\n", b"\n"))

            # compose 自行应用 WifiNet 和 WifiFirmware 补丁，提前为它保留干净的 package。
            shutil.copytree(device / "package", donor / "package")
            for folder, name in WIFI_PATCHES:
                result = subprocess.run(
                    [patch, "--batch", "--forward", "--fuzz=0", "-p1"],
                    cwd=device / folder, input=(patches / name).read_bytes(),
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                )
                self.assertEqual(result.returncode, 0, f"{name}: {result.stdout.decode('utf-8', 'replace')}")

            # 两层模块补丁不能覆盖主补丁中的扫描实现。
            mainline = (device / MODULE / "src/nw_mainline.c").read_text(encoding="utf-8")
            for symbol in ("opd2404_wifi_scan", "nw_wifi_power_save", "nw_wifi_held"):
                self.assertRegex(mainline, rf"\b{symbol}\s*\(")

            output = device / "out"
            output.mkdir()
            compose_pad_wifi.compose(device, output)
            self.assertFalse(list(device.rglob("*.rej")))
            for name, marker in (
                ("PadAth12kCallbacks.inc", "arenaAllocLocked"),
                ("WifiFirmware.c", '"regdb.bin"'),
                ("WifiNet.cpp", "opd2404_wifi_request_observed"),
            ):
                with self.subTest(product=name):
                    text = (output / name).read_text(encoding="utf-8")
                    self.assertTrue(text.strip())
                    self.assertIn(marker, text)
                    self.assertNotRegex(text, r"(?m)^[ \t]*(?:<<<<<<<|\|{7}|=======|>>>>>>>|@@ )")
                    depth = 0
                    for directive in re.findall(r"(?m)^[ \t]*#[ \t]*(if|ifdef|ifndef|endif)\b", text):
                        depth += -1 if directive == "endif" else 1
                        self.assertGreaterEqual(depth, 0, "多余的 #endif")
                    self.assertEqual(depth, 0, "未闭合的 #if")

            patched = (device / "package/WifiNet.cpp").read_text(encoding="utf-8")
            composed = (output / "WifiNet.cpp").read_text(encoding="utf-8")
            self.assertEqual(_scan_function([composed], "pack_scan_ssids"),
                             _scan_function([patched], "pack_scan_ssids"))

    def test_disconnect_drain_before_associate_and_supplicant_cleanup(self):
        wn = (ROOT / "patches/wifi/WifiNet.patch").read_text(encoding="utf-8")
        ml = (ROOT / "patches/wifi/nw_mainline.patch").read_text(encoding="utf-8")
        fe = (ROOT / "patches/wifi/nw_supplicant_frontend.patch").read_text(encoding="utf-8")

        # disconnect_user 清理 gAuthorizedSeq，避免断联前的旧会话事件串扰新关联
        self.assertIn("gAuthorizedSeq = 0;", wn)
        # kAssociate 在自然断联落回 NW_STA_IDLE 时也必须先 cancel_scan 并排队/排空 DISCONNECT
        assoc_start = wn.index("case kAssociate:")
        assoc_end = wn.index("+    case kDisassociate:", assoc_start)
        assoc = wn[assoc_start:assoc_end]
        self.assertIn("cancel_scan();", assoc)
        self.assertIn("gDraining = true;", assoc)
        self.assertIn("if (replacing) {\n+        disconnect_user();\n+      } else {\n+        gAuthorizedSeq = 0;\n+        gLinkSuppressed = true;\n+        if (raw.state != NW_STA_OFF) nw_wifi_disconnect();\n+      }", assoc)
        self.assertIn("error = wait_disconnect_settled(operation, 3000);", assoc)
        self.assertIn("return r ? (r == -EBUSY ? EBUSY : EINVAL) : 0;", assoc)

        # nw_mainline 单槽 ui 绝不静默覆盖待派发的 NW_CONTROL_DISCONNECT_REQUEST
        self.assertIn(
            "if (ui.operation == NW_CONTROL_DISCONNECT_REQUEST) { lx_shared_spin_unlock(&boundary_lock); return -EBUSY; }",
            ml,
        )

        # wpa_supplicant 前端在 JOIN / DISCONNECT / POWER / SCAN 时均中止过期扫描；前 3 者还清除残留网络
        self.assertGreaterEqual(fe.count('fixed_command(supplicant, "ABORT_SCAN")'), 4)
        for cmd in ('DISCONNECT', 'REMOVE_NETWORK all'):
            self.assertGreaterEqual(fe.count(f'fixed_command(supplicant, "{cmd}")'), 3)

    def test_two_phase_scan_and_batched_hidden_ssids(self):
        wn = (ROOT / "patches/wifi/WifiNet.patch").read_text(encoding="utf-8")
        ctrl = (ROOT / "patches/wifi/nw_cfg80211_control.patch").read_text(encoding="utf-8")
        ml = (ROOT / "patches/wifi/nw_mainline.patch").read_text(encoding="utf-8")
        fe = (ROOT / "patches/wifi/nw_supplicant_frontend.patch").read_text(encoding="utf-8")
        ds = (ROOT / "patches/wifi/driver_sheng.patch").read_text(encoding="utf-8")

        # P1-A 方案 B: rdev_abort_scan 硬件中止扫描链路 + 单调序号防 ABA + 无锁等待防死锁
        self.assertIn("static u64 scan_req_seq, aborted_scan_seq;", ctrl)
        self.assertIn("int opd2404_wifi_cfg80211_abort_scan(void)", ctrl)
        self.assertIn("rdev_abort_scan(rdev, primary->ieee80211_ptr);", ctrl)
        self.assertGreaterEqual(ctrl.count("aborted_scan_seq = scan_req_seq;"), 7)
        self.assertIn("extern int opd2404_wifi_cfg80211_abort_scan(void);", ml)
        self.assertIn("static bool scan_abort_pending;", ml)
        self.assertIn("static u64 scan_abort_deadline;", ml)
        self.assertIn("int busy = opd2404_wifi_cfg80211_abort_scan();", ml)
        self.assertIn("if (wake_scan) nw_mainline_poll();", ml)
        self.assertIn("opd2404_wifi_abort_scan(gActiveScan);\n+    sheng_wifi_wake();", wn)

        # P1-C: 全频段扫描清空残留 manual_scan_freqs
        self.assertIn("os_free(supplicant->manual_scan_freqs); supplicant->manual_scan_freqs = NULL;", fe)

        # 两阶段扫描：Phase 1 快扫 2.4G+5G non-DFS，Phase 2 传空信道列表扫全合法频段（含 DFS/UNII-4/6GHz）
        for marker in (
            "bool is_fast_scan_freq(uint32_t mhz)",
            "void build_fast_scan_channels(",
            "size_t pack_scan_ssids(",
            "bool gBgExtScan;",
            "if (!gBgExtScan) return EBUSY;\n+        cancel_scan();",
            "(__atomic_load_n(&gScanning, __ATOMIC_ACQUIRE) && !gBgExtScan)",
            "if (gBgExtScan) cancel_scan();",
            "twoPhase = fastCount > 0;",
            "if (fresh && gPlan.record)\n+        sheng_wifi_air_mark(&gAir, nullptr, 0, continuous_ms());",
            "start_scan(ssidsPtr, gPlan.ssids_bytes, nullptr, 0)",
            "start_scan(ssidsPtr, extPlan.ssids_bytes, nullptr, 0)",
            "cur.state == NW_STA_UP && now - gLinkUpMs >= SHENG_WIFI_LINK_SETTLE_MS",
            "directedExt ? &emptyAir : &gAir",
            "const bool pending = gActiveScan != 0 && !gBgExtScan;",
            "const bool fg = !gBgExtScan; cancel_scan(); if (fg) post_event(kEvScanDone, nullptr, 0);",
            "const bool wasScanning = gActiveScan != 0 && !gBgExtScan;",
            "const bool fg = !gBgExtScan;\n+      cancel_scan();\n+      if (fg) post_event(kEvScanDone, nullptr, 0);",
        ):
            self.assertIn(marker, wn)

        # P1-B: 前台无结果续扫不强行置位 gPlan.record = true
        fg_cont = wn[wn.index("if (nw_wifi_bss_count() == 0)"):wn.index("} else if (cur.state < NW_STA_AUTH")]
        self.assertNotIn("gPlan.record = true;", fg_cont)

        # P2: 清理已不再使用的死代码
        for dead in ("is_dfs_freq", "is_6g_psc_freq", "build_two_phase_channels", "ext_channels", "ext_count"):
            self.assertNotIn(dead, wn)

        # 不再串行逐个扫隐藏 SSID
        self.assertNotIn("gPlan.next < gPlan.names.named", wn)

        # 发起请求前清旧状态，只有前端接受的 SCAN 才能向事件循环交付 cookie 和 SSID。
        dispatch = _extract_one(
            _postimage_hunks(ROOT / "patches/wifi/driver_sheng.patch"),
            r"^    sheng_clear_manual_scan\(driver\);.*?^    driver->request_cookie = 0;",
        )
        accepted = dispatch.index("if (!result && operation == NW_CONTROL_SCAN_REQUEST)")
        self.assertLess(dispatch.index("nw_supplicant_request(driver->context, view)"), accepted)
        self.assertIn("driver->manual_scan_cookie = driver->request_cookie;", dispatch[accepted:])
        self.assertIn("driver->manual_scan_num_ssids = n;", dispatch[accepted:])

        # nw_mainline 支持 33*k 多 SSID 打包（沿用既有 opd2404_wifi_scan ABI，无需改 build_pad_ath12k.py）
        self.assertIn("#define NW_WIFI_SCAN_SSIDS_MAX 10u", ml)
        self.assertIn("u8 scan_ssids[NW_WIFI_SCAN_SSIDS_MAX * 33u];", ml)
        self.assertIn("u8 bytes[768]; struct nw_control_builder b;", ml)
        self.assertIn("NW_CONTROL_ATTR_SCAN_SSIDS, pending.scan_ssids, pending.scan_ssid_count * 33u", ml)
        self.assertIn("if (length > 32) return -EINVAL;", ml)

        # frontend 与 driver_sheng 对接 NW_CONTROL_ATTR_SCAN_SSIDS 一次下发
        self.assertIn("nw_control_get(event, NW_CONTROL_ATTR_SCAN_SSIDS, &list_bytes)", fe)
        self.assertIn("if (!ssid_list && ssid && length && length <= 32)", fe)
        self.assertIn("u8 manual_scan_ssids[WPAS_MAX_SCAN_SSIDS * 33];", ds)
        self.assertIn("driver->manual_scan_num_ssids", ds)
        self.assertIn("nw_control_put(&b, NW_CONTROL_ATTR_SCAN_SSIDS, ssids, num_ssids * 33)", ds)

    def test_pad_wifi_service_fast_adoption_probe_and_single_restart_receipt(self):
        svc = (ROOT / "userland/wifi-service/pad-wifi-service.m").read_text(encoding="utf-8")
        # 去除 12 秒盲等，改为 2s/100ms 快速探测
        self.assertNotIn("wait_for_airportd_adoption(12,", svc)
        self.assertIn("wait_for_airportd_adoption_ms(2000u, &adopted_pid)", svc)
        self.assertIn("wait_for_airportd_adoption_ms(30000u, &adopted_pid)", svc)
        # 保留单次重启回执语义，防止 KeepAlive 反复杀拉 airportd
        self.assertIn("check_boot_receipt(kRestartReceiptPath, boot)", svc)
        self.assertIn("write_boot_receipt(kRestartReceiptPath, boot)", svc)
        self.assertIn('run_launchctl("kickstart", "-k", "system/com.apple.airportd")', svc)
        # 无 clock_gettime 失效死循环风险（具备最大迭代上限）
        self.assertIn("max_iters = (timeout_ms + 99u) / 100u;", svc)
        self.assertIn("for (unsigned i = 0; i < 900u; ++i)", svc)

    @unittest.skipUnless(CC and CXX, "需要 C11 和 C++17 编译器")
    def test_cpp17_two_phase_channel_split_and_multi_ssid_packing(self):
        wifi = _postimage_hunks(ROOT / "patches/wifi/WifiNet.patch")
        mainline = _postimage_hunks(ROOT / "patches/wifi/nw_mainline.patch")

        # 编译实际 C 接收端与 ui_request 布局，仅模拟内核环境和硬件状态。
        state = _extract_one(mainline, r"^#define NW_WIFI_SCAN_SSIDS_MAX\b.*?^static bool ui_wake;")
        receiver = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
enum { NW_WIFI_SCAN_FREQUENCIES_MAX = 32, NW_CONTROL_SCAN_REQUEST = 1 };
static bool stopping, adopted = true, scan_waiting, boundary_lock;
static struct { bool enabled; } radio = {true};
static u32 scan_id;
static u64 scan_deadline;
static u64 lx_now_ms(void) { return 1000; }
static void lx_shared_spin_lock(bool *lock) { assert(!*lock); *lock = true; }
static void lx_shared_spin_unlock(bool *lock) { assert(*lock); *lock = false; }
static void memzero_explicit(void *p, size_t n) { memset(p, 0, n); }
""" + state + _scan_function(mainline, "opd2404_wifi_scan") + _scan_function(mainline, "nw_wifi_scan_frequencies") + r"""
void check_scan(const u8 *packed, size_t bytes, const u32 *mhz, size_t count) {
    assert(!boundary_lock && scan_waiting && ui_wake && scan_deadline > lx_now_ms());
    assert(ui.operation == NW_CONTROL_SCAN_REQUEST && ui.seq == 1 && ui.request_id == 42 && scan_id == 42);
    assert(ui.scan_ssid_count == bytes / 33u && !ui.ssid_length);
    assert(memcmp(ui.scan_ssids, packed, bytes) == 0);
    assert(ui.scan_frequency_count == count && memcmp(ui.scan_frequencies, mhz, count * sizeof(u32)) == 0);
    assert(nw_wifi_scan_frequencies(packed, bytes, NULL, 0) == -EINVAL);
    assert(opd2404_wifi_scan(NULL, 0, NULL, 0, 43) == -EBUSY);
    assert(!boundary_lock && ui.request_id == 42);
    scan_waiting = false;
    assert(nw_wifi_scan_frequencies(packed + 1, packed[0], NULL, 0) == 0);
    assert(ui.ssid_length == packed[0] && memcmp(ui.ssid, packed + 1, packed[0]) == 0);
    assert(!ui.scan_ssid_count && ui.request_id == 0);
}
"""
        declaration = _extract_one(wifi, r'^extern "C" int opd2404_wifi_scan\([^;]+\);')
        helpers = "".join(_scan_function(wifi, name) for name in (
            "is_fast_scan_freq", "build_fast_scan_channels", "pack_scan_ssids",
        ))
        harness = r"""
#include <cerrno>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>

constexpr size_t SHENG_WIFI_SCAN_FREQUENCIES = 32u;
constexpr size_t SHENG_WIFI_SCAN_SSID_MAX = 10u;

struct sheng_wifi_scan_multiple {
    uint32_t named;
    uint32_t wildcard;
    uint32_t scan_type;
    uint8_t length[SHENG_WIFI_SCAN_SSID_MAX];
    uint8_t ssid[SHENG_WIFI_SCAN_SSID_MAX][32];
};

static uint16_t gMockFreqs[64];
static unsigned gMockCount = 0;
static unsigned opd2404_wifi_supported_freqs(uint16_t *out_mhz, uint8_t *, unsigned max_count) {
    unsigned n = gMockCount < max_count ? gMockCount : max_count;
    for (unsigned i = 0; i < n; ++i) out_mhz[i] = gMockFreqs[i];
    return n;
}

extern "C" void check_scan(const uint8_t *, size_t, const uint32_t *, size_t);
""" + declaration + helpers + r"""
int main() {
    uint32_t fast[32]{};
    size_t fc = 0;

    // 1) 无 supported_freqs 时回退 22 个 2.4G + 5G 非 DFS 信道
    gMockCount = 0;
    build_fast_scan_channels(fast, fc);
    assert(fc == 22u);
    for (size_t i = 0; i < fc; ++i) assert(is_fast_scan_freq(fast[i]));

    // 2) 全频段仅抽取 2.4G + 5G 非 DFS 快扫信道 <= 32（Phase 2 传 nullptr, 0 扫全合法频段）
    const uint16_t full[] = {
        2412, 2437, 2462,
        5180, 5200, 5220, 5240,
        5260, 5280, 5300, 5320, 5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700, 5720,
        5745, 5765, 5785, 5805, 5825,
        5955, 5975, 5995, 6055, 6135, 6215, 6295, 6375, 6455, 6535, 6615, 6695, 6775, 6855, 6935, 7015, 7095
    };
    gMockCount = unsigned(sizeof(full) / sizeof(full[0]));
    for (unsigned i = 0; i < gMockCount; ++i) gMockFreqs[i] = full[i];
    build_fast_scan_channels(fast, fc);
    assert(fc == 12u); // 3x 2.4G + 4x UNII-1 + 5x UNII-3
    const uint32_t expected[] = {2412, 2437, 2462, 5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825};
    assert(std::memcmp(fast, expected, sizeof(expected)) == 0);

    // 3) 多隐藏 SSID + wildcard 一次打包成 33*k 线格式
    sheng_wifi_scan_multiple req{};
    req.named = 3;
    req.wildcard = 1;
    req.length[0] = 4; std::memcpy(req.ssid[0], "LabA", 4);
    req.length[1] = 5; std::memcpy(req.ssid[1], "CorpB", 5);
    req.length[2] = 6; std::memcpy(req.ssid[2], "GuestC", 6);
    uint8_t packed[SHENG_WIFI_SCAN_SSID_MAX * 33u];
    std::memset(packed, 0xa5, sizeof(packed));
    const size_t bytes = pack_scan_ssids(req, packed);
    assert(bytes == 4u * 33u);
    assert(packed[0] == 4u && std::memcmp(packed + 1u, "LabA", 4) == 0);
    assert(packed[33] == 5u && std::memcmp(packed + 34u, "CorpB", 5) == 0);
    assert(packed[66] == 6u && std::memcmp(packed + 67u, "GuestC", 6) == 0);
    assert(packed[99] == 0u); // wildcard slot
    // 4) 先测非法输入，确保失败不占用请求槽，再把真实打包结果交给 C 接收端。
    assert(opd2404_wifi_scan(packed, 34u, nullptr, 0, 1) == -EINVAL);
    uint8_t too_many[11u * 33u]{};
    assert(opd2404_wifi_scan(too_many, sizeof(too_many), nullptr, 0, 1) == -EINVAL);
    packed[33] = 33u;
    assert(opd2404_wifi_scan(packed, bytes, nullptr, 0, 1) == -EINVAL);
    packed[33] = 5u;
    assert(opd2404_wifi_scan(nullptr, 10u, nullptr, 0, 1) == -EINVAL);
    assert(opd2404_wifi_scan(nullptr, 0, nullptr, 1, 1) == -EINVAL);
    assert(opd2404_wifi_scan(packed, bytes, fast, fc, 42) == 0);
    check_scan(packed, bytes, fast, fc);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / ("wifi_scan_test.exe" if os.name == "nt" else "wifi_scan_test")
            obj = Path(tmp) / "nw_mainline.o"
            flags = ["-Wall", "-Wextra", "-Werror"]
            subprocess.run(
                [CC, "-std=c11", *flags, "-x", "c", "-c", "-", "-o", str(obj)],
                input=receiver.encode("utf-8"), check=True,
            )
            subprocess.run(
                [CXX, "-std=c++17", *flags, str(obj), "-x", "c++", "-", "-o", str(exe)],
                input=harness.encode("utf-8"), check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_cached_scan_never_blocks_live_scan_and_warmup_is_preemptible(self):
        wn = (ROOT / "patches/wifi/WifiNet.patch").read_text(encoding="utf-8")
        # cacheOnly=1 (APPLE80211_SCAN_TYPE_FAST / kScanTypeCached) 即使缓存为空也绝不能落入空中实扫，
        # 否则会阻塞 airportd 紧随其后的单信道极速扫描并返回连续 EBUSY。
        self.assertIn(
            "+      if (scanType == kScanTypeCached) { rewind_page(); gResultsShown = 24; return 0; }",
            wn,
        )
        self.assertNotIn("scanType == kScanTypeCached && !ssidLength && nw_wifi_bss_count() > 0", wn)

        # 驱动自发预热扫描（kPower ON / boot attach / did_wake）必须走可抢占后台快扫，
        # 设 gBgExtScan=true 且 gPlan.record=false，不阻塞前台扫描也不误标全频段新鲜。
        self.assertIn("void start_bg_warmup_scan()", wn)
        self.assertIn("gPlan.bg_ext = true;\n+    gPlan.record = false;\n+    gBgExtScan = true;", wn)
        self.assertEqual(wn.count("start_bg_warmup_scan();"), 3)
        # 除 wifi-aj 自动测试线程外，不再存在裸的无参 (void)start_scan() 调用。
        self.assertEqual(wn.count("(void)start_scan();"), 1)
        # 临时 f9-diag 诊断日志不得残留在发布补丁中。
        self.assertNotIn("wifi-net: scan diag", wn)
        ctrl = (ROOT / "patches/wifi/nw_cfg80211_control.patch").read_text(encoding="utf-8")
        self.assertNotIn("wifi: cfg80211 scan ck=", ctrl)

    def test_f9_cold_wake_supplicant_hold_and_ath12k_11d_scan_priority(self):
        # Stage 2: 唤醒期间在 g_hw 未就绪时保持控制通道挂起，避免 supplicant
        # 收到 NW_CONTROL_NOT_READY 退出并触发 launchd 1s ThrottleInterval；
        # 释放挂起时立即 poll 控制队列，且 runtime 未连上 supplicant 时以 25ms 轮询。
        restart = (ROOT / "patches/wifi/module/40-restart.patch").read_text(encoding="utf-8")
        self.assertIn("static bool driver_control_held(void) {\n+  return !g_hw || driver_restarting();\n+}", restart)
        self.assertIn("nw_wifi_hold_while(driver_control_held);", restart)
        self.assertIn("nw_wifi_control_poll();", restart)

        runtime = (ROOT / "package/PadWifiRuntime.cpp").read_text(encoding="utf-8")
        self.assertIn("nextControlCheck = nowSnap + (session ? 500u : 25u);", runtime)
        self.assertIn("nextControlKick = nowSnap + 500u;", runtime)
        self.assertIn("if (published && !controlSession && !restartSince && maxMs > 25u) maxMs = 25u;", runtime)

        # Stage 3: 修复上游 ath12k_wmi_send_scan_start_cmd 漏写 cmd->scan_priority 的 bug，
        # 并在 11D 准备/运行期保持 MEDIUM 优先级，同时将首次 11D 扫描推迟 5000ms，
        # 避免冷启/冷唤醒首个单信道 AUTO-JOIN 扫描被 ~7s 全频段 11D 扫描饿死。
        ath = (ROOT / "scripts/build_pad_ath12k.py").read_text(encoding="utf-8")
        self.assertIn("arg.start_interval_msec = 5000;", ath)
        self.assertIn("ar->state_11d == ATH12K_11D_RUNNING", ath)
        self.assertIn("cmd->scan_priority = cpu_to_le32(arg->scan_priority);", ath)


if __name__ == "__main__":
    unittest.main()
