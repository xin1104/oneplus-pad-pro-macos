# SPDX-License-Identifier: BSD-2-Clause-Patent
"""T3 Part 2 host tests: sleep-blocking assertion attribution, pad-powerd observability, and pad-diag.sh hardening."""

import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
POWER_POLICY_H = ROOT / "userland/powerd/PowerPolicy.h"
PAD_POWERD_M = ROOT / "userland/powerd/pad-powerd.m"
DIAG_SH = ROOT / "userland/pad-companion/pad-diag.sh"

CC = next((shutil.which(name) for name in ("gcc", "clang", "cc") if shutil.which(name)), None)
CXX = next((shutil.which(name) for name in ("g++", "clang++", "c++") if shutil.which(name)), None)
SH = shutil.which("sh")

C_HARNESS = r'''
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "userland/powerd/PowerPolicy.h"

int main(void) {
    /* 1. Canonical macOS sleep-blocking assertion type filter */
    assert(opd2404_is_sleep_blocking_assertion_type("PreventUserIdleSystemSleep"));
    assert(opd2404_is_sleep_blocking_assertion_type("PreventSystemSleep"));
    assert(opd2404_is_sleep_blocking_assertion_type("NoIdleSleepAssertion"));
    assert(opd2404_is_sleep_blocking_assertion_type("ExternalMedia"));
    assert(opd2404_is_sleep_blocking_assertion_type("PreventUserIdleDisplaySleep"));
    assert(opd2404_is_sleep_blocking_assertion_type("NoDisplaySleepAssertion"));
    assert(!opd2404_is_sleep_blocking_assertion_type("UserIsActive"));
    assert(!opd2404_is_sleep_blocking_assertion_type("BackgroundTask"));
    assert(!opd2404_is_sleep_blocking_assertion_type("ApplePushServiceTask"));
    assert(!opd2404_is_sleep_blocking_assertion_type("NetworkClientActive"));
    assert(!opd2404_is_sleep_blocking_assertion_type("InternalPreventDisplaySleep"));
    assert(!opd2404_is_sleep_blocking_assertion_type(""));
    assert(!opd2404_is_sleep_blocking_assertion_type(NULL));

    /* 2. Privacy & log-safety sanitizer: preserve legitimate names, redact PII/network/serials */
    char out[256];
    assert(opd2404_sleep_blocker_sanitize_text("EQMOutputCapture", out, sizeof(out)) == 16u);
    assert(strcmp(out, "EQMOutputCapture") == 0);
    assert(opd2404_sleep_blocker_sanitize_text("caffeinate command-line tool", out, sizeof(out)) > 0u);
    assert(strcmp(out, "caffeinate command-line tool") == 0);
    assert(opd2404_sleep_blocker_sanitize_text("IOAudioEngine::start 08:42:10 v0.6.88 1920x1080@60Hz asn=42",
                                               out, sizeof(out)) > 0u);
    assert(strcmp(out, "IOAudioEngine::start 08:42:10 v0.6.88 1920x1080@60Hz asn=42") == 0);

    /* Redact IPv4, IPv6, MAC (colon & dash), UUID, /Users path, email, serial, control chars & delimiters */
    const char *hostile =
        "  Sync\t/Users/testuser/Private/clip.mov\nto 192.0.2.42 2001:db8::42 host:fe80::1a2b:3c4d%en0 "
        "mac:02:00:5E:10:20:30 dev-02-00-5e-aa-bb-cc "
        "uuid=550e8400-e29b-41d4-a716-446655440000 "
        "tester@example.invalid serial=TESTSN0001234 S/N: DEMO9876 \"q\";x\x01\x7f ";
    assert(opd2404_sleep_blocker_sanitize_text(hostile, out, sizeof(out)) > 0u);
    assert(strstr(out, "testuser") == NULL);
    assert(strstr(out, "clip.mov") == NULL);
    assert(strstr(out, "192.0.2.42") == NULL);
    assert(strstr(out, "2001:db8::42") == NULL);
    assert(strstr(out, "fe80::") == NULL);
    assert(strstr(out, "02:00:5E:10:20:30") == NULL);
    assert(strstr(out, "02-00-5e-aa-bb-cc") == NULL);
    assert(strstr(out, "550e8400-e29b-41d4-a716-446655440000") == NULL);
    assert(strstr(out, "tester@example.invalid") == NULL);
    assert(strstr(out, "TESTSN0001234") == NULL);
    assert(strstr(out, "DEMO9876") == NULL);
    assert(strchr(out, '"') == NULL);
    assert(strchr(out, ';') == NULL);
    assert(strchr(out, '\n') == NULL);
    assert(strchr(out, '\t') == NULL);
    assert(strstr(out, "/Users/<redacted>") != NULL);
    assert(strstr(out, "<ip>") != NULL);
    assert(strstr(out, "<mac>") != NULL);
    assert(strstr(out, "<uuid>") != NULL);
    assert(strstr(out, "<email>") != NULL);
    assert(strstr(out, "serial=<redacted>") != NULL);

    /* Non-IPv4 octet > 255 must not be falsely treated as IP */
    assert(opd2404_sleep_blocker_sanitize_text("ver 999.1.2.3", out, sizeof(out)) > 0u);
    assert(strcmp(out, "ver 999.1.2.3") == 0);

    /* Truncation & tiny-buffer boundary safety */
    char tiny[12];
    assert(opd2404_sleep_blocker_sanitize_text("abcdefghijklmnopqrstuvwxyz", tiny, sizeof(tiny)) == 11u);
    assert(strcmp(tiny, "abcdefgh...") == 0);
    char one[1] = {'X'};
    assert(opd2404_sleep_blocker_sanitize_text("abc", one, sizeof(one)) == 0u);
    assert(one[0] == '\0');

    /* 3. Deterministic sorted & deduplicated blocker list (order-independent across CFDictionary iterations) */
    PadSleepBlockerList listA, listB;
    opd2404_sleep_blocker_list_init(&listA);
    opd2404_sleep_blocker_list_init(&listB);

    assert(!opd2404_sleep_blocker_list_add(&listA, 128, "WindowServer", "UserIsActive", "tickle"));
    assert(opd2404_sleep_blocker_list_add(&listA, 182, "coreaudiod", "PreventUserIdleSystemSleep", "EQMOutputCapture"));
    assert(opd2404_sleep_blocker_list_add(&listA, 742, "caffeinate", "PreventUserIdleSystemSleep", "caffeinate command-line tool"));
    assert(opd2404_sleep_blocker_list_add(&listA, 182, "coreaudiod", "PreventUserIdleSystemSleep", "EQMOutputCapture")); /* dup */
    assert(listA.count == 2u);

    /* Reverse insertion order */
    assert(opd2404_sleep_blocker_list_add(&listB, 742, "caffeinate", "PreventUserIdleSystemSleep", "caffeinate command-line tool"));
    assert(opd2404_sleep_blocker_list_add(&listB, 182, "coreaudiod", "PreventUserIdleSystemSleep", "EQMOutputCapture"));

    char sumA[OPD2404_SLEEP_BLOCKER_SUMMARY_CAP];
    char sumB[OPD2404_SLEEP_BLOCKER_SUMMARY_CAP];
    assert(opd2404_sleep_blocker_list_format(&listA, sumA, sizeof(sumA)) > 0u);
    assert(opd2404_sleep_blocker_list_format(&listB, sumB, sizeof(sumB)) > 0u);
    assert(strcmp(sumA, sumB) == 0);
    assert(strcmp(sumA,
                  "caffeinate[742]:PreventUserIdleSystemSleep(\"caffeinate command-line tool\"); "
                  "coreaudiod[182]:PreventUserIdleSystemSleep(\"EQMOutputCapture\")") == 0);

    /* Overflow beyond MAX_SHOW (4) and COLLECT_CAP (16): order-independent across permutations */
    PadSleepBlockerList manyFwd, manyRev, manyMix;
    opd2404_sleep_blocker_list_init(&manyFwd);
    opd2404_sleep_blocker_list_init(&manyRev);
    opd2404_sleep_blocker_list_init(&manyMix);
    for (int i = 1; i <= 18; ++i) {
        char pname[24];
        snprintf(pname, sizeof(pname), "proc%02d", i);
        bool added = opd2404_sleep_blocker_list_add(&manyFwd, 100 + i, pname, "PreventSystemSleep", "hold");
        assert(added == (i <= (int)OPD2404_SLEEP_BLOCKER_COLLECT_CAP));
    }
    for (int i = 18; i >= 1; --i) {
        char pname[24];
        snprintf(pname, sizeof(pname), "proc%02d", i);
        assert(opd2404_sleep_blocker_list_add(&manyRev, 100 + i, pname, "PreventSystemSleep", "hold"));
    }
    for (int i = 10; i <= 18; ++i) {
        char pname[24];
        snprintf(pname, sizeof(pname), "proc%02d", i);
        (void)opd2404_sleep_blocker_list_add(&manyMix, 100 + i, pname, "PreventSystemSleep", "hold");
    }
    for (int i = 1; i <= 9; ++i) {
        char pname[24];
        snprintf(pname, sizeof(pname), "proc%02d", i);
        (void)opd2404_sleep_blocker_list_add(&manyMix, 100 + i, pname, "PreventSystemSleep", "hold");
    }
    assert(manyFwd.count == OPD2404_SLEEP_BLOCKER_COLLECT_CAP && manyFwd.overflow == 2u);
    assert(manyRev.count == OPD2404_SLEEP_BLOCKER_COLLECT_CAP && manyRev.overflow == 2u);
    assert(manyMix.count == OPD2404_SLEEP_BLOCKER_COLLECT_CAP && manyMix.overflow == 2u);
    char manyFwdBuf[OPD2404_SLEEP_BLOCKER_SUMMARY_CAP];
    char manyRevBuf[OPD2404_SLEEP_BLOCKER_SUMMARY_CAP];
    char manyMixBuf[OPD2404_SLEEP_BLOCKER_SUMMARY_CAP];
    assert(opd2404_sleep_blocker_list_format(&manyFwd, manyFwdBuf, sizeof(manyFwdBuf)) > 0u);
    assert(opd2404_sleep_blocker_list_format(&manyRev, manyRevBuf, sizeof(manyRevBuf)) > 0u);
    assert(opd2404_sleep_blocker_list_format(&manyMix, manyMixBuf, sizeof(manyMixBuf)) > 0u);
    assert(strcmp(manyFwdBuf, manyRevBuf) == 0);
    assert(strcmp(manyFwdBuf, manyMixBuf) == 0);
    assert(strstr(manyFwdBuf, "proc01[101]") != NULL);
    assert(strstr(manyFwdBuf, "(+14 more)") != NULL);

    /* Legacy macOS alias NoDisplaySleepAssertion is attributed cleanly */
    PadSleepBlockerList dispList;
    opd2404_sleep_blocker_list_init(&dispList);
    assert(opd2404_sleep_blocker_list_add(&dispList, 512, "vlc", "NoDisplaySleepAssertion", "Movie playback"));
    char dispBuf[OPD2404_SLEEP_BLOCKER_SUMMARY_CAP];
    assert(opd2404_sleep_blocker_list_format(&dispList, dispBuf, sizeof(dispBuf)) > 0u);
    assert(strcmp(dispBuf, "vlc[512]:NoDisplaySleepAssertion(\"Movie playback\")") == 0);

    /* 4. Rate-limited & change-detecting logger state machine */
    PadSleepBlockerLogState st;
    opd2404_sleep_blocker_log_init(&st);

    /* Display awake: never emit */
    assert(opd2404_sleep_blocker_log_step(&st, false, true, sumA, 1000ULL) == PAD_SLEEP_BLOCKER_LOG_NONE);
    assert(!st.active);

    /* Display asleep + unblocked: never emit */
    assert(opd2404_sleep_blocker_log_step(&st, true, false, "", 2000ULL) == PAD_SLEEP_BLOCKER_LOG_NONE);

    /* First blocker detection while display asleep: emit immediately */
    assert(opd2404_sleep_blocker_log_step(&st, true, true, sumA, 10000ULL) == PAD_SLEEP_BLOCKER_LOG_ACTIVE);
    assert(st.active);
    assert(st.blocked_since_ms == 10000ULL);
    assert(st.last_blocked_ms == 0ULL);
    assert(st.last_suppressed_polls == 0u);
    assert(strcmp(st.last_summary, sumA) == 0);

    /* Identical blocker repeated every 2s for < 5 minutes: suppressed */
    for (uint64_t t = 12000ULL; t < 10000ULL + OPD2404_SLEEP_BLOCKER_LOG_INTERVAL_MS; t += 2000ULL) {
        assert(opd2404_sleep_blocker_log_step(&st, true, true, sumA, t) == PAD_SLEEP_BLOCKER_LOG_NONE);
    }
    assert(st.suppressed_polls == 149u);

    /* Periodic reminder at 5-minute mark (300000 ms) */
    assert(opd2404_sleep_blocker_log_step(&st, true, true, sumA,
           10000ULL + OPD2404_SLEEP_BLOCKER_LOG_INTERVAL_MS) == PAD_SLEEP_BLOCKER_LOG_ACTIVE);
    assert(st.last_blocked_ms == OPD2404_SLEEP_BLOCKER_LOG_INTERVAL_MS);
    assert(st.last_suppressed_polls == 149u);
    assert(st.suppressed_polls == 0u);

    /* Blocker summary changes (caffeinate exits, only coreaudiod remains): emit immediately */
    const char *onlyAudio = "coreaudiod[182]:PreventUserIdleSystemSleep(\"EQMOutputCapture\")";
    assert(opd2404_sleep_blocker_log_step(&st, true, true, onlyAudio, 315000ULL) == PAD_SLEEP_BLOCKER_LOG_ACTIVE);
    assert(strcmp(st.last_summary, onlyAudio) == 0);
    assert(st.last_blocked_ms == 305000ULL);

    /* Same reduced blocker suppressed */
    assert(opd2404_sleep_blocker_log_step(&st, true, true, onlyAudio, 317000ULL) == PAD_SLEEP_BLOCKER_LOG_NONE);
    assert(st.suppressed_polls == 1u);

    /* Blockers clear while display stays asleep: one-shot CLEARED */
    assert(opd2404_sleep_blocker_log_step(&st, true, false, "", 325000ULL) == PAD_SLEEP_BLOCKER_LOG_CLEARED);
    assert(!st.active);
    assert(st.last_blocked_ms == 315000ULL);
    assert(st.last_suppressed_polls == 1u);
    assert(opd2404_sleep_blocker_log_step(&st, true, false, "", 327000ULL) == PAD_SLEEP_BLOCKER_LOG_NONE);

    /* Re-blocking starts fresh streak */
    assert(opd2404_sleep_blocker_log_step(&st, true, true, NULL, 340000ULL) == PAD_SLEEP_BLOCKER_LOG_ACTIVE);
    assert(st.blocked_since_ms == 340000ULL);
    assert(strcmp(st.last_summary, "unknown") == 0);

    /* Monotonic clock anomaly (now < last_log_ms) does not underflow or spuriously emit */
    assert(opd2404_sleep_blocker_log_step(&st, true, true, "unknown", 100ULL) == PAD_SLEEP_BLOCKER_LOG_NONE);

    /* Display wakes while blocked: silent reset (no CLEARED), next dark session emits immediately */
    assert(opd2404_sleep_blocker_log_step(&st, false, true, "unknown", 350000ULL) == PAD_SLEEP_BLOCKER_LOG_NONE);
    assert(!st.active);
    assert(opd2404_sleep_blocker_log_step(&st, true, true, "unknown", 360000ULL) == PAD_SLEEP_BLOCKER_LOG_ACTIVE);

    return 0;
}
'''

ISSUE92_PMSET_FIXTURE = """\
2027-01-02 07:30:00 +0800
Assertion status system-wide:
   BackgroundTask                 0
   ApplePushServiceTask           0
   UserIsActive                   1
   PreventUserIdleDisplaySleep    0
   PreventSystemSleep             0
   ExternalMedia                  0
   PreventUserIdleSystemSleep     1
   NetworkClientActive            0
Listed by owning process:
   pid 182(coreaudiod): [0x0000123400018123] 08:42:10 PreventUserIdleSystemSleep named: "EQMOutputCapture"
\tCreated for PID: 612.
   pid 742(caffeinate): [0x0000123500018456] 08:41:55 PreventUserIdleSystemSleep named: "caffeinate command-line tool"
\tDetails: caffeinate asserting on behalf of /Users/testuser/run.sh
   pid 128(WindowServer): [0x0000001000098001] 00:00:00 UserIsActive named: "com.apple.iohideventsystem.queue.tickle"
Kernel Assertions: 0x104=USB,MAGICWAKE
   id=501  level=255 0x4=USB creat=2027/01/01 18:00 description=com.apple.usb.externaldevice.14100000 owner=USB Receiver
Idle sleep preventers: IODisplayWrangler
"""

CLEAN_IDLE_PMSET_FIXTURE = """\
2027-01-02 08:00:00 +0800
Assertion status system-wide:
   BackgroundTask                 0
   ApplePushServiceTask           0
   UserIsActive                   1
   PreventUserIdleDisplaySleep    0
   PreventSystemSleep             0
   ExternalMedia                  0
   PreventUserIdleSystemSleep     0
   NetworkClientActive            0
Listed by owning process:
   pid 128(WindowServer): [0x0000001000098001] 00:00:00 UserIsActive named: "com.apple.iohideventsystem.queue.tickle"
No kernel assertions.
Idle sleep preventers: -None-
"""

HOSTILE_PRIVACY_PMSET_FIXTURE = """\
2027-01-02 08:15:00 +0800
Assertion status system-wide:
   PreventUserIdleSystemSleep     1
   PreventSystemSleep             1
Listed by owning process:
   pid 182(coreaudiod): [0x0000123400018123] 01:02:03 PreventUserIdleSystemSleep named: "EQMOutputCapture"
   pid 901(backupd): [0x0000123500018999] 00:10:00 PreventSystemSleep named: "Sync /Users/testuser/Private/file.db 192.0.2.42 host:fe80::1a2b:3c4d%en0 02:00:5E:10:20:30"
\tDetails: secret /Users/otheruser/secret.txt 198.51.100.7 02-00-5e-aa-bb-cc S/N: DEMO9876
   pid 902(syncd): [0x0000123500019000] 00:05:00 PreventSystemSleep named: "dev 550e8400-e29b-41d4-a716-446655440000 tester@example.invalid serial=TESTSN0001234"
Kernel Assertions: 0x104=USB,MAGICWAKE 192.0.2.42 02:00:5E:10:20:30
Idle sleep preventers: IODisplayWrangler /Users/testuser/private 2001:db8::42
"""

SLEEP_STATUS_FIXTURE = (
    "OPD2404 sleep: stage=2 reg_rc=0 armcpu_en=1 pmrd_disabled=0 wake_after_s=0 "
    "will_sleep=12 has_woken=12 prep=12 hall_wakes=3 pwr_wakes=4 chg_wakes=1 "
    "spur_hall=0 spur_usb=2 clamshell=0(5) ticks=120 wifi_suspend=0 rpmh_tcs=4 "
    "button_irq=0/12 pdc=(ver=0x201,en0=0x3)\n"
    "  armcpu: phase=0 entries=12 asleep_ms=420000 last_intid=123 last_reason=1 "
    "spurious=0 masked=0 ticks=10 unarmed=0 cpu_off_fail=0 "
    "deep=(mode=1,cold=10,warm=2,refused=0,rc=0)\n"
    "  rpmh_sleep: aosd(cnt=10,acc_ms=400000) cxsd(cnt=12,acc_ms=415000)\n"
    "  ready=1 veto=0 disk_fail=0 ipcc=0 rtc=12 usb_glitch=3\n"
)


def _write_exec(path: Path, content: str) -> None:
    path.write_text(content, encoding="utf-8", newline="\n")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)


class T3SleepBlockerDiagTests(unittest.TestCase):
    @unittest.skipUnless(CC, "C compiler required")
    def test_power_policy_sleep_blocker_c11(self):
        # Match host-tests.yml strict C11 syntax check first
        subprocess.run(
            [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsyntax-only", "-x", "c", "-"],
            input=f'#include "{POWER_POLICY_H.relative_to(ROOT).as_posix()}"\nint main(void) {{ return 0; }}\n',
            text=True,
            cwd=str(ROOT),
            check=True,
        )
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "blocker_policy.c"
            exe = Path(tmp) / "blocker_policy"
            src.write_text(C_HARNESS, encoding="utf-8")
            subprocess.run(
                [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{ROOT}", str(src), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    @unittest.skipUnless(CXX, "C++17 compiler required")
    def test_power_policy_sleep_blocker_cpp17(self):
        subprocess.run(
            [CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsyntax-only", "-x", "c++", "-"],
            input=f'#include "{POWER_POLICY_H.relative_to(ROOT).as_posix()}"\nint main() {{ return 0; }}\n',
            text=True,
            cwd=str(ROOT),
            check=True,
        )
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "blocker_policy.cpp"
            exe = Path(tmp) / "blocker_policy_cpp"
            src.write_text(C_HARNESS, encoding="utf-8")
            subprocess.run(
                [CXX, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{ROOT}", str(src), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_pad_powerd_source_contracts(self):
        raw = PAD_POWERD_M.read_bytes()
        self.assertNotIn(b"\r\n", raw, "pad-powerd.m must use LF line endings")
        src = raw.decode("utf-8")

        # Read-only per-process attribution and rate-limited logging wiring
        for required in (
            "#include <libproc.h>",
            "IOPMCopyAssertionsStatus",
            "IOPMCopyAssertionsByProcess",
            "kIOPMAssertionTypeKey",
            "kIOPMAssertionNameKey",
            "kIOPMAssertionLevelKey",
            "proc_name(",
            "opd2404_is_sleep_blocking_assertion_type(",
            "opd2404_sleep_blocker_list_init(",
            "opd2404_sleep_blocker_list_add(",
            "opd2404_sleep_blocker_list_format(",
            "opd2404_sleep_blocker_log_init(",
            "opd2404_sleep_blocker_log_step(",
            "opd2404_sleep_blocker_log_reset(",
            "api_error:IOPMCopyAssertionsStatus",
            "NoDisplaySleepAssertion",
            "%{public}s",
        ):
            self.assertIn(required, src)

        # Preserve fail-closed return true when IOPMCopyAssertionsStatus fails
        fn_start = src.index("static bool has_sleep_blocking_assertion(")
        fn_end = src.index("\nstatic void log_sleep_blocker_state(", fn_start)
        fn_body = src[fn_start:fn_end]
        err_block = fn_body[fn_body.index("if (IOPMCopyAssertionsStatus"):fn_body.index("NSDictionary *dict")]
        self.assertIn("return true;", err_block)

        # macOS behavior reference: NEVER force-kill processes or forcibly release user assertions
        for forbidden in ("kill(", "IOPMAssertionRelease(", "IOPMAssertionSetProperty(", "SIGKILL", "pkill", "killall"):
            self.assertNotIn(forbidden, src)

        # Ensure default auto_sleep=0 still observes blockers while display is asleep without fast timer
        poll_start = src.index("static void poll_auto_sleep_guard(")
        poll_end = src.index("\nstatic void refresh_perf_profile_config(", poll_start)
        poll_body = src[poll_start:poll_end]
        self.assertIn("if (!gAutoSleepDelaySec)", poll_body)
        self.assertIn("evaluate_auto_sleep_guard(allowTimer, true, false, false);", poll_body)

    @unittest.skipUnless(SH and os.name != "nt", "POSIX sh required")
    def test_pad_diag_issue92_pmset_and_sleep_counters(self):
        subprocess.run([SH, "-n", str(DIAG_SH)], check=True)
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            mock_sysctl = tmp_path / "sysctl"
            mock_pmset = tmp_path / "pmset"
            sleep_file = tmp_path / "sleep_status.txt"
            pmset_file = tmp_path / "pmset.txt"
            sleep_file.write_text(SLEEP_STATUS_FIXTURE, encoding="utf-8", newline="\n")
            pmset_file.write_text(ISSUE92_PMSET_FIXTURE, encoding="utf-8", newline="\n")

            _write_exec(
                mock_sysctl,
                f'''#!/bin/sh
case "$2" in
  hw.opd2404_panel_hz) echo 144 ;;
  hw.opd2404_charge_policy_status) echo 'limit=80% suspended=0' ;;
  hw.opd2404_thermal_status) echo 'd0=40.0/50.0' ;;
  hw.opd2404_cpufreq_status) echo 'mode=4' ;;
  hw.opd2404_touch_rotation) echo 0 ;;
  hw.opd2404_night_shift_kelvin) echo 3800 ;;
  hw.opd2404_pen_status) echo 'attached=1 battery=90' ;;
  hw.opd2404_crashlog_status) echo 'state=clean' ;;
  hw.opd2404_sleep_status) cat '{sleep_file}' ;;
  hw.opd2404_display_sleep) echo 1 ;;
  hw.opd2404_lpm) echo 0 ;;
  hw.opd2404_keepawake) echo 0 ;;
  hw.opd2404_usb_status) echo '  xhci: fault=0 devs=0(none)' ;;
  hw.opd2404_dp_status) echo 'OPD2404 dp: stage=0  dpu: on=0  ext: conn=0' ;;
  *) exit 1 ;;
esac
''',
            )
            _write_exec(
                mock_pmset,
                f'''#!/bin/sh
if [ "$1" = "-g" ] && [ "$2" = "assertions" ]; then
  cat '{pmset_file}'
  exit 0
fi
exit 1
''',
            )

            env = dict(os.environ)
            env["PAD_DIAG_SYSCTL_BIN"] = str(mock_sysctl)
            env["PAD_DIAG_DEFAULTS_BIN"] = "/bin/false"
            env["PAD_DIAG_PMSET_BIN"] = str(mock_pmset)

            # 1. --json mode
            res_json = subprocess.run([SH, str(DIAG_SH), "--json"], env=env, capture_output=True, text=True, check=True)
            data = json.loads(res_json.stdout)
            self.assertEqual(data["sleep_assertion_flags"], "PreventUserIdleSystemSleep=1")
            self.assertEqual(
                data["sleep_blockers"],
                'caffeinate[742]:PreventUserIdleSystemSleep("caffeinate command-line tool"); '
                'coreaudiod[182]:PreventUserIdleSystemSleep("EQMOutputCapture",for_pid=612)',
            )
            self.assertNotIn("WindowServer", data["sleep_blockers"])
            self.assertNotIn("testuser", res_json.stdout)
            self.assertEqual(data["sleep_kernel_assertions"], "0x104=USB,MAGICWAKE")
            self.assertEqual(data["idle_sleep_preventers"], "IODisplayWrangler")
            self.assertIn("will_sleep=12", data["sleep_counters"])
            self.assertIn("has_woken=12", data["sleep_counters"])
            self.assertIn("spur_usb=2", data["sleep_counters"])
            self.assertIn("usb_glitch=3", data["sleep_counters"])
            self.assertIn("asleep_ms=420000", data["sleep_counters"])
            self.assertIn("aosd(cnt=10,acc_ms=400000)", data["sleep_counters"])
            self.assertIn("veto=0", data["sleep_counters"])
            self.assertEqual(data["power_status"], "display_sleep=1 lpm=0 keepawake=0 usb_host_devs=0 dp_active=0")

            # 2. Human-readable text mode
            res_txt = subprocess.run([SH, str(DIAG_SH)], env=env, capture_output=True, text=True, check=True)
            self.assertIn("Sleep Counters:      will_sleep=12", res_txt.stdout)
            self.assertIn("Power Status:        display_sleep=1 lpm=0 keepawake=0 usb_host_devs=0 dp_active=0", res_txt.stdout)
            self.assertIn("Sleep Assertions:    PreventUserIdleSystemSleep=1", res_txt.stdout)
            self.assertIn('coreaudiod[182]:PreventUserIdleSystemSleep("EQMOutputCapture",for_pid=612)', res_txt.stdout)
            self.assertIn('caffeinate[742]:PreventUserIdleSystemSleep("caffeinate command-line tool")', res_txt.stdout)
            self.assertIn("Kernel Assertions:   0x104=USB,MAGICWAKE", res_txt.stdout)
            self.assertIn("Idle Preventers:     IODisplayWrangler", res_txt.stdout)

            # 3. --check mode preserves 8/8 summary while showing sleep telemetry
            res_chk = subprocess.run([SH, str(DIAG_SH), "--check"], env=env, capture_output=True, text=True, check=True)
            self.assertIn("Summary: ready=8/8", res_chk.stdout)
            self.assertIn("Sleep Counters:  will_sleep=12", res_chk.stdout)
            self.assertIn("EQMOutputCapture", res_chk.stdout)

            # 4. Direct hw.opd2404_power_status takes precedence when exposed by kernel
            mock_sysctl_pwr = tmp_path / "sysctl_pwr"
            _write_exec(
                mock_sysctl_pwr,
                '#!/bin/sh\n'
                'case "$2" in\n'
                '  hw.opd2404_power_status) echo "state=s0ix lpm=1 serial=TESTSN0001234" ;;\n'
                '  *) exit 1 ;;\n'
                'esac\n',
            )
            env_pwr = dict(env)
            env_pwr["PAD_DIAG_SYSCTL_BIN"] = str(mock_sysctl_pwr)
            res_pwr = subprocess.run([SH, str(DIAG_SH), "--json"], env=env_pwr, capture_output=True, text=True, check=True)
            pwr_data = json.loads(res_pwr.stdout)
            self.assertEqual(pwr_data["power_status"], "state=s0ix lpm=1 serial=<redacted>")
            self.assertNotIn("TESTSN0001234", res_pwr.stdout)

    @unittest.skipUnless(SH and os.name != "nt", "POSIX sh required")
    def test_pad_diag_pmset_edge_cases(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            mock_pmset = tmp_path / "pmset"
            pmset_file = tmp_path / "pmset.txt"
            _write_exec(
                mock_pmset,
                f'#!/bin/sh\ncat "{pmset_file}"\n',
            )
            base_env = dict(os.environ)
            base_env["PAD_DIAG_SYSCTL_BIN"] = "/bin/false"
            base_env["PAD_DIAG_DEFAULTS_BIN"] = "/bin/false"
            base_env["PAD_DIAG_PMSET_BIN"] = str(mock_pmset)

            # Case A: Clean idle (no blocking assertions)
            pmset_file.write_text(CLEAN_IDLE_PMSET_FIXTURE, encoding="utf-8", newline="\n")
            res = subprocess.run([SH, str(DIAG_SH), "--json"], env=base_env, capture_output=True, text=True, check=True)
            d = json.loads(res.stdout)
            self.assertEqual(d["sleep_assertion_flags"], "none")
            self.assertEqual(d["sleep_blockers"], "none")
            self.assertEqual(d["sleep_kernel_assertions"], "none")
            self.assertEqual(d["idle_sleep_preventers"], "-None-")

            # Case B: System-wide blocker flag set without listed PID line must not claim "none"
            pmset_file.write_text(
                "Assertion status system-wide:\n"
                "   PreventSystemSleep             1\n"
                "No kernel assertions.\n",
                encoding="utf-8",
                newline="\n",
            )
            res = subprocess.run([SH, str(DIAG_SH), "--json"], env=base_env, capture_output=True, text=True, check=True)
            d = json.loads(res.stdout)
            self.assertEqual(d["sleep_assertion_flags"], "PreventSystemSleep=1")
            self.assertEqual(d["sleep_blockers"], "system:PreventSystemSleep=1")

            # Case C: Overflow > 8 unique blockers (forward vs reverse permutation must yield identical top-8)
            header = ["Assertion status system-wide:", "   PreventSystemSleep             1", "Listed by owning process:"]
            entries = [
                f'   pid {200 + idx}(worker{idx:02d}): [0x1] 00:01:00 PreventSystemSleep named: "job_{idx:02d}"'
                for idx in range(1, 11)
            ]
            pmset_file.write_text("\n".join(header + entries) + "\n", encoding="utf-8", newline="\n")
            res_fwd = subprocess.run([SH, str(DIAG_SH), "--json"], env=base_env, capture_output=True, text=True, check=True)
            d_fwd = json.loads(res_fwd.stdout)
            pmset_file.write_text("\n".join(header + list(reversed(entries))) + "\n", encoding="utf-8", newline="\n")
            res_rev = subprocess.run([SH, str(DIAG_SH), "--json"], env=base_env, capture_output=True, text=True, check=True)
            d_rev = json.loads(res_rev.stdout)
            self.assertEqual(d_fwd["sleep_blockers"], d_rev["sleep_blockers"])
            self.assertIn("(+2 more)", d_fwd["sleep_blockers"])
            self.assertIn('worker01[201]:PreventSystemSleep("job_01")', d_fwd["sleep_blockers"])
            self.assertIn('worker08[208]:PreventSystemSleep("job_08")', d_fwd["sleep_blockers"])
            self.assertNotIn("worker09", d_fwd["sleep_blockers"])
            self.assertNotIn("worker10", d_fwd["sleep_blockers"])

            # Case D: Nested parentheses in macOS process names + NoDisplaySleepAssertion alias
            pmset_file.write_text(
                "Assertion status system-wide:\n"
                "   PreventUserIdleSystemSleep     1\n"
                "   PreventUserIdleDisplaySleep    1\n"
                "Listed by owning process:\n"
                '   pid 412(Google Chrome Helper (Renderer)): [0x0000123400018123] 00:05:12 PreventUserIdleSystemSleep named: "Playing video"\n'
                '   pid 518(Code Helper (GPU)): [0x0000123400018200] 00:02:00 NoDisplaySleepAssertion named: "WebGL canvas"\n'
                "No kernel assertions.\n",
                encoding="utf-8",
                newline="\n",
            )
            res = subprocess.run([SH, str(DIAG_SH), "--json"], env=base_env, capture_output=True, text=True, check=True)
            d = json.loads(res.stdout)
            self.assertEqual(
                d["sleep_assertion_flags"],
                "PreventUserIdleSystemSleep=1,PreventUserIdleDisplaySleep=1",
            )
            self.assertEqual(
                d["sleep_blockers"],
                'Code Helper (GPU)[518]:NoDisplaySleepAssertion("WebGL canvas"); '
                'Google Chrome Helper (Renderer)[412]:PreventUserIdleSystemSleep("Playing video")',
            )

            # Case E: pmset unavailable
            env_fail = dict(base_env)
            env_fail["PAD_DIAG_PMSET_BIN"] = "/bin/false"
            res = subprocess.run([SH, str(DIAG_SH), "--json"], env=env_fail, capture_output=True, text=True, check=True)
            d = json.loads(res.stdout)
            for key in ("sleep_assertion_flags", "sleep_blockers", "sleep_kernel_assertions", "idle_sleep_preventers"):
                self.assertEqual(d[key], "unavailable")

    @unittest.skipUnless(SH and os.name != "nt", "POSIX sh required")
    def test_pad_diag_strict_privacy_redaction_across_awk_impls(self):
        awk_bins = []
        for candidate in ("awk", "gawk", "mawk"):
            found = shutil.which(candidate)
            if found and found not in awk_bins:
                awk_bins.append(found)
        self.assertTrue(awk_bins, "At least one awk implementation must exist")

        forbidden_secrets = (
            "testuser",
            "otheruser",
            "file.db",
            "secret.txt",
            "192.0.2.42",
            "198.51.100.7",
            "fe80::1a2b:3c4d",
            "2001:db8::42",
            "02:00:5E:10:20:30",
            "02-00-5e-aa-bb-cc",
            "550e8400-e29b-41d4-a716-446655440000",
            "tester@example.invalid",
            "TESTSN0001234",
            "DEMO9876",
        )

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            pmset_file = tmp_path / "hostile_pmset.txt"
            pmset_file.write_text(HOSTILE_PRIVACY_PMSET_FIXTURE, encoding="utf-8", newline="\n")
            mock_pmset = tmp_path / "pmset"
            _write_exec(mock_pmset, f'#!/bin/sh\ncat "{pmset_file}"\n')

            mock_sysctl = tmp_path / "sysctl"
            _write_exec(
                mock_sysctl,
                '#!/bin/sh\n'
                'case "$2" in\n'
                '  hw.opd2404_sleep_status) echo "OPD2404 sleep: will_sleep=4 has_woken=4 mac=02:00:5E:10:20:30 ip=192.0.2.42 /Users/testuser/log" ;;\n'
                '  hw.opd2404_power_status) echo "power: serial=TESTSN0001234 email=tester@example.invalid uuid=550e8400-e29b-41d4-a716-446655440000" ;;\n'
                '  *) exit 1 ;;\n'
                'esac\n',
            )

            for idx, awk_path in enumerate(awk_bins):
                shim_dir = tmp_path / f"shim_{idx}"
                shim_dir.mkdir()
                (shim_dir / "awk").symlink_to(awk_path)

                env = dict(os.environ)
                env["PATH"] = f"{shim_dir}:{env.get('PATH', '')}"
                env["PAD_DIAG_SYSCTL_BIN"] = str(mock_sysctl)
                env["PAD_DIAG_DEFAULTS_BIN"] = "/bin/false"
                env["PAD_DIAG_PMSET_BIN"] = str(mock_pmset)

                for args in (["--json"], []):
                    res = subprocess.run([SH, str(DIAG_SH), *args], env=env, capture_output=True, text=True, check=True)
                    for secret in forbidden_secrets:
                        self.assertNotIn(
                            secret,
                            res.stdout,
                            f"Privacy leak of {secret!r} under awk={awk_path} args={args}: {res.stdout}",
                        )
                    self.assertIn("EQMOutputCapture", res.stdout)
                    if args == ["--json"]:
                        data = json.loads(res.stdout)
                        self.assertIn("/Users/<redacted>", data["sleep_blockers"])
                        self.assertIn("<ip>", data["sleep_blockers"])
                        self.assertIn("<mac>", data["sleep_blockers"])
                        self.assertIn("<uuid>", data["sleep_blockers"])
                        self.assertIn("<email>", data["sleep_blockers"])
                        self.assertIn("serial=<redacted>", data["sleep_blockers"])
                        self.assertEqual(data["sleep_counters"], "will_sleep=4 has_woken=4")
                        self.assertIn("<mac>", data["sleep_kernel_assertions"])
                        self.assertIn("<ip>", data["sleep_kernel_assertions"])
                        self.assertIn("/Users/<redacted>", data["idle_sleep_preventers"])
                        self.assertIn("<ip>", data["idle_sleep_preventers"])


if __name__ == "__main__":
    unittest.main()
