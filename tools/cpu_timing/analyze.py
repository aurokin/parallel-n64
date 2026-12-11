#!/usr/bin/env python3
"""Summarise CPU timing instrument output and apply the pre-set decision rule.

Input is the JSON Lines file a core built with CPU_TIMING_INSTRUMENT=1 writes
to $PARALLEISH_CPU_TIMING_OUT while the pure interpreter runs. The model, the
evidence for each constant and the rule are in docs/CPU_TIMING_INSTRUMENT.md.
Standard library only.
"""
from __future__ import annotations

import argparse
import json
import math
import sys
from collections import defaultdict
from pathlib import Path

FORMAT = "paralleish-cpu-timing/1"

# The decision rule. These are fixed before any scene is measured; changing
# one after seeing data invalidates the decision.
WARMUP_WINDOWS = 1        # caches start empty: a saved state carries no cache contents
DECISION_VIS = 600        # the coarse window
MIN_DECISION_WINDOWS = 2  # per scene, after warm-up
FINE_PERCENTILE = 95      # nearest rank, over the instrument's own windows
FLAT_LIMIT = 0.10         # every title at or under this: flat charge
PROTOTYPE_LIMIT = 0.25    # any title over this: prototype tag-only cache timing


def nominal(window, costs):
    return dict(window["buckets"])


def low(window, costs):
    """Lowest defensible stall costs: the bottom of each measured or derived
    range, and no time for the two stalls that have no hardware measurement."""
    b = dict(window["buckets"])
    b["icache_fill"] = b["icache_fill"] * 46 // costs["icache_fill"]
    b["dcache_fill"] = b["dcache_fill"] * 38 // costs["dcache_fill"]
    b["write_buffer"] = 0
    b["store_busy"] = 0
    return b


def high(window, costs):
    """Highest defensible stall costs, with every write-back of a dirty line
    stalling the pipeline for the whole bus transfer instead of being buffered."""
    b = dict(window["buckets"])
    e = window["events"]
    b["icache_fill"] = b["icache_fill"] * 52 // costs["icache_fill"]
    b["dcache_fill"] = b["dcache_fill"] * 42 // costs["dcache_fill"]
    writebacks = e["dcache_dirty_evict"] + e["cache_op_writeback"]
    b["write_buffer"] = max(b["write_buffer"], costs["line_drain"] * writebacks)
    return b


COST_TABLES = {"low": low, "nominal": nominal, "high": high}


def load(path):
    """Return (header, complete windows) of one instrument output file."""
    records = [json.loads(line) for line in Path(path).read_text().splitlines() if line.strip()]
    if not records or records[0].get("record") != "header" or records[0].get("format") != FORMAT:
        raise ValueError(f"{path}: not {FORMAT} output")
    header = records[0]
    windows = [r for r in records[1:] if r["record"] == "window" and r["complete"]]
    for expected, window in enumerate(windows):
        if window["index"] != expected or window["vi_count"] != header["window_vis"]:
            raise ValueError(f"{path}: window {expected} is missing or short")
        if sum(window["buckets"].values()) != window["pclock"]:
            raise ValueError(f"{path}: window {expected} buckets do not add up")
    return header, windows


def charged(window):
    """Instructions the core charges Count for: a likely branch's skipped
    delay slot is charged like an executed instruction."""
    return window["instructions"] + window["nullified"]


def cpi(windows, table, costs):
    pclock = sum(sum(table(w, costs).values()) for w in windows)
    return pclock / sum(charged(w) for w in windows)


def percentile(values, percent):
    """Nearest-rank percentile."""
    ordered = sorted(values)
    return ordered[max(0, math.ceil(percent / 100 * len(ordered)) - 1)]


def coarse_groups(windows, per_group):
    return [windows[i:i + per_group] for i in range(0, len(windows) - per_group + 1, per_group)]


class Scene:
    def __init__(self, title, name, path):
        self.title, self.name, self.path = title, name, path
        self.header, windows = load(path)
        self.costs = self.header["costs"]
        vis = self.header["window_vis"]
        if DECISION_VIS % vis:
            raise ValueError(f"{path}: window of {vis} VIs does not divide {DECISION_VIS}")
        self.per_group = DECISION_VIS // vis
        self.windows = windows[WARMUP_WINDOWS:]
        if len(self.windows) < MIN_DECISION_WINDOWS * self.per_group:
            raise ValueError(
                f"{path}: {len(self.windows)} complete windows after warm-up, need "
                f"{MIN_DECISION_WINDOWS * self.per_group}")
        # Whole coarse windows only, so both statistics see the same frames.
        self.windows = self.windows[:len(self.windows) // self.per_group * self.per_group]

    def total(self, key):
        return sum(w[key] for w in self.windows)

    def events(self):
        out = defaultdict(int)
        for w in self.windows:
            for name, value in w["events"].items():
                out[name] += value
        return out

    def buckets(self):
        out = defaultdict(int)
        for w in self.windows:
            for name, value in w["buckets"].items():
                out[name] += value
        return out

    def classes(self):
        out = defaultdict(lambda: [0, 0])
        for w in self.windows:
            for name, (count, pclock) in w["classes"].items():
                out[name][0] += count
                out[name][1] += pclock
        return out

    def block_cpi(self, percent):
        """CPI of fixed-length instruction blocks, from the pooled histogram.
        The last bin is open-ended, so a result there is a lower bound."""
        hist = [sum(col) for col in zip(*(w["block_cpi_hist"] for w in self.windows))]
        target, seen = math.ceil(percent / 100 * sum(hist)), 0
        for index, count in enumerate(hist):
            seen += count
            if count and seen >= target:
                return self.header["cpi_bin_origin"] + index * self.header["cpi_bin_width"]
        return 0.0  # no block completed


def title_deviation(scenes, table):
    """The decision statistic for one title under one cost table."""
    costs = scenes[0].costs
    reference = cpi([w for s in scenes for w in s.windows], table, costs)
    fine = [abs(cpi([w], table, costs) / reference - 1) for s in scenes for w in s.windows]
    coarse = [abs(cpi(group, table, costs) / reference - 1)
              for s in scenes for group in coarse_groups(s.windows, s.per_group)]
    return {"cpi": reference, "coarse_max": max(coarse),
            "fine_p95": percentile(fine, FINE_PERCENTILE), "fine_max": max(fine),
            "deviation": max(max(coarse), percentile(fine, FINE_PERCENTILE))}


def classify(deviations):
    if any(d > PROTOTYPE_LIMIT for d in deviations):
        return "prototype"
    if all(d <= FLAT_LIMIT for d in deviations):
        return "flat"
    return "between"


def decide(titles):
    """Apply the rule. `titles` maps a title to its scenes."""
    per_table = {name: {title: title_deviation(scenes, table) for title, scenes in titles.items()}
                 for name, table in COST_TABLES.items()}
    classes = {name: classify([t["deviation"] for t in rows.values()])
               for name, rows in per_table.items()}
    # A class that depends on which defensible constants are used is not a
    # measurement of the title, so it is not allowed to trigger the prototype
    # or to certify the flat charge.
    decision = classes["nominal"] if len(set(classes.values())) == 1 else "between"
    return {"decision": decision, "classes": classes, "titles": per_table}


OUTCOMES = {
    "flat": "Keep a flat charge; make it fixed-point and regenerate the per-title table.",
    "prototype": "Prototype tag-only cache timing in all three engines.",
    "between": "Flat charge now; revisit with the RSP timing work.",
}


def scene_summary(scene):
    costs, e, n = scene.costs, scene.events(), sum(charged(w) for w in scene.windows)
    count_per_op = scene.header["count_per_op"]
    value = cpi(scene.windows, nominal, costs)
    window_cpi = [cpi([w], nominal, costs) for w in scene.windows]
    count = scene.total("count_delta")
    idle = scene.total("idle_count")
    rate = lambda hits, base: hits / base if base else 0.0
    return {
        "title": scene.title, "scene": scene.name, "windows": len(scene.windows),
        "vis": len(scene.windows) * scene.header["window_vis"],
        "instructions": n, "cpi": value,
        "flat_pclock_per_instruction": 2 * count_per_op,
        "cpi_over_flat": value / (2 * count_per_op),
        # Count advances every second PClock.
        "count_per_instruction_256ths": round(value / 2 * 256),
        "window_cpi": {"min": min(window_cpi), "p5": percentile(window_cpi, 5),
                       "median": percentile(window_cpi, 50), "p95": percentile(window_cpi, 95),
                       "max": max(window_cpi)},
        "coarse_cpi": [cpi(g, nominal, costs) for g in coarse_groups(scene.windows, scene.per_group)],
        "block_cpi": {p: scene.block_cpi(p) for p in (50, 95, 99)},
        "icache_miss_per_1000": 1000 * rate(e["icache_miss"], n),
        "icache_miss_per_line": rate(e["icache_miss"], e["cached_fetch_lines"]),
        "dcache_load_miss": rate(e["dcache_load_miss"], e["dcache_load"]),
        "dcache_store_miss": rate(e["dcache_store_miss"], e["dcache_store"]),
        "uncached_read_per_1000": 1000 * rate(sum(v for k, v in e.items()
                                                  if k.startswith("uncached_read_")), n),
        "uncached_write_per_1000": 1000 * rate(e["uncached_write"], n),
        "idle_share_of_count": rate(idle, count),
        # 1.0 when the instrument and the core's Count agree on how many
        # instructions ran outside skipped idle loops.
        "count_charged_ratio": rate((count - idle) / count_per_op, n),
        "bucket_share": {k: v / scene.total("pclock") for k, v in scene.buckets().items()},
        "classes": {k: {"share": c / scene.total("instructions"), "pclock_each": rate(p, c)}
                    for k, (c, p) in scene.classes().items()},
    }


def report(summaries, result):
    out = ["## Scenes", "",
           "| Title | Scene | VIs | Instructions | CPI | CPI / flat | Count/instr ×256 | "
           "Window CPI min / median / p95 / max | 600-VI CPI | Block CPI p50 / p95 / p99 |",
           "|---|---|---:|---:|---:|---:|---:|---|---|---|"]
    for s in summaries:
        w = s["window_cpi"]
        out.append(
            f"| {s['title']} | {s['scene']} | {s['vis']} | {s['instructions']} | {s['cpi']:.3f} | "
            f"{s['cpi_over_flat']:.3f} | {s['count_per_instruction_256ths']} | "
            f"{w['min']:.3f} / {w['median']:.3f} / {w['p95']:.3f} / {w['max']:.3f} | "
            f"{', '.join(f'{v:.3f}' for v in s['coarse_cpi'])} | "
            f"{' / '.join(f'{v:.3f}' for v in s['block_cpi'].values())} |")
    out += ["", "## Cache and bus rates", "",
            "| Scene | I-miss / 1000 instr | I-miss / line entered | D load miss | D store miss | "
            "Uncached reads / 1000 | Uncached writes / 1000 | Idle share of Count | Count ÷ charged |",
            "|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for s in summaries:
        out.append(
            f"| {s['scene']} | {s['icache_miss_per_1000']:.3f} | {s['icache_miss_per_line']:.4f} | "
            f"{s['dcache_load_miss']:.4f} | {s['dcache_store_miss']:.4f} | "
            f"{s['uncached_read_per_1000']:.3f} | {s['uncached_write_per_1000']:.3f} | "
            f"{s['idle_share_of_count']:.3f} | {s['count_charged_ratio']:.4f} |")
    buckets = list(summaries[0]["bucket_share"])
    out += ["", "## Where the PClock goes (share of all PClock)", "",
            "| Scene | " + " | ".join(buckets) + " |", "|---|" + "---:|" * len(buckets)]
    for s in summaries:
        out.append(f"| {s['scene']} | " +
                   " | ".join(f"{s['bucket_share'][b]:.4f}" for b in buckets) + " |")
    classes = list(summaries[0]["classes"])
    out += ["", "## Instruction classes (share of instructions; PClock each, fetch excluded)", "",
            "| Scene | " + " | ".join(classes) + " |", "|---|" + "---|" * len(classes)]
    for s in summaries:
        out.append(f"| {s['scene']} | " + " | ".join(
            f"{s['classes'][c]['share']:.4f}; {s['classes'][c]['pclock_each']:.2f}"
            for c in classes) + " |")
    out += ["", "## Decision", "",
            "| Title | Cost table | CPI | 600-VI max dev | Window p95 dev | Window max dev | Deviation |",
            "|---|---|---:|---:|---:|---:|---:|"]
    for name in COST_TABLES:
        for title, t in result["titles"][name].items():
            out.append(f"| {title} | {name} | {t['cpi']:.3f} | {t['coarse_max']:.4f} | "
                       f"{t['fine_p95']:.4f} | {t['fine_max']:.4f} | {t['deviation']:.4f} |")
    out += ["", "Class per cost table: " +
            ", ".join(f"{k} = {v}" for k, v in result["classes"].items()) + ".",
            f"**Decision: {result['decision']}.** {OUTCOMES[result['decision']]}"]
    suspect = [s["scene"] for s in summaries if abs(s["count_charged_ratio"] - 1) > 0.02]
    if suspect:
        out += ["", "Check before using: the instrument's instruction count and the core's Count "
                "disagree by more than 2% in " + ", ".join(suspect) + "."]
    return "\n".join(out) + "\n"


def parse_scene(text):
    label, _, path = text.partition("=")
    title, _, name = label.partition("/")
    if not title or not path:
        raise argparse.ArgumentTypeError("expected TITLE[/SCENE]=FILE")
    return Scene(title, name or title, path)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("scenes", nargs="+", metavar="TITLE[/SCENE]=FILE",
                        help="instrument output; scenes of one title share its TITLE")
    parser.add_argument("--json", type=Path, help="also write every number as JSON")
    args = parser.parse_args(argv)
    try:
        scenes = [parse_scene(text) for text in args.scenes]
        if len({json.dumps(s.costs, sort_keys=True) for s in scenes}) != 1:
            raise ValueError("inputs were produced with different cost constants")
    except (ValueError, OSError, argparse.ArgumentTypeError) as error:
        parser.error(str(error))
    titles = defaultdict(list)
    for scene in scenes:
        titles[scene.title].append(scene)
    summaries = [scene_summary(scene) for scene in scenes]
    result = decide(titles)
    sys.stdout.write(report(summaries, result))
    if args.json:
        args.json.write_text(json.dumps({"format": FORMAT, "scenes": summaries, **result},
                                        indent=1, allow_nan=False) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
