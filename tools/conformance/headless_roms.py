#!/usr/bin/env python3
"""Run the CPU conformance ROMs without a frontend, many at a time.

Every ROM runs in its own `emu_run_test_rom` process (a test target: the
core's CPU, RSP and devices, no renderer), so the whole list takes about a
minute per condition set, where run_test_roms.py takes one emulator session
per ROM. It is for finding and fixing faults; run_test_roms.py, which runs
the shipped core, stays the gate.

    cmake --build build/ctest --target emu_run_test_rom
    headless_roms.py --roms DIR --out DIR [--conditions PATTERN...] [SELECTOR...]

The records in OUT/results.jsonl have the form expectations.py and
engine_parity.py read. Exit 1 when a ROM did not do what the manifest and the
expectations list, or two engines disagree.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from conformance import conditions, decoders, expectations  # noqa: E402
from conformance.run_test_roms import (DEFAULT_MANIFEST, classify, known_failure, load_manifest,  # noqa: E402
                                       reference_path, selected)

REPO = Path(__file__).resolve().parents[2]
DEFAULT_RUNNER = REPO / "build/ctest/tests/emulator_behavior/emu_run_test_rom"
ENGINES = ("pure_interpreter", "cached_interpreter", "block_jit")
# The suites that need no picture from the RDP, and the two ROMs in them that do.
SUITES = ("krom", "krom_text", "dillon", "thar0", "systemtest", "systemtest_timing")
NEEDS_RENDERER = ("krom.RDPTestCPU", "krom.RDPTestRSP")
END_RE = re.compile(r"^end: (.+), frames (\d+), engine \w+, r30 (-?\d+), vi ([0-9a-f]+) ([0-9a-f]+) ([0-9a-f]+) ([0-9a-f]+)$", re.M)


def run(args: argparse.Namespace, test: dict[str, Any], suite: dict[str, Any], cond: str) -> dict[str, Any]:
    engine, rsp, timing = conditions.parse(cond)
    rom = args.roms / test["suite"] / test["path"]
    accurate = timing == conditions.ACCURATE_TIMING
    record: dict[str, Any] = {"test": test["id"], "suite": test["suite"], "cpucore": engine, "rsp": rsp,
                              "accurate_timing": accurate, "headless": True}
    if not rom.is_file():
        return record | {"verdict": "missing", "detail": f"{rom} is not staged", "observed": {}}
    reference = reference_path(args.roms, test)
    if reference and not reference.is_file():
        return record | {"verdict": "missing", "detail": f"{reference} is not staged", "observed": {}}
    record["rom_sha256"] = hashlib.sha256(rom.read_bytes()).hexdigest()
    with tempfile.TemporaryDirectory(dir=args.out) as scratch:
        memory = Path(scratch) / "rdram"
        command = [str(args.runner), str(rom), "--engine", engine, "--rsp", rsp, *(["--accurate"] if accurate else [])]
        if suite["decoder"] == "systemtest":
            command += ["--frames", "40000", "--until", "Finished in"]
        else:
            command += ["--frames", str(suite["frames"]), "--rdram", str(memory)]
        try:
            # The harness ends itself with an alarm; the timeout only catches a runner that cannot.
            done = subprocess.run(command, capture_output=True, text=True, errors="replace", timeout=args.timeout + 30,
                                  env=os.environ | {"CPU_HARNESS_ALARM": str(args.timeout)})
            text, code = done.stdout, done.returncode
        except subprocess.TimeoutExpired as expired:
            text, code = (expired.stdout or b"").decode(errors="replace"), "timeout"
        end = END_RE.search(text)
        if suite["decoder"] == "systemtest":
            verdict = decoders.decode_systemtest_log(decoders.isviewer_lines(text))
        elif not end:
            verdict = decoders.Verdict("incomplete", f"the runner ended with {code}: {text[-200:]}")
        elif suite["decoder"] == "krom":
            verdict = decoders.decode_krom_screen(memory.read_bytes(), int(end[5], 16) & 0xFFFFFF,
                                                  int(end[6], 16) & 0xFFF, test["reference_cells"])
        elif suite["decoder"] == "krom_image":
            verdict = decoders.decode_krom_picture(memory.read_bytes(), tuple(int(end[i], 16) for i in range(4, 8)),
                                                   reference.read_bytes())
        else:
            verdict = decoders.decode_dillon_r30(int(end[3]))
    return record | {"verdict": verdict.status, "detail": verdict.detail, "observed": verdict.observed}


def outcome(record: dict[str, Any]) -> Any:
    """What two engines must agree on."""
    tests = record["observed"].get("tests")
    return tests if tests is not None else (record["verdict"], record["observed"])


def differences(records: list[dict[str, Any]]) -> list[str]:
    """Results of the other engines that are not the pure interpreter's in the same RSP and timing."""
    reference = {(r["test"], r["rsp"], r["accurate_timing"]): r for r in records if r["cpucore"] == conditions.REFERENCE}
    lines = []
    for record in records:
        other = reference.get((record["test"], record["rsp"], record["accurate_timing"]))
        if other is None or record is other or outcome(record) == outcome(other):
            continue
        head = f"{record['test']} [{conditions.record_condition(record)}]"
        ours, theirs = record["observed"].get("tests"), other["observed"].get("tests")
        if ours is None or theirs is None:
            lines.append(f"{head}: {record['detail']}; pure interpreter: {other['detail']}")
            continue
        mine, its = expectations.subtest_results(ours), expectations.subtest_results(theirs)
        for name in [*its, *(n for n in mine if n not in its)]:
            if mine.get(name) != its.get(name):
                lines.append(f"{head} {name!r}: {describe(mine.get(name))}; pure interpreter: {describe(its.get(name))}")
    return lines


def describe(test: dict[str, Any] | None) -> str:
    if test is None:
        return "not run"
    return test["status"] + (f" ({expectations.excerpt(test['failures'][0])})" if test["failures"] else "")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("selectors", nargs="*", help="`suite=a,b` or an id glob; every one must match")
    parser.add_argument("--roms", type=Path, required=True, help="the directory fetch_test_roms.py filled")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--runner", type=Path, default=DEFAULT_RUNNER)
    parser.add_argument("--conditions", nargs="+", default=["*/cxd4/*"], metavar="PATTERN",
                        help="default */cxd4/*: a debug build of paraLLEl-RSP takes minutes for n64-systemtest")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--timeout", type=int, default=120, help="seconds per ROM")
    args = parser.parse_args(argv)

    manifest = load_manifest(DEFAULT_MANIFEST)
    tests = [t for t in manifest["tests"] if t["suite"] in SUITES
             and t["id"] not in NEEDS_RENDERER and selected(t, args.selectors)]
    wanted = [conditions.condition(engine, rsp, accurate) for engine in ENGINES for rsp in conditions.RSPS
              for accurate in (False, True)
              # At N64 speed the core runs the block JIT in the cached interpreter's place.
              if not (accurate and engine == "cached_interpreter")]
    wanted = [c for c in wanted if any(conditions.matches(p, c) for p in args.conditions)]
    if not tests or not wanted:
        parser.error("nothing selected")
    args.out.mkdir(parents=True, exist_ok=True)
    with ThreadPoolExecutor(args.jobs) as pool:
        records = list(pool.map(lambda job: run(args, job[0], manifest["suites"][job[0]["suite"]], job[1]),
                                [(t, c) for t in tests for c in wanted]))
    (args.out / "results.jsonl").write_text("".join(json.dumps(r) + "\n" for r in records))

    unexpected = []
    counts: dict[str, int] = {}
    for record in records:
        if manifest["suites"][record["suite"]]["decoder"] in decoders.SUBTEST_DECODERS:
            comparison = expectations.compare(expectations.load(record["test"]), record)
            status = comparison["status"]
            unexpected += expectations.describe(record["test"], comparison)
        else:
            cond = conditions.record_condition(record)
            known = known_failure(manifest, record["test"], cond)
            status = classify(record["verdict"], known, record["observed"])
            if status not in ("pass", "known-fail"):
                unexpected.append(f"{record['test']} [{cond}]: {status}: {record['detail']}")
        counts[status] = counts.get(status, 0) + 1
    disagreements = differences(records)
    for title, lines in (("Not as listed", unexpected), ("Engines disagree", disagreements)):
        print(f"{title}: {len(lines)}")
        for line in lines:
            print(f"  {line}")
    print(f"{len(tests)} ROMs in {len(wanted)} conditions: " + ", ".join(f"{n} {s}" for s, n in sorted(counts.items())))
    return 1 if unexpected or disagreements else 0


if __name__ == "__main__":
    sys.exit(main())
