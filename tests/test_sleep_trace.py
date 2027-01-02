# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host and sanitizer tests for PadSleepTrace persistent format and M1 stage caps."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HOST = r"""
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include "PadSleepTrace.h"
#include "PadS2Idle.h"

using namespace pad_sleep_trace;
using namespace pad_m1;

struct TracedHost {
    Round r{};
    std::thread threads[8];
    unsigned leader = 0;
    unsigned launches = 0, quiesces = 0, actives = 0, holds = 0, thaws = 0, idles = 0;
    std::atomic<unsigned> freezes{0};
    std::atomic<unsigned> irq{0};
    Page page{};
    std::vector<uint16_t> steps;
    unsigned flushCount = 0;

    TracedHost(uint32_t cap) {
        initPage(page, 0x1122334455667788ULL, cap);
    }
    uint64_t now() {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void poll(bool) { std::this_thread::yield(); }
    bool launch(unsigned cpu, unsigned gen) {
        ++launches;
        threads[cpu] = std::thread([this, cpu, gen] { r.secondary(*this, cpu, gen); });
        return true;
    }
    bool freeze(unsigned cpu) {
        ++freezes;
        irq.fetch_or(1u << cpu);
        return true;
    }
    void restore(unsigned cpu) {
        assert(irq.fetch_and(~(1u << cpu)) & (1u << cpu));
    }
    bool online() { return true; }
    bool pending() { return false; }
    bool quiesce() { ++quiesces; return true; }
    bool activate() { ++actives; return true; }
    bool hold() { ++holds; return true; }
    bool thaw() { ++thaws; return true; }
    void idle(unsigned cpu, uint64_t) {
        if (cpu == leader) ++idles;
        std::this_thread::yield();
    }
    void signal() {}
    void trace(uint16_t step, uint32_t a0, uint32_t a1, uint32_t a2, bool flushNow) {
        appendEvent(page, 100u + static_cast<uint32_t>(steps.size()), step, 0, a0, a1, a2);
        steps.push_back(step);
        if (flushNow) {
            sealForWrite(page);
            ++flushCount;
            assert(validPage(page));
        }
    }
    unsigned run(unsigned cap, unsigned ms = 2) {
        unsigned rc = r.run(*this, leader, ms, cap);
        for (auto &t : threads) if (t.joinable()) t.join();
        assert(irq.load() == 0);
        assert(quiesces == actives);
        assert(holds == thaws);
        return rc;
    }
};

static void testTraceFormat() {
    Page p{};
    assert(!validPage(p));
    initPage(p, 0xabcdef0123456789ULL, 3u);
    assert(validPage(p));

    // Append more than kMaxEntries to test ring wraparound.
    for (unsigned i = 0; i < kMaxEntries + 25u; ++i) {
        appendEvent(p, 1000u + i, (i == 0) ? kWillSleepEnter : kPrepCamEnter, static_cast<uint16_t>(i % 8), i, i + 1, i + 2);
    }
    appendEvent(p, 5000u, kHasPoweredOnDone, 0u, 1u, 0u, 0u);
    sealForWrite(p);
    assert(validPage(p));
    assert(p.writeSeq == 1u);
    assert(p.totalEvents == kMaxEntries + 26u);
    assert((p.flags & kFlagFinished) != 0u);
    assert((p.flags & kFlagInProgress) == 0u);

    std::string out;
    formatPage(p, 0xabcdef0123456789ULL, 5u, [&](const char *s) { out += s; });
    assert(out.find("valid=1 same_boot=1") != std::string::npos);
    assert(out.find("has_powered_on_done") != std::string::npos);

    std::string otherBoot;
    formatPage(p, 0x9999999999999999ULL, 5u, [&](const char *s) { otherBoot += s; });
    assert(otherBoot.find("valid=1 same_boot=0") != std::string::npos);

    // Flip one bit and confirm CRC rejects corruption.
    p.entries[0].arg0 ^= 1u;
    assert(!validPage(p));
    std::string bad;
    formatPage(p, 0u, 5u, [&](const char *s) { bad += s; });
    assert(bad == "sleep_trace: none\n");
}

static void testStageCaps() {
    {
        TracedHost h(1);
        assert(h.run(1) == Timer);
        assert(h.launches == 0 && h.freezes == 0 && h.quiesces == 0 && h.holds == 0 && h.idles == 0);
        assert(h.flushCount == 3);
        assert(h.page.lastStep == kM1Released);
    }
    {
        TracedHost h(2);
        assert(h.run(2) == Timer);
        assert(h.launches == 7 && h.freezes == 0 && h.quiesces == 0 && h.holds == 0 && h.idles == 0);
        assert(h.r.parked == 255 && h.r.frozen == 0 && h.r.returned == 255);
    }
    {
        TracedHost h(3);
        assert(h.run(3) == Timer);
        assert(h.launches == 7 && h.freezes == 8 && h.quiesces == 0 && h.holds == 0 && h.idles == 0);
        assert(h.r.parked == 255 && h.r.frozen == 255 && h.r.returned == 255);
    }
    {
        TracedHost h(4);
        assert(h.run(4) == Timer);
        assert(h.launches == 7 && h.freezes == 8 && h.quiesces == 1 && h.actives == 1 && h.holds == 0 && h.idles == 0);
    }
    {
        TracedHost h(5);
        assert(h.run(5) == Timer);
        assert(h.launches == 7 && h.freezes == 8 && h.quiesces == 1 && h.actives == 1 && h.holds == 1 && h.thaws == 1 && h.idles == 0);
    }
    {
        TracedHost h(0);
        assert(h.run(0) == Timer);
        assert(h.launches == 7 && h.freezes == 8 && h.quiesces == 1 && h.actives == 1 && h.holds == 1 && h.thaws == 1 && h.idles >= 1);
    }
}

int main() {
    testTraceFormat();
    testStageCaps();
    return 0;
}
"""


class SleepTraceTests(unittest.TestCase):
    def test_trace_and_stage_caps(self):
        flags = ["-std=c++17", "-pthread", "-Wall", "-Wextra", "-Werror", "-O2", "-I", str(ROOT / "package")]
        if os.environ.get("PAD_PM_SANITIZE"):
            flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        if sys.platform == "darwin":
            flags += ["-isysroot", subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()]
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "sleep_trace_test"
            subprocess.run([os.getenv("CXX", "c++"), *flags, "-x", "c++", "-", "-o", exe],
                           input=HOST, text=True, check=True)
            subprocess.run([exe], check=True, timeout=15)

    def test_wifi_msi_suspend_restores_polling(self):
        wifi = (ROOT / "package/PadWifiRuntime.cpp").read_text()
        start = wifi.index("bool msiSuspendAndMask()")
        end = wifi.index("void maybeActivateMsiMode()", start)
        self.assertIn("nw_wifi_irq_mode(0);", wifi[start:end])


if __name__ == "__main__":
    unittest.main()
