# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Wave 6A 手写笔双屏内屏绑定/状态导出与音频引用计数/环形缓冲边界加固测试。"""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CC = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
CXX = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")


class Wave6KernelPenAudioHardeningTests(unittest.TestCase):
    @unittest.skipUnless(CXX, "需要 C++17 编译器")
    def test_touch_and_pen_packets_follow_display_edges(self):
        # 直接编译驱动的报文处理函数，替换内核时钟和 HID 输出端。
        touch = (ROOT / "package/PadTouchHid.cpp").read_text(encoding="utf-8")
        pen = (ROOT / "package/PadPanelPen.inc").read_text(encoding="utf-8")
        touch_ctrl_fn = touch[touch.index('extern "C" int opd2404_touch_get_rotation('):
                              touch.index('extern "C" void native_touch_set_sink(')]
        functions = [
            pen[pen.index('static void padPanelPenSetRange('):
                pen.index('extern "C" void opd2404_pen_stats(')],
            touch[touch.index('static void resetScreenTrackpad('):
                  touch.index('extern "C" unsigned opd2404_digitizer_report(')],
        ]
        # 将强符号定义放在独立编译单元，避免同 TU 弱符号判空触发 GCC 12+ -Werror=address
        weak_stub_tu = r"""
#include <cerrno>
#include "package/PadTouchRotation.h"
#include "package/PadTouchTrackpadPolicy.h"

extern PadTouchRotationState touchRot;
extern volatile int touchMode;
extern volatile int touchWakeEnabled;
extern "C" int gHallClosed;
extern "C" void opd2404_screen_trackpad_request_start(void);
extern "C" int opd2404_sensors_hall_closed(void) { return gHallClosed; }
""" + touch_ctrl_fn
        harness = r"""
#include <cassert>
#include <cerrno>
#include <cstring>
#include "package/PadTouchRotation.h"
#include "package/PadTouchTrackpadPolicy.h"

PadTouchRotationState touchRot{}, panelPenRot{};
volatile int touchMode = OPD2404_TOUCH_MODE_DIRECT;
volatile int touchWakeEnabled = 1;
int activeTouchMode = OPD2404_TOUCH_MODE_DIRECT;
PadTouchTpState screenTpState = {};
unsigned screenTpFrames = 0, pointerUps = 0, touchResets = 0;
uint32_t lidTouchDrops = 0, wakeReleases = 0;
uint64_t lastPointerUp = 0, wakeDeadline = 0;
bool waitForLift = false, wakeContact = false, waitWakeLift = false;
static void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result) { *result = abstime; }
static bool sendPointer(bool, unsigned, unsigned) { return true; }
static bool handleTouchWake(unsigned, uint64_t) { return false; }
static int opd2404_touch_wake_send(bool) { return 0; }
extern "C" int gHallClosed = 0;
extern "C" int opd2404_sensors_hall_closed(void) __attribute__((weak));
extern "C" void opd2404_screen_trackpad_register_provider(void *) {}
extern "C" void opd2404_screen_trackpad_ensure_started(void) {}
extern "C" void opd2404_screen_trackpad_request_start(void) {}
extern "C" bool opd2404_screen_trackpad_mt_enabled(void) { return true; }
extern "C" bool opd2404_screen_trackpad_report(const uint8_t *, size_t) { return true; }
extern "C" int opd2404_touch_get_rotation(void) __attribute__((weak));
extern "C" int opd2404_touch_set_rotation(int);
uint32_t gKernelRotateFlag = 0u;
static uint32_t kernelTouchRotateEnabledMask() { return opd2404_touch_rot_parse_kernel_flag(gKernelRotateFlag); }
static uint32_t padPanelPenKernelRotateMask() { return opd2404_touch_rot_parse_kernel_flag(gKernelRotateFlag); }
unsigned native_touch_seq, native_touch_count, malformedFrames, stationaryFrames, accepted;
int native_touch_ids[10], native_touch_xs[10], native_touch_ys[10], native_touch_ws[10];
int pointerId, pointerX, pointerY;
uint64_t lastValidFrame, lastContact, heldReportDeadline, gPenLastContactAbs;
unsigned gPenInRange, gPenBoundInternalOnly, gPenDualScreenClamps;
bool panelPenTipDown;
void (*touchSink)(void *);
void *touchContext, *activitySource;
void (*opd2404_display_input_activity)(uint32_t);
void opd2404_panel_pen_activity(bool) __attribute__((weak));
bool (*opd2404_system_sleep_in_progress)();
bool opd2404_dp_is_ready() __attribute__((weak));
uint64_t mach_absolute_time() { return 42; }
constexpr int kMillisecondScale = 1;
void clock_interval_to_deadline(int, int, uint64_t *) {}
struct IOService {
    static IOService *getPMRootDomain() { return nullptr; }
    void requestUserActive(void *, const char *) {}
};
IOService gPointerObj;
IOService *pointerSource = &gPointerObj;
void trackPointer(unsigned n, const int *, const int *xs, const int *ys, uint64_t) {
    if (n) { pointerX = xs[0]; pointerY = ys[0]; }
}
struct Pen {
    uint8_t bytes[10];
    unsigned publishCount = 0;
    unsigned leaveCount = 0;
    void publish(const uint8_t *p) { memcpy(bytes, p, sizeof(bytes)); ++publishCount; }
    void leaveRange() { ++leaveCount; }
} device, *panelPen = &device;
""" + "\n".join(functions) + r"""
#ifdef __APPLE__
// Mach-O needs definitions for the optional board hooks in this standalone binary.
void opd2404_panel_pen_activity(bool) {}
bool opd2404_dp_is_ready() { return true; }
#endif
static void send(int x, int y, int expectedX, int expectedY, int expectedPtrX, int expectedPtrY, int tx, int ty) {
    // 编码为 NT36532 原生竖向坐标，笔压为 1，横屏倾角为 (15, -20)。
    const int rawX = 21199 - y, rawY = x;
    uint8_t packet[60] = {9, uint8_t(rawX >> 8), uint8_t(rawX),
                          uint8_t(rawY >> 8), uint8_t(rawY), 8};
    opd2404_digitizer_frame(packet);
    assert(native_touch_count == 1 && native_touch_ids[0] == 1);
    assert(native_touch_xs[0] == expectedX && native_touch_ys[0] == expectedY);
    assert(pointerX == expectedPtrX && pointerY == expectedPtrY);
    packet[0] = 1;
    packet[5] = 0; packet[6] = 1; packet[7] = 20; packet[8] = 15;
    for (int i = 0; i < 13; ++i) packet[13] -= packet[i];
    opd2404_pen_frame(packet);
    const auto *b = device.bytes;
    assert(b[1] == 3 && b[6] == 1 && b[7] == 0);
    assert((b[2] | (b[3] << 8)) == expectedX && (b[4] | (b[5] << 8)) == expectedY);
    assert(int8_t(b[8]) == tx && int8_t(b[9]) == ty);
}
static void lift() {
    uint8_t empty[60]{};
    opd2404_digitizer_frame(empty);
    empty[0] = 0xff; empty[13] = 1;
    opd2404_pen_frame(empty);
}
int main() {
    assert(opd2404_touch_get_rotation() == 0);
    assert(opd2404_touch_set_rotation(-90) == EINVAL && opd2404_touch_set_rotation(45) == EINVAL);
    // 非方形 HID 范围，按长短边分别取整。四个角可区分 90 和 270 的方向。
    constexpr int w = 29999, h = 21199, x = 12345, y = 6789;
    constexpr int sx = (y * w + h / 2) / h, sy = (x * h + w / 2) / w;

    // 1) 默认模式：直连触控与手写笔直通 0° 面板物理坐标供 SkyLight 原生旋转，诊断指针 PadTouchPointer 保留内核逆旋。
    gKernelRotateFlag = 0u;
    send(x, y, x, y, x, y, 15, -20);
    assert(opd2404_touch_set_rotation(90) == 0 && opd2404_touch_get_rotation() == 90);
    lift();
    send(x, y, x, y, sx, h - sy, 15, -20);
    lift();
    assert(opd2404_touch_set_rotation(0) == 0);

    // 1b) 按角度精准兜底模式（opd2404-kernel-touch-rotate=180）：仅 180° 启用内核逆旋，90°/270° 维持直通。
    gKernelRotateFlag = 180u;
    assert(opd2404_touch_set_rotation(90) == 0);
    lift();
    send(x, y, x, y, sx, h - sy, 15, -20);
    assert(opd2404_touch_set_rotation(180) == 0);
    lift();
    send(x, y, w - x, h - y, w - x, h - y, -15, 20);
    assert(opd2404_touch_set_rotation(270) == 0);
    lift();
    send(x, y, x, y, w - sx, sy, 15, -20);
    lift();
    assert(opd2404_touch_set_rotation(0) == 0);

    // 2) 显式全角度兜底开关模式（opd2404-kernel-touch-rotate=1）：触控/手写笔/指针统一按显示角度逆旋。
    gKernelRotateFlag = 1u;
    send(x, y, x, y, x, y, 15, -20);
    assert(opd2404_touch_set_rotation(90) == 0 && opd2404_touch_get_rotation() == 90);
    send(w, 0, w, 0, w, 0, 15, -20); // 进行中的拖拽和笔划保持原角度
    lift();
    send(w, 0, 0, 0, 0, 0, -20, -15); // USB-C 边为桌面顶部
    send(w, h, w, 0, w, 0, -20, -15);
    send(0, 0, 0, h, 0, h, -20, -15);
    send(0, h, w, h, w, h, -20, -15);
    send(x, y, sx, h - sy, sx, h - sy, -20, -15);
    lift();
    assert(opd2404_touch_set_rotation(180) == 0);
    send(x, y, w - x, h - y, w - x, h - y, -15, 20);
    lift();
    assert(opd2404_touch_set_rotation(270) == 0);
    send(0, h, 0, 0, 0, 0, 20, 15);
    send(x, y, w - sx, sy, w - sx, sy, 20, 15);
    lift();
    assert(opd2404_touch_set_rotation(0) == 0);
    send(x, y, x, y, x, y, 15, -20);

    // 3) 合盖状态下拦截手写笔输入并触发离屏抬笔（leaveRange）
    const unsigned pubBeforeLid = device.publishCount;
    const unsigned leaveBeforeLid = device.leaveCount;
    assert(panelPenTipDown && gPenInRange == 1u);
    gHallClosed = 1;
    uint8_t penPkt[14] = {1, 0, 100, 0, 100, 0, 50, 0, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < 13; ++i) penPkt[13] -= penPkt[i];
    opd2404_pen_frame(penPkt);
    assert(device.leaveCount == leaveBeforeLid + 1u);
    assert(device.publishCount == pubBeforeLid);
    assert(!panelPenTipDown && gPenInRange == 0u);
    // 持续合盖不再重复触发 leaveRange 或 publish
    opd2404_pen_frame(penPkt);
    assert(device.leaveCount == leaveBeforeLid + 1u);
    assert(device.publishCount == pubBeforeLid);
    gHallClosed = 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            main_src = Path(tmp) / "panel_reports.cpp"
            stub_src = Path(tmp) / "weak_stubs.cpp"
            exe = Path(tmp) / "panel_reports"
            main_src.write_text(harness, encoding="utf-8")
            stub_src.write_text(weak_stub_tu, encoding="utf-8")
            subprocess.run(
                [CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT),
                 str(main_src), str(stub_src), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_pen_status_sysctl_and_dual_screen_internal_binding(self):
        ks = (ROOT / "package/KernelSupport.c").read_text(encoding="utf-8")
        self.assertIn("extern unsigned opd2404_pen_status_report(", ks)
        self.assertIn(
            "SYSCTL_PROC(_hw, OID_AUTO, opd2404_pen_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,",
            ks,
        )

        pen = (ROOT / "package/PadPanelPen.inc").read_text(encoding="utf-8")
        self.assertIn('setProperty("Built-In", true);', pen)
        self.assertIn('setProperty("HIDDefaultBehavior", true);', pen)
        self.assertIn('setProperty("DisplayIntegrated", true)', pen)
        self.assertIn('setProperty("displayUUID", uuid);', pen)
        self.assertIn("opd2404_dp_is_ready", pen)
        self.assertIn("gPenBoundInternalOnly", pen)
        self.assertIn("gPenDualScreenClamps", pen)
        self.assertIn("opd2404_pen_status_report", pen)
        self.assertIn("last_contact_ms=%llu", pen)

        charger = (ROOT / "package/PadPencilCharger.cpp").read_text(encoding="utf-8")
        self.assertIn("extern \"C\" bool opd2404_pencil_dock_state(bool *attachedOut, int *socOut)", charger)

        digitizer = (ROOT / "package/PadTouchDigitizer.inc").read_text(encoding="utf-8")
        self.assertIn("extern \"C\" bool opd2404_get_builtin_display_uuid(char out[37])", digitizer)

    def test_codex_r1_17_audio_stream_refcount_and_session_isolation(self):
        svc = (ROOT / "package/PadAudioService.cpp").read_text(encoding="utf-8")
        self.assertIn("uint32_t activeStreams = 0;", svc)
        self.assertIn("const uint32_t owned = __atomic_exchange_n(&activeStreams, 0u, __ATOMIC_ACQ_REL);", svc)
        self.assertIn("if (owned & ShengAudioOutputRunning) opd2404_audio_request(ShengAudioStopOutput);", svc)

        audio = (ROOT / "package/PadAudio.cpp").read_text(encoding="utf-8")
        self.assertIn("static volatile uint32_t gAudioStreamRefs[4];", audio)
        self.assertIn("static void audioRefStart(", audio)
        self.assertIn("static void audioRefStop(", audio)
        self.assertIn("if (cur == 1u)", audio)

    def test_codex_r1_31_audio_input_ring_lower_and_upper_bounds(self):
        hal = (ROOT / "drivers/PadAudioHal/PadAudioPlugIn.c").read_text(encoding="utf-8")
        self.assertIn("const uint64_t written = __atomic_load_n(&gControl->in_written, __ATOMIC_ACQUIRE);", hal)
        self.assertIn(
            "const uint64_t oldest = (written > SHENG_AUDIO_RING_FRAMES) ? (written - SHENG_AUDIO_RING_FRAMES) : 0ULL;",
            hal,
        )
        self.assertIn("if (t < oldest || t + frames > written) diag->in_misses += 1;", hal)
        self.assertIn("if (t >= oldest && t < written)", hal)
        self.assertIn("(t >= oldest && t < written) ? gIn[t % SHENG_AUDIO_RING_FRAMES]", hal)

    def test_codex_r2_kernel_and_driver_closure(self):
        # Codex-R2-13 & R2-14: 空闲 120Hz 下限钳制 & 入笔升频/抬笔恢复闭环
        scanout = (ROOT / "package/PadDpuScanout.inc").read_text(encoding="utf-8")
        self.assertIn("if (target && target < minHz)", scanout)
        panel = (ROOT / "package/PadDpuPanel.inc").read_text(encoding="utf-8")
        self.assertIn("padPenSavedHz", panel)
        self.assertIn("if (padActivePanelHz != 120u)", panel)

        # Codex-R2-15: 物理供电接入与 Clamshell 动态重评估
        sleep_cpp = (ROOT / "package/PadSleep.cpp").read_text(encoding="utf-8")
        self.assertIn("opd2404_external_power_connected", sleep_cpp)
        self.assertIn("opd2404_clamshell_reevaluate", sleep_cpp)
        glink = (ROOT / "package/PadPmicGlink.cpp").read_text(encoding="utf-8")
        self.assertIn("extern \"C\" bool opd2404_external_power_connected(void)", glink)
        self.assertIn("opd2404_clamshell_reevaluate();", glink)

        # Codex-R2-16: 蓝牙自愈不落入 UINT64_MAX 无限等待且不覆盖关闭请求
        bt = (ROOT / "package/PadBluetooth.cpp").read_text(encoding="utf-8")
        self.assertIn("if (__atomic_compare_exchange_n(&request, &expectedZero, 1u,", bt)
        self.assertIn("deadline = 0;", bt)

        # Codex-R2-17: LPM 跨端提交追踪与显式 0 语义保留
        if CC:
            harness = r"""
#include <assert.h>
#include "userland/powerd/PowerPolicy.h"
int main(void) {
    assert(opd2404_lpm_cpu_cap_mhz_ex(true, true, 0) == 0);
    assert(opd2404_lpm_cpu_cap_mhz_ex(true, false, 0) == OPD2404_LPM_CPU_SWEETSPOT_MHZ);
    assert(opd2404_lpm_cpu_cap_mhz_ex(true, true, 1600) == 1600);
    assert(opd2404_lpm_cpu_cap_mhz_ex(false, true, 1600) == 0);
    return 0;
}
"""
            with tempfile.TemporaryDirectory() as tmp:
                exe = Path(tmp) / "lpm_ex"
                subprocess.run(
                    [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT),
                     "-x", "c", "-", "-o", str(exe)],
                    input=harness, text=True, check=True,
                )
                subprocess.run([str(exe)], check=True)
        powerd = (ROOT / "userland/powerd/pad-powerd.m").read_text(encoding="utf-8")
        self.assertIn("opd2404_perf_plan(&gPerf,", powerd)
        self.assertIn("bool allOk = !perfPlan.defer_commit && lpmFlagOk && cpuCapOk && gpuOk && perfProfileOk;", powerd)
        self.assertIn("gLpmRetryPending = !allOk;", powerd)

        # Codex-R2-18 / R2-19 / R2-20 / R2-30 / R2-31 / R2-40
        cam = (ROOT / "package/PadCamera.cpp").read_text(encoding="utf-8")
        self.assertIn("const uint32_t staleCam = gCam.streamCamIdx;", cam)
        uvc = (ROOT / "package/PadVirtualUvc.cpp").read_text(encoding="utf-8")
        self.assertIn("bool grabOk = (openCam < kOpdCamCount);", uvc)
        torch_c = (ROOT / "userland/torch/pad-torch.c").read_text(encoding="utf-8")
        self.assertIn("flock(fd, LOCK_EX)", torch_c)
        self.assertIn("if (lk < 0 || !has_owner_track)", torch_c)
        hal = (ROOT / "drivers/PadAudioHal/PadAudioPlugIn.c").read_text(encoding="utf-8")
        self.assertIn("setClock(PadAudioClkSpeaker, 0);", hal)
        self.assertIn("__atomic_store(&gLastValidClk[idx], &initial, __ATOMIC_RELEASE);", hal)
        self.assertIn("__atomic_compare_exchange(&gLastValidClk[idx]", hal)
        uart = (ROOT / "package/PadPogoUart.inc").read_text(encoding="utf-8")
        self.assertIn("capsHoldDeadline", uart)
        self.assertIn("opd2404_pogo_peek_led", uart)
        self.assertIn("backAsEsc = searchHeld = searchCombo = capsPhysDown = false;", uart)
        hid = (ROOT / "package/PadPogoHid.inc").read_text(encoding="utf-8")
        self.assertIn("if (hadEsc || !shortTap)", hid)
        self.assertIn("ok = submitWirelessMergedKeys(wirelessCover);", hid)
        self.assertIn("if (shortTap) pulseWirelessInputSourceSwitch(wirelessCover);", hid)
        sc = (ROOT / "package/PadSc8547.cpp").read_text(encoding="utf-8")
        self.assertIn("IOLock *l = __atomic_load_n(&gSc.lock, __ATOMIC_ACQUIRE);", sc)


if __name__ == "__main__":
    unittest.main()
