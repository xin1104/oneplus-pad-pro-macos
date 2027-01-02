#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the actual P-core rotation decision with a recording scheduler on the host."""
import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
if __name__ == "__main__":
    sys.path.insert(0, str(ROOT))

from tools.pad_sim import display


def rotation_source(root):
    source = (root / "package/PadCpuFreq.cpp").read_text()
    start = source.index("    uint64_t curRotPref =")
    state = source[start:source.index("    for (;;) {", start)]
    begin = source.index("        if (opd2404_sched_set_pcore_rotation &&", start)
    body = source[begin:source.index("        // CPU-side LLCC", begin)]
    return r"""
#include "PadCpuFreqPolicy.h"
#include <cstdio>
static bool dp;
static uint32_t dpCount;
static auto opd2404_ext_vblank_count = +[]() { return dpCount; };
static auto opd2404_dpu_rm_dp_active = +[]() { return dp; };
static uint32_t sampleCount, gRotChanges;
static uint32_t *sampleAddress = &sampleCount;
#define opd2404_thermal_samples (*sampleAddress)
static uint64_t gRotPrefMask, gRotMigMask, recordedPref, recordedMig;
static void record(uint64_t pref, uint64_t mig) {
    if ((pref & mig) || !pref) __builtin_trap();
    recordedPref = pref;
    recordedMig = mig;
}
static auto opd2404_sched_set_pcore_rotation = &record;
int main() {
    constexpr unsigned kDomains = 4;
    unsigned gDisplayPreference, dual, game, eco, ui, sleep, valid, poll = 0;
    unsigned long long ns, avgPBusy, d3Busy;
    int32_t domTempMc[4]{};
    uint32_t domEffCapKHz[4]{};
""" + state + r"""
    while (scanf("%u%llu%u%u%u%u%u%u%u%llu%llu%d%d%d%u%u%u",
            &gDisplayPreference, &ns, &dual, &game, &eco, &ui, &sleep, &valid,
            &opd2404_thermal_samples, &avgPBusy, &d3Busy,
            &domTempMc[1], &domTempMc[2], &domTempMc[3],
            &domEffCapKHz[1], &domEffCapKHz[2], &domEffCapKHz[3]) == 17) {
        dp = dual;
        if (dp && ((3u * (poll + 1)) / 5 != (3u * poll) / 5)) ++dpCount;
        ++poll;
        const unsigned displayLatchHz = ui ? 144 : 0;
        bool ready[] = {true, true, true, valid != 0};
        const bool activeGaming = game, ecoMode = eco, highRefreshUi = ui, dispAsleep = sleep;
        const bool framing = ui, uiDeadlineBoost = ui;
        ewmaBusy[3] = d3Busy;
""" + body + r"""
        if (recordedPref != gRotPrefMask || recordedMig != gRotMigMask) __builtin_trap();
        printf("%llu %llu\n", recordedPref, recordedMig);
    }
}
"""


def pressure():
    # Each tuple is one virtual 10 ms governor poll. The sample counter advances every 250 ms.
    rows = []
    def phase(name, n, *, dual=1, game=0, eco=0, ui=1, sleep=0, valid=1, avg=100, busy=200,
              t1=80000, t2=96000, t3=81000, cap2=1400000, fresh=True):
        for _ in range(n):
            sample = len(rows)//25+1 if fresh else rows[-1][1][7]
            rows.append((name, (10000000, dual, game, eco, ui, sleep, valid, sample,
                                avg, busy, t1, t2, t3, 2500000, cap2, 2600000)))
    phase("cool", 100, t2=78000, cap2=3200000)
    phase("hot_x4", 250)
    phase("hot_d3", 150, t3=94000)
    phase("both_cool", 300, t2=80000, cap2=3200000)
    for name, options in (("game", dict(game=1)), ("eco", dict(eco=1)), ("idle", dict(ui=0)),
                          ("sleep", dict(sleep=1)), ("single", dict(dual=0)), ("busy", dict(avg=350)),
                          ("d3_busy", dict(busy=600)), ("unknown", dict(t3=0)),
                          ("stale", dict(fresh=False)), ("unready", dict(valid=0))):
        phase("rearm", 250)
        phase(name, 100, **options)
    phase("recover", 300, t2=80000, cap2=3200000)
    return rows


def replay(root=ROOT):
    rows = pressure()
    code = rotation_source(root)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "rotation"
        subprocess.run(["c++", "-std=c++17", "-O2", "-I", root/"package", "-x", "c++",
                        "-", "-o", exe], input=code, text=True, check=True)
        def run(mode):
            data = "".join(" ".join(map(str, (mode, *args)))+"\n" for _, args in rows)
            output = subprocess.check_output([exe], input=data, text=True)
            result = [tuple(map(int, s.split())) for s in output.splitlines()]
            assert len(rows) == len(result)
            return result
        base, candidate = run(0), run(1)
        if base != run(2):
            raise ValueError("undocumented mode changed scheduler hints")
    phases = {}
    for (phase, _), old, new in zip(rows, base, candidate):
        stats = phases.setdefault(phase, Counter())
        stats["samples"] += 1
        stats["pref_changed"] += old[0] != new[0]
        stats["migration_mask_changed"] += old[1] != new[1]
        stats["preferred_cpu2"] += new[0] == 4
        stats["baseline_prime"] += old[0] == 128
        stats["candidate_prime"] += new[0] == 128
    digest = lambda obj: sha256(json.dumps(obj).encode()).hexdigest()
    return dict(samples=len(rows), input_sha256=digest(rows), default_sha256=digest(base),
                candidate_sha256=digest(candidate), phases=phases,
                rotation_sha256=sha256(code.encode()).hexdigest())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--history", type=Path)
    parser.add_argument("--trace", type=Path, help="one DPU1 frame-trace snapshot")
    args = parser.parse_args()
    result = {"rotation": replay(args.root)}
    if args.trace:
        result["trace"] = display.trace_stats(args.trace.read_text())
    if args.history:
        result["history"] = display.history(args.history)
    print(json.dumps(result, sort_keys=True, indent=2))
