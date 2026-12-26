#!/usr/bin/env python3
"""Find games that stopped, for good or for seconds, in a sweep run.

    check_pictures.py RUN_DIR [--roms-out LIST]
    check_pictures.py RUN_DIR --reference REFERENCE_DIR

Reads the record.json files of tools/sweep/run.py; no emulator is involved. A
run stands still when STILL_FIELDS pass without a new picture, at its end or
before, or when it never makes one. That alone may be a menu or loading, so the
question is what an earlier release does with the same ROM and input. The first form lists the games that
stand still and writes their paths, so that only those need a reference run. The
second reports those whose reference run went on to the end or for LONGER_FIELDS
more, or paused for LONGER_FIELDS less.
Exit status: 0 when no game stopped, 1 when one did, 2 when nothing could be
compared, a run has no picture count (it ended before the core logged one) or left
no record at all, or a game that stands still has no reference run.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any

from verdicts import STILL_FIELDS

LONGER_FIELDS = 180  # a pause this much longer, or an end this much earlier, is not loading time


def records(directory: Path) -> list[dict[str, Any]]:
    """Every record of a sweep, without the runs that run.py --retry moved aside: they are not its result."""
    found = [(path.parent.name, json.loads(path.read_text()))
             for path in sorted((directory / "runs").glob("*/record.json"))]
    return [record for name, record in found if record["key"] == name]


def unfinished(directory: Path) -> list[str]:
    """Runs that were started, or moved aside by run.py for another try, and left no record."""
    keys = {path.name.partition(".")[0] for path in (directory / "runs").glob("*") if path.is_dir()}
    return sorted(key for key in keys if not (directory / "runs" / key / "record.json").is_file())


def runs(directory: Path) -> dict[tuple[str, str], dict[str, Any]]:
    """The latest run of every (ROM, input)."""
    latest: dict[tuple[str, str], dict[str, Any]] = {}
    for record in records(directory):
        key = (record["rom_sha256"], record["input_hash"])
        if key not in latest or latest[key]["ended"] < record["ended"]:
            latest[key] = record
    return latest


def counted(records: dict[tuple[str, str], dict[str, Any]]) -> dict[tuple[str, str], dict[str, Any]]:
    """The runs whose core logged its pictures."""
    return {key: record for key, record in records.items() if record.get("pictures")}


def still_fields(record: dict[str, Any]) -> int:
    """Fields since the last new picture; the whole run if the core saw none."""
    return record["pictures"]["fields"] - record["pictures"]["last"]


def longest_still(record: dict[str, Any]) -> int:
    """The longest time without a new picture, counting a pause that the end of the run cut short."""
    return max(still_fields(record), record["pictures"]["longest"])


def reference_pause(reference: dict[str, Any], pictures: dict[str, Any]) -> int:
    """The reference's longest pause. The one its end cut short counts only for a pause that can be the same one:
    a run's longest pause begins no later than `longest` fields before its last new picture."""
    same = pictures["last"] - pictures["longest"] >= reference["pictures"]["last"] - LONGER_FIELDS
    return longest_still(reference) if same else reference["pictures"]["longest"]


def stands_still(record: dict[str, Any]) -> bool:
    return longest_still(record) >= STILL_FIELDS


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("run", type=Path, help="result directory to check")
    parser.add_argument("--reference", type=Path, help="result directory of an earlier release")
    parser.add_argument("--roms-out", type=Path, help="write the paths of the games that stand still, for run.py --roms")
    args = parser.parse_args(argv)
    every = runs(args.run)
    candidate = counted(every)
    uncounted = [record for key, record in every.items() if key not in candidate]
    still = {key: record for key, record in candidate.items() if stands_still(record)}
    unseen = sum(not record["pictures"]["count"] for record in candidate.values())
    reference = counted(runs(args.reference)) if args.reference else {}
    stopped = missing = 0
    for key, record in sorted(still.items(), key=lambda item: item[1]["rom"]["name"]):
        pictures = record["pictures"]
        at_end = still_fields(record) >= STILL_FIELDS
        line = f"{record['rom']['name']}: "
        line += (f"no new picture in {pictures['fields']} fields" if not pictures["count"]
                 else f"no new picture after field {pictures['last']} of {pictures['fields']}" if at_end
                 else f"no new picture for {pictures['longest']} fields")
        if args.reference:
            other = reference[key]["pictures"] if key in reference else None
            pause = reference_pause(reference[key], pictures) if other else 0
            if other and not other["count"] and not pictures["count"]:
                # The game may draw into the buffer on screen, which the core does not count.
                line = f"cannot tell: {line}, nor in the reference"
            elif not other or not other["count"]:
                missing += 1
                line = f"no reference: {line}"
            elif at_end and still_fields(reference[key]) < STILL_FIELDS:
                stopped += 1
                line = f"stopped: {line}; the reference goes on"
            elif at_end and (not pictures["count"] or other["last"] >= pictures["last"] + LONGER_FIELDS):
                stopped += 1
                line = f"stopped earlier: {line}; the reference after field {other['last']}"
            elif pictures["longest"] >= max(STILL_FIELDS, pause + LONGER_FIELDS):
                stopped += 1
                line = f"paused longer: {line}; the reference for at most {pause}"
            elif at_end:
                line = f"both wait: {line}; the reference stands still from field {other['last']}"
            else:
                line = f"both pause: {line}; the reference for {pause}"
        print(line)
    for record in sorted(uncounted, key=lambda record: record["rom"]["name"]):
        print(f"no picture count: {record['rom']['name']}: {record['verdict']}")
    lost = [f"unfinished run: {directory / 'runs' / key}"
            for directory in (args.run, args.reference) if directory for key in unfinished(directory)]
    print("".join(f"{line}\n" for line in lost), end="")
    if args.roms_out:
        args.roms_out.write_text("".join(f"{record['rom']['path']}\n" for record in still.values()))
    print(f"[pictures] {len(candidate)} runs, {len(still)} stand still"
          + (f", {stopped} stopped, {missing} without a reference" if args.reference else "")
          + f", {unseen} without a picture, {len(uncounted)} without a count, {len(lost)} unfinished")
    if stopped:
        return 1
    return 0 if candidate and not missing and not uncounted and not lost else 2


if __name__ == "__main__":
    sys.exit(main())
