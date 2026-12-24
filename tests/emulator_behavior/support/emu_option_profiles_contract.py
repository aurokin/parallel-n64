"""Option profiles: resolution, launch files, the core log parser and the options gate (no emulator)."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "tools"))
from regression import option_profiles as op  # noqa: E402

LOD = "parallel-n64-parallel-rdp-native-texture-lod"
SCALE = op.UPSCALING_KEY
HIRES = op.HIRES_KEY
DUMP = "parallel-n64-parallel-rdp-hirestex-dump"


def core_option_table() -> dict[str, set[str]]:
    """Every value each option offers in core_options.h's table, across all #ifdef branches."""
    text = (REPO / "libretro/core_options.h").read_text()
    body = text.split("core_option_definitions[] = {", 1)[1].split("\n};", 1)[0]
    entries = re.split(r'^   \{\n      "(parallel-n64-[\w-]+)",$', body, flags=re.M)[1:]
    # Values are the entry's inner braces: { "value", "label" } or { "value", NULL }.
    return {key: set(re.findall(r'\{ "([^"]*)", (?:NULL|"[^"]*") \}', entry))
            for key, entry in zip(entries[::2], entries[1::2])}


def defaults(**changed):
    """A defaults record in the shape RunContext caches, for a small fake core."""
    options = {"parallel-n64-cpucore": "dynamic_recompiler", SCALE: "1x", HIRES: "disabled",
               "parallel-n64-parallel-rdp-hirestex-filter": "trilinear",
               "parallel-n64-parallel-rdp-native-tex-rect": "enabled", LOD: "enabled",
               "parallel-n64-rspplugin": "auto", DUMP: "disabled", "parallel-n64-pak1": "none", **changed}
    info = {"library": "fake", "options": {k: {"default": v, "values": [v]} for k, v in options.items()}}
    return op.defaults_record(info, "f" * 64)


def load_line(options: dict[str, str], event="load", fallback=()) -> str:
    entries = " ".join(f"{k}={'-' if k in fallback else v}({'fallback' if k in fallback else 'frontend'})"
                       for k, v in options.items())
    return f"[libretro INFO] Core options [{event} 1/1]: {entries}\n"


class OptionProfilesContract(unittest.TestCase):
    def test_scenes_run_without_a_pak_unless_a_profile_names_one(self):
        paks = [f"parallel-n64-pak{port}" for port in range(1, 5)]
        table = core_option_table()
        values = {key: sorted(table[key]) for key in paks}
        run = op.resolve("sweep-port1-memory")
        run.pin_paks(values)
        self.assertEqual([run.core_options[key] for key in paks], ["memory", "empty", "empty", "empty"])
        older = op.resolve("shipped")
        older.pin_paks({key: ["none", "memory", "rumble"] for key in paks})
        self.assertEqual([older.core_options[key] for key in paks], ["none"] * 4)

    def test_profile_file_is_valid_and_every_value_is_one_the_core_offers(self):
        doc = op.load()
        table = core_option_table()
        self.assertIn(SCALE, table)
        for name in doc["profiles"]:
            declaration = op.resolve(name, doc)
            for key, value in declaration.core_options.items():
                with self.subTest(profile=name, key=key):
                    self.assertIn(key, table, "not a core option")
                    self.assertIn(value, table[key])
        self.assertEqual(op.resolve("shipped", doc).entries, {})
        for front in doc["frontend_profiles"].values():
            self.assertTrue(front["timing_arm"])

    def test_bad_profile_documents_are_refused(self):
        good = json.loads(op.PROFILES_PATH.read_text())
        cases = {
            "no reason": lambda d: d["profiles"]["cxd4"]["overrides"][0].update(reason=" "),
            "unknown kind": lambda d: d["profiles"]["cxd4"]["overrides"][0].update(kind="setting"),
            "unknown parent": lambda d: d["profiles"]["cxd4"].update(extends=["nope"]),
            "cycle": lambda d: (d["profiles"]["cxd4"].update(extends=["rsp-parallel"]),
                                d["profiles"]["rsp-parallel"].update(extends=["cxd4"])),
            "plus in name": lambda d: d["profiles"].update({"a+b": {"overrides": []}}),
            "no shipped": lambda d: d["profiles"].pop("shipped"),
        }
        with tempfile.TemporaryDirectory() as tmp:
            for name, mutate in cases.items():
                with self.subTest(name):
                    doc = json.loads(json.dumps(good))
                    mutate(doc)
                    path = Path(tmp) / "profiles.json"
                    path.write_text(json.dumps(doc))
                    with self.assertRaises(op.ProfileError):
                        op.load(path)

    def test_composition_applies_left_to_right_and_records_what_moved(self):
        decl = op.resolve("enhanced-4x+pinned-defaults+hires-gating")
        self.assertEqual(decl.core_options, {SCALE: "4x", HIRES: "enabled",
                                             "parallel-n64-parallel-rdp-native-tex-rect": "enabled"})
        self.assertEqual(decl.env, {"PARALLEL_RDP_FORCE_SYNC_SHADER": "1", "PARALLEL_RDP_HIRES_LOAD": "sync",
                                    "PARALLEL_RDP_HIRES_GPU_BUDGET_MB": "8192"})
        self.assertEqual(decl.pack_delivery, "env-path")
        self.assertEqual(decl.conditions, [])
        self.assertEqual([(r["key"], r["value"], r["replaced_by"]) for r in decl.replaced],
                         [(HIRES, "disabled", "hires-gating")])
        shipped_arm = op.resolve("enhanced-4x+pinned-defaults+hires-shipped")
        self.assertEqual((shipped_arm.env, shipped_arm.pack_delivery, shipped_arm.conditions),
                         ({}, "system-directory", ["hires-shipped"]))
        # The declaration hash covers the entries, so two arms never share one.
        self.assertNotEqual(decl.to_json()["sha256"], shipped_arm.to_json()["sha256"])
        self.assertEqual(op.Declaration.from_json(decl.to_json()).to_json(), decl.to_json())
        with self.assertRaises(op.ProfileError):
            op.resolve("enhanced-4x+no-such")

    def test_a_runner_axis_may_restate_but_not_contradict_the_profile(self):
        decl = op.resolve("enhanced-4x")
        decl.add_axis("core-option", SCALE, "4x", "runtime class", "axis:scale")
        self.assertEqual(decl.entries[("core-option", SCALE)].source, "enhanced-4x")
        with self.assertRaises(op.ProfileError):
            decl.add_axis("core-option", SCALE, "1x", "runtime class", "axis:scale")
        op.adapter_env_entries(decl, {"PARALLEL_N64_RSPPLUGIN_OVERRIDE": "cxd4"}, "inherited")
        self.assertEqual(decl.entries[("core-option", "parallel-n64-rspplugin")].source,
                         "inherited:PARALLEL_N64_RSPPLUGIN_OVERRIDE")

    def test_launch_files_of_todays_lanes_are_unchanged(self):
        # What the interactive adapter wrote before profiles, per 4x lane kind
        # (native texture LOD ships enabled, so no lane pins it). The 1x lanes
        # run pure shipped: an empty file where the adapter wrote the scale and
        # the two pins, all three equal to the defaults.
        old = {"scale": 'parallel-n64-parallel-rdp-upscaling = "4x"\n',
               "pins": 'parallel-n64-parallel-rdp-native-tex-rect = "enabled"\n'}
        cases = {
            "enhanced-4x+pinned-defaults": old["scale"] + 'parallel-n64-parallel-rdp-hirestex = "disabled"\n' + old["pins"],
            "enhanced-4x+pinned-defaults+hires-gating":
                old["scale"] + 'parallel-n64-parallel-rdp-hirestex = "enabled"\n' + old["pins"],
            "enhanced-4x+pinned-defaults+cxd4": old["scale"] + 'parallel-n64-parallel-rdp-hirestex = "disabled"\n'
                + old["pins"] + 'parallel-n64-rspplugin = "cxd4"\n',
            "enhanced-4x+pinned-defaults+engine-block_jit": 'parallel-n64-cpucore = "block_jit"\n' + old["scale"]
                + 'parallel-n64-parallel-rdp-hirestex = "disabled"\n' + old["pins"],
            "shipped": "",
            "shipped+hires-gating": 'parallel-n64-parallel-rdp-hirestex = "enabled"\n',
        }
        for spec, text in cases.items():
            with self.subTest(spec):
                self.assertEqual(op.render_opt(op.resolve(spec).core_options), text)
                self.assertEqual(op.parse_opt(text), op.resolve(spec).core_options)
        # The texture dump override (ADR-0038) comes last, as the adapter wrote it.
        decl = op.resolve("enhanced-4x+pinned-defaults+cxd4")
        op.adapter_env_entries(decl, {"PARALLEL_RDP_HIRES_DUMP_OVERRIDE": "enabled"}, "--env")
        self.assertEqual(op.render_opt(decl.core_options), cases["enhanced-4x+pinned-defaults+cxd4"]
                         + f'{DUMP} = "enabled"\n')
        # The accurate-timing condition (ADR-0026 amendment) adds its option
        # last, after the dump override, as the adapters write it.
        decl = op.resolve("enhanced-4x+pinned-defaults+cxd4+accurate-timing")
        op.adapter_env_entries(decl, {"PARALLEL_RDP_HIRES_DUMP_OVERRIDE": "enabled"}, "--env")
        self.assertEqual(op.render_opt(decl.core_options), cases["enhanced-4x+pinned-defaults+cxd4"]
                         + f'{DUMP} = "enabled"\n' + 'parallel-n64-accurate-timing = "enabled"\n')
        with self.assertRaises(op.ProfileError):
            op.render_opt({SCALE: 'x"y'})

    def test_log_parser_joins_numbered_parts_and_decodes(self):
        text = ("noise\n"
                "[libretro INFO] Core options [load 1/2]: a=1(frontend) b=x%20y(frontend)\n"
                "[libretro INFO] Core options [load 2/2]: c=100%25(frontend) d=-(fallback)\n"
                "[libretro INFO] Core options [change 1/1]: a=2(frontend)\n"
                "[libretro INFO] Core options [load 1/3]: a=1(frontend)\n")
        sets = op.parse_log(text)
        self.assertEqual([(s["event"], s["complete"]) for s in sets],
                         [("load", True), ("change", True), ("load", False)])
        self.assertEqual(sets[0]["options"], {"a": ("1", "frontend"), "b": ("x y", "frontend"),
                                              "c": ("100%", "frontend"), "d": ("-", "fallback")})

    def check(self, spec, effective, log_extra="", **kwargs):
        decl = op.resolve(spec)
        base = defaults()["defaults"]
        return op.check(decl, kwargs.pop("defaults", defaults()), load_line({**base, **effective}) + log_extra,
                        **kwargs)

    def test_gate_passes_declared_differences_only(self):
        gate, record = self.check("enhanced-4x+native-lod-off", {SCALE: "4x", LOD: "disabled"})
        self.assertEqual(gate["status"], "pass", gate)
        self.assertEqual(set(record["diff"]), {SCALE, LOD})
        self.assertEqual(record["source"], "core-log")
        same, other = self.check("enhanced-4x", {SCALE: "4x"})[1], self.check("shipped", {})[1]
        self.assertNotEqual(same["effective_sha256"], other["effective_sha256"])

    def test_gate_failures(self):
        budget = "Hi-res memory budget: bytes=1048576 basis=environment.\n"
        cases = {
            "undeclared": ("shipped", {LOD: "disabled"}, "", {}),
            "not applied": ("native-lod-off", {}, "", {}),
            "does not offer": ("shipped", {}, "", {"defaults": defaults()}),
            "changed mid-session": ("shipped", {}, load_line({SCALE: "2x"}, event="change"), {}),
            "does not show it": ("hires-gating", {HIRES: "enabled"},
                                 "Hi-res pack lookup: override (PARALLEL_RDP_HIRES_CACHE_PATH).\n", {}),
            "but the run does not declare it": ("shipped", {}, budget, {}),
            "development switch": ("shipped", {}, "Device time (development switch): members 0x1.\n", {}),
            "no pack lookup line": ("hires-shipped", {HIRES: "enabled"}, "", {}),
            "looked up the pack by override": ("hires-shipped", {HIRES: "enabled"},
                                               "Hi-res pack lookup: override (PARALLEL_RDP_HIRES_CACHE_PATH).\n", {}),
        }
        for needle, (spec, effective, extra, kwargs) in cases.items():
            with self.subTest(needle):
                if needle == "does not offer":
                    decl = op.resolve(spec)
                    decl.put(op.Entry("core-option", "parallel-n64-nonexistent", "x", "test", "test"))
                    gate, _ = op.check(decl, defaults(), load_line(defaults()["defaults"]))
                else:
                    gate, _ = self.check(spec, effective, extra, **kwargs)
                self.assertEqual(gate["status"], "fail")
                self.assertIn(needle, gate["detail"])

    def test_a_declared_device_time_switch_is_accepted(self):
        decl = op.resolve("shipped")
        decl.put(op.Entry("env", "PARALLEL_N64_DEVICE_TIME", "pi", "fps arm", "--declared-env"))
        line = load_line(defaults()["defaults"]) + "Device time (development switch): members 0x1.\n"
        self.assertEqual(op.check(decl, defaults(), line)[0]["status"], "pass")
        # Each switch needs its own declaration: the CPU cost model's line is not covered by device time.
        cpu = line + "[libretro INFO] CPU time (development switch): model on, parameters 0a1b2c3d: x.\n"
        gate, _ = op.check(decl, defaults(), cpu)
        self.assertEqual(gate["status"], "fail")
        self.assertIn("does not declare PARALLEL_N64_CPU_TIME", gate["detail"])
        decl.put(op.Entry("env", "PARALLEL_N64_CPU_TIME", "on", "fps arm", "--declared-env"))
        self.assertEqual(op.check(decl, defaults(), cpu)[0]["status"], "pass")
        guard = line + "RDRAM guard (development switch): on, the CPU runs up to one SyncFull ahead of the renderer.\n"
        self.assertIn("does not declare PARALLEL_N64_RDRAM_GUARD", op.check(decl, defaults(), guard)[0]["detail"])
        unknown = line + "Some time (development switch): on.\n"
        self.assertIn("no run declares", op.check(decl, defaults(), unknown)[0]["detail"])

    def test_gate_checks_the_budget_the_core_derived(self):
        gating = {HIRES: "enabled"}
        lines = ("Overriding force sync shader = 1.\nHi-res loading: policy=sync.\n"
                 "Hi-res pack lookup: override (PARALLEL_RDP_HIRES_CACHE_PATH).\n")
        ok = lines + f"Hi-res memory budget: bytes={8192 << 20} basis=environment.\n"
        self.assertEqual(self.check("hires-gating", gating, ok)[0]["status"], "pass")
        wrong = lines + "Hi-res memory budget: bytes=1024 basis=environment.\n"
        gate, _ = self.check("hires-gating", gating, wrong)
        self.assertIn("1024-byte budget", gate["detail"])

    def test_the_load_policy_is_judged_on_hi_res_sessions_only(self):
        # The runner declares sync loading in every session; the core logs its
        # policy only when hi-res replacement is on.
        decl = op.resolve("shipped")
        decl.add_axis("env", "PARALLEL_RDP_HIRES_LOAD", "sync", "runner", "axis:hires-load")
        self.assertEqual(op.check(decl, defaults(), load_line(defaults()["defaults"]))[0]["status"], "pass")
        lines = ("Overriding force sync shader = 1.\nHi-res pack lookup: override (PARALLEL_RDP_HIRES_CACHE_PATH).\n"
                 f"Hi-res memory budget: bytes={8192 << 20} basis=environment.\n")
        gate, _ = self.check("hires-gating", {HIRES: "enabled"}, lines)
        self.assertEqual(gate["status"], "fail")
        self.assertIn("PARALLEL_RDP_HIRES_LOAD=sync declared, but the core log does not show it", gate["detail"])
        self.assertEqual(self.check("hires-gating", {HIRES: "enabled"}, lines + "Hi-res loading: policy=sync.\n")[0]
                         ["status"], "pass")

    def test_frontend_fallback_and_incomplete_lines_fail(self):
        base = defaults()["defaults"]
        gate, _ = op.check(op.resolve("shipped"), defaults(), load_line(base, fallback=(LOD,)))
        self.assertIn("did not supply " + LOD, gate["detail"])
        partial = load_line(base).replace("[load 1/1]", "[load 1/2]")
        self.assertIn("incomplete", op.check(op.resolve("shipped"), defaults(), partial)[0]["detail"])

    def test_older_cores_use_the_written_back_file_or_skip(self):
        decl = op.resolve("enhanced-4x")
        written = {**defaults()["defaults"], SCALE: "4x"}
        gate, record = op.check(decl, defaults(), "no options line\n", written)
        self.assertEqual((gate["status"], record["source"]), ("pass", "written-back"))
        gate, _ = op.check(decl, defaults(), "no options line\n", {**written, LOD: "disabled"})
        self.assertEqual(gate["status"], "fail")
        self.assertEqual(op.check(decl, defaults(), "", None)[0]["status"], "skip")
        self.assertEqual(op.check(decl, None, "", None)[0]["status"], "fail")

    def test_command_line_show_render_and_check(self):
        tool = REPO / "tools/regression/option_profiles.py"
        run = lambda *a: subprocess.run([sys.executable, str(tool), *a], capture_output=True, text=True, timeout=60)
        self.assertEqual(run("render", "enhanced-4x").stdout, 'parallel-n64-parallel-rdp-upscaling = "4x"\n')
        self.assertEqual(run("render", "native-lod-off").stdout, f'{LOD} = "disabled"\n')
        shown = json.loads(run("show", "cxd4").stdout)
        self.assertEqual(shown["schema"], op.DECLARATION_SCHEMA)
        self.assertEqual(run("show", "nope").returncode, 2)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "decl.json").write_text(json.dumps(shown))
            (root / "defaults.json").write_text(json.dumps(defaults()))
            (root / "log").write_text(load_line({**defaults()["defaults"], "parallel-n64-rspplugin": "cxd4"}))
            done = run("check", "--declaration", str(root / "decl.json"), "--log", str(root / "log"),
                       "--defaults", str(root / "defaults.json"))
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(json.loads(done.stdout)["gate"]["status"], "pass")
            (root / "log").write_text(load_line(defaults()["defaults"]))
            done = run("check", "--declaration", str(root / "decl.json"), "--log", str(root / "log"),
                       "--defaults", str(root / "defaults.json"))
            self.assertEqual(done.returncode, 1)


if __name__ == "__main__":
    unittest.main()
