# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the production PM / DP waiter and worker with real host threads."""
import unittest
from tools.pad_sim import native


class AudioQuiet(unittest.TestCase):
    def test_cancel_and_resubmit_during_stop(self):
        src = (native.PKG / "PadAudio.cpp").read_text()
        dp = (native.PKG / "PadDp.cpp").read_text()
        code = PRELUDE + native.section(src, "    bool controlPending =", "    struct { uint32_t length;")
        code += STUBS + native.section(src, "bool requestQuiet(", "void serviceDpOutput(")
        code += native.section(src, 'extern "C" bool opd2404_audio_system_sleep(',
                               'extern "C" IOBufferMemoryDescriptor *')
        code += native.section(dp, "bool dpQuietLocked()", "bool dpProgramStream(") + TEST
        self.assertEqual(native.run("dp", source=code), {"canceled": 1, "retried": 1, "concurrent": 1})


PRELUDE = r"""
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
using namespace std::chrono;
using thread_t = std::thread::id;
const thread_t THREAD_NULL{};
constexpr int THREAD_UNINT=0, kMillisecondScale=1;
constexpr unsigned kQuietDp=1, kQuietSystem=2;
thread_t current_thread() { return std::this_thread::get_id(); }
uint64_t mach_absolute_time() { return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count(); }
void clock_interval_to_deadline(unsigned ms, int, uint64_t *deadline) { *deadline=mach_absolute_time()+ms; }
std::mutex queueLock, dpLock, stepLock;
std::condition_variable queueEvent, stepEvent;
void IOLockLock(std::mutex *l) { l->lock(); }
void IOLockUnlock(std::mutex *l) { l->unlock(); }
void IOLockWakeup(std::mutex *, void *, bool) { queueEvent.notify_all(); }
void IOLockSleepDeadline(std::mutex *l, void *, uint64_t deadline, int) {
    std::unique_lock<std::mutex> guard(*l,std::adopt_lock);
    queueEvent.wait_until(guard,steady_clock::time_point(milliseconds(deadline)));
    guard.release();
}
struct {
    std::mutex *lock=&queueLock;
    unsigned serving=1, ringCount=0;
"""
STUBS = r"""
} gAudio;
struct {
    std::mutex *lock=&dpLock;
    bool audioChanging=false, audioEnabled=true, modeSwitchActive=false;
    uint32_t altCount=10, modeSwitchGen=0;
} gDp;
bool dpHardwareBlocked() { return false; }
bool stopping, releaseStop;
unsigned calls;
bool stopDpOutput() {
    if (++calls==1) {
        std::unique_lock<std::mutex> lock(stepLock);
        stopping=true;
        stepEvent.notify_all();
        stepEvent.wait(lock,[]{ return releaseStop; });
    }
    std::lock_guard<std::mutex> guard(dpLock);
    gDp.audioEnabled=false;
    return true;
}
bool stopInput() { return true; }
bool stopOutput() { return true; }
bool stopHphOutput() { return true; }
bool opd2404_dp_audio_shutdown() { return true; }
void waitFor(unsigned mask) {
    std::unique_lock<std::mutex> guard(queueLock);
    assert(queueEvent.wait_for(guard,seconds(2),[=] { return gAudio.quietMask==mask; }));
}
"""
TEST = r"""
int main() {
    bool first=true, second=false, mode=false;
    std::thread pm([&] { first=opd2404_audio_system_sleep(true); });
    waitFor(kQuietSystem);
    std::thread worker([] { serviceQuiet(); });
    {
        std::unique_lock<std::mutex> guard(stepLock);
        assert(stepEvent.wait_for(guard,seconds(2),[]{ return stopping; }));
    }
    assert(opd2404_audio_system_sleep(false));
    pm.join();
    assert(!first);
    std::thread retry([&] { second=opd2404_audio_system_sleep(true); });
    std::thread display([&] {
        std::lock_guard<std::mutex> guard(dpLock);
        mode=dpQuietLocked();
    });
    waitFor(kQuietDp|kQuietSystem);
    {
        std::lock_guard<std::mutex> guard(stepLock);
        releaseStop=true;
        stepEvent.notify_all();
    }
    worker.join();
    {
        std::lock_guard<std::mutex> guard(queueLock);
        assert(!gAudio.quietAck); // the canceled generation must not acknowledge the new request
    }
    serviceQuiet();
    retry.join(); display.join();
    assert(second && mode && calls==2 && gAudio.quietMask==kQuietSystem);
    assert(opd2404_audio_system_sleep(false) && !gAudio.quietMask);
    printf("canceled=1 retried=1 concurrent=1\n");
}
"""
