"""Exercise tools/sweep/run.py against a fake adapter, without an emulator."""
import io
import json
import os
import re
from pathlib import Path
import contextlib
import sys
import shutil
import tempfile
import unittest
from unittest import mock
import zipfile

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "tools/sweep"))
import check_changes  # noqa: E402
import check_pictures  # noqa: E402
import check_progress  # noqa: E402
import report  # noqa: E402
import run  # noqa: E402

FIXTURES = REPO / "tests/emulator_behavior/fixtures/sweep"

# Mimics the interactive adapter subcommands run_scenarios uses. FAKE_SWEEP_PLAN
# picks the picture ("vary", "static", "black", "corrupt") and faults ("step_fail_at", "stop_fail").
FAKE_ADAPTER = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
from PIL import Image

plan = json.loads(os.environ.get("FAKE_SWEEP_PLAN", "{}"))
sub, rest, opts = sys.argv[1], sys.argv[2:], {}
while rest:
    if rest[0] in ("--start-paused", "--paused"):
        rest.pop(0)
    else:
        opts[rest[0]] = rest[1]
        del rest[:2]
if sub == "doctor":
    print("DOCTOR clean")
    raise SystemExit(0)
bundle = Path(opts["--bundle-dir"])
state_file = bundle / "fake.json"
with (bundle.parents[3] / "adapter-calls.log").open("a") as calls:
    calls.write(sub + "\n")
if sub == "start":
    (bundle / "captures").mkdir(parents=True, exist_ok=True)
    (bundle / "start-options.json").write_text(json.dumps(opts))
    (bundle / "logs/retroarch.log").write_text(plan.get("log", "[INFO] Content loaded\n"))
    state_file.write_text(json.dumps({"frame": 0}))
    raise SystemExit(0)
st = json.loads(state_file.read_text())
if sub == "status":
    print(f"GET_STATUS PAUSED n64,content,crc32=1,frame={st['frame']}")
elif sub == "send":
    command = opts["--command"]
    with (bundle / "commands.log").open("a") as out:
        out.write(command + "\n")
    if command.startswith("STEP_FRAME"):
        if "step_fail_at" in plan and st["frame"] >= plan["step_fail_at"]:
            print(f"{command} did not complete (still draining, or the session is not paused).", file=sys.stderr)
            raise SystemExit(1)
        st["frame"] += int(command.split()[1])
    print(command)
elif sub == "screenshot":
    shade = {"static": 90, "black": 0}.get(plan.get("image"), st["frame"] * 5 % 200)
    stalled = plan.get("image") == "stall" and st["frame"] > 20
    if stalled:
        shade = 90
    image = Image.new("RGB", (64, 48), (0, 0, 0))
    if plan.get("image") != "black":
        for i in range(4):
            image.paste((40 + shade, 60 * i, 200 - 40 * i), (16 * i, 0, 16 * i + 16, 48))
    if stalled:  # one scene that keeps flickering in a corner
        image.paste((st["frame"] * 3 % 256,) * 3, (0, 0, 4, 4))
    capture = bundle / "captures" / f"shot-{st['frame']:06d}.png"
    image.save(capture)
    if plan.get("image") == "corrupt":
        capture.write_bytes(b"not a png")
    print(capture)
elif sub == "stop":
    if plan.get("stop_fail"):
        print("[interactive] stop failed.", file=sys.stderr)
        raise SystemExit(1)
    print("[interactive] session exited cleanly.")
state_file.write_text(json.dumps(st))
'''

PATTERN = {"schema": "n64-sweep-input/1", "frames": 40, "captures": [10, 20, 30, 40], "hold_frames": 2,
           "frozen_min_captures": 3, "presses": [{"frame": 5, "input": "down"}, {"frame": 8, "input": "a"}]}


class SweepRun(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.adapter = self.root / "fake_adapter.py"
        self.adapter.write_text(FAKE_ADAPTER)
        self.adapter.chmod(0o755)
        for name in ("core.so", "retroarch"):
            (self.root / name).write_bytes(name.encode())
        self.library = self.root / "library"
        self.library.mkdir()
        (self.library / "Alpha (USA).z64").write_bytes(b"\x80\x37\x12\x40alpha")
        with zipfile.ZipFile(self.library / "Beta (Europe).zip", "w") as archive:
            archive.writestr("Beta (Europe).n64", b"\x40\x12\x37\x80beta")
            archive.writestr("readme.txt", b"not a rom")
        self.pattern = self.root / "pattern.json"
        self.pattern.write_text(json.dumps(PATTERN))
        self.out = self.root / "out"

    def tearDown(self):
        self.tmp.cleanup()

    def sweep(self, *extra, plan=None, check_options=False, env=None):
        argv = ["--roms", str(self.library), "--core", str(self.root / "core.so"), "--profile", "paralleish",
                "--retroarch-bin", str(self.root / "retroarch"), "--out", str(self.out),
                "--runtime-class", "fake-1x", "--input", str(self.pattern), "--adapter", str(self.adapter),
                *([] if check_options else ["--no-option-check"]), *extra]
        stdout, stderr = io.StringIO(), io.StringIO()
        with mock.patch.dict(os.environ, {"FAKE_SWEEP_PLAN": json.dumps(plan or {}), **(env or {})}), \
                contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            status = run.main(argv)
        return status, stdout.getvalue() + stderr.getvalue()

    def records(self):
        return {r["rom"]["name"]: r for r in (json.loads(p.read_text())
                                              for p in sorted(self.out.glob("runs/*/record.json")))}

    def starts(self):
        log = self.out / "adapter-calls.log"
        return log.read_text().split().count("start") if log.is_file() else 0

    def test_records_options_inputs_and_captures_per_rom(self):
        status, output = self.sweep()
        self.assertEqual(status, 0, output)
        records = self.records()
        self.assertEqual(sorted(records), ["Alpha (USA).z64", "Beta (Europe).zip"])
        beta = records["Beta (Europe).zip"]
        self.assertEqual((beta["verdict"], beta["frames_reached"], len(beta["captures"])), ("pass", 40, 4))
        self.assertEqual(beta["rom"]["member"], "Beta (Europe).n64")
        self.assertEqual(beta["options"]["requested"]["parallel-n64-pak1"], "memory")
        run_dir = self.out / "runs" / beta["key"]
        self.assertIn('parallel-n64-pak1 = "memory"', (run_dir / "core-options.opt").read_text())
        self.assertTrue((run_dir / "contact.jpg").is_file())
        bundle = run_dir / beta["bundle"]
        # The ROM is staged under a fixed content name; the frontend config points at the run's options.
        start = json.loads((bundle / "start-options.json").read_text())
        self.assertTrue(start["--rom"].endswith("/content.n64"))
        self.assertIn(f'core_options_path = "{run_dir / "core-options.opt"}"', (run_dir / "frontend.cfg").read_text())
        commands = (bundle / "commands.log").read_text().splitlines()
        self.assertEqual(commands[:3], ["STEP_FRAME 5", "SET_INPUT_PORT 0 0x20 0 32767 0 0", "STEP_FRAME 2"])
        self.assertEqual(beta["input"]["source"], "default")
        # report.py reads the records run.py writes.
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(report.main([str(self.out), "--out", str(self.root / "report")]), 0)
        self.assertIn("| out | paralleish |", (self.root / "report/summary.md").read_text())

    def test_reference_sweep_turns_a_stalled_pass_into_stalled(self):
        self.pattern.write_text(json.dumps({**PATTERN, "frames": 70, "captures": [10, 20, 30, 40, 50, 60, 70]}))
        candidate, self.out = self.out, self.root / "reference"
        self.assertEqual(self.sweep()[0], 0)
        self.assertEqual({r["verdict"] for r in self.records().values()}, {"pass"})
        reference, self.out = self.out, candidate
        # Without a reference the flickering scene is a mechanical pass.
        self.assertEqual(self.sweep(plan={"image": "stall"})[0], 0)
        alpha = self.records()["Alpha (USA).z64"]
        self.assertEqual((alpha["verdict"], alpha["progress"], alpha["reference"]), ("pass", None, None))
        # The rule over those retained records, with no session.
        with contextlib.redirect_stdout(io.StringIO()) as listing:
            self.assertEqual(check_progress.main([str(self.out), "--reference", str(reference)]), 1)
            self.assertEqual(check_progress.main([str(reference), "--reference", str(reference)]), 0)
        self.assertIn("stalled: Alpha (USA).z64: last scene change at frame 20", listing.getvalue())
        self.assertIn("2 compared, 2 stalled", listing.getvalue())
        status, output = self.sweep("--reference", str(reference), "--retry", "pass", plan={"image": "stall"})
        self.assertEqual(status, 0, output)
        # The retried run keeps its key; the earlier record moved aside with its directory.
        alpha = json.loads((self.out / "runs" / alpha["key"] / "record.json").read_text())
        self.assertEqual((alpha["verdict"], alpha["sub_class"]), ("stalled", "behind-reference"))
        self.assertEqual(alpha["scene_change_frames"], [20])
        self.assertEqual(alpha["missed_scene_change_frames"], [30, 40, 50, 60, 70])
        self.assertEqual(alpha["reference"]["core_sha256"], alpha["core_sha256"])
        # As a gate, a stall fails the sweep; a verdict the reference also had does not.
        status, output = self.sweep("--reference", str(reference), "--gate", plan={"image": "stall"})
        self.assertEqual(status, 1, output)
        self.assertIn("gate: Alpha (USA).z64: stalled", output)
        self.assertEqual(self.sweep("--reference", str(self.out), "--gate", plan={"image": "stall"})[0], 0)

    def test_the_gate_takes_a_failure_only_as_the_reference_had_it(self):
        frames = [600, 1200, 1800, 2400, 3000]

        def ended(verdict, sub_class=None, still=None):
            return {"verdict": verdict, "sub_class": sub_class, "static_from_frame": still,
                    "captures": [{"frame": frame} for frame in frames]}

        menu = ended("frozen", "advanced-then-static", 2400)
        for record, reference, failure in (
                (ended("pass"), menu, None),
                (menu, menu, None),
                (ended("frozen", "advanced-then-static", 1800), menu, None),
                (menu, None, "frozen (advanced-then-static)"),
                (menu, ended("pass"), "frozen (advanced-then-static); the reference: pass"),
                (ended("frozen", "advanced-then-static", 1200), menu,
                 "frozen (advanced-then-static) from frame 1200; the reference from frame 2400"),
                (ended("frozen", "static-from-start", 600), menu,
                 "frozen (static-from-start); the reference: frozen (advanced-then-static)")):
            self.assertEqual(run.gate_failure(record, reference), failure)

    def test_a_game_that_stands_still_has_stopped_only_if_the_reference_goes_on(self):
        def log(last, longest=60, count=1173):
            return {"log": f"Pictures: {count} new in 4800 fields, the last at field {last}; "
                           f"at most {longest} fields between two.\n"}

        def check(*argv):
            with contextlib.redirect_stdout(io.StringIO()) as out:
                return check_pictures.main([str(a) for a in argv]), out.getvalue()

        candidate, going, waiting = self.out, self.root / "going", self.root / "waiting"
        for directory, last in ((candidate, 2359), (going, 4798), (waiting, 2400)):
            self.out = directory
            self.assertEqual(self.sweep(plan=log(last))[0], 0)
        roms = self.root / "still.txt"
        self.assertEqual(check(candidate, "--roms-out", roms)[0], 0)
        self.assertEqual(roms.read_text().count("\n"), 2)
        status, output = check(candidate, "--reference", going)
        self.assertEqual(status, 1)
        self.assertIn("stopped: Alpha (USA).z64: no new picture after field 2359 of 4800", output)
        self.assertEqual(check(candidate, "--reference", waiting)[0], 0)
        self.assertEqual(check(going, "--reference", candidate)[0], 0)
        self.assertEqual(check(candidate, "--reference", self.root / "none")[0], 2)
        # A stopped game whose retry left no record: the run moved aside is no result, and the game is not fine either.
        retried = self.root / "retried"
        shutil.copytree(candidate, retried)
        for run_dir in list((retried / "runs").iterdir()):
            run_dir.rename(run_dir.with_name(f"{run_dir.name}.previous-1"))
            shutil.copytree(next((going / "runs").glob(run_dir.name)), run_dir)
        self.assertEqual(check(retried, "--reference", going)[0], 0)
        (run_dir / "record.json").unlink()
        status, output = check(retried, "--reference", going)
        self.assertEqual(status, 2)
        self.assertIn(f"unfinished run: {run_dir}", output)
        # A pause in the middle counts too, if it is seconds longer than the reference's.
        paused, loading = self.root / "paused", self.root / "loading"
        for directory, longest in ((paused, 876), (loading, 700)):
            self.out = directory
            self.assertEqual(self.sweep(plan=log(4798, longest))[0], 0)
        self.assertEqual(check(paused, "--roms-out", roms)[0], 0)
        self.assertEqual(roms.read_text().count("\n"), 2)
        status, output = check(paused, "--reference", going)
        self.assertEqual(status, 1)
        self.assertIn("paused longer: Alpha (USA).z64: no new picture for 876 fields; the reference for at most 60", output)
        self.assertEqual(check(paused, "--reference", loading)[0], 0)
        # A reference still loading at its end (Quake II: 565 fields against 416) paused for that long too.
        unfinished = self.root / "unfinished"
        self.out = unfinished
        self.assertEqual(self.sweep(plan=log(4000, 148))[0], 0)
        status, output = check(paused, "--reference", unfinished)
        self.assertEqual(status, 0)
        self.assertIn("both pause: Alpha (USA).z64: no new picture for 876 fields; the reference for 800", output)
        # A freeze that ends is not excused by the menu at which the reference waits from later on.
        frozen = self.root / "frozen"
        self.out = frozen
        self.assertEqual(self.sweep(plan=log(2500, 1500))[0], 0)
        self.out = self.root / "menu"
        self.assertEqual(self.sweep(plan=log(2000))[0], 0)
        status, output = check(frozen, "--reference", self.root / "menu")
        self.assertEqual(status, 1)
        self.assertIn("paused longer: Alpha (USA).z64: no new picture after field 2500 of 4800; "
                      "the reference for at most 60", output)
        # A freeze is one also where the reference comes to wait at a screen, seconds later.
        early = self.root / "early"
        self.out = early
        self.assertEqual(self.sweep(plan=log(1000))[0], 0)
        status, output = check(early, "--reference", waiting)
        self.assertEqual(status, 1)
        self.assertIn("stopped earlier: Alpha (USA).z64: no new picture after field 1000 of 4800; "
                      "the reference after field 2400", output)

    def test_a_game_that_never_makes_a_picture_has_stopped_if_the_reference_makes_some(self):
        def check(*argv):
            with contextlib.redirect_stdout(io.StringIO()) as out:
                return check_pictures.main([str(a) for a in argv]), out.getvalue()

        dark, going = self.root / "dark", self.root / "going"
        for directory, count, last, longest in ((dark, 0, 0, 0), (going, 2100, 4798, 60)):
            self.out = directory
            self.assertEqual(self.sweep(plan={"log": f"Pictures: {count} new in 4800 fields, the last at field {last}; "
                                                     f"at most {longest} fields between two.\n"})[0], 0)
        roms = self.root / "still.txt"
        self.assertEqual(check(dark, "--roms-out", roms)[0], 0)
        self.assertEqual(roms.read_text().count("\n"), 2)
        status, output = check(dark, "--reference", going)
        self.assertEqual(status, 1)
        self.assertIn("stopped: Alpha (USA).z64: no new picture in 4800 fields; the reference goes on", output)
        # A game that draws into the buffer on screen counts none with either core.
        status, output = check(dark, "--reference", dark)
        self.assertEqual(status, 0)
        self.assertIn("cannot tell: Alpha (USA).z64", output)
        # A run that ended before the core logged its pictures is no evidence either way.
        silent = self.root / "silent"
        self.out = silent
        self.assertEqual(self.sweep()[0], 0)
        status, output = check(silent, "--reference", going)
        self.assertEqual(status, 2)
        self.assertIn("no picture count: Alpha (USA).z64: pass", output)

    def test_a_changed_game_stays_open_until_its_cause_is_named(self):
        def check(*argv):
            with contextlib.redirect_stdout(io.StringIO()) as out, contextlib.redirect_stderr(out):
                return check_changes.main([str(a) for a in argv]), out.getvalue()

        def edited(name, *, count=2000, longest=60, moved=(), **fields):
            """`before` as another core might have run it; every verdict in it stays `pass`."""
            shutil.copytree(before, self.root / name)
            for path in (self.root / name).glob("runs/*/record.json"):
                record = json.loads(path.read_text())
                record["pictures"].update(count=count, longest=longest)
                for capture in record["captures"]:
                    if capture["frame"] in moved:
                        capture["sha256"] = "0" * 64
                path.write_text(json.dumps({**record, **fields}))
            return self.root / name

        before = self.out
        plan = {"log": "Controller 1, Automatic: Memory Pak, the game saves on it.\n"
                       "Controller 2, Automatic: no pak, the game uses none.\n"
                       "Controller 1, Automatic: Rumble Pak, as after a reset.\n"
                       "Pictures: 2000 new in 4800 fields, the last at field 4798; at most 60 fields between two.\n"}
        self.assertEqual(self.sweep(plan=plan)[0], 0)
        self.assertEqual([r["automatic_paks"] for r in self.records().values()], [{"1": "memory", "2": "none"}] * 2)
        self.assertEqual({r["verdict"] for r in self.records().values()}, {"pass"})
        self.assertTrue(all("end_savefile_sha256" in r for r in self.records().values()))
        self.assertEqual(check(before, "--reference", before)[0], 0)
        picture = edited("picture", moved=(30, 40))
        for run_dir, words in ((edited("few", count=2001), r"changed: Alpha \(USA\).z64 \w{12}: 2000 -> 2001 pictures"),
                               (picture, r"changed: Alpha \(USA\).z64 \w{12}: 2 of 4 captures \(frame 30, 40\)"),
                               (edited("many", count=2100), r"look first: Alpha \(USA\).z64 \w{12}: 2000 -> 2100 pictures"),
                               (edited("save", end_savefile_sha256="0" * 64), r"changed: Alpha \(USA\).z64 \w{12}: save file")):
            status, output = check(run_dir, "--reference", before)
            self.assertEqual(status, 1)
            self.assertRegex(output, words)

        # A line closes the one change it was written for, and has to say what both pictures show.
        causes, sheets = self.root / "causes.tsv", self.root / "sheets"
        lines = [f"{name}\t{change}\t0123abc\trun of its parent\tnames missing in the player list\n" for name, change
                 in re.findall(r"^changed: (.*) (\w{12}): ", check(picture, "--reference", before)[1], re.M)]
        self.assertEqual(len(lines), 2)
        causes.write_text(lines[0])
        status, output = check(picture, "--reference", before, "--causes", causes, "--sheets", sheets)
        self.assertEqual(status, 1)
        self.assertIn("closed: Alpha (USA).z64", output)
        self.assertEqual([p.name[:13] for p in sheets.iterdir()], ["Beta (Europe)"])
        causes.write_text("".join(lines))
        self.assertEqual(check(picture, "--reference", before, "--causes", causes)[0], 0)
        for other in (edited("crash", moved=(30, 40), verdict="crash"),
                      edited("rebuilt", moved=(30, 40), core_sha256="1" * 64)):
            status, output = check(other, "--reference", before, "--causes", causes)
            self.assertEqual(status, 1, output)
            self.assertIn("2 without a cause", output)
            self.assertIn("unused line: Alpha (USA).z64", output)
        for bad in (lines[0].replace("names missing in the player list", ""), lines[0].replace("0123abc", "better"),
                    lines[0] * 2):
            causes.write_text(bad)
            self.assertEqual(check(picture, "--reference", before, "--causes", causes)[0], 2)

        # At N64 speed captures and small count changes are timing; 5 %, a longer still picture or the save are not.
        timed = {"options": {"effective": None, "requested": {"parallel-n64-accurate-timing": "enabled"}}}
        slow = edited("slow", longest=205, **timed)
        for name, fields, status, words in (
                ("timing", {"count": 2099, "longest": 304, "moved": (30, 40)}, 0, "0 changed"),
                ("count", {"count": 1900, "longest": 205}, 1, "2000 -> 1900 pictures"),
                ("still", {"longest": 363}, 1, "still for 205 -> 363 fields"),
                ("chip", {"longest": 205, "end_savefile_sha256": "0" * 64}, 1, "save file")):
            result, output = check(edited(name, **fields, **timed), "--reference", slow)
            self.assertEqual(result, status, output)
            self.assertIn(words, output)
        # A game that draws into the buffer on screen counts no pictures: there the captures decide after all.
        uncounted = edited("uncounted", count=0, **timed)
        self.assertEqual(check(uncounted, "--reference", uncounted)[0], 0)
        status, output = check(edited("redrawn", count=0, moved=(30,), **timed), "--reference", uncounted)
        self.assertEqual(status, 1)
        self.assertIn("1 of 4 captures (frame 30)", output)

        # Another pak is its own kind of change; on Automatic the core's log says which pak the game held.
        def paks(name, values, automatic=None, **fields):
            options = {f"parallel-n64-pak{port}": value for port, value in enumerate(values, 1)}
            return edited(name, options={"effective": options, "requested": {}}, automatic_paks=automatic or {}, **fields)

        by_hand = paks("by-hand", ["memory", "none", "none", "none"])
        auto = ["auto"] * 4
        for name, values, chosen, status, words in (
                ("same", auto, {"1": "memory", "2": "none", "3": "none", "4": "none"}, 0, "0 changed"),
                ("empty", ["memory", "empty", "empty", "empty"], None, 0, "0 changed"),
                ("rumble", auto, dict.fromkeys("1234", "rumble"), 1,
                 "controller 1 memory -> rumble; controller 2 none -> rumble; controller 3"),
                ("unlogged", auto, {"1": "memory"}, 2, "pak not known: Alpha (USA).z64")):
            result, output = check(paks(name, values, chosen), "--reference", by_hand)
            self.assertEqual(result, status, output)
            self.assertIn(words, output)
        # Automatic without a logged pak says nothing on both sides either.
        silent = paks("silent", auto)
        status, output = check(silent, "--reference", silent)
        self.assertEqual(status, 2)
        self.assertIn("pak not known: Alpha (USA).z64", output)
        moved = paks("moved", auto, dict.fromkeys("1234", "none"), moved=(30,))
        status, output = check(moved, "--reference", by_hand)
        self.assertEqual(status, 1)
        self.assertRegex(output, r"(?m)^other pak: Alpha \(USA\).z64 \w{12}: controller 1 memory -> none; 1 of 4 captures")
        self.assertNotRegex(output, r"(?m)^(changed|look first): ")

        # Runs that cannot be compared are not runs without a change.
        self.assertEqual(check(slow, "--reference", before)[0], 2)
        self.assertEqual(check(before, "--reference", self.root / "none")[0], 2)
        # A game the sweep lost is no clean result either, unless only a part was meant to run.
        lost = edited("lost")
        beta = next(p.parent for p in lost.glob("runs/*/record.json")
                    if "Beta" in json.loads(p.read_text())["rom"]["name"])
        shutil.rmtree(beta)
        status, output = check(lost, "--reference", before)
        self.assertEqual(status, 2)
        self.assertIn("not in this run: Beta (Europe).zip", output)
        status, output = check(lost, "--reference", before, "--part")
        self.assertEqual(status, 0, output)
        self.assertIn("left out: Beta (Europe).zip", output)
        # A retry that left no record: the run that was moved aside does not stand in for it, with --part neither.
        shutil.copytree(before / "runs" / beta.name, beta.with_name(f"{beta.name}.previous-1"))
        status, output = check(lost, "--reference", before, "--part")
        self.assertEqual(status, 2)
        self.assertIn(f"unfinished run: {beta}", output)
        # Nor do another core's runs, or those of another configuration, in the same directory.
        shutil.rmtree(beta.with_name(f"{beta.name}.previous-1"))
        for name in ("core_sha256", "config_hash"):
            record = json.loads((before / "runs" / beta.name / "record.json").read_text())
            beta.mkdir(exist_ok=True)
            (beta / "record.json").write_text(json.dumps({**record, name: "1" * 64}))
            status, output = check(lost, "--reference", before)
            self.assertEqual(status, 2)
            self.assertIn(f"more than one {name}", output)
        # A save without a hash was not compared, and a harness error says nothing about the core.
        old = edited("old")
        for path in old.glob("runs/*/record.json"):
            record = json.loads(path.read_text())
            del record["end_savefile_sha256"]
            path.write_text(json.dumps(record))
        status, output = check(before, "--reference", old)
        self.assertEqual(status, 2)
        self.assertIn("save not compared: Alpha (USA).z64", output)
        self.assertEqual(check(before, "--reference", old, "--no-saves")[0], 0)
        failed = edited("failed", verdict="error")
        status, output = check(failed, "--reference", failed)
        self.assertEqual(status, 2)
        self.assertIn("harness error: Alpha (USA).z64", output)

    def test_rerun_skips_complete_runs_and_restarts_incomplete_ones(self):
        self.assertEqual(self.sweep()[0], 0)
        self.assertEqual(self.starts(), 2)
        status, output = self.sweep()
        self.assertEqual((status, self.starts()), (0, 2), output)
        self.assertIn("skipped 2 complete", output)
        alpha = self.records()["Alpha (USA).z64"]
        (self.out / "runs" / alpha["key"] / "record.json").unlink()
        self.assertEqual(self.sweep()[0], 0)
        self.assertEqual(self.starts(), 3)
        moved = [p.name for p in (self.out / "runs").iterdir() if ".incomplete-" in p.name]
        self.assertEqual(len(moved), 1)
        self.assertEqual(self.sweep("--retry", "pass")[0], 0)
        self.assertEqual(self.starts(), 5)

    def test_override_changes_only_that_roms_key_and_program(self):
        self.sweep()
        before = {name: r["key"] for name, r in self.records().items()}
        alpha_sha = self.records()["Alpha (USA).z64"]["rom_sha256"]
        overrides = self.root / "overrides"
        overrides.mkdir()
        (overrides / f"{alpha_sha}.json").write_text(json.dumps({**PATTERN, "presses": [{"frame": 3, "input": "start"}]}))
        self.sweep("--input-overrides", str(overrides))
        keys = {}
        for path in self.out.glob("runs/*/record.json"):
            record = json.loads(path.read_text())
            keys.setdefault(record["rom"]["name"], set()).add(record["key"])
        self.assertEqual(keys["Beta (Europe).zip"], {before["Beta (Europe).zip"]})
        self.assertEqual(len(keys["Alpha (USA).z64"]), 2)
        self.assertEqual(self.starts(), 3)

    def test_adapter_override_variables_select_options_and_separate_runs(self):
        # The sweep's options file replaces the adapter's, so the variables must reach it through the sweep.
        self.sweep("--limit", "1", env={"PARALLEL_N64_RSPPLUGIN_OVERRIDE": "cxd4"})
        status, output = self.sweep("--limit", "1", env={"PARALLEL_N64_RSPPLUGIN_OVERRIDE": "parallel"})
        self.assertEqual((status, self.starts()), (0, 2), output)
        runs = sorted((json.loads(p.read_text()) for p in self.out.glob("runs/*/record.json")),
                      key=lambda r: r["options"]["requested"]["parallel-n64-rspplugin"])
        self.assertEqual([r["options"]["requested"]["parallel-n64-rspplugin"] for r in runs], ["cxd4", "parallel"])
        self.assertNotEqual(runs[0]["config_hash"], runs[1]["config_hash"])
        self.assertIn('parallel-n64-rspplugin = "parallel"',
                      (self.out / "runs" / runs[1]["key"] / "core-options.opt").read_text())
        # --option still has the last word.
        self.out = self.root / "explicit"
        self.sweep("--limit", "1", "--option", "parallel-n64-rspplugin=cxd4",
                   env={"PARALLEL_N64_RSPPLUGIN_OVERRIDE": "parallel"})
        explicit = next(iter(self.records().values()))
        self.assertEqual(explicit["options"]["requested"]["parallel-n64-rspplugin"], "cxd4")

    def test_failures_are_classified(self):
        self.sweep("--limit", "1", plan={"step_fail_at": 20})
        hang = self.records()["Alpha (USA).z64"]
        self.assertEqual((hang["verdict"], hang["sub_class"], hang["frames_reached"]), ("hang", "step", 20))
        self.out = self.root / "quit"
        self.sweep("--limit", "1", plan={"stop_fail": True, "image": "static"})
        quit_fail = self.records()["Alpha (USA).z64"]
        self.assertEqual((quit_fail["verdict"], quit_fail["sub_class"], quit_fail["screen"], quit_fail["screen_sub"]),
                         ("quit-fail", "stop-failed", "frozen", "static-from-start"))
        self.out = self.root / "black"
        self.sweep("--limit", "1", plan={"image": "black"})
        self.assertEqual(self.records()["Alpha (USA).z64"]["verdict"], "blank")

    def test_unreadable_rom_is_skipped_and_unreadable_capture_is_an_error(self):
        with zipfile.ZipFile(self.library / "Ambiguous.zip", "w") as archive:
            archive.writestr("one.z64", b"1")
            archive.writestr("two.z64", b"2")
        status, output = self.sweep(plan={"image": "corrupt"})
        self.assertEqual(status, 1)
        self.assertIn("Ambiguous.zip: not run", output)
        records = self.records()
        self.assertEqual(sorted(records), ["Alpha (USA).z64", "Beta (Europe).zip"])
        alpha = records["Alpha (USA).z64"]
        self.assertEqual((alpha["verdict"], alpha["sub_class"], alpha["exit_class"]),
                         ("error", "capture-failed", "capture-failed"))

    def test_profile_options_the_core_does_not_declare_stop_the_sweep(self):
        declared = {"parallel-n64-parallel-rdp-upscaling": {"default": "auto", "values": ["auto", "1x", "2x"]},
                    "parallel-n64-parallel-rdp-hirestex": {"default": "enabled", "values": ["disabled", "enabled"]},
                    "parallel-n64-pak1": {"default": "none", "values": ["none", "rumble"]}}
        fake = {"library": {"name": "Fake", "version": "1"}, "options": declared}
        with mock.patch.object(run, "query_core", return_value=fake):
            status, output = self.sweep(check_options=True)
        self.assertEqual((status, self.starts()), (2, 0))
        self.assertIn("parallel-n64-pak1='memory'", output)
        declared["parallel-n64-pak1"]["values"].append("memory")
        declared["parallel-n64-cpucore"] = {"default": "dynamic_recompiler", "values": ["dynamic_recompiler"]}
        with mock.patch.object(run, "query_core", return_value=fake):
            self.assertEqual(self.sweep("--limit", "1", check_options=True)[0], 0)
        effective = next(iter(self.records().values()))["options"]["effective"]
        self.assertEqual((effective["parallel-n64-pak1"], effective["parallel-n64-cpucore"]),
                         ("memory", "dynamic_recompiler"))


    def test_the_core_log_is_checked_against_the_declared_options(self):
        declared = {"parallel-n64-parallel-rdp-upscaling": {"default": "auto", "values": ["auto", "1x", "2x"]},
                    "parallel-n64-parallel-rdp-hirestex": {"default": "enabled", "values": ["disabled", "enabled"]},
                    "parallel-n64-pak1": {"default": "none", "values": ["none", "memory"]}}
        fake = {"library": {"name": "Fake", "version": "1"}, "options": declared}
        ran = "[libretro INFO] Core options [load 1/1]: parallel-n64-parallel-rdp-upscaling=1x(frontend) "
        ran += "parallel-n64-parallel-rdp-hirestex=disabled(frontend) "
        with mock.patch.object(run, "query_core", return_value=fake):
            status, _ = self.sweep("--limit", "1", check_options=True,
                                   plan={"log": ran + "parallel-n64-pak1=memory(frontend)\n"})
        self.assertEqual(status, 0)
        record = next(iter(self.records().values()))
        self.assertEqual(record["options"]["gate"]["status"], "pass")
        self.assertTrue(record["options"]["declaration_sha256"])
        shutil.rmtree(self.out)
        with mock.patch.object(run, "query_core", return_value=fake):
            status, output = self.sweep("--limit", "1", "--gate", check_options=True,
                                        plan={"log": ran + "parallel-n64-pak1=none(frontend)\n"})
        self.assertEqual(status, 1)
        self.assertIn("options gate failed", output)
        self.assertEqual(next(iter(self.records().values()))["options"]["gate"]["status"], "fail")


class Identity(unittest.TestCase):
    def identity(self, **change):
        args = {"profile_name": "paralleish", "requested": {"k": "v"}, "frontend": {"append_config": {}},
                "frontend_sha256": "f" * 64, "base_config": 'config_save_on_exit = "false"\n',
                "env": {"RETROARCH_VIDEO_CONTEXT_DRIVER": "headless_vk", "HOME": "/home/x"}}
        args.update(change)
        return run.canonical_hash(run.config_identity(**args))

    def test_config_hash_covers_conditions_but_not_host_details(self):
        same = self.identity()
        self.assertEqual(same, self.identity(env={"RETROARCH_VIDEO_CONTEXT_DRIVER": "headless_vk", "HOME": "/y"}))
        for change in ({"requested": {"k": "w"}}, {"frontend_sha256": "e" * 64}, {"base_config": ""},
                       {"env": {}}, {"profile_name": "other"}):
            self.assertNotEqual(same, self.identity(**change), change)

    def test_run_key_names_core_rom_and_config(self):
        key, config = run.run_key("c" * 64, "r" * 64, "h" * 64, "i" * 64)
        self.assertEqual(key, f"{'r' * 16}-{'c' * 12}-{config[:12]}")
        self.assertNotEqual(config, run.run_key("c" * 64, "r" * 64, "h" * 64, "j" * 64)[1])

    def test_rom_list_file_resolves_relative_paths(self):
        with tempfile.TemporaryDirectory() as directory:
            listing = Path(directory) / "tier1.txt"
            listing.write_text("# tier 1\nroms/a.z64\n\n/abs/b.zip\n")
            self.assertEqual(run.list_roms(listing), [Path(directory) / "roms/a.z64", Path("/abs/b.zip")])


class Profiles(unittest.TestCase):
    def test_every_profile_sets_the_same_port1_accessory(self):
        profiles = run.load_profiles(run.PROFILES)["cores"]
        self.assertEqual({p["port1_accessory"]["value"] for p in profiles.values()}, {"memory"})

    def test_the_port1_accessory_is_the_declared_sweep_profile(self):
        sys.path.insert(0, str(Path(run.__file__).resolve().parents[1]))
        from regression import option_profiles
        paralleish = run.load_profiles(run.PROFILES)["cores"]["paralleish"]["port1_accessory"]
        declared = option_profiles.resolve("sweep-port1-memory").core_options
        self.assertEqual(declared, {paralleish["option"]: paralleish["value"]})

    def test_profiles_without_reasons_are_refused(self):
        data = json.loads(run.PROFILES.read_text())
        del data["cores"]["paralleish"]["option_reasons"]
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "profiles.json"
            path.write_text(json.dumps(data))
            with self.assertRaisesRegex(run.SetupError, "no reason"):
                run.load_profiles(path)

    def test_profiles_match_recorded_core_option_metadata(self):
        # Declared options recorded from the cores swept on November 16.
        declared = json.loads((FIXTURES / "declared-options.json").read_text())
        profiles = run.load_profiles(run.PROFILES)["cores"]
        for name, options in declared.items():
            requested = run.requested_options(profiles[name], {})
            self.assertEqual(run.option_problems(requested, options), [], name)

    def test_overrides_follow_the_accessory(self):
        profile = {"options": {"a": "1", "pak": "rumble"}, "port1_accessory": {"option": "pak", "value": "memory"}}
        self.assertEqual(run.requested_options(profile, {}), {"a": "1", "pak": "memory"})
        self.assertEqual(run.requested_options(profile, {"pak": "none"})["pak"], "none")


if __name__ == "__main__":
    unittest.main()
