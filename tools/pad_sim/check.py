#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline regression suite, sanitizer passes, and counterfactual checks, without editing production files."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "tests"))
from tools.pad_sim import native
from tools.pad_sim.run import run_all
from test_pad_sim import NativeProbes

OUT = ROOT / "out/pad-sim/regression"
SUITES = (
    "pad_sim power_lpm_and_sleep_guard pad_power_watchdog usb_4lane_dp_utmi_clk "
    "usb_ucsi_recovery_and_altmode "
    "dp_edid_recovery dp_source_split_dpu "
    "pad_awdl_airdrop media_playback camera_frame_ownership "
    "pad_audio_quiet pad_camera_power "
    "pad_scanout_fence pad_gpu_dcvs display_mode_contract usb_host_vbus_otg "
    "power_sleep_2w_and_svooc wave5_kernel_charge_crashlog_lifecycle "
    "wave6_kernel_pen_audio_hardening "
    "native_wifi_menu_and_sleep pogo_release thermal_missing "
    "m1_live_port ufs_marker_read "
    "s2idle_stage1 s2idle_m2_m3 sleep_trace wifi_wow_probe "
    "install_interruption caihong_status_bento py39_toml_compat"
).split()

GATED_SUITE_REASONS = {
    "a750_vote_ack": "requires pinned sources/UniXNU/kits/AdrenoFirmware checkout",
    "install_guardrails": "requires optional Python cryptography package for root-policy signature check",
    "native_metal_patches": "requires sources/UniXNU checkout and Metal build inputs",
    "pad_ufs_recover": "threaded harness requires generated out/build/**/ShengUfs/RootCommands.h (run test_sequence directly)",
    "upstream_pins_and_gpu_provenance": "requires pinned sources/UniXNU checkout and GPU artifact pins",
    "wifi_reconnect_and_scan": "one subtest requires sources/UniXNU Wi-Fi checkout",
}

# Each variant deliberately changes a guarded production invariant. Require the
# Python characterization to detect it as a clean assertion failure (not crash/compile error).
VARIANTS = [
    ("sleep", "return padGpuResumeReady();", "return true;", "gpu_cancellation"),
    ("sleep", "if (root && !keepDark) {", "if (root && !keepDark && !gClientRestoreFailed) {", "glink_and_wake"),
    ("sleep", "if (!(a.w[2] & 0x40u)) w2 |= 0x80u;", "/* mutation: drop coalesced HPD low->high edge */", "glink_and_wake"),
    ("wifi", "    if (gMsiDbi && (!&opd2404_wifi_pcie_mmio_active || opd2404_wifi_pcie_mmio_active())) {\n"
             "        gMsiDbi[kMsiEnable0 / 4] = 0u;\n"
             "        gMsiDbi[kMsiMask0 / 4] = 0xffffffffu;\n"
             "        ;\n"
             "    }\n"
             "    return true;",
     "    if (gMsiDbi) {\n"
     "        gMsiDbi[kMsiEnable0 / 4] = 0u;\n"
     "        gMsiDbi[kMsiMask0 / 4] = 0xffffffffu;\n"
     "        ;\n"
     "    }\n"
     "    return true;", "wifi_msi_noc_and_gdsc_matrix"),
    ("wifi", "    if (__atomic_load_n(&gMsiInFlight, __ATOMIC_ACQUIRE) != 0u) {\n"
             "        return false;\n"
             "    }",
     "    /* mutation: ignore MSI drain timeout and keep writing DBI */", "wifi_msi_noc_and_gdsc_matrix"),
    ("wifi", "    if (&opd2404_wifi_pcie_mmio_active && !opd2404_wifi_pcie_mmio_active()) return false;\n"
             "    // Clear any stale MSI status bits",
     "    /* mutation: skip clock-gate check in msiArmForWowWake */\n"
     "    // Clear any stale MSI status bits", "wifi_msi_noc_and_gdsc_matrix"),
    ("wifi", "    if (&opd2404_wifi_pcie_mmio_active && !opd2404_wifi_pcie_mmio_active()) return false;\n"
             "    const uint32_t status = gMsiDbi[kMsiStatus0 / 4];",
     "    /* mutation: skip clock-gate check in opd2404_wifi_wow_check_and_clear_msi */\n"
     "    const uint32_t status = gMsiDbi[kMsiStatus0 / 4];", "wifi_msi_noc_and_gdsc_matrix"),
    ("wifi", "if (gMsiLineAttached && armcpu_spi_mask) {\n        (void)armcpu_spi_mask(32u + kMsiSpi, true);\n    }",
     "/* mutation: skip SPI mask before DBI write */", "wifi_msi_noc_and_gdsc_matrix"),
    ("awdl", "const bool claimed = f != nullptr;", "const bool claimed = gRxOpen;",
     "reassembly_and_queue_capacity"),
    ("dp", "gAudio.dpDone++;", "if (a.token != 102) gAudio.dpDone++;", "dp_mode_change_and_completion"),
    ("camera", "if (qr.newSession) frameOff = kUvcFrameBytes;",
     "/* mutation: carry a previous pipe's partial frame */",
     "staleness_and_partial_frames"),
]


def variant(case):
    name, before, after, method = case
    src = native.render(name)
    if src.count(before) != 1:
        raise ValueError(f"ambiguous fragment ({src.count(before)} hits): {name}")
    data = native.run(name, source=src.replace(before, after))
    probe = NativeProbes("test_" + method)
    probe.result = {name: data}
    result = unittest.TestResult()
    probe.run(result)
    if result.errors or len(result.failures) != 1:
        raise RuntimeError(f"{name} mutation was not detected cleanly by {method}: "
                           f"errors={len(result.errors)} failures={len(result.failures)}")
    return dict(name=name, case=method, detected=True, before=before, after=after)


def suite(name):
    label = "pad_sim" if name.startswith("repeat-") else name
    env = os.environ.copy()
    env.setdefault("UNIXNU_NATIVE_METAL", str(ROOT / "out/driver/NativeMetal"))
    cmd = [sys.executable, "-B", "-m", "unittest", "discover", "-s", "tests", "-p", f"test_{label}.py", "-v"]
    p = subprocess.run(cmd, cwd=ROOT, env=env, text=True, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=150)
    (OUT / (name + ".log")).write_text(p.stdout)
    count = re.search(r"Ran (\d+) tests?", p.stdout)
    return dict(name=name, count=int(count[1]) if count else 0, returncode=p.returncode,
                skipped="skipped" in p.stdout)


def build_discovery_manifest():
    discovered = sorted(p.stem[len("test_"):] for p in (ROOT / "tests").glob("test_*.py"))
    included_set = set(SUITES)
    gated = {name: GATED_SUITE_REASONS[name] for name in discovered if name in GATED_SUITE_REASONS}
    others = [name for name in discovered if name not in included_set and name not in gated]
    return dict(
        total_discovered=len(discovered),
        included_fast=list(SUITES),
        gated_by_env_or_artifact=gated,
        other_suites=others,
    )


def run_sanitizers():
    asan = run_all(sanitize=True)
    for method in (
        "test_aggregate_and_sleep_tables",
        "test_gpu_cancellation",
        "test_readback_detects_silent_write_loss",
        "test_glink_and_wake",
        "test_reassembly_and_queue_capacity",
        "test_dp_mode_change_and_completion",
        "test_wifi_msi_noc_and_gdsc_matrix",
        "test_staleness_and_partial_frames",
    ):
        probe = NativeProbes(method)
        probe.result = asan
        res = unittest.TestResult()
        probe.run(res)
        if res.errors or res.failures:
            raise RuntimeError(f"ASan/UBSan probe failed: {method}: {res.errors} {res.failures}")

    tsan_wifi = native.run("wifi", sanitize="tsan")
    probe = NativeProbes("test_wifi_msi_noc_and_gdsc_matrix")
    probe.result = {"wifi": tsan_wifi}
    res = unittest.TestResult()
    probe.run(res)
    if res.errors or res.failures:
        raise RuntimeError(f"TSan wifi probe failed: {res.errors} {res.failures}")
    return dict(asan_probes=8, tsan_wifi=tsan_wifi)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "manifest.json").write_text(json.dumps(build_discovery_manifest(), indent=2) + "\n")
    with ThreadPoolExecutor(max_workers=6) as pool:
        rows = list(pool.map(suite, SUITES))
        (OUT / "regression.json").write_text(json.dumps(rows, indent=2) + "\n")
        if any(r["returncode"] or r["skipped"] or not r["count"] for r in rows):
            raise RuntimeError(f"Inspect {OUT}/regression.json")
        print(sum(r["count"] for r in rows), "tests passed across", len(rows), "suites")

        variants = list(pool.map(variant, VARIANTS))
        (OUT / "mutation.json").write_text(json.dumps(variants, indent=2) + "\n")
        print(len(variants), "counterfactuals detected")

    san = run_sanitizers()
    (OUT / "sanitizers.json").write_text(json.dumps(san, indent=2) + "\n")
    print(san["asan_probes"], "ASan/UBSan probes + 1 TSan Wi-Fi concurrency storm passed")

    for i in range(1, 6):
        row = suite(f"repeat-{i}")
        if row["returncode"] or row["skipped"] or row["count"] != rows[0]["count"]:
            raise RuntimeError(row)
    print("5 repeats passed")


if __name__ == "__main__":
    main()
