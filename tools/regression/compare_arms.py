#!/usr/bin/env python3
"""Compare two runs of the same scenarios on the same core that differ only in their option profile.

`run_scenarios.py` writes one output directory per arm. This pairs the arms'
records by scenario and reports, per scenario:

* captures: equal, or how many pixels differ per checkpoint (stdlib PNG decode);
* machine state: checkpoint RAM cues and the end savestate, whole (RDRAM and
  everything outside it);
* the effective core options of each arm and the keys in which they differ;
* hi-res evidence (on-mode arms): provider, entries, lookups, draw hits,
  residency and refusals, and the wall and load timings.

`--kind hires-shipped` classifies the shipped-config arm (B) against the
gating arm (A), same core, same pack:

  HIGH generic-fallback-in-replaced-draws  captures differ while residency and
       keying match: only the pipeline variant differs, and replaced draws are
       the only ones whose generic and specialized shading differ.
  HIGH pack-lookup-failed  the shipped arm has no active provider, no entries,
       or its options gate failed (the shipped lookup did not find the pack).
  HIGH state-differs       hi-res replacement must never move machine state.
  residency-differs        captures differ and so do residency or refusals
       (the heap-derived budget at work); reported, not a finding by itself.
  same                     identical captures and state.

`--kind generic` reports without classifying. `--require-same-state` and
`--require-same-captures` turn those comparisons into a failing exit status
(the LOD A/B and scale checks of a confirmation run).

Exit status: 0 report written (report-only), 1 a --require-* check failed,
2 unusable input.
"""
from __future__ import annotations

import argparse
import json
import struct
import sys
import zlib
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import savestate_bridge as bridge  # noqa: E402

CHANNELS = {0: 1, 2: 3, 4: 2, 6: 4}
RESIDENCY_KEYS = ("resident", "uploads", "evictions", "refused_saturated", "refused_too_large",
                  "refused_deferred", "decode_failures")
KEYING_KEYS = ("provider", "entries", "hits", "misses", "draw_hits")
HIGH = ("generic-fallback-in-replaced-draws", "pack-lookup-failed", "state-differs")


class InputError(ValueError):
    pass


def results(run: Path) -> dict[str, dict[str, Any]]:
    path = run / "results.jsonl"
    if not path.is_file():
        raise InputError(f"{run}: no results.jsonl")
    records: dict[str, dict[str, Any]] = {}
    for line in path.read_text().splitlines():
        if line.strip():
            record = json.loads(line)
            records[record["scenario"]] = record  # the latest record of a scenario wins
    return records


def decode_png(path: Path) -> tuple[int, int, int, list[bytes]]:
    """(width, height, channels, rows) of an 8-bit non-interlaced PNG."""
    data = path.read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise InputError(f"{path}: not a PNG")
    ihdr, idat, pos = None, bytearray(), 8
    while pos + 8 <= len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        chunk = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            ihdr = struct.unpack(">IIBBBBB", chunk)
        elif kind == b"IDAT":
            idat += chunk
        elif kind == b"IEND":
            break
    if ihdr is None:
        raise InputError(f"{path}: no IHDR")
    width, height, depth, ctype, _, _, interlace = ihdr
    if depth != 8 or interlace or ctype not in CHANNELS:
        raise InputError(f"{path}: unsupported PNG layout")
    channels = CHANNELS[ctype]
    stride = width * channels
    raw = zlib.decompress(bytes(idat))
    if len(raw) != (stride + 1) * height:
        raise InputError(f"{path}: truncated image data")
    rows, prev = [], bytearray(stride)
    for y in range(height):
        base = y * (stride + 1)
        kind, row = raw[base], bytearray(raw[base + 1:base + 1 + stride])
        if kind == 1:
            for i in range(channels, stride):
                row[i] = (row[i] + row[i - channels]) & 0xFF
        elif kind == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif kind == 3:
            for i in range(stride):
                left = row[i - channels] if i >= channels else 0
                row[i] = (row[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif kind == 4:
            for i in range(stride):
                a = row[i - channels] if i >= channels else 0
                b, c = prev[i], prev[i - channels] if i >= channels else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                row[i] = (row[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 0xFF
        elif kind:
            raise InputError(f"{path}: bad filter {kind}")
        rows.append(bytes(row))
        prev = row
    return width, height, channels, rows


def pixel_diff(a: Path, b: Path) -> dict[str, Any]:
    wa, ha, ca, rows_a = decode_png(a)
    wb, hb, cb, rows_b = decode_png(b)
    if (wa, ha, ca) != (wb, hb, cb):
        return {"pixels": None, "detail": f"sizes differ: {wa}x{ha}x{ca} vs {wb}x{hb}x{cb}"}
    count, worst = 0, 0
    for ra, rb in zip(rows_a, rows_b):
        if ra == rb:
            continue
        for x in range(0, len(ra), ca):
            pa, pb = ra[x:x + ca], rb[x:x + ca]
            if pa != pb:
                count += 1
                worst = max(worst, max(abs(i - j) for i, j in zip(pa, pb)))
    return {"pixels": count, "of": wa * ha, "max_channel_delta": worst}


def end_state(run: Path, record: dict[str, Any]) -> bytes | None:
    states = sorted((run / record["bundle"] / "states").glob("*/*.state2"))
    return bridge.unwrap(states[-1].read_bytes()) if states else None


def state_comparison(run_a: Path, a: dict[str, Any], run_b: Path, b: dict[str, Any]) -> dict[str, Any]:
    cues_a = [c.get("ram", {}) for c in a.get("checkpoints", [])]
    cues_b = [c.get("ram", {}) for c in b.get("checkpoints", [])]
    out: dict[str, Any] = {"ram_cues_equal": cues_a == cues_b, "end_state": None}
    sa, sb = end_state(run_a, a), end_state(run_b, b)
    if sa is None or sb is None:
        out["end_state"] = "missing"
    elif sa == sb:
        out["end_state"] = "identical"
    elif len(sa) != len(sb):
        out["end_state"] = "sizes differ"
    else:
        rdram = slice(bridge.RDRAM, bridge.RDRAM + bridge.RDRAM_SIZE)
        outside = sa[:bridge.RDRAM] != sb[:bridge.RDRAM] or sa[rdram.stop:] != sb[rdram.stop:]
        out["end_state"] = "differs outside RDRAM" if outside else "RDRAM differs"
    out["equal"] = out["ram_cues_equal"] and out["end_state"] == "identical"
    return out


def capture_comparison(run_a: Path, a: dict[str, Any], run_b: Path, b: dict[str, Any]) -> list[dict[str, Any]]:
    by_frame = {c["after_frames"]: c for c in b.get("checkpoints", []) if c.get("capture_sha256")}
    out = []
    for cp in a.get("checkpoints", []):
        if not cp.get("capture_sha256"):
            continue
        other = by_frame.get(cp["after_frames"])
        entry: dict[str, Any] = {"frame": cp["after_frames"], "equal": bool(other) and other["capture_sha256"] == cp["capture_sha256"]}
        if other is None:
            entry["detail"] = "no capture in B"
        elif not entry["equal"]:
            try:
                entry.update(pixel_diff(run_a / cp["capture_path"], run_b / other["capture_path"]))
            except (OSError, InputError, zlib.error) as error:
                entry.update(pixels=None, detail=str(error))
        out.append(entry)
    return out


def hires_view(record: dict[str, Any]) -> dict[str, Any]:
    hires = record.get("hires") or {}
    residency = hires.get("residency") or {}
    return {
        **{k: hires.get(k) for k in KEYING_KEYS},
        "residency": {k: residency.get(k) for k in RESIDENCY_KEYS},
        "budget": residency.get("budget"),
        "load_ms_total": residency.get("load_ms_total"),
        "load_ms_max_frame": residency.get("load_ms_max_frame"),
    }


def options_view(record: dict[str, Any]) -> dict[str, Any]:
    options = record.get("options") or {}
    gate = options.get("gate") or {}
    return {"profile": record.get("option_profile"), "gate": gate.get("status"),
            "effective": options.get("effective") or {}, "effective_sha256": options.get("effective_sha256")}


def classify(entry: dict[str, Any]) -> str:
    b = entry["hires"]["b"]
    if entry["options"]["b"]["gate"] == "fail" or b["provider"] != "on" or not b["entries"]:
        return "pack-lookup-failed"
    if not entry["state"]["equal"]:
        return "state-differs"
    if all(c["equal"] for c in entry["captures"]):
        return "same"
    a = entry["hires"]["a"]
    if a["residency"] == b["residency"] and all(a[k] == b[k] for k in KEYING_KEYS):
        return "generic-fallback-in-replaced-draws"
    return "residency-differs"


def compare(run_a: Path, run_b: Path, kind: str = "generic") -> list[dict[str, Any]]:
    if run_a.resolve() == run_b.resolve():
        raise InputError("the same run directory was given twice")
    rec_a, rec_b = results(run_a), results(run_b)
    report = []
    for scenario in sorted(set(rec_a) | set(rec_b)):
        a, b = rec_a.get(scenario), rec_b.get(scenario)
        entry: dict[str, Any] = {"scenario": scenario, "problems": []}
        if a is None or b is None:
            entry["problems"].append(f"no record in {'A' if a is None else 'B'}")
        else:
            for name, record in (("A", a), ("B", b)):
                if record.get("exit_class") != "clean":
                    entry["problems"].append(f"{name} did not exit cleanly ({record.get('exit_class')})")
            if not a.get("core_sha256") or a.get("core_sha256") != b.get("core_sha256"):
                entry["problems"].append("core sha256 differs or is missing")
            if a.get("pack_sha256") != b.get("pack_sha256"):
                entry["problems"].append("the arms ran different packs")
        if entry["problems"]:
            entry["class"] = "not-comparable"
            report.append(entry)
            continue
        oa, ob = options_view(a), options_view(b)
        keys = sorted(set(oa["effective"]) | set(ob["effective"]))
        entry["options"] = {"a": {k: oa[k] for k in ("profile", "gate", "effective_sha256")},
                            "b": {k: ob[k] for k in ("profile", "gate", "effective_sha256")},
                            "differs": {k: [oa["effective"].get(k), ob["effective"].get(k)] for k in keys
                                        if oa["effective"].get(k) != ob["effective"].get(k)}}
        entry["captures"] = capture_comparison(run_a, a, run_b, b)
        entry["state"] = state_comparison(run_a, a, run_b, b)
        entry["timing"] = {"wall_seconds": [a.get("wall_seconds"), b.get("wall_seconds")]}
        if a.get("mode") == "on" or b.get("mode") == "on":
            entry["hires"] = {"a": hires_view(a), "b": hires_view(b)}
            entry["timing"]["load_ms_total"] = [entry["hires"]["a"]["load_ms_total"], entry["hires"]["b"]["load_ms_total"]]
            entry["timing"]["load_ms_max_frame"] = [entry["hires"]["a"]["load_ms_max_frame"],
                                                    entry["hires"]["b"]["load_ms_max_frame"]]
        if kind == "hires-shipped":
            entry["class"] = classify(entry)
        else:
            entry["class"] = ("same" if entry["state"]["equal"] and all(c["equal"] for c in entry["captures"])
                              else "differs")
        report.append(entry)
    return report


def line(entry: dict[str, Any]) -> str:
    level = "HIGH " if entry["class"] in HIGH else ""
    if entry["class"] == "not-comparable":
        return f"{level}{entry['class']:<34} {entry['scenario']}: {'; '.join(entry['problems'])}"
    moved = [f"@{c['frame']}:{c.get('pixels', '?')}px" for c in entry["captures"] if not c["equal"]]
    state = entry["state"]
    return (f"{level}{entry['class']:<34} {entry['scenario']}: captures "
            f"{'equal' if not moved else ' '.join(moved)}; state {state['end_state']}"
            f"{'' if state['ram_cues_equal'] else ', RAM cues differ'}; wall {entry['timing']['wall_seconds']}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("run_a", type=Path, help="arm A (the gating or reference arm)")
    parser.add_argument("run_b", type=Path, help="arm B (the arm under study)")
    parser.add_argument("--kind", choices=("generic", "hires-shipped"), default="generic")
    parser.add_argument("--json", type=Path, help="write the full report here")
    parser.add_argument("--require-same-state", action="store_true")
    parser.add_argument("--require-same-captures", action="store_true")
    args = parser.parse_args(argv)
    try:
        report = compare(args.run_a, args.run_b, args.kind)
    except (InputError, OSError, ValueError) as error:
        print(f"compare_arms: {error}", file=sys.stderr)
        return 2
    for entry in report:
        print(line(entry))
    if args.json:
        args.json.write_text(json.dumps(report, indent=1) + "\n")
    if not report:
        print("compare_arms: no scenarios", file=sys.stderr)
        return 2
    failed = any(e["class"] == "not-comparable" for e in report) and (args.require_same_state or args.require_same_captures)
    if args.require_same_state:
        failed |= any(e["class"] != "not-comparable" and not e["state"]["equal"] for e in report)
    if args.require_same_captures:
        failed |= any(e["class"] != "not-comparable" and not all(c["equal"] for c in e["captures"]) for e in report)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
