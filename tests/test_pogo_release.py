# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the Pogo decoder, release wrapper and wired sync path against a fallible HID sink."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
PACKAGE = Path(os.environ.get("POGO_TEST_PACKAGE", ROOT / "package"))

HARNESS = r"""
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

struct IOService {};
static uint64_t ns = 1000000000, typedMs;
static bool mt = true, disabled, releasing, blocked, wasDisplayAsleep;
static unsigned reject, calls, delivered, button, makes, lifts, touches, idle, edges;
static int dx;
static struct { unsigned padLifts; } pogoStats;
#define POGO_COUNT(x) ((void)0)
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "line %d: %s (mask=%x button=%u calls=%u)\n", __LINE__, #x, delivered, button, calls); \
    std::exit(1); } } while (0)
uint64_t mach_absolute_time() { return ns; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *v) { *v = t; }
extern "C" bool opd2404_pogo_mt_enabled(IOService *) { return mt; }
extern "C" bool opd2404_pogo_touchpad_disabled(IOService *) { return disabled; }
extern "C" int opd2404_pogo_get_palm_ms() { return 300; }
extern "C" uint64_t opd2404_pogo_last_typing_ms(IOService *) { return typedMs; }
void opd2404_pogo_set_pad_releasing(IOService *, bool value) { releasing = value; }

extern "C" bool opd2404_pogo_touch_report(IOService *, const uint8_t *p, size_t len) {
    ++calls;
    CHECK((!blocked && !wasDisplayAsleep) || releasing);
    if (reject == calls) return false;
    if (len == 8) {
        CHECK((!mt || p[1] == 0) && p[0] == 2);
        button = p[1];
        dx = int8_t(p[2]);
        return true;
    }
    const unsigned header = p[0] == 0x31 ? 0 : 8;
    CHECK(mt && len >= header + 4 && (len - header - 4) % 9 == 0);
    CHECK(p[header] == 0x31 && (!header || p[0] == 2));
    if (!header) ++edges;
    button = p[header + 1] & 1;
    if (len == header + 4) ++idle;
    for (unsigned k = header + 4; k < len; k += 9) {
        const unsigned id = p[k + 8] & 15, state = p[k + 3] >> 5;
        CHECK(id > 0);
        const unsigned bit = 1u << (id - 1);
        if (state == 7) {
            CHECK((delivered & bit) && p[k + 7] == 0);
            delivered &= ~bit;
            ++lifts;
        } else {
            CHECK(state == ((delivered & bit) ? 4 : 3));
            CHECK(p[k + 7] == (button ? 120 : 5));
            delivered |= bit;
            if (state == 3) ++makes;
            else ++touches;
        }
    }
    return true;
}
#include "PadPogoTrackpad.inc"
// RELEASE_AND_WIRELESS

struct IOLock {};
IOLock lock, *pogoPadLock = &lock;
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
IOService first, second, *keyboard = &first, *pogoActiveKeyboard;
PadPogoTrackpad pad, *pogoActivePad;
uint64_t pogoLastInjectTicks, now = 1000, timerHz = 1000;
struct { void removeProperty(const char *) {} } *radioNode;
const char *pogoLastIdentity = "";
void *provider, *se, *dir;
void opd2404_cover_wired_state(bool) {}
IOService *opd2404_pogo_attach(void *, void *, void *, uint8_t *, unsigned) { return &second; }
void opd2404_pogo_sync_status(IOService *, uint8_t *, unsigned) {}
void heartbeat(uint8_t type) {
    struct { uint8_t frame[9]; } rx{{0, 0, 0, 0x2f, 4, type, 2}};
    // WIRED_SYNC
}

struct Finger { unsigned id; int x; }; // negative x denotes lift
void frame(std::initializer_list<Finger> points, uint8_t flags = 0, bool wireless = false) {
    uint8_t buf[27]{};
    unsigned n = 0;
    for (auto pt : points) {
        buf[n++] = uint8_t((pt.id << 4) | (pt.x >= 0 ? 2 : 0));
        buf[n++] = uint8_t(pt.x);
        buf[n++] = uint8_t(unsigned(pt.x) >> 8);
        buf[n++] = 40;
        buf[n++] = 0;
    }
    buf[n++] = uint8_t(points.size());
    buf[n++] = flags;
    if (wireless) opd2404_pogo_wireless_pad_update(keyboard, buf, n);
    else pad.update(keyboard, buf, n);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    if (!strcmp(argv[1], "partial")) {
        frame({{0, 20}, {1, 80}});
        CHECK(delivered == 3 && pad.count == 2);
        reject = calls + 1;
        frame({{0, -1}});
        CHECK(delivered == 3 && pad.count == 2);
        for (int i = 0; i < 200; ++i) {
            ns += 8000000;
            frame({{1, 80 + i % 50}});
        }
        CHECK(delivered == 2 && pad.count == 1 && lifts == 1 && makes == 2);
    } else if (!strcmp(argv[1], "disconnect")) {
        frame({{0, 20}, {1, 80}}, 1);
        blocked = true;
        reject = calls + 1;
        pogoReleasePad(keyboard, pad);
        CHECK(!releasing && delivered == 3 && button == 1);
        CHECK(pad.count == 2 && pad.buttons == 1);
        pogoReleasePad(keyboard, pad);
        CHECK(!releasing && !delivered && !button && !pad.count && !pad.buttons);
        CHECK(lifts == 2 && idle == 1);
    } else if (!strcmp(argv[1], "submit")) {
        frame({{0, 20}, {1, 80}});
        reject = calls + 1;
        CHECK(!pad.submit(keyboard, nullptr, 0, 0));
        CHECK(delivered == 3 && pad.count == 2);
        CHECK(pad.submit(keyboard, nullptr, 0, 0));
        CHECK(!delivered && !pad.count && lifts == 2 && idle == 1);
        const unsigned before = calls;
        CHECK(pad.submit(keyboard, nullptr, 0, 0) && calls == before);
    } else if (!strcmp(argv[1], "blocked")) {
        frame({{0, 20}}, 1);
        blocked = true;
        reject = calls + 1;
        pogoReleasePad(keyboard, pad);
        reject = calls + 1;
        heartbeat(5);
        CHECK(!releasing && delivered == 1 && button == 1);
        heartbeat(1);
        CHECK(!releasing && !delivered && !button && lifts == 1);
        // Normal display-sleep heartbeat retry must route through pogoReleasePad (releasing=true).
        blocked = false;
        frame({{0, 25}}, 1);
        wasDisplayAsleep = true;
        reject = calls + 1;
        pogoReleasePad(keyboard, pad);
        heartbeat(1);
        CHECK(!releasing && !delivered && !button);
        wasDisplayAsleep = false;
        // Legacy mouse right-button held when MT turns on must emit 0x02 release before MT frames.
        mt = false;
        frame({{0, 30}, {1, 60}}, 1);
        CHECK(button == 2 && !pad.buttonFromMt);
        mt = true;
        frame({{0, 32}, {1, -1}}, 0);
        CHECK(button == 0 && pad.count == 1);
    } else if (!strcmp(argv[1], "attach")) {
        frame({{1, 11}}, 1);
        reject = calls + 1;
        pogoReleasePad(keyboard, pad);
        keyboard = nullptr;
        heartbeat(1);
        CHECK(keyboard == &second && !delivered && !button && lifts == 1);
    } else if (!strcmp(argv[1], "reconnect")) {
        frame({{0, 20}, {1, 80}}, 1);
        reject = calls + 1;
        pogoReleasePad(keyboard, pad);
        keyboard = nullptr;
        mt = false; // a new HID device starts in legacy mode
        heartbeat(1);
        CHECK(keyboard == &second && delivered == 3);
        mt = true;
        heartbeat(5);
        CHECK(!delivered && !button && !releasing);
        frame({{0, 70}});
        CHECK(delivered == 1 && makes == 3 && lifts == 2 && pad.count == 1);
    } else if (!strcmp(argv[1], "button_reconnect")) {
        frame({}, 1);
        CHECK(button && edges == 1 && !delivered);
        reject = calls + 1;
        pogoReleasePad(keyboard, pad);
        keyboard = nullptr;
        mt = false;
        heartbeat(1);
        CHECK(button && pad.buttons && edges == 1);
        mt = true;
        heartbeat(5);
        CHECK(!button && !pad.buttons && edges == 2);
    } else if (!strcmp(argv[1], "heartbeat")) {
        frame({{0, 20}, {1, 80}}, 1);
        pogoLastInjectTicks = now;
        heartbeat(5);
        CHECK(delivered == 3);
        pogoLastInjectTicks = 0;
        reject = calls + 1;
        heartbeat(5);
        CHECK(delivered == 3 && button == 1);
        frame({{1, 89}}, 1);
        CHECK(delivered == 2 && button == 1 && makes == 3 && lifts == 2);
        heartbeat(5);
        CHECK(!delivered && button == 1);
        reject = calls + 1;
        heartbeat(1);
        CHECK(button == 1);
        heartbeat(5);
        CHECK(!button && edges == 2);
    } else if (!strcmp(argv[1], "wireless")) {
        const uint8_t up = 0xff;
        frame({{0, 21}, {1, 51}}, 1, true);
        reject = calls + 1;
        opd2404_pogo_wireless_pad_update(keyboard, &up, 1);
        keyboard = &second;
        frame({{1, 19}}, 0, true);
        CHECK(delivered == 2 && !button && lifts == 2 && makes == 3);
    } else if (!strcmp(argv[1], "repeat")) {
        frame({{0, 10}, {1, 30}});
        reject = calls + 1;
        frame({{0, -1}});
        reject = calls + 1;
        frame({{2, 10}});
        CHECK(delivered == 3);
        frame({{1, 30}}); // identical position inside the 6 ms filter
        CHECK(delivered == 6 && lifts == 1 && makes == 3);
    } else if (!strcmp(argv[1], "other_sync")) {
        frame({{0, 10}, {1, 30}}, 1);
        reject = calls + 1;
        frame({{0, -1}}, 1);
        heartbeat(3);
        CHECK(delivered == 2 && button && lifts == 1);
        frame({{0, 15}}, 1);
        CHECK(delivered == 3 && makes == 3 && edges == 1);
    } else if (!strcmp(argv[1], "make_click")) {
        reject = calls + 1;
        frame({{0, 11}});
        CHECK(!delivered);
        frame({{1, 60}});
        CHECK(delivered == 3 && makes == 2);
        heartbeat(1);
        reject = calls + 2;
        frame({{1, 20}}, 1); // make accepted, mechanical edge rejected
        CHECK(delivered == 2 && !button && makes == 3);
        frame({{1, 20}}, 1);
        CHECK(delivered == 2 && button && makes == 3 && edges == 1);
        reject = calls + 1;
        frame({{1, -1}});
        frame({{1, 21}}, 1);
        CHECK(delivered == 2 && button && makes == 4 && lifts == 3 && edges == 3);
    } else if (!strcmp(argv[1], "five")) {
        frame({{0, 1}, {1, 2}, {2, 3}, {3, 4}, {4, 5}});
        CHECK(delivered == 31 && makes == 5);
        frame({{0, 1}});
        frame({{1, -1}, {1, 5}});
        frame({{1, -1}, {2, 3000}});
        frame({{5, 6}});
        CHECK(calls == 1);
        ns += 8000000;
        frame({{4, 6}});
        CHECK(touches == 5 && delivered == 31);
        frame({{0, -1}, {3, -1}, {5, 8}, {6, 9}});
        CHECK(delivered == 118 && lifts == 2 && makes == 7);
        heartbeat(1);
        CHECK(!delivered && idle == 1 && lifts == 7);
    } else if (!strcmp(argv[1], "palm_click")) {
        typedMs = ns / 1000000;
        frame({{0, 10}});
        CHECK(!calls);
        frame({{1, 15}}, 1);
        CHECK(delivered == 2 && button && edges == 1 && calls == 2);
        frame({{1, 18}});
        CHECK(!button && edges == 2);
        frame({{1, 20}});
        CHECK(delivered == 2 && touches == 3);
        disabled = true;
        reject = calls + 1;
        frame({{1, 22}});
        CHECK(delivered == 2);
        disabled = false;
        frame({{2, 23}});
        CHECK(!delivered && lifts == 1);
    } else if (!strcmp(argv[1], "legacy")) {
        mt = false;
        frame({{1, 10}});
        frame({{1, 20}}, 2);
        CHECK(button == 2 && dx == 5);
        reject = calls + 1;
        pogoReleasePad(keyboard, pad);
        CHECK(button == 2);
        heartbeat(1);
        CHECK(!button && !dx);
        mt = true;
        frame({{1, 20}});
        CHECK(delivered == 2 && makes == 1);
    } else return 2;
    return 0;
}
"""


class PogoReleaseTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        uart = (PACKAGE / "PadPogoUart.inc").read_text()
        wrappers = uart[uart.index("static PadPogoTrackpad pogoWirelessPad;"):
                        uart.index('extern "C" int opd2404_pogo_pad_inject')]
        sync = uart[uart.index("POGO_COUNT(syncs);"):uart.index("if (keyboard) pogoWirelessIdentity")]
        source = HARNESS.replace("// RELEASE_AND_WIRELESS", wrappers).replace("// WIRED_SYNC", sync)
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "pogo"
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        flags = shlex.split(os.environ.get("CXXFLAGS", ""))
        subprocess.run([*compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", *flags,
                        "-I", PACKAGE, "-x", "c++", "-", "-o", cls.exe],
                       input=source, text=True, check=True, timeout=60)

    def check_scenario(self, scenario):
        run = subprocess.run([self.exe, scenario], capture_output=True, text=True, timeout=5)
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_partial_moves_after_rejected_lift(self):
        self.check_scenario("partial")

    def test_disconnect_retry(self):
        self.check_scenario("disconnect")

    def test_explicit_release_retry_is_idempotent(self):
        self.check_scenario("submit")

    def test_blocked_heartbeat_retry(self):
        self.check_scenario("blocked")

    def test_attach_retries_before_first_touch(self):
        self.check_scenario("attach")

    def test_reconnect_waits_for_mt(self):
        self.check_scenario("reconnect")

    def test_button_only_reconnect_waits_for_mt(self):
        self.check_scenario("button_reconnect")

    def test_heartbeat_button_and_injection(self):
        self.check_scenario("heartbeat")

    def test_wireless_slot_reuse(self):
        self.check_scenario("wireless")

    def test_repeated_rejection_inside_duplicate_filter(self):
        self.check_scenario("repeat")

    def test_other_sync_retries_only_pending_lifts(self):
        self.check_scenario("other_sync")

    def test_rejected_make_and_click_edges(self):
        self.check_scenario("make_click")

    def test_five_fingers_partial_and_invalid_frames(self):
        self.check_scenario("five")

    def test_palm_click_and_disable(self):
        self.check_scenario("palm_click")

    def test_legacy_mouse_button_release(self):
        self.check_scenario("legacy")


if __name__ == "__main__":
    unittest.main()
