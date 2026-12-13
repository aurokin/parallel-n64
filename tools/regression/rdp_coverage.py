#!/usr/bin/env python3
"""Turn the RDP coverage files of regression runs into per-scenario data and a summary.

    rdp_coverage.py RUN_DIR [RUN_DIR ...] --out DIR [--top N]

Each RUN_DIR is a run_scenarios.py output directory whose runs used
--rdp-coverage: results.jsonl plus bundles/<...>/rdp-coverage.json. The latest
record per (scenario, condition) is used, as in the runner's report.

Writes to DIR:

- scenarios.jsonl: one line per covered run (schema SCENARIO_SCHEMA below),
  keyed by scenario id and mode;
- summary.json and summary.md: per counter, how many runs exercise it
  (count > 0) overall and by mode, its total and the top runs by count; the
  counters no run exercises; and the runs that left no coverage file.

docs/RDP_COVERAGE.md defines the counters. Standard library only.
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any, Iterable

COVERAGE_SCHEMA = "parallelish-rdp-coverage"
COVERAGE_VERSION = 1
SCENARIO_SCHEMA = "parallelish-rdp-coverage-scenario/1"
SUMMARY_SCHEMA = "parallelish-rdp-coverage-summary/1"
DEFAULT_COVERAGE_FILE = "rdp-coverage.json"


class CoverageError(Exception):
    pass


def read_jsonl(path: Path) -> list[dict[str, Any]]:
    return [json.loads(line) for line in path.read_text().splitlines() if line.strip()]


def latest_records(records: Iterable[dict[str, Any]]) -> list[dict[str, Any]]:
    """The last record per (scenario, condition), in first-seen order."""
    latest: dict[tuple[str, str], dict[str, Any]] = {}
    for rec in records:
        latest[(rec["scenario"], rec["condition"])] = rec
    return list(latest.values())


def load_coverage(path: Path) -> dict[str, Any]:
    """A core coverage document, checked for its schema and version."""
    doc = json.loads(path.read_text())
    if doc.get("schema") != COVERAGE_SCHEMA:
        raise CoverageError(f"{path}: schema {doc.get('schema')!r} is not {COVERAGE_SCHEMA!r}")
    if doc.get("version") != COVERAGE_VERSION:
        raise CoverageError(f"{path}: version {doc.get('version')!r} is not {COVERAGE_VERSION}")
    counts = doc.get("counts")
    if not isinstance(counts, dict) or not all(isinstance(v, int) for v in counts.values()):
        raise CoverageError(f"{path}: counts must map names to integers")
    return doc


def scenario_row(record: dict[str, Any], doc: dict[str, Any], run_dir: Path) -> dict[str, Any]:
    """The per-scenario line the lab stores, keyed by `scenario` and `mode`."""
    return {
        "schema": SCENARIO_SCHEMA,
        "scenario": record["scenario"],
        "mode": record.get("mode"),
        "condition": record.get("condition"),
        "runtime_class": record.get("runtime_class"),
        "upscaling": doc.get("upscaling"),
        "core_sha256": record.get("core_sha256"),
        "core_git_version": doc.get("core", {}).get("git_version"),
        "rom_sha256": record.get("rom_sha256"),
        "pack_sha256": record.get("pack_sha256"),
        "exit_class": record.get("exit_class"),
        "frames_run": record.get("frames_run"),
        "frames": doc.get("frames"),
        "final": doc.get("final"),
        "hires_attached": doc.get("hires_attached"),
        "run": str(run_dir),
        "counts": dict(doc["counts"]),
    }


def collect(run_dirs: Iterable[Path]) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    """(rows, missing): a row per covered run; missing names runs without a usable file."""
    rows: list[dict[str, Any]] = []
    missing: list[dict[str, Any]] = []
    for run_dir in run_dirs:
        results = run_dir / "results.jsonl"
        if not results.is_file():
            raise CoverageError(f"{run_dir}: no results.jsonl")
        for record in latest_records(read_jsonl(results)):
            name = record.get("rdp_coverage") or DEFAULT_COVERAGE_FILE
            path = run_dir / record["bundle"] / name
            entry = {"scenario": record["scenario"], "mode": record.get("mode"), "run": str(run_dir),
                     "exit_class": record.get("exit_class")}
            if not path.is_file():
                missing.append({**entry, "reason": "no coverage file"})
                continue
            try:
                doc = load_coverage(path)
            except (CoverageError, ValueError) as err:
                missing.append({**entry, "reason": str(err)})
                continue
            rows.append(scenario_row(record, doc, run_dir))
    return rows, missing


def summarize(rows: list[dict[str, Any]], missing: list[dict[str, Any]], top: int = 5) -> dict[str, Any]:
    """Per counter: runs exercising it (overall and by mode), its total and its top runs."""
    names = sorted({name for row in rows for name in row["counts"]})
    modes = sorted({row["mode"] for row in rows if row["mode"]})
    counters: dict[str, Any] = {}
    for name in names:
        hits = [(row["counts"].get(name, 0), row) for row in rows if row["counts"].get(name, 0) > 0]
        hits.sort(key=lambda item: (-item[0], item[1]["scenario"], item[1]["mode"] or ""))
        counters[name] = {
            "runs": len(hits),
            "by_mode": {mode: sum(1 for _, row in hits if row["mode"] == mode) for mode in modes},
            "total": sum(count for count, _ in hits),
            "top": [{"scenario": row["scenario"], "mode": row["mode"], "count": count} for count, row in hits[:top]],
        }
    return {
        "schema": SUMMARY_SCHEMA,
        "runs": len(rows),
        "runs_by_mode": {mode: sum(1 for row in rows if row["mode"] == mode) for mode in modes},
        "scenarios": len({row["scenario"] for row in rows}),
        "counters": counters,
        "never_exercised": [name for name in names if counters[name]["runs"] == 0],
        "never_exercised_by_mode": {
            mode: [name for name in names if counters[name]["by_mode"].get(mode, 0) == 0] for mode in modes},
        "missing": missing,
    }


def render_markdown(summary: dict[str, Any]) -> str:
    modes = sorted(summary["runs_by_mode"])
    lines = [
        "# RDP coverage summary",
        "",
        f"{summary['runs']} covered runs of {summary['scenarios']} scenarios"
        + (" (" + ", ".join(f"{mode}: {n}" for mode, n in summary["runs_by_mode"].items()) + ")" if modes else "")
        + ". A counter is exercised by a run when its count is above zero; counts are primitives, loads or "
          "lookups as defined in docs/RDP_COVERAGE.md.",
        "",
        "## Never exercised",
        "",
    ]
    lines += [f"- `{name}`" for name in summary["never_exercised"]] or ["None."]
    for mode in modes:
        only = [n for n in summary["never_exercised_by_mode"][mode] if n not in summary["never_exercised"]]
        if only:
            lines += ["", f"Not exercised by any {mode}-mode run (but by another mode): "
                      + ", ".join(f"`{name}`" for name in only)]
    lines += ["", "## Counters", "",
              "| Counter | Runs | " + " | ".join(modes) + (" | " if modes else "") + "Total | Top runs |",
              "|---|---:|" + "---:|" * len(modes) + "---:|---|"]
    for name, info in summary["counters"].items():
        top = ", ".join(f"`{t['scenario']}`{'/' + t['mode'] if t['mode'] else ''} ({t['count']})" for t in info["top"])
        by_mode = " | ".join(str(info["by_mode"].get(mode, 0)) for mode in modes)
        lines.append(f"| `{name}` | {info['runs']} | {by_mode}{' | ' if modes else ''}{info['total']} | {top} |")
    if summary["missing"]:
        lines += ["", "## Runs without coverage", ""]
        lines += [f"- `{m['scenario']}` {m['mode']} ({m['exit_class']}): {m['reason']} — {m['run']}"
                  for m in summary["missing"]]
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("runs", type=Path, nargs="+", help="run_scenarios.py output directories")
    parser.add_argument("--out", type=Path, required=True, help="directory for scenarios.jsonl and the summary")
    parser.add_argument("--top", type=int, default=5, help="top runs listed per counter (default 5)")
    args = parser.parse_args(argv)
    if args.top < 0:
        parser.error("--top must not be negative")
    try:
        rows, missing = collect(args.runs)
    except (CoverageError, OSError, ValueError, KeyError) as err:
        print(f"[rdp-coverage] {err}", file=sys.stderr)
        return 2
    if not rows:
        print("[rdp-coverage] no run left a coverage file; was the run started with --rdp-coverage?",
              file=sys.stderr)
        return 2
    summary = summarize(rows, missing, args.top)
    args.out.mkdir(parents=True, exist_ok=True)
    with (args.out / "scenarios.jsonl").open("w") as out:
        for row in rows:
            out.write(json.dumps(row, sort_keys=True) + "\n")
    (args.out / "summary.json").write_text(json.dumps(summary, indent=1, sort_keys=True) + "\n")
    (args.out / "summary.md").write_text(render_markdown(summary))
    print(f"[rdp-coverage] {len(rows)} runs, {len(missing)} without coverage, "
          f"{len(summary['never_exercised'])} counters never exercised; wrote {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
