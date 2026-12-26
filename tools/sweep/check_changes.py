#!/usr/bin/env python3
"""Find the games that changed against the last release's sweep, and hold each until its cause is named.

    check_changes.py RUN_DIR --reference REFERENCE_DIR [--causes FILE] [--sheets DIR] [--part] [--no-saves]

A `pass` says that a game ran on, not that it shows what it showed before. This
compares the retained records of tools/sweep/run.py; no emulator is involved.
At full speed two runs of one core are equal, so any other capture, picture
count or save is a change. At N64 speed a change in timing moves every capture:
there the picture count, the longest still picture and the save decide.
Another pak in a controller is a change of its own kind, listed first as `other pak`:
the game was given something else, so its pictures say nothing about the emulation.
A line in FILE closes one change: the game's ROM file name, the change's digest as
printed here, the commit, the run that shows the commit to be the cause, and what
both pictures show, separated by tabs. The digest covers both cores and both
results, so a line closes nothing but the change it was written for.
Exit status: 0 when every change has its line, 1 when one has none, 2 when a line
is malformed, a directory holds more than one core or configuration, nothing could
be compared, or some game could not: an unfinished run, no run on one side (unless
--part), no picture count, a harness error, a pak that one side does not
know, or no save hash (unless --no-saves).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from pathlib import Path
from typing import Any

import sheets
from check_pictures import longest_still, records, runs, unfinished

COUNT_SHARE = 0.05   # a picture count that moved by this share is looked at first
LONGER_FIELDS = 100  # a still picture that lasts this much longer is no spread between two good runs
TIMING_OPTION = "parallel-n64-accurate-timing"
PAK_OPTION = "parallel-n64-pak"
PORTS = "1234"


def n64_speed(record: dict[str, Any]) -> bool:
    options = record["options"]["effective"] or record["options"]["requested"]
    return options.get(TIMING_OPTION) == "enabled"


def exact(record: dict[str, Any], reference: dict[str, Any]) -> bool:
    """Whether the captures decide: at full speed, and for a game that draws into the buffer on screen,
    whose pictures the core does not count."""
    return not n64_speed(record) or not (record["pictures"]["count"] or reference["pictures"]["count"])


def count_change(record: dict[str, Any], reference: dict[str, Any]) -> float:
    count, before = record["pictures"]["count"], reference["pictures"]["count"]
    return abs(count - before) / max(before, 1)


def look_first(record: dict[str, Any], reference: dict[str, Any]) -> bool:
    return (count_change(record, reference) >= COUNT_SHARE
            or longest_still(record) >= longest_still(reference) + LONGER_FIELDS)


def pak(record: dict[str, Any], port: str) -> str | None:
    """What the controller held: the option's value, or what the core chose on Automatic. None if the record
    does not say."""
    options = record["options"]["effective"] or record["options"]["requested"]
    value = options.get(PAK_OPTION + port)
    if value == "auto":
        return record.get("automatic_paks", {}).get(port)
    return "none" if value == "empty" else value  # 0.4.0 called the empty slot `none`


def pak_unknown(record: dict[str, Any], reference: dict[str, Any]) -> bool:
    """Whether a pak cannot be compared: one side does not say, or was on Automatic and logged none. Records that
    both lack the option are older than this check and pass."""
    for port in PORTS:
        sides = [pak(run, port) for run in (record, reference)]
        automatic = "auto" in [(run["options"]["effective"] or run["options"]["requested"]).get(PAK_OPTION + port)
                               for run in (record, reference)]
        if None in sides and (automatic or sides != [None, None]):
            return True
    return False


def other_paks(record: dict[str, Any], reference: dict[str, Any]) -> list[str]:
    return [f"controller {port} {before} -> {now}" for port in PORTS
            if (before := pak(reference, port)) != (now := pak(record, port))]


def has_save_hash(record: dict[str, Any]) -> bool:
    return "end_savefile_sha256" in record  # None is a run without a save


def changes(record: dict[str, Any], reference: dict[str, Any]) -> list[str]:
    """What differs, in words; empty when the game does what it did."""
    found = other_paks(record, reference)
    for name in ("verdict", "sub_class"):
        if record[name] != reference[name]:
            found.append(f"{name} {reference[name]} -> {record[name]}")
    captures = exact(record, reference)
    if captures:
        before = {capture["frame"]: capture["sha256"] for capture in reference["captures"]}
        moved = [str(c["frame"]) for c in record["captures"] if before.get(c["frame"]) != c["sha256"]]
        if moved or len(before) != len(record["captures"]):
            found.append(f"{len(moved)} of {len(record['captures'])} captures (frame {', '.join(moved)})")
    pictures, other = record["pictures"], reference["pictures"]
    if pictures["count"] != other["count"] if captures else count_change(record, reference) >= COUNT_SHARE:
        found.append(f"{other['count']} -> {pictures['count']} pictures")
    if longest_still(record) >= longest_still(reference) + LONGER_FIELDS:
        found.append(f"still for {longest_still(reference)} -> {longest_still(record)} fields")
    if (has_save_hash(record) and has_save_hash(reference)
            and record["end_savefile_sha256"] != reference["end_savefile_sha256"]):
        found.append("save file")
    return found


def digest(record: dict[str, Any], reference: dict[str, Any]) -> str:
    """Names one change: this ROM and input, both cores, and what the game did with each."""
    captures = exact(record, reference)
    return hashlib.sha256(json.dumps([record["rom_sha256"], record["input_hash"], other_paks(record, reference), *(
        [run["core_sha256"], run["verdict"], run["sub_class"], run["pictures"], run.get("end_savefile_sha256"),
         [[c["frame"], c["sha256"]] for c in run["captures"]] if captures else None]
        for run in (reference, record))], sort_keys=True).encode()).hexdigest()[:12]


def read_causes(path: Path) -> dict[tuple[str, str], list[str]]:
    causes: dict[tuple[str, str], list[str]] = {}
    for number, line in enumerate(path.read_text().splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        fields = [field.strip() for field in line.split("\t")]
        if (len(fields) != 5 or not all(fields) or not re.fullmatch(r"[0-9a-f]{12}", fields[1])
                or not re.fullmatch(r"[0-9a-f]{7,40}", fields[2])):
            raise ValueError(f"{path}:{number}: want ROM file name, digest, commit, run that shows it, "
                             "what both pictures show, separated by tabs")
        if (fields[0], fields[1]) in causes:
            raise ValueError(f"{path}:{number}: a second line for {fields[0]} {fields[1]}")
        causes[fields[0], fields[1]] = fields[2:]
    return causes


def core_of(directory: Path) -> str:
    """The one core a sweep's directory holds. With two, or two configurations, runs of one would stand in
    for lost runs of the other."""
    found = records(directory)
    for name in ("core_sha256", "config_hash"):
        if len(values := sorted({record[name][:12] for record in found})) > 1:
            raise ValueError(f"{directory} holds runs of more than one {name}: {', '.join(values)}")
    return found[0]["core_sha256"][:12] if found else "none"


def write_sheet(path: Path, args: argparse.Namespace, record: dict[str, Any], reference: dict[str, Any]) -> None:
    from PIL import Image

    rows = []
    for label, root, run in (("reference", args.reference, reference), ("this run", args.run, record)):
        contact = root / "runs" / run["key"] / "contact.jpg"
        if contact.is_file():
            with Image.open(contact) as image:
                rows.append(sheets.labelled(f"{label}: core {run['core_sha256'][:12]}", image.convert("RGB")))
        else:
            rows.append(sheets.placeholder(label, "no contact sheet"))
    sheets.save(sheets.stack(rows), path)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("run", type=Path, help="result directory to check")
    parser.add_argument("--reference", type=Path, required=True, help="result directory of the last release")
    parser.add_argument("--causes", type=Path, help="tab-separated lines that close changes")
    parser.add_argument("--sheets", type=Path, help="write one sheet with both runs for every open game")
    parser.add_argument("--part", action="store_true",
                        help="the run covers part of the reference's games on purpose; the others are only listed")
    parser.add_argument("--no-saves", action="store_true",
                        help="accept that saves are not compared: records made before run.py kept the save's hash")
    args = parser.parse_args(argv)
    try:
        causes = read_causes(args.causes) if args.causes else {}
        cores = core_of(args.reference), core_of(args.run)
    except (OSError, ValueError) as err:
        print(f"[changes] {err}", file=sys.stderr)
        return 2
    candidates, references = runs(args.run), runs(args.reference)
    changed, unsaved, compared = [], [], 0
    unusable = [f"unfinished run: {directory / 'runs' / key}"
                for directory in (args.reference, args.run) for key in unfinished(directory)]
    for key, record in candidates.items():
        name, reference = record["rom"]["name"], references.get(key)
        if reference is None:
            unusable.append(f"no reference: {name}")
        elif "error" in (record["verdict"], reference["verdict"]):
            unusable.append(f"harness error: {name}")
        elif not record.get("pictures") or not reference.get("pictures"):
            unusable.append(f"no picture count: {name}: {reference['verdict']} -> {record['verdict']}")
        elif n64_speed(record) != n64_speed(reference):
            unusable.append(f"other speed than the reference: {name}")
        elif pak_unknown(record, reference):
            unusable.append(f"pak not known: {name}")
        else:
            compared += 1
            if not (has_save_hash(record) and has_save_hash(reference)):
                unsaved.append(name)
            if found := changes(record, reference):
                changed.append((0 if other_paks(record, reference) else 1 if look_first(record, reference) else 2,
                                -count_change(record, reference), name,
                                digest(record, reference), found, record, reference))
    missing = [references[key]["rom"]["name"] for key in references.keys() - candidates.keys()]
    if not args.part:
        unusable += [f"not in this run: {name}" for name in missing]
    changed.sort(key=lambda entry: entry[:4])
    opened = 0
    for kind, _, name, change, found, record, reference in changed:
        if (name, change) in causes:
            commit, shown, seen = causes[name, change]
            print(f"closed: {name} {change}: {'; '.join(found)} | {commit}, {shown}: {seen}")
            continue
        opened += 1
        print(f"{('other pak', 'look first', 'changed')[kind]}: {name} {change}: {'; '.join(found)}")
        if args.sheets:
            write_sheet(args.sheets / f"{Path(name).stem} {change}.jpg", args, record, reference)
    for name, change in sorted(causes.keys() - {(entry[2], entry[3]) for entry in changed}):
        print(f"unused line: {name} {change}: no such change here")
    if args.part:
        print("".join(f"left out: {name}\n" for name in sorted(missing)), end="")
    print("".join(f"save not compared: {name}\n" for name in sorted(unsaved)), end="")
    print("".join(f"{line}\n" for line in sorted(unusable)), end="")
    print(f"[changes] core {cores[0]} -> {cores[1]}: {compared} games compared, {len(changed)} changed, "
          f"{opened} without a cause, {len(unusable)} not comparable, {len(missing)} not in this run, "
          f"{len(unsaved)} saves not compared")
    if opened:
        return 1
    return 0 if compared and not unusable and (args.no_saves or not unsaved) else 2


if __name__ == "__main__":
    sys.exit(main())
