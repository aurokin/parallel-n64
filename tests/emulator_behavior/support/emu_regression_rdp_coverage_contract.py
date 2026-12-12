"""Check tools/regression/rdp_coverage.py on synthetic run directories, without an emulator."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "tools/regression"))
import rdp_coverage as cov  # noqa: E402

NAMES = ("prim.total", "tex.lod", "tex.detail", "hires.hits.copy_rect")


def coverage_doc(**counts):
    return {"schema": cov.COVERAGE_SCHEMA, "version": cov.COVERAGE_VERSION, "final": True,
            "core": {"renderer": "paraLLEl-RDP", "git_version": "abc12345"}, "upscaling": 1,
            "hires_attached": False, "frames": 100,
            "counts": {name: counts.get(name.replace(".", "_"), 0) for name in NAMES}}


class RdpCoverageTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def make_run(self, name, mode, scenarios):
        """A run directory: scenarios maps id -> coverage document, None (no file) or a string (corrupt file)."""
        run = self.root / name
        lines = []
        for scenario, doc in scenarios.items():
            bundle = f"bundles/{scenario}__{mode}__fake-1x"
            (run / bundle).mkdir(parents=True)
            if isinstance(doc, dict):
                (run / bundle / "rdp-coverage.json").write_text(json.dumps(doc))
            elif isinstance(doc, str):
                (run / bundle / "rdp-coverage.json").write_text(doc)
            lines.append({"scenario": scenario, "condition": f"{mode}:fake-1x", "mode": mode, "bundle": bundle,
                          "rdp_coverage": "rdp-coverage.json", "exit_class": "clean", "core_sha256": "c" * 64,
                          "rom_sha256": "r" * 64, "pack_sha256": None, "runtime_class": "fake-1x",
                          "frames_run": 100})
        run.mkdir(parents=True, exist_ok=True)
        (run / "results.jsonl").write_text("".join(json.dumps(line) + "\n" for line in lines))
        return run

    def test_rows_are_keyed_by_scenario_and_mode_and_keep_counts(self):
        run = self.make_run("off", "off", {"a": coverage_doc(prim_total=10, tex_lod=3)})
        rows, missing = cov.collect([run])
        self.assertEqual(missing, [])
        [row] = rows
        self.assertEqual((row["schema"], row["scenario"], row["mode"]), (cov.SCENARIO_SCHEMA, "a", "off"))
        self.assertEqual(row["core_git_version"], "abc12345")
        self.assertEqual(row["counts"]["tex.lod"], 3)

    def test_the_latest_record_of_a_condition_wins(self):
        run = self.make_run("off", "off", {"a": coverage_doc(tex_lod=1)})
        first = json.loads((run / "results.jsonl").read_text())
        rerun = dict(first, bundle="bundles/a-rerun")
        (run / "bundles/a-rerun").mkdir(parents=True)
        (run / "bundles/a-rerun/rdp-coverage.json").write_text(json.dumps(coverage_doc(tex_lod=9)))
        with (run / "results.jsonl").open("a") as out:
            out.write(json.dumps(rerun) + "\n")
        rows, _ = cov.collect([run])
        self.assertEqual([row["counts"]["tex.lod"] for row in rows], [9])

    def test_runs_without_a_usable_file_are_listed_not_counted(self):
        stale = dict(coverage_doc(), version=cov.COVERAGE_VERSION + 1)
        run = self.make_run("off", "off", {"a": coverage_doc(), "b": None, "c": "{not json", "d": stale})
        rows, missing = cov.collect([run])
        self.assertEqual([row["scenario"] for row in rows], ["a"])
        self.assertEqual(sorted(m["scenario"] for m in missing), ["b", "c", "d"])

    def test_summary_counts_runs_by_mode_ranks_top_runs_and_lists_unexercised(self):
        off = self.make_run("off", "off", {"a": coverage_doc(prim_total=10, tex_lod=3),
                                           "b": coverage_doc(prim_total=20, tex_lod=7)})
        on = self.make_run("on", "on", {"a": coverage_doc(prim_total=10, tex_lod=3, hires_hits_copy_rect=4)})
        rows, missing = cov.collect([off, on])
        summary = cov.summarize(rows, missing, top=2)
        lod = summary["counters"]["tex.lod"]
        self.assertEqual((lod["runs"], lod["by_mode"], lod["total"]), (3, {"off": 2, "on": 1}, 13))
        self.assertEqual([(t["scenario"], t["mode"]) for t in lod["top"]], [("b", "off"), ("a", "off")])
        self.assertEqual(summary["never_exercised"], ["tex.detail"])
        self.assertEqual(summary["never_exercised_by_mode"]["off"], ["hires.hits.copy_rect", "tex.detail"])
        text = cov.render_markdown(summary)
        self.assertIn("- `tex.detail`", text)
        self.assertIn("Not exercised by any off-mode run (but by another mode): `hires.hits.copy_rect`", text)

    def test_main_writes_the_lab_files_and_refuses_runs_without_coverage(self):
        run = self.make_run("off", "off", {"a": coverage_doc(prim_total=1)})
        out = self.root / "out"
        self.assertEqual(cov.main([str(run), "--out", str(out)]), 0)
        lines = (out / "scenarios.jsonl").read_text().splitlines()
        self.assertEqual(json.loads(lines[0])["scenario"], "a")
        self.assertEqual(json.loads((out / "summary.json").read_text())["schema"], cov.SUMMARY_SCHEMA)
        self.assertTrue((out / "summary.md").is_file())
        bare = self.make_run("bare", "off", {"a": None})
        self.assertEqual(cov.main([str(bare), "--out", str(self.root / "bare-out")]), 2)


if __name__ == "__main__":
    unittest.main()
