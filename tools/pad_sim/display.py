# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Separate application, compositor callback, and DP clocks. Never synthesize CPU IDs for a capture."""
from collections import Counter
import csv
import hashlib
import json
import math
from pathlib import Path
import re
import tempfile


def trace_stats(text):
    """Decode one diagnostic snapshot. Execution contexts are not process identities."""
    lines = text.splitlines()
    match = re.fullmatch(r"DPU1 ns (\d+) (\d+)", lines[0] if lines else "")
    if not match:
        raise ValueError("missing DPU1 trace or busy export")
    end, dropped = map(int, match.groups())
    overwritten = max(0, end - 128)
    previous = overwritten
    stages, frames, dp_frames, last = Counter(), {}, {}, {}
    changes, gaps, edges = [], 0, []
    for line in lines[1:]:
        row = re.fullmatch(r"(\d+) (\d+) (plan|query|ready|submit|latch|finish|panel_irq|dp_irq|notify|dp_query|dp_ready|dp_submit|dp_latch|dp_reject|dp_cancel) "
                           r"(\d+) (\d+) (\d+) ([KU-])", line)
        if not row:
            raise ValueError("invalid DPU1 event")
        seq, ns, frame, thread, cpu = map(int, row.group(1, 2, 4, 5, 6))
        stage, context = row[3], row[7]
        irq = stage.endswith("_irq")
        if (not previous < seq <= end or cpu not in (*range(8), 255)
                or irq != (frame == 0) or (irq and context != "-") or (thread and context == "-")):
            raise ValueError("invalid DPU1 identity or sequence")
        if seq != previous + 1:
            gaps += seq - previous - 1
            last.clear()
        previous = seq
        stages[stage] += 1
        if irq:
            edges.append(dict(seq=seq, stage=stage, ns=ns, cpu=cpu))
            continue
        external = stage.startswith("dp_")
        events = (dp_frames if external else frames).setdefault(frame, [])
        events.append(dict(seq=seq, stage=stage, ns=ns, thread=thread, cpu=cpu, context=context))
        if not thread or cpu == 255:
            last.pop(thread, None)
            continue
        if thread in last:
            old_ns, old_cpu, old_frame, old_external = last[thread]
            if old_ns < ns and old_cpu != cpu:
                changes.append(dict(thread=thread, first_frame=old_frame, frame=frame,
                                    from_cpu=old_cpu, to_cpu=cpu, elapsed_ns=ns-old_ns,
                                    from_dp=old_external, to_dp=external))
        last[thread] = ns, cpu, frame, external
    return dict(stages=stages, dropped=dropped, overwritten=overwritten,
                export_gaps=gaps + end - previous, frames=frames, dp_frames=dp_frames, irq_edges=edges,
                dp_latched_frames=sum(any(e["stage"] == "dp_latch" for e in group) for group in dp_frames.values()),
                latched_frames=sum(any(e["stage"] == "latch" for e in group) for group in frames.values()),
                same_thread_cpu_changes=len(changes), changes=changes, compositor_identified=False)


def classify(frame):
    """First observed deadline crossing, using a shared monotonic clock for one frame."""
    if not frame.get("requested"):
        return "no_request" if frame.get("requested") is False else "unknown"
    keys = ("request", "start", "submit", "done", "handoff", "latch")
    if any(frame.get(k) is None for k in (*keys, "edge")):
        return "unknown"
    times = [frame[k] for k in keys]
    if any(not math.isfinite(t) or t < 0 for t in times + [frame["edge"]]) or times != sorted(times):
        raise ValueError("invalid frame timeline")
    for k, reason in zip(keys, ("app", "dispatch", "composition", "gpu", "handoff", "display")):
        if frame[k] > frame["edge"]:
            return reason
    return "on_time"


def synthetic():
    """Sensitivity experiment. Replay exactly the same CPU/GPU workload and change only core placement."""
    out = {}
    for cost in (0, 250, 500, 1000):
        by_policy = {}
        for policy in ("rotate", "pin", "guarded"):
            screens = {"panel": Counter(), "dp": Counter()}
            prev = None
            for i in range(1440):
                hot = 576 <= i < 864
                selected = (2 + (i % 3)) if hot else (2, 7, 3, 7)[i % 4]
                if policy == "pin" or (policy == "guarded" and not hot):
                    selected = 7
                migration = prev is not None and selected != prev
                prev = selected
                # Synthetic service times in microseconds. A hot X4 can be slower.
                submit = 500 + 4200 + (i*137 % 1600) + cost*migration + 1500*(hot and selected == 7)
                done = submit + 510
                panel = dict(requested=True, request=0, start=500, submit=submit, done=done,
                             handoff=done+150, latch=done+210, edge=1e6/144)
                p = screens["panel"]
                p[classify(panel)] += 1
                p["migrations"] += int(migration)
                p["hot_prime"] += int(hot and selected == 7)
            # Independent 60 Hz timeline. It tests classification, not resource contention.
            for i in range(600):
                dp = dict(requested=True, request=100, start=600, submit=6000, done=9000,
                          handoff=9200, latch=17000 if i % 100 == 0 else 10000, edge=1e6/60)
                screens["dp"][classify(dp)] += 1
            by_policy[policy] = screens
        out[str(cost)] = by_policy
    return out


def frame_stats(text):
    summary = re.search(r"^present hz=(\d+) frames=(\d+) .*errors=0$", text, re.M)
    if not summary:
        raise ValueError("missing successful present")
    hz, count = map(int, summary.groups())
    rows = []
    for line in text.splitlines():
        if not line.startswith("frame "):
            continue
        _, number, *values = line.split()
        values = list(map(float, values))
        if (int(number) != len(rows) or len(values) != 8 or
                not all(math.isfinite(x) and x >= 0 for x in values) or values[-1] <= 0):
            raise ValueError("invalid frame")
        rows.append(values)
    if len(rows) != count or count < 3 or hz not in (60, 90, 120, 144):
        raise ValueError("incomplete Rate.m trace")
    # Rate.m resets its clock at frame zero and waits for completion on the last frame.
    stats = Counter(files=1, intervals=count-2)
    for prev, row in zip(rows, rows[1:-1]):
        if row[-1] * hz > 1500:
            stats["long"] += 1
            stats["acquire_ge_80pct"] += int(row[1] >= row[-1]*.8)
            stats["previous_callback_over_period"] += int(prev[5]*hz > 1000)
            stats["previous_gpu_over_period"] += int(prev[6]*hz > 1000)
    return stats


def dual_stats(text):
    result = {}
    for block in text.split("=== S")[1:]:
        name = "S"+block.split("_")[0]
        rg = re.search(r"avg=([\d.]+) fps .*?>10\.5=(\d+).*?BefFQ\[CPU\]=(\d+), UntilFR\[GPU\]=(\d+)", block, re.S)
        if not rg or name in result:
            raise ValueError("invalid DPU scene")
        result[name] = dict(fps=float(rg[1]), long=int(rg[2]), before_fence=int(rg[3]), until_ready=int(rg[4]))
    if not {"S7","S11","S12"} <= result.keys():
        raise ValueError("missing dual-display scenes")
    dp = re.search(r"client_intervals_ms .*?gaps=(\d+)\npresent hz=60 frames=720 .*?errors=0", text)
    if not dp:
        raise ValueError("missing DP intervals")
    result["dp_over_25ms"] = int(dp[1])
    return result


def history(folder):
    from tools import pad_pacing_sim as sim
    folder = Path(folder)
    checksums = {}
    def read(path):
        content = path.read_bytes()
        checksums[str(path.relative_to(folder.parent))] = hashlib.sha256(content).hexdigest()
        return content.decode()
    receipt = json.loads(read(folder.parent/"confirmed-intervals.json"))
    records = {r["name"]:r for r in receipt}
    if len(records) != len(receipt):
        raise ValueError("duplicate generation record")
    by_type, all_runs, dual = {}, Counter(), {}
    for name, row in records.items():
        trial, kind = name.split("-", 1)
        if trial == "s08" or kind not in ("60","90","120","144","large","overdraw","both"):
            continue
        ack = read(folder/(trial+".ack"))
        match = re.search(r"PAD72C (\d+) lead=(\d+) retry=(\d+) guard=(\d+) trace=0", ack)
        if not match or not row["ok"] or row["changed"] or row["gen"] != int(row["expected"]) or int(match[1]) != row["gen"]:
            raise ValueError("unconfirmed settings for "+name)
        text = read(folder/(name+".log"))
        if "CONSOLE=unlocked" not in text or "mode=3840x2160@60Hz" not in text:
            raise ValueError("unverified display state for "+name)
        if kind == "both":
            dual[trial] = dict(knobs=list(map(int,match.groups()[1:])), **dual_stats(text))
        else:
            stat = frame_stats(text)
            by_type.setdefault(kind, Counter()).update(stat)
            all_runs.update(stat)
    if all_runs["files"] != 56 or len(dual) != 8:
        raise ValueError("incomplete foreground archive")
    counters = {}
    for lead in (500,750):
        rows = list(csv.DictReader(read(folder/f"long{lead}-long.csv").splitlines()))
        counters[str(lead)] = {key:int(rows[-1][key])-int(rows[0][key])
                               for key in ("us","frame","irq","valid","flip","retired","rejected")}
    traces = {}
    patch = sim.metal.NATIVE_PATCH_DIR / sim.PATCH
    pin = sim.metal.verify_locked_checkout("nativemetal", sim.DEFAULT_SOURCE)
    with tempfile.TemporaryDirectory() as tmp, sim.staged(sim.DEFAULT_SOURCE, patch) as tree:
        exe = sim.compile_host(tree, Path(tmp)/"hooks", Path(sim.__file__).with_suffix(".mm").read_text())
        for rate in (120,144):
            path = folder/f"trace-{rate}.log"
            read(path)
            gen = int(read(path.with_suffix(".id")))
            events, captured = sim.read_live(path, gen, 192)
            rows = sim.run_events(exe,144,events,(500,1.25,0))
            stats = sim.replay_stats(rows,captured,events)
            stats["observed_dp_changed"] = sum(i == 1 and g != w
                                               for (_,i,g,_), w in zip(rows,captured))
            if not stats["ok"] or stats["different_after_seed"] or not stats["panel_after_seed"] or stats["observed_dp_changed"]:
                raise ValueError(f"unexpected replay difference: {stats}")
            traces[str(rate)] = stats
    return dict(excluded=["s08-120","s08-144"], total=all_runs, groups=by_type, concurrent=dual,
                hardware=counters, hooks=traces, core_ids_available=False, sha256=checksums,
                native_pin=pin["commit"], hook_patch=sim.sha(patch))
