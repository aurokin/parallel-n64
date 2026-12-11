#!/usr/bin/env python3
"""The CPU timing decision rule, and the analyzer against real instrument output."""
import contextlib
import io
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "tools" / "cpu_timing"))
import analyze

COSTS = {"icache_fill": 48, "dcache_fill": 40, "line_drain": 40}
BUCKETS = ("base", "nullified", "icache_fill", "itlb", "uncached_fetch", "dcache_fill",
           "uncached_read", "write_buffer", "load_interlock", "store_busy", "mult_div",
           "fpu", "fpu_interlock", "cop0", "cache_op", "exception")
EVENTS = ("cached_fetch_lines", "icache_miss", "dcache_load", "dcache_load_miss",
          "dcache_store", "dcache_store_miss", "dcache_dirty_evict", "cache_op_writeback",
          "uncached_read_rdram", "uncached_write")


def window(index, stall=1000, **buckets):
    """10,000 instructions; `stall` PClock of D-cache fills on top of the base."""
    b = dict.fromkeys(BUCKETS, 0) | {"base": 10000, "dcache_fill": stall} | buckets
    return {"record": "window", "index": index, "complete": True, "vi_first": index * 60,
            "vi_count": 60, "count_first": 0, "count_delta": 20000, "idle_count": 0,
            "instructions": 10000, "nullified": 0, "pclock": sum(b.values()), "buckets": b,
            "events": dict.fromkeys(EVENTS, 0), "classes": {"alu": [10000, 10000]},
            "block_cpi_hist": [2] + [0] * 63}


class Analysis(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def scene(self, title, stalls, name=None, dirty_evictions=0):
        """A scene whose retained windows carry `stalls`, after a warm-up window.
        `dirty_evictions` are recorded in each of the first ten retained windows."""
        header = {"record": "header", "format": analyze.FORMAT, "count_per_op": 2,
                  "window_vis": 60, "cpi_bin_origin": 1.0, "cpi_bin_width": 0.125, "costs": COSTS}
        windows = [window(0, 500000)] + [window(i + 1, s) for i, s in enumerate(stalls)]
        for w in windows[1:11]:
            w["events"]["dcache_dirty_evict"] = dirty_evictions
        path = self.root / f"{title}-{name or 'a'}.jsonl"
        path.write_text("".join(json.dumps(r) + "\n" for r in [header, *windows]))
        return analyze.Scene(title, name or title, path)

    def decide(self, *scenes):
        titles = {}
        for scene in scenes:
            titles.setdefault(scene.title, []).append(scene)
        return analyze.decide(titles)

    def test_warm_up_window_is_not_measured(self):
        scene = self.scene("t", [1000] * 20)
        self.assertEqual(len(scene.windows), 20)
        self.assertAlmostEqual(analyze.cpi(scene.windows, analyze.nominal, COSTS), 1.1)

    def test_steady_title_keeps_the_flat_charge(self):
        result = self.decide(self.scene("t", [1000] * 20))
        self.assertEqual(result["decision"], "flat")
        self.assertEqual(result["titles"]["nominal"]["t"]["deviation"], 0)

    def test_one_moving_title_is_enough_to_prototype(self):
        # Ten 600-VI stretches at CPI 1.1 and ten at 2.1: each is 31% from 1.6.
        moving = self.scene("moving", [1000] * 10 + [11000] * 10)
        result = self.decide(self.scene("steady", [1000] * 20), moving)
        self.assertEqual(result["decision"], "prototype")
        self.assertAlmostEqual(result["titles"]["nominal"]["moving"]["coarse_max"], 0.3125)

    def test_deviation_between_the_limits(self):
        # CPI 1.1 and 1.5 around 1.3: 15%.
        result = self.decide(self.scene("t", [1000] * 10 + [5000] * 10))
        self.assertEqual(result["decision"], "between")

    def test_scenes_of_one_title_are_compared_with_each_other(self):
        calm = self.scene("t", [1000] * 20, name="calm")
        busy = self.scene("t", [11000] * 20, name="busy")
        self.assertEqual(self.decide(calm, busy)["decision"], "prototype")
        self.assertEqual(self.decide(calm)["decision"], "flat")

    def test_a_single_spike_does_not_decide(self):
        # One second in twenty at three times the cost: the 95th percentile
        # window and both 600-VI stretches stay inside the flat limit.
        result = self.decide(self.scene("t", [1000] * 19 + [23000]))
        row = result["titles"]["nominal"]["t"]
        self.assertGreater(row["fine_max"], 1.0)
        self.assertLess(row["deviation"], analyze.FLAT_LIMIT)
        self.assertEqual(result["decision"], "flat")

    def test_class_must_hold_under_every_cost_table(self):
        # Steady if write-backs of dirty lines are buffered, as modelled, but
        # 31% apart if each one stalls the pipeline for its bus transfer. A
        # stall with no hardware measurement must not pick the outcome.
        result = self.decide(self.scene("t", [1000] * 20, dirty_evictions=250))
        self.assertEqual(result["classes"],
                         {"low": "flat", "nominal": "flat", "high": "prototype"})
        self.assertEqual(result["decision"], "between")

    def test_too_short_a_run_is_refused(self):
        with self.assertRaisesRegex(ValueError, "need 20"):
            self.scene("t", [1000] * 19)

    def test_incomplete_final_window_is_ignored(self):
        scene = self.scene("t", [1000] * 20)
        lines = scene.path.read_text().splitlines()
        tail = window(21, 900000) | {"complete": False, "vi_count": 7}
        Path(scene.path).write_text("\n".join(lines + [json.dumps(tail)]) + "\n")
        self.assertEqual(len(analyze.Scene("t", "t", scene.path).windows), 20)

    @unittest.skipUnless(os.environ.get("CPU_TIMING_INSTRUMENT_OUTPUT"),
                         "needs output from the instrumented Count trace")
    def test_report_from_real_instrument_output(self):
        path = os.environ["CPU_TIMING_INSTRUMENT_OUTPUT"]
        out = self.root / "summary.json"
        # The unit workload writes one-VI windows; shrink the coarse window to fit.
        with patch.object(analyze, "DECISION_VIS", 2), contextlib.redirect_stdout(io.StringIO()) as text:
            self.assertEqual(analyze.main([f"unit={path}", "--json", str(out)]), 0)
        self.assertIn("**Decision:", text.getvalue())
        scene = json.loads(out.read_text())["scenes"][0]
        self.assertGreater(scene["cpi"], 1.0)
        self.assertGreater(scene["dcache_load_miss"], 0)
        self.assertAlmostEqual(scene["count_charged_ratio"], 1.0, delta=0.02)


if __name__ == "__main__":
    unittest.main()
