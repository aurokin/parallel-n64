"""Check the state ledger and its classified differential on synthetic end states."""
import contextlib
import hashlib
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "tools"))
sys.path.insert(0, str(REPO / "tools/regression"))
import savestate_bridge as bridge  # noqa: E402
import state_ledger as ledger  # noqa: E402

CONDITION = "off:fake-1x"
STATUS = bridge.CP0_STATUS
CAUSE = ledger.CP0_BASE + 13 * 4
FCR31 = bridge.CP1_REGS + 32 * 8 + 4
# Saved thread context in guest memory: Cause, FCSR, then a double at an 8-aligned address.
SAVED_CAUSE, SAVED_FCSR, SAVED_DOUBLE = 0x1000, 0x1004, 0x2000


def body(trailers=(), **words):
    """A body of this core's layout: zeros, a one-event queue, PRDP, then `trailers`."""
    data = bytearray(ledger.FIXED_END)
    data[:8] = bridge.MAGIC
    struct.pack_into(">I", data, 8, bridge.OURS_VERSION)
    queue = bytearray(bridge.EVENT_QUEUE_SAVE_SIZE)
    struct.pack_into("<3I", queue, 0, bridge.VI_INT, 5000, bridge.EVENT_END)
    data += queue + b"PRDP" + struct.pack("<2I", 1, 7)
    for tag, payload in trailers:
        data += tag + struct.pack("<2I", 1, len(payload)) + payload
    return bytes(data)


def edit(data, *patches):
    """`data` with (offset, format, value) patches applied."""
    out = bytearray(data)
    for offset, layout, value in patches:
        struct.pack_into(layout, out, offset, value)
    return bytes(out)


def rdram(address):
    return bridge.RDRAM + address


# The release-like base: Cause.CE set live and saved, a clean FCSR, a double whose
# high word holds a stale odd half, and a value in the odd slot FPR 5 (FR = 0).
BASE = edit(body(), (CAUSE, "<I", 0x10000400), (rdram(SAVED_CAUSE), "<I", 0x10000400),
            (FCR31, "<I", 0x01000800), (rdram(SAVED_FCSR), "<I", 0x01000800),
            (rdram(SAVED_DOUBLE), "<I", 0x3FF00000), (rdram(SAVED_DOUBLE + 4), "<I", 0x12345678),
            (bridge.CP1_REGS + 5 * 8, "<Q", 0x4048000000000000))
# The candidate after the declared accuracy changes, each visible in every copy.
MOVED = edit(body(trailers=((b"PRCP", b"\x01" * 16),)),
             (CAUSE, "<I", 0x00000400), (rdram(SAVED_CAUSE), "<I", 0x00000400),
             (FCR31, "<I", 0x01000804), (rdram(SAVED_FCSR), "<I", 0x01000804),
             (rdram(SAVED_DOUBLE), "<I", 0), (rdram(SAVED_DOUBLE + 4), "<I", 0x12345678),
             (bridge.TLB_ENTRIES + 31 * bridge.TLB_ENTRY_SIZE + 6, "<H", 0x07FE))
CLASSES = [
    {"name": "new-trailer", "cause": "aaaa111 savestate chunk", "kind": "trailer", "tags": ["PRCP"], "change": "added"},
    {"name": "cause-ce", "cause": "bbbb222 Cause.CE", "kind": "xor", "sections": ["cp0", "rdram"],
     "xor": "0x10000000", "old_set": "0x10000000", "old_clear": "0x20000000"},
    {"name": "fcsr-flags", "cause": "cccc333 flag tracking", "kind": "bits", "sections": ["fcr", "rdram"],
     "mask": "0x0003f07c", "below": "0x02000000"},
    {"name": "odd-half", "cause": "dddd444 FR=0 register file", "kind": "double_high_word", "present": "base"},
    {"name": "hidden-odd-fpr", "cause": "dddd444 FR=0 register file", "kind": "hidden_odd_fpr"},
    {"name": "tlb-vpn2", "cause": "eeee555 whole VPN2", "kind": "tlb_field", "fields": ["vpn2", "r"]},
]


def classes(*specs):
    return [ledger.parse_class(spec) for spec in specs]


class Differential(unittest.TestCase):
    def residue(self, new, declared=CLASSES, scenario="scene"):
        by_class, residue, _ = ledger.classify(ledger.Pair(scenario, BASE, new), classes(*declared))
        return dict(by_class), [d.describe() for d in residue]

    def test_every_section_of_the_body_is_compared(self):
        edits = {
            "header": (12, "B", 9), "registers": (396, "B", 9), "rdram": (rdram(0x7FFFFC), "<I", 9),
            "devices": (ledger.RDRAM_END + 0x10, "B", 9), "llbit": (ledger.GPR_BASE - 4, "<I", 1),
            "gpr": (ledger.GPR_BASE + 15 * 8, "<Q", 9), "cp0": (ledger.CP0_BASE + 9 * 4, "<I", 9),
            "mult": (ledger.CP0_BASE + 128 + 8, "<Q", 9), "fpr": (bridge.CP1_REGS + 4 * 8, "<Q", 9),
            "fcr": (bridge.CP1_REGS + 256, "<I", 9), "tlb": (bridge.TLB_ENTRIES + 52 + 27, "B", 3),
            "schedule": (ledger.TLB_END + 4, "<I", 9), "queue": (ledger.FIXED_END + 4, "B", 9),
        }
        changed = edit(BASE, *edits.values()) + b"PRXX" + struct.pack("<2I", 1, 2) + b"ab"
        found = {d.section: d for d in ledger.differences(BASE, changed)}
        self.assertEqual(set(found), set(edits) | {"trailers"})
        self.assertEqual({name: found[name].index for name in ("rdram", "gpr", "cp0", "fpr", "fcr", "schedule")},
                         {"rdram": 0x7FFFFC, "gpr": 15, "cp0": 9, "fpr": 4, "fcr": 0, "schedule": "next_interrupt"})
        self.assertEqual(found["tlb"].describe(), "tlb[1.r] 0x0 -> 0x3")
        self.assertEqual((found["trailers"].index, found["trailers"].old), ("PRXX", None))
        self.assertEqual(list(ledger.differences(BASE, BASE)), [])
        with self.assertRaisesRegex(ledger.StateError, "not a complete M64"):
            list(ledger.differences(BASE, BASE[:1000]))

    def test_declared_classes_account_for_every_difference(self):
        by_class, residue = self.residue(MOVED)
        self.assertEqual(residue, [])
        self.assertEqual(by_class, {"new-trailer": 1, "cause-ce": 2, "fcsr-flags": 2, "odd-half": 1,
                                    "hidden-odd-fpr": 1, "tlb-vpn2": 2})

    def test_a_change_that_only_resembles_a_class_is_residue(self):
        cases = {
            # The same XOR on a word whose CE field was not 1.
            "rdram[0x3000] 0x30000000 -> 0x20000000": (
                edit(BASE, (rdram(0x3000), "<I", 0x30000000)), (rdram(0x3000), "<I", 0x20000000)),
            # Flag bits moving in a word too large to be an FCSR.
            "rdram[0x3000] 0x80000800 -> 0x80000804": (
                edit(BASE, (rdram(0x3000), "<I", 0x80000800)), (rdram(0x3000), "<I", 0x80000804)),
            # A high word that changed between two non-zero values: landing 2 counted
            # 348 such words of a rounding change as odd halves.
            "rdram[0x2000] 0x3ff00000 -> 0x3ff00001": (BASE, (rdram(SAVED_DOUBLE), "<I", 0x3FF00001)),
            # An even FPR is a register in either FR mode.
            "fpr[4] 0x0 -> 0x4248000000000000": (BASE, (bridge.CP1_REGS + 4 * 8, "<Q", 0x4248000000000000)),
            # Another TLB field.
            "tlb[0.asid] 0x0 -> 0x7": (BASE, (bridge.TLB_ENTRIES + 9, "B", 7)),
        }
        for expected, (old, patch) in cases.items():
            with self.subTest(expected=expected):
                pair = ledger.Pair("scene", old, edit(old, patch))
                _, residue, _ = ledger.classify(pair, classes(*CLASSES))
                self.assertEqual([d.describe() for d in residue], [expected])

    def test_an_odd_fpr_slot_is_a_register_once_fr_is_set(self):
        fr_set = edit(BASE, (STATUS, "<I", bridge.CP0_STATUS_FR))
        pair = ledger.Pair("scene", fr_set, edit(fr_set, (bridge.CP1_REGS + 5 * 8, "<Q", 0)))
        _, residue, _ = ledger.classify(pair, classes(*CLASSES))
        self.assertEqual([d.section for d in residue], ["fpr"])

    def test_bisected_residue_is_declared_for_its_scenarios_only(self):
        rounding = edit(MOVED, (rdram(0x451C0), "<I", 0xFFFCFFFD), (ledger.RDRAM_END + 0x500, "B", 4))
        bisected = {"name": "x87-rounding", "cause": "ffff666 shared COP1 arithmetic (adjacent-commit bisect)",
                    "kind": "attributed", "scenarios": ["conker-*"], "sections": ["rdram", "devices"]}
        self.assertEqual(self.residue(rounding, [*CLASSES, bisected], scenario="conker-053740")[1], [])
        self.assertEqual(len(self.residue(rounding, [*CLASSES, bisected], scenario="mk64-095652")[1]), 2)

    def test_a_class_must_name_its_cause_and_a_known_shape(self):
        for spec, message in (
                ({"name": "x", "kind": "xor", "section": "rdram", "xor": 1}, "cause"),
                ({"name": "x", "cause": "abc", "kind": "similar", "section": "rdram"}, "unknown kind"),
                ({"name": "x", "cause": "abc", "kind": "xor", "xor": 1}, "needs `section`"),
                ({"name": "x", "cause": "abc", "kind": "xor", "section": "ram", "xor": 1}, "unknown section"),
                ({"name": "x", "cause": "abc", "kind": "attributed"}, "needs `scenarios`"),
                ({"name": "x", "cause": "abc", "kind": "tlb_field", "fields": ["vpn"]}, "TLB entry fields")):
            with self.subTest(spec=spec), self.assertRaisesRegex(ledger.StateError, message):
                ledger.parse_class(spec)


class LedgerCommands(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.classes = self.root / "classes.json"
        self.classes.write_text(json.dumps({"schema": ledger.CLASSES_SCHEMA, "classes": CLASSES}))

    def tearDown(self):
        self.tmp.cleanup()

    def run_dir(self, name, bodies, condition=CONDITION, exit_class="clean"):
        """A run_scenarios output directory holding one retained end state per scenario."""
        out = self.root / name
        records = []
        for scenario, data in bodies.items():
            bundle = Path("bundles") / f"{scenario}__off"
            (out / bundle / "states/ParaLLEish").mkdir(parents=True)
            (out / bundle / "states/ParaLLEish/Game.state2").write_bytes(data)
            records.append({"scenario": scenario, "condition": condition, "exit_class": exit_class,
                            "end_state_sha256": hashlib.sha256(data).hexdigest(), "end_savefile_sha256": None,
                            "frames_run": 120, "core_sha256": "c" * 64, "bundle": str(bundle)})
        (out / "results.jsonl").write_text("".join(json.dumps(record) + "\n" for record in records))
        return out

    def call(self, *argv):
        output = io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            status = ledger.main([str(arg) for arg in argv])
        return status, output.getvalue()

    def test_state_neutral_change_must_reproduce_the_ledger(self):
        book = self.root / "ledger"
        status, output = self.call("record", "--ledger", book, "--build", "1111111",
                                   self.run_dir("release", {"a": BASE, "b": BASE}))
        self.assertEqual(status, 0, output)
        # Two scenarios that end in the same state share one stored body.
        self.assertEqual(len(list((book / "bodies").iterdir())), 1)
        status, output = self.call("diff", book, self.run_dir("same", {"a": BASE, "b": BASE}), "--effect", "neutral")
        self.assertEqual(status, 0, output)
        self.assertIn("2 equal", output)
        status, output = self.call("diff", book, self.run_dir("moved", {"a": BASE, "b": MOVED}),
                                   "--effect", "neutral")
        self.assertEqual(status, 1, output)
        self.assertIn("1 end states moved under a state-neutral declaration", output)
        self.assertIn("residue: b ", output)

    def test_state_moving_change_passes_by_class_and_stops_on_residue(self):
        book = self.root / "ledger"
        self.call("record", "--ledger", book, "--build", "1111111", self.run_dir("release", {"a": BASE, "b": BASE}))
        report = self.root / "out/differential.json"
        status, output = self.call("diff", book, self.run_dir("candidate", {"a": MOVED, "b": MOVED, "c": MOVED}),
                                   "--effect", "moving", "--classes", self.classes, "--report", report)
        self.assertEqual(status, 0, output)
        self.assertIn("| cause-ce | bbbb222 Cause.CE | 4 | 2 |", output)
        document = json.loads(report.read_text())
        self.assertEqual(document["counts"], {"equal": 0, "classified": 2, "residue": 0, "new": 1})
        stray = edit(MOVED, (ledger.GPR_BASE + 2 * 8, "<Q", 0x397))
        status, output = self.call("diff", book, self.run_dir("stray", {"a": MOVED, "b": stray}),
                                   "--effect", "moving", "--classes", self.classes, "--report", report)
        self.assertEqual(status, 1, output)
        self.assertIn("gpr[2] 0x0 -> 0x397", output)
        rows = {row["scenario"]: row for row in json.loads(report.read_text())["scenarios"]}
        self.assertEqual((rows["a"]["status"], rows["b"]["status"]), ("classified", "residue"))
        self.assertEqual(rows["b"]["residue"], [{"section": "gpr", "index": 2, "old": 0, "new": 0x397}])

    def test_a_run_without_a_clean_end_state_is_not_a_pass(self):
        book, release = self.root / "ledger", self.run_dir("release", {"a": BASE, "b": BASE})
        self.call("record", "--ledger", book, "--build", "1111111", release)

        def candidate(name, **b):
            out = self.run_dir(name, {"a": BASE, "b": BASE})
            records = [json.loads(line) for line in (out / "results.jsonl").read_text().splitlines()]
            records[1].update(b)
            (out / "results.jsonl").write_text("".join(json.dumps(record) + "\n" for record in records))
            return self.call("diff", book, out, "--effect", "neutral")

        status, output = candidate("crashed", exit_class="nonzero")
        self.assertEqual(status, 1, output)
        self.assertIn("no clean end state: b (nonzero)", output)
        self.assertIn("FAIL: 1 candidate runs have no clean end state", output)
        status, output = candidate("stateless", end_state_sha256=None)
        self.assertEqual(status, 1, output)
        self.assertIn("no clean end state: b (no end state)", output)
        # A scenario that saves no state by design is in neither side.
        status, output = candidate("by-design", scenario="c", end_state_sha256=None)
        self.assertEqual(status, 0, output)
        # A short lane against a full ledger passes and says what was left out.
        status, output = self.call("diff", book, self.run_dir("short", {"a": BASE}), "--effect", "neutral")
        self.assertEqual(status, 0, output)
        self.assertIn("PASS: every end state compared equals the base; 1 base scenarios were not run", output)

    def test_recording_keeps_one_generation(self):
        book = self.root / "ledger"
        self.call("record", "--ledger", book, "--build", "1111111", self.run_dir("release", {"a": BASE}))
        first = {p.name for p in (book / "bodies").iterdir()}
        status, output = self.call("record", "--ledger", book, "--build", "2222222",
                                   self.run_dir("candidate", {"a": MOVED}),
                                   self.run_dir("candidate-on", {"a": MOVED}, condition="on:fake-1x"))
        self.assertEqual(status, 0, output)
        index = json.loads((book / "index.json").read_text())
        self.assertEqual((index["build"], index["replaces"]["build"], len(index["entries"])), ("2222222", "1111111", 2))
        self.assertTrue(first.isdisjoint(p.name for p in (book / "bodies").iterdir()))
        self.assertEqual([p.name for p in self.root.iterdir() if p.name.startswith(".ledger")], [])
        # A directory that is not a ledger is never replaced, and a failed run records nothing.
        (self.root / "notes").mkdir()
        (self.root / "notes/keep.txt").write_text("keep")
        status, output = self.call("record", "--ledger", self.root / "notes", "--build", "3333333",
                                   self.root / "candidate")
        self.assertEqual((status, (self.root / "notes/keep.txt").read_text()), (2, "keep"), output)
        status, output = self.call("record", "--ledger", book, "--build", "3333333",
                                   self.run_dir("crashed", {"a": MOVED}, exit_class="nonzero"))
        self.assertEqual(status, 2, output)
        self.assertEqual(json.loads((book / "index.json").read_text())["build"], "2222222")

    def test_lanes_of_one_build_compare_by_scenario(self):
        default = self.run_dir("default", {"a": MOVED})
        other = self.run_dir("cxd4", {"a": MOVED}, condition="off:fake-1x:env-1234")
        status, output = self.call("diff", default, other, "--effect", "neutral")
        self.assertEqual(status, 2, output)  # no scenario shares a condition
        status, output = self.call("diff", default, other, "--effect", "neutral", "--key", "scenario")
        self.assertEqual(status, 0, output)
        # A relation that must cover its whole lane fails on a scenario the base never ran.
        wider = self.run_dir("cxd4-wider", {"a": MOVED, "b": MOVED}, condition="off:fake-1x:env-1234")
        relation = ("diff", default, wider, "--effect", "neutral", "--key", "scenario")
        self.assertEqual(self.call(*relation)[0], 0)
        status, output = self.call(*relation, "--require-base")
        self.assertEqual(status, 1, output)
        self.assertIn("1 candidate scenarios have no base entry: b", output)

    def test_a_body_that_does_not_match_its_record_is_refused(self):
        run = self.run_dir("tampered", {"a": BASE})
        next(run.rglob("*.state2")).write_bytes(MOVED)
        status, output = self.call("diff", self.run_dir("release", {"a": MOVED}), run, "--effect", "moving",
                                   "--classes", self.classes)
        self.assertEqual(status, 2, output)
        self.assertIn("does not hash to its recorded end state", output)


if __name__ == "__main__":
    unittest.main()
