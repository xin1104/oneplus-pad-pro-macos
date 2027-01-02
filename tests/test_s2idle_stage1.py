# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the exact board rendezvous with communicating host threads."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HOST = r"""
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>
#include "PadS2Idle.h"
using namespace pad_m1;
struct Host {
    Round r{};
    std::thread threads[8];
    unsigned leader = 0, mask = 255, spawnFail = 8, missing = 8;
    bool failDisk=false, failResume=false, wake=false, failQ=false;
    unsigned holds=0, thaws=0, quiesces=0, active=0, waits=0;
    std::atomic<unsigned> irq{0};
    uint64_t now() { return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count(); }
    void poll(bool) { std::this_thread::yield(); }
    bool launch(unsigned cpu, unsigned gen) {
        if (cpu == spawnFail) return false;
        threads[cpu]=std::thread([this,cpu,gen] {
            if (cpu == missing) return;
            r.secondary(*this, cpu, gen);
        });
        return true;
    }
    bool freeze(unsigned cpu) { irq.fetch_or(1u<<cpu); return true; }
    void restore(unsigned cpu) { assert(irq.fetch_and(~(1u<<cpu)) & (1u<<cpu)); }
    bool online() { return mask==255; }
    bool pending() { return wake && r.load(r.phase)==Waiting; }
    bool quiesce() { ++quiesces; return !failQ; }
    bool activate() { ++active; return true; }
    bool hold() { ++holds; assert(irq==255); return !failDisk; }
    bool thaw() { ++thaws; assert(irq==255); return !failResume; }
    void idle(unsigned cpu, uint64_t) {
        if(cpu==leader) { assert(irq==255 && holds==1); ++waits; }
        std::this_thread::yield();
    }
    void signal() {}
    unsigned run(unsigned ms=2) {
        auto status=r.run(*this,leader,ms);
        for(auto &t:threads) if(t.joinable()) t.join();
        assert(irq==0 && quiesces==active);
        auto seq=r.load(r.generation);
        assert(!r.secondary(*this, (leader+1)%8, seq+1));
        assert(!r.secondary(*this, (leader+1)%8, seq));
        return status;
    }
};
int main() {
    for(unsigned i=0;i<32;i++){
        Host h; h.leader=i%8;
        assert(h.run()==Timer && h.thaws==1 && h.waits);
        assert(h.r.parked==255 && h.r.frozen==255 && h.r.returned==255);
        assert(h.run()==Consumed);
    }
    Host a; a.mask=127; assert(a.run()==Denied && !a.holds);
    Host b; b.spawnFail=4; assert(b.run()==Spawn && !b.waits);
    Host c; c.failDisk=true; assert(c.run()==Disk && !c.thaws && !c.waits);
    Host d; d.failResume=true; assert(d.run()==Restore && d.thaws==1);
    Host e; e.wake=true; assert(e.run()==Interrupt && !e.waits && e.thaws==1);
    Host f; f.failQ=true; assert(f.run()==Quiesce && !f.holds);
    Host g; assert(g.run(0)==Denied);
    Host j; assert(j.run(5001)==Denied);
    Host m; m.missing=6; assert(m.run()==Missing && !(m.r.returned & (1u<<6)) && !m.holds);
    assert(!eligible(0,1,1,0) && !eligible(1,0,1,0) && !eligible(1,1,1,1));
    assert(eligible(1,1,2000,0) && !eligible(1,1,5001,0));
}
"""


class Stage1(unittest.TestCase):
    def test_round(self):
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td)/"m1"
            subprocess.run([os.getenv("CXX","c++"), "-std=c++17", "-pthread", "-Wall", "-Wextra",
                            "-Werror", "-O2", "-I", ROOT/"package", "-x","c++","-","-o",exe],
                           input=HOST, text=True, check=True)
            subprocess.run([exe],check=True,timeout=15)

    def test_default_and_dispatch(self):
        self.assertIn("sleep-disabled = 1",(ROOT/"board.toml").read_text())
        series=(ROOT/"patches/xnu/edge-series").read_text()
        self.assertIn("opd2404-s2idle.patch",series)
        patch=(ROOT/"patches/xnu/opd2404-s2idle.patch").read_text()
        for token in ("opd2404_m1_run", "thread_bind(", "IOPlatformActionsPostResume()",
                      "opd2404_m1_policy()", "IOCPURunPlatformActiveActions"):
            self.assertIn(token,patch)
        self.assertNotIn("processor_sleep(",patch)
        self.assertNotIn("opd2404_rpmh_program_sleep_wake", (ROOT/"package/PadS2Idle.inc").read_text())
