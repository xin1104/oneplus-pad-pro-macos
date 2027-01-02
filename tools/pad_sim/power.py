# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Candidate sequencing only. Model completion and notification separately from MMIO."""
from collections import Counter
from itertools import permutations, product


def usb(events, defer):
    clocks = False
    pending = None
    generation = applied = 0
    early = ack = 0
    writes = []

    def update(gen):
        nonlocal applied, early
        if not clocks:
            early += 1
            return
        if gen > applied:
            writes.append(gen)
            applied = gen

    for event in events:
        if event == "resume":
            clocks = True
            if pending is not None:
                update(pending)
                pending = None
        elif event in ("notify1", "notify2", "notify3"):
            ack += 1
            gen = int(event[-1])
            if gen > generation:
                generation = gen
                if clocks or not defer:
                    update(gen)
                else:
                    pending = gen
        elif event == "rescan":
            # The third state is available by hardware re-read even if its notification was lost.
            if not clocks:
                raise ValueError("cannot rescan before controller resume")
            generation = 3
            update(generation)
        else:
            raise ValueError(event)
    return dict(early=early, acks=ack, writes=writes, pending=pending)


def simulate():
    totals = Counter()
    for missing in (False, True):
        names = ["notify1", "notify2", "resume", "rescan"]
        if not missing:
            names.append("notify3")
        for events in permutations(names):
            if events.index("resume") > events.index("rescan"):
                continue
            before, after = usb(events, False), usb(events, True)
            totals["orders"] += 1
            totals["eager_early_orders"] += int(before["early"] > 0)
            totals["guarded_early_orders"] += int(after["early"] > 0)
            if (after["acks"] != len(names)-2 or after["pending"] is not None or
                    not after["writes"] or after["writes"][-1] != 3 or
                    after["writes"] != sorted(set(after["writes"]))):
                raise AssertionError(events)
    # Model asynchronous stop completions. Stop audio before freezing GLINK.
    # Timestamp units are artificial milliseconds; no hardware deadline inferred.
    for camera, audio, gpu, usb_busy, cancel in product((0, 80, 550, None), (0, 450, None),
                                                       (0, 200, None), (False,True), (False,True)):
        attempted = []
        ready = []
        totals["stop_cases"] += 1
        for name, delay in (("camera",camera),("audio",audio),("gpu",gpu),
                            ("usb",None if usb_busy else 0),("glink",0)):
            attempted.append(name)
            if delay is None or delay > 500:
                break
            ready.append(name)
        if len(ready) == 5 and not cancel:
            totals["admitted"] += 1
        else:
            totals["veto_or_cancel"] += 1
        # Even a failed GPU request can leave its request bit set.
        pending = set(attempted)
        for name in reversed(attempted):
            if name == "audio" and "glink" in pending:
                raise AssertionError("GLINK not resumed before audio")
            pending.remove(name)
        totals["rollback_residue"] += len(pending)
    return totals
