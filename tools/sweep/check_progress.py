#!/usr/bin/env python3
"""Check retained boot-sweep records for stalls against a reference sweep.

    check_progress.py --reference REFERENCE_DIR RUN_DIR

Applies the sweep's progress rule (verdicts.progress) to every passing run in
RUN_DIR that has a passing run of the same ROM and input pattern in
REFERENCE_DIR. No emulator is involved: both directories hold record.json
files from tools/sweep/run.py. Exit status: 0 when nothing stalled, 1 when a
run stalled, 2 when no run could be compared.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import run  # noqa: E402
import verdicts  # noqa: E402


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("run", type=Path, help="result directory to check")
    parser.add_argument("--reference", type=Path, required=True, help="result directory of the reference sweep")
    args = parser.parse_args(argv)
    reference = run.passing_runs(args.reference)
    compared = unknown = 0
    stalled = []
    # Runs with another verdict already failed mechanically.
    for key, record in sorted(run.passing_runs(args.run).items(), key=lambda item: item[1]["rom"]["name"]):
        if key not in reference:
            continue
        result = verdicts.progress(record["captures"], reference[key]["captures"])
        if result["progress"] == "unknown":
            unknown += 1
            continue
        compared += 1
        if result["progress"] == "stalled":
            stalled.append((record["rom"]["name"], result))
    for name, result in stalled:
        changes, missed = result["scene_change_frames"], result["missed_scene_change_frames"]
        print(f"stalled: {name}: last scene change at frame {changes[-1] if changes else '-'}; "
              f"the reference changed scene at {', '.join(map(str, missed))}")
    print(f"[progress] {compared} compared, {len(stalled)} stalled, {unknown} not comparable")
    if stalled:
        return 1
    return 0 if compared else 2


if __name__ == "__main__":
    sys.exit(main())
