"""Check the conformance-ROM decoders, manifest and runner without an emulator.

The decoders read verdicts out of synthetic M64+SAVE bodies laid out like this
core's states (little-endian RDRAM words, VI registers, GPRs); the runner runs
against a fake adapter that serves prepared end states. The per-sub-test
expectation checks live in emu_conformance_expectations_contract.py and run
from here, this file being the registered test.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
TOOLS = REPO / "tools"
sys.path.insert(0, str(TOOLS))
from conformance import run_test_roms as runner
from conformance import conditions, decoders, expectations  # noqa: E402
from conformance.decoders import GPRS, PATTERNS, VI_ORIGIN, VI_WIDTH  # noqa: E402
from savestate_bridge import RDRAM  # noqa: E402
sys.path.insert(0, str(Path(__file__).resolve().parent))
from emu_conformance_expectations_contract import ComparisonContract, UpdateContract  # noqa: E402,F401

RUNNER = TOOLS / "conformance" / "run_test_roms.py"
MANIFEST = TOOLS / "conformance" / "test_roms.json"
FB = 0x100000


class Body:
    """A synthetic state body; RDRAM writes take N64 (big-endian) bytes."""

    def __init__(self) -> None:
        self.data = bytearray(GPRS + 32 * 8)
        self.data[:8] = b"M64+SAVE"

    def rdram(self, address: int, payload: bytes) -> None:
        assert address % 4 == 0 and len(payload) % 4 == 0
        for i in range(0, len(payload), 4):
            (word,) = struct.unpack(">I", payload[i:i + 4])
            struct.pack_into("<I", self.data, RDRAM + address + i, word)

    def vi(self, origin: int, width: int) -> None:
        struct.pack_into("<I", self.data, VI_ORIGIN, origin)
        struct.pack_into("<I", self.data, VI_WIDTH, width)

    def gpr(self, index: int, value: int) -> None:
        struct.pack_into("<q", self.data, GPRS + 8 * index, value)

    def cell(self, x: int, y: int, text: str, width: int) -> None:
        for row, pixels in enumerate(PATTERNS[text]):
            self.rdram(FB + ((y + row) * width + x) * 4, pixels)

    def bytes(self) -> bytes:
        return bytes(self.data)


def krom_body(cells, width=640) -> bytes:
    body = Body()
    body.vi(0xA0000000 | FB, width)
    for x, y, text in cells:
        body.cell(x, y, text, width)
    return body.bytes()


class DecoderContract(unittest.TestCase):
    REFERENCE = [[528, 32, "PASS"], [528, 56, "PASS"], [88, 56, "PASS"]]

    def test_krom_matches_reference_cells(self):
        verdict = decoders.decode_krom(krom_body(self.REFERENCE), self.REFERENCE)
        self.assertEqual(verdict.status, "pass", verdict.detail)
        self.assertEqual(verdict.observed["pass_cells"], 3)

    def test_krom_fail_cell_fails(self):
        cells = self.REFERENCE[:2] + [[88, 56, "FAIL"]]
        verdict = decoders.decode_krom(krom_body(cells), self.REFERENCE)
        self.assertEqual(verdict.status, "fail")
        self.assertIn("(88,56)", verdict.detail)

    def test_krom_compares_counts_not_positions(self):
        # Upstream screenshots can sit a pixel or two off the framebuffer grid.
        shifted = [[x, y + 1, text] for x, y, text in self.REFERENCE]
        self.assertEqual(decoders.decode_krom(krom_body(self.REFERENCE), shifted).status, "pass")

    def test_krom_missing_rows_are_incomplete(self):
        verdict = decoders.decode_krom(krom_body(self.REFERENCE[:1]), self.REFERENCE)
        self.assertEqual(verdict.status, "incomplete")

    def test_krom_uses_vi_width_as_stride(self):
        cells = [[16, 8, "PASS"]]
        self.assertEqual(decoders.decode_krom(krom_body(cells, width=400), cells).status, "pass")
        # A cell drawn with another stride is not a cell.
        body = Body()
        body.vi(FB, 640)
        body.cell(16, 8, "PASS", 400)
        self.assertEqual(decoders.decode_krom(body.bytes(), cells).status, "incomplete")

    def test_krom_cell_split_across_rows_is_not_found(self):
        width = 320
        fb = bytearray(width * 16 * 4)
        for row, pixels in enumerate(PATTERNS["PASS"]):
            start = ((row + 1) * width - 8) * 4  # starts 8 pixels before the right edge
            fb[start:start + len(pixels)] = pixels
        self.assertEqual(decoders.find_krom_cells(bytes(fb), width), [])

    def test_dillon_reads_r30(self):
        for value, status in ((-1, "pass"), (0, "incomplete"), (7, "fail")):
            body = Body()
            body.gpr(30, value)
            body.gpr(29, -1)
            self.assertEqual(decoders.decode_dillon(body.bytes()).status, status, value)

    def systemtest_body(self, *texts: str) -> bytes:
        body = Body()
        address = 0x200000
        for text in texts:
            raw = text.encode() + b"\x00" * (-len(text) % 4 or 4)
            body.rdram(address, raw)
            address += len(raw) + 64
        return body.bytes()

    def test_systemtest_summary_and_failed_names(self):
        passed = self.systemtest_body(
            "n64-systemtest 3.0.0 (base=1 timing=0 cycle=0 cp0-hazards=0)\n"
            "Finished in 12.40s. Base: Failed 0 of 1125 tests (100% success rate)\n")
        verdict = decoders.decode_systemtest(passed)
        self.assertEqual((verdict.status, verdict.observed["total"]), ("pass", 1125))

        failed = self.systemtest_body(
            "Test 'TLB: Read after 4k page' failed: expected TLBL\n",
            "Test 'Syscall'(1) failed with exception: Reserved\n",
            "Finished in 12.40s. Base: Failed 2 of 1125 tests (99% success rate)\n")
        verdict = decoders.decode_systemtest(failed)
        self.assertEqual(verdict.status, "fail")
        self.assertEqual(verdict.observed["failed_tests"], ["Syscall(1)", "TLB: Read after 4k page"])

        self.assertEqual(decoders.decode_systemtest(Body().bytes()).status, "incomplete")

    SYSTEMTEST_LOG = (
        "[libretro INFO] mupen64plus: isviewer: Running StartupTest...\n"
        "[libretro INFO] mupen64plus: isviewer: Running RSP BREAK (within delay slot of a branch that wasn't taken)...\n"
        "[libretro INFO] mupen64plus: isviewer: Running MULT...\n"
        "[libretro INFO] mupen64plus: isviewer: Test 'MULT' with '(1, 2)' failed: a == b expected, but a=[\n"
        "[libretro INFO] mupen64plus: isviewer:     0x1,\n"
        "[libretro INFO] mupen64plus: isviewer: ]. Result\n"
        "[libretro INFO] mupen64plus: isviewer: \n"
        "[libretro INFO] mupen64plus: isviewer: Test 'MULT' with '(3, 4)' failed with exception: Overflow\n")

    def test_systemtest_log_lists_every_test(self):
        log = self.SYSTEMTEST_LOG + (
            "[libretro INFO] mupen64plus: isviewer: n64-systemtest 3.0.0 (base=1 timing=0 cycle=0 cp0-hazards=0)\n"
            "[libretro INFO] mupen64plus: isviewer: Finished in 9.10s. Base: Failed 2 of 4 tests (50% success rate)\n")
        verdict = decoders.decode("systemtest", Body().bytes(), {}, log)
        self.assertEqual(verdict.status, "fail", verdict.detail)
        self.assertEqual((verdict.observed["failed"], verdict.observed["total"]), (2, 4))
        statuses = {t["name"]: t["status"] for t in verdict.observed["tests"]}
        self.assertEqual(statuses, {"StartupTest": "pass", "MULT": "fail",
                                    "RSP BREAK (within delay slot of a branch that wasn't taken)": "pass"})
        mult = verdict.observed["tests"][2]["failures"]
        self.assertEqual(len(mult), 2)
        self.assertTrue(mult[0].startswith("with '(1, 2)' failed: a == b expected") and mult[0].endswith("]. Result"))
        self.assertEqual(mult[1], "with '(3, 4)' failed with exception: Overflow")

    def test_systemtest_log_names_where_the_rom_stopped(self):
        verdict = decoders.decode("systemtest", Body().bytes(), {}, self.SYSTEMTEST_LOG)
        self.assertEqual(verdict.status, "incomplete")
        self.assertEqual(verdict.observed["stopped_in"], "MULT")
        self.assertEqual(verdict.observed["tests"][2]["status"], "unfinished")
        # Without IS-Viewer lines the RDRAM scan still applies.
        state = self.systemtest_body("Finished in 1.00s. Base: Failed 0 of 3 tests (100% success rate)\n")
        self.assertEqual(decoders.decode("systemtest", state, {}, "no viewer output\n").status, "pass")

    def test_systemtest_feature_build_summaries(self):
        # Feature builds report their own categories, the first on the
        # "Finished in" line and the rest on the lines after it.
        log = ("[x] isviewer: Running Timing: Just NOPs...\n"
               "[x] isviewer: Test 'Timing: Just NOPs' with '3' failed: Measured cycles: 23 expected 3\n"
               "[x] isviewer: Running Count (overflow)...\n"
               "[x] isviewer: n64-systemtest 3.0.0 (base=0 timing=1 cycle=1 cp0-hazards=0)\n"
               "[x] isviewer: Finished in 0.50s. Timing: Failed 1 of 2 tests (50% success rate)\n"
               "[x] isviewer: Cycle: Failed 0 of 6 tests (100% success rate)\n"
               "[x] isviewer: \n")
        verdict = decoders.decode("systemtest", Body().bytes(), {}, log)
        self.assertEqual(verdict.status, "fail", verdict.detail)
        self.assertEqual(verdict.observed["categories"], {"Timing": [1, 2], "Cycle": [0, 6]})
        self.assertEqual((verdict.observed["failed"], verdict.observed["total"]), (1, 8))
        self.assertEqual(verdict.observed["failed_tests"], ["Timing: Just NOPs"])
        empty = decoders.decode("systemtest", Body().bytes(), {}, "[x] isviewer: Done, but no tests were executed\n")
        self.assertEqual(empty.status, "fail")
        state = self.systemtest_body("Finished in 0.50s. CP0-hazards: Failed 2 of 5 tests (60% success rate)\n")
        verdict = decoders.decode_systemtest(state)
        self.assertEqual((verdict.status, verdict.observed["categories"]), ("fail", {"CP0-hazards": [2, 5]}))

    def test_isviewer_pieces_are_joined(self):
        log = ("x isviewer+ Test 'a' fai\n"
               "unrelated line\n"
               "x isviewer: led: why\n")
        self.assertEqual(decoders.isviewer_lines(log), ["Test 'a' failed: why"])

    def test_rejects_foreign_body(self):
        with self.assertRaises(decoders.DecodeError):
            decoders.decode_dillon(b"RASTATE\x01" + bytes(64))


class ManifestContract(unittest.TestCase):
    def test_manifest_is_consistent(self):
        manifest = json.loads(MANIFEST.read_text())
        self.assertEqual(manifest["schema"], "n64-conformance-roms/2")
        suites = manifest["suites"]
        ids = [t["id"] for t in manifest["tests"]]
        self.assertEqual(len(ids), len(set(ids)), "duplicate test ids")
        for test in manifest["tests"]:
            self.assertRegex(test["id"], r"^[A-Za-z0-9._-]+$")
            self.assertRegex(test["sha256"], r"^[0-9a-f]{64}$")
            self.assertIn(test["suite"], suites)
            self.assertFalse(Path(test["path"]).is_absolute() or ".." in Path(test["path"]).parts)
            if "build_features" in test:
                self.assertEqual(suites[test["suite"]]["fetch"]["kind"], "build", test["id"])
            if suites[test["suite"]]["decoder"] == "krom":
                cells = test["reference_cells"]
                self.assertTrue(cells, test["id"])
                self.assertTrue(all(c[2] in ("PASS", "FAIL") for c in cells), test["id"])
        for name, suite in suites.items():
            self.assertIn(suite["decoder"], ("krom", "dillon", "systemtest"), name)
            self.assertIn(suite["fetch"]["kind"], ("github-raw", "zip", "build"), name)
            for key in ("source", "version", "license", "redistribution"):
                self.assertTrue(suite.get(key), f"{name}.{key}")
            self.assertIsInstance(suite.get("gating", True), bool, name)
        subtest_roms = {t["id"]: t for t in manifest["tests"]
                        if suites[t["suite"]]["decoder"] in decoders.SUBTEST_DECODERS}
        for entry in manifest["known_failures"]:
            self.assertIn(entry["test"], ids)
            self.assertTrue(entry["conditions"] and all(map(conditions.valid_pattern, entry["conditions"])), entry)
            self.assertIn(entry.get("cause", "unclassified"), ("reference", "emulator", "unclassified"), entry)
            self.assertTrue(entry["reason"], entry)
            # Sub-test ROMs are gated per sub-test; a whole-ROM waiver would hide new failures.
            self.assertNotIn(entry["test"], subtest_roms, entry)
        for test_id, test in subtest_roms.items():
            expectation = expectations.load(test_id)
            self.assertIsNotNone(expectation, f"{test_id} has no expectation file")
            self.assertEqual(expectation["rom_sha256"], test["sha256"], f"{test_id}: expectation is for another ROM")


FAKE_ADAPTER = r'''#!/usr/bin/env python3
import json, os, shutil, sys
from pathlib import Path

plan = json.loads(os.environ.get("FAKE_ADAPTER_PLAN", "{}"))
sub, rest, opts = sys.argv[1], sys.argv[2:], {}
while rest:
    if rest[0].startswith("--") and len(rest) > 1 and not rest[1].startswith("--"):
        opts[rest[0]] = rest[1]
        del rest[:2]
    else:
        del rest[:1]
if sub == "doctor":
    raise SystemExit(0)
bundle = Path(opts["--bundle-dir"])
state = bundle / "fake.json"
if sub == "start":
    stem = Path(opts["--rom"]).stem
    engines = {"dynamic_recompiler": "Dynamic Recompiler", "cached_interpreter": "Cached Interpreter",
               "pure_interpreter": "Pure Interpreter"}
    engine = plan.get("engine", {}).get(stem, engines[os.environ["PARALLEL_N64_CPUCORE_OVERRIDE"]])
    (bundle / "logs").mkdir(parents=True, exist_ok=True)
    rsp = plan.get("rsp", {}).get(stem, os.environ.get("PARALLEL_N64_RSPPLUGIN_OVERRIDE", ""))
    (bundle / "core-options.launch.opt").write_text(f'parallel-n64-rspplugin = "{rsp}"\n')
    rsp_name = plan.get("rsp_log", {}).get(stem, {"cxd4": "CXD4", "parallel": "paraLLEl-RSP"}.get(rsp))
    log = f"[libretro INFO] mupen64plus: Starting R4300 emulator: {engine}\n"
    if rsp_name:
        log += f"[libretro INFO] mupen64plus: Starting RSP: {rsp_name}\n"
    if os.environ.get("PARALLEL_N64_ISVIEWER") == "1":
        log += "".join(f"[libretro INFO] mupen64plus: isviewer: {line}\n" for line in plan.get("isviewer", {}).get(stem, []))
    (bundle / "logs/retroarch.log").write_text(log)
    state.write_text(json.dumps({"stem": stem, "frame": 0}))
    raise SystemExit(0)
st = json.loads(state.read_text())
if sub == "status":
    print(f"GET_STATUS PAUSED n64,{st['stem']},crc32=1,frame={st['frame']}")
elif sub == "send":
    verb, *args = opts["--command"].split()
    if verb == "STEP_FRAME":
        st["frame"] += int(args[0])
    print("[SRAM] Saved successfully to savefile" if verb == "SAVE_FILES" else opts["--command"])
elif sub == "save-slot":
    target = bundle / "states/ParaLLEish" / f"{st['stem']}.state{opts['--slot']}"
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(plan["bodies"][st["stem"]], target)
elif sub == "stop":
    print("[interactive] session exited cleanly.")
state.write_text(json.dumps(st))
'''


class RunnerContract(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.adapter = self.root / "fake_adapter.py"
        self.adapter.write_text(FAKE_ADAPTER)
        self.adapter.chmod(0o755)
        for name in ("retroarch", "base.cfg"):
            (self.root / name).write_bytes(name.encode())
        # The strings a core built with both RSPs exports, and its library version.
        (self.root / "core.so").write_bytes(b"\x00cxd4DoRspCycles\x00parallelRSPDoRspCycles\x002.0-rc2 1234abcd\x00")
        (self.root / "cxd4-only.so").write_bytes(b"\x00cxd4DoRspCycles\x00")
        self.roms = self.root / "roms"
        (self.roms / "dillon").mkdir(parents=True)
        tests, bodies = [], {}
        for stem, r30 in (("good", -1), ("bad", 3), ("known", 2), ("wrongengine", -1)):
            rom = stem.encode() * 8
            (self.roms / "dillon" / f"{stem}.z64").write_bytes(rom)
            tests.append({"id": f"dillon.{stem}", "suite": "dillon", "path": f"{stem}.z64",
                          "sha256": hashlib.sha256(rom).hexdigest()})
            body = Body()
            body.gpr(30, r30)
            bodies[stem] = str(self.root / f"{stem}.body")
            Path(bodies[stem]).write_bytes(body.bytes())
        tests.append({"id": "dillon.unstaged", "suite": "dillon", "path": "unstaged.z64", "sha256": "0" * 64})
        self.plan = {"bodies": bodies, "engine": {"wrongengine": "Pure Interpreter"}}
        self.manifest = self.root / "manifest.json"
        self.manifest.write_text(json.dumps({
            "schema": "n64-conformance-roms/2",
            "suites": {"dillon": {"title": "Dillon", "decoder": "dillon", "frames": 30,
                                  "fetch": {"kind": "zip"}}},
            "tests": tests,
            "known_failures": [{"test": "dillon.known", "conditions": ["dynamic_recompiler/*"], "reason": "listed"}],
        }))

    def tearDown(self):
        self.tmp.cleanup()

    def run_runner(self, out, *select, rsp="cxd4", core="core.so", extra=()):
        argv = [sys.executable, str(RUNNER), "--manifest", str(self.manifest), "--roms", str(self.roms),
                "--core", str(self.root / core), "--retroarch-bin", str(self.root / "retroarch"),
                "--base-config", str(self.root / "base.cfg"), "--runtime-class", "fake", "--rsp", rsp,
                "--out", str(self.root / out), "--adapter", str(self.adapter), "--orphan-grace", "0.2",
                "--no-capture", "--expectations", str(self.root / "expectations"), *extra]
        for selector in select:
            argv += ["--select", selector]
        env = {**os.environ, "FAKE_ADAPTER_PLAN": json.dumps(self.plan)}
        env.pop("PARALLEL_N64_CPUCORE_OVERRIDE", None)
        env.pop("PARALLEL_N64_RSPPLUGIN_OVERRIDE", None)
        result = subprocess.run(argv, capture_output=True, text=True, env=env, timeout=120)
        path = self.root / out / "results.jsonl"
        records = [json.loads(l) for l in path.read_text().splitlines()] if path.is_file() else []
        return result, {r["test"]: r for r in records}

    def test_outcomes_and_skips(self):
        result, records = self.run_runner("all")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        outcomes = {test: r["outcome"] for test, r in records.items()}
        self.assertEqual(outcomes, {"dillon.good": "pass", "dillon.bad": "fail", "dillon.known": "known-fail",
                                    "dillon.wrongengine": "fail"})
        self.assertIn("engine 'Pure Interpreter' started", records["dillon.wrongengine"]["detail"])
        # Passing and known-failing bundles are removed; failing ones stay for triage.
        self.assertIsNone(records["dillon.good"]["bundle"])
        self.assertTrue((self.root / "all" / records["dillon.bad"]["bundle"]).is_dir())
        report = (self.root / "all" / "report.md").read_text()
        self.assertIn("1 ROM(s) not staged (skipped): dillon.unstaged", report)
        self.assertNotIn("dillon.unstaged", records)

    def test_waiver_counts_and_session_errors(self):
        known = {"counts": {"pass": 4, "fail": 2}}
        self.assertEqual(runner.classify("fail", known, {"pass_cells": 4, "fail_cells": 2}), "known-fail")
        self.assertEqual(runner.classify("fail", known, {"pass_cells": 3, "fail_cells": 3}), "fail")
        for verdict in ("error", "incomplete", "wrong-engine"):
            self.assertEqual(runner.classify(verdict, {"reason": "old failure"}, {}), "fail")

    def test_known_failure_that_passes_is_stale(self):
        self.plan["bodies"]["known"] = self.plan["bodies"]["good"]
        result, records = self.run_runner("fixed", "dillon.known")
        self.assertEqual(result.returncode, 4, result.stdout + result.stderr)
        self.assertEqual(records["dillon.known"]["outcome"], "fixed")
        self.assertIn("stale expectations", result.stderr)

    def test_records_state_engine_and_rsp(self):
        result, records = self.run_runner("parallel", "dillon.good", rsp="parallel")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        record = records["dillon.good"]
        self.assertEqual((record["cpucore"], record["rsp"], record["condition"]),
                         ("dynamic_recompiler", "parallel", "dynamic_recompiler/parallel"))
        self.assertEqual((record["rsp_option"], record["core_build_commit"]), ("parallel", "1234abcd"))

    def test_known_failure_can_name_one_rsp(self):
        manifest = json.loads(self.manifest.read_text())
        manifest["known_failures"][0]["conditions"] = ["*/parallel"]
        self.manifest.write_text(json.dumps(manifest))
        _, on_parallel = self.run_runner("kp", "dillon.known", rsp="parallel")
        _, on_cxd4 = self.run_runner("kc", "dillon.known", rsp="cxd4")
        self.assertEqual((on_parallel["dillon.known"]["outcome"], on_cxd4["dillon.known"]["outcome"]),
                         ("known-fail", "fail"))

    def test_rsp_the_core_lacks_is_refused(self):
        # A core without paraLLEl-RSP would run CXD4 under a paraLLEl label.
        result, records = self.run_runner("lacks", "dillon.good", rsp="parallel", core="cxd4-only.so")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("contains only ['cxd4']", result.stderr)
        self.assertEqual(records, {})

    def test_core_options_that_select_another_rsp_are_refused(self):
        options = self.root / "other.opt"
        options.write_text('parallel-n64-rspplugin = "cxd4"\n')
        extra = self.root / "extra.cfg"
        extra.write_text(f'core_options_path = "{options}"\n')
        result, _ = self.run_runner("redirect", "dillon.good", rsp="parallel",
                                    extra=("--extra-append-config", str(extra)))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("selects RSP 'cxd4', not 'parallel'", result.stderr)

    def test_session_on_another_rsp_fails(self):
        self.plan["rsp"] = {"known": "parallel"}
        result, records = self.run_runner("wrongrsp", "dillon.known", rsp="cxd4")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertEqual((records["dillon.known"]["verdict"], records["dillon.known"]["outcome"]),
                         ("wrong-rsp", "fail"))

    def test_session_whose_core_logs_another_rsp_fails(self):
        # The launch option is right, but the core started the other RSP.
        self.plan["rsp_log"] = {"good": "paraLLEl-RSP"}
        result, records = self.run_runner("loggedrsp", "dillon.[gb]*", rsp="cxd4")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        good, bad = records["dillon.good"], records["dillon.bad"]
        self.assertEqual((good["rsp_option"], good["rsp_logged"], good["verdict"], good["outcome"]),
                         ("cxd4", "paraLLEl-RSP", "wrong-rsp", "fail"))
        self.assertIn("RSP 'paraLLEl-RSP' started, expected 'CXD4'", good["detail"])
        self.assertEqual((bad["rsp_logged"], bad["verdict"]), ("CXD4", "fail"))

    def test_partially_staged_suite_fails(self):
        result, records = self.run_runner("partial", "dillon.[gu]*")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertEqual(records["dillon.good"]["outcome"], "pass")
        self.assertIn("partially staged suite(s): dillon", result.stderr)

    def test_suite_env_reaches_the_session_and_its_log_is_decoded(self):
        manifest = json.loads(self.manifest.read_text())
        rom = b"systemtest" * 8
        (self.roms / "systemtest").mkdir()
        (self.roms / "systemtest" / "st.z64").write_bytes(rom)
        manifest["suites"]["systemtest"] = {"title": "systemtest", "decoder": "systemtest", "frames": 30,
                                            "fetch": {"kind": "build"}, "env": {"PARALLEL_N64_ISVIEWER": "1"}}
        manifest["tests"].append({"id": "systemtest.base", "suite": "systemtest", "path": "st.z64",
                                  "sha256": hashlib.sha256(rom).hexdigest()})
        self.manifest.write_text(json.dumps(manifest))
        self.plan["bodies"]["st"] = self.plan["bodies"]["good"]
        log = ["Running A...", "Running B...", "Test 'B' failed: no",
               "Finished in 1.00s. Base: Failed 1 of 2 tests (50% success rate)"]
        self.plan["isviewer"] = {"st": log}
        result, records = self.run_runner("st", "suite=systemtest")
        record = records["systemtest.base"]
        self.assertEqual((record["verdict"], record["outcome"]), ("fail", "fail"), record["detail"])
        self.assertEqual(record["observed"]["failed_tests"], ["B"])
        self.assertIn("no expectation file for systemtest.base", result.stdout)

        # B is expected to fail with CXD4 only.
        (self.root / "expectations").mkdir()
        expectation = expectations.build([{**record, "rsp": "cxd4"}], None, "seed 1234abcd", "2026-11-21", "1234abcd")
        (self.root / "expectations/systemtest.base.json").write_text(expectations.dump(expectation))
        result, records = self.run_runner("st-cxd4", "suite=systemtest")
        self.assertEqual((result.returncode, records["systemtest.base"]["outcome"]), (0, "known-fail"),
                         result.stdout + result.stderr)
        self.plan["isviewer"]["st"] = ["Running A...", "Test 'A' failed: slow", *log[1:]]
        result, records = self.run_runner("st-regressed", "suite=systemtest")
        self.assertEqual((result.returncode, records["systemtest.base"]["outcome"]), (1, "fail"))
        self.assertIn("systemtest.base [dynamic_recompiler/cxd4]: REGRESSED 'A': failed: slow", result.stdout)
        self.plan["isviewer"]["st"] = ["Running A...", "Running B...",
                                       "Finished in 1.00s. Base: Failed 0 of 2 tests (100% success rate)"]
        result, records = self.run_runner("st-improved", "suite=systemtest")
        self.assertEqual((result.returncode, records["systemtest.base"]["outcome"]), (4, "improved"))

    def test_failures_of_a_non_gating_suite_are_reported(self):
        manifest = json.loads(self.manifest.read_text())
        rom = b"timing" * 8
        (self.roms / "timing").mkdir()
        (self.roms / "timing" / "t.z64").write_bytes(rom)
        manifest["suites"]["timing"] = {"title": "timing", "decoder": "systemtest", "frames": 30, "gating": False,
                                        "fetch": {"kind": "build"}, "env": {"PARALLEL_N64_ISVIEWER": "1"}}
        manifest["tests"].append({"id": "systemtest.timing", "suite": "timing", "path": "t.z64",
                                  "sha256": hashlib.sha256(rom).hexdigest()})
        self.manifest.write_text(json.dumps(manifest))
        self.plan["bodies"]["t"] = self.plan["bodies"]["good"]
        self.plan["isviewer"] = {"t": ["Running A...", "Test 'A' failed: slow",
                                       "Finished in 1.00s. Timing: Failed 1 of 1 tests (0% success rate)"]}
        result, records = self.run_runner("timing", "suite=timing")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        record = records["systemtest.timing"]
        self.assertEqual((record["verdict"], record["outcome"]), ("fail", "reported"), record["detail"])
        self.assertTrue((self.root / "timing" / record["bundle"]).is_dir())

    def test_nothing_staged_skips(self):
        result, records = self.run_runner("unstaged", "dillon.unstaged")
        self.assertEqual(result.returncode, 77, result.stdout + result.stderr)
        self.assertEqual(records, {})
        self.assertRegex(result.stdout, re.compile(r"not staged \(skipped\): dillon.unstaged"))


if __name__ == "__main__":
    unittest.main()
