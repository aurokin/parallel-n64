#!/usr/bin/env python3
"""Per-sub-test expectations for conformance ROMs that report named sub-tests.

A ROM whose decoder lists every sub-test it ran (n64-systemtest through the
IS-Viewer) is not gated as one verdict. Its expectation file,
`expectations/<test id>.json`, holds the ROM's sub-test inventory and, per
condition, the sub-tests expected to fail with a digest of their failure
messages. A condition is `<cpu engine>/<rsp>`, e.g. `pure_interpreter/parallel`,
with `/accurate-timing` appended for a run with the core's accurate-timing
option on (conditions.py); its expectation is kept beside the default's.

Comparing a run record with its expectation sorts every difference into one
class:

  regressed        a sub-test failed that is not expected to fail here (gating)
  appeared         a sub-test the inventory does not list ran (gating)
  vanished         a listed sub-test did not run (gating)
  improved         an expected failure passed (stale: update the expectation)
  message-changed  an expected failure failed with other messages (stale)

and a record that cannot be compared at all (no engine or RSP, a condition the
file does not cover, another ROM, no per-sub-test list, the summary not
reached) is a problem, which gates like a regression.

Commands (no emulator):

  expectations.py check RESULTS.jsonl...
      compare stored run records with the expectations; exit 0 clean,
      1 gating difference, 4 stale only
  expectations.py update --reason TEXT [--drop CONDITION] RESULTS.jsonl...
      rewrite expectations from complete run records; the reason must name a
      commit, and is stored with the date and the core's source commit
"""

from __future__ import annotations

import argparse
import datetime
import fnmatch
import hashlib
import json
import re
import sys
from pathlib import Path
from typing import Any, Iterable

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from conformance.conditions import ALL, ConditionError, matches, parse, record_condition  # noqa: E402
from conformance.decoders import SUBTEST_DECODERS  # noqa: E402

SCHEMA = "n64-conformance-expectations/1"
DEFAULT_DIR = Path(__file__).resolve().with_name("expectations")
EXCERPT = 160
# A commit hash: 7-40 hex digits with at least one letter and one digit, so a
# plain number or word does not pass for one.
COMMIT_RE = re.compile(r"\b(?=[0-9a-f]*[a-f])(?=[0-9a-f]*[0-9])[0-9a-f]{7,40}\b")


class ExpectationError(ValueError):
    """An expectation file, or records it cannot be built from."""


def subtest_results(tests: Iterable[dict[str, Any]]) -> dict[str, dict[str, Any]]:
    """Decoded sub-tests keyed by name; a name the ROM runs again gets ` #2`, ` #3`.

    n64-systemtest has distinct tests that share a name (e.g. two
    "Index (masking)"); run order tells them apart.
    """
    seen: dict[str, int] = {}
    keyed = {}
    for test in tests:
        seen[test["name"]] = seen.get(test["name"], 0) + 1
        key = test["name"] if seen[test["name"]] == 1 else f"{test['name']} #{seen[test['name']]}"
        keyed[key] = test
    return keyed


def excerpt(text: str) -> str:
    flat = " ".join(text.split())
    return flat if len(flat) <= EXCERPT else flat[:EXCERPT - 3] + "..."


def failure_signature(failures: list[str]) -> dict[str, Any]:
    """What an expectation keeps of a failure: the count, a digest of the full text, an excerpt."""
    digest = hashlib.sha256(json.dumps(failures).encode()).hexdigest()[:16]
    return {"messages": len(failures), "digest": digest, "first": excerpt(failures[0]) if failures else ""}


def load(test_id: str, directory: Path = DEFAULT_DIR) -> dict[str, Any] | None:
    path = directory / f"{test_id}.json"
    if not path.is_file():
        return None
    expectation = json.loads(path.read_text())
    validate(expectation, path)
    return expectation


def validate(expectation: dict[str, Any], where: Path | str = "expectation") -> None:
    if expectation.get("schema") != SCHEMA:
        raise ExpectationError(f"{where}: schema must be {SCHEMA!r}")
    conditions = expectation.get("conditions") or []
    for cond in conditions:
        parse(cond)
    names = [entry["name"] for entry in expectation["subtests"]]
    if names != sorted(set(names)):
        raise ExpectationError(f"{where}: sub-tests must be unique and sorted")
    for entry in expectation["subtests"]:
        for group in entry.get("fail", []):
            listed = group["in"]
            if listed != ALL and (not listed or not set(listed) <= set(conditions)):
                raise ExpectationError(f"{where}: {entry['name']!r} names a condition the file does not cover")
    if not expectation.get("updates") or not all(u.get("reason") for u in expectation["updates"]):
        raise ExpectationError(f"{where}: every expectation needs an update history with reasons")


def expected_failure(entry: dict[str, Any], cond: str) -> dict[str, Any] | None:
    for group in entry.get("fail", []):
        if group["in"] == ALL or cond in group["in"]:
            return group
    return None


def compare(expectation: dict[str, Any] | None, record: dict[str, Any]) -> dict[str, Any]:
    """Compare one run record of a sub-test ROM with its expectation.

    `status` is pass (nothing failed, nothing expected to), known-fail
    (exactly the expected failures), fail (a gating difference or problem),
    improved or message-changed (no gating difference, but the expectation
    is stale).
    """
    cond = record_condition(record)
    result: dict[str, Any] = {"condition": cond, "problems": [], "regressed": [], "appeared": [],
                              "vanished": [], "improved": [], "message_changed": []}
    observed = record.get("observed") or {}
    if expectation is None:
        result["problems"].append(f"no expectation file for {record['test']}")
    elif cond not in expectation["conditions"]:
        result["problems"].append(f"the expectation for {record['test']} does not cover {cond} "
                                  f"(covers {', '.join(expectation['conditions'])})")
    elif expectation.get("rom_sha256") and record.get("rom_sha256") != expectation["rom_sha256"]:
        result["problems"].append(f"ROM {record.get('rom_sha256')} is not the expectation's {expectation['rom_sha256']}")
    if record.get("verdict") not in ("pass", "fail"):
        where = f"; stopped in {observed['stopped_in']!r}" if observed.get("stopped_in") else ""
        result["problems"].append(f"summary not reached ({record.get('verdict')}: {record.get('detail', '')}{where})")
    elif "categories" not in observed:
        result["problems"].append("no summary in the decoded output")
    if "tests" not in observed:
        result["problems"].append("no per-sub-test list (IS-Viewer output missing)")
    if result["problems"] and (expectation is None or cond not in expectation["conditions"] or "tests" not in observed):
        result["status"] = "fail"
        return result

    run = subtest_results(observed["tests"])
    inventory = {entry["name"]: entry for entry in expectation["subtests"]}
    finished = record.get("verdict") in ("pass", "fail")
    for key, test in run.items():
        entry = inventory.get(key)
        failed = test["status"] == "fail"
        if entry is None:
            result["appeared"].append({"name": key, "status": test["status"],
                                       **({"first": excerpt(test["failures"][0])} if failed and test["failures"] else {})})
            continue
        expected = expected_failure(entry, cond)
        if failed and expected is None:
            result["regressed"].append({"name": key, **failure_signature(test["failures"])})
        elif test["status"] == "pass" and expected is not None:
            result["improved"].append({"name": key, "was": expected["first"]})
        elif failed:
            now = failure_signature(test["failures"])
            if (now["messages"], now["digest"]) != (expected["messages"], expected["digest"]):
                result["message_changed"].append({"name": key, "was": {k: expected[k] for k in ("messages", "first")},
                                                  "now": {k: now[k] for k in ("messages", "first")}})
    missing = [name for name in inventory if name not in run]
    if finished:
        result["vanished"] = missing
    else:
        result["not_reached"] = len(missing)
    if result["problems"] or result["regressed"] or result["appeared"] or result["vanished"]:
        result["status"] = "fail"
    elif result["improved"]:
        result["status"] = "improved"
    elif result["message_changed"]:
        result["status"] = "message-changed"
    else:
        result["status"] = "known-fail" if any(expected_failure(e, cond) for e in inventory.values()) else "pass"
    return result


def describe(test_id: str, comparison: dict[str, Any], limit: int = 40) -> list[str]:
    """Human-readable lines, one per finding, naming the sub-test and condition."""
    cond = comparison["condition"]
    lines = [f"{test_id} [{cond}]: {problem}" for problem in comparison["problems"]]
    if comparison.get("not_reached"):
        lines.append(f"{test_id} [{cond}]: {comparison['not_reached']} listed sub-test(s) not reached")
    findings = (
        [f"REGRESSED {r['name']!r}: {r['first']}" + (f" (+{r['messages'] - 1} more)" if r["messages"] > 1 else "")
         for r in comparison["regressed"]]
        + [f"APPEARED {a['name']!r} ({a['status']})" + (f": {a['first']}" if a.get("first") else "")
           for a in comparison["appeared"]]
        + [f"VANISHED {name!r}" for name in comparison["vanished"]]
        + [f"IMPROVED {i['name']!r} now passes (expected: {i['was']})" for i in comparison["improved"]]
        + [f"MESSAGE CHANGED {m['name']!r}: was {m['was']['messages']} x {m['was']['first']!r}, "
           f"now {m['now']['messages']} x {m['now']['first']!r}" for m in comparison["message_changed"]])
    lines += [f"{test_id} [{cond}]: {finding}" for finding in findings[:limit]]
    if len(findings) > limit:
        lines.append(f"{test_id} [{cond}]: ... {len(findings) - limit} more (see the record)")
    return lines


def build(records: list[dict[str, Any]], previous: dict[str, Any] | None, reason: str, date: str,
          core_commit: str, replace: bool = False, drop: Iterable[str] = ()) -> dict[str, Any]:
    """A new expectation for one test from one complete record per condition.

    Conditions the records do not cover are kept from `previous` while the
    sub-test inventory is unchanged; with another inventory they must be
    re-recorded too, or dropped with `replace`. Conditions that match a
    pattern in `drop` are left out: the core has no such run any more.
    """
    test_id = records[0]["test"]
    by_cond: dict[str, dict[str, Any]] = {}
    for record in records:
        cond = record_condition(record)
        if record["test"] != test_id:
            raise ExpectationError("records of different tests")
        if record.get("verdict") not in ("pass", "fail") or "categories" not in record.get("observed", {}) \
                or "tests" not in record["observed"]:
            raise ExpectationError(f"{test_id} [{cond}]: the record did not reach the ROM's summary "
                                   f"({record.get('verdict')}: {record.get('detail', '')})")
        if cond in by_cond:
            raise ExpectationError(f"{test_id} [{cond}]: more than one record")
        by_cond[cond] = record
    shas = {record.get("rom_sha256") for record in records}
    if len(shas) != 1:
        raise ExpectationError(f"{test_id}: records ran different ROMs")
    runs = {cond: subtest_results(record["observed"]["tests"]) for cond, record in by_cond.items()}
    inventories = {tuple(sorted(run)) for run in runs.values()}
    if len(inventories) != 1:
        raise ExpectationError(f"{test_id}: records disagree on the sub-test list")
    inventory = sorted(inventories.pop())

    # Per sub-test and condition: None (passes) or the failure signature.
    failures: dict[str, dict[str, dict[str, Any] | None]] = {name: {} for name in inventory}
    for cond, run in runs.items():
        for name in inventory:
            test = run[name]
            failures[name][cond] = failure_signature(test["failures"]) if test["status"] == "fail" else None
    rom_sha = shas.pop()
    kept: list[str] = []
    if previous is not None:
        kept = [c for c in previous["conditions"] if c not in by_cond and not any(matches(p, c) for p in drop)]
        old_inventory = [entry["name"] for entry in previous["subtests"]]
        if kept and (old_inventory != inventory or previous.get("rom_sha256") != rom_sha):
            if not replace:
                raise ExpectationError(f"{test_id}: the ROM or its sub-test list changed; re-record "
                                       f"{', '.join(kept)} too, or pass --replace to drop them")
            kept = []
        for entry in previous["subtests"] if kept else []:
            for cond in kept:
                group = expected_failure(entry, cond)
                failures[entry["name"]][cond] = (
                    {k: group[k] for k in ("messages", "digest", "first")} if group else None)
    conditions = sorted([*by_cond, *kept])

    subtests = []
    for name in inventory:
        groups: dict[tuple, list[str]] = {}
        for cond in conditions:
            sig = failures[name][cond]
            if sig is not None:
                groups.setdefault((sig["messages"], sig["digest"], sig["first"]), []).append(cond)
        entry: dict[str, Any] = {"name": name}
        if groups:
            entry["fail"] = [{"in": ALL if conds == conditions else conds, "messages": n, "digest": d, "first": f}
                             for (n, d, f), conds in sorted(groups.items(), key=lambda item: item[1])]
        subtests.append(entry)
    update = {"date": date, "reason": reason, "core_commit": core_commit, "conditions": sorted(by_cond),
              "runs": [{"condition": cond, "core_sha256": r.get("core_sha256"),
                        "frontend_sha256": r.get("frontend_sha256"), "runtime_class": r.get("runtime_class"),
                        "frames": r.get("frames"), "summary": r["observed"]["categories"]}
                       for cond, r in sorted(by_cond.items())]}
    return {"schema": SCHEMA, "test": test_id, "rom_sha256": rom_sha, "conditions": conditions,
            "updates": [*(previous or {}).get("updates", []), update], "subtests": subtests}


def dump(expectation: dict[str, Any]) -> str:
    """JSON with one sub-test per line, so a diff names the sub-tests that changed."""
    head = {k: v for k, v in expectation.items() if k not in ("updates", "subtests")}
    lines = ["{"]
    lines += [f"  {json.dumps(k)}: {json.dumps(v)}," for k, v in head.items()]
    lines.append('  "updates": [')
    lines.append(",\n".join(f"    {json.dumps(u, sort_keys=True)}" for u in expectation["updates"]))
    lines.append("  ],")
    lines.append('  "subtests": [')
    lines.append(",\n".join(f"    {json.dumps(e, ensure_ascii=False)}" for e in expectation["subtests"]))
    lines.append("  ]")
    lines.append("}")
    return "\n".join(lines) + "\n"


def read_records(paths: list[Path]) -> list[dict[str, Any]]:
    """Run records from results.jsonl files; a later row for the same test and condition wins."""
    rows: dict[tuple, dict[str, Any]] = {}
    for path in paths:
        for line in path.read_text().splitlines():
            if line.strip():
                record = json.loads(line)
                rows[(record["test"], record.get("cpucore"), record.get("rsp"),
                      bool(record.get("accurate_timing")))] = record
    return list(rows.values())


def subtest_records(records: list[dict[str, Any]], manifest: dict[str, Any]) -> list[dict[str, Any]]:
    suites = {t["id"]: manifest["suites"][t["suite"]] for t in manifest["tests"]}
    return [r for r in records if r["test"] in suites and suites[r["test"]]["decoder"] in SUBTEST_DECODERS]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    for name in ("check", "update"):
        cmd = sub.add_parser(name)
        cmd.add_argument("results", type=Path, nargs="+", help="results.jsonl files written by run_test_roms.py")
        cmd.add_argument("--dir", type=Path, default=DEFAULT_DIR, help="expectation directory")
        cmd.add_argument("--manifest", type=Path, default=Path(__file__).resolve().with_name("test_roms.json"))
        cmd.add_argument("--select", action="append", default=[], help="test id glob (default: every sub-test ROM)")
    update = sub.choices["update"]
    update.add_argument("--reason", required=True,
                        help="why the expectation changes; must name the commit(s) that justify it")
    update.add_argument("--core-commit", help="source commit of the core, for records that do not carry one")
    update.add_argument("--date", default=datetime.datetime.now(datetime.timezone.utc).date().isoformat())
    update.add_argument("--replace", action="store_true",
                        help="drop conditions the records do not cover when the sub-test list changed")
    update.add_argument("--drop", action="append", default=[], metavar="CONDITION",
                        help="leave out conditions the core no longer runs (a pattern as in known_failures)")
    args = parser.parse_args(argv)

    manifest = json.loads(args.manifest.read_text())
    records = [r for r in subtest_records(read_records(args.results), manifest)
               if not args.select or any(fnmatch.fnmatchcase(r["test"], s) for s in args.select)]
    if not records:
        print("[expectations] no record of a sub-test ROM in the given results", file=sys.stderr)
        return 2
    try:
        if args.command == "check":
            return check(records, args.dir)
        return write_updates(records, args)
    except (ExpectationError, ConditionError) as error:
        print(f"[expectations] refused: {error}", file=sys.stderr)
        return 2


def check(records: list[dict[str, Any]], directory: Path) -> int:
    status = 0
    for record in sorted(records, key=lambda r: (r["test"], r.get("cpucore") or "", r.get("rsp") or "",
                                                 bool(r.get("accurate_timing")))):
        comparison = compare(load(record["test"], directory), record)
        print(f"[expectations] {record['test']} [{comparison['condition']}]: {comparison['status']}")
        for line in describe(record["test"], comparison):
            print(f"  {line}")
        if comparison["status"] == "fail":
            status = 1
        elif comparison["status"] in ("improved", "message-changed") and status == 0:
            status = 4
    return status


def write_updates(records: list[dict[str, Any]], args: argparse.Namespace) -> int:
    reason = args.reason.strip()
    if not COMMIT_RE.search(reason):
        raise ExpectationError("the reason must name the commit(s) that justify the new expectation")
    commits = {r.get("core_build_commit") for r in records} - {None}
    if len(commits) > 1:
        raise ExpectationError(f"records come from cores of different commits: {sorted(commits)}")
    commit = commits.pop() if commits else None
    if args.core_commit and commit and not commit.startswith(args.core_commit) \
            and not args.core_commit.startswith(commit):
        raise ExpectationError(f"--core-commit {args.core_commit} contradicts the records' {commit}")
    commit = commit or args.core_commit
    if not commit:
        raise ExpectationError("the records do not name the core's source commit; pass --core-commit")
    by_test: dict[str, list[dict[str, Any]]] = {}
    for record in records:
        by_test.setdefault(record["test"], []).append(record)
    built = {test_id: build(rows, load(test_id, args.dir), reason, args.date, commit, args.replace,
                            args.drop)
             for test_id, rows in sorted(by_test.items())}
    # An exact engine (the block JIT) is expected to fail exactly as the pure
    # interpreter does; a difference is not recorded until it is explained.
    from conformance.engine_parity import expectation_differences
    unexplained = [line for expectation in built.values() for line in expectation_differences(expectation)]
    if unexplained:
        raise ExpectationError("an exact engine differs from the pure interpreter (explain it in "
                               "engine_parity.json first):\n  " + "\n  ".join(unexplained[:40]))
    args.dir.mkdir(parents=True, exist_ok=True)
    for test_id, expectation in built.items():
        (args.dir / f"{test_id}.json").write_text(dump(expectation))
        failing = {cond: sum(1 for e in expectation["subtests"] if expected_failure(e, cond))
                   for cond in expectation["conditions"]}
        print(f"[expectations] {test_id}: {len(expectation['subtests'])} sub-tests; expected failures "
              + ", ".join(f"{cond} {n}" for cond, n in failing.items()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
