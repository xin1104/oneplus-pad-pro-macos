#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run host-only OPD2404 probes. No device access, no modification of kernel or plugin."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from hashlib import sha256
import json
from pathlib import Path
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
if __name__ == "__main__":
    sys.path.insert(0, str(ROOT))

from tools.pad_sim import display, native, power


def run_all(sanitize=False, history=None):
    fragments = {key: native.render(key) for key in ("sleep", "awdl", "dp", "camera", "wifi")}
    work = {key: (native.run, key, sanitize, src) for key, src in fragments.items()}
    work.update(display_model=(display.synthetic,), power_model=(power.simulate,))
    if history is not None:
        work["history"] = (display.history, history)
    result = {"sanitized_native": sanitize, "device_access": False}
    with ThreadPoolExecutor(max_workers=len(work)) as pool:
        tasks = {pool.submit(fn, *args): key for key, (fn, *args) in work.items()}
        for job in as_completed(tasks):
            result[tasks[job]] = job.result()
    result["fragments_sha256"] = {key: sha256(src.encode()).hexdigest() for key, src in fragments.items()}
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--history", type=Path, help="out/pacing-live/runs from Jan 1, plus local NativeMetal")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()
    result = run_all(args.sanitize, args.history)
    text = json.dumps(result, sort_keys=True, indent=2) + "\n"
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(mode="w", dir=args.json.parent, delete=False) as f:
            f.write(text)
        Path(f.name).replace(args.json)
        print(args.json)
    else:
        print(text, end="")


if __name__ == "__main__":
    main()
