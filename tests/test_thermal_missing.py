# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay TSENS publications through the production mTPL code on the host."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


PACKAGE = Path(__file__).resolve().parents[1] / "package"
NONE = -(1 << 31)
COOL = 42000
GROUPS = ("d0", "d1", "d2", "d3", "gpu")
CPU_TRIPS = ((90000, 2000), (95000, 2000), (110000, 1000))
GPU_TRIPS = ((85000, 1000), (90000, 1000), (110000, 1000))

STUBS = r"""
#include <cstdio>
#include "PadThermal.h"
using IOLock = int;
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
uint64_t now;
uint64_t mach_absolute_time() { return now; }
volatile uint32_t opd2404_thermal_stage, opd2404_thermal_samples;
volatile int32_t opd2404_thermal_now[PAD_THERMAL_GROUPS];
void opd2404_thermal_sample() {} // The fixture controls publication and sequence.
"""

DRIVER = r"""
int main() {
    gState = 1;
    gMinIntervalAbs = kMinIntervalNs;
    unsigned stage, seq;
    int d0, d1, d2, d3, gpu;
    while (scanf("%u%u%d%d%d%d%d", &stage, &seq, &d0, &d1, &d2, &d3, &gpu) == 7) {
        now += 1000000000;
        opd2404_thermal_stage = stage;
        opd2404_thermal_samples = seq;
        opd2404_thermal_now[PAD_TG_CPU_D0] = d0;
        opd2404_thermal_now[PAD_TG_CPU_D1] = d1;
        opd2404_thermal_now[PAD_TG_CPU_D2] = d2;
        opd2404_thermal_now[PAD_TG_CPU_D3] = d3;
        opd2404_thermal_now[PAD_TG_GPU] = gpu;
        unsigned level = computeLevelLocked();
        char report[512]{};
        opd2404_thermal_level_report(report, sizeof(report));
        printf("%u %s", level, report);
    }
}
"""


def sample(seq, stage=2, **values):
    return (stage, seq, *(values.get(group, COOL) for group in GROUPS))


class ThermalMissingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "thermal"
        source = (PACKAGE / "PadThermalLevel.cpp").read_text(encoding="utf-8")
        policy = source[source.index("namespace {"):source.index("void noteReadLocked")]
        report = source[source.index('extern "C" unsigned opd2404_thermal_level_report'):]
        src = cls.exe.with_suffix(".cpp")
        src.write_text(STUBS + policy + "}\n" + report + DRIVER, encoding="utf-8")
        subprocess.run([
            *shlex.split(os.environ.get("CXX", "c++")), "-std=c++17",
            *shlex.split(os.environ.get("CXXFLAGS", "")),
            "-I", str(PACKAGE), str(src), "-o", str(cls.exe),
        ], check=True)

    def replay(self, rows, expected):
        data = "".join(" ".join(map(str, row)) + "\n" for row in rows)
        output = subprocess.run([str(self.exe)], input=data, text=True,
                                stdout=subprocess.PIPE, check=True).stdout.splitlines()
        self.assertEqual([int(line.split()[0]) for line in output], expected)
        return output

    def test_trip_boundaries_across_gaps(self):
        for group in GROUPS:
            trips = GPU_TRIPS if group == "gpu" else CPU_TRIPS
            for level, (hot, hyst) in enumerate(trips, 1):
                for gap in ("stalled", "missing"):
                    with self.subTest(group=group, level=level, gap=gap):
                        def row(seq, mc):
                            return sample(seq, **{group: mc})

                        rows = [row(1, hot - 1), row(2, hot)]
                        if gap == "stalled":
                            rows += [row(2, hot)] * 3
                        else:
                            rows += [row(seq, NONE) for seq in (3, 4, 5)]
                        rows += [row(6, hot - hyst), row(7, hot - hyst - 1), row(8, COOL)]
                        self.replay(rows, [level - 1] + [level] * 5 + [level - 1, 0])

    def test_missing_group_and_independent_hot_group(self):
        self.replay([
            sample(1, gpu=92000, d0=91000),
            sample(2, gpu=NONE, d0=91000),
            sample(3, gpu=NONE, d0=110000),
            sample(4, gpu=NONE),
            sample(5, gpu=89000),
            sample(6, gpu=88900),
            sample(7),
        ], [2, 2, 3, 2, 2, 1, 0])

    def test_ignore_unpublished_values_until_sequence_changes(self):
        self.replay([
            sample(0xffffffff, gpu=92000), sample(0xffffffff),
            sample(0xffffffff, gpu=110000), sample(0, gpu=89000), sample(1),
        ], [2, 2, 2, 2, 0])

    def test_cold_start_and_unavailable_sampler(self):
        missing = dict.fromkeys(GROUPS, NONE)
        self.replay([
            sample(0, stage=1, gpu=110000), sample(1, **missing),
            sample(2, d1=95000), sample(3, stage=1), sample(3, d1=93000), sample(4),
        ], [0, 0, 2, 2, 2, 0])

    def test_prolonged_loss_and_recovery(self):
        rows = [sample(1, gpu=92000)] * 101
        rows += [sample(seq, gpu=NONE) for seq in range(2, 102)]
        rows += [sample(102, gpu=89000), sample(103)]
        reports = self.replay(rows, [2] * 202 + [0])
        self.assertIn("stale=98 ", reports[100])
        self.assertIn("chg=2 ", reports[-1])

    def test_report_distinguishes_unknown_held_and_current_inputs(self):
        reports = self.replay([
            sample(1, gpu=NONE), sample(2), sample(3, gpu=NONE), sample(3), sample(4),
        ], [0] * 5)
        for report, masks in zip(reports, ("f/f", "1f/1f", "f/1f", "0/1f", "1f/1f")):
            self.assertIn("fresh/known=" + masks, report)


if __name__ == "__main__":
    unittest.main()
