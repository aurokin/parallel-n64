#!/usr/bin/env python3
"""Find games that stopped: no new picture for the last seconds of a sweep run.

    check_pictures.py RUN_DIR [--roms-out LIST]
    check_pictures.py RUN_DIR --reference REFERENCE_DIR

Reads the record.json files of tools/sweep/run.py; no emulator is involved. A
run stands still when it ends at least STILL_FIELDS after its last new
picture. That alone may be a menu or a pause, so the question is whether an earlier
release, with the same ROM and input, goes on. The first form lists the games
that stand still and writes their paths, so that only those need a reference
run. The second reports those whose reference run kept making pictures.
Exit status: 0 when no game stopped, 1 when one did, 2 when nothing could be
compared or a game that stands still has no reference run.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any

STILL_FIELDS = 300  # five seconds


def runs(directory: Path) -> dict[tuple[str, str], dict[str, Any]]:
    """The latest run of every (ROM, input) whose core logged its pictures."""
    latest: dict[tuple[str, str], dict[str, Any]] = {}
    for path in sorted((directory / "runs").glob("*/record.json")):
        record = json.loads(path.read_text())
        key = (record["rom_sha256"], record["input_hash"])
        if record.get("pictures") and (key not in latest or latest[key]["ended"] < record["ended"]):
            latest[key] = record
    return latest


def still_fields(record: dict[str, Any]) -> int | None:
    """Fields since the last new picture; None if the game never made one the core can see."""
    pictures = record["pictures"]
    return pictures["fields"] - pictures["last"] if pictures["count"] else None


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("run", type=Path, help="result directory to check")
    parser.add_argument("--reference", type=Path, help="result directory of an earlier release")
    parser.add_argument("--roms-out", type=Path, help="write the paths of the games that stand still, for run.py --roms")
    args = parser.parse_args(argv)
    candidate = runs(args.run)
    still = {key: record for key, record in candidate.items() if (still_fields(record) or 0) >= STILL_FIELDS}
    unseen = sum(still_fields(record) is None for record in candidate.values())
    reference = runs(args.reference) if args.reference else {}
    stopped = missing = 0
    for key, record in sorted(still.items(), key=lambda item: item[1]["rom"]["name"]):
        pictures, line = record["pictures"], f"{record['rom']['name']}: no new picture after field"
        line += f" {pictures['last']} of {pictures['fields']}"
        if args.reference:
            other = reference.get(key)
            waited = still_fields(other) if other else None
            if waited is None:
                missing += 1
                line = f"no reference: {line}"
            elif waited < STILL_FIELDS:
                stopped += 1
                line = f"stopped: {line}; the reference goes on"
            else:
                line = f"both wait: {line}; the reference stands still from field {other['pictures']['last']}"
        print(line)
    if args.roms_out:
        args.roms_out.write_text("".join(f"{record['rom']['path']}\n" for record in still.values()))
    print(f"[pictures] {len(candidate)} runs, {len(still)} stand still"
          + (f", {stopped} stopped, {missing} without a reference" if args.reference else "")
          + f", {unseen} without a picture count")
    if stopped:
        return 1
    return 0 if candidate and not missing else 2


if __name__ == "__main__":
    sys.exit(main())
