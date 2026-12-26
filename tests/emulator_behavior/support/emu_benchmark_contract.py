#!/usr/bin/env python3
"""Display-free benchmark math, input resolution and control contracts."""
import argparse
import csv
import gzip
import hashlib
import io
import json
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "tools" / "benchmark"))
import run_benchmark as bench
import sample_memory as memory


def sample(fps, cpu=100, rss=200):
    return {"scene": "sm64", "engine": "dynamic_recompiler", "rsp": "parallel", "scale": "1x", "pack_sha256": None,
                "state_sha256": "state", "rom_content_sha256": "rom", "fps": fps,
                "cpu_percent": cpu, "max_rss_kib": rss}


def summary(values):
    return {"schema": bench.SCHEMA, "method": "linux-paired", "short_frames": 16, "long_frames": 1216,
                "cells": bench.summarize([sample(v) for v in values])}


class BenchmarkContracts(unittest.TestCase):
    def test_memory_sampler_proc_fixture(self):
        with tempfile.TemporaryDirectory() as temp:
            proc = Path(temp) / '123'
            (proc / 'fdinfo').mkdir(parents=True)
            status = proc / 'status'
            status.write_text('Name:\tfixture\nVmRSS:\t5000 kB\nVmHWM:\t6000 kB\n')
            drm = ('drm-pdev: 0000:01:00.0\ndrm-client-id: 7\n'
                   'drm-memory-vram: 1024 KiB\ndrm-total-vram0: 4 MiB\n'
                   'drm-resident-vram0: 2097152 B\ndrm-engine-gfx: 42 ns\n'
                   'drm-total-cycles-rcs: 123456789\n')  # xe engine cycles, not memory
            # Memory fields from a captured amdgpu fdinfo sample.
            drm += ('drm-total-cpu:\t0\ndrm-resident-gds:\t0\n'
                    'drm-total-gtt:\t79260 KiB\n')
            for fd in ('3', '4'):
                (proc / 'fdinfo' / fd).write_text(drm)
            (proc / 'fdinfo' / '5').write_text(drm.replace('01:00.0', '02:00.0'))
            (proc / 'fdinfo' / '6').write_text('pos:\t0\nflags:\t0100000\n')
            clock = [0]

            def advance(seconds):
                self.assertEqual(seconds, 1)
                clock[0] += seconds
                rss = (5000, 5000, 3000, 4000, 5000, 5000)[int(clock[0])]
                status.write_text(f'VmRSS:\t{rss} kB\nVmHWM:\t6000 kB\n')

            output, summary = io.StringIO(), io.StringIO()
            with patch.object(memory.time, 'monotonic', side_effect=lambda: clock[0]), \
                    patch.object(memory.time, 'sleep', side_effect=advance), patch('sys.stdout', summary):
                memory.sample(proc, output, duration=5)
            rows = list(csv.DictReader(io.StringIO(output.getvalue())))
            self.assertEqual(sorted({float(r['elapsed_seconds']) for r in rows}), [0, 1, 2, 3, 4])
            first = {r['metric']: float(r['MB']) for r in rows if r['elapsed_seconds'] == '0.000'}
            self.assertEqual(first, {'VmRSS': 5.12, 'VmHWM': 6.144, 'drm-memory-vram': 2.097152,
                                     'drm-total-vram0': 8.388608, 'drm-resident-vram0': 4.194304,
                                     'drm-total-cpu': 0, 'drm-resident-gds': 0, 'drm-total-gtt': 162.32448})
            # A nonzero unitless value must also be interpreted as bytes.
            for fd in ('3', '4', '5'):
                path = proc / 'fdinfo' / fd
                path.write_text(path.read_text().replace('drm-total-cpu:\t0', 'drm-total-cpu:\t4096'))
            self.assertEqual(memory.read_memory(proc)['drm-total-cpu'], 0.008192)
            self.assertIn('VmRSS: peak=5.120000 MB slope=61.440000 MB/min (final half)', summary.getvalue())
            self.assertIn('drm-memory-vram: peak=2.097152 MB slope=0.000000', summary.getvalue())
            # Exit between ticks must finish and summarize without another sleep.
            with patch.object(memory.time, 'sleep', side_effect=lambda _: status.unlink()), \
                    patch('sys.stdout', io.StringIO()):
                memory.sample(proc, io.StringIO())

    def test_android_config_replaces_all_duplicate_controls(self):
        base = '# retained comment\nvideo_vsync = "true"\n  video_vsync="true"\naudio_sync = "true"\nother = "kept"\n'
        result = bench.merged_config(base, {"video_vsync": "false", "audio_sync": "false"})
        self.assertEqual(result.count('video_vsync'), 1)
        self.assertIn('video_vsync = "false"', result)
        self.assertIn('other = "kept"', result)
        self.assertIn('# retained comment', result)
        self.assertNotIn('"true"', result)

    def test_pair_subtracts_startup_wall_and_cpu_keeps_long_rss(self):
        short = {"frames": 16, "wall_seconds": .5, "user_seconds": .2, "sys_seconds": .1, "max_rss_kib": 900}
        long = {"frames": 1216, "wall_seconds": 4.5, "user_seconds": 3.2, "sys_seconds": 1.1, "max_rss_kib": 700}
        result = bench.paired(short, long)
        self.assertAlmostEqual(result.pop("cpu_percent"), 100)
        self.assertEqual(result, {"frames": 1200, "seconds": 4, "fps": 300, "max_rss_kib": 700})
        for bad in (short, short | {"frames": 1216, "wall_seconds": .4},
                    long | {"user_seconds": 0, "sys_seconds": 0}):
            with self.assertRaises(ValueError):
                bench.paired(short, bad)

    def test_summary_groups_pack_identity_and_uses_medians(self):
        rows = [sample(100, 80, 100), sample(110, 90, 200), sample(180, 150, 300),
                sample(50) | {"pack_sha256": "pack"}]
        cells = bench.summarize(rows)
        self.assertEqual(len(cells), 2)
        self.assertEqual((cells[0]["median_fps"], cells[0]["min_fps"], cells[0]["max_fps"]), (110, 100, 180))
        self.assertEqual((cells[0]["cpu_percent"], cells[0]["max_rss_kib"]), (90, 200))

    def test_compare_reports_spread_and_unmatched_cells(self):
        a = summary([100, 105, 110])
        same = bench.compare(a, a)[0]
        self.assertEqual(same["delta_percent"], 0)
        self.assertFalse(same["beyond_spread"])
        b = summary([109, 115, 120])
        self.assertFalse(bench.compare(a, b)[0]["beyond_spread"])
        b = summary([120, 126, 130])
        self.assertTrue(bench.compare(a, b)[0]["beyond_spread"])
        self.assertAlmostEqual(bench.compare(a, b)[0]["delta_percent"], 20)
        self.assertTrue(bench.compare(b, a)[0]["beyond_spread"])
        b["cells"][0]["pack_sha256"] = "different"
        self.assertEqual({r["status"] for r in bench.compare(a, b)}, {"added", "removed"})

    def test_compare_rejects_different_workloads(self):
        a = summary([100])
        for change in ({"method": "android-window"}, {"long_frames": 2416}):
            with self.assertRaises(ValueError):
                bench.compare(a, a | change)
        b = summary([100])
        for field in ("state_sha256", "savefile_sha256", "rom_content_sha256"):
            b = summary([100])
            b["cells"][0][field] = "different"
            with self.assertRaises(ValueError):
                bench.compare(a, b)

    def test_gnu_time_uses_child_wall_not_parent_wait(self):
        text = 'Elapsed (wall clock) time (h:mm:ss or m:ss): 1:02:03.45\nUser time (seconds): 12.30\nSystem time (seconds): 1.20\nMaximum resident set size (kbytes): 123456\n'
        result = bench.parse_time(text)
        self.assertEqual(result["wall_seconds"], 3723.45)
        self.assertEqual(result["max_rss_kib"], 123456)
        with self.assertRaises(ValueError):
            bench.parse_time(text.replace("Elapsed", "Missing"))

    def test_log_qualification_rejects_engine_rsp_and_failed_autoload(self):
        text = ('Starting R4300 emulator: Dynamic Recompiler\nStarting RSP: paraLLEl-RSP\n'
                'Auto-loading savestate succeeded\nEnabling upscaling: 4x\n')
        result = bench.qualify_log(text, "dynamic_recompiler", "4x", None, "parallel")
        self.assertTrue(result["autoload_confirmed"] and result["rsp_confirmed"])
        for candidate, engine, scale, rsp in ((text, "pure_interpreter", "4x", "parallel"),
                                              (text.replace("succeeded", "failed"), "dynamic_recompiler", "4x", "parallel"),
                                              (text, "dynamic_recompiler", "2x", "parallel"),
                                              (text, "dynamic_recompiler", "4x", "cxd4"),
                                              (text.replace("Starting RSP: paraLLEl-RSP\n", ""), "dynamic_recompiler", "4x", "parallel")):
            with self.assertRaises(ValueError):
                bench.qualify_log(candidate, engine, scale, None, rsp)

    def test_log_qualification_rejects_renderer_failures(self):
        text = ('Starting R4300 emulator: Dynamic Recompiler\nStarting RSP: paraLLEl-RSP\n'
                'Auto-loading savestate succeeded\nEnabling upscaling: 4x\n')
        # Lines from a passing session that resemble failures.
        clean = text + ('[WARN]: Stalled compile (compute, 293b130906bb01eb): thread 0 - 6147.134 us '
                        '(mode: sync, success: yes).\n[ERROR] failed_to_start_audio_driver\n')
        self.assertTrue(bench.qualify_log(clean, "dynamic_recompiler", "4x", None, "parallel")["engine_confirmed"])
        for name, line in (("compute-pipeline", "[ERROR]: Failed to create compute pipeline!"),
                           ("dropped-work", "[ERROR]: Failed to flush render state, dispatch will be dropped."),
                           ("compile-failed", "[WARN]: Stalled compile (compute, f79ba452e574021c): thread 0 - "
                                              "7642.583 us (mode: sync, success: no)."),
                           ("device-lost", "[ERROR] [Vulkan]: vkAcquireNextImageKHR returned VK_ERROR_DEVICE_LOST.")):
            with self.subTest(pattern=name), self.assertRaisesRegex(ValueError, f"renderer failure.*{name} at log line 7"):
                bench.qualify_log(clean + line + "\n", "dynamic_recompiler", "4x", None, "parallel")

    def test_every_linux_run_selects_the_hires_load_policy(self):
        # The core defaults to async; a paired fps run must not change policy
        # with the core under test, so the runner selects one in every process.
        seen = {}

        class FakePopen:
            def __init__(self, argv, env, **_):
                seen["env"] = env
                Path(argv[argv.index("-o") + 1]).write_text(
                    "Elapsed (wall clock) time (h:mm:ss or m:ss): 0:01.00\nUser time (seconds): 0.5\n"
                    "System time (seconds): 0.1\nMaximum resident set size (kbytes): 1000\n")
                self.pid = 0

            def wait(self, timeout=None):
                return 0

            def poll(self):
                return 0

        for argv, policy in (([], "sync"), (["--hires-load", "async"], "async")):
            with self.subTest(policy=policy), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                (root / "state").write_bytes(b"state")
                args = bench.parser().parse_args(["--out", str(root / "out"), *argv])
                args.retroarch_bin = args.base_config = args.core = root / "unused"
                inputs = {"state": root / "state", "savefile": None, "rom": root / "game.z64"}
                with patch.dict("os.environ", {"PARALLEL_RDP_HIRES_LOAD": "async"}), \
                        patch.object(bench.subprocess, "Popen", FakePopen):
                    with self.assertRaises(ValueError):   # the fake log confirms nothing
                        bench.linux_run(args, inputs, "dynamic_recompiler", "1x", None, 16, root / "run")
                self.assertEqual(seen["env"]["PARALLEL_RDP_HIRES_LOAD"], policy)
                command = json.loads((root / "run/command.json").read_text())
                self.assertEqual(command["environment"]["PARALLEL_RDP_HIRES_LOAD"], policy)

    def test_pack_runs_confirm_the_policy_the_core_ran(self):
        text = ('Starting R4300 emulator: Dynamic Recompiler\nStarting RSP: paraLLEl-RSP\n'
                'Auto-loading savestate succeeded\n'
                '[INFO] Hi-res residency summary: mode=sync budget=1 resident=0 resident_bytes=0.\n'
                '[INFO] Hi-res keying summary: lookups=1 hits=1 misses=0 provider=on entries=1.\n')
        pack = Path("pack.phrb")
        self.assertTrue(bench.qualify_log(text, "dynamic_recompiler", "1x", pack, "parallel", "sync")["hires"])
        with self.assertRaises(ValueError):
            bench.qualify_log(text.replace("mode=sync", "mode=async"), "dynamic_recompiler", "1x", pack,
                              "parallel", "sync")
        # Cores from before the loader report no policy.
        bench.qualify_log(text.replace("mode=sync ", ""), "dynamic_recompiler", "1x", pack, "parallel", "sync")

    def test_compare_rejects_different_hires_load_policies(self):
        a, b = summary([100]) | {"hires_load": "sync"}, summary([100]) | {"hires_load": "async"}
        with self.assertRaises(ValueError):
            bench.compare(a, b)
        self.assertEqual(bench.compare(a, summary([100]))[0]["status"], "matched")

    def test_default_rsp_is_parallel_and_reaches_the_core_options(self):
        args = bench.parser().parse_args([])
        self.assertEqual(args.rsp, "parallel")
        self.assertEqual(bench.options("dynamic_recompiler", "1x", None, args.rsp)["parallel-n64-rspplugin"], "parallel")
        self.assertEqual(bench.options("dynamic_recompiler", "1x", None, "cxd4")["parallel-n64-rspplugin"], "cxd4")

    def test_extra_core_options_reach_the_core_and_cannot_override_the_runner(self):
        args = bench.parser().parse_args(["--core-option", "parallel-n64-foo=bar"])
        self.assertEqual(bench.options("dynamic_recompiler", "1x", None, "parallel", args.core_option)
                         ["parallel-n64-foo"], "bar")
        with self.assertRaises(ValueError):
            bench.options("dynamic_recompiler", "1x", None, "parallel", [("parallel-n64-rspplugin", "cxd4")])
        with self.assertRaises(SystemExit), patch("sys.stderr", io.StringIO()):
            bench.parser().parse_args(["--core-option", "video_vsync=true"])

    def test_cells_declare_their_axes_on_top_of_the_shipped_profile(self):
        decl = bench.declaration("block_jit", "4x", Path("pack.phrb"), "cxd4")
        self.assertEqual(decl.profile, "shipped")
        self.assertEqual(decl.core_options, {"parallel-n64-cpucore": "block_jit", "parallel-n64-rspplugin": "cxd4",
                                             "parallel-n64-parallel-rdp-upscaling": "4x",
                                             "parallel-n64-parallel-rdp-hirestex": "enabled"})
        self.assertEqual(decl.pack_delivery, "env-path")
        # A cell without a pack turns replacement off: an installed pack would load by default.
        self.assertEqual(bench.options("dynamic_recompiler", "4x", None, "parallel")
                         ["parallel-n64-parallel-rdp-hirestex"], "disabled")
        # Automatic paks came after 0.4.0: a cell leaves the controllers of both empty.
        for empty in ("none", "empty"):
            decl = bench.declaration("dynamic_recompiler", "4x", None, "parallel", [("parallel-n64-pak1", "memory")],
                                     defaults={"values": {f"parallel-n64-pak{port}": [empty, "memory"] for port in (1, 2)}})
            self.assertEqual((decl.core_options["parallel-n64-pak1"], decl.core_options["parallel-n64-pak2"]), ("memory", empty))
        # The legacy pins are gone unless a profile asks for them (native LOD ships enabled).
        self.assertNotIn("parallel-n64-parallel-rdp-native-texture-lod", bench.options("dynamic_recompiler", "4x", None, "parallel"))
        self.assertEqual(bench.options("dynamic_recompiler", "4x", None, "parallel", profile="enhanced-4x+native-lod-off")
                         ["parallel-n64-parallel-rdp-native-texture-lod"], "disabled")
        with self.assertRaises(ValueError):  # a profile scale the cell contradicts
            bench.declaration("dynamic_recompiler", "1x", None, "parallel", profile="enhanced-4x")
        with self.assertRaises(ValueError):  # an extra option the profile already sets otherwise
            bench.declaration("dynamic_recompiler", "4x", None, "parallel",
                              [("parallel-n64-parallel-rdp-native-texture-lod", "enabled")], profile="enhanced-4x+native-lod-off")
        decl = bench.declaration("dynamic_recompiler", "1x", None, "parallel", declared_env=[("PARALLEL_X", "1")])
        self.assertEqual(decl.env, {"PARALLEL_X": "1"})
        args = bench.parser().parse_args(["--declared-env", "PARALLEL_N64_DEVICE_TIME=1"])
        self.assertEqual(args.declared_env, [("PARALLEL_N64_DEVICE_TIME", "1")])
        with self.assertRaises(SystemExit), patch("sys.stderr", io.StringIO()):
            bench.parser().parse_args(["--declared-env", "lower=1"])

    def test_log_qualification_runs_the_options_gate(self):
        keys = {"parallel-n64-cpucore": "dynamic_recompiler", "parallel-n64-rspplugin": "auto",
                "parallel-n64-parallel-rdp-upscaling": "auto", "parallel-n64-parallel-rdp-hirestex": "enabled",
                "parallel-n64-parallel-rdp-native-texture-lod": "enabled"}
        info = {"options": {k: {"default": v, "values": [v]} for k, v in keys.items()}}
        defaults = bench.profiles.defaults_record(info, "core")
        base = 'Starting R4300 emulator: Dynamic Recompiler\nStarting RSP: paraLLEl-RSP\nAuto-loading savestate succeeded\nEnabling upscaling: 4x\n'
        decl = bench.declaration("dynamic_recompiler", "4x", None, "parallel")
        ran = {**keys, "parallel-n64-rspplugin": "parallel", "parallel-n64-parallel-rdp-upscaling": "4x",
               "parallel-n64-parallel-rdp-hirestex": "disabled"}
        line = "Core options [load 1/1]: " + " ".join(f"{k}={v}(frontend)" for k, v in ran.items()) + "\n"
        result = bench.qualify_log(base + line, "dynamic_recompiler", "4x", None, "parallel", declaration=decl,
                                   defaults=defaults)
        self.assertEqual(result["options"]["gate"]["status"], "pass")
        self.assertEqual(result["options"]["effective"], ran)
        lod = line.replace("lod=enabled", "lod=disabled")
        with self.assertRaisesRegex(ValueError, "options gate failed: undeclared"):
            bench.qualify_log(base + lod, "dynamic_recompiler", "4x", None, "parallel", declaration=decl,
                              defaults=defaults)
        # A Linux cell declares its load policy; the core logs it only with hi-res on.
        synced = bench.declaration("dynamic_recompiler", "4x", None, "parallel", hires_load="sync")
        self.assertEqual(synced.env, {"PARALLEL_RDP_HIRES_LOAD": "sync"})
        self.assertEqual(bench.qualify_log(base + line, "dynamic_recompiler", "4x", None, "parallel",
                                           declaration=synced, defaults=defaults)["options"]["gate"]["status"], "pass")
        # Older cores: the written-back file, or no check when neither exists.
        self.assertEqual(bench.qualify_log(base, "dynamic_recompiler", "4x", None, "parallel", declaration=decl,
                                           defaults=defaults, written_back=ran)["options"]["gate"]["status"], "pass")
        self.assertEqual(bench.qualify_log(base, "dynamic_recompiler", "4x", None, "parallel", declaration=decl)
                         ["options"]["gate"]["status"], "skip")

    def test_compare_refuses_cells_that_ran_different_options(self):
        a, b = summary([100]), summary([110])
        a["cells"][0]["options"] = {"effective": {"lod": "disabled", "only-old": "x"}}
        b["cells"][0]["options"] = {"effective": {"lod": "disabled", "only-new": "y"}}
        self.assertEqual(bench.compare(a, b)[0]["status"], "matched")
        b["cells"][0]["options"]["effective"]["lod"] = "enabled"
        with self.assertRaisesRegex(ValueError, "lod=disabled->enabled"):
            bench.compare(a, b)
        # A summary from before the gate compares as it always did.
        del a["cells"][0]["options"]
        self.assertEqual(bench.compare(a, b)[0]["status"], "matched")
        with self.assertRaises(ValueError):
            bench.summarize([sample(100) | {"options": {"effective": {"lod": "a"}}},
                             sample(110) | {"options": {"effective": {"lod": "b"}}}])

    def test_throughput_frontend_profile_matches_the_controls(self):
        entries = bench.profiles.frontend_profile("throughput")["entries"]
        for entry in entries:
            with self.subTest(entry["key"]):
                if entry["key"] == "video_context_driver":
                    self.assertEqual(bench.parser().parse_args([]).video_context, entry["value"])
                elif entry["key"] == "video_max_frame_latency":
                    self.assertIn('video_max_frame_latency="1"', Path(bench.__file__).read_text())
                else:
                    self.assertEqual(bench.CONTROLS[entry["key"]], entry["value"])

    def test_cells_record_the_rsp_and_schema_1_reads_as_cxd4(self):
        cells = bench.summarize([sample(100), sample(200) | {"rsp": "cxd4"}])
        self.assertEqual(sorted(c["rsp"] for c in cells), ["cxd4", "parallel"])
        old = summary([100])
        old["schema"] = "paralleish-benchmark/1"
        for cell in old["cells"]:
            del cell["rsp"]
        cxd4 = summary([110])
        cxd4["cells"][0]["rsp"] = "cxd4"
        self.assertEqual(bench.compare(old, cxd4)[0]["status"], "matched")
        self.assertEqual({r["status"] for r in bench.compare(old, summary([110]))}, {"added", "removed"})

    def test_android_midpoint_and_rejects_paused_or_reset_counter(self):
        start = bench.parse_status('GET_STATUS PLAYING game frame=600\n', 10, 10.2)
        end = bench.parse_status('GET_STATUS PLAYING game frame=900\n', 12, 12.2)
        self.assertAlmostEqual(start["t"], 10.1)
        self.assertAlmostEqual(bench.window_metrics(start, end)["fps"], 150)
        for reply in ('GET_STATUS PAUSED game frame=900', 'GET_STATUS PLAYING frame=-1', 'garbage'):
            with self.assertRaises(ValueError):
                bench.parse_status(reply, 1, 2)
        for bad in (end | {"frame": 0}, end | {"t": 1}):
            with self.assertRaises(ValueError):
                bench.window_metrics(start, bad)

    def test_android_window_accounts_for_rtt_and_scheduling(self):
        now = [1.0]
        def sleep(seconds):
            now[0] += seconds
        replies = iter([{"frame": 100, "t": .9, "rtt": .2}, {"frame": 2100, "t": 10.95, "rtt": .3}])
        with patch.object(bench.socket, "socket", side_effect=AssertionError("no network in contract")):
            result = bench.sample_window(lambda: next(replies), 10, clock=lambda: now[0], sleep=sleep)
        self.assertAlmostEqual(now[0], 10.9)
        self.assertAlmostEqual(result["seconds"], 10.05)
        self.assertAlmostEqual(result["fps"], 2000 / 10.05)

    def test_android_stages_isolated_config_and_cleans_up_without_device(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            base = root / "base.cfg"
            base.write_text('network_cmd_enable = "false"\nsavestate_auto_load = "false"\n')
            rom, state = root / "game.z64", root / "game.state"
            rom.write_bytes(b"rom")
            state.write_bytes(b"state")
            args = bench.parser().parse_args(["--android", "fake", "--out", str(root / "result"),
                                             "--base-config", str(base)])
            calls = []
            log = 'Starting R4300 emulator: Dynamic Recompiler\nStarting RSP: paraLLEl-RSP\nAuto-loading state succeeded\n'
            class FakeAndroid(bench.Android):
                def shell(self, *argv, check=True):
                    calls.append(argv)
                    return "100" if argv == ("getconf", "CLK_TCK") else ""
                def adb(self, *argv, check=True):
                    if argv[0] == "pull":
                        Path(argv[-1]).write_text(log)
                    return ""
            client = FakeAndroid(args)
            readings = [{"pid": "42", "t": 1, "ticks": 100, "max_rss_kib": 1000},
                        {"pid": "42", "t": 3, "ticks": 300, "max_rss_kib": 1200}]
            run = root / "run"
            with patch.object(client, "status", return_value={"frame": 100, "t": 1}), \
                 patch.object(client, "resources", side_effect=readings), \
                 patch.object(bench.time, "sleep"), \
                 patch.object(bench, "sample_window", return_value={"frames": 200, "seconds": 2, "fps": 100}):
                result = client.run({"rom": rom, "state": state, "savefile": None},
                                    "dynamic_recompiler", "1x", None, run)
            self.assertEqual(result["cpu_percent"], 100)
            self.assertEqual(result["max_rss_kib"], 1200)
            config = (run / "session.cfg").read_text()
            self.assertIn('network_cmd_enable = "true"', config)
            self.assertIn('savestate_auto_load = "true"', config)
            self.assertIn(client.remote, config)
            self.assertEqual(base.read_text().count('"false"'), 2)
            self.assertEqual(calls[-1], ("rm", "-rf", client.remote))
            with patch.object(client, "_run", side_effect=ValueError("failed staging")), \
                 self.assertRaisesRegex(ValueError, "failed staging"):
                client.run({}, "dynamic_recompiler", "1x", None, root / "failed")
            self.assertEqual(calls[-1], ("rm", "-rf", client.remote))

    def test_android_proc_stat_handles_thread_names_with_spaces(self):
        fields = ['S'] + ['0'] * 10 + ['123', '45'] + ['0'] * 10
        self.assertEqual(bench.parse_proc_stat('42 (RetroArch (main)) ' + ' '.join(fields)), 168)

    def test_inputs_reuse_verified_archive_blob_and_savefile_resolution(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            archive = root / 'game.zip'
            with zipfile.ZipFile(archive, 'w') as z:
                z.writestr('nested/game.z64', b'rom')
            state_sha = hashlib.sha256(b'state').hexdigest()
            save_sha = hashlib.sha256(b'save').hexdigest()
            for folder, sha, suffix, payload in [('states', state_sha, '.state', b'state'),
                                                  ('savefiles', save_sha, '.srm', b'save')]:
                (root / folder).mkdir()
                (root / folder / (sha + suffix + '.gz')).write_bytes(gzip.compress(payload))
            rom_sha = bench.regression.sha256_file(archive)
            rom_map = root / 'rom-map.json'
            rom_map.write_text(json.dumps({rom_sha: str(archive)}))
            args = argparse.Namespace(rom=None, rom_map=rom_map, blobs=root, rom_cache=root / 'rom-cache')
            scene = {"scene": 'game', "scenario": 'group/anchor.json', "rom_sha256": rom_sha,
                         "state_sha256": state_sha, "savefile_sha256": save_sha}
            inputs = bench.prepare_scene(scene, args, root / 'staging')
            self.assertEqual(inputs['rom'].read_bytes(), b'rom')
            self.assertEqual(inputs['state'].read_bytes(), b'state')
            self.assertEqual(inputs['savefile'].read_bytes(), b'save')
            # A mislabeled or corrupted compressed blob must fail before runtime.
            (root / 'states' / (state_sha + '.state.gz')).write_bytes(gzip.compress(b'wrong'))
            with self.assertRaises(bench.regression.RunFailure):
                bench.prepare_scene(scene, args, root / 'bad')

    def test_manifest_has_eight_unique_pinned_scenes_and_no_private_paths(self):
        manifest = json.loads((REPO / 'tools/benchmark/scenes.json').read_text())
        self.assertEqual(len(manifest['scenes']), 8)
        self.assertEqual(len({s['scene'] for s in manifest['scenes']}), 8)
        for scene in manifest['scenes']:
            self.assertFalse(Path(scene['scenario']).is_absolute())
            for key in ('state_sha256', 'rom_sha256'):
                self.assertRegex(scene[key], r'^[0-9a-f]{64}$')

    def test_engine_pairs_give_block_jit_frame_time_against_the_recompiler(self):
        rows = []
        for scene, dyn, bjit in (("sm64", 100, 125), ("oot", 90, 90), ("pm", 80, 100)):
            rows += [sample(dyn) | {"scene": scene}, sample(bjit) | {"scene": scene, "engine": "block_jit"}]
        rows.append(sample(70) | {"scene": "mk64"})  # no block_jit counterpart: not paired
        rows.append(sample(60) | {"scene": "sm64", "engine": "block_jit", "scale": "4x"})
        groups = bench.engine_pairs(bench.summarize(rows))
        self.assertEqual(len(groups), 1)
        group = groups[0]
        self.assertEqual((group["rsp"], group["scale"], group["pack"], group["scenes"]), ("parallel", "1x", False, 3))
        ratios = {c["scene"]: c["frame_time_ratio"] for c in group["cells"]}
        self.assertEqual(ratios, {"sm64": 0.8, "oot": 1.0, "pm": 0.8})
        self.assertAlmostEqual(group["geomean_frame_time_ratio"], (0.8 * 1.0 * 0.8) ** (1 / 3))

    def test_engines_are_named(self):
        with patch("sys.stderr", new_callable=io.StringIO) as err, self.assertRaises(SystemExit) as exit_:
            bench.main([])
        self.assertEqual(exit_.exception.code, 2)
        self.assertIn("--engines is required", err.getvalue())
        # With an engine named, only the run inputs are missing.
        with patch("sys.stderr", new_callable=io.StringIO) as err, self.assertRaises(SystemExit):
            bench.main(["--engines", "pure_interpreter"])
        self.assertIn("--core, --base-config", err.getvalue())

    def test_compare_cli_needs_no_emulator_inputs(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'summary.json'
            path.write_text(json.dumps(summary([100, 110, 105])))
            proc = subprocess.run([sys.executable, str(Path(bench.__file__)), '--compare', str(path), str(path)],
                                  text=True, capture_output=True, check=True)
            self.assertEqual(json.loads(proc.stdout)[0]['delta_fps'], 0)


if __name__ == '__main__':
    unittest.main()
