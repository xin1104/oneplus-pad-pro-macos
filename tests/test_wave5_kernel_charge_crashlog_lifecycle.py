# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Wave 5A 跨端刷新率契约、双 SC8547A 充电策略、崩溃黑匣子底座与生命周期加固单测。"""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CC = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
CXX = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")


class Wave5KernelChargeCrashlogLifecycleTests(unittest.TestCase):
    def test_cross_end_panel_auto_min_hz_accepts_30_60_120(self):
        ks = (ROOT / "package/KernelSupport.c").read_text(encoding="utf-8")
        blk = ks[ks.index("pad_panel_auto_min_hz SYSCTL_HANDLER_ARGS"):ks.index("SYSCTL_PROC(_hw, OID_AUTO, opd2404_panel_auto_min_hz")]
        self.assertIn("val != 30 && val != 60 && val != 120", blk)
        self.assertIn("proc_suser(current_proc()) != 0", blk)
        self.assertIn("opd2404_idle_30hz", blk)

        panel = (ROOT / "package/PadDpuPanel.inc").read_text(encoding="utf-8")
        self.assertIn("if (minCfg >= 120) return 120u;", panel)

    @unittest.skipUnless(CC and CXX, "C/C++ compiler required")
    def test_charge_policy_c11_and_cpp17_harness(self):
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "package/PadChargePolicy.h"

int main(void) {
    assert(opd2404_charge_limit_valid(60));
    assert(opd2404_charge_limit_valid(80));
    assert(opd2404_charge_limit_valid(100));
    assert(!opd2404_charge_limit_valid(59));
    assert(!opd2404_charge_limit_valid(101));

    /* 1. 80% 电池养护模式带 3% 滞回区间防反复启停 */
    PadChargeLimitState st = { false, 100 };
    assert(opd2404_charge_limit_eval(&st, 79, 80) == true);
    assert(!st.suspended_by_limit);
    assert(opd2404_charge_limit_eval(&st, 80, 80) == false);
    assert(st.suspended_by_limit);
    /* 掉到 78% 仍在滞回带内，继续暂停 */
    assert(opd2404_charge_limit_eval(&st, 78, 80) == false);
    assert(st.suspended_by_limit);
    /* 掉到 77%（80 - 3）恢复充电 */
    assert(opd2404_charge_limit_eval(&st, 77, 80) == true);
    assert(!st.suspended_by_limit);
    /* 切回 100% 立即解除限制 */
    assert(opd2404_charge_limit_eval(&st, 95, 80) == false);
    assert(opd2404_charge_limit_eval(&st, 95, 100) == true);
    assert(!st.suspended_by_limit);

    /* 2. 电芯温控安全阶梯曲线 */
    PadChargePolicyDecision d;
    d = opd2404_charge_policy_evaluate(&st, 50, 100, -10, PAD_CHARGE_PROTO_PD9V, 9000u, true);
    assert(!d.allow_charging && d.thermal_tier == PAD_CHG_THERMAL_COLD_STOP && d.max_current_ma == 0u);

    d = opd2404_charge_policy_evaluate(&st, 50, 100, 100, PAD_CHARGE_PROTO_PD9V, 9000u, true);
    assert(d.allow_charging && !d.allow_charge_pump && d.thermal_tier == PAD_CHG_THERMAL_COOL && d.max_current_ma == 1500u);

    d = opd2404_charge_policy_evaluate(&st, 50, 100, 300, PAD_CHARGE_PROTO_SVOOC_CP, 11000u, true);
    assert(d.allow_charging && d.allow_charge_pump && d.thermal_tier == PAD_CHG_THERMAL_NORMAL && d.max_current_ma == 6000u);
    assert(d.max_power_mw == 66000u);

    d = opd2404_charge_policy_evaluate(&st, 50, 100, 430, PAD_CHARGE_PROTO_PD9V, 9000u, true);
    assert(d.allow_charging && d.allow_charge_pump && d.thermal_tier == PAD_CHG_THERMAL_WARM && d.max_current_ma == 4500u);

    d = opd2404_charge_policy_evaluate(&st, 50, 100, 460, PAD_CHARGE_PROTO_PD9V, 9000u, true);
    assert(d.allow_charging && d.allow_charge_pump && d.thermal_tier == PAD_CHG_THERMAL_WARM && d.max_current_ma == 3000u);

    d = opd2404_charge_policy_evaluate(&st, 50, 100, 495, PAD_CHARGE_PROTO_PD9V, 9000u, true);
    assert(d.allow_charging && !d.allow_charge_pump && d.thermal_tier == PAD_CHG_THERMAL_HOT && d.max_current_ma == 1500u);

    d = opd2404_charge_policy_evaluate(&st, 50, 100, 520, PAD_CHARGE_PROTO_PD9V, 9000u, true);
    assert(!d.allow_charging && !d.allow_charge_pump && d.thermal_tier == PAD_CHG_THERMAL_CRITICAL_STOP && d.max_current_ma == 0u);

    assert(strcmp(opd2404_charge_protocol_name(PAD_CHARGE_PROTO_SVOOC_CP), "svooc-cp") == 0);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            for comp, std, lang in ((CC, "-std=c11", "c"), (CXX, "-std=c++17", "c++")):
                exe = Path(tmp) / f"charge_policy_{lang}"
                subprocess.run(
                    [comp, std, "-Wall", "-Wextra", "-Werror", "-I", str(ROOT),
                     "-x", lang, "-", "-o", str(exe)],
                    input=harness, text=True, check=True,
                )
                subprocess.run([str(exe)], check=True)

        ks = (ROOT / "package/KernelSupport.c").read_text(encoding="utf-8")
        self.assertIn("SYSCTL_PROC(_hw, OID_AUTO, opd2404_charge_limit_pct,", ks)
        self.assertIn("SYSCTL_PROC(_hw, OID_AUTO, opd2404_charge_policy_status,", ks)
        sc = (ROOT / "package/PadSc8547.cpp").read_text(encoding="utf-8")
        self.assertIn('#include "PadChargePolicy.h"', sc)
        self.assertIn("extern \"C\" bool opd2404_sc8547_eval_policy", sc)
        self.assertIn("opd2404_sc8547_policy_report", sc)

        # Gemini-R2-03: 验证 PadPmicGlink.cpp 周期轮询主循环真实调用 opd2404_sc8547_eval_policy 并在限流/停充时执行 PMIC 停充
        glink = (ROOT / "package/PadPmicGlink.cpp").read_text(encoding="utf-8")
        self.assertIn("opd2404_sc8547_eval_policy(socPct, tempDeciC, evalProto, vbusMv, ibusMa)", glink)
        self.assertIn("if (!limitPolicyAllow)", glink)
        self.assertIn("enqueueSetCmd(s, kBatterySet, kBattPropChgEnable, 0u);", glink)

    def test_crash_blackbox_readonly_sysctl_and_bounds(self):
        ks = (ROOT / "package/KernelSupport.c").read_text(encoding="utf-8")
        self.assertIn("OPD2404_BLACKBOX_MAGIC", ks)
        self.assertIn("OPD2404_BLACKBOX_MAX_LOG_BYTES", ks)
        self.assertIn("opd2404_blackbox_record_summary", ks)
        self.assertIn("pad_blackbox_checksum", ks)
        self.assertIn("SYSCTL_PROC(_hw, OID_AUTO, opd2404_crashlog_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,", ks)
        self.assertIn("state=corrupt_len", ks)
        self.assertIn("state=corrupt_crc", ks)
        # Gemini-R2-04: 验证启动期保留内存回读与 pad_halt_restart 关机/重启/崩溃写入调用链
        self.assertIn("pad_blackbox_init_reserved();", ks)
        self.assertIn('PE_parse_boot_argn("opd2404-blackbox-pa"', ks)
        self.assertIn("g_opd2404_blackbox_persist", ks)
        self.assertIn('opd2404_blackbox_record_summary(type, 0u, uptime_s, "platform_halt", 13u);', ks)
        self.assertIn("opd2404_blackbox_record_summary(type, is_panic, uptime_s, tag, strlen(tag));", ks)

    def test_codex_r1_camera_uvc_and_torch_lifecycle_hardening(self):
        cam = (ROOT / "package/PadCamera.cpp").read_text(encoding="utf-8")
        # Codex-R1-34
        self.assertIn("if (!gCam.lock || !gCam.snapLock)", cam)
        self.assertIn("gCam.err = -ENOMEM;", cam)
        # Codex-R1-35
        self.assertIn("streamFaulted", cam)
        self.assertIn("streamGen", cam)
        self.assertIn("gCam.err = -ETIMEDOUT;", cam)
        # Codex-R1-36
        self.assertIn("const int32_t diagRc = runCaptureTest(uint32_t(sensorSel));", cam)
        self.assertIn("return diagRc == 0 ? 0 : EIO;", cam)

        # Codex-R1-37
        uvc = (ROOT / "package/PadVirtualUvc.cpp").read_text(encoding="utf-8")
        self.assertIn("const int grabRc = opd2404_camera_stream_grab_yuy2(openCam, yuy2Buf, &lastSeq);", uvc)
        self.assertIn("const IOByteCount wroteHdr = buf->writeBytes(0, hdr, 12u);", uvc)
        self.assertIn("if (wroteHdr == 12u && wroteBody == payload)", uvc)
        self.assertIn("uvc_req_set_status(qr.req, xferStatus);", uvc)

        # Codex-R1-44
        torch_c = (ROOT / "userland/torch/pad-torch.c").read_text(encoding="utf-8")
        self.assertIn("opd2404_torch_timer_owns_session(my_token, cur_token)", torch_c)
        self.assertIn("write_owner_token(", torch_c)

        if CC:
            torch_harness = r"""
#include <assert.h>
#include "userland/torch/TorchArgs.h"
int main(void) {
    assert(opd2404_torch_timer_owns_session(100ULL, 100ULL));
    assert(!opd2404_torch_timer_owns_session(100ULL, 101ULL));
    assert(!opd2404_torch_timer_owns_session(0ULL, 0ULL));
    return 0;
}
"""
            with tempfile.TemporaryDirectory() as tmp:
                exe = Path(tmp) / "torch_owner"
                subprocess.run(
                    [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT),
                     "-x", "c", "-", "-o", str(exe)],
                    input=torch_harness, text=True, check=True,
                )
                subprocess.run([str(exe)], check=True)

    def test_kernel_support_sysctl_no_large_stack_buffers(self):
        import re
        ks = (ROOT / "package/KernelSupport.c").read_text(encoding="utf-8")
        # No sysctl handler or function in KernelSupport.c may allocate >= 1024 B char buffers on the 16 KiB arm64 kernel stack.
        large_stack = re.findall(r"^\s+char\s+\w+\s*\[\s*(\d+)\s*\]\s*;", ks, re.M)
        offenders = [int(n) for n in large_stack if int(n) >= 1024]
        self.assertEqual(offenders, [], f"Found large stack buffers in KernelSupport.c: {offenders}")
        self.assertIn("pad_sysctl_heap_report(", ks)
        self.assertIn("pad_sysctl_heap_report_enodev(", ks)
        # Verify pad_sleep_trace_status & pad_wifi_status allocate via kalloc_data / kfree_data.
        trace_fn = ks[ks.index("pad_sleep_trace_status SYSCTL_HANDLER_ARGS"):ks.index("SYSCTL_PROC(_hw, OID_AUTO, opd2404_sleep_trace,")]
        self.assertIn("kalloc_data(capacity, Z_WAITOK | Z_ZERO)", trace_fn)
        self.assertIn("kfree_data(text, capacity)", trace_fn)
        if CC:
            start = ks.index("static int\npad_sysctl_heap_report(")
            end = ks.index("\nstatic int\npad_cover_wireless", start)
            helpers = ks[start:end]
            harness = r"""
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define Z_WAITOK 0
#define Z_ZERO 1
static size_t test_strlcpy(char *dst, const char *src, size_t cap) {
    const size_t len = strlen(src);
    if (cap) {
        const size_t copy = len < cap - 1 ? len : cap - 1;
        memcpy(dst, src, copy);
        dst[copy] = '\0';
    }
    return len;
}
#undef strlcpy
#define strlcpy test_strlcpy
struct sysctl_req { char out[64]; size_t out_len; };
static int g_allocs = 0, g_frees = 0, g_fail_alloc = 0;
static void *kalloc_data(size_t n, int flags) {
    if (g_fail_alloc) return NULL;
    g_allocs++;
    return (flags & Z_ZERO) ? calloc(1, n) : malloc(n);
}
static void kfree_data(void *p, size_t n) { (void)n; g_frees++; free(p); }
static int SYSCTL_OUT(struct sysctl_req *r, const void *p, size_t n) {
    assert(n <= sizeof(r->out));
    memcpy(r->out, p, n);
    r->out_len = n;
    return 0;
}
""" + helpers + r"""
static unsigned fn_ok(char *b, size_t cap) { return (unsigned)strlcpy(b, "hello\n", cap); }
static size_t fn_size_ok(char *b, size_t cap) { return strlcpy(b, "cam\n", cap); }
static unsigned fn_empty(char *b, size_t cap) { (void)b; (void)cap; return 0u; }
static unsigned fn_over(char *b, size_t cap) { memset(b, 'x', cap); return (unsigned)cap + 10u; }
int main(void) {
    struct sysctl_req r = {0};
    assert(pad_sysctl_heap_report(&r, 32, fn_ok, "pending\n") == 0);
    assert(strcmp(r.out, "hello\n") == 0);
    assert(pad_sysctl_heap_report_size(&r, 32, fn_size_ok, "pending\n") == 0);
    assert(strcmp(r.out, "cam\n") == 0);
    assert(pad_sysctl_heap_report(&r, 32, fn_empty, "pending\n") == 0);
    assert(strcmp(r.out, "pending\n") == 0);
    assert(pad_sysctl_heap_report(&r, 32, NULL, "pending\n") == 0);
    assert(strcmp(r.out, "pending\n") == 0);
    assert(pad_sysctl_heap_report_enodev(&r, 32, NULL) == ENODEV);
    assert(pad_sysctl_heap_report_enodev(&r, 16, fn_over) == 0);
    assert(r.out_len == 16 && r.out[15] == '\0');
    g_fail_alloc = 1;
    assert(pad_sysctl_heap_report(&r, 32, fn_ok, "pending\n") == ENOMEM);
    assert(g_allocs == g_frees);
    return 0;
}
"""
            with tempfile.TemporaryDirectory() as tmp:
                exe = Path(tmp) / "ks_heap"
                subprocess.run(
                    [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", str(exe)],
                    input=harness, text=True, check=True,
                )
                subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
