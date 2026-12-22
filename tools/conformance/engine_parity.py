#!/usr/bin/env python3
"""Hold the exact CPU engines to the pure interpreter on the conformance ROMs.

The pure interpreter is the exactness reference (conditions.REFERENCE). An
exact engine (conditions.EXACT: the block JIT) must leave every ROM with the
reference's result in the same RSP and timing: the same verdict and the same
decoded evidence (cells, r30, pixel counts), and for a sub-test ROM the same
status and the same failure messages for every sub-test. A difference is a finding
that blocks until it is explained in engine_parity.json, which names the
test, the conditions, optionally the sub-tests, and a diagnosis. The dynamic
recompiler and the cached interpreter are not held to the reference; their
differences are theirs.

Commands (no emulator):

  engine_parity.py check RESULTS.jsonl...
      compare run records of the same core: every record of an exact engine
      with the reference's record of the same test, RSP and timing; exit 0 when
      every difference is explained, 1 otherwise (an unpaired or unreadable record
      is a difference too), 2 for unusable input

The same rule applies to recorded sub-test expectations
(`expectation_differences`): expectations.py refuses to record an exact
engine's expectation that differs from the reference's unless it is explained.
"""

from __future__ import annotations

import argparse
import itertools
import json
import sys
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from conformance import conditions  # noqa: E402
from conformance.decoders import SUBTEST_DECODERS  # noqa: E402

SCHEMA = "n64-conformance-engine-parity/1"
DEFAULT_EXPLAINED = Path(__file__).resolve().with_name("engine_parity.json")
DEFAULT_MANIFEST = Path(__file__).resolve().with_name("test_roms.json")
# Verdicts that say the session itself did not produce evidence to compare.
NOT_COMPARABLE = {"error", "wrong-engine", "wrong-rsp", "wrong-timing", "wrong-options"}
# Decoded fields of a sub-test ROM that follow from its sub-test list.
DERIVED = {"tests", "failed_tests", "failed", "total", "categories"}


class ParityError(ValueError):
    """An explanation file that cannot be used."""


def load_explained(path: Path = DEFAULT_EXPLAINED) -> list[dict[str, Any]]:
    if not path.is_file():
        return []
    data = json.loads(path.read_text())
    if data.get("schema") != SCHEMA:
        raise ParityError(f"{path}: schema must be {SCHEMA!r}")
    entries = data.get("explained", [])
    for entry in entries:
        if not entry.get("test") or not str(entry.get("diagnosis", "")).strip():
            raise ParityError(f"{path}: every explained difference names its test and a diagnosis")
        for pattern in entry.get("conditions", []):
            engine, sep, _ = pattern.partition("/")
            if not sep or engine not in conditions.EXACT or not conditions.valid_pattern(pattern):
                raise ParityError(f"{path}: {entry['test']}: {pattern!r} is not a condition of an exact engine")
        if not entry.get("conditions"):
            raise ParityError(f"{path}: {entry['test']}: name the conditions the explanation covers")
    return entries


def explanation(explained: list[dict[str, Any]], test: str, cond: str, subtests: list[str]) -> dict | None:
    """The entry that explains every listed difference of `test` in `cond`, if one does."""
    for entry in explained:
        if entry["test"] != test or not any(conditions.matches(p, cond) for p in entry["conditions"]):
            continue
        named = entry.get("subtests")
        if named is None or (subtests and set(subtests) <= set(named)):
            return entry
    return None


def subtest_view(record: dict[str, Any]) -> dict[str, tuple]:
    """Sub-test name -> (status, number of failure messages, digest of their text)."""
    from conformance.expectations import failure_signature, subtest_results

    view = {}
    for name, test in subtest_results(record.get("observed", {}).get("tests", [])).items():
        sig = failure_signature(test["failures"]) if test["status"] == "fail" else None
        view[name] = (test["status"], sig["messages"] if sig else 0, sig["digest"] if sig else None,
                      sig["first"] if sig else "")
    return view


def record_differences(reference: dict[str, Any], record: dict[str, Any], subtests: bool) -> tuple[list[str], list[str]]:
    """(lines describing each difference, names of the sub-tests that differ)."""
    for label, r in (("reference", reference), ("candidate", record)):
        if r.get("verdict") in NOT_COMPARABLE:
            return [f"{label} session gave no evidence ({r.get('verdict')}: {r.get('detail', '')})"], []
    lines, names = [], []
    if reference.get("verdict") != record.get("verdict"):
        lines.append(f"verdict {record.get('verdict')!r}, reference {reference.get('verdict')!r}")
    # With a sub-test list, the list is compared per sub-test below and the
    # summary counts derived from it are left out; everything else is compared whole.
    a, b = reference.get("observed") or {}, record.get("observed") or {}
    skip = DERIVED if subtests and ("tests" in a or "tests" in b) else set()
    keys = sorted(k for k in (a.keys() | b.keys()) - skip if a.get(k) != b.get(k))
    if keys:
        lines.append(f"decoded evidence differs in {', '.join(keys)} ({record.get('detail', '')!s}; "
                     f"reference: {reference.get('detail', '')!s})")
    if not skip:
        return lines, names
    ref, got = subtest_view(reference), subtest_view(record)
    for name in sorted(ref.keys() | got.keys()):
        x, y = ref.get(name), got.get(name)
        if x == y:
            continue
        names.append(name)
        if x is None or y is None:
            lines.append(f"{name!r} ran only on the {'candidate' if x is None else 'reference'}")
        elif x[0] != y[0]:
            failed = y if y[0] == "fail" else x
            lines.append(f"{name!r}: {y[0]}, reference {x[0]} ({failed[1]} x {failed[3]!r})")
        else:
            lines.append(f"{name!r}: failure messages differ: {y[1]} x {y[3]!r}, reference {x[1]} x {x[3]!r}")
    return lines, names


def check_records(records: list[dict[str, Any]], decoders: dict[str, str],
                  explained: list[dict[str, Any]]) -> tuple[list[str], list[str]]:
    """(unexplained findings, explained findings) for every exact-engine record."""
    by_cell: dict[tuple[str, str, bool], dict[str, dict[str, Any]]] = {}
    for record in records:
        engine, rsp = record.get("cpucore"), record.get("rsp")
        if engine in (conditions.REFERENCE, *conditions.EXACT) and rsp:
            by_cell.setdefault((record["test"], rsp, bool(record.get("accurate_timing"))), {})[engine] = record
    findings, accepted = [], []
    for (test, rsp, timing), engines in sorted(by_cell.items()):
        reference = engines.get(conditions.REFERENCE)
        for engine in conditions.EXACT:
            record = engines.get(engine)
            cond = conditions.condition(engine, rsp, timing)
            where = f"{test} [{cond} vs {conditions.condition(conditions.REFERENCE, rsp, timing)}]"
            if record is None and reference is not None:
                continue  # an exact engine that was not run is not compared
            if reference is None:
                findings.append(f"{where}: no reference record to compare with")
                continue
            if record.get("core_sha256") != reference.get("core_sha256"):
                findings.append(f"{where}: records come from different cores")
                continue
            lines, names = record_differences(reference, record, decoders.get(test) in SUBTEST_DECODERS)
            if not lines:
                continue
            entry = explanation(explained, test, cond, names)
            target = accepted if entry else findings
            target += [f"{where}: {line}" for line in lines]
            if entry:
                target.append(f"{where}: explained: {entry['diagnosis']}")
    return findings, accepted


def expectation_differences(expectation: dict[str, Any], explained: list[dict[str, Any]] | None = None) -> list[str]:
    """Sub-tests whose expected result for an exact engine differs from the reference's, unexplained."""
    from conformance.expectations import expected_failure

    explained = load_explained() if explained is None else explained
    covered = set(expectation["conditions"])
    found = []
    for rsp, timing in itertools.product(conditions.RSPS, (False, True)):
        ref_cond = conditions.condition(conditions.REFERENCE, rsp, timing)
        for engine in conditions.EXACT:
            cond = conditions.condition(engine, rsp, timing)
            if cond not in covered or ref_cond not in covered:
                continue
            names = []
            for entry in expectation["subtests"]:
                a, b = expected_failure(entry, ref_cond), expected_failure(entry, cond)
                key = lambda g: None if g is None else (g["messages"], g["digest"])  # noqa: E731
                if key(a) != key(b):
                    names.append(entry["name"])
            if names and not explanation(explained, expectation["test"], cond, names):
                found += [f"{expectation['test']} [{cond} vs {ref_cond}]: {name!r} expected differently"
                          for name in names]
    return found


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    check = sub.add_parser("check")
    check.add_argument("results", type=Path, nargs="+", help="results.jsonl files written by run_test_roms.py")
    check.add_argument("--explained", type=Path, default=DEFAULT_EXPLAINED)
    check.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    args = parser.parse_args(argv)
    try:
        explained = load_explained(args.explained)
    except (ParityError, json.JSONDecodeError) as error:
        print(f"[engine-parity] refused: {error}", file=sys.stderr)
        return 2
    manifest = json.loads(args.manifest.read_text())
    decoders = {t["id"]: manifest["suites"][t["suite"]]["decoder"] for t in manifest["tests"]}
    records = [json.loads(line) for path in args.results for line in path.read_text().splitlines() if line.strip()]
    findings, accepted = check_records(records, decoders, explained)
    compared = sum(1 for r in records if r.get("cpucore") in conditions.EXACT)
    for line in accepted:
        print(f"[engine-parity] {line}")
    for line in findings:
        print(f"[engine-parity] DIFFERS {line}")
    print(f"[engine-parity] {compared} exact-engine record(s) compared with {conditions.REFERENCE}: "
          f"{len(findings)} unexplained difference(s)")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
