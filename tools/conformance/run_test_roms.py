#!/usr/bin/env python3
"""Run public N64 conformance test ROMs and gate on the verdicts they leave in machine state.

Each selected ROM runs in a fresh paused frontend session through the regression
runner's adapter path: power on, step a fixed frame budget, capture, save the end
state and stop. The suite's decoder (tools/conformance/decoders.py) reads the
verdict from the saved state, so no screenshot comparison enters a gate.

Every session runs one condition, a CPU engine and an RSP (`--cpucore`,
`--rsp`) on the default timing or, with `--accurate-timing`, with the core's
accurate-timing option on (tools/conformance/conditions.py). Every record
states all three, and the core's log must confirm the timing it ran on.
Outcomes per test and condition:

  pass             the decoder found the suite's pass evidence
  fail             failing evidence, an unfinished test, a session error, a
                   wrong engine, RSP or timing, or (sub-test ROMs) any gating
                   difference from the expectation
  known-fail       a decoded failure the manifest lists for this condition, or
                   (sub-test ROMs) exactly the expected sub-test failures
  fixed            a listed known failure that now passes (stale: update the manifest)
  improved         (sub-test ROMs) an expected sub-test failure now passes
                   (stale: update the expectation)
  message-changed  (sub-test ROMs) expected failures fail with other messages (stale)
  reported         a failure in a test or suite marked "gating": false, which measures
                   behaviour the core does not claim to model (never gating)
  captured         the ROM shows its result only on screen: the capture is kept
                   for a person to judge (never gating)
  missing          the ROM is not staged (skip, never a pass)

ROMs whose decoder lists sub-tests (decoders.SUBTEST_DECODERS) are compared
per sub-test with tools/conformance/expectations/<test>.json; see
expectations.py.

Exit status: 0 when clean, 1 when a gating test failed or a suite is only
partially staged, 4 when nothing failed but a gating expectation is stale
(fixed, improved, message-changed), 2 for invalid arguments, an RSP the core
cannot run or a busy host, 77 when no selected ROM is staged.
"""

from __future__ import annotations

import argparse
import fnmatch
import json
import re
import shutil
import sys
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS_DIR))
sys.path.insert(0, str(TOOLS_DIR / "regression"))
import run_scenarios as rs  # noqa: E402
from conformance import conditions, expectations  # noqa: E402
from conformance.decoders import SUBTEST_DECODERS, DecodeError, decode  # noqa: E402
from savestate_bridge import unwrap  # noqa: E402

MANIFEST_SCHEMA = "n64-conformance-roms/2"
DEFAULT_MANIFEST = Path(__file__).resolve().with_name("test_roms.json")
# The name each engine logs in "Starting R4300 emulator: <name>".
ENGINES = {
    "dynamic_recompiler": "Dynamic Recompiler",
    "cached_interpreter": "Cached Interpreter",
    "pure_interpreter": "Pure Interpreter",
    "block_jit": "Block JIT",
}
assert tuple(ENGINES) == conditions.ENGINES
# The plugin prefix of each RSP's exported entry points (mupen64plus-core
# src/plugin/plugin.c DEFINE_RSP). A core built without HAVE_PARALLEL_RSP has
# no paraLLEl entry points and silently runs CXD4 when asked for paraLLEl.
RSP_SYMBOLS = {"cxd4": b"cxd4DoRspCycles", "parallel": b"parallelRSPDoRspCycles"}
assert tuple(RSP_SYMBOLS) == conditions.RSPS
# The name each RSP logs in "Starting RSP: <name>" (plugin.c plugin_connect_all).
# Cores older than that line log nothing; the launch option is then the only check.
RSP_NAMES = {"cxd4": "CXD4", "parallel": "paraLLEl-RSP"}
assert tuple(RSP_NAMES) == conditions.RSPS
# libretro.c library_version: "<version> <short commit>" when built in a git checkout.
CORE_VERSION_RE = re.compile(rb"\x00(\d+\.\d+[0-9A-Za-z.\-]*) ([0-9a-f]{7,40})\x00")
# The core option of the accurate-timing condition and the line its core logs
# when it applied it (libretro.c apply_machine_time_switches).
ACCURATE_TIMING_OPTION = rs.ACCURATE_TIMING_KEY
ACCURATE_TIMING_PROFILE = rs.ACCURATE_TIMING_PROFILE
ACCURATE_TIMING_LINE = rs.ACCURATE_TIMING_LINE
GATING_FAILURES = {"fail"}
STALE = {"fixed", "improved", "message-changed"}


def load_manifest(path: Path) -> dict[str, Any]:
    manifest = json.loads(path.read_text())
    if manifest.get("schema") != MANIFEST_SCHEMA:
        raise ValueError(f"{path}: schema must be {MANIFEST_SCHEMA!r}")
    return manifest


def gating(test: dict[str, Any], suite: dict[str, Any]) -> bool:
    """Whether a test's failure fails the run: its own "gating" flag, else its suite's.

    A report-only suite can gate the tests it already passes exactly, so they
    stay a regression baseline while the rest only report.
    """
    return test.get("gating", suite.get("gating", True))


def known_failure(manifest: dict[str, Any], test_id: str, cond: str) -> dict[str, Any] | None:
    """The whole-ROM known failure listed for this test and condition (`<engine>/<rsp>` patterns)."""
    for entry in manifest.get("known_failures", []):
        if entry["test"] == test_id and any(conditions.matches(p, cond) for p in entry["conditions"]):
            return entry
    return None


def core_identity(core: Path) -> dict[str, Any]:
    """What the core binary itself says: the RSPs it contains and the commit it was built from."""
    data = core.read_bytes()
    found = CORE_VERSION_RE.findall(data)
    version = found[0] if len(found) == 1 else None
    return {"core_rsps": [rsp for rsp, symbol in RSP_SYMBOLS.items() if symbol in data],
            "core_version": b" ".join(version).decode() if version else None,
            "core_build_commit": version[1].decode() if version else None}


def config_value(path: Path, key: str) -> str | None:
    """The last `key = "value"` in a RetroArch config or core options file."""
    value = None
    for line in path.read_text(errors="replace").splitlines():
        name, sep, rest = line.partition("=")
        if sep and name.strip() == key:
            value = rest.strip().strip('"')
    return value


def options_conflict(extra_append_config: Path | None, rsp: str, accurate_timing: bool) -> str | None:
    """Why a session would not run `rsp` on the requested timing, if the caller's config redirects the core options.

    The adapter writes the requested RSP and timing into its own core options
    file; an extra append config that sets core_options_path replaces that
    file, so the replacement must select the same RSP and the same
    accurate-timing setting (absent is the option's default, disabled).
    """
    if extra_append_config is None:
        return None
    options = config_value(extra_append_config, "core_options_path")
    if options is None:
        return None
    path = Path(options).expanduser()
    if not path.is_file():
        return f"{extra_append_config} points core_options_path at {path}, which does not exist"
    where = f"{path} (core_options_path of {extra_append_config})"
    selected_rsp = config_value(path, "parallel-n64-rspplugin")
    if selected_rsp != rsp:
        return f"{where} selects RSP {selected_rsp!r}, not {rsp!r}"
    if (config_value(path, ACCURATE_TIMING_OPTION) == "enabled") != accurate_timing:
        return f"{where} sets {ACCURATE_TIMING_OPTION} to {config_value(path, ACCURATE_TIMING_OPTION)!r}, " \
               f"but the run is {'with' if accurate_timing else 'without'} --accurate-timing"
    return None


def selected(test: dict[str, Any], selectors: list[str]) -> bool:
    """Every selector must match: `suite=a,b` or an id glob."""
    for selector in selectors:
        if selector.startswith("suite="):
            if test["suite"] not in selector.partition("=")[2].split(","):
                return False
        elif not fnmatch.fnmatchcase(test["id"], selector):
            return False
    return True


def classify(verdict_status: str, known: dict[str, Any] | None, observed: dict[str, Any]) -> str:
    """Apply the manifest's whole-ROM known failures to a decoded verdict."""
    if known is None:
        return "pass" if verdict_status == "pass" else "fail"
    if verdict_status not in ("pass", "fail"):
        return "fail"
    counts = known.get("counts")
    if counts is not None and counts != {"pass": observed.get("pass_cells"), "fail": observed.get("fail_cells")}:
        return "fail"
    cells = known.get("cells")
    if verdict_status == "fail" and cells is not None:
        drawn = observed.get("cells", [])
        # A ROM that stops after its known FAIL cell leaves later cells undrawn.
        if len(drawn) != observed.get("reference_pass_cells", 0) + observed.get("reference_fail_cells", 0) \
                or cells != [[x, y] for x, y, text in drawn if text == "FAIL"]:
            return "fail"
    if verdict_status == "fail" and any(observed.get(k) != v for k, v in known.get("observed", {}).items()):
        return "fail"
    return "fixed" if verdict_status == "pass" else "known-fail"


def started(log_text: str, marker: str) -> str | None:
    """What the first log line containing `marker` names after it."""
    for line in log_text.splitlines():
        if marker in line:
            return line.split(marker, 1)[1].strip()
    return None


def engine_started(log_text: str) -> str | None:
    return started(log_text, "Starting R4300 emulator: ")


def rsp_started(log_text: str) -> str | None:
    return started(log_text, "Starting RSP: ")


def program(test: dict[str, Any], suite: dict[str, Any]) -> tuple[str, ...]:
    """The frame program: run the suite's frame budget, or pick a demo from the ROM's menu first.

    A test with `menu_index` waits `boot_frames` for the menu, presses
    `down_mask` until the cursor (on entry 1 at boot) reaches the entry,
    presses `select_mask`, then runs `run_frames`. Each press is held and
    released for `press_frames`, so the ROM's edge-triggered input sees it.
    """
    if "menu_index" not in test:
        return (f"STEP_FRAME {int(test.get('frames', suite['frames']))}",)
    menu = suite["menu"]
    hold = f"STEP_FRAME {menu['press_frames']}"

    def press(mask: str) -> tuple[str, ...]:
        return (f"SET_INPUT_PORT 0 {mask}", hold, "CLEAR_INPUT_PORT 0", hold)

    steps: tuple[str, ...] = (f"STEP_FRAME {menu['boot_frames']}",)
    for _ in range(int(test["menu_index"]) - 1):
        steps += press(menu["down_mask"])
    return steps + press(menu["select_mask"]) + (f"STEP_FRAME {menu['run_frames']}",)


def reference_path(roms: Path, test: dict[str, Any]) -> Path | None:
    """The staged reference file a test compares against, if it names one."""
    return roms / test["suite"] / test["reference"]["path"] if "reference" in test else None


def session_env(args: argparse.Namespace) -> dict[str, str]:
    """The adapter writes both overrides into the session's core options."""
    return {"PARALLEL_N64_CPUCORE_OVERRIDE": args.cpucore, "PARALLEL_N64_RSPPLUGIN_OVERRIDE": args.rsp}


def base_record(args: argparse.Namespace, ctx: rs.RunContext) -> dict[str, Any]:
    """The fields every record starts with: its condition and the identities of what ran."""
    return {"cpucore": args.cpucore, "rsp": args.rsp, "accurate_timing": args.accurate_timing,
            "condition": conditions.condition(args.cpucore, args.rsp, args.accurate_timing),
            "runtime_class": args.runtime_class, "option_profile": args.option_profile,
            **ctx.identities, **args.core_identity}


def run_one(test: dict[str, Any], suite: dict[str, Any], rom: Path, ctx: rs.RunContext,
            manifest: dict[str, Any], args: argparse.Namespace) -> dict[str, Any]:
    steps = program(test, suite)
    frames = sum(int(step.split()[1]) for step in steps if step.startswith("STEP_FRAME"))
    capture = (rs.Checkpoint(frames, True, ()),) if not args.no_capture else ()
    if "menu_index" in test and not args.no_capture:
        # The menu as booted, to confirm which entry the cursor moved to.
        capture = (rs.Checkpoint(int(suite["menu"]["boot_frames"]), True, ()),) + capture
    scenario = rs.Scenario(
        path=args.manifest, data={}, rom_sha256=test["sha256"],
        id=f"{test['id']}.{args.cpucore}.{args.rsp}" + (".accurate-timing" if args.accurate_timing else ""),
        start={"kind": "power-on"}, program=steps, checkpoints=capture,
        save_end=True, tags={"suite": test["suite"]}, modes=("off",))
    # Frames are VI-paced: a suite that keeps the CPU busy between VI interrupts
    # steps slowly, so its manifest entry can shorten steps and extend the TTL.
    ctx.args.rom = rom
    ctx.args.step_chunk = int(suite.get("step_chunk", 600))
    ctx.args.ttl = suite.get("ttl_seconds")
    # A suite may need core debug features, e.g. the IS-Viewer for its output.
    ctx.args.env = {**session_env(args), **suite.get("env", {})}
    record = rs.run_scenario(scenario, ctx)
    bundle = ctx.out / record["bundle"]
    log_path = bundle / "logs" / "retroarch.log"
    log_text = log_path.read_text(errors="replace") if log_path.is_file() else ""
    engine = engine_started(log_text) if log_text else None
    rsp_logged = rsp_started(log_text) if log_text else None
    timing_logged = ACCURATE_TIMING_LINE in log_text if log_text else None
    launch_options = bundle / "core-options.launch.opt"
    rsp_option = config_value(launch_options, "parallel-n64-rspplugin") if launch_options.is_file() else None
    timing_option = config_value(launch_options, ACCURATE_TIMING_OPTION) if launch_options.is_file() else None
    result: dict[str, Any] = {
        "test": test["id"], "suite": test["suite"], **base_record(args, ctx), "engine_logged": engine,
        "rsp_option": rsp_option, "rsp_logged": rsp_logged, "accurate_timing_option": timing_option,
        "accurate_timing_logged": timing_logged, "rom_sha256": test["sha256"], "frames": frames,
        "core_sha256": record["core_sha256"], "frontend_sha256": record["frontend_sha256"],
        "exit_class": record["exit_class"], "wall_seconds": record["wall_seconds"],
        "bundle": record["bundle"], "log_flags": record["log_flags"], "verdict": None, "detail": "",
        "observed": {}, "options": record.get("options"),
    }
    options_gate = (record.get("options") or {}).get("gate") or {}
    cond = result["condition"]
    known = known_failure(manifest, test["id"], cond)
    # A logged wrong engine or RSP gates even when the session then crashed or
    # hung, so a known failure cannot hide a run on the wrong one. The RSP is
    # checked twice: the name the core logs, and the option the adapter launched with.
    if engine is not None and engine != ENGINES[args.cpucore]:
        result.update(verdict="wrong-engine", detail=f"engine {engine!r} started, expected {ENGINES[args.cpucore]!r}")
    elif rsp_logged is not None and rsp_logged != RSP_NAMES[args.rsp]:
        result.update(verdict="wrong-rsp", detail=f"RSP {rsp_logged!r} started, expected {RSP_NAMES[args.rsp]!r}")
    elif launch_options.is_file() and rsp_option != args.rsp:
        result.update(verdict="wrong-rsp", detail=f"session launched with RSP option {rsp_option!r}, "
                                                  f"expected {args.rsp!r}")
    # The timing is checked the same two ways; a core that never logs the
    # option's line (one without the option) cannot pass as accurate.
    elif timing_logged is not None and timing_logged != args.accurate_timing:
        result.update(verdict="wrong-timing", detail="the core " + ("did not log" if args.accurate_timing else "logged")
                      + f" {ACCURATE_TIMING_LINE!r}")
    elif launch_options.is_file() and (timing_option == "enabled") != args.accurate_timing:
        result.update(verdict="wrong-timing", detail=f"session launched with {ACCURATE_TIMING_OPTION} "
                                                     f"{timing_option!r}")
    elif options_gate.get("status") == "fail":
        # The session did not run the declared options (the profile plus engine and RSP).
        result.update(verdict="wrong-options", detail=options_gate["detail"])
    elif record["exit_class"] != "clean":
        result.update(verdict="error", detail=f"{record['exit_class']}: {record['error'] or ''}".strip())
    elif engine is None:
        result.update(verdict="wrong-engine", detail=f"no engine logged, expected {ENGINES[args.cpucore]!r}")
    else:
        saved = sorted((bundle / "states").rglob(f"*.state{rs.END_SLOT}"), key=lambda p: p.stat().st_mtime_ns)
        try:
            reference = reference_path(args.roms, test)
            verdict = decode(suite["decoder"], unwrap(saved[-1].read_bytes()), test, log_text,
                             reference.read_bytes() if reference else None)
            result.update(verdict=verdict.status, detail=verdict.detail, observed=verdict.observed)
        except (IndexError, DecodeError, ValueError) as error:
            result.update(verdict="error", detail=f"end state unreadable: {error}")
    # Session errors and wrong engines, RSPs, timing or options never qualify for a waiver.
    if result["verdict"] in ("wrong-engine", "wrong-rsp", "wrong-timing", "wrong-options", "error"):
        result["outcome"] = "fail"
    elif result["verdict"] == "capture-only":
        result["outcome"] = "captured"
    elif suite["decoder"] in SUBTEST_DECODERS:
        comparison = expectations.compare(args.expectation_files.get(test["id"]), result)
        result["outcome"] = comparison["status"]
        result["expectation"] = comparison
    else:
        result["outcome"] = classify(result["verdict"], known, result["observed"])
    # Report-only covers what a ROM found, not a ROM that never got there: a crash,
    # an unfinished test or a run on the wrong core settings measured nothing.
    if result["outcome"] == "fail" and result["verdict"] in ("pass", "fail") and not gating(test, suite):
        result["outcome"] = "reported"
    if known and suite["decoder"] not in SUBTEST_DECODERS:
        result["known_failure"] = known["reason"]
    if result["outcome"] in ("pass", "known-fail", "fixed") and not args.keep_bundles:
        shutil.rmtree(bundle, ignore_errors=True)
        result["bundle"] = None
    return result


def write_report(out: Path, results: list[dict[str, Any]], missing: list[dict[str, Any]],
                 manifest: dict[str, Any]) -> None:
    counts: dict[str, int] = {}
    for r in results:
        counts[r["outcome"]] = counts.get(r["outcome"], 0) + 1
    lines = ["# Conformance test ROM report", ""]
    if results:
        first = results[0]
        lines += [f"Core `{first['core_sha256']}` ({first.get('core_version') or 'no embedded version'}), "
                  f"frontend `{first['frontend_sha256']}`, engine `{first['cpucore']}`, RSP `{first['rsp']}`, "
                  f"timing `{'accurate-timing' if first.get('accurate_timing') else 'default'}`, "
                  f"runtime class `{first['runtime_class']}`.", ""]
    lines += ["Outcomes: " + ", ".join(f"{k} {v}" for k, v in sorted(counts.items()))
              + (f", missing {len(missing)}" if missing else "") + ".", ""]
    for suite_id, suite in manifest["suites"].items():
        rows = [r for r in results if r["suite"] == suite_id]
        absent = [t for t in missing if t["suite"] == suite_id]
        if not rows and not absent:
            continue
        lines += [f"## {suite['title']}", ""]
        if absent:
            lines += [f"{len(absent)} ROM(s) not staged (skipped): "
                      + ", ".join(t["id"] for t in absent[:12]) + (" ..." if len(absent) > 12 else ""), ""]
        if rows:
            lines += ["| Test | Outcome | Verdict | Detail |", "|---|---|---|---|"]
            for r in rows:
                detail = r["detail"].replace("|", "\\|")
                if r.get("known_failure"):
                    detail += f" (known: {r['known_failure']})"
                if r["bundle"]:
                    detail += f" [bundle `{r['bundle']}`]"
                lines.append(f"| {r['test']} | {r['outcome']} | {r['verdict']} | {detail} |")
            lines.append("")
            for r in rows:
                if r.get("expectation"):
                    findings = expectations.describe(r["test"], r["expectation"])
                    lines += [f"### {r['test']} sub-tests: {r['expectation']['status']}", ""]
                    lines += [f"- {line}" for line in findings] or ["- every sub-test as expected"]
                    lines.append("")
    (out / "report.md").write_text("\n".join(lines) + "\n")


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    parser.add_argument("--roms", type=Path, required=True,
                        help="staging directory written by fetch_test_roms.py (<roms>/<suite>/<path>)")
    parser.add_argument("--core", type=Path, required=True)
    parser.add_argument("--retroarch-bin", type=Path, required=True)
    parser.add_argument("--base-config", type=Path, required=True)
    parser.add_argument("--extra-append-config", type=Path)
    parser.add_argument("--runtime-class", required=True, help="caller-declared runtime class label")
    parser.add_argument("--cpucore", choices=sorted(ENGINES), required=True,
                        help="parallel-n64-cpucore for every session; required, so a run never "
                             "follows the core's default engine")
    parser.add_argument("--rsp", choices=sorted(RSP_SYMBOLS), required=True,
                        help="parallel-n64-rspplugin for every session; the core must contain it")
    parser.add_argument("--accurate-timing", action="store_true",
                        help=f"turn on the core option {ACCURATE_TIMING_OPTION} for every session; "
                             "the records name the accurate-timing condition")
    parser.add_argument("--expectations", type=Path, default=expectations.DEFAULT_DIR,
                        help="per-sub-test expectation directory (default tools/conformance/expectations)")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--select", action="append", default=[], help="id glob or suite=a,b; all must match")
    parser.add_argument("--gating-only", action="store_true", help="leave out the ROMs whose failure is only reported")
    parser.add_argument("--part", type=part_of, default=(1, 1), metavar="I/N",
                        help="only every N-th selected ROM, from the I-th: N hosts share a suite")
    parser.add_argument("--record-waiver-counts", action="store_true",
                        help="write observed waived-ROM cell counts to OUT/waiver-counts.json for review")
    parser.add_argument("--keep-bundles", action="store_true",
                        help="keep bundles of passing tests too (failing bundles are always kept)")
    parser.add_argument("--no-capture", action="store_true", help="skip the final screenshot")
    parser.add_argument("--option-profile", default=rs.profiles.DEFAULT_PROFILE, metavar="NAME[+NAME...]",
                        help="option profile(s) from tools/regression/option_profiles.json (default: shipped; "
                             "sessions run at 1x with hi-res off); --cpucore and --rsp are added to it")
    parser.add_argument("--core-defaults", type=Path, metavar="FILE",
                        help="the core's options as tools/sweep/core_info.py prints them (default: query --core)")
    parser.add_argument("--adapter", type=Path, default=rs.DEFAULT_ADAPTER, help=argparse.SUPPRESS)
    parser.add_argument("--orphan-grace", type=float, default=3.0, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    # The accurate-timing condition runs the option through its profile, so
    # the options gate holds the core to it like any other declared option.
    if args.accurate_timing and ACCURATE_TIMING_PROFILE not in args.option_profile.split("+"):
        args.option_profile += f"+{ACCURATE_TIMING_PROFILE}"
    try:
        declared = rs.profiles.resolve(args.option_profile)
        rs.profiles.adapter_env_entries(declared, session_env(args), "--cpucore/--rsp")
    except rs.profiles.ProfileError as error:
        parser.error(str(error))
    # A profile that names the option is the accurate-timing condition too.
    args.accurate_timing = declared.core_options.get(ACCURATE_TIMING_OPTION) == "enabled"
    if declared.core_options.get(rs.profiles.HIRES_KEY) == "enabled":
        parser.error("conformance sessions run with hi-res off; pick a profile that leaves it off")
    for name in ("core", "retroarch_bin", "base_config"):
        if not getattr(args, name).is_file():
            parser.error(f"--{name.replace('_', '-')} not found: {getattr(args, name)}")
    args.manifest = args.manifest.resolve()
    args.core_identity = core_identity(args.core)
    if args.rsp not in args.core_identity["core_rsps"]:
        parser.error(f"--rsp {args.rsp}: {args.core} contains only {args.core_identity['core_rsps'] or 'no known RSP'}"
                     " (paraLLEl-RSP needs a HAVE_PARALLEL_RSP=1 build)")
    conflict = options_conflict(args.extra_append_config, args.rsp, args.accurate_timing)
    if conflict:
        parser.error(f"--rsp {args.rsp}: {conflict}")
    return args


def part_of(text: str) -> tuple[int, int]:
    """`I/N`: the I-th of N parts."""
    match = re.fullmatch(r"([1-9][0-9]*)/([1-9][0-9]*)", text)
    if not match or int(match[1]) > int(match[2]):
        raise argparse.ArgumentTypeError(f"{text!r} is not I/N with 1 <= I <= N")
    return int(match[1]), int(match[2])


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    manifest = load_manifest(args.manifest)
    part, parts = args.part
    tests = [t for t in manifest["tests"] if selected(t, args.select)
             and (not args.gating_only or gating(t, manifest["suites"][t["suite"]]))][part - 1::parts]
    if not tests:
        print("[conformance] no test matches the selection", file=sys.stderr)
        return 2
    staged = [(t, args.roms / t["suite"] / t["path"]) for t in tests]

    def ready(test: dict[str, Any], rom: Path) -> bool:
        # A test that compares against a reference file is staged only with it.
        reference = reference_path(args.roms, test)
        return rom.is_file() and (reference is None or reference.is_file())

    missing = [t for t, path in staged if not ready(t, path)]
    present = [(t, path) for t, path in staged if ready(t, path)]
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    print(f"[conformance] {len(present)} of {len(tests)} selected ROMs staged; engine {args.cpucore}, RSP {args.rsp}"
          + (", accurate timing" if args.accurate_timing else ""))
    if missing:
        print(f"[conformance] not staged (skipped): {', '.join(t['id'] for t in missing[:12])}"
              + (" ..." if len(missing) > 12 else "")
              + f"\n[conformance] stage them with tools/conformance/fetch_test_roms.py --dest {args.roms}")
    if not present:
        write_report(out, [], missing, manifest)
        return 77

    # Expectation files are read and validated before any session, so a broken
    # file stops the run instead of costing a session's record.
    try:
        args.expectation_files = {t["id"]: expectations.load(t["id"], args.expectations) for t, _ in present
                                  if manifest["suites"][t["suite"]]["decoder"] in SUBTEST_DECODERS}
    except (expectations.ExpectationError, conditions.ConditionError, KeyError, ValueError) as error:
        print(f"[conformance] unusable expectation file: {error}", file=sys.stderr)
        return 2

    adapter = args.adapter.resolve()
    doctor = rs.subprocess.run([str(adapter), "doctor"], capture_output=True, text=True, check=False)
    if doctor.returncode != 0:
        print(f"[conformance] host is not idle; refusing to start:\n{doctor.stdout}{doctor.stderr}", file=sys.stderr)
        return 2
    runner_args = argparse.Namespace(
        core=args.core, retroarch_bin=args.retroarch_bin, base_config=args.base_config,
        env=session_env(args),
        extra_append_config=args.extra_append_config, mode="off", pack=None, pack_map=None,
        rom=None, rom_map=None, blobs=None, ttl=None, step_chunk=600, orphan_grace=args.orphan_grace,
        hires_summary_interval=600, runtime_class=f"{args.runtime_class}.{args.cpucore}.{args.rsp}",
        option_profile=args.option_profile, core_defaults=args.core_defaults)
    condition = f"off:{runner_args.runtime_class}" + (":accurate-timing" if args.accurate_timing else "")
    ctx = rs.RunContext(args=runner_args, adapter=adapter, out=out, condition=condition,
                        identities={"core_sha256": rs.sha256_file(args.core),
                                    "frontend_sha256": rs.sha256_file(args.retroarch_bin)})
    suites = manifest["suites"]
    results = []
    aborted = False
    with (out / "results.jsonl").open("a") as sink:
        for test, rom in present:
            reference = reference_path(args.roms, test)
            mismatched = [path for path, sha in ((rom, test["sha256"]),
                                                 (reference, test.get("reference", {}).get("sha256")))
                          if path is not None and rs.sha256_file(path) != sha]
            if mismatched:
                result = {"test": test["id"], "suite": test["suite"], **base_record(args, ctx), "verdict": "error",
                          "outcome": "fail", "detail": f"{mismatched[0]} does not match the manifest sha256",
                          "bundle": None}
            else:
                result = run_one(test, suites[test["suite"]], rom, ctx, manifest, args)
            results.append(result)
            sink.write(json.dumps(result, sort_keys=True) + "\n")
            sink.flush()
            print(f"[conformance] {test['id']} [{result['condition']}]: {result['outcome']} ({result['detail']})")
            for line in expectations.describe(test["id"], result["expectation"]) if result.get("expectation") else ():
                print(f"[conformance]   {line}")
            if "orphan-survived" in result.get("log_flags", []):
                print("[conformance] a frontend process survived reaping; stopping the run.", file=sys.stderr)
                aborted = True
                break
    if args.record_waiver_counts:
        review = [{"test": r["test"], "conditions": [r["condition"]],
                   "counts": {"pass": r["observed"]["pass_cells"], "fail": r["observed"]["fail_cells"]}}
                  for r in results if r.get("known_failure") and r.get("verdict") in ("pass", "fail")
                  and "pass_cells" in r.get("observed", {}) and "fail_cells" in r["observed"]]
        (out / "waiver-counts.json").write_text(json.dumps(review, indent=2) + "\n")
    write_report(out, results, missing, manifest)
    print(f"[conformance] report: {out / 'report.md'}")
    # Staging is per suite, so a suite with only some ROMs staged is a broken
    # staging rather than an opt-out: it fails instead of passing with gaps.
    partial = sorted({t["suite"] for t in missing} & {t["suite"] for t, _ in present})
    if partial:
        print(f"[conformance] partially staged suite(s): {', '.join(partial)}", file=sys.stderr)
    # An aborted run left staged ROMs unrun, so it cannot pass. A stale
    # expectation is not a failure, but the run is not clean until it is updated.
    if aborted or partial or any(r["outcome"] in GATING_FAILURES for r in results):
        return 1
    tests_by_id = {t["id"]: t for t, _ in present}
    stale = [r for r in results if r["outcome"] in STALE and gating(tests_by_id[r["test"]], suites[r["suite"]])]
    if stale:
        print("[conformance] stale expectations (update them with a reason): "
              + ", ".join(f"{r['test']} [{r['condition']}] {r['outcome']}" for r in stale), file=sys.stderr)
        return 4
    return 0


if __name__ == "__main__":
    sys.exit(main())
