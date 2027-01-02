# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run PadCamera's capture thread, open/grab/close and DMA selection on the host."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = Path(os.environ.get("PAD_CAMERA_PACKAGE", ROOT / "package"))

PREAMBLE = r"""
#include "PadCamera.h"
#include "PadCameraTables.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #expr); std::_Exit(1); } } while (0)
using IOLock = std::mutex;
using wait_result_t = int;
using thread_t = void *;
constexpr int KERN_SUCCESS = 0;
struct Window {};
struct IOBufferMemoryDescriptor {};
template<class T> using OSSharedPtr = T *;
thread_local bool locked, producer;
bool lateSof, failThreadStart;
void IOLockLock(IOLock *l) { CHECK(!locked); l->lock(); locked = true; }
void IOLockUnlock(IOLock *l) { CHECK(locked); locked = false; l->unlock(); }
"""

STUBS = r"""
IOLock lock;
uint8_t dma[2][10*1024*1024], dst[kOpdCamOutYuy2Bytes];
uint32_t seq, rdi, bd, bus, imageAddr, armed;
std::thread worker;
std::atomic<unsigned> polls;
std::atomic<bool> step;
std::atomic<bool> powered;
std::function<void()> onSleep, onConvert;
void IOLockWakeup(IOLock *, void *, bool) {}
bool setupCamSmmu() { return true; }
bool allocDmaBuffer() { return true; }
bool ensureSubsysReady() { return true; }
bool powerSensors(bool on, bool) { powered = on; return true; }
void csiphyStart4LaneDphy(const Window &, uint8_t) {}
void csiphyStop(const Window &) {}
void IODelay(int) {}
void afProbeAndInitLocked() {}
void rearCdafStep(uint32_t *) {}
void applySmartSensAe(bool, unsigned, uint8_t, uint32_t, uint32_t) {}
int cciWriteTable(unsigned, uint8_t, const CamRegWrite *, size_t) { return 0; }
void thread_deallocate(thread_t) {}
thread_t current_thread() { return nullptr; }
void thread_terminate(thread_t) {}
bool stopping() { return __atomic_load_n(&gCam.streamStopReq, __ATOMIC_ACQUIRE); }
int kernel_thread_start(void (*fn)(void *, int), void *, thread_t *) {
    if (failThreadStart) return -1;
    if (worker.joinable()) worker.join();
    polls = 0;
    step = false;
    worker = std::thread([fn] { producer = true; fn(nullptr, 0); });
    return KERN_SUCCESS;
}
void IOSleep(unsigned) {
    if (producer) {
        CHECK(!locked);
        ++polls;
        while (!step.exchange(false) && !stopping()) std::this_thread::yield();
    } else if (onSleep && !stopping()) {
        CHECK(!locked);
        auto callback = onSleep;
        onSleep = nullptr;
        callback();
    } else if (stopping()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
uint32_t rd(const Window &, uint32_t off) {
    if (off == 0x007c) return 1;
    if (off == 0xec) return rdi;
    if (off == 0x8c) return bd;
    if (off == 0x1228) return bus;
    return 0;
}
void wr(const Window &, uint32_t off, uint32_t v) {
    if (off == 0xf4) rdi &= ~v;
    if (off == 0x94) bd &= ~v;
    if (off == 0x1220) bus &= ~v;
    if (off == 0x1404) imageAddr = v;
    if (off == 0x18 && v == 0x100010) {
        if (lateSof) { rdi |= 0x10; lateSof = false; }
        armed = imageAddr == gCam.dmaPa[0] >> 8 ? 0 : 1;
        CHECK(imageAddr == gCam.dmaPa[armed] >> 8);
    }
}
void cacheInvalidate(void *, size_t) { CHECK(powered); }
void debayerRaw10ToYuy2(const uint8_t *p, uint32_t w, uint32_t h, uint32_t stride,
                       bool mirror, uint8_t *d) {
    CHECK(!locked && powered && w == (mirror ? 3264u : 1920u));
    d[0] = p[0];
    if (onConvert) {
        auto callback = onConvert;
        onConvert = nullptr;
        callback();
    }
    CHECK(powered);
    d[1] = p[h * stride - 1];
}
"""

SLEEP_STUBS = r"""
bool IOLockTryLock(IOLock *l) {
    CHECK(!locked);
    if (!l->try_lock()) return false;
    locked = true;
    return true;
}
uint32_t gStarted = 2;
constexpr uint32_t kSharedUsbLdo = 1u << 4;
bool parkCameraLocked() { return !gCam.clocksTouched; }
"""

SCENARIOS = r"""
void start(unsigned cam = 0) {
    CHECK(!opd2404_camera_stream_open(cam));
    while (!polls.load()) std::this_thread::yield();
}
void event(unsigned r, unsigned b, unsigned v) {
    unsigned before = polls.load();
    rdi = r; bd = b; bus = v;
    step = true;
    while (polls.load() == before) std::this_thread::yield();
}
void frame(uint8_t tag) {
    event(0x10, 0, 0);
    uint8_t *target = dma[armed];
    target[0] = target[gCam.streamFrameBytes - 1] = tag;
    event(8, 1, 2);
}
int grab(unsigned cam = 0) { return opd2404_camera_stream_grab_yuy2(cam, dst, &seq); }
int main(int argc, char **argv) {
    CHECK(argc == 2);
    gCam.lock = &lock;
    gCam.frontPresent = gCam.rearPresent = true;
    for (int i = 0; i < 2; ++i) {
        gCam.dmaVa[i] = dma[i];
        gCam.dmaPa[i] = (i + 1) * 0x1000000;
    }
    start();
    const char *scenario = argv[1];
    if (!strcmp(scenario, "normal")) {
        CHECK(!grab() && !seq && dst[0] == 24 && dst[1] == 128);
        for (unsigned n = 1; n <= 100; ++n) {
            frame(n);
            CHECK(!grab() && seq == n && dst[0] == n && dst[1] == n);
        }
        start(1);
        seq = 0;
        onSleep = [] { frame(7); };
        CHECK(!grab(1) && seq == 1 && dst[0] == 7 && dst[1] == 7);
    } else if (!strcmp(scenario, "launch_failure")) {
        opd2404_camera_stream_close(0);
        failThreadStart = true;
        CHECK(opd2404_camera_stream_open(1) == EAGAIN && !powered && !gCam.streamActive);
        failThreadStart = false;
        start(1);
        frame(8);
        CHECK(!grab(1) && seq == 1 && dst[0] == 8);
    } else if (!strcmp(scenario, "sleep_gate")) {
        CHECK(!opd2404_camera_system_sleep(true));
        CHECK(opd2404_camera_system_sleep(false));
        opd2404_camera_stream_close(0);
        CHECK(opd2404_camera_system_sleep(true) && opd2404_camera_system_sleep(true));
        CHECK(opd2404_camera_stream_open(1) == EBUSY && !powered);
        CHECK(opd2404_camera_system_sleep(false) && opd2404_camera_system_sleep(false));
        for (int i = 0; i < 32; ++i) {
            std::atomic<bool> go{false};
            bool prepared = false;
            std::thread pm([&] {
                while (!go.load()) std::this_thread::yield();
                prepared = opd2404_camera_system_sleep(true);
            });
            go = true;
            int rc = opd2404_camera_stream_open(0);
            pm.join();
            CHECK(prepared ? (rc == EBUSY && !powered) : (!rc && powered));
            CHECK(opd2404_camera_system_sleep(false));
            opd2404_camera_stream_close(0);
        }
        start(1);
        frame(7);
        CHECK(!grab(1) && seq == 1 && dst[0] == 7);
    } else if (!strcmp(scenario, "split")) {
        event(0x10, 0, 0);
        dma[armed][0] = 1;
        event(8, 0, 0);
        CHECK(!gCam.streamSeq && armed == 0);
        event(0, 1, 0);
        CHECK(!gCam.streamSeq && armed == 0);
        dma[armed][gCam.streamFrameBytes - 1] = 1;
        event(0, 0, 2);
        event(0, 1, 0);
        CHECK(!grab() && seq == 1 && dst[0] == 1 && dst[1] == 1 && armed == 1);
    } else if (!strcmp(scenario, "csid")) {
        // No VFE IRQ. Neither EOF nor an isolated buffer-done is sufficient.
        event(0x10, 0, 0);
        event(8, 0, 0);
        event(0, 0, 0);
        event(0x10, 0, 0);
        event(0, 1, 0);
        event(0, 0, 0);
        CHECK(!gCam.streamSeq && armed == 0);
        for (unsigned n = 1; n <= 10; ++n) {
            event(0x10, 0, 0);
            dma[armed][0] = dma[armed][gCam.streamFrameBytes - 1] = n;
            event(8, 1, 0);
            event(0, 0, 0);
            if (n == 1) {
                CHECK(!gCam.streamSeq && armed == 0);
                continue;
            }
            CHECK(!grab() && seq == n - 1 && dst[0] == n && dst[1] == n);
            event(0, 1, 0);
            CHECK(gCam.streamSeq == seq);
        }
        event(0x10, 0, 0);
        event(0, 0, 2); // delayed VFE for prior CSID frame, ahead of current EOF
        CHECK(gCam.streamSeq == seq);
        dma[armed][0] = dma[armed][gCam.streamFrameBytes - 1] = 11;
        event(8, 1, 2);
        event(0, 0, 0);
        CHECK(!grab() && seq == 10 && dst[0] == 11 && dst[1] == 11);
    } else if (!strcmp(scenario, "coalesced")) {
        frame(1);
        event(0x10, 0, 2);
        CHECK(armed == 1 && gCam.streamSeq == 1 && gCam.streamFramesDrop == 1);
        CHECK(!grab() && seq == 1 && dst[0] == 1 && dst[1] == 1);
        frame(3);
        CHECK(!grab() && seq == 2 && dst[0] == 3 && dst[1] == 3);
    } else if (!strcmp(scenario, "late_sof")) {
        frame(1);
        // SOF racing the WM0 latch makes both the old and new targets suspect.
        lateSof = true;
        frame(2);
        CHECK(grab() == EAGAIN && !seq);
        frame(3);
        CHECK(grab() == EAGAIN && !seq);
        frame(4);
        CHECK(!grab() && seq == 2 && dst[0] == 4 && dst[1] == 4);
    } else if (!strcmp(scenario, "drain_timeout")) {
        frame(1);
        onConvert = [] {
            // A stalled converter outlives the bounded close. No DMA reuse yet.
            opd2404_camera_stream_close(0);
            CHECK(gCam.streamFaulted && powered && gCam.err == -ETIMEDOUT);
            CHECK(!opd2404_camera_system_sleep(true));
            CHECK(opd2404_camera_stream_open(1) == EBUSY);
        };
        CHECK(grab() == ENODEV && !seq);
        start(1);
        frame(6);
        CHECK(!grab(1) && seq == 1 && dst[0] == 6 && dst[1] == 6);
    } else if (!strcmp(scenario, "slow")) {
        frame(1);
        onConvert = [] { frame(2); frame(3); };
        int rc = grab();
        fprintf(stderr, "slow rc=%d seq=%u tags=%u/%u drops=%u\n",
                rc, seq, dst[0], dst[1], gCam.streamFramesDrop);
        CHECK(!rc && seq == 1 && dst[0] == 1 && dst[1] == 1);
        CHECK(gCam.streamFramesDrop == 2 && gCam.streamSeq == 1 && armed == 1);
        frame(4);
        CHECK(!grab() && seq == 2 && dst[0] == 4 && dst[1] == 4);
    } else if (!strcmp(scenario, "second_reader")) {
        frame(1);
        onConvert = [] {
            uint32_t other = 0;
            CHECK(opd2404_camera_stream_grab_yuy2(0, dst, &other) == EBUSY && !other);
            for (unsigned i = 0; i < 100; ++i) frame(2);
        };
        CHECK(!grab() && seq == 1 && dst[0] == 1 && dst[1] == 1);
        CHECK(gCam.streamFramesDrop == 100);
    } else if (!strcmp(scenario, "timeout")) {
        frame(1);
        CHECK(!grab() && seq == 1);
        CHECK(grab() == EAGAIN && seq == 1);
    } else if (!strcmp(scenario, "during_conversion")) {
        frame(1);
        std::thread closer;
        onConvert = [&] {
            closer = std::thread([] { opd2404_camera_stream_close(0); });
            while (!stopping()) std::this_thread::yield();
            CHECK(!opd2404_camera_system_sleep(true));
            CHECK(opd2404_camera_stream_open(1) == EBUSY);
        };
        int rc = grab();
        closer.join();
        CHECK(rc == ENODEV && !seq && !powered);
        start();
        frame(6);
        CHECK(!grab() && seq == 1 && dst[0] == 6 && dst[1] == 6);
    } else {
        frame(1);
        CHECK(!grab() && seq == 1);
        onSleep = [scenario] {
            opd2404_camera_stream_close(0);
            if (strcmp(scenario, "close")) {
                start(!strcmp(scenario, "switch") ? 1 : 0);
                frame(8);
                frame(9);
            }
        };
        int rc = grab();
        fprintf(stderr, "%s rc=%d seq=%u tags=%u/%u\n", scenario, rc, seq, dst[0], dst[1]);
        CHECK(rc == ENODEV && seq == 1 && dst[0] == 1 && dst[1] == 1);
    }
    opd2404_camera_stream_close(kOpdCamCount);
    worker.join();
    CHECK(!powered);
}
"""


class CameraFrameOwnership(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        src = (PACKAGE / "PadCamera.cpp").read_text()

        def section(begin, end):
            start = src.index(begin)
            return src[start:src.index(end, start)]

        code = (PREAMBLE + section("struct CaptureStats {", "static uint32_t gStarted;")
                + STUBS + SLEEP_STUBS + section("static void streamCaptureLoop(", "static bool bringUpSubsysForProbe(")
                + section('extern "C" bool opd2404_camera_system_sleep(', 'extern "C" int opd2404_camera_capture_test(')
                + SCENARIOS)
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "camera"
        flags = ["-std=c++17", "-pthread", "-Wall", "-Wextra", "-Werror", "-O1", "-g"]
        if sys.platform == "darwin":
            flags += ["-isysroot", subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()]
        if os.environ.get("PAD_CAMERA_SANITIZE"):
            flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        subprocess.run([os.environ.get("CXX", "c++"), *flags, "-I", PACKAGE, "-x", "c++", "-",
                        "-o", cls.exe], input=code, text=True, check=True)

    def run_case(self, scenario):
        subprocess.run([self.exe, scenario], check=True, timeout=10)

    def test_continuous_frames_and_warmup(self):
        self.run_case("normal")

    def test_capture_thread_launch_failure_recovery(self):
        self.run_case("launch_failure")

    def test_sleep_fence_and_open_race(self):
        self.run_case("sleep_gate")

    def test_split_completion(self):
        self.run_case("split")

    def test_csid_buffer_done_without_bus_interrupts(self):
        self.run_case("csid")

    def test_coalesced_sof_and_done(self):
        self.run_case("coalesced")

    def test_sof_during_address_latch(self):
        self.run_case("late_sof")

    def test_close_timeout_quarantines_dma_until_release(self):
        self.run_case("drain_timeout")

    def test_two_completions_during_slow_read(self):
        self.run_case("slow")

    def test_second_reader_and_backpressure(self):
        self.run_case("second_reader")

    def test_stale_timeout(self):
        self.run_case("timeout")

    def test_close_during_conversion(self):
        self.run_case("during_conversion")

    def test_close_during_wait(self):
        self.run_case("close")

    def test_switch_during_wait(self):
        self.run_case("switch")

    def test_same_camera_reopen_during_wait(self):
        self.run_case("reopen")


if __name__ == "__main__":
    unittest.main()
