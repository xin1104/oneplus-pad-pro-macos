# SPDX-License-Identifier: BSD-2-Clause-Patent
"""CaihongStatus Bento 状态栏控制面板纯 C11/C++17 算法与 Objective-C 架构契约单元测试。"""

from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CC = next((shutil.which(name) for name in ("gcc", "clang", "cc") if shutil.which(name)), None)
CXX = next((shutil.which(name) for name in ("g++", "clang++", "c++") if shutil.which(name)), None)

BENTO_POLICY_HARNESS = r'''
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <string.h>
#include "userland/pad-companion/CompanionPolicy.h"

int main(void) {
    /* 1. SUPERVOOC(9) / VOOC(10) 跨轨协议映射与文案 */
    assert(opd2404_charger_protocol_from_mode(9) == PAD_CHG_PROTO_SUPERVOOC);
    assert(opd2404_charger_protocol_from_mode(10) == PAD_CHG_PROTO_VOOC);
    assert(opd2404_charger_protocol_from_mode(0) == PAD_CHG_PROTO_NONE);
    assert(opd2404_charger_protocol_from_mode(-1) == PAD_CHG_PROTO_NONE);
    assert(opd2404_charger_protocol_from_mode(11) == PAD_CHG_PROTO_NONE);

    assert(opd2404_charger_protocol_is_supervooc(PAD_CHG_PROTO_SUPERVOOC) == true);
    assert(opd2404_charger_protocol_is_supervooc(PAD_CHG_PROTO_VOOC) == true);
    assert(opd2404_charger_protocol_is_supervooc(PAD_CHG_PROTO_PD_9V) == false);
    assert(opd2404_charger_protocol_is_fast(PAD_CHG_PROTO_SUPERVOOC) == true);
    assert(opd2404_charger_protocol_is_fast(PAD_CHG_PROTO_VOOC) == true);
    assert(opd2404_charger_protocol_is_fast(PAD_CHG_PROTO_USB_DCP) == false);

    assert(strcmp(opd2404_charger_protocol_label(PAD_CHG_PROTO_SUPERVOOC, true), "SUPERVOOC 闪充") == 0);
    assert(strcmp(opd2404_charger_protocol_label(PAD_CHG_PROTO_VOOC, true), "VOOC 闪充") == 0);
    assert(strstr(opd2404_charger_protocol_label(PAD_CHG_PROTO_SUPERVOOC, false), "SUPERVOOC") != NULL);
    assert(strstr(opd2404_charger_protocol_label(PAD_CHG_PROTO_VOOC, false), "VOOC") != NULL);

    /* 2. 整机功耗与 Track 4 SUPERVOOC 电荷泵 + PowerTelemetryData 汇总 */
    PadBatteryMetrics batChg = {68, true, true, false, 8900, 4500, 325};
    PadChargerDetail chgSvooc = {true, PAD_CHG_PROTO_SUPERVOOC, true, false, 9000, 2000, 67};
    PadChargerTelemetryEx extPump = {11000, 5800, 67, 0, 0, 0, false};
    PadPowerSummary ps = opd2404_summarize_power_ex(&batChg, &chgSvooc, &extPump, NULL);
    assert(ps.supervooc_active == true);
    assert(ps.fast_charging == true);
    assert(ps.rated_watts == 67);
    /* 11V * 5.8A = 63.8W -> 638 deci-W */
    assert(ps.input_deci_w == 638);
    assert(ps.battery_deci_w == 401);
    assert(ps.load_deci_w == 237);

    /* PowerTelemetryData 优先采纳并兼容放电计算 */
    PadBatteryMetrics batDis = {52, false, false, false, 7800, -1100, 280};
    PadChargerTelemetryEx extPtd = {0, 0, 0, 0, 6450, -6450, true};
    PadPowerSummary psDis = opd2404_summarize_power_ex(&batDis, NULL, &extPtd, NULL);
    assert(psDis.supervooc_active == false);
    assert(psDis.fast_charging == false);
    assert(psDis.load_deci_w == 65);

    /* 养护上限旁路识别 */
    PadBatteryMetrics batHold = {80, true, false, false, 8600, 0, 290};
    PadChargePolicySummary polHold;
    memset(&polHold, 0, sizeof(polHold));
    polHold.valid = true;
    polHold.limit_pct = 80;
    polHold.holding = true;
    PadPowerSummary psHold = opd2404_summarize_power(&batHold, &chgSvooc, &polHold);
    assert(psHold.bypass_active == true);

    /* 普通充电无明确 AdapterRatedWatts 时不将实时 AdapterDetails.Watts 伪装为额定功率；
     * 外接电源同时电池倒补电（BatteryPower < 0）时整机功耗累加补电功率。 */
    PadBatteryMetrics batSupp = {60, true, false, false, 4100, -1000, 300};
    PadChargerDetail chgPdLive;
    memset(&chgPdLive, 0, sizeof(chgPdLive));
    chgPdLive.valid = true;
    chgPdLive.protocol = PAD_CHG_PROTO_PD_9V;
    chgPdLive.usb_voltage_mv = 9000;
    chgPdLive.usb_current_ma = 1000;
    chgPdLive.adapter_watts = 9;
    PadChargerTelemetryEx extSupp = {0, 0, 0, 9000, 0, -4000, true};
    PadPowerSummary psSupp = opd2404_summarize_power_ex(&batSupp, &chgPdLive, &extSupp, NULL);
    assert(psSupp.rated_watts == 0);
    assert(psSupp.input_deci_w == 90);
    assert(psSupp.load_deci_w == 130);

    /* 3. 内存汇总、压缩与压力分级 */
    uint64_t total12G = 12ULL * 1024ULL * 1024ULL * 1024ULL;
    PadMemoryMetrics mm = opd2404_compute_memory_metrics(
        total12G, 16384ULL, 262144ULL, 32768ULL, 200000ULL, 131072ULL, 65536ULL, 512ULL * 1024ULL * 1024ULL, 1);
    assert(mm.valid == true);
    assert(mm.pressure_level == PAD_MEM_PRESSURE_NORMAL);
    assert(mm.used_percent > 50 && mm.used_percent < 65);

    PadMemoryMetrics mmCrit = opd2404_compute_memory_metrics(
        total12G, 16384ULL, 0ULL, 0ULL, 500000ULL, 200000ULL, 100000ULL, 0ULL, 4);
    assert(mmCrit.valid == true);
    assert(mmCrit.pressure_level == PAD_MEM_PRESSURE_CRITICAL);

    PadMemoryMetrics mmZero = opd2404_compute_memory_metrics(0ULL, 16384ULL, 0, 0, 0, 0, 0, 0, 0);
    assert(mmZero.valid == false);

    PadMemoryMetrics mmAligned = opd2404_apply_memorystatus_level(mm, 71);
    assert(mmAligned.valid == true && mmAligned.used_percent == 29);
    assert(mmAligned.used_bytes == mm.used_bytes);
    assert(opd2404_apply_memorystatus_level(mm, -1).used_percent == mm.used_percent);
    assert(opd2404_apply_memorystatus_level(mm, 105).used_percent == mm.used_percent);
    assert(opd2404_apply_memorystatus_level(mmZero, 50).valid == false);

    /* raw_pressure == 0 降级分支随对齐百分比联动重算；内核权威级别保持不变 */
    PadMemoryMetrics mmFallbackHigh = opd2404_compute_memory_metrics(
        total12G, 16384ULL, 400000ULL, 0ULL, 0ULL, 100000ULL, 129146ULL, 0ULL, 0);
    assert(mmFallbackHigh.valid == true && mmFallbackHigh.pressure_from_kernel == false);
    assert(mmFallbackHigh.pressure_level == PAD_MEM_PRESSURE_WARN);
    PadMemoryMetrics mmFallbackAligned = opd2404_apply_memorystatus_level(mmFallbackHigh, 71);
    assert(mmFallbackAligned.used_percent == 29);
    assert(mmFallbackAligned.pressure_level == PAD_MEM_PRESSURE_NORMAL);
    assert(opd2404_apply_memorystatus_level(mmFallbackHigh, 5).pressure_level == PAD_MEM_PRESSURE_CRITICAL);

    assert(mmCrit.pressure_from_kernel == true);
    assert(opd2404_apply_memorystatus_level(mmCrit, 71).pressure_level == PAD_MEM_PRESSURE_CRITICAL);

    /* 进度条分段总长精确等于 used_percent / 100 且保持活跃+联动与压缩占比一致 */
    double barP = -1.0, barS = -1.0;
    opd2404_memory_bar_fractions(mmAligned, &barP, &barS);
    double barSum = barP + barS;
    assert(barP > 0.0 && barS > 0.0);
    assert(fabs(barSum - 0.29) < 1e-9);
    double rawAW = (double)(mmAligned.app_bytes + mmAligned.wired_bytes);
    double rawSum = rawAW + (double)mmAligned.compressed_bytes;
    assert(fabs((barP / barSum) - (rawAW / rawSum)) < 1e-9);
    opd2404_memory_bar_fractions(mmZero, &barP, &barS);
    assert(barP == 0.0 && barS == 0.0);

    char buf[32] = {0};
    assert(strcmp(opd2404_format_memory_gb(total12G, buf, sizeof(buf)), "12.0 GB") == 0);

    /* 4. 温度安全阈值与格式化 */
    assert(opd2404_classify_temp_level(320, true) == PAD_TEMP_LEVEL_NORMAL);
    assert(opd2404_classify_temp_level(360, true) == PAD_TEMP_LEVEL_WARM);
    assert(opd2404_classify_temp_level(415, true) == PAD_TEMP_LEVEL_HOT);
    assert(opd2404_classify_temp_level(460, true) == PAD_TEMP_LEVEL_CRITICAL);
    assert(opd2404_classify_temp_level(500, false) == PAD_TEMP_LEVEL_NORMAL);
    assert(opd2404_classify_temp_level(620, false) == PAD_TEMP_LEVEL_WARM);
    assert(opd2404_classify_temp_level(760, false) == PAD_TEMP_LEVEL_HOT);
    assert(opd2404_classify_temp_level(880, false) == PAD_TEMP_LEVEL_CRITICAL);
    assert(strcmp(opd2404_format_temp_deci_c(423, buf, sizeof(buf)), "42.3°C") == 0);
    assert(strcmp(opd2404_format_temp_deci_c(-500, buf, sizeof(buf)), "--") == 0);

    /* 5. 网络路由表安全跨步、接口过滤与网速格式化边界 */
    uint8_t rtBuf[32];
    memset(rtBuf, 0, sizeof(rtBuf));
    uint16_t len1 = 20u;
    memcpy(rtBuf, &len1, 2);
    rtBuf[3] = 18u;
    /* 附带伪造 sockaddr_dl: family=18 @off 1, nlen=3 @off 5, data="en0" @off 8 (8+8+3=19 <= 20) */
    rtBuf[8 + 1] = 18u;
    rtBuf[8 + 5] = 3u;
    memcpy(rtBuf + 8 + 8, "en0", 3);
    size_t off = 0u;
    uint16_t mlen = 0u;
    uint8_t mtype = 0u;
    const uint8_t *payload = NULL;
    assert(opd2404_rtmsg_next(rtBuf, 20u, &off, &mlen, &mtype, &payload) == true);
    assert(off == 20u && mlen == 20u && mtype == 18u);
    char ifname[16] = {0};
    assert(opd2404_extract_rt_ifname(payload, mlen, 8u, 1u, 5u, 8u, 18u, ifname, sizeof(ifname)) == true);
    assert(strcmp(ifname, "en0") == 0);
    /* 截断越界防御：msglen=16 时拒绝读取越界字节 */
    assert(opd2404_extract_rt_ifname(payload, 16u, 8u, 1u, 5u, 8u, 18u, ifname, sizeof(ifname)) == false);
    assert(opd2404_rtmsg_next(rtBuf, 20u, &off, &mlen, &mtype, &payload) == false);

    assert(opd2404_is_counted_net_interface("en0") == true);
    assert(opd2404_is_counted_net_interface("en5") == true);
    assert(opd2404_is_counted_net_interface("lo0") == false);
    assert(opd2404_is_counted_net_interface("utun3") == false);
    assert(opd2404_is_counted_net_interface("awdl0") == false);
    assert(opd2404_is_counted_net_interface("bridge0") == false);
    assert(opd2404_is_counted_net_interface(NULL) == false);

    assert(opd2404_compute_net_rate(1000u, 3048u, 2.0) == 1024u);
    assert(opd2404_compute_net_rate(5000u, 1000u, 1.0) == 0u);
    assert(opd2404_compute_net_rate(0u, 1024u, 0.01) == 0u);

    assert(strcmp(opd2404_format_net_rate(0u, buf, sizeof(buf)), "0 KB/s") == 0);
    assert(strcmp(opd2404_format_net_rate(511u, buf, sizeof(buf)), "0 KB/s") == 0);
    assert(strcmp(opd2404_format_net_rate(999u * 1024u, buf, sizeof(buf)), "999 KB/s") == 0);
    assert(strcmp(opd2404_format_net_rate(1024u * 1024u, buf, sizeof(buf)), "1.0 MB/s") == 0);
    assert(strcmp(opd2404_format_net_rate(100u * 1024u * 1024u, buf, sizeof(buf)), "100 MB/s") == 0);
    assert(strcmp(opd2404_format_net_rate(1342177280ULL, buf, sizeof(buf)), "1.25 GB/s") == 0);
    assert(strcmp(opd2404_format_bytes_short(1536u * 1024u, buf, sizeof(buf)), "1.5 MB") == 0);

    /* 6. 28 点 Sparkline、定宽瓦数、背光百分比、刷新率档位与顶栏渲染守卫 */
    double hist[OPD2404_SPARKLINE_CAP];
    unsigned hcnt = 0u;
    for (unsigned i = 0u; i < 35u; ++i) {
        opd2404_sparkline_push(hist, OPD2404_SPARKLINE_CAP, &hcnt, (double)(i + 1u));
    }
    assert(hcnt == OPD2404_SPARKLINE_CAP);
    assert(fabs(hist[0] - 8.0) < 1e-6);
    assert(fabs(hist[OPD2404_SPARKLINE_CAP - 1u] - 35.0) < 1e-6);
    assert(fabs(opd2404_sparkline_peak(hist, hcnt, 10.0) - 35.0) < 1e-6);
    assert(fabs(opd2404_sparkline_peak(hist, hcnt, 100.0) - 100.0) < 1e-6);

    assert(strcmp(opd2404_format_watts_compact(25, buf, sizeof(buf)), "2.5 W") == 0);
    assert(strcmp(opd2404_format_watts_compact(264, buf, sizeof(buf)), "26 W") == 0);
    assert(strcmp(opd2404_format_watts_compact(265, buf, sizeof(buf)), "27 W") == 0);
    assert(strcmp(opd2404_format_watts_compact(-1, buf, sizeof(buf)), "-- W") == 0);

    assert(opd2404_brightness_raw_to_percent(0, 2047) == 0);
    assert(opd2404_brightness_raw_to_percent(1024, 2047) == 50);
    assert(opd2404_brightness_raw_to_percent(2047, 2047) == 100);
    assert(opd2404_brightness_raw_to_percent(-1, 2047) == -1);

    assert(opd2404_panel_min_hz_is_valid_preset(30) == true);
    assert(opd2404_panel_min_hz_is_valid_preset(60) == true);
    assert(opd2404_panel_min_hz_is_valid_preset(120) == true);
    assert(!opd2404_panel_min_hz_is_valid_preset(144));
    assert(opd2404_panel_hz_is_valid_preset(144));
    assert(opd2404_panel_hz_is_valid_preset(0));
    assert(!opd2404_panel_hz_is_valid_preset(145));
    assert(opd2404_sysctl_key_is_allowed_write(OPD2404_SYSCTL_PANEL_HZ));
    assert(opd2404_panel_min_hz_is_valid_preset(90) == false);
    assert(opd2404_panel_min_hz_bucket(30) == 30);
    assert(opd2404_panel_min_hz_bucket(60) == 60);
    assert(opd2404_panel_min_hz_bucket(120) == 120);
    assert(opd2404_panel_min_hz_bucket(144) == 120);

    PadWifiLink link;
    const char *report = "OPD2404 ath12k: stage=4 freq=5180 linked=1 dispatch=3:3\n"
                         "OPD2404 ath12k dp: rx=[] tx=[] ring=[] link=[freq 5180 rssi -53 tx 1201.5 Mbps flags 8]\n";
    assert(opd2404_parse_wifi_link(report, &link));
    assert(link.channel == 36 && link.rssi_dbm == -53 && link.tx_deci_mbps == 12015);
    assert(!opd2404_parse_wifi_link("OPD2404 ath12k: stage=4 freq=5180 linked=0 dispatch=2:2\n", &link));
    assert(!opd2404_parse_wifi_link("OPD2404 ath12k: stage=4 freq=2413 linked=1 dispatch=2:2\n", &link));
    assert(opd2404_parse_wifi_link("OPD2404 ath12k: stage=4 freq=2412 dispatch=1:1\n"
                                   "OPD2404 ath12k dp: link=[freq 5180 rssi -52 tx 30.0 Mbps]\n", &link));
    assert(link.channel == 1 && !link.rssi_dbm && !link.tx_deci_mbps);
    assert(opd2404_parse_wifi_link("OPD2404 ath12k: stage=4 freq=5955 dispatch=1:1\n", &link));
    assert(link.channel == 1 && link.frequency_mhz == 5955);

    PadBarRenderState rst = {0.0, 0.0, false};
    assert(opd2404_bar_should_render(&rst, true, true, 2.0) == true);
    assert(opd2404_bar_commit_needs_resize(&rst, 128.0, 2.0) == true);
    assert(opd2404_bar_should_render(&rst, true, true, 2.0) == false);
    assert(opd2404_bar_should_render(&rst, false, true, 2.0) == true);
    assert(opd2404_bar_should_render(&rst, true, false, 2.0) == true);
    assert(opd2404_bar_should_render(&rst, true, true, 1.0) == true);
    assert(opd2404_bar_commit_needs_resize(&rst, 128.2, 2.0) == false);
    assert(opd2404_bar_commit_needs_resize(&rst, 134.0, 2.0) == true);

    assert(opd2404_popover_max_height(1060.0) <= 860.0);
    assert(opd2404_popover_max_height(300.0) == 360.0);

    assert(opd2404_auto_sleep_is_valid_preset(0));
    assert(opd2404_auto_sleep_is_valid_preset(10));
    assert(opd2404_auto_sleep_is_valid_preset(30));
    assert(opd2404_auto_sleep_is_valid_preset(60));
    assert(!opd2404_auto_sleep_is_valid_preset(45));
    assert(opd2404_auto_sleep_bucket_sec(-1) == 0);
    assert(opd2404_auto_sleep_bucket_sec(15) == 10);
    assert(opd2404_auto_sleep_bucket_sec(40) == 30);
    assert(opd2404_auto_sleep_bucket_sec(90) == 60);
    assert(opd2404_auto_sleep_pack_notify_state(10) == (OPD2404_AUTO_SLEEP_STATE_VALID_BIT | 10ULL));
    assert(opd2404_perf_profile_is_valid(0) && opd2404_perf_profile_is_valid(1) && opd2404_perf_profile_is_valid(2));
    assert(!opd2404_perf_profile_is_valid(3));
    assert(opd2404_perf_profile_bucket(-1) == 0 && opd2404_perf_profile_bucket(5) == 2);
    assert(opd2404_perf_pack_notify_state(2) == (OPD2404_PERF_STATE_VALID_BIT | 2ULL));
    assert(opd2404_touch_mode_is_valid(0) && opd2404_touch_mode_is_valid(1));
    assert(!opd2404_touch_mode_is_valid(2));
    assert(opd2404_touch_mode_bucket(0) == 0 && opd2404_touch_mode_bucket(3) == 1);
    assert(opd2404_touch_mode_pack_notify_state(1) == (OPD2404_TOUCH_MODE_STATE_VALID_BIT | 1ULL));
    assert(opd2404_pogo_palm_is_valid_preset(0) && opd2404_pogo_palm_is_valid_preset(300) && opd2404_pogo_palm_is_valid_preset(500));
    assert(!opd2404_pogo_palm_is_valid_preset(150));
    assert(opd2404_pogo_palm_bucket_ms(-1) == 0 && opd2404_pogo_palm_bucket_ms(350) == 300 && opd2404_pogo_palm_bucket_ms(999) == 500);
    assert(opd2404_pogo_palm_pack_notify(500) == (OPD2404_POGO_PALM_STATE_VALID_BIT | 500ULL));
    assert(opd2404_touch_wake_is_valid(0) && opd2404_touch_wake_is_valid(1) && !opd2404_touch_wake_is_valid(2));
    assert(opd2404_touch_wake_normalize(0) == 0 && opd2404_touch_wake_normalize(7) == 1);
    assert(opd2404_touch_wake_pack_notify(1) == (OPD2404_TOUCH_WAKE_STATE_VALID_BIT | 1ULL));
    PadPowerdStatus pst;
    assert(opd2404_powerd_parse_status_reply(
        "OK auto_sleep=30 perf=2 touch_mode=1 pogo_palm_ms=500 touch_wake=0\n", &pst));
    assert(pst.has_auto_sleep && pst.auto_sleep_sec == 30);
    assert(pst.has_perf && pst.perf_profile == 2);
    assert(pst.has_touch_mode && pst.touch_mode == 1);
    assert(pst.has_pogo_palm && pst.pogo_palm_ms == 500);
    assert(pst.has_touch_wake && pst.touch_wake == 0);
    assert(opd2404_powerd_parse_status_reply("OK auto_sleep=15 perf=9 touch_mode=1\n", &pst));
    assert(!pst.has_auto_sleep && !pst.has_perf && pst.has_touch_mode && pst.touch_mode == 1);
    assert(!opd2404_powerd_parse_status_reply("ERR unauthorized\n", &pst));
    assert(!opd2404_powerd_parse_status_reply("OK auto_sleep=999\n", &pst));
    return 0;
}
'''


class CaihongStatusBentoTests(unittest.TestCase):
    @unittest.skipUnless(CC, "PATH 中没有 C 编译器")
    def test_companion_policy_bento_c11(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "bento_policy.c"
            exe = Path(tmp) / "bento_policy"
            src.write_text(BENTO_POLICY_HARNESS, encoding="utf-8")
            subprocess.run(
                [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{ROOT}", str(src), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    @unittest.skipUnless(CXX, "PATH 中没有 C++ 编译器")
    def test_companion_policy_bento_cpp17(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "bento_policy.cpp"
            exe = Path(tmp) / "bento_policy_cpp"
            src.write_text(BENTO_POLICY_HARNESS, encoding="utf-8")
            subprocess.run(
                [CXX, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-iquote", str(ROOT), str(src), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_zero_swift_zero_extra_frameworks_and_lf_endings(self):
        comp_dir = ROOT / "userland/pad-companion"
        self.assertEqual(list(comp_dir.rglob("*.swift")), [])

        build_py = (ROOT / "scripts/build_pad_companion.py").read_text(encoding="utf-8")
        self.assertIn('"-framework", "AppKit", "-framework", "Foundation", "-framework", "IOKit"', build_py)
        for forbidden in ("QuartzCore", "SystemConfiguration", "SwiftUI", "CoreGraphics"):
            self.assertNotIn(f'"-framework", "{forbidden}"', build_py)

        ent = plistlib.loads((comp_dir / "entitlements.plist").read_bytes())
        self.assertEqual(ent, {})

        for rel in (
            "userland/pad-companion/CompanionPolicy.h",
            "userland/pad-companion/CaihongMetrics.h",
            "userland/pad-companion/CaihongMenuBarRenderer.h",
            "userland/pad-companion/CaihongStatusPopover.h",
            "userland/pad-companion/PadCompanion.m",
        ):
            raw = (ROOT / rel).read_bytes()
            self.assertNotIn(b"\r\n", raw, f"{rel} 不得包含 CRLF 行尾")
            text = raw.decode("utf-8")
            self.assertIn("SPDX-License-Identifier: BSD-2-Clause-Patent", text)

    def test_track4_telemetry_alignment_and_renderer_contracts(self):
        metrics = (ROOT / "userland/pad-companion/CaihongMetrics.h").read_text(encoding="utf-8")
        for token in (
            '"PumpVbusMV"',
            '"PumpIbusMA"',
            '"AdapterRatedWatts"',
            '"PowerTelemetryData"',
            "CaihongCharger",
            "getifaddrs",
            "NET_RT_IFLIST2",
            "opd2404_summarize_power_ex",
            "opd2404_compute_memory_metrics",
            "opd2404_normalize_battery_temp_deci_c",
            "mach_port_deallocate",
            "vm_deallocate",
            "freeifaddrs",
        ):
            self.assertIn(token, metrics)

        renderer = (ROOT / "userland/pad-companion/CaihongMenuBarRenderer.h").read_text(encoding="utf-8")
        for token in (
            "NSBitmapImageRep",
            "performAsCurrentDrawingAppearance:",
            "opd2404_bar_should_render",
            "opd2404_bar_commit_needs_resize",
            "opd2404_format_watts_compact",
            "opd2404_format_net_rate",
        ):
            self.assertIn(token, renderer)

    def test_board_telemetry_exports(self):
        folder = ROOT / "userland/pad-companion"
        metrics = (folder / "CaihongMetrics.h").read_text(encoding="utf-8")
        policy = (folder / "CompanionPolicy.h").read_text(encoding="utf-8")
        kernel = (ROOT / "package/KernelSupport.c").read_text(encoding="utf-8")
        battery = (ROOT / "package/PadBattery.cpp").read_text(encoding="utf-8")
        defines = dict(re.findall(r'#define (OPD2404_SYSCTL_\w+)\s+"([^"]+)"', policy))
        names = {defines[token] for token in re.findall(r'OPD2404_SYSCTL_\w+', metrics)}
        names.update(re.findall(r'"((?:hw|machdep)\.opd2404_\w+)"', metrics))
        # 显式列出消费端字段。删掉一个读数也应触发检查。
        hw = ("bluetooth_status brightness charge_limit_pct charge_policy_status cpufreq_status "
              "crashlog_status display_pacing gpu_max_level lpm night_shift_kelvin panel_auto_min_hz panel_hz "
              "pen_status pencil_status pogo_mac_mods thermal_status torch wifi_status")
        self.assertEqual(names, {"hw.opd2404_" + key for key in hw.split()} | {"machdep.opd2404_wifi_ready"})
        for name in sorted(names):
            group, key = name.split(".")
            self.assertIn(f"SYSCTL_PROC(_{group}, OID_AUTO, {key},", kernel, name)
        self.assertIn('IOServiceMatching("CaihongBattery")', metrics)
        self.assertIn("class CaihongBattery : public IOPMPowerSource", battery)
        power = ("PMICSampleValid CurrentCapacity MaxCapacity ExternalConnected IsCharging FullyCharged "
                 "Voltage InstantAmperage Amperage Temperature MaximumCapacityPercent "
                 "NominalChargeCapacity DesignCapacity CycleCount")
        charger = ("CaihongCharger Mode FastChargeEnabled ThermalSuspended UsbVoltageMV UsbCurrentMA "
                   "PumpVbusMV PumpIbusMA AdapterRatedWatts")
        detail = "AdapterDetails Watts AdapterVoltage Current PowerTelemetryData SystemPowerIn SystemLoad BatteryPower"
        keys = set(re.findall(r'\w+\[@"(\w+)"\]', metrics))
        self.assertEqual(keys, set((power + " " + charger + " " + detail).split()))
        for name in ("IOPMPowerSource", "IOUSBHostDevice", "IOUSBHostInterface", "AppleUSBECMData", "AppleUSBNCMData"):
            self.assertIn(f'"{name}"', metrics)
        for key in keys:
            self.assertTrue(f'"{key}"' in battery or f"set{key}(" in battery, key)
        for key in ("hw.memsize", "vm.swapusage", "kern.memorystatus_vm_pressure_level",
                    "kern.boottime", "kern.osrelease", "hw.model"):
            self.assertIn(f'"{key}"', metrics)
        wifi = (ROOT / "package/PadWifiRuntime.cpp").read_text(encoding="utf-8")
        self.assertIn("freq=%u linked=%u", wifi)
        self.assertIn("link=[%s]", wifi)
        self.assertIn("freq %u rssi %d tx %u.%u Mbps", (ROOT / "scripts/build_pad_ath12k.py").read_text(encoding="utf-8"))
        self.assertIn('CaihongReadSysctlString("hw.opd2404_wifi_status", 4096)', metrics)
        self.assertNotIn("screenWidthPx = 3000", metrics)

    def test_boot_rotation_keyboard_sources(self):
        def read(rel):
            return (ROOT / rel).read_text(encoding="utf-8")

        boot = read("userland/boot-switch/boot-switch.c")
        driver = read("package/PadBootControl.cpp")
        for key in ("opd2404_boot_next", "opd2404_boot_guard"):
            self.assertIn(f'"hw.{key}"', boot)
            self.assertIn(f"SYSCTL_PROC(_hw, OID_AUTO, {key},", driver)
        panel = read("userland/pad-companion/CompanionPolicy.h") + read("userland/pad-companion/PadCompanion.m")
        rotate = read("userland/rotate/AutoRotatePolicy.h")
        osk = read("userland/osk/OskPolicy.h") + read("userland/osk/pad-osk.m")
        for provider, keys in [
            (rotate, ("org.opd2404.rotated", "Locked", "LockedDegrees", "org.opd2404.rotated.prefs")),
            (osk, ("org.opd2404.osk", "OskMode", "org.opd2404.osk.prefs", "org.opd2404.touchkeyboard.visible")),
        ]:
            for key in keys:
                self.assertIn(f'"{key}"', provider)
                self.assertIn(f'"{key}"', panel)
        self.assertIn('"org.opd2404.powerd.autoSleep"', read("userland/powerd/PowerPolicy.h"))
        self.assertIn('"org.opd2404.powerd.autoSleep"', panel)
        self.assertIn('"org.opd2404.powerd.perfProfile"', read("userland/powerd/PowerPolicy.h"))
        self.assertIn('"org.opd2404.powerd.perfProfile"', panel)
        self.assertIn('"org.opd2404.powerd.touchMode"', read("userland/powerd/PowerPolicy.h"))
        self.assertIn('"org.opd2404.powerd.touchMode"', panel)
        self.assertIn("OPD2404_TOUCH_KEYBOARD_VISIBLE_NOTIFY", read("userland/osk/app/TouchKeyboardMain.mm"))

    def test_delegate_wiring_and_tracking(self):
        folder = ROOT / "userland/pad-companion"
        main = (folder / "PadCompanion.m").read_text(encoding="utf-8")
        self.assertIn("objc_precise_lifetime", main)
        self.assertIn("popoverDidShow:", main)
        self.assertIn("self.popoverController.delegate = self", main)
        self.assertIn("self.updateWindowController.delegate = self", main)
        for filename, protocol in [("CaihongStatusPopover.h", "CaihongStatusPopoverDelegate"),
                                   ("CaihongUpdateWindow.h", "CaihongUpdateWindowDelegate")]:
            code = (folder / filename).read_text(encoding="utf-8")
            declarations = code.split("@protocol " + protocol, 1)[1].split("@end", 1)[0]
            for method in re.findall(r"- \(void\)(\w+)", declarations):
                self.assertIn(f"- (void){method}", main)
                self.assertIn(f"[self.delegate {method}", code)
            for action in set(re.findall(r'(?:@selector\(|@"|\b)(on[A-Z]\w+:)', code)):
                self.assertIn(f"- (void){action}", code)
            self.assertIn("CaihongInteractionInProgress()", code)
            self.assertIn("dispatch_after", code)
        popover = (folder / "CaihongStatusPopover.h").read_text(encoding="utf-8")
        for token in ("pressedMouseButtons", "NSEventTrackingRunLoopMode", "NSApp.modalWindow",
                      "_customizeRendered", "acceptsFirstMouse:", "NSEventMaskLeftMouseUp"):
            self.assertIn(token, popover)
        companion_m = (ROOT / "userland/pad-companion/PadCompanion.m").read_text(encoding="utf-8")
        self.assertIn("syncPreferencesWithPowerdAllowRetry:", companion_m)
        self.assertIn("refreshPreferencesFromPowerd", companion_m)
        self.assertEqual(popover.count(" : CaihongControlButton"), 4)
        self.assertNotIn("on\": @(_ctrl.oskFocusMode)", popover)
        self.assertIn("ctrl.oskVisible = PadOskVisible()", main)
        self.assertIn('requestBootCommand:@"status"', main)
        self.assertIn('requestBootCommand:@"ota-cancel"', main)
        self.assertIn("generation != strongSelf.otaGeneration", main)

    def test_bento_popover_and_dual_interaction_contracts(self):
        popover = (ROOT / "userland/pad-companion/CaihongStatusPopover.h").read_text(encoding="utf-8")
        for token in (
            "kCaihongPopoverWidth = 360.0",
            "NSVisualEffectMaterialPopover",
            "CaihongBentoCardView",
            "CaihongSparklineView",
            "CaihongCapsuleBarView",
            "CaihongQuickTileButton",
            "CaihongPillSupervooc",
            "全部硬件与系统参数",
            "预览版 (Beta)",
            "onToggleBetaChannel:",
            "onOnlineUpgrade:",
            "onCheckUpdates:",
            "onSegPanelHzChanged:",
            "onSegTorchChanged:",
            "onSegNightShiftChanged:",
            "onSegChargeLimitChanged:",
            "onSegTouchModeChanged:",
            "onSegPerfProfileChanged:",
            "onSegAutoSleepChanged:",
            "onSegRotateChanged:",
            "onSegOskModeChanged:",
            "onToggleAutoFitWindows:",
            "onFitWindowsNow:",
            "onOpenReleases:",
            "onQuitApp:",
            "currentLayoutKey",
            "updateDynamicViewsInPlace",
            "onBootAndroid:",
            "onBootMenu:",
            "onBootFastboot:",
            "onShutdown:",
        ):
            self.assertIn(token, popover)
        self.assertNotIn("onShowClassicMenu:", popover)
        self.assertNotIn("popoverRequestShowClassicMenuFromView:", popover)

        main_m = (ROOT / "userland/pad-companion/PadCompanion.m").read_text(encoding="utf-8")
        for token in (
            '#import "CaihongMetrics.h"',
            '#import "CaihongMenuBarRenderer.h"',
            '#import "CaihongStatusPopover.h"',
            "NSPopoverDelegate",
            "NSPopoverBehaviorTransient",
            "self.popover.animates = NO;",
            "sendActionOn:(NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown)",
            "closePopoverIfShown",
            "popoverClosedAtSec",
            "popoverClosedEventNumber",
            "PadMouseClickEventNumber",
            "PadPopoverShouldSuppressReopen",
            "CaihongMonotonicSeconds()",
            "CaihongStatusPopoverDelegate",
            "handleStatusBarClick:",
            "PadMigrateDockThreeFingerGesturesOnce",
            "DockThreeFingerGesturesMigratedV1",
            "popoverSetRotateModeAuto:(BOOL)autoRotate degrees:(int)degrees",
            "popoverSetTouchMode:",
            "popoverSetPerfProfile:",
            "popoverSetAutoSleepDelaySec:",
            "popoverSetOskLayoutMode:",
            "popoverToggleAutoFitRotatedWindows",
            "popoverFitRotatedWindowsNow",
            "popoverOpenReleasesPage",
            "popoverQuitApp",
            "refreshAfterControlChange",
            "NSWorkspaceScreensDidSleepNotification",
            "NSWorkspaceWillSleepNotification",
            "NSWorkspaceSessionDidResignActiveNotification",
            "AppleInterfaceThemeChangedNotification",
            "actionToggleBetaChannel:",
            "actionOnlineUpgradeNow:",
            "actionShutdownPad:",
            "actionSetPanelMinHz:",
        ):
            self.assertIn(token, main_m)
        self.assertNotIn("showClassicMenuAtView:", main_m)
        self.assertNotIn("rebuildMenu", main_m)
        self.assertNotIn("CFAbsoluteTimeGetCurrent()", main_m)
        sleep_fn = main_m.split("- (void)handleSystemSleep:", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("[self closePopoverIfShown];", sleep_fn)
        self.assertNotIn("performClose:", sleep_fn)
        # 滑动性能与纯 AppKit 零 QuartzCore 守卫：保持图层缓存、禁用越界 CALayer 属性访问与异步绘制数据竞争、启用 Overlay 滚动条并停止每 2 秒轮询 boot-switch
        self.assertNotIn("self.layer.", popover)
        self.assertNotIn("drawsAsynchronously", popover)
        self.assertIn("NSViewLayerContentsRedrawOnSetNeedsDisplay", popover)
        self.assertIn("NSScrollerStyleOverlay", popover)
        self.assertIn("_scrollView.contentView.copiesOnScroll = NO;", popover)
        async_fn = main_m.split("- (void)refreshPopoverAndBarAsync {", 1)[1].split("if (self.telemetryInFlight", 1)[0]
        self.assertNotIn("refreshBootStatus", async_fn)

    def test_popover_instant_open_and_interactive_scrolling(self):
        popover = (ROOT / "userland/pad-companion/CaihongStatusPopover.h").read_text(encoding="utf-8")
        main_m = (ROOT / "userland/pad-companion/PadCompanion.m").read_text(encoding="utf-8")
        companion_plist = (ROOT / "userland/pad-companion/org.opd2404.companion.plist").read_text(encoding="utf-8")
        self.assertIn("<key>ProcessType</key><string>App</string>", companion_plist)
        self.assertIn("<key>POSIXSpawnType</key><string>App</string>", companion_plist)
        for plist_rel in (
            "userland/osk/org.opd2404.osk.plist",
            "userland/rotate/org.opd2404.rotated.plist",
        ):
            plist_txt = (ROOT / plist_rel).read_text(encoding="utf-8")
            self.assertIn("<key>ProcessType</key>", plist_txt, plist_rel)
            self.assertIn("<string>Interactive</string>", plist_txt, plist_rel)

        self.assertIn("isCompatibleWithResponsiveScrolling", popover)
        self.assertIn("postsBoundsChangedNotifications = YES", popover)
        self.assertIn("NSViewBoundsDidChangeNotification", popover)
        self.assertIn("CaihongSetLabelTextIfChanged", popover)
        # 彻底去除 macOS 27 Tahoe SwiftUI/RenderBox Aquaduck 控件并启用卡片图层扁平化与全高预热
        for token in ("CaihongSegmentedBar", "CaihongCheckboxButton", "CaihongSeparatorView",
                      "canDrawSubviewsIntoLayer = YES", "prepareContentInRect:",
                      "NSGlassEffectView", "popoverDidFinishLiveScrolling"):
            self.assertIn(token, popover)
        for forbidden in ("NSSegmentedControl", "[NSButton checkboxWithTitle:", "NSBoxSeparator",
                          "电池 %s", "Bat %s", "⚡ %s"):
            self.assertNotIn(forbidden, popover)

        for token in ("addGlobalMonitorForEventsMatchingMask:",
                      "NSWorkspaceDidActivateApplicationNotification",
                      "NSApplicationDidResignActiveNotification",
                      "pendingStatusBarRenderAfterScroll"):
            self.assertIn(token, main_m)

        open_fn = main_m.split("- (void)openPopoverInCustomizeMode:(BOOL)customize {", 1)[1].split("\n}\n", 1)[0]
        self.assertNotIn("[self refreshPopoverAndBar];", open_fn)
        self.assertIn("[self pushSnapshotToPopover];", open_fn)
        self.assertIn("[self refreshPopoverAndBarAsync];", open_fn)
        self.assertIn("beginPopoverInteractiveActivity", open_fn)
        self.assertIn("beginActivityWithOptions:", main_m)
        self.assertIn("NSActivityLatencyCritical", main_m)

        ctrl_refresh_fn = main_m.split("- (void)refreshAfterControlChange {", 1)[1].split("\n}\n", 1)[0]
        self.assertNotIn("[self refreshPopoverAndBar];", ctrl_refresh_fn)
        self.assertIn("[self refreshPopoverAndBarAsync];", ctrl_refresh_fn)

        did_show_fn = main_m.split("- (void)popoverDidShow:(NSNotification *)notification {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("resetTransientLayoutStateAndRebuild:NO", did_show_fn)

    def test_popover_performance_and_bar_snapshot_merge_contracts(self):
        comp_dir = ROOT / "userland/pad-companion"
        popover = (comp_dir / "CaihongStatusPopover.h").read_text(encoding="utf-8")
        self.assertIn("CaihongDetailRowsView", popover)
        self.assertIn("NSBitmapImageRep", popover)
        self.assertIn("viewDidChangeEffectiveAppearance", popover)
        self.assertIn("_cachedGradAppearanceName", popover)
        self.assertIn("applyPowerPill:_pwrPill fullWidth:", popover)
        self.assertIn("pill.frame = nextFrame;", popover)
        self.assertIn("NSCompositingOperationSourceOver", popover)
        self.assertIn("invalidateAppearance", popover)

        upd_win = (comp_dir / "CaihongUpdateWindow.h").read_text(encoding="utf-8")
        self.assertNotIn("NSVisualEffectStateActive", upd_win)

        renderer = (comp_dir / "CaihongMenuBarRenderer.h").read_text(encoding="utf-8")
        self.assertIn("drawTintedSymbolNamed:", renderer)
        self.assertNotIn('(__bridge const void *)sym', renderer)

        main_m = (comp_dir / "PadCompanion.m").read_text(encoding="utf-8")
        self.assertIn("PadMergeBarSnapshotInto(", main_m)
        bar_async = main_m.split("- (void)refreshStatusBarTitleAsync {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("PadMergeBarSnapshotInto(", bar_async)
        self.assertIn("telemetryPendingRefresh", bar_async)
        ctrl_ref = main_m.split("- (void)refreshAfterControlChange {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("pushSnapshotToPopover", ctrl_ref)
        self.assertIn("refreshPopoverAndBarAsync", ctrl_ref)
        self.assertNotIn("refreshPopoverAndBar]", ctrl_ref)
        self.assertIn("refreshStatusBarTitleAsync", ctrl_ref)

    @unittest.skipUnless(sys.platform == "darwin" and shutil.which("clang"), "需要 macOS clang + AppKit")
    def test_companion_objc_runtime_behavior(self):
        main_m = (ROOT / "userland/pad-companion/PadCompanion.m").read_text(encoding="utf-8")
        merge_start = main_m.index("static void PadMergeBarSnapshotInto(")
        merge_end = main_m.index("\n- (void)refreshStatusBarTitle {", merge_start)
        merge_fn = main_m[merge_start:merge_end]
        ev_start = main_m.index("static NSInteger PadMouseClickEventNumber(")
        ev_end = main_m.index("\n- (void)recordPopoverCloseFromCurrentEvent {", ev_start)
        ev_fn = main_m[ev_start:ev_end]
        harness = r'''
#undef NDEBUG
#import <AppKit/AppKit.h>
#import <assert.h>
#import <math.h>
#import <string.h>
#import "userland/pad-companion/CaihongMetrics.h"
#import "userland/pad-companion/CaihongMenuBarRenderer.h"
#import "userland/pad-companion/CaihongStatusPopover.h"

''' + merge_fn + "\n" + ev_fn + r'''

static CaihongDetailRowsView *findDetailView(NSView *v) {
    if ([v isKindOfClass:[CaihongDetailRowsView class]]) return (CaihongDetailRowsView *)v;
    for (NSView *sub in v.subviews) {
        CaihongDetailRowsView *hit = findDetailView(sub);
        if (hit) return hit;
    }
    return nil;
}

static CaihongPillButton *findPillByTextPrefix(NSView *v, NSString *prefix) {
    if ([v isKindOfClass:[CaihongPillButton class]]) {
        CaihongPillButton *p = (CaihongPillButton *)v;
        if (p.pillText && [p.pillText hasPrefix:prefix]) return p;
    }
    for (NSView *sub in v.subviews) {
        CaihongPillButton *hit = findPillByTextPrefix(sub, prefix);
        if (hit) return hit;
    }
    return nil;
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];

        /* 0. Verify PadMouseClickEventNumber & PadPopoverCloseGuard across all interaction sequences. */
        NSEvent *appKitEv = [NSEvent otherEventWithType:NSEventTypeAppKitDefined
                                               location:NSZeroPoint
                                          modifierFlags:0
                                              timestamp:0
                                           windowNumber:0
                                                context:nil
                                                subtype:0
                                                  data1:0
                                                  data2:0];
        assert(PadMouseClickEventNumber(appKitEv) == 0);
        NSEvent *keyEv = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                          location:NSZeroPoint
                                     modifierFlags:0
                                         timestamp:0
                                      windowNumber:0
                                           context:nil
                                        characters:@"\x1b"
                       charactersIgnoringModifiers:@"\x1b"
                                         isARepeat:NO
                                           keyCode:53];
        assert(PadMouseClickEventNumber(keyEv) == 0);
        NSEvent *mouseEv1 = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown
                                               location:NSZeroPoint
                                          modifierFlags:0
                                              timestamp:0
                                           windowNumber:0
                                                context:nil
                                            eventNumber:4242
                                             clickCount:1
                                               pressure:1.0];
        NSEvent *mouseEv2 = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown
                                               location:NSZeroPoint
                                          modifierFlags:0
                                              timestamp:0
                                           windowNumber:0
                                                context:nil
                                            eventNumber:4243
                                             clickCount:1
                                               pressure:1.0];
        assert(PadMouseClickEventNumber(mouseEv1) == 4242);

        /* 0a. Same-click bounce suppressed once and consumed; immediate distinct click allowed. */
        PadPopoverCloseGuard guard = {0};
        PadPopoverRecordClose(&guard, mouseEv1, 100.0);
        /* Secondary close notification (e.g. popoverDidClose) must not overwrite timestamp or event. */
        PadPopoverRecordClose(&guard, appKitEv, 100.05);
        assert(fabs(guard.closedAtMonoSec - 100.0) < 1e-6);
        assert(guard.closedEventNumber == 4242);
        assert(PadPopoverShouldSuppressReopen(&guard, mouseEv1, 100.01, 0.20) == YES);
        assert(PadPopoverShouldSuppressReopen(&guard, mouseEv2, 100.06, 0.20) == NO);

        /* 0b. Distinct rapid mouse click after close is NOT swallowed. */
        PadPopoverRecordClose(&guard, mouseEv1, 200.0);
        assert(PadPopoverShouldSuppressReopen(&guard, mouseEv2, 200.05, 0.20) == NO);

        /* 0c. Keyboard Esc close clears stale mouse eventNumber and uses 200 ms monotonic window. */
        PadPopoverResetCloseGuard(&guard);
        guard.closedEventNumber = 4242;
        PadPopoverRecordClose(&guard, keyEv, 300.0);
        assert(guard.closedEventNumber == 0);
        assert(PadPopoverShouldSuppressReopen(&guard, mouseEv1, 300.05, 0.20) == YES);
        assert(PadPopoverShouldSuppressReopen(&guard, mouseEv1, 300.25, 0.20) == NO);

        /* 0d. Expired mouse eventNumber (>= 200 ms) never suppresses even if eventNumber repeats. */
        PadPopoverRecordClose(&guard, mouseEv1, 400.0);
        assert(PadPopoverShouldSuppressReopen(&guard, mouseEv1, 400.25, 0.20) == NO);

        /* 0e. Menu bar renderer temperature signature matches rounded drawing (40.4 C vs 40.5 C). */
        CaihongMenuBarRenderer *barRenderer = [[CaihongMenuBarRenderer alloc] init];
        CaihongTelemetrySnapshot t404, t405;
        memset(&t404, 0, sizeof(t404));
        memset(&t405, 0, sizeof(t405));
        t404.thermal.has_cpu = true; t404.thermal.cpu_deci_c = 404;
        t405.thermal.has_cpu = true; t405.thermal.cpu_deci_c = 405;
        CaihongBarDisplayPrefs tPrefs;
        memset(&tPrefs, 0, sizeof(tPrefs));
        tPrefs.liveBarEnabled = true;
        tPrefs.showTemp = true;
        NSString *sig404 = [barRenderer signatureForSnapshot:&t404 prefs:tPrefs hasUpdate:NO];
        NSString *sig405 = [barRenderer signatureForSnapshot:&t405 prefs:tPrefs hasUpdate:NO];
        assert(![sig404 isEqualToString:sig405]);
        assert([sig404 containsString:@"T=40,"]);
        assert([sig405 containsString:@"T=41,"]);

        /* 1. Verify PadMergeBarSnapshotInto preserves all full-panel capability bits & hardware metadata. */
        CaihongTelemetrySnapshot full;
        memset(&full, 0, sizeof(full));
        full.cpuTotalPct = 12;
        full.hasTorch = true;
        full.torchPct = 50;
        full.hasNightShift = true;
        full.nightShiftKelvin = 3800;
        full.hasChargeLimit = true;
        full.chargeLimitPct = 80;
        full.hasPogoMacKeys = true;
        full.pogoMacKeys = 1;
        full.panelHz = 120;
        full.panelAutoMode = 1;
        full.hasPanelAutoMinHz = true;
        full.panelAutoMinHz = 60;
        full.cpuFreq.valid = true;
        full.cpuFreq.max_mhz = 3302;
        full.memory.valid = true;
        full.memory.used_percent = 45;
        full.memory.total_bytes = 16ULL << 30;
        full.battery.percent = 80;
        full.battery.temp_deci_c = 320;
        full.battery.external_power = false;
        full.power.load_deci_w = 45;
        strlcpy(full.hwModel, "OPD2404", sizeof(full.hwModel));

        CaihongTelemetrySnapshot bar;
        memset(&bar, 0, sizeof(bar));
        bar.cpuTotalPct = 42;
        bar.battery.percent = 87;
        bar.battery.temp_deci_c = 345;
        bar.battery.external_power = false;
        bar.power.load_deci_w = 55;
        bar.thermal.has_cpu = true;
        bar.thermal.cpu_deci_c = 415;
        bar.thermal.has_cpu_hotspot = true;
        bar.thermal.cpu_hotspot_deci_c = 460;

        CaihongBarDisplayPrefs prefs;
        memset(&prefs, 0, sizeof(prefs));
        prefs.liveBarEnabled = true;
        prefs.showCpu = true;
        prefs.showPower = true;
        prefs.showTemp = true;
        PadMergeBarSnapshotInto(&full, &bar, prefs);

        assert(full.cpuTotalPct == 42);
        assert(full.battery.percent == 87);
        assert(full.thermal.has_cpu && full.thermal.cpu_deci_c == 415);
        assert(full.hasTorch && full.torchPct == 50);
        assert(full.hasNightShift && full.nightShiftKelvin == 3800);
        assert(full.hasChargeLimit && full.chargeLimitPct == 80);
        assert(full.hasPogoMacKeys && full.pogoMacKeys == 1);
        assert(full.panelHz == 120 && full.panelAutoMode == 1 && full.hasPanelAutoMinHz && full.panelAutoMinHz == 60);
        assert(full.cpuFreq.valid && full.cpuFreq.max_mhz == 3302);
        assert(full.memory.valid && full.memory.used_percent == 45);
        assert(strcmp(full.hwModel, "OPD2404") == 0);

        /* 2. Real CaihongStatusPopoverController in-place update, _pwrPill dynamic width, and CaihongDetailRowsView. */
        CaihongStatusPopoverController *vc = [[CaihongStatusPopoverController alloc] init];
        CaihongPanelControlState ctrl;
        memset(&ctrl, 0, sizeof(ctrl));
        ctrl.expandDetails = true;
        ctrl.bootStatusKnown = true;
        ctrl.perfProfile = 1;
        ctrl.autoSleepDelaySec = 30;
        ctrl.oskFocusMode = false;

        [vc updateWithSnapshot:&full controlState:ctrl currentVersion:@"0.6.88"
                    checkedTag:nil otaStage:nil nextBootLabel:@"macOS" hasPendingBootReq:NO];
        NSView *root = vc.view;
        assert(root != nil);
        CaihongDetailRowsView *detailBefore = findDetailView(root);
        assert(detailBefore != nil && detailBefore.rows.count > 0);
        CaihongPillButton *pwrPill = findPillByTextPrefix(root, @"整机功耗") ?: findPillByTextPrefix(root, @"Load ");
        assert(pwrPill != nil);
        CGFloat batteryPillW = pwrPill.frame.size.width;
        assert(batteryPillW >= 82.0 && batteryPillW <= 188.0);

        /* Flip pure toggle/segment states AND plug in 65W SUPERVOOC: MUST update in-place without rebuilding tree! */
        ctrl.keepAwake = true;
        ctrl.autoRotateUnlocked = true;
        ctrl.reverseMouse = true;
        ctrl.reverseTrackpad = true;
        ctrl.touchWakeEnabled = true;
        ctrl.perfProfile = 2;
        ctrl.autoSleepDelaySec = 60;
        full.torchPct = 100;
        full.nightShiftKelvin = 3000;
        full.chargeLimitPct = 90;
        full.battery.external_power = true;
        full.battery.is_charging = true;
        full.charger.protocol = PAD_CHG_PROTO_SUPERVOOC;
        full.power.supervooc_active = true;
        full.power.fast_charging = true;
        full.power.input_deci_w = 650;

        [vc updateWithSnapshot:&full controlState:ctrl currentVersion:@"0.6.88"
                    checkedTag:nil otaStage:nil nextBootLabel:@"macOS" hasPendingBootReq:NO];
        CaihongDetailRowsView *detailAfter = findDetailView(root);
        assert(detailAfter == detailBefore); /* Zero full-tree rebuild! */
        assert([pwrPill.pillText containsString:@"65"]);
        assert(pwrPill.pillStyle == CaihongPillSupervooc);
        assert(pwrPill.frame.size.width > batteryPillW + 10.0);
        assert(pwrPill.frame.size.width <= 188.0);

        /* Appearance invalidation must succeed cleanly. */
        [vc invalidateAppearance];

        /* Changing structural flag oskFocusMode (adds Keyboard Mode row) MUST rebuild layout cleanly. */
        ctrl.oskFocusMode = true;
        [vc updateWithSnapshot:&full controlState:ctrl currentVersion:@"0.6.88"
                    checkedTag:nil otaStage:nil nextBootLabel:@"macOS" hasPendingBootReq:NO];
        CaihongDetailRowsView *detailRebuilt = findDetailView(root);
        assert(detailRebuilt != nil && detailRebuilt != detailBefore);
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "companion_behavior.m"
            exe = Path(tmp) / "companion_behavior"
            src.write_text(harness, encoding="utf-8")
            subprocess.run(
                [
                    "clang", "-fobjc-arc", "-fblocks", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-deprecated-declarations", "-iquote", str(ROOT),
                    f"-I{ROOT / 'userland/pad-companion'}", f"-I{ROOT / 'package'}",
                    str(src), "-framework", "AppKit", "-framework", "Foundation", "-framework", "IOKit",
                    "-o", str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
