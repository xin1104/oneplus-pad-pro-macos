# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The watchdog of the power chip (package/PadUfsBootTrace.inc): an answer that comes while the thread is off its core counts, and a
set-up that could not be verified is still refreshed. The functions are taken from the source and run against a made-up bus."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest

CXX = os.environ.get("CXX", "c++")
ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "package/PadUfsBootTrace.inc").read_text(encoding="utf-8")
SLEEP = (ROOT / "package/PadSleep.cpp").read_text(encoding="utf-8")


def function(name):
    start = SOURCE.index(re.search(r"^static \w+ " + name + r"\(", SOURCE, re.M)[0])
    return SOURCE[start:SOURCE.index("\n}\n", start) + 3]


MOCK = r"""
#include <cassert>
#include <cstdint>
static uint64_t now = 1, jump;                  // jump: the thread loses this time after its first look at the bus
static volatile uint32_t bus[8];
static uint32_t answer; static int writes; static bool silent;
namespace PadGunyahWatchdog {
static uint64_t frequency() { return 19200000; }
static uint64_t counter() { static int calls; now += 10; if (jump && ++calls % 2 == 0) { now += jump; if (!silent) bus[2] = answer; } return now; }
}
static volatile uint32_t gPmicWdtLate, gPmicWdtPets, gPmicWdtErrors; static volatile int32_t gPmicWdtStage;
static constexpr uint8_t kPmicRegWdPet = 0x50, kPmicRegWdS2Ctl2 = 0x57, kPmicWdResetHard = 7;
static unsigned programs, failures;
static uint8_t control;
static bool padPmicWdtProgramSplitRaw(uint8_t s1, uint8_t s2, uint8_t kind, bool enable) {
    assert(s1 == 20 && s2 == 20 && kind == kPmicWdResetHard);
    if (++programs > failures) control = enable ? 0x80 : 0;
    return true;  // bus acknowledged the write, but the bit may not have changed
}
static bool padPmicSpmiRead8Raw(uint8_t reg, uint8_t *out) {
    assert(reg == kPmicRegWdS2Ctl2); *out = control; return true;
}
static bool padPmicSpmiAcquire(bool) { return true; }
static void padPmicSpmiRelease() {}
static bool padPmicSpmiWrite8Raw(uint8_t reg, uint8_t value) { assert(reg == 0x50 && value == 1); ++writes; return true; }
"""
MAIN = r"""
int main()
{
    answer = 1; jump = 19200000 / 100; bus[2] = 0;                      // 10 ms off the core, the answer is there
    assert(padPmicSpmiWait(bus) && gPmicWdtLate == 1);
    answer = 3; bus[2] = 0; assert(!padPmicSpmiWait(bus));               // an answer that says "failed"
    silent = true; bus[2] = 0; assert(!padPmicSpmiWait(bus));            // no answer at all
    gPmicWdtStage = 1; assert(padPmicWdtPet() && writes == 1);
    gPmicWdtStage = -9; assert(padPmicWdtPet() && writes == 2);          // it may be running: refresh it
    gPmicWdtStage = -4; assert(!padPmicWdtPet() && writes == 2);         // no channel of ours
    gPmicWdtStage = -9; assert(padPmicWdtPet() && writes == 3);
    failures = 2; control = 0x80; padPmicWdtSleepEnable(false); assert(programs == 3 && !control);
    padPmicWdtSleepEnable(true); assert(programs == 4 && control == 0x80);
    failures = 99; padPmicWdtSleepEnable(false); assert(programs == 7 && gPmicWdtErrors == 1);
}
"""


SLEEP_MOCK = r"""
static uintptr_t gTlmm = 1;
static uint32_t pins[kGpioCount][4];
static uint32_t &hall = pins[kHallGpio][kRegIo / 4];
static bool charger, latched, mayPark, fired, failArm, failUnpark, failWdt, failClear;
static void IODelay(unsigned) {}
static bool opd2404_wdt_sleep_ready() { return !failWdt; }
static unsigned swallows, parks, unparks, votes, clears;
static int commands;
static constexpr uint32_t kIpccIntid = 32U + 229U;
static int opd2404_sleep_ready = 0;
static bool gPrepared = false, gParked = false, gRtcArmed = false, gClientsReady = false, gRtcAvailable = false;
static uint32_t gAlarmTicks = 0, gAborted = 0, gDiskFailures = 0;
static void drainDoorbells() {}
static volatile uint32_t *tlmmReg(uint32_t pin, uint32_t offset) { return &pins[pin][offset / 4]; }
static uint32_t readHallRaw() { return *tlmmReg(kHallGpio, kRegIo) & 1u; }
static bool readChargerOnline() { return charger; }
static bool opd2404_power_button_irq_clear() { bool press = latched; latched = false; return press; }
static int opd2404_power_button_pressed_raw() { return 0; }
static void opd2404_power_button_swallow() { ++swallows; }
static bool opd2404_usb_device_enumerated() { return false; }
static unsigned samples, failures;
static bool bounce;
static bool opd2404_sleep_usbin_online_raw(int *out) {
    if (++samples > 1 && samples <= failures + 1) return false;
    *out = (samples > 1 && bounce) ? !charger : charger;
    return true;
}
static bool opd2404_sleep_usbin_status_raw(uint32_t *outMask) {
    int online = 0;
    if (!opd2404_sleep_usbin_online_raw(&online)) return false;
    *outMask = opd2404_usb_wake_pack_raw(
        true, online ? OPD2404_SCHG_USBIN_PLUGIN_BIT : 0u,
        true, online ? OPD2404_TYPEC_VBUS_DETECTED_BIT : 0u);
    return true;
}
static bool opd2404_gop_asleep() { return true; }
static bool opd2404_gpu_sleep_ready() { return true; }
static bool opd2404_ufs_sleep_park() { ++parks; return mayPark; }
static bool opd2404_ufs_sleep_unpark() { ++unparks; return !failUnpark; }
static bool opd2404_ufs_sleep_ready() { return true; }
static bool opd2404_sleep_rtc_arm() { fired = false; return !failArm; }
static bool opd2404_sleep_rtc_fired() { return fired; }
static void opd2404_sleep_rtc_disarm() {}
static void opd2404_bcast_sleep_disarm() {}
static void opd2404_wdt_sleep_prepare() {}
static void opd2404_wdt_sleep_tick() {}
static void opd2404_wdt_restore_guard() {}
static void opd2404_wdt_sleep_resume() {}
static bool opd2404_ufs_park() { ++parks; return mayPark; }
static bool opd2404_ufs_unpark() { ++unparks; return true; }
static int opd2404_rpmh_program_sleep_wake(bool enable) { if (enable) ++votes; else { ++clears; if (failClear) return -1; } return commands; }
"""
SLEEP_MAIN = r"""
int main() {
    gButtonIrqRc = 0;
    hall = 1;
    sleepPrepare();
    assert((*tlmmReg(66, kRegIntrCfg) & (7U << 8)) == (3U << 8));
    assert(!opd2404_deep_sleep_ready() && !parks && !votes);
    hall = 0; *tlmmReg(66, kRegIntrStatus) = 1;
    assert(!sleepShouldWake(240) && !*tlmmReg(66, kRegIntrStatus));
    hall = 1;
    assert(sleepShouldWake(240) && gWakeSource == kWakeHall);
    sleepRestore();
    sleepPrepare();
    assert(!sleepShouldWake(513));
    charger = true;
    samples = 0; failures = 1; bounce = true;
    assert(!sleepShouldWake(513) && samples == 3 && !gChargerOnlineAtSleep);
    samples = 0; bounce = false;
    assert(sleepShouldWake(513) && gWakeSource == kWakeCharger);
    assert(samples == 4); // initial + 1 SPMI read fail + 2 consecutive confirms
    charger = false; samples = 0; failures = 3;
    assert(!sleepShouldWake(513) && samples == 4 && gChargerOnlineAtSleep);
    samples = 0; failures = 0;
    assert(!sleepShouldWake(513) && !gChargerOnlineAtSleep);
    charger = true; samples = 0; failures = 3;
    assert(sleepShouldWake(513) && samples == 4 && gWakeSource == kWakeCharger);
    failures = 0;
    sleepRestore();
    swallows = 0;
    sleepPrepare();
    latched = true;  // released before the line was serviced
    assert(sleepShouldWake(513) && gWakeSource == kWakePower && !latched);
    sleepRestore();
    assert(swallows == 1);
    sleepPrepare();
    gDeepSleepMode = 1; gWifiSuspendStatus = -1;
    assert(!opd2404_deep_sleep_ready() && !parks);
    gWifiSuspendStatus = 0;
    assert(!opd2404_deep_sleep_ready() && parks == 1 && !votes);
    mayPark = true;
    assert(!opd2404_deep_sleep_ready() && votes == 1 && clears == 1 && unparks == 1);
    commands = 2;
    assert(opd2404_deep_sleep_ready() && gUfsParked && votes == 2);
    latched = true;
    sleepRestore();  // cold PSCI return skips sleepShouldWake
    assert(!gUfsParked && clears == 2 && unparks == 2);
    assert(gWakeSource == kWakePower && swallows == 2 && !latched);
    gClientsReady = gRtcAvailable = true;
    opd2404_sleep_ready = 1;
    charger = false;
    failWdt = true;
    sleepPrepare();
    assert(!gPrepared && !gParked);
    sleepRestore();
    failWdt = false;
    commands = -1;
    sleepPrepare();
    assert(!gPrepared && gParked);
    commands = 2;
    sleepRestore();
    assert(!gParked && clears == 3 && unparks == 3);
    sleepPrepare();
    assert(gPrepared && gParked && gRtcArmed && !opd2404_deep_sleep_ready());
    *tlmmReg(66, kRegIntrStatus) = 1;
    assert(!sleepShouldWake(240));
    // 以十秒为周期模拟八个半小时，交替走 RTC 与 CNTV 补收。
    for (unsigned i = 0; i < 3060; ++i) {
        fired = true;
        if (i % 2) sleepTick();
        else assert(!sleepShouldWake(513));
        assert(gRtcArmed && !fired);
    }
    assert(gAlarmTicks == 3060);
    charger = fired = true;
    assert(sleepShouldWake(513) && gWakeSource == kWakeCharger);
    sleepRestore();
    assert(clears == 4 && unparks == 4);
    sleepPrepare();
    charger = false;
    assert(!sleepShouldWake(513));
    charger = true;
    assert(sleepShouldWake(513));
    sleepRestore();
    sleepPrepare();
    failArm = fired = true;
    assert(sleepShouldWake(513) && !gRtcArmed);
    sleepRestore();
    failArm = false;
    sleepPrepare();
    latched = failClear = true;
    sleepRestore();
    assert(gWakeSource == kWakePower && !latched && !opd2404_sleep_ready && unparks == 7);
    opd2404_sleep_ready = 1;
    failClear = false;
    sleepPrepare();
    failUnpark = true;
    sleepRestore();
    assert(gDiskFailures == 2 && !opd2404_sleep_ready && !gPrepared && clears == 8 && unparks == 8);
    sleepPrepare();
    assert(!gParked && !gPrepared);
    sleepRestore();
}
"""


class PowerWatchdog(unittest.TestCase):
    @unittest.skipUnless(shutil.which(CXX), "C++ compiler required")
    def test_late_answer_and_unverified_setup(self):
        body = "".join(function(n) for n in ("padPmicSpmiWait", "padPmicWdtUsable", "padPmicWdtPet", "padPmicWdtSleepEnable"))
        self.compile_and_run(MOCK + body + MAIN)

    @unittest.skipUnless(shutil.which(CXX), "需要 C++17 编译器")
    def test_verified_watchdog_transition(self):
        start = SOURCE.index("static uint32_t gWdtSleepActive")
        end = SOURCE.index('extern "C" int opd2404_watchdog_trigger_test', start)
        body = "".join(function(n) for n in ("padPmicSpmiWait", "padPmicWdtUsable",
                                             "padPmicWdtPet", "padPmicWdtSleepEnable"))
        self.compile_and_run(MOCK + body + r"""
static uint32_t armcpu_wdt_armed, armcpu_wdt_cpu0_check;
static uint64_t armcpu_wdt_last_pet_cnt, armcpu_wdt_cpu0_cnt, armcpu_wdt_core_cnt[8];
namespace PadGunyahWatchdog {
bool active = true, refuse;
bool enabled() { return active; }
int call(uint32_t cmd, int action, int = 0) {
    if (cmd == 0x86000005) {
        if (refuse && action == 2) return -1;
        active = action == 3;
    }
    return 0;
}
bool refresh() { return active; }
}
""" + SOURCE[start:end] + r"""
int main() {
    gPmicWdtStage = 1;
    bus[2] = 1;
    assert(padPmicSpmiWait(bus) && padPmicWdtPet());
    armcpu_wdt_armed = 1;
    control = 128;
    opd2404_wdt_sleep_prepare();
    assert(!armcpu_wdt_armed && opd2404_wdt_sleep_ready() && !control);
    opd2404_wdt_sleep_prepare();
    opd2404_wdt_sleep_resume();
    opd2404_wdt_sleep_resume();
    assert(armcpu_wdt_armed == 1 && !armcpu_wdt_cpu0_check && control == 128 && programs == 2);
    assert(armcpu_wdt_core_cnt[7] && !opd2404_wdt_sleep_ready());
    PadGunyahWatchdog::refuse = true;
    opd2404_wdt_sleep_prepare();
    assert(!opd2404_wdt_sleep_ready());
    opd2404_wdt_sleep_resume();
    PadGunyahWatchdog::refuse = false;
    failures = 99;
    opd2404_wdt_sleep_prepare();
    assert(!opd2404_wdt_sleep_ready() && gPmicWdtErrors == 1);
    failures = 0;
    opd2404_wdt_sleep_resume();
    assert(control == 128 && armcpu_wdt_armed && PadGunyahWatchdog::enabled());
}
""")

    def compile_and_run(self, code):
        code = re.sub(r"__asm__ volatile\([^;]*\);", ";", code)
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / "test.cpp"
            source.write_text(code, encoding="utf-8", newline="\n")
            binary = Path(folder) / ("test.exe" if os.name == "nt" else "test")
            subprocess.run(
                [CXX, "-std=c++17", "-Wall", "-Wno-address", "-I", str(ROOT / "package"), "-o", binary, source],
                check=True,
            )
            subprocess.run([binary], check=True, timeout=10)

    def test_sleep_defaults(self):
        armcpu = (ROOT / "patches/armcpu/opd2404-spi-ipi-routes.patch").read_text(encoding="utf-8")
        self.assertIn("+    unsigned deepSleep = 1;", armcpu)
        self.assertIn("gDeepSleepEnabled = (deepSleep != 0)", armcpu)
        self.assertIn(
            "gDeepSleepEnabled && !abortSleep && &opd2404_sleep_can_collapse && opd2404_sleep_can_collapse ()",
            armcpu,
        )
        prepare_body = SLEEP[SLEEP.index("void sleepPrepare()"):SLEEP.index("int sleepShouldWake(")]
        self.assertLess(
            prepare_body.index("opd2404_ufs_sleep_park()"),
            prepare_body.index("opd2404_rpmh_program_sleep_wake(true)"),
        )
        self.assertIn("armcpu_spi_mask(kSpmiPeriphIntid, false)", SLEEP)
        self.assertIn("opd2404_wifi_system_will_sleep()", SLEEP)
        self.assertIn("gClamshellActive", SLEEP)

    @unittest.skipUnless(shutil.which(CXX), "C++ compiler required")
    def test_wake_sources_and_storage_gate(self):
        def section(first, last):
            start = SLEEP.index(first)
            return SLEEP[start:SLEEP.index(last, start)]

        board = section("constexpr uint32_t kGpioCount", "constexpr IOOptionBits kWakeEventSource")
        board += section("enum PadWakeSource", "OSSharedPtr<IOMemoryMap> gTlmmMap")
        board += section("uint32_t gSavedIntrCfg", "volatile uint32_t gStartOnce")
        board += section("volatile uint32_t gHallRawAtSleep", "uint32_t gPdcVer")
        board += section("inline bool pinUsable", "inline volatile uint32_t *tlmmReg")
        functions = section("void sleepPrepare()", "const armcpu_sleep_board gBoard")
        start = SLEEP.index('extern "C" bool opd2404_deep_sleep_ready(void)')
        functions += SLEEP[start:SLEEP.index("\n}", start) + 2]
        self.compile_and_run(
            '#include <cassert>\n#include <cstdint>\n#include "PadUsbWakePolicy.h"\n'
            + board + SLEEP_MOCK + functions + SLEEP_MAIN
        )

    def test_failed_setup_is_repeated_and_refreshed(self):
        setup = function("padPmicWdtInit")
        self.assertIn("gPmicWdtTries < 3u", setup)
        for phase in ("prepare", "resume", "tick"):
            start = SOURCE.index('extern "C" void opd2404_wdt_sleep_' + phase + '(void)')
            self.assertIn("padPmicWdtUsable()", SOURCE[start:SOURCE.index("\n}", start)])
        # Only the test modes, which reprogram the timer, may insist on a verified set-up.
        rest = SOURCE[SOURCE.index("static bool padPmicWdtPet()"):]
        self.assertEqual(len(re.findall(r"gPmicWdtStage, __ATOMIC_ACQUIRE\) [!=]= 1", rest)), 2)


if __name__ == "__main__":
    unittest.main()
