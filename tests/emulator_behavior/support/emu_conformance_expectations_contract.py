"""Check the per-sub-test expectation comparison and its update command without an emulator.

Records are small synthetic decoded n64-systemtest logs: what
decoders.decode_systemtest_log leaves in a run record's `observed`.
"""
import json
from pathlib import Path
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "tools"))
from conformance import expectations  # noqa: E402
from conformance import conditions  # noqa: E402
from conformance.conditions import ENGINES, RSPS, ConditionError  # noqa: E402

ROM = "ab" * 32


def record(engine, rsp, tests, finished=True, test_id="systemtest.base"):
    """A run record; `tests` maps sub-test name to None (pass) or its failure messages."""
    decoded = [{"name": name.split(" #")[0], "status": "pass" if failures is None else "fail",
                "failures": failures or []} for name, failures in tests.items()]
    observed = {"tests": decoded, "failed_tests": [t["name"] for t in decoded if t["status"] == "fail"]}
    if finished:
        observed["categories"] = {"Base": [sum(len(t["failures"]) for t in decoded), 10 * len(decoded)]}
        verdict, detail = "fail", "some failed"
    else:
        decoded[-1]["status"] = "unfinished"
        observed["stopped_in"] = decoded[-1]["name"]
        verdict, detail = "incomplete", f"stopped in '{decoded[-1]['name']}'"
    return {"test": test_id, "cpucore": engine, "rsp": rsp, "rom_sha256": ROM, "verdict": verdict,
            "detail": detail, "observed": observed, "core_sha256": "c" * 64, "core_build_commit": "1234abcd"}


RANDOM_FAIL = ["failed: If WIRED>31, RANDOM can be [0..63]. Expected to see most of the range, but saw [0..53]"]
BASE = {"ADD": None, "Unaligned LW exception": ["failed: Exception expected but none seen"],
        "Wired OOB/Random": None, "MULT": None}


def seeded(*conditions_with_random_failing):
    """An expectation for every engine x RSP; Random fails in the conditions named."""
    records = []
    for engine in ENGINES:
        for rsp in RSPS:
            tests = dict(BASE)
            if f"{engine}/{rsp}" in conditions_with_random_failing:
                tests["Wired OOB/Random"] = RANDOM_FAIL
            records.append(record(engine, rsp, tests))
    return expectations.build(records, None, "seed from 1234abcd", "2026-11-21", "1234abcd")


class ComparisonContract(unittest.TestCase):
    def setUp(self):
        # The Random case: fails on both interpreters with paraLLEl-RSP only.
        self.expectation = seeded("cached_interpreter/parallel", "pure_interpreter/parallel")

    def compare(self, engine, rsp, tests, **kwargs):
        return expectations.compare(self.expectation, record(engine, rsp, tests, **kwargs))

    def test_expected_failures_are_known_fail(self):
        result = self.compare("pure_interpreter", "parallel", {**BASE, "Wired OOB/Random": RANDOM_FAIL})
        self.assertEqual(result["status"], "known-fail", result)

    def test_failure_is_keyed_by_rsp(self):
        random = next(e for e in self.expectation["subtests"] if e["name"] == "Wired OOB/Random")
        self.assertEqual([g["in"] for g in random["fail"]], [["cached_interpreter/parallel", "pure_interpreter/parallel"]])
        unaligned = next(e for e in self.expectation["subtests"] if e["name"] == "Unaligned LW exception")
        self.assertEqual([g["in"] for g in unaligned["fail"]], ["*"])
        # The same failure is a regression with CXD4 and on the recompiler.
        for engine, rsp in (("pure_interpreter", "cxd4"), ("dynamic_recompiler", "parallel")):
            result = self.compare(engine, rsp, {**BASE, "Wired OOB/Random": RANDOM_FAIL})
            self.assertEqual(result["status"], "fail")
            self.assertEqual([r["name"] for r in result["regressed"]], ["Wired OOB/Random"])

    def test_pass_to_fail_names_subtest_condition_and_message(self):
        result = self.compare("dynamic_recompiler", "cxd4", {**BASE, "MULT": ["with '(1, 2)' failed: a == b"]})
        self.assertEqual(result["status"], "fail")
        line = expectations.describe("systemtest.base", result)[0]
        self.assertIn("[dynamic_recompiler/cxd4]", line)
        self.assertIn("REGRESSED 'MULT'", line)
        self.assertIn("with '(1, 2)' failed: a == b", line)

    def test_fail_to_pass_is_stale_not_clean(self):
        result = self.compare("pure_interpreter", "parallel", BASE)
        self.assertEqual(result["status"], "improved")
        self.assertEqual([i["name"] for i in result["improved"]], ["Wired OOB/Random"])

    def test_changed_message_is_reported_without_failing(self):
        result = self.compare("dynamic_recompiler", "cxd4",
                              {**BASE, "Unaligned LW exception": ["failed: Exception expected, saw AdES"]})
        self.assertEqual(result["status"], "message-changed")
        changed = result["message_changed"][0]
        self.assertEqual((changed["name"], changed["now"]["first"]),
                         ("Unaligned LW exception", "failed: Exception expected, saw AdES"))
        # Another number of failing values is a changed message too.
        twice = ["failed: Exception expected but none seen"] * 2
        self.assertEqual(self.compare("dynamic_recompiler", "cxd4", {**BASE, "Unaligned LW exception": twice})
                         ["status"], "message-changed")

    def test_missing_and_new_subtests_fail(self):
        missing = {k: v for k, v in BASE.items() if k != "MULT"}
        result = self.compare("dynamic_recompiler", "cxd4", missing)
        self.assertEqual((result["status"], result["vanished"]), ("fail", ["MULT"]))
        result = self.compare("dynamic_recompiler", "cxd4", {**BASE, "DIV": None})
        self.assertEqual((result["status"], [a["name"] for a in result["appeared"]]), ("fail", ["DIV"]))

    def test_summary_not_reached_never_passes(self):
        # Every sub-test that ran matches; the ROM stopped in its last one.
        result = self.compare("dynamic_recompiler", "cxd4", BASE, finished=False)
        self.assertEqual((result["status"], result["regressed"], result["appeared"]), ("fail", [], []))
        self.assertEqual(len(result["problems"]), 1, result["problems"])
        self.assertIn("summary not reached", result["problems"][0])
        self.assertIn("stopped in 'MULT'", result["problems"][0])

    def test_record_without_rsp_is_refused(self):
        legacy = record("dynamic_recompiler", "cxd4", BASE)
        del legacy["rsp"]
        with self.assertRaisesRegex(ConditionError, "does not state its rsp"):
            expectations.compare(self.expectation, legacy)
        with self.assertRaisesRegex(ConditionError, "does not state its rsp"):
            expectations.build([legacy], None, "r 1234abcd", "2026-11-21", "1234abcd")

    def test_uncovered_condition_fails(self):
        partial = expectations.build([record("dynamic_recompiler", "parallel", BASE)], None,
                                     "seed 1234abcd", "2026-11-21", "1234abcd")
        result = expectations.compare(partial, record("pure_interpreter", "parallel", BASE))
        self.assertEqual(result["status"], "fail")
        self.assertIn("does not cover pure_interpreter/parallel", result["problems"][0])

    def test_repeated_names_are_told_apart(self):
        tests = {**BASE, "Index (masking)": None, "Index (masking) #2": ["failed: masked"]}
        exp = expectations.build([record("dynamic_recompiler", "cxd4", tests)], None, "s 1234abcd", "d", "1234abcd")
        names = {e["name"]: "fail" in e for e in exp["subtests"]}
        self.assertEqual((names["Index (masking)"], names["Index (masking) #2"]), (False, True))


def accurate(rec):
    """The same record from a run with the core's accurate-timing option on."""
    return {**rec, "accurate_timing": True}


# The sub-tests PI bus time makes pass in every lane (G3pi, 2026-12-15): the
# accurate-timing option exists to deliver them, so they gate under it.
PI_SUBTESTS = (
    "RSP running in parallel to the CPU", "cart-writing: Temp value  decay", "cart-writing: Write16, Read32",
    "cart-writing: Write32 (outside of ROM), Read32", "cart-writing: Write32, Read16",
    "cart-writing: Write32, Read32 (beginning of rom)", "cart-writing: Write32, Read32 (different location, nearby)",
    "cart-writing: Write32, Read32 (end of rom)", "cart-writing: Write32, Read32 (same location)",
    "cart-writing: Write32, Read8", "cart-writing: Write64, Read32", "cart-writing: Write8, Read32", "cart: Read32",
)


class TimingAxisContract(unittest.TestCase):
    def test_condition_forms_and_patterns(self):
        on = "dynamic_recompiler/parallel/accurate-timing"
        self.assertEqual(conditions.parse("pure_interpreter/cxd4"), ("pure_interpreter", "cxd4", "default"))
        self.assertEqual(conditions.parse(on), ("dynamic_recompiler", "parallel", "accurate-timing"))
        for bad in ("pure_interpreter/cxd4/default", "pure_interpreter/cxd4/fast", "pure_interpreter", "a/b/c/d"):
            with self.assertRaises(ConditionError):
                conditions.parse(bad)
        # Two parts name an engine and an RSP on either timing; a third names the timing.
        self.assertTrue(conditions.matches("*/parallel", on) and conditions.matches("*/parallel", "pure_interpreter/parallel"))
        self.assertFalse(conditions.matches("*/cxd4", on))
        self.assertTrue(conditions.matches("*/*/accurate-timing", on))
        self.assertFalse(conditions.matches("*/*/accurate-timing", "dynamic_recompiler/parallel"))
        self.assertFalse(conditions.matches("*/*/default", on))
        self.assertTrue(conditions.valid_pattern("*/*/accurate-timing") and not conditions.valid_pattern("*/*/fast"))

    def test_accurate_records_are_compared_with_their_own_condition(self):
        # A sub-test the option fixes fails on the default timing and passes with it.
        default = record("dynamic_recompiler", "parallel", {**BASE, "Wired OOB/Random": RANDOM_FAIL})
        on = accurate(record("dynamic_recompiler", "parallel", BASE))
        exp = expectations.build([default, on], None, "seed 1234abcd", "2026-12-16", "1234abcd")
        self.assertEqual(exp["conditions"], ["dynamic_recompiler/parallel", "dynamic_recompiler/parallel/accurate-timing"])
        self.assertEqual((expectations.compare(exp, default)["status"], expectations.compare(exp, on)["status"]),
                         ("known-fail", "known-fail"))
        # Failing again under the option is a regression there, not a known failure.
        back = expectations.compare(exp, accurate(default))
        self.assertEqual((back["status"], [r["name"] for r in back["regressed"]]), ("fail", ["Wired OOB/Random"]))
        self.assertIn("[dynamic_recompiler/parallel/accurate-timing]: REGRESSED", expectations.describe("t", back)[0])
        # A file that has no accurate-timing condition does not cover the record.
        result = expectations.compare(seeded(), on)
        self.assertEqual(result["status"], "fail")
        self.assertIn("does not cover dynamic_recompiler/parallel/accurate-timing", result["problems"][0])

    def test_both_timings_of_a_test_are_read_as_two_records(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "r.jsonl"
            default = record("dynamic_recompiler", "parallel", BASE)
            path.write_text(json.dumps(default) + "\n" + json.dumps(accurate(default)) + "\n")
            rows = expectations.read_records([path])
        self.assertEqual(sorted(bool(r.get("accurate_timing")) for r in rows), [False, True])

    def test_tracked_pi_subtests_gate_under_the_option(self):
        exp = expectations.load("systemtest.base")
        entries = {e["name"]: e for e in exp["subtests"]}
        on = [c for c in exp["conditions"] if c.endswith("/accurate-timing")]
        self.assertEqual(sorted(c.rsplit("/", 1)[0] for c in on),
                         sorted(f"{e}/{r}" for e in ENGINES for r in RSPS))
        for name in PI_SUBTESTS:
            for cond in on:
                self.assertIsNone(expectations.expected_failure(entries[name], cond), (name, cond))
                self.assertIsNotNone(expectations.expected_failure(entries[name], cond.rsplit("/", 1)[0]), (name, cond))
        # Nothing else differs between a condition and its accurate-timing twin.
        for name, entry in entries.items():
            if name in PI_SUBTESTS:
                continue
            for cond in on:
                twin = cond.rsplit("/", 1)[0]
                self.assertEqual(expectations.expected_failure(entry, cond) is None,
                                 expectations.expected_failure(entry, twin) is None, (name, cond))


class UpdateContract(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.manifest = self.root / "manifest.json"
        self.manifest.write_text(json.dumps({"suites": {"st": {"decoder": "systemtest"}},
                                             "tests": [{"id": "systemtest.base", "suite": "st"}]}))

    def tearDown(self):
        self.tmp.cleanup()

    def results(self, name, *records):
        path = self.root / name
        path.write_text("".join(json.dumps(r) + "\n" for r in records))
        return str(path)

    def update(self, *argv):
        return expectations.main(["update", "--dir", str(self.root / "exp"), "--manifest", str(self.manifest),
                                  "--date", "2026-11-21", *argv])

    def test_update_needs_a_reason_naming_a_commit(self):
        results = self.results("r.jsonl", record("dynamic_recompiler", "cxd4", BASE))
        with self.assertRaises(SystemExit):
            self.update(results)
        self.assertEqual(self.update("--reason", "looks right", results), 2)
        self.assertFalse((self.root / "exp" / "systemtest.base.json").exists())
        self.assertEqual(self.update("--reason", "Unaligned fixed by 1234abcd", results), 0)
        stored = expectations.load("systemtest.base", self.root / "exp")
        self.assertEqual(stored["updates"][-1]["reason"], "Unaligned fixed by 1234abcd")
        self.assertEqual((stored["updates"][-1]["date"], stored["updates"][-1]["core_commit"]),
                         ("2026-11-21", "1234abcd"))

    def test_incomplete_record_is_refused(self):
        results = self.results("r.jsonl", record("dynamic_recompiler", "cxd4", BASE, finished=False))
        self.assertEqual(self.update("--reason", "seed 1234abcd", results), 2)

    def test_partial_update_keeps_other_conditions(self):
        both = self.results("a.jsonl", record("dynamic_recompiler", "cxd4", BASE),
                            record("pure_interpreter", "parallel", {**BASE, "Wired OOB/Random": RANDOM_FAIL}))
        self.assertEqual(self.update("--reason", "seed 1234abcd", both), 0)
        fixed = self.results("b.jsonl", record("dynamic_recompiler", "cxd4", {**BASE, "Unaligned LW exception": None}))
        self.assertEqual(self.update("--reason", "Unaligned fixed by 5678ef01", fixed), 0)
        stored = expectations.load("systemtest.base", self.root / "exp")
        self.assertEqual(stored["conditions"], ["dynamic_recompiler/cxd4", "pure_interpreter/parallel"])
        unaligned = next(e for e in stored["subtests"] if e["name"] == "Unaligned LW exception")
        self.assertEqual([g["in"] for g in unaligned["fail"]], [["pure_interpreter/parallel"]])
        self.assertEqual([u["reason"] for u in stored["updates"]], ["seed 1234abcd", "Unaligned fixed by 5678ef01"])
        # A changed sub-test list cannot keep conditions it was not re-recorded for.
        grown = self.results("c.jsonl", record("dynamic_recompiler", "cxd4", {**BASE, "DIV": None}))
        self.assertEqual(self.update("--reason", "ROM rebuilt at 9abcdef0", grown), 2)


if __name__ == "__main__":
    unittest.main()
