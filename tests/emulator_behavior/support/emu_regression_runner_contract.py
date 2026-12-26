"""Exercise tools/regression/run_scenarios.py against a fake adapter, without an emulator."""
import gzip
import importlib.util
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import zlib

REPO = Path(__file__).resolve().parents[3]
RUNNER = REPO / "tools/regression/run_scenarios.py"
spec = importlib.util.spec_from_file_location("regression_runner", RUNNER)
runner = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = runner
spec.loader.exec_module(runner)

# Mimics the interactive adapter's CLI and outputs. FAKE_ADAPTER_PLAN selects
# a fault: ram/capture overrides, or fail=step|load|orphan; "log" lines go into
# the session log when the session starts. With "watchdog" in
# the plan, start also leaves a TTL watchdog stand-in (and a child of it) that
# names the bundle and outlives the session, and marks it as the real adapter
# does in BUNDLE/session.watchdog.pid unless the value is "unmarked". With "frontend" in
# the plan, start also launches a stand-in frontend that answers the session
# FIFO through the log, as RetroArch does for the direct transport; its
# "frontend" value selects a fault: overshoot or die-on-step.
FAKE_ADAPTER = r'''#!/usr/bin/env python3
import contextlib, json, os, shutil, signal, struct, subprocess, sys, zlib
from pathlib import Path

plan = json.loads(os.environ.get("FAKE_ADAPTER_PLAN", "{}"))
sub, rest, opts, flags = sys.argv[1], sys.argv[2:], {}, set()
while rest:
    if rest[0] in ("--start-paused", "--paused"):
        flags.add(rest.pop(0))
    else:
        opts[rest[0]] = rest[1]
        del rest[:2]
if sub == "doctor":
    print("DOCTOR clean")
    raise SystemExit(0)
bundle = Path(opts["--bundle-dir"])
state_file, log = bundle / "fake.json", bundle / "logs/retroarch.log"
core_states = bundle / "states/ParaLLEish"
fifo = bundle / "retroarch.stdin"

def emit(line):
    with log.open("a") as out:
        out.write(line + "\n")

def memory(address, size, frame):
    return bytes.fromhex(plan["ram"]) if "ram" in plan else bytes(
        (int(address, 16) + frame + k) & 0xFF for k in range(size))

if sub == "frontend":
    # State is written before the reply, so an adapter call that follows an
    # acknowledged command sees its effect.
    while True:
        with fifo.open() as commands:
            for command in commands:
                command = command.strip()
                st = json.loads(state_file.read_text())
                verb, *args = command.split()
                if verb == "QUIT":
                    raise SystemExit(0)
                if verb != "GET_STATUS":
                    with (bundle / "commands.log").open("a") as out:
                        out.write(command + "\n")
                if verb == "GET_STATUS":
                    emit(f"[INFO] GET_STATUS PAUSED n64,{st['stem']},crc32=1,frame={st['frame']}")
                    continue
                if verb == "STEP_FRAME":
                    if plan["frontend"] == "die-on-step" and st["body"] is not None:
                        raise SystemExit(1)
                    st["frame"] += int(args[0]) + (plan["frontend"] == "overshoot" and st["body"] is not None)
                elif verb == "READ_CORE_MEMORY":
                    command = f"READ_CORE_MEMORY {args[0]} " + memory(args[0], int(args[1]), st["frame"]).hex(" ")
                else:
                    st["inputs"].append(command)
                state_file.write_text(json.dumps(st))
                emit("[INFO] " + command)

if sub == "watchdog":
    child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)", str(bundle / "watchdog-child")])
    child.wait()
    raise SystemExit(0)

if sub == "start":
    if "local_root" in plan:
        assert bundle.is_relative_to(Path(plan["local_root"])), bundle
        os.mkfifo(bundle / "retroarch.stdin")
    (bundle / "start-options.json").write_text(json.dumps(opts))
    assert "--start-paused" in flags and opts["--mode"] in ("off", "on")
    (bundle / "session-env.json").write_text(json.dumps(dict(os.environ)))
    # The core runs with its defaults plus the runner's options file, and logs
    # the set it got. "effective" simulates a frontend that supplied something
    # else, "options_log": False a core older than the line.
    template = Path(opts["--core-options-template"]).read_text()
    (bundle / "core-options.launch.opt").write_text(template)
    given = {k.strip(): v.strip().strip('"') for k, _, v in
             (line.partition("=") for line in template.splitlines()) if k.strip()}
    defaults = json.loads(Path(os.environ["FAKE_CORE_DEFAULTS"]).read_text())["options"]
    effective = {k: given.get(k, v["default"]) for k, v in defaults.items()}
    effective.update(plan.get("effective", {}))
    if plan.get("options_log", True):
        emit("[libretro INFO] Core options [load 1/1]: "
             + " ".join(f"{k}={v}(frontend)" for k, v in effective.items()))
    for line in plan.get("extra_log", []):
        emit(line)
    # "core_scale" simulates a core that used another scale than its options
    # say, None a core that logs no scale line (old 1x).
    scale = plan.get("core_scale", effective["parallel-n64-parallel-rdp-upscaling"])
    emit("[libretro INFO] Using 3 sync frames for parallel-RDP.")
    if scale is not None:
        emit(f"[libretro INFO] Using {scale} upscaling!")
    for line in plan.get("log", []):
        emit(line)
    if "PARALLEL_RDP_FORCE_SYNC_SHADER" in os.environ:
        emit(f"[libretro INFO] Overriding force sync shader = {os.environ['PARALLEL_RDP_FORCE_SYNC_SHADER']}.")
    # The core logs this line when its options turn accurate timing on;
    # "core_accurate" False simulates a core that did not apply it.
    if effective.get("parallel-n64-accurate-timing") == "enabled" and plan.get("core_accurate", True):
        emit("[libretro INFO] Accurate timing (core option): members 0x1, RSP time slice on, stalls on.")
    config = Path(opts["--extra-append-config"]).read_text()
    assert 'video_font_enable = "false"' in config
    if opts["--mode"] == "on":
        # hires-gating unless the plan names the environment it expects (None: unset).
        wanted = plan.get("on_env", {"PARALLEL_RDP_HIRES_GPU_BUDGET_MB": str(plan.get("budget_mb", 8192)),
                                     "PARALLEL_RDP_HIRES_LOAD": plan.get("hires_load", "sync"),
                                     "PARALLEL_RDP_FORCE_SYNC_SHADER": "1"})
        for name, value in wanted.items():
            assert os.environ.get(name) == value, (name, os.environ.get(name), value)
        budget = os.environ.get("PARALLEL_RDP_HIRES_GPU_BUDGET_MB")
        emit(f"[libretro INFO] Hi-res memory budget: bytes={int(budget) << 20} basis=environment."
             if budget else "[libretro INFO] Hi-res memory budget: bytes=1073741824 basis=heapBudget.")
        emit(f"[libretro INFO] Hi-res loading: policy={os.environ.get('PARALLEL_RDP_HIRES_LOAD', 'sync')}.")
        lookup = "override (PARALLEL_RDP_HIRES_CACHE_PATH)" if os.environ.get("PARALLEL_RDP_HIRES_CACHE_PATH") \
            else "system-directory"
        emit(f"[libretro INFO] Hi-res pack lookup: {plan.get('pack_lookup', lookup)}.")
        if lookup == "system-directory":
            assert any((bundle / "system/parallel-n64/hires").rglob("*.phrb")), "no pack staged for the shipped lookup"
    (bundle / "captures").mkdir(parents=True, exist_ok=True)
    if "--state-source" in opts:
        source = Path(opts["--state-source"])
        shutil.copytree(source, bundle / "states" / source.name)
    if "--savefile-source" in opts:
        savefiles = bundle / "savefiles/ParaLLEish"
        savefiles.mkdir(parents=True)
        shutil.copyfile(opts["--savefile-source"], savefiles / (Path(opts["--rom"]).stem + ".srm"))
    st = {"mode": opts["--mode"], "frame": 0, "stem": Path(opts["--rom"]).stem, "body": None, "inputs": []}
    state_file.write_text(json.dumps(st))
    (bundle / "extra-append-config.cfg").write_text(config)
    if "frontend" in plan:
        os.mkfifo(fifo)
        frontend = subprocess.Popen([sys.executable, __file__, "frontend", "--bundle-dir", str(bundle)],
                                    start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        (bundle / "session.pid").write_text(f"{frontend.pid}\n")
    if "watchdog" in plan:
        watchdog = subprocess.Popen([sys.executable, __file__, "watchdog", "--bundle-dir", str(bundle)],
                                    start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if plan["watchdog"] != "unmarked":
            (bundle / "session.watchdog.pid").write_text(f"{watchdog.pid}\n")
    print("[interactive] session ready")
    raise SystemExit(0)

st = json.loads(state_file.read_text())
if sub == "status":
    print(f"GET_STATUS PAUSED n64,{st['stem']},crc32=1,frame={st['frame']}")
elif sub == "send":
    command = opts["--command"]
    verb, *args = command.split()
    with (bundle / "commands.log").open("a") as out:
        out.write(command + "\n")
    if verb == "STEP_FRAME":
        if plan.get("fail") == "step" and st["body"] is not None:
            print(f"STEP_FRAME {args[0]} did not complete (still draining, or the session is not paused).",
                  file=sys.stderr)
            raise SystemExit(1)
        st["frame"] += int(args[0])
        print(command)
    elif verb == "SAVE_FILES":
        for path in (bundle / "savefiles").rglob("*.srm"):
            path.write_bytes(bytes.fromhex(plan["savefile"]) if "savefile" in plan else path.read_bytes())
        print("[SRAM] Saved successfully to savefile")
    elif verb == "READ_CORE_MEMORY":
        print(f"READ_CORE_MEMORY {args[0]} " + memory(args[0], int(args[1]), st["frame"]).hex(" "))
    else:
        st["inputs"].append(command)
        print(command)
elif sub == "load-slot":
    staged = core_states / f"{st['stem']}.state{opts['--slot']}"
    if plan.get("fail") == "load" or not staged.is_file() or "--paused" not in flags or st["frame"] < 1:
        emit("[State] Failed to load state")
        print("LOAD_STATE_SLOT_PAUSED failed to load state after retry.", file=sys.stderr)
        raise SystemExit(1)
    st["body"] = staged.read_bytes().hex()
    if plan.get("load") == "retried":
        emit("[State] Loading state")
        emit("[State] Failed to load state")
    emit("[State] Loading state")
    if plan.get("load") == "refused-late":
        emit("[State] Failed to load state")
elif sub == "screenshot":
    if plan.get("fail") == "empty-capture":
        raise SystemExit(0)
    capture = bundle / "captures" / f"shot-{st['frame']:06d}.png"
    if plan.get("fail") == "missing-capture":
        print(capture)
        raise SystemExit(0)
    capture.write_bytes(f"png:{st['frame']}:{plan.get('capture', 'base')}".encode())
    print(capture)
elif sub == "save-slot":
    if plan.get("fail") == "corrupt-state":
        core_states.mkdir(parents=True, exist_ok=True)
        (core_states / f"{st['stem']}.state{opts['--slot']}").write_bytes(b"#RZIPv\x01#" + b"x" * 13)
        raise SystemExit(0)
    body = bytes.fromhex(st["body"]) if st["body"] else b"M64+SAVE"
    body += f"|frame={st['frame']}|inputs={st['inputs']}|{plan.get('state', '')}".encode()
    packed = zlib.compress(body)
    core_states.mkdir(parents=True, exist_ok=True)
    (core_states / f"{st['stem']}.state{opts['--slot']}").write_bytes(
        b"#RZIPv\x01#" + struct.pack("<IQ", 1 << 17, len(body)) + struct.pack("<I", len(packed)) + packed)
elif sub == "stop":
    if "frontend" in plan:
        with contextlib.suppress(OSError, ValueError):
            os.killpg(int((bundle / "session.pid").read_text()), signal.SIGTERM)
        fifo.unlink(missing_ok=True)
    if st["mode"] == "on":
        # The core runs the policy its session asked for, unless the plan
        # simulates one that ran another ("core_hires_load").
        session_env = json.loads((bundle / "session-env.json").read_text())
        ran = plan.get("core_hires_load", session_env.get("PARALLEL_RDP_HIRES_LOAD", "async"))
        emit("[INFO] Hi-res residency summary: " + plan.get("residency",
             f"mode={ran} budget=8589934592 resident=3 resident_bytes=128 high_water_bytes=128 "
             "uploads=3 upload_bytes=128 evictions=0 refused_saturated=0 refused_too_large=0 "
             "decode_failures=0 load_ms_total=1.500 load_ms_max_frame=0.750 heap_usage=0 heap_budget=0 "
             "pending=0 refused_deferred=0 pending_frames_max=0 load_ms_worker=1.250 "
             "unsettled_frames=0 wait_ms_total=42.233 wait_ms_max=5.100 reduced=0 enlarged=0."))
        counts = plan.get("lookups", "lookups=5 hits=4 misses=1")
        draw_hits = plan.get("draw_hits", 3)
        emit(f"[INFO] Hi-res keying summary: {counts} "
             f"compat_draw_hits={draw_hits} compat_draw_ci_hits=0 compat_draw_ci_attempts=0 "
             "provider=on entries=12 native_sampled=0 compat=12 sampled_index=0 sampled_dupe_keys=0 "
             "sampled_dupe_entries=0 sampled_families=0 sources(phrb=12) "
             "descriptor_paths(sampled=0 native_checksum=0 compat=3) "
             "sampled_detail(family_singleton=0 ordered_surface_singleton=0 exact_selector=0).")
        if "jabo" in plan:
            emit(f"[INFO] Hi-res Jabo summary: {plan['jabo']} md5=1 memo_hits=0.")
        for line in plan.get("rules", []):
            emit(f"[INFO] Hi-res rule counters{line}.")
    if plan.get("fail") == "stop":
        print("[interactive] stop failed.", file=sys.stderr)
        state_file.write_text(json.dumps(st))
        raise SystemExit(1)
    if plan.get("fail") == "orphan":
        subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)", str(bundle / "fake-frontend")],
                         start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    print("[interactive] session exited cleanly.")
state_file.write_text(json.dumps(st))
'''


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


# One session-log line per renderer-failure pattern, as the core prints it.
FAILURE_LINES = {
    "compute-pipeline": "[ERROR]: Failed to create compute pipeline!",
    "graphics-pipeline": "[ERROR]: Failed to create graphics pipeline!",
    "group-pipeline": "[ERROR]: Failed to compile group pipeline.",
    "subgroup-size": "[ERROR]: Subgroup size configuration not supported.",
    "compile-failed": "[WARN]: Stalled compile (compute, f79ba452e574021c): thread 0 - 7642.583 us "
                      "(mode: sync, success: no).",
    "shader-module": "[ERROR]: Failed to create shader module.",
    "shader-reflection": "[ERROR]: Failed to reflect resource layout.",
    "pipeline-layout": "[ERROR]: Failed to create pipeline layout.",
    "update-template": "[ERROR]: Failed to create descriptor update template.",
    "set-layout": "[ERROR]: Failed to create descriptor set layout.",
    "render-pass": "[ERROR]: Failed to create render pass.",
    "framebuffer": "[ERROR]: Failed to create framebuffer.",
    "dropped-work": "[ERROR]: Failed to flush render state, dispatch will be dropped.",
    "dropped-draw": "[ERROR]: VK_KHR_draw_indirect_count not supported, dropping draw call.",
    "descriptor-pool": "[ERROR]: Failed to create descriptor pool.",
    "descriptor-sets": "[ERROR]: Failed to allocate descriptors on a fresh descriptor pool!",
    "hires-unavailable": "[WARN]: Hi-res resources unavailable (descriptor pool or frame-context limit).",
    "vi-image": "[ERROR]: Failed to allocate deinterlace image.",
    "queue-submit": "[ERROR]: vkQueueSubmit2 failed (code: -4).",
    "device-wait-idle": "[ERROR]: vkDeviceWaitIdle failed with code: -4",
    "fence-wait": "[ERROR]: Failed to wait for timeline semaphore!",
    "end-command-buffer": "[ERROR]: Failed to end command buffer.",
    "device-lost": "[ERROR] [Vulkan]: vkAcquireNextImageKHR returned VK_ERROR_DEVICE_LOST.",
    "vulkan-assert": "[ERROR]: Vulkan error at vulkan/command_buffer.cpp:2709.",
}
# Lines from passing sessions that resemble failures and must not reject them.
LOOKALIKE_LINES = (
    "[WARN]: Stalled compile (graphics, 293b130906bb01eb): thread 0 - 6147.134 us (mode: sync, success: yes).",
    # VK_PIPELINE_COMPILE_REQUIRED is not an error; the pipeline is then compiled another way.
    "[WARN]: Stalled compile (compute, 293b130906bb01eb): thread 1 - 12.000 us "
    "(mode: fail-on-compile-required, success: no).",
    "[ERROR] failed_to_start_audio_driver",
    "[INFO]: Hi-res rule counters: alpha_kill_draws=3456 formatsize_mismatch_drops=0 overlap_binding_drops=38.",
    "[INFO]: Disabling hi-res replacement shader path (device lacks a required feature).",
    "[libretro INFO] mupen64plus: Starting R4300 emulator: Dynamic Recompiler",
)


# The fake core's options, first value the default (as in the real core).
CORE_OPTIONS = {
    "parallel-n64-cpucore": ["dynamic_recompiler", "cached_interpreter", "pure_interpreter", "block_jit"],
    "parallel-n64-parallel-rdp-upscaling": ["auto", "1x", "2x", "4x", "8x"],
    "parallel-n64-parallel-rdp-hirestex": ["enabled", "disabled"],
    "parallel-n64-parallel-rdp-hirestex-filter": ["trilinear", "linear", "nearest"],
    "parallel-n64-parallel-rdp-native-tex-rect": ["enabled", "disabled"],
    "parallel-n64-parallel-rdp-native-texture-lod": ["enabled", "disabled"],
    "parallel-n64-rspplugin": ["auto", "parallel", "cxd4"],
    "parallel-n64-parallel-rdp-hirestex-dump": ["disabled", "enabled"],
    "parallel-n64-accurate-timing": ["disabled", "enabled"],
    "parallel-n64-pak1": ["none", "memory", "rumble"],
}


def rec_declaration(out: Path, record: dict) -> dict:
    return json.loads((out / record["bundle"] / "option-declaration.json").read_text())


class RegressionRunnerContract(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.adapter = self.root / "fake_adapter.py"
        self.adapter.write_text(FAKE_ADAPTER)
        self.adapter.chmod(0o755)
        for name in ("core.so", "retroarch", "base.cfg", "pack.phrb"):
            (self.root / name).write_bytes(name.encode())
        # The fake core's options as tools/sweep/core_info.py prints them.
        self.defaults = self.root / "core-defaults.json"
        self.defaults.write_text(json.dumps({"library": "fake", "options": {
            key: {"default": values[0], "values": values} for key, values in CORE_OPTIONS.items()}}))
        rom = b"fake rom"
        self.state = state = b"M64+SAVE" + b"\x01" * 32
        self.srm = srm = b"\x00" * 64
        blobs = self.root / "blobs"
        for kind, data, suffix in (("roms", rom, ".z64"), ("states", state, ".state"), ("savefiles", srm, ".srm")):
            (blobs / kind).mkdir(parents=True)
            (blobs / kind / f"{sha256(data)}{suffix}").write_bytes(data)
        self.scenarios = self.root / "scenarios"
        self.scenarios.mkdir()
        common = {"schema": "n64-regression-scenario/1", "game": {"rom_sha256": sha256(rom)},
                  "end": {"save_state": True}}
        self.write_scenario({
            **common, "id": "field-state",
            "start": {"kind": "state", "state_sha256": sha256(state), "savefile_sha256": sha256(srm)},
            "program": ["SET_INPUT_PORT 0 0x100", "STEP_FRAME 12", "CLEAR_INPUT_PORT 0", "STEP_FRAME 138"],
            "checkpoints": [
                {"after_frames": 42, "capture": True,
                 "ram": [{"name": "cue", "address": "0x800740A8", "length": 8}]},
                {"after_frames": 150, "capture": True},
            ],
            "tags": {"tier": ["nightly"]},
        })
        self.write_scenario({
            **common, "id": "boot-power-on", "start": {"kind": "power-on"},
            "program": ["STEP_FRAME 30"],
            "checkpoints": [{"after_frames": 30, "ram": [{"name": "cue", "address": "0x80000000", "length": 4}]}],
            "tags": {"tier": ["smoke", "nightly"]},
        })

    def tearDown(self):
        self.tmp.cleanup()

    def write_scenario(self, scenario):
        (self.scenarios / f"{scenario['id']}.json").write_text(json.dumps(scenario, indent=2))

    def run_runner(self, out, *extra, plan=None, mode="off", packs=None, transport="adapter", adapter=None,
                   grace="0.5"):
        # The direct transport needs the plan's stand-in frontend.
        if transport == "direct":
            plan = {"frontend": "ok", **(plan or {})}
        extra = ("--transport", transport, *extra)
        argv = [sys.executable, str(RUNNER), "--scenarios", str(self.scenarios),
                "--blobs", str(self.root / "blobs"), "--core", str(self.root / "core.so"),
                "--retroarch-bin", str(self.root / "retroarch"), "--base-config", str(self.root / "base.cfg"),
                "--runtime-class", "fake-4x", "--mode", mode, "--out", str(self.root / out),
                "--adapter", str(adapter or self.adapter), *(["--orphan-grace", grace] if grace else []),
                "--step-chunk", "50", "--core-defaults", str(self.defaults), *extra]
        if mode == "on":
            argv += packs if packs is not None else ["--pack", str(self.root / "pack.phrb")]
            if "--option-profile" not in extra:
                argv += ["--option-profile", "hires-gating"]
        env = {**os.environ, "FAKE_ADAPTER_PLAN": json.dumps(plan or {}), "FAKE_CORE_DEFAULTS": str(self.defaults),
               "PARALLEL_RDP_HIRES_GPU_BUDGET_MB": "1", "PARALLEL_RDP_HIRES_LOAD": "background",
               "PARALLEL_RDP_FORCE_SYNC_SHADER": "0",
               "RDP_INHERITED": "bad", "PARALLEL_N64_CPUCORE_OVERRIDE": "bad",
               "PARALLEL_N64_ACCURATE_TIMING_OVERRIDE": "enabled"}
        result = subprocess.run(argv, capture_output=True, text=True, env=env, timeout=120)
        results_path = self.root / out / "results.jsonl"
        records = [json.loads(line) for line in results_path.read_text().splitlines()] if results_path.is_file() else []
        return result, {r["scenario"]: r for r in records}

    def gates(self, record):
        return {g["name"]: g["status"] for g in record["gates"]}

    def record_golden(self, mode="off"):
        result, _ = self.run_runner(f"golden-{mode}", "--record-expectations", mode=mode)
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        return self.root / f"golden-{mode}" / "expectations"

    def pin_boot_savefile(self, sha=None):
        path = self.scenarios / "boot-power-on.json"
        scenario = json.loads(path.read_text())
        scenario["start"]["savefile_sha256"] = sha if sha is not None else sha256(self.srm)
        self.write_scenario(scenario)
        return path

    def test_power_on_savefile_reaches_adapter_start_raw_and_compressed(self):
        self.pin_boot_savefile()
        for form in ("raw", "compressed"):
            with self.subTest(form=form):
                if form == "compressed":
                    self.compress_blobs("savefiles")
                result, records = self.run_runner(f"sram-boot-{form}", "--select", "boot-power-on")
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                record = records["boot-power-on"]
                bundle = self.root / f"sram-boot-{form}" / record["bundle"]
                options = json.loads((bundle / "start-options.json").read_text())
                self.assertIn("--savefile-source", options)
                self.assertNotIn("--state-source", options)
                staged = list((bundle / "savefiles/ParaLLEish").glob("*.srm"))
                self.assertEqual(len(staged), 1)
                self.assertEqual(staged[0].read_bytes(), self.srm)
                self.assertEqual(record["frames_run"], 30)

    def test_power_on_savefile_requires_valid_sha_and_matching_blob(self):
        path = self.pin_boot_savefile("not-a-sha")
        with self.assertRaisesRegex(runner.ScenarioError, "start.savefile_sha256"):
            runner.parse_scenario(path)
        self.pin_boot_savefile()
        (self.root / "blobs/savefiles" / f"{sha256(self.srm)}.srm").write_bytes(b"corrupt")
        result, records = self.run_runner("bad-sram-boot", "--select", "boot-power-on")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        record = records["boot-power-on"]
        self.assertEqual(record["exit_class"], "not-run")
        self.assertIn("does not match its name", record["error"])
        self.assertFalse((self.root / "bad-sram-boot" / record["bundle"] / "start-options.json").exists())

    def test_empty_selection_fails_before_adapter_start(self):
        for selector in ("missing-*", "tier=missing"):
            with self.subTest(selector=selector):
                result, records = self.run_runner("empty", "--select", selector)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertIn("selection matched zero scenarios", result.stderr)
                self.assertEqual(records, {})
                self.assertFalse((self.root / "empty").exists())
        result, records = self.run_runner("no-packs", mode="on", packs=self.pack_map("none.json", {}))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("selection matched zero scenarios", result.stderr)
        self.assertEqual(records, {})
        self.assertFalse((self.root / "no-packs").exists())
        for path in self.scenarios.glob("*.json"):
            scenario = json.loads(path.read_text())
            path.write_text(json.dumps({**scenario, "modes": ["off"]}))
        result, records = self.run_runner("no-mode", mode="on")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("selection matched zero scenarios", result.stderr)
        self.assertEqual(records, {})

    def test_direct_transport_matches_the_adapter_transport(self):
        observed = ("exit_class", "load", "frames_run", "end_state_sha256", "end_savefile_sha256", "log_flags")
        runs = {}
        for transport in ("adapter", "direct"):
            result, records = self.run_runner(f"via-{transport}", "--record-expectations", transport=transport)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            runs[transport] = records
            for record in records.values():
                self.assertEqual(record["transport"], transport)
        for scenario, direct in runs["direct"].items():
            adapter = runs["adapter"][scenario]
            self.assertEqual({key: direct[key] for key in observed}, {key: adapter[key] for key in observed})
            self.assertEqual([{k: cp[k] for k in ("after_frames", "ram", "ram_errors", "capture_sha256")}
                              for cp in direct["checkpoints"]],
                             [{k: cp[k] for k in ("after_frames", "ram", "ram_errors", "capture_sha256")}
                              for cp in adapter["checkpoints"]])
            # The frontend receives the same program either way.
            programs = [(self.root / f"via-{transport}" / runs[transport][scenario]["bundle"] / "commands.log")
                        .read_text() for transport in ("adapter", "direct")]
            self.assertEqual(programs[0], programs[1])
        # Expectations recorded through one transport gate the other.
        result, records = self.run_runner("cross", "--expectations", str(self.root / "via-adapter/expectations"),
                                          transport="direct")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual({runner.outcome(record) for record in records.values()}, {"pass"})

    def test_direct_transport_disables_audio_sync_and_shortens_adapter_polls(self):
        for transport, audio_off, poll in (("adapter", False, None), ("direct", True, "0.02")):
            with self.subTest(transport=transport):
                result, records = self.run_runner(f"config-{transport}", "--select", "boot-power-on",
                                                  transport=transport)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                bundle = self.root / f"config-{transport}" / records["boot-power-on"]["bundle"]
                config = (bundle / "extra-append-config.cfg").read_text()
                self.assertEqual('audio_sync = "false"' in config, audio_off)
                session_env = json.loads((bundle / "session-env.json").read_text())
                self.assertEqual(session_env.get("RETROARCH_SESSION_POLL_SECONDS"), poll)

    def test_direct_transport_rejects_a_step_past_its_target(self):
        result, records = self.run_runner("overshoot", "--select", "field-state",
                                          plan={"frontend": "overshoot"}, transport="direct")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        record = records["field-state"]
        self.assertEqual(record["exit_class"], "step-timeout")
        self.assertIn("stepped past frame", record["error"])

    def test_direct_transport_reports_a_frontend_that_exits_mid_step(self):
        started = time.monotonic()
        result, records = self.run_runner("died", "--select", "field-state",
                                          plan={"frontend": "die-on-step"}, transport="direct")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        record = records["field-state"]
        self.assertEqual(record["exit_class"], "nonzero")
        self.assertIn("session ended", record["error"])
        self.assertLess(time.monotonic() - started, 30)  # not the step's own timeout

    def test_direct_transport_refuses_commands_while_a_step_is_in_flight(self):
        bundle = self.root / "bundle"
        (bundle / "logs").mkdir(parents=True)
        log = bundle / "logs/retroarch.log"
        log.touch()
        os.mkfifo(bundle / "retroarch.stdin")
        (bundle / "session.pid").write_text(f"{os.getpgrp()}\n")
        status = ["PLAYING", 7]

        def frontend():
            # Opened for writing too, as in the session: no end of file, so no command is lost with a closing reader.
            with os.fdopen(os.open(bundle / "retroarch.stdin", os.O_RDWR)) as commands:
                for command in commands:
                    reply = (f"GET_STATUS {status[0]} n64,rom,crc32=1,frame={status[1]}"
                             if command.startswith("GET_STATUS") else command.strip())
                    with log.open("a") as out:
                        out.write(f"[INFO] {reply}\n")

        thread = threading.Thread(target=frontend, daemon=True)
        thread.start()
        session = runner.DirectSession(self.adapter, bundle, dict(os.environ))
        (bundle / "session.step-target").write_text("20\n")
        with self.assertRaisesRegex(runner.RunFailure, "still in flight"):
            session.send("SET_INPUT_PORT 0 0x100")
        self.assertNotIn("SET_INPUT_PORT", log.read_text())
        # Once the earlier step has paused at its target, the stale marker is cleared.
        status[:] = ["PAUSED", 20]
        reply = session.send("SET_INPUT_PORT 0 0x100")
        self.assertTrue(reply.ok, reply.describe())
        self.assertEqual(reply.stdout, "SET_INPUT_PORT 0 0x100\n")
        self.assertFalse((bundle / "session.step-target").exists())
        self.assertEqual(session.status(), ("PAUSED", 20))

    def test_records_expectations_then_passes_clean_run(self):
        before = {p.name: p.read_bytes() for p in self.scenarios.iterdir()}
        expectations = self.record_golden()
        self.assertEqual(before, {p.name: p.read_bytes() for p in self.scenarios.iterdir()})

        golden = json.loads((expectations / "field-state.expect.json").read_text())
        entry = golden["conditions"]["off:fake-4x"]
        self.assertEqual(entry["core_sha256"], sha256(b"core.so"))
        self.assertEqual(set(entry["checkpoints"]), {"42", "150"})
        self.assertIn("capture_sha256", entry["checkpoints"]["42"])
        self.assertIs(entry["checkpoints"]["42"]["uniform_black"], False)
        self.assertRegex(entry["checkpoints"]["42"]["ram"]["cue"], r"^[0-9a-f]{16}$")
        saved = self.root / "golden-off/bundles/field-state__off__fake-4x/states/ParaLLEish"
        rzip = next(saved.glob("*.state2")).read_bytes()
        self.assertEqual(entry["end_state_sha256"], sha256(zlib.decompress(rzip[24:])))

        result, records = self.run_runner("clean", "--expectations", str(expectations))
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        for record in records.values():
            self.assertEqual(record["exit_class"], "clean")
            self.assertEqual({g["status"] for g in record["gates"] if g["name"] != "liveness"}, {"pass"}, record["gates"])
            self.assertEqual(self.gates(record)["liveness"], "pass" if record["scenario"] == "field-state" else "skip")
        commands = (self.root / "clean/bundles/field-state__off__fake-4x/commands.log").read_text().split("\n")
        steps = [int(c.split()[1]) for c in commands if c.startswith("STEP_FRAME")]
        self.assertEqual(steps, [1, 12, 30, 50, 50, 8])  # bootstrap, then chunks split at checkpoint 42
        self.assertEqual(records["field-state"]["frames_run"], 150)

        rerun, _ = self.run_runner("clean", "--expectations", str(expectations), "--resume")
        self.assertEqual(rerun.returncode, 0)
        self.assertEqual(len((self.root / "clean/results.jsonl").read_text().splitlines()), 2)

    def test_local_bundle_publishes_stopped_session_and_capture_paths(self):
        scratch = self.root / "live"
        out = self.root / "published"
        args = ("--select", "field-state", "--local-bundles", str(scratch))
        result, records = self.run_runner(out.name, *args, plan={"local_root": str(scratch)})
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        record = records["field-state"]
        bundle = out / record["bundle"]
        self.assertIn("session exited cleanly", (bundle / "logs/regression.adapter.log").read_text())
        self.assertTrue((out / record["checkpoints"][0]["capture_path"]).is_file())
        self.assertFalse((bundle / "retroarch.stdin").exists())
        self.assertEqual(list(scratch.iterdir()), [])

        resumed, _ = self.run_runner(out.name, *args, "--resume")
        self.assertEqual(resumed.returncode, 0, resumed.stderr + resumed.stdout)
        self.assertIn("1 already recorded", resumed.stdout)
        self.assertEqual(len((out / "results.jsonl").read_text().splitlines()), 1)

    def test_local_bundle_survives_publication_failure(self):
        scratch = self.root / "live"
        out = self.root / "blocked"
        out.mkdir()
        (out / "bundles").write_text("occupied")
        result, records = self.run_runner(out.name, "--select", "field-state",
                                          "--local-bundles", str(scratch), plan={"local_root": str(scratch)})
        self.assertEqual(result.returncode, 2, result.stderr + result.stdout)
        self.assertEqual(records, {})
        retained, = scratch.glob("*/bundles/*")
        self.assertTrue((retained / "logs/regression.adapter.log").is_file())
        self.assertIn(str(retained.parent.parent), result.stderr)

    def test_missing_expectations_fail_unless_allowed(self):
        for flags, rc in (((), 1), (("--allow-missing-expectations",), 0)):
            result, records = self.run_runner("missing" + str(rc), "--expectations", str(self.root / "absent"), *flags)
            self.assertEqual(result.returncode, rc, result.stdout + result.stderr)
            self.assertTrue(all(runner.outcome(r) == "no-coverage" for r in records.values()))

    def test_settle_without_goldens_is_diagnostic_only(self):
        for scenario_id, kind in (("field-state", "play-finding-at-flag"), ("boot-power-on", "play-finding")):
            scenario = json.loads((self.scenarios / f"{scenario_id}.json").read_text())
            self.write_scenario({**scenario, "source": {"kind": kind}})
        goldens = self.record_golden()
        (goldens / "boot-power-on.expect.json").unlink()
        result, rows = self.run_runner("pair", "--expectations", str(goldens))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        settle = rows["boot-power-on"]
        self.assertEqual(settle["source_kind"], "play-finding")
        self.assertEqual(runner.outcome(settle), "no-coverage")
        self.assertEqual(runner.outcome(rows["field-state"]), "pass")
        for override in ({"exit_class": "error"}, {"expectation_source": "scenario"},
                         {"source_kind": "play-finding-at-flag"},
                         {"gates": [{"name": "load", "status": "fail"}]}):
            self.assertTrue(runner.result_fails({**settle, **override}, True), override)

    def test_black_capture_threshold_ignores_alpha(self):
        def chunk(kind, data):
            return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

        path = self.root / "capture.png"
        for color, pixels, expected in [(2, [1, 0, 1, 0, 1, 0], 0), (2, [0, 1, 2, 0, 0, 0], 1),
                                        (6, [1, 1, 0, 255, 0, 0, 1, 0], 0), (6, [0, 2, 0, 0] * 2, 1)]:
            header = struct.pack(">IIBBBBB", 2, 1, 8, color, 0, 0, 0)
            path.write_bytes(bytes.fromhex("89504e470d0a1a0a") + chunk(b"IHDR", header) +
                             chunk(b"IDAT", zlib.compress(bytes([0, *pixels]))) + chunk(b"IEND", b""))
            result = subprocess.run([sys.executable, REPO / "tools/adapters/png_uniform_black.py", path])
            self.assertEqual(result.returncode, expected, pixels)

    def test_failed_gate_cannot_record_expectations(self):
        result, records = self.run_runner("bad-golden", "--record-expectations", mode="on",
                                          plan={"residency": "budget=100 resident_bytes=101"})
        self.assertEqual(result.returncode, 1)
        self.assertFalse((self.root / "bad-golden/expectations").exists())

    def test_environment_is_isolated_and_explicit_overrides_change_condition(self):
        _, records = self.run_runner("isolated", "--select", "field-state")
        rec = records["field-state"]
        env = json.loads((self.root / "isolated" / rec["bundle"] / "session-env.json").read_text())
        for name in ("PARALLEL_RDP_HIRES_GPU_BUDGET_MB",
                     "PARALLEL_RDP_FORCE_SYNC_SHADER", "RDP_INHERITED", "PARALLEL_N64_CPUCORE_OVERRIDE",
                     "PARALLEL_N64_ACCURATE_TIMING_OVERRIDE"):
            self.assertNotIn(name, env)
        # The inherited "background" is replaced by the runner's own pin.
        self.assertEqual(env["PARALLEL_RDP_HIRES_LOAD"], "sync")
        _, records = self.run_runner("explicit", "--select", "field-state", "--env", "RDP_TEST=hello")
        rec = records["field-state"]
        env = json.loads((self.root / "explicit" / rec["bundle"] / "session-env.json").read_text())
        self.assertEqual(env["RDP_TEST"], "hello")
        self.assertEqual(rec["env"], {"RDP_TEST": "hello"})
        self.assertIn(":env-", rec["condition"])

    def test_accurate_timing_is_a_named_condition_the_core_must_confirm(self):
        # The inherited variable (run_runner sets it) is stripped: the default
        # condition never runs the option by accident.
        _, plain = self.run_runner("default-timing", "--select", "boot-power-on")
        base = plain["boot-power-on"]
        self.assertEqual(base["condition"], "off:fake-4x")
        self.assertIsNone(base["accurate_timing"])
        self.assertNotIn("accurate_timing", self.gates(base))
        self.assertNotIn("accurate-timing", (self.root / "default-timing" / base["bundle"]
                                             / "core-options.launch.opt").read_text())
        result, records = self.run_runner("accurate", "--select", "boot-power-on", "--accurate-timing")
        rec = records["boot-power-on"]
        self.assertEqual(rec["condition"], "off:fake-4x:accurate-timing")
        self.assertEqual(rec["option_profile"], "shipped+accurate-timing")
        self.assertNotEqual(rec["bundle"], base["bundle"])
        # The option reaches the core through the profile's options file, not
        # the adapter variable, and the options gate sees the core apply it.
        bundle = self.root / "accurate" / rec["bundle"]
        self.assertIn('parallel-n64-accurate-timing = "enabled"\n', (bundle / "core-options.launch.opt").read_text())
        env = json.loads((bundle / "session-env.json").read_text())
        self.assertNotIn("PARALLEL_N64_ACCURATE_TIMING_OVERRIDE", env)
        self.assertEqual(rec["accurate_timing"], {"requested": True, "core": True})
        self.assertEqual(self.gates(rec)["accurate_timing"], "pass")
        self.assertEqual(self.gates(rec)["options"], "pass")
        # Naming the profile is the same condition as the flag.
        _, records = self.run_runner("by-profile", "--select", "boot-power-on",
                                     "--option-profile", "shipped+accurate-timing")
        self.assertEqual((records["boot-power-on"]["condition"], records["boot-power-on"]["bundle"]),
                         (rec["condition"], rec["bundle"]))
        # A core that did not apply the option fails the row.
        result, records = self.run_runner("ignored", "--select", "boot-power-on", "--accurate-timing",
                                          plan={"core_accurate": False})
        self.assertEqual(result.returncode, 1)
        self.assertEqual(self.gates(records["boot-power-on"])["accurate_timing"], "fail")
        # The condition has one spelling.
        result, records = self.run_runner("via-env", "--select", "boot-power-on",
                                          "--env", "PARALLEL_N64_ACCURATE_TIMING_OVERRIDE=enabled")
        self.assertEqual(result.returncode, 2)
        self.assertIn("use --accurate-timing", result.stderr)
        self.assertEqual(records, {})

    def test_rdp_coverage_points_the_core_at_the_bundle_without_changing_the_condition(self):
        _, plain = self.run_runner("uncovered", "--select", "field-state")
        _, covered = self.run_runner("covered", "--select", "field-state",
                                     "--rdp-coverage", "--rdp-coverage-interval", "60")
        rec, base = covered["field-state"], plain["field-state"]
        bundle = (self.root / "covered" / rec["bundle"]).resolve()
        env = json.loads((bundle / "session-env.json").read_text())
        self.assertEqual(Path(env["PARALLEL_RDP_COVERAGE"]).resolve(), bundle / "rdp-coverage.json")
        self.assertEqual(env["PARALLEL_RDP_COVERAGE_INTERVAL_FRAMES"], "60")
        self.assertEqual(rec["rdp_coverage"], "rdp-coverage.json")
        self.assertEqual((rec["condition"], rec["bundle"]), (base["condition"], base["bundle"]))
        env = json.loads((self.root / "uncovered" / base["bundle"] / "session-env.json").read_text())
        self.assertNotIn("PARALLEL_RDP_COVERAGE", env)
        self.assertIsNone(base["rdp_coverage"])

    def test_recording_audio_does_not_change_the_condition(self):
        _, plain = self.run_runner("silent", "--select", "field-state")
        _, recorded = self.run_runner("recorded", "--select", "field-state", "--record-audio")
        rec, base = recorded["field-state"], plain["field-state"]
        env = json.loads((self.root / "recorded" / rec["bundle"] / "session-env.json").read_text())
        self.assertEqual((env["PARALLEL_N64_AUDIO_RECORD"], rec["audio"]), ("enabled", "system/audio.n64audio"))
        self.assertEqual((rec["condition"], rec["bundle"]), (base["condition"], base["bundle"]))
        env = json.loads((self.root / "silent" / base["bundle"] / "session-env.json").read_text())
        self.assertNotIn("PARALLEL_N64_AUDIO_RECORD", env)
        self.assertIsNone(base["audio"])

    def test_async_hires_loading_is_an_explicit_override_of_the_pinned_policy(self):
        # Every on-mode session is checked for the pinned sync policy by the
        # fake adapter; here it expects the override instead.
        _, records = self.run_runner("async-lane", "--select", "boot-power-on", "--env",
                                     "PARALLEL_RDP_HIRES_LOAD=async", mode="on", plan={"hires_load": "async"})
        rec = records["boot-power-on"]
        self.assertEqual(rec["exit_class"], "clean", rec["error"])
        self.assertEqual(rec["env"], {"PARALLEL_RDP_HIRES_LOAD": "async"})
        self.assertIn(":env-", rec["condition"])
        self.assertEqual(rec["hires_load"], {"requested": "async", "core": "async"})
        self.assertEqual(self.gates(rec)["hires.load_policy"], "pass")

    def test_every_mode_pins_sync_loading_and_records_what_the_core_ran(self):
        # The core's own default is async; no session may run it by accident.
        for mode, scenario in (("off", "field-state"), ("on", "field-state")):
            with self.subTest(mode=mode):
                _, records = self.run_runner(f"pinned-{mode}", "--select", scenario, mode=mode)
                rec = records[scenario]
                env = json.loads((self.root / f"pinned-{mode}" / rec["bundle"] / "session-env.json").read_text())
                self.assertEqual(env["PARALLEL_RDP_HIRES_LOAD"], "sync")
                self.assertEqual(rec["hires_load"]["requested"], "sync")
                self.assertNotIn(":env-", rec["condition"])
        self.assertEqual(rec["hires_load"], {"requested": "sync", "core": "sync"})
        self.assertEqual(self.gates(rec)["hires.load_policy"], "pass")

    def test_a_core_that_ran_another_policy_fails_the_session(self):
        result, records = self.run_runner("wrong-policy", "--select", "field-state", mode="on",
                                          plan={"core_hires_load": "async"})
        self.assertNotEqual(result.returncode, 0)
        rec = records["field-state"]
        self.assertEqual(rec["hires_load"], {"requested": "sync", "core": "async"})
        self.assertEqual(self.gates(rec)["hires.load_policy"], "fail")

    def test_requested_scale_reaches_the_session_and_is_checked(self):
        # The runtime class suffix requests the scale; it reaches the session
        # although inherited PARALLEL_RDP_* variables are stripped.
        _, records = self.run_runner("scale-1x", "--select", "boot-power-on", "--runtime-class", "fake-1x")
        rec = records["boot-power-on"]
        # What ships picks a scale by GPU and loads installed packs, so the session names both.
        self.assertEqual((self.root / "scale-1x" / rec["bundle"] / "core-options.launch.opt").read_text(),
                         'parallel-n64-parallel-rdp-upscaling = "1x"\n'
                         'parallel-n64-parallel-rdp-hirestex = "disabled"\n'
                         'parallel-n64-pak1 = "none"\n')
        self.assertEqual(rec["upscaling"], {"requested": "1x", "core": "1x"})
        self.assertEqual(self.gates(rec)["upscaling"], "pass")
        self.assertEqual(self.gates(rec)["options"], "pass")
        _, records = self.run_runner("scale-4x", "--select", "boot-power-on")
        rec = records["boot-power-on"]
        self.assertEqual((self.root / "scale-4x" / rec["bundle"] / "core-options.launch.opt").read_text(),
                         'parallel-n64-parallel-rdp-upscaling = "4x"\n'
                         'parallel-n64-parallel-rdp-hirestex = "disabled"\n'
                         'parallel-n64-pak1 = "none"\n')
        # The scale, hi-res off, no pak and the runner's sync loading are the only entries of a shipped 4x session.
        self.assertEqual([(e["source"], e["key"], e["value"]) for e in rec_declaration(self.root / "scale-4x", rec)["entries"]],
                         [("axis:scale", "parallel-n64-parallel-rdp-upscaling", "4x"),
                          ("axis:presentation", "parallel-n64-parallel-rdp-hirestex", "disabled"),
                          ("axis:paks", "parallel-n64-pak1", "none"),
                          ("axis:hires-load", "PARALLEL_RDP_HIRES_LOAD", "sync")])
        # A core that logs no scale line rendered at 1x.
        _, records = self.run_runner("scale-old", "--select", "boot-power-on", "--runtime-class", "fake-1x",
                                     plan={"core_scale": None})
        self.assertEqual(records["boot-power-on"]["upscaling"]["core"], "1x")
        # A core that used another scale fails the row.
        result, records = self.run_runner("scale-wrong", "--select", "boot-power-on", "--runtime-class", "fake-1x",
                                          plan={"core_scale": "4x"})
        self.assertEqual(result.returncode, 1)
        rec = records["boot-power-on"]
        self.assertEqual(rec["upscaling"], {"requested": "1x", "core": "4x"})
        self.assertEqual(self.gates(rec)["upscaling"], "fail")

    def test_conflicting_scale_requests_refuse_to_start(self):
        for extra, env in ((("--runtime-class", "fake-1x", "--upscaling", "4x"), {}),
                           (("--runtime-class", "fake-4x", "--env", "PARALLEL_RDP_UPSCALING_OVERRIDE=1x"), {}),
                           (("--runtime-class", "fake-4x"), {"PARALLEL_RDP_UPSCALING_OVERRIDE": "1x"})):
            with self.subTest(extra=extra, env=env):
                argv = [sys.executable, str(RUNNER), "--scenarios", str(self.scenarios),
                        "--blobs", str(self.root / "blobs"), "--core", str(self.root / "core.so"),
                        "--retroarch-bin", str(self.root / "retroarch"), "--base-config", str(self.root / "base.cfg"),
                        "--mode", "off", "--out", str(self.root / "conflict"), "--adapter", str(self.adapter), *extra]
                result = subprocess.run(argv, capture_output=True, text=True, env={**os.environ, **env}, timeout=60)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn("scale", result.stderr)
                self.assertFalse((self.root / "conflict" / "results.jsonl").exists())

    def test_options_gate_fails_on_undeclared_and_unapplied_options(self):
        cases = (
            # The frontend ran LOD off although nothing declared it.
            ((), {"effective": {"parallel-n64-parallel-rdp-native-texture-lod": "disabled"}}, "undeclared"),
            # The LOD study arm declares LOD off, but the core ran with it.
            (("--option-profile", "enhanced-4x+native-lod-off"),
             {"effective": {"parallel-n64-parallel-rdp-native-texture-lod": "enabled"}}, "not applied"),
            # A switch in effect that the run does not declare.
            ((), {"extra_log": ["[libretro INFO] Overriding force sync shader = 1."]}, "PARALLEL_RDP_FORCE_SYNC_SHADER"),
            # A development switch is never part of a lane condition.
            ((), {"extra_log": ["[libretro INFO] Device time (development switch): members 0x3."]}, "development switch"),
            # An option changed mid-session that no entry declares live.
            ((), {"extra_log": ["[libretro INFO] Core options [change 1/1]: parallel-n64-cpucore=block_jit(frontend)"]},
             "changed mid-session"),
        )
        for index, (extra, plan, needle) in enumerate(cases):
            with self.subTest(needle=needle):
                result, records = self.run_runner(f"options-{index}", "--select", "boot-power-on", *extra, plan=plan)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                rec = records["boot-power-on"]
                self.assertEqual(self.gates(rec)["options"], "fail")
                self.assertIn(needle, next(g["detail"] for g in rec["gates"] if g["name"] == "options"))
                self.assertEqual(runner.outcome(rec), "fail")

    def test_enhanced_profile_launch_file_is_byte_identical_with_the_old_pins(self):
        # The 4x lanes' launch file before profiles: the adapter's fixed pins
        # (native texture LOD ships enabled, so no lane pins it), and the pak slots
        # the runner has written since Automatic became their default.
        _, records = self.run_runner("enhanced", "--select", "boot-power-on",
                                     "--option-profile", "enhanced-4x+pinned-defaults")
        rec = records["boot-power-on"]
        self.assertEqual(self.gates(rec)["options"], "pass")
        self.assertEqual((self.root / "enhanced" / rec["bundle"] / "core-options.launch.opt").read_text(),
                         'parallel-n64-parallel-rdp-upscaling = "4x"\n'
                         'parallel-n64-parallel-rdp-hirestex = "disabled"\n'
                         'parallel-n64-parallel-rdp-native-tex-rect = "enabled"\n'
                         'parallel-n64-pak1 = "none"\n')
        self.assertEqual(rec["condition"], "off:fake-4x")
        self.assertEqual(rec["options"]["diff"], {
            "parallel-n64-parallel-rdp-upscaling": {"default": "auto", "effective": "4x"},
            "parallel-n64-parallel-rdp-hirestex": {"default": "enabled", "effective": "disabled"}})

    def test_a_core_without_the_options_line_skips_the_gate(self):
        _, records = self.run_runner("old-core", "--select", "boot-power-on", plan={"options_log": False})
        rec = records["boot-power-on"]
        self.assertEqual(rec["exit_class"], "clean", rec["error"])
        self.assertEqual(self.gates(rec)["options"], "skip")

    def test_mode_and_profile_must_agree(self):
        for mode, profile in (("on", "shipped"), ("off", "hires-gating"), ("off", "no-such-profile")):
            with self.subTest(mode=mode, profile=profile):
                argv = [sys.executable, str(RUNNER), "--scenarios", str(self.scenarios),
                        "--blobs", str(self.root / "blobs"), "--core", str(self.root / "core.so"),
                        "--retroarch-bin", str(self.root / "retroarch"), "--base-config", str(self.root / "base.cfg"),
                        "--runtime-class", "fake-4x", "--mode", mode, "--out", str(self.root / "mismatch"),
                        "--adapter", str(self.adapter), "--pack", str(self.root / "pack.phrb"),
                        "--option-profile", profile]
                result = subprocess.run(argv, capture_output=True, text=True, timeout=60)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertNotIn("Traceback", result.stderr)
        # A profile whose scale contradicts the runtime class refuses to start too.
        result, _ = self.run_runner("scale-profile", "--runtime-class", "fake-1x", "--option-profile", "enhanced-4x")
        self.assertEqual(result.returncode, 2)
        self.assertIn("conflicting scales", result.stderr)

    def test_shipped_arm_finds_the_pack_through_the_system_directory(self):
        header = bytearray(64)
        header[:4] = b"\x80\x37\x12\x40"
        header[0x20:0x29] = b"FAKE GAME"
        header[0x3B:0x3F] = b"NFKE"
        rom = bytes(header) + bytes(64)
        (self.root / "blobs/roms" / f"{sha256(rom)}.z64").write_bytes(rom)
        self.write_scenario({"schema": "n64-regression-scenario/1", "id": "shipped-boot",
                             "game": {"rom_sha256": sha256(rom)}, "start": {"kind": "power-on"},
                             "program": ["STEP_FRAME 30"], "checkpoints": [{"after_frames": 30, "capture": True}],
                             "end": {"save_state": True}, "tags": {"tier": ["nightly"]}})
        # The shipped arm sets none of the gating switches, but loads sync like every session.
        unset = {**dict.fromkeys(("PARALLEL_RDP_HIRES_GPU_BUDGET_MB", "PARALLEL_RDP_FORCE_SYNC_SHADER",
                                  "PARALLEL_RDP_HIRES_CACHE_PATH")), "PARALLEL_RDP_HIRES_LOAD": "sync"}
        result, records = self.run_runner("shipped", "--select", "shipped-boot", "--option-profile",
                                          "enhanced-4x+pinned-defaults+hires-shipped", mode="on",
                                          plan={"on_env": unset})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        rec = records["shipped-boot"]
        self.assertEqual(rec["condition"], "on:fake-4x:hires-shipped")
        self.assertIsNone(rec["hires_budget_mb"])
        self.assertEqual(rec["pack_staged"], "system/parallel-n64/hires/FAKE GAME/pack.phrb")
        self.assertEqual(self.gates(rec)["options"], "pass")
        self.assertIn("hires-shipped", rec["bundle"])
        # The link to the pack does not outlive the session.
        self.assertFalse((self.root / "shipped" / rec["bundle"] / rec["pack_staged"]).exists())
        # A shipped-arm core that still read the override path fails the gate.
        result, records = self.run_runner("shipped-wrong", "--select", "shipped-boot", "--option-profile",
                                          "enhanced-4x+pinned-defaults+hires-shipped", mode="on",
                                          plan={"on_env": unset, "pack_lookup": "override (PARALLEL_RDP_HIRES_CACHE_PATH)"})
        self.assertEqual(result.returncode, 1)
        self.assertEqual(self.gates(records["shipped-boot"])["options"], "fail")

    def test_one_x_pack_on_is_its_own_condition(self):
        result, records = self.run_runner("pack-1x", "--select", "boot-power-on", "--runtime-class", "fake-1x",
                                          "--option-profile", "shipped+hires-gating", "--record-expectations",
                                          mode="on")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        rec = records["boot-power-on"]
        self.assertEqual(rec["condition"], "on:fake-1x")
        self.assertEqual((self.root / "pack-1x" / rec["bundle"] / "core-options.launch.opt").read_text(),
                         'parallel-n64-parallel-rdp-upscaling = "1x"\n'
                         'parallel-n64-parallel-rdp-hirestex = "enabled"\n'
                         'parallel-n64-pak1 = "none"\n')
        self.assertEqual(self.gates(rec)["options"], "pass")

    def test_capture_failure_records_failure_and_continues(self):
        path = self.scenarios / "boot-power-on.json"
        scenario = json.loads(path.read_text())
        scenario["checkpoints"][0]["capture"] = True
        self.write_scenario(scenario)
        for fault, exit_class in (("empty-capture", "capture-failed"),
                                  ("missing-capture", "capture-failed"),
                                  ("corrupt-state", "artifact-failed")):
            result, records = self.run_runner("capture-failure-" + fault, plan={"fail": fault})
            self.assertEqual(result.returncode, 1)
            self.assertEqual(len(records), 2)
            self.assertTrue(all(r["exit_class"] == exit_class for r in records.values()), records)

    def test_off_mode_mismatches_fail(self):
        expectations = self.record_golden()
        result, records = self.run_runner("ram", "--expectations", str(expectations),
                                          "--select", "field-state", plan={"ram": "deadbeefdeadbeef"})
        self.assertEqual(result.returncode, 1)
        self.assertEqual(self.gates(records["field-state"])["ram@42:cue"], "fail")

        result, records = self.run_runner("capture", "--expectations", str(expectations),
                                          plan={"capture": "changed"})
        self.assertEqual(result.returncode, 1)
        gates = self.gates(records["field-state"])
        self.assertEqual((gates["capture@42"], gates["capture@150"], gates["end_state"]), ("fail", "fail", "pass"))
        self.assertIn("capture@42", (self.root / "capture/report.md").read_text())

    def test_on_mode_capture_change_requires_declared_renderer_change(self):
        expectations = self.record_golden(mode="on")
        golden = json.loads((expectations / "field-state.expect.json").read_text())
        self.assertNotIn("capture_sha256", golden["conditions"]["on:fake-4x"]["checkpoints"]["42"])

        result, records = self.run_runner("on-default", "--expectations", str(expectations),
                                          plan={"capture": "changed"}, mode="on")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(self.gates(records["field-state"])["capture@42"], "fail")
        result, records = self.run_runner("on", "--expectations", str(expectations), "--renderer-change",
                                          plan={"capture": "changed"}, mode="on")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        record = records["field-state"]
        gates = self.gates(record)
        self.assertEqual(gates["capture@42"], "review")
        self.assertEqual((gates["hires.provider"], gates["hires.entries"], gates["hires.served"]),
                         ("pass", "pass", "pass"))
        self.assertEqual(gates["end_state"], "pass")
        self.assertEqual(record["hires"]["draw_hits"], 3)
        self.assertEqual(gates["hires.residency"], "pass")
        self.assertEqual(record["hires"]["residency"]["load_ms_max_frame"], 0.75)
        self.assertEqual(record["hires"]["residency"]["wait_ms_total"], 42.233)
        report = (self.root / "on/report.md").read_text()
        review = report.split("## Review queue")[1]
        self.assertIn(record["checkpoints"][0]["capture_path"], review)
        resumed, resumed_records = self.run_runner("on", "--expectations", str(expectations), "--resume",
                                                   plan={"capture": "changed"}, mode="on")
        self.assertEqual(resumed.returncode, 1)
        self.assertEqual(self.gates(resumed_records["field-state"])["capture@42"], "fail")

    def test_residency_gate_rejects_over_budget(self):
        for name, fields in (("overflow", "budget=100 resident_bytes=101"),):
            result, records = self.run_runner(name, mode="on", plan={"residency": fields})
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(self.gates(records["field-state"])["hires.residency"], "fail")

    def test_explicit_hires_budget_labels_runs_and_resume(self):
        for budget in (8192, 64, 256):
            with self.subTest(budget=budget):
                flags = [] if budget == 8192 else ["--hires-budget-mb", str(budget)]
                result, records = self.run_runner(
                    "budgets", "--select", "boot-power-on", "--resume", "--record-expectations",
                    *flags, mode="on", plan={"budget_mb": budget})
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                record = records["boot-power-on"]
                self.assertEqual(record["hires_budget_mb"], budget)
                condition = "on:fake-4x" + (f":hires-budget-{budget}mb" if budget != 8192 else "")
                self.assertEqual(record["condition"], condition)
                golden = json.loads((self.root / "budgets/expectations/boot-power-on.expect.json").read_text())
                self.assertEqual(golden["conditions"][condition]["hires_budget_mb"], budget)
        records = [json.loads(line) for line in (self.root / "budgets/results.jsonl").read_text().splitlines()]
        self.assertEqual(len(records), 3)
        self.assertEqual(len({record["bundle"] for record in records}), 3)
        for record in records:
            self.assertTrue((self.root / "budgets" / record["bundle"] / "logs/retroarch.log").is_file())

    def pack_map(self, name, mapping):
        path = self.root / name
        path.write_text(json.dumps({sha: str(self.root / pack) for sha, pack in mapping.items()}))
        return ["--pack-map", str(path)]

    def test_pack_map_runs_each_game_with_its_own_pack(self):
        other_rom = b"other fake rom"
        (self.root / "blobs/roms" / f"{sha256(other_rom)}.z64").write_bytes(other_rom)
        self.write_scenario({"schema": "n64-regression-scenario/1", "id": "other-game",
                             "game": {"rom_sha256": sha256(other_rom)}, "start": {"kind": "power-on"},
                             "program": ["STEP_FRAME 30"], "checkpoints": [{"after_frames": 30}],
                             "end": {"save_state": True}, "tags": {"tier": ["nightly"]}})
        result, records = self.run_runner("mapped", mode="on",
                                          packs=self.pack_map("packs.json", {sha256(b"fake rom"): "pack.phrb"}))
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertEqual(set(records), {"field-state", "boot-power-on"})
        self.assertIn(f"no pack mapped for ROM {sha256(other_rom)[:12]}: 1 scenario(s) not run", result.stdout)
        self.assertEqual({r["pack_sha256"] for r in records.values()}, {sha256(b"pack.phrb")})

    def test_malformed_pack_map_is_a_configuration_error(self):
        for value in ([], {"abc": None}, {"abc": 3}):
            path = self.root / "bad-packs.json"
            path.write_text(json.dumps(value))
            argv = [sys.executable, str(RUNNER), "--scenarios", str(self.scenarios), "--blobs", str(self.root / "blobs"),
                    "--core", str(self.root / "core.so"), "--retroarch-bin", str(self.root / "retroarch"),
                    "--base-config", str(self.root / "base.cfg"), "--runtime-class", "fake-4x", "--mode", "on",
                    "--out", str(self.root / "bad"), "--adapter", str(self.adapter), "--pack-map", str(path),
                    "--option-profile", "hires-gating"]
            result = subprocess.run(argv, capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertNotIn("Traceback", result.stderr)

    def test_off_only_scenarios_are_not_run_in_on_mode(self):
        path = self.scenarios / "boot-power-on.json"
        scenario = json.loads(path.read_text())
        path.write_text(json.dumps({**scenario, "modes": ["off"]}))
        result, records = self.run_runner("off-only", mode="on")
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertEqual(set(records), {"field-state"})
        self.assertIn("declare no on-mode coverage and are not run: boot-power-on", result.stdout)
        _, records = self.run_runner("off-only-off")
        self.assertEqual(set(records), {"field-state", "boot-power-on"})
        path.write_text(json.dumps({**scenario, "modes": ["off", "off"]}))
        result = subprocess.run([sys.executable, str(RUNNER), "--scenarios", str(self.scenarios),
                                 "--core", str(self.root / "core.so"), "--retroarch-bin", str(self.root / "retroarch"),
                                 "--base-config", str(self.root / "base.cfg"), "--runtime-class", "fake-4x",
                                 "--out", str(self.root / "bad-modes"), "--adapter", str(self.adapter)],
                                capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 2)
        self.assertIn("modes must be", result.stderr)

    def test_on_mode_golden_from_another_pack_is_review(self):
        expectations = self.record_golden(mode="on")
        (self.root / "pack2.phrb").write_bytes(b"pack2")
        result, records = self.run_runner("swapped", "--expectations", str(expectations), "--select", "field-state",
                                          mode="on", packs=self.pack_map("swap.json", {sha256(b"fake rom"): "pack2.phrb"}))
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertEqual(self.gates(records["field-state"])["pack"], "review")

    def test_on_mode_end_state_change_fails(self):
        expectations = self.record_golden(mode="on")
        result, records = self.run_runner("on-state", "--expectations", str(expectations), "--select", "field-state",
                                          plan={"state": "drifted"}, mode="on")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertEqual(self.gates(records["field-state"])["end_state"], "fail")

    def test_state_gate_from_another_core_is_reported_as_other_core(self):
        expectations = self.record_golden()
        path = expectations / "field-state.expect.json"
        golden = json.loads(path.read_text())
        # A drifted end state on the recording core is a plain failure.
        result, records = self.run_runner("same-core", "--expectations", str(expectations), "--select", "field-state",
                                          plan={"state": "drifted"})
        self.assertEqual((result.returncode, runner.outcome(records["field-state"])), (1, "fail"))
        self.assertNotIn("core_mismatch", next(g for g in records["field-state"]["gates"] if g["name"] == "end_state"))
        # The same drift against an expectation recorded on another core names both cores.
        other = "9" * 64
        for entry in golden["conditions"].values():
            entry["core_sha256"] = other
        path.write_text(json.dumps(golden))
        result, records = self.run_runner("other-core", "--expectations", str(expectations), "--select", "field-state",
                                          plan={"state": "drifted"})
        record = records["field-state"]
        gate = next(g for g in record["gates"] if g["name"] == "end_state")
        self.assertEqual((result.returncode, gate["status"], runner.outcome(record)), (1, "fail", "other-core"))
        self.assertEqual(gate["core_mismatch"], {"expectation_core_sha256": other, "core_sha256": record["core_sha256"]})
        self.assertIn(f"expectation recorded on core {other}, run on core {record['core_sha256']}: re-record or justify", gate["detail"])
        report = (self.root / "other-core" / "report.md").read_text()
        self.assertIn("other-core 1", report)
        failures = report.split("## Failures")[1].split("## Expectations recorded on another core")
        self.assertIn("None.", failures[0])
        self.assertIn("re-record or justify", failures[1])
        # A matching end state on another core still passes.
        result, records = self.run_runner("other-core-same-bytes", "--expectations", str(expectations), "--select", "field-state")
        self.assertEqual((result.returncode, runner.outcome(records["field-state"])), (0, "pass"))

    def test_end_savefile_mismatch_fails_both_modes(self):
        for mode in ("off", "on"):
            expectations = self.record_golden(mode)
            result, records = self.run_runner("save-" + mode, "--expectations", str(expectations),
                                              mode=mode, plan={"savefile": "1234"})
            self.assertEqual(result.returncode, 1)
            self.assertEqual(self.gates(records["field-state"])["end_savefile"], "fail")
            self.assertEqual(records["field-state"]["end_savefile_sha256"], sha256(bytes.fromhex("1234")))

    def test_step_timeout_is_classified(self):
        result, records = self.run_runner("step", "--select", "field-state", plan={"fail": "step"})
        self.assertEqual(result.returncode, 1)
        self.assertEqual(records["field-state"]["exit_class"], "step-timeout")
        self.assertEqual(self.gates(records["field-state"])["capture@42"], "skip")

    def test_surviving_frontend_is_reaped(self):
        result, records = self.run_runner("orphan", "--select", "tier=smoke", plan={"fail": "orphan"})
        self.assertEqual(result.returncode, 1)
        self.assertEqual(list(records), ["boot-power-on"])
        record = records["boot-power-on"]
        self.assertEqual(record["exit_class"], "orphan-reaped")
        self.assertIn("orphan-reaped", record["log_flags"])
        marker = str(self.root / "orphan/bundles/boot-power-on__off__fake-4x/fake-frontend")
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            listing = subprocess.run(["ps", "-axww", "-o", "args="], capture_output=True, text=True).stdout
            if marker not in listing:
                break
            time.sleep(0.1)
        self.assertNotIn(marker, listing)

    def wrapper_adapter(self):
        """A wrapper adapter, as a lane's filter adapter is: it runs the real one as a child, so the watchdog's
        command line names the wrapped adapter, never the wrapper."""
        wrapper = self.root / "wrapper_adapter.sh"
        wrapper.write_text(f'#!/bin/sh\n"{sys.executable}" "{self.adapter}" "$@"\n')
        wrapper.chmod(0o755)
        return wrapper

    def watchdog_processes(self, out):
        listing = subprocess.run(["ps", "-axww", "-o", "args="], capture_output=True, text=True).stdout
        bundle = str(self.root / out / "bundles/boot-power-on__off__fake-4x")
        return [line for line in listing.splitlines()
                if line.endswith(bundle + "/watchdog-child") or line.endswith(f"watchdog --bundle-dir {bundle}")]

    def wait_watchdog_gone(self, out):
        deadline = time.monotonic() + 5
        while self.watchdog_processes(out) and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertEqual(self.watchdog_processes(out), [], "the watchdog was not terminated")

    def test_marked_watchdog_behind_a_wrapper_adapter_is_no_orphan_at_the_default_grace(self):
        result, records = self.run_runner("wrapped", "--select", "tier=smoke", plan={"watchdog": "marked"},
                                          adapter=self.wrapper_adapter(), grace=None)
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        record = records["boot-power-on"]
        self.assertEqual((record["exit_class"], record["orphans"]), ("clean", []))
        self.assertNotIn("orphan-reaped", record["log_flags"])
        self.wait_watchdog_gone("wrapped")

    def test_unmarked_watchdog_behind_a_wrapper_adapter_counts_as_an_orphan(self):
        # Without the marker its command line is all the runner has, and it names the bundle: it is a survivor.
        result, records = self.run_runner("unmarked", "--select", "tier=smoke", plan={"watchdog": "unmarked"},
                                          adapter=self.wrapper_adapter())
        self.assertEqual(result.returncode, 1)
        self.assertEqual(records["boot-power-on"]["exit_class"], "orphan-reaped")
        self.wait_watchdog_gone("unmarked")

    def test_a_real_survivor_behind_a_wrapper_adapter_is_still_reaped_beside_a_marked_watchdog(self):
        result, records = self.run_runner("wrapped-orphan", "--select", "tier=smoke",
                                          plan={"watchdog": "marked", "fail": "orphan"}, adapter=self.wrapper_adapter())
        self.assertEqual(result.returncode, 1)
        record = records["boot-power-on"]
        self.assertEqual(record["exit_class"], "orphan-reaped")
        self.assertEqual(len(record["orphans"]), 1, record["orphans"])
        self.assertTrue(record["orphans"][0].endswith("/fake-frontend"), record["orphans"])
        self.wait_watchdog_gone("wrapped-orphan")

    def test_served_gate_accepts_any_hit_path(self):
        cases = {
            "load-only": ("lookups=5 hits=4 misses=1", 0, "pass"),
            "draw-only": ("lookups=3 hits=0 misses=3", 2, "pass"),
            "unserved": ("lookups=3 hits=0 misses=3", 0, "fail"),
            "idle": ("lookups=0 hits=0 misses=0", 0, "skip"),
        }
        for name, (lookups, draw_hits, want) in cases.items():
            with self.subTest(name):
                _, records = self.run_runner(name, "--select", "boot-power-on", mode="on",
                                             plan={"lookups": lookups, "draw_hits": draw_hits})
                self.assertEqual(self.gates(records["boot-power-on"])["hires.served"], want)

    def test_served_gate_counts_jabo_hits(self):
        _, records = self.run_runner("jabo", "--select", "boot-power-on", mode="on",
                                     plan={"lookups": "lookups=3 hits=0 misses=3", "draw_hits": 0,
                                           "jabo": "entries=9 hits=2 misses=1"})
        record = records["boot-power-on"]
        self.assertEqual(self.gates(record)["hires.served"], "pass")
        self.assertEqual(record["hires"]["jabo"], {"entries": 9, "hits": 2, "misses": 1})

    def test_rule_counters_parse_last_line_and_stay_absent_for_older_cores(self):
        _, records = self.run_runner("rules", "--select", "boot-power-on", mode="on", plan={"rules": [
            " (periodic, frame=60): alpha_kill_draws=1 stale_binding_drops=0",
            ": alpha_kill_draws=7 stale_binding_drops=0 compat_lookups_rekey=2"]})
        self.assertEqual(records["boot-power-on"]["hires"]["rules"],
                         {"alpha_kill_draws": 7, "stale_binding_drops": 0, "compat_lookups_rekey": 2})
        _, records = self.run_runner("no-rules", "--select", "boot-power-on", mode="on")
        self.assertIsNone(records["boot-power-on"]["hires"]["rules"])

    def test_failed_stop_fails_the_exit_gate(self):
        result, records = self.run_runner("stop", "--select", "boot-power-on", plan={"fail": "stop"})
        self.assertEqual(result.returncode, 1)
        record = records["boot-power-on"]
        self.assertEqual(record["exit_class"], "nonzero")
        self.assertIn("stop-failed", record["log_flags"])
        self.assertEqual(self.gates(record)["exit"], "fail")

    def test_bundles_are_kept_per_runtime_class(self):
        self.run_runner("classes", "--select", "boot-power-on")
        self.run_runner("classes", "--select", "boot-power-on", "--runtime-class", "other-4x", "--resume")
        records = [json.loads(line) for line in (self.root / "classes/results.jsonl").read_text().splitlines()]
        self.assertEqual(len({record["bundle"] for record in records}), 2)
        for record in records:
            self.assertTrue((self.root / "classes" / record["bundle"] / "logs").is_dir(), record["bundle"])

    def compress_blobs(self, kind, content=None):
        """Replace each raw blob of `kind` with `<name>.gz` holding its bytes (or `content`)."""
        for path in list((self.root / "blobs" / kind).iterdir()):
            data = path.read_bytes() if content is None else content
            path.with_name(f"{path.name}.gz").write_bytes(gzip.compress(data))
            path.unlink()

    def test_compressed_blobs_stage_their_raw_bytes(self):
        _, raw = self.run_runner("raw", "--select", "field-state")
        self.compress_blobs("states")
        self.compress_blobs("savefiles")
        result, packed = self.run_runner("packed", "--select", "field-state")
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        record = packed["field-state"]
        self.assertEqual(record["exit_class"], "clean", record["error"])
        self.assertEqual(record["end_state_sha256"], raw["field-state"]["end_state_sha256"])
        bundle = self.root / "packed/bundles/field-state__off__fake-4x"
        self.assertEqual(next((bundle / "states/ParaLLEish").glob("*.state1")).read_bytes(), self.state)
        self.assertEqual(next((bundle / "savefiles/ParaLLEish").glob("*.srm")).read_bytes(), self.srm)

    def test_compressed_blob_must_decompress_to_its_name(self):
        self.compress_blobs("states", content=self.state + b"tampered")
        result, records = self.run_runner("tampered", "--select", "field-state")
        self.assertEqual(result.returncode, 1, result.stdout)
        record = records["field-state"]
        self.assertEqual(record["exit_class"], "not-run")
        self.assertIn(".state.gz does not match its name", record["error"])

    def test_load_failure_is_classified(self):
        result, records = self.run_runner("load", plan={"fail": "load"})
        self.assertEqual(result.returncode, 1)
        record = records["field-state"]
        self.assertEqual(record["exit_class"], "load-failed")
        self.assertEqual(self.gates(record)["load"], "fail")
        self.assertIn("state-load-failed", record["log_flags"])
        self.assertEqual(records["boot-power-on"]["exit_class"], "clean")

    def test_refusal_logged_after_the_load_was_reported_fails_the_run(self):
        result, records = self.run_runner("refused", "--select", "field-state", "--record-expectations",
                                          plan={"load": "refused-late"})
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        record = records["field-state"]
        self.assertEqual((record["exit_class"], record["load"]), ("load-failed", "failed"))
        self.assertEqual(self.gates(record)["load"], "fail")
        self.assertEqual(list(self.root.glob("refused/expectations/*")), [])

    def test_a_load_that_worked_on_the_retry_is_clean(self):
        result, records = self.run_runner("retried", "--select", "field-state", plan={"load": "retried"})
        record = records["field-state"]
        self.assertEqual((record["exit_class"], record["load"]), ("clean", "ok"))
        self.assertIn("state-load-failed", record["log_flags"])

    def test_renderer_failure_rejects_the_session_and_records_no_expectation(self):
        plan = {"log": [FAILURE_LINES["compute-pipeline"], FAILURE_LINES["dropped-work"]] * 2}
        result, records = self.run_runner("renderfail", "--select", "field-state", "--record-expectations",
                                          plan=plan)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        record = records["field-state"]
        self.assertEqual(record["frames_run"], 150)  # every step ran; only the log shows the failure
        self.assertEqual(record["exit_class"], "renderer-failure")
        self.assertIn("renderer-failure", record["log_flags"])
        self.assertEqual(self.gates(record)["exit"], "fail")
        self.assertEqual([(h["pattern"], h["count"]) for h in record["renderer_failures"]],
                         [("compute-pipeline", 2), ("dropped-work", 2)])
        self.assertIn("compute-pipeline at log line", record["error"])
        self.assertIn("Failed to create compute pipeline!", record["error"])
        self.assertFalse((self.root / "renderfail/expectations").exists())

    def test_lookalike_log_lines_leave_the_session_clean(self):
        result, records = self.run_runner("lookalike", "--select", "field-state", "--record-expectations",
                                          plan={"log": list(LOOKALIKE_LINES)})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        record = records["field-state"]
        self.assertEqual((record["exit_class"], record["renderer_failures"]), ("clean", []))
        self.assertNotIn("renderer-failure", record["log_flags"])
        self.assertTrue((self.root / "lookalike/expectations/field-state.expect.json").is_file())

    def test_renderer_failure_outranks_shutdown_failures_but_not_earlier_ones(self):
        # A step timeout ended the run early: that stays the class, flagged.
        result, records = self.run_runner("step-renderfail", "--select", "field-state",
                                          plan={"fail": "step", "log": [FAILURE_LINES["device-lost"]]})
        self.assertEqual(result.returncode, 1)
        record = records["field-state"]
        self.assertEqual(record["exit_class"], "step-timeout")
        self.assertIn("renderer-failure", record["log_flags"])
        self.assertEqual([h["pattern"] for h in record["renderer_failures"]], ["device-lost"])
        # Every step ran and only the shutdown left an orphan: the renderer failure is the class.
        result, records = self.run_runner("orphan-renderfail", "--select", "boot-power-on",
                                          plan={"fail": "orphan", "log": [FAILURE_LINES["fence-wait"]]})
        self.assertEqual(result.returncode, 1)
        record = records["boot-power-on"]
        self.assertEqual(record["exit_class"], "renderer-failure")
        self.assertTrue({"orphan-reaped", "renderer-failure"} <= set(record["log_flags"]), record["log_flags"])


class RendererFailureContract(unittest.TestCase):
    """The renderer-failure patterns against the renderer source and sample session logs."""

    LITERAL_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')
    CONVERSION_RE = re.compile(r"%[-+ #0]*\d*(?:\.\d+)?(?:ll|l|z)?([dusxf])")
    NUMBERS = {"d": "4", "u": "0", "x": "f79ba452e574021c", "f": "7642.583"}
    # Values for each cited message's %s conversions, in order.
    STRINGS = {"compile-failed": ("compute", "sync", "no"), "vulkan-assert": ("vulkan/command_buffer.cpp",)}

    def printed(self, name, fmt):
        strings = iter(self.STRINGS.get(name, ()))
        return self.CONVERSION_RE.sub(lambda m: next(strings) if m[1] == "s" else self.NUMBERS[m[1]],
                                      fmt).replace("\\n", "")

    def test_every_cited_source_line_prints_what_its_pattern_matches(self):
        root = REPO / runner.RENDERER_SOURCE_ROOT
        for failure in runner.RENDERER_FAILURES:
            self.assertTrue(failure.sources, failure.name)
            for source in failure.sources:
                with self.subTest(pattern=failure.name, source=source):
                    path, line_no = source.rsplit(":", 1)
                    lines = (root / path).read_text(errors="replace").splitlines()
                    self.assertLessEqual(int(line_no), len(lines), f"{source} is past the end of the file")
                    line = lines[int(line_no) - 1]
                    literal = self.LITERAL_RE.search(line)
                    # A message is checked as printed; a cited declaration (the
                    # VkResult name) is matched in the source text itself.
                    text = self.printed(failure.name, literal[1]) if literal else line
                    self.assertRegex(text, failure.regex,
                                     f"{source} no longer prints what {failure.name} matches; it reads: {line.strip()}")

    def test_each_failure_line_is_rejected_with_its_pattern(self):
        self.assertEqual(set(FAILURE_LINES), {f.name for f in runner.RENDERER_FAILURES})
        clean = "\n".join(LOOKALIKE_LINES)
        for name, line in FAILURE_LINES.items():
            with self.subTest(pattern=name):
                hits = runner.renderer_failures(f"{clean}\n{line}\n{clean}\n")
                self.assertEqual([(h["pattern"], h["line_no"], h["line"]) for h in hits],
                                 [(name, len(LOOKALIKE_LINES) + 1, line)])
                reason = runner.describe_renderer_failures(hits)
                self.assertIn(f"{name} at log line {len(LOOKALIKE_LINES) + 1}", reason)
                self.assertIn(line, reason)

    def test_clean_log_with_lookalikes_is_accepted(self):
        self.assertEqual(runner.renderer_failures("\n".join(LOOKALIKE_LINES)), [])


class LivenessContract(unittest.TestCase):
    def check_gate(self, actual, reference, status, *, black=None, flags=None, on=False):
        record = {"checkpoints": [
            {"after_frames": (index + 1) * 10, "capture_sha256": digest,
             "uniform_black": (black or {}).get(index, False)}
            for index, digest in enumerate(actual)]}
        key = "reference_capture_sha256" if on else "capture_sha256"
        expected = {"checkpoints": {
            str((index + 1) * 10): {key: digest, **({"uniform_black": flags[index]} if flags and index in flags else {})}
            for index, digest in enumerate(reference)}}
        result = runner.liveness(record, expected)
        self.assertEqual(result["status"], status, result)
        return result

    def test_static_tail_fails_in_both_modes(self):
        for on in (False, True):
            result = self.check_gate(["x", "y", "y"], ["a", "b", "c"], "fail", on=on)
            self.assertIn("static tail from 20", result["detail"])

    def test_changed_but_live_and_legitimate_static_tail_pass(self):
        self.check_gate(["x", "y", "z"], ["a", "b", "c"], "pass")
        self.check_gate(["x", "y", "y"], ["a", "b", "b"], "pass")
        self.check_gate(["x", "x"], ["a", "a"], "pass")

    def test_newly_black_fails_but_known_black_passes(self):
        self.check_gate(["x"], ["a"], "fail", black={0: True}, flags={0: False})
        self.check_gate(["x"], ["a"], "pass", black={0: True}, flags={0: True})
        self.check_gate(["x"], ["a"], "skip", black={0: True})

    def test_missing_reference_or_captures_skip(self):
        self.check_gate([], [], "skip")
        self.check_gate(["x", "y"], [], "skip")
        self.check_gate([None, None], ["a", "b"], "skip")
        self.check_gate(["x"], ["a"], "skip")

    def test_blackness_is_recorded_in_both_modes(self):
        record = {"checkpoints": [{"after_frames": 1, "ram": {}, "capture_sha256": "black", "uniform_black": True}],
                  **dict.fromkeys(["ended", "core_sha256", "frontend_sha256", "rom_sha256", "pack_sha256", "hires_budget_mb"])}
        for mode in ("off", "on"):
            entry = runner.expectation_entry(type("Scenario", (), {"save_end": False})(), record, mode)
            self.assertIs(entry["checkpoints"]["1"]["uniform_black"], True)


if __name__ == "__main__":
    unittest.main()
