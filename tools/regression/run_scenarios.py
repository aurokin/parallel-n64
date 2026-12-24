#!/usr/bin/env python3
"""Run portable regression scenarios through the interactive RetroArch adapter.

Each selected scenario runs in a fresh frontend process: start paused, stage and
load the start state (bootstrap frame, paused load, barrier and log check), run
the frame program in bounded steps, read RAM cues and capture at checkpoints,
save the end state, stop, and verify no frontend process from the bundle
survives. Observations become one result record per scenario; gates follow
tools/regression/SCENARIO_SCHEMA.md and the README's gate policy.

The runner never edits scenario files. `--record-expectations` writes observed
values to `<out>/expectations/<id>.expect.json` for an explicit golden review.
"""

from __future__ import annotations

import argparse
import contextlib
import datetime as dt
import errno
import fcntl
import fnmatch
import gzip
import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import struct
import sys
import tempfile
import time
import zlib
from dataclasses import dataclass, field, replace
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS_DIR))
from savestate_bridge import unwrap  # noqa: E402
from regression import option_profiles as profiles  # noqa: E402

SCENARIO_SCHEMA = "n64-regression-scenario/1"
EXPECT_SCHEMA = "n64-regression-expectations/1"
DEFAULT_ADAPTER = TOOLS_DIR / "adapters" / "retroarch_interactive_session.sh"
CORE_STATE_DIR = "ParaLLEish"
START_SLOT, END_SLOT = 1, 2
STATE_MAGIC = b"M64+SAVE"
# Floor used to size step timeouts; 4x headless runs are well above it.
MIN_FPS = 15.0
# The adapter's wait for the frontend's asynchronous PNG encode; a 4x capture
# can exceed 15 s on a loaded host. The call itself also covers the bundle lock.
CAPTURE_WAIT_SECONDS = 60
ID_RE = re.compile(r"^[A-Za-z0-9._-]+$")
SHA_RE = re.compile(r"^[0-9a-f]{64}$")
PROGRAM_RES = {
    "SET_INPUT_PORT": re.compile(r"^SET_INPUT_PORT \d+ (0x[0-9a-fA-F]+|\d+)(( -?\d+){4})?$"),
    "CLEAR_INPUT_PORT": re.compile(r"^CLEAR_INPUT_PORT \d+$"),
    "STEP_FRAME": re.compile(r"^STEP_FRAME ([1-9]\d*)$"),
}
STATUS_RE = re.compile(r"GET_STATUS\s+(\w+)\b.*?frame=(\d+)\s*$")
SUMMARY_RE = re.compile(r"Hi-res keying summary[^:]*:\s*(.*)$")
# Jabo (MD5-keyed) packages report their draw-time hits on a separate line.
JABO_SUMMARY_RE = re.compile(r"Hi-res Jabo summary:\s*entries=(\d+) hits=(\d+) misses=(\d+)")
RESIDENCY_RE = re.compile(r"Hi-res residency summary[^:]*:\s*(.*)$", re.MULTILINE)
# Special-case rule counters: fixed keys, all integers. Cores predating the
# line leave hires.rules as None rather than zeros.
RULES_RE = re.compile(r"Hi-res rule counters[^:]*:\s*(.*)$", re.MULTILINE)
FILTERED_RE = re.compile(r"Hi-res keying filtered: reason=(\S+)")
CACHE_FAILED = "Hi-res replacement cache load failed"
# The scale paraLLEl-RDP was created with. Cores before the explicit 1x line
# log nothing at 1x, so the renderer's init line with no scale line means 1x.
UPSCALING_ENV = "PARALLEL_RDP_UPSCALING_OVERRIDE"
# --rdp-coverage: the core writes its RDP feature counters to this bundle file
# (tools/regression/rdp_coverage.py reads them).
RDP_COVERAGE_FILE = "rdp-coverage.json"
# --record-audio: the core records the session's sound in the bundle's system
# directory (tools/regression/compare_audio.py compares two runs of it).
AUDIO_FILE = "system/audio.n64audio"
# The hi-res loader's wait policy (ADR-0029). The core reports the one it ran as
# `mode=` in its residency summary.
HIRES_LOAD_ENV = "PARALLEL_RDP_HIRES_LOAD"
UPSCALING_VALUES = ("1x", "2x", "4x", "8x")
UPSCALING_RE = re.compile(r"Using (\d+)x upscaling!")
# The accurate-timing core option (ADR-0026 amendment). A run turns it on with
# the accurate-timing option profile (--accurate-timing appends it); the core
# logs the line when it applied it. The adapters' variable is never inherited
# and --env refuses it, so the condition has one spelling.
ACCURATE_TIMING_KEY = "parallel-n64-accurate-timing"
ACCURATE_TIMING_PROFILE = "accurate-timing"
ACCURATE_TIMING_ENV = "PARALLEL_N64_ACCURATE_TIMING_OVERRIDE"
ACCURATE_TIMING_LINE = "Accurate timing (core option): members"
RDP_INIT_LINE = "sync frames for parallel-RDP."
RUNTIME_CLASS_SCALE_RE = re.compile(r"-(\d+x)$")
STATE_LOADING = "[State] Loading state"
STATE_LOAD_FAILED = "[State] Failed to load state"
# Session transports. `direct` writes inputs, steps, status and RAM reads to
# the session FIFO itself; `adapter` starts the adapter once per command.
TRANSPORTS = ("direct", "adapter")
# The adapter's wait loops read this; unset, they keep their 0.2 s interval.
ADAPTER_POLL_ENV = "RETROARCH_SESSION_POLL_SECONDS"
DIRECT_ADAPTER_POLL_SECONDS = "0.02"
# Frontend replies arrive within one paused poll (about 16 ms), but a log
# write can stall for seconds behind a large synced write on the same disk.
DIRECT_ACK_SECONDS = 60.0
DIRECT_LOCK_SECONDS = 25.0
DIRECT_VERBS = frozenset({"SET_INPUT_PORT", "CLEAR_INPUT_PORT", "READ_CORE_MEMORY"})


class ScenarioError(ValueError):
    """A scenario file does not satisfy the v1 schema."""


class RunFailure(Exception):
    """A session step failed; `exit_class` classifies the run."""

    def __init__(self, exit_class: str, message: str) -> None:
        super().__init__(message)
        self.exit_class = exit_class


@dataclass(frozen=True)
class RamCue:
    name: str
    address: int
    length: int


@dataclass(frozen=True)
class Checkpoint:
    after_frames: int
    capture: bool
    ram: tuple[RamCue, ...]


@dataclass(frozen=True)
class Scenario:
    path: Path
    data: dict[str, Any]
    id: str
    rom_sha256: str
    start: dict[str, Any]
    program: tuple[str, ...]
    checkpoints: tuple[Checkpoint, ...]
    save_end: bool
    tags: dict[str, Any]
    modes: tuple[str, ...] = ("off", "on")

    @property
    def total_frames(self) -> int:
        return sum(int(cmd.split()[1]) for cmd in self.program if cmd.startswith("STEP_FRAME"))


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def utc_now() -> str:
    return dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


# --------------------------------------------------------------------------
# Scenario loading and selection


def parse_scenario(path: Path) -> Scenario:
    try:
        data = json.loads(path.read_text())
    except (OSError, json.JSONDecodeError) as err:
        raise ScenarioError(f"{path}: unreadable scenario: {err}") from None

    def need(cond: bool, message: str) -> None:
        if not cond:
            raise ScenarioError(f"{path}: {message}")

    need(isinstance(data, dict) and data.get("schema") == SCENARIO_SCHEMA,
         f"schema must be {SCENARIO_SCHEMA!r}")
    scenario_id = data.get("id")
    need(isinstance(scenario_id, str) and bool(ID_RE.match(scenario_id)),
         "id must match [A-Za-z0-9._-]+")
    rom_sha = (data.get("game") or {}).get("rom_sha256")
    need(isinstance(rom_sha, str) and bool(SHA_RE.match(rom_sha)), "game.rom_sha256 must be a sha256")

    start = data.get("start")
    need(isinstance(start, dict) and start.get("kind") in ("power-on", "state"),
         "start.kind must be power-on or state")
    if start["kind"] == "state":
        need(bool(SHA_RE.match(str(start.get("state_sha256", "")))), "start.state_sha256 must be a sha256")
    srm = start.get("savefile_sha256")
    need(srm is None or (isinstance(srm, str) and bool(SHA_RE.fullmatch(srm))),
         "start.savefile_sha256 must be a sha256 or null")

    program = data.get("program")
    need(isinstance(program, list), "program must be a list")
    for command in program:
        verb = str(command).split(" ", 1)[0]
        need(verb in PROGRAM_RES and bool(PROGRAM_RES[verb].match(str(command))),
             f"unsupported program command: {command!r}")
    total = sum(int(c.split()[1]) for c in program if c.startswith("STEP_FRAME"))

    checkpoints: list[Checkpoint] = []
    seen_frames: set[int] = set()
    for raw in data.get("checkpoints") or []:
        after = raw.get("after_frames")
        need(isinstance(after, int) and 0 <= after <= total,
             f"checkpoint after_frames must be within 0..{total}: {after!r}")
        need(after not in seen_frames, f"duplicate checkpoint at {after}")
        seen_frames.add(after)
        cues = []
        for cue in raw.get("ram") or []:
            try:
                address = int(str(cue["address"]), 16)
                length = int(cue["length"])
                name = str(cue["name"])
            except (KeyError, TypeError, ValueError):
                raise ScenarioError(f"{path}: malformed RAM cue {cue!r}") from None
            need(address % 4 == 0 and length > 0 and length % 4 == 0,
                 f"RAM cue {name} must be word-aligned with a length that is a multiple of 4")
            cues.append(RamCue(name, address, length))
        checkpoints.append(Checkpoint(after, bool(raw.get("capture")), tuple(cues)))

    tags = data.get("tags") or {}
    need(isinstance(tags, dict), "tags must be an object")
    modes = data.get("modes", ["off", "on"])
    need(isinstance(modes, list) and bool(modes) and set(modes) <= {"off", "on"} and len(set(modes)) == len(modes),
         "modes must be a non-empty list of distinct 'off'/'on'")
    return Scenario(
        path=path, data=data, id=scenario_id, rom_sha256=rom_sha, start=start,
        program=tuple(program), checkpoints=tuple(sorted(checkpoints, key=lambda c: c.after_frames)),
        save_end=bool((data.get("end") or {}).get("save_state")), tags=tags, modes=tuple(modes),
    )


def load_scenarios(paths: list[Path]) -> list[Scenario]:
    files: list[Path] = []
    for path in paths:
        if path.is_dir():
            files += sorted(p for p in path.rglob("*.json") if not p.name.endswith(".expect.json"))
        else:
            files.append(path)
    scenarios = [parse_scenario(p) for p in files]
    ids = [s.id for s in scenarios]
    duplicates = sorted({i for i in ids if ids.count(i) > 1})
    if duplicates:
        raise ScenarioError(f"duplicate scenario ids: {', '.join(duplicates)}")
    return scenarios


def matches_filter(scenario: Scenario, selector: str) -> bool:
    """`key=a,b` matches a tag value (or list member); anything else globs the id."""
    if "=" not in selector:
        return fnmatch.fnmatchcase(scenario.id, selector)
    key, _, wanted = selector.partition("=")
    options = wanted.split(",")
    if key == "id":
        return any(fnmatch.fnmatchcase(scenario.id, o) for o in options)
    value = scenario.tags.get(key)
    values = value if isinstance(value, list) else [value]
    return any(str(v) == o for v in values if v is not None for o in options)


# --------------------------------------------------------------------------
# Adapter session


@dataclass
class Reply:
    rc: int
    stdout: str
    stderr: str
    timed_out: bool = False

    @property
    def ok(self) -> bool:
        return self.rc == 0 and not self.timed_out

    def describe(self) -> str:
        text = (self.stderr.strip() or self.stdout.strip()).splitlines()
        tail = text[-1] if text else ""
        return "timed out" if self.timed_out else f"rc={self.rc} {tail}".strip()


class Session:
    """One bundle's adapter calls; every call is logged into the bundle."""

    transport = "adapter"

    def __init__(self, adapter: Path, bundle: Path, env: dict[str, str]) -> None:
        self.adapter = adapter
        self.bundle = bundle
        self.env = env
        self.log_path = bundle / "logs" / "regression.adapter.log"
        self.step_seconds = 0.0

    def call(self, subcommand: str, *args: str, timeout: float) -> Reply:
        argv = [str(self.adapter), subcommand, "--bundle-dir", str(self.bundle), *args]
        # Files rather than pipes: a frontend that inherits a pipe must not
        # keep this call waiting after the adapter itself has exited.
        with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
            proc = subprocess.Popen(argv, stdout=out, stderr=err, env=self.env, start_new_session=True)
            timed_out = False
            try:
                proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                timed_out = True
                with contextlib.suppress(ProcessLookupError, PermissionError):
                    os.killpg(proc.pid, signal.SIGKILL)
                proc.wait()
            out.seek(0)
            err.seek(0)
            reply = Reply(proc.returncode, out.read().decode(errors="replace"),
                          err.read().decode(errors="replace"), timed_out)
        with self.log_path.open("a") as log:
            log.write(f"{utc_now()} {subcommand} {' '.join(args)} -> {reply.describe()}\n")
            for line in (reply.stdout + reply.stderr).splitlines()[-20:]:
                log.write(f"    {line}\n")
        return reply

    def send(self, command: str, timeout: float = 30.0) -> Reply:
        return self.call("send", "--command", command, timeout=timeout)

    def status(self) -> tuple[str, int] | None:
        reply = self.call("status", timeout=15)
        if not reply.ok and "not running" in reply.stderr:
            raise self.fail(reply, "nonzero", "GET_STATUS")
        for line in reversed(reply.stdout.splitlines()):
            match = STATUS_RE.search(line)
            if match:
                return match.group(1), int(match.group(2))
        return None

    def session_ended(self) -> bool:
        """True when the adapter's recorded session group no longer exists."""
        try:
            pgid = int((self.bundle / "session.pid").read_text().strip())
            os.killpg(pgid, 0)
        except (OSError, ValueError) as err:
            return isinstance(err, ProcessLookupError)
        return False

    def fail(self, reply: Reply, default_class: str, what: str) -> RunFailure:
        """Classify a failed call: a dead session outranks the step's own class."""
        if "not running" in reply.stderr or self.session_ended():
            end_reason = self.bundle / "logs" / "session.end-reason"
            ttl = end_reason.is_file() and "ttl" in end_reason.read_text()
            return RunFailure("timeout" if ttl else "nonzero", f"{what}: session ended ({reply.describe()})")
        return RunFailure(default_class, f"{what}: {reply.describe()}")

    def step(self, frames: int, expected_frame: int) -> None:
        started = time.monotonic()
        # Outlast the adapter's own lock, ack and completion waits.
        reply = self.send(f"STEP_FRAME {frames}", timeout=frames / MIN_FPS + 90)
        if not reply.ok:
            raise self.fail(reply, "step-timeout", f"STEP_FRAME {frames}")
        # The adapter already waits for PAUSED at >= target; require the exact
        # frame so an over-step cannot pass silently.
        deadline = time.monotonic() + frames / MIN_FPS + 10
        observed: tuple[str, int] | None = None
        while time.monotonic() < deadline:
            observed = self.status()
            if observed and observed[0] == "PAUSED" and observed[1] >= expected_frame:
                break
            time.sleep(0.2)
        self.step_seconds += time.monotonic() - started
        if not observed or observed[0] != "PAUSED" or observed[1] < expected_frame:
            raise RunFailure("step-timeout", f"not PAUSED at frame {expected_frame} (last status {observed})")
        if observed[1] != expected_frame:
            raise RunFailure("step-timeout", f"stepped past frame {expected_frame} to {observed[1]}")


class DirectSession(Session):
    """Sends inputs, steps, status and RAM reads straight to the session FIFO.

    The frontend receives the same command sequence as through the adapter,
    so emulation is unchanged; what goes is one adapter process and its poll
    sleeps per command. Starts, loads, captures, saves, savefile flushes and
    stops stay with the adapter. Every direct command holds the adapter's
    bundle send lock, and a step keeps the adapter's step-target file, so
    direct commands and adapter invocations exclude each other exactly as two
    adapter invocations do.
    """

    transport = "direct"

    def __init__(self, adapter: Path, bundle: Path, env: dict[str, str]) -> None:
        super().__init__(adapter, bundle, {**env, ADAPTER_POLL_ENV: DIRECT_ADAPTER_POLL_SECONDS})
        self.fifo = bundle / "retroarch.stdin"
        self.frontend_log = bundle / "logs" / "retroarch.log"
        self.step_target = bundle / "session.step-target"

    @contextlib.contextmanager
    def send_lock(self):
        with (self.bundle / "logs" / "send.lock").open("a") as lock:
            deadline = time.monotonic() + DIRECT_LOCK_SECONDS
            while True:
                try:
                    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    break
                except BlockingIOError:
                    if time.monotonic() >= deadline:
                        raise RunFailure("timeout", "timed out waiting for the bundle send lock") from None
                    time.sleep(0.01)
            yield

    def exchange(self, command: str, timeout: float = DIRECT_ACK_SECONDS) -> Reply:
        """Write one command and return the log line that acknowledges it.

        Callers hold the send lock, so the first acknowledgement of this verb
        after the write is this command's.
        """
        ack = command.split()[0] + " "
        deadline = time.monotonic() + timeout
        try:
            source = self.frontend_log.open("r", errors="replace")
        except OSError as err:
            return Reply(1, "", f"session not running: {err}")
        with source:
            source.seek(0, os.SEEK_END)
            while True:
                try:
                    descriptor = os.open(self.fifo, os.O_WRONLY | os.O_NONBLOCK)
                    break
                except OSError as err:
                    # ENXIO: no reader yet; ENOENT: the session removed its FIFO.
                    if err.errno not in (errno.ENXIO, errno.ENOENT):
                        raise
                    if self.session_ended():
                        return Reply(1, "", "session not running")
                    if time.monotonic() >= deadline:
                        return Reply(1, "", f"FIFO open timed out: {command}", timed_out=True)
                    time.sleep(0.005)
            payload = (command + "\n").encode()
            try:
                written = os.write(descriptor, payload)
            except (BrokenPipeError, BlockingIOError) as err:
                return Reply(1, "", f"FIFO write failed: {err}")
            finally:
                os.close(descriptor)
            if written != len(payload):
                return Reply(1, "", f"short FIFO write: {command}")
            with (self.bundle / "logs" / "interactive.commands.log").open("a") as transcript:
                transcript.write(command + "\n")
            pending = ""
            checked = time.monotonic()
            while True:
                pending += source.read()
                *lines, pending = pending.split("\n")
                for line in lines:
                    at = line.find(ack)
                    if at >= 0:
                        return Reply(0, line[at:].rstrip("\r") + "\n", "")
                now = time.monotonic()
                if now - checked >= 0.5:
                    checked = now
                    if self.session_ended():
                        return Reply(1, "", "session not running")
                if now >= deadline:
                    return Reply(1, "", f"no ack for {command}", timed_out=True)
                time.sleep(0.003)

    def logged(self, command: str, timeout: float = DIRECT_ACK_SECONDS) -> Reply:
        reply = self.exchange(command, timeout)
        with self.log_path.open("a") as log:
            log.write(f"{utc_now()} direct {command} -> {reply.describe()}\n")
        return reply

    def refuse_if_step_in_flight(self, what: str) -> None:
        """The adapter's rule: nothing lands while an earlier STEP_FRAME may still run frames."""
        try:
            target = self.step_target.read_text().strip()
        except FileNotFoundError:
            return
        reply = self.exchange("GET_STATUS", timeout=5)
        match = STATUS_RE.search(reply.stdout)
        finished = bool(match) and (match[1] == "PAUSED" or (target.isdigit() and int(match[2]) >= int(target)))
        if not finished:
            raise RunFailure("step-timeout", f"refusing {what}: a STEP_FRAME toward frame {target} is still in flight")
        self.step_target.unlink(missing_ok=True)

    def send(self, command: str, timeout: float = 30.0) -> Reply:
        verb = command.split()[0]
        if verb not in DIRECT_VERBS:
            return super().send(command, timeout)
        with self.send_lock():
            self.refuse_if_step_in_flight(verb)
            return self.logged(command)

    def status(self) -> tuple[str, int] | None:
        with self.send_lock():
            reply = self.logged("GET_STATUS")
        if not reply.ok and "not running" in reply.stderr:
            raise self.fail(reply, "nonzero", "GET_STATUS")
        match = STATUS_RE.search(reply.stdout)
        return (match[1], int(match[2])) if match else None

    def step(self, frames: int, expected_frame: int) -> None:
        started = time.monotonic()
        command = f"STEP_FRAME {frames}"
        with self.send_lock():
            self.refuse_if_step_in_flight("STEP_FRAME")
            self.step_target.write_text(f"{expected_frame}\n")
            reply = self.logged(command)
            if not reply.ok:
                raise self.fail(reply, "step-timeout", command)
            # STEP_FRAME acknowledges acceptance; completion is PAUSED at the target.
            deadline = time.monotonic() + frames / MIN_FPS + 30
            observed: tuple[str, int] | None = None
            while time.monotonic() < deadline:
                status = self.exchange("GET_STATUS", timeout=5)
                if not status.ok and self.session_ended():
                    raise self.fail(status, "step-timeout", command)
                match = STATUS_RE.search(status.stdout)
                if match:
                    observed = (match[1], int(match[2]))
                    if observed[0] == "PAUSED" and observed[1] >= expected_frame:
                        break
                time.sleep(0.01)
            self.step_seconds += time.monotonic() - started
            if not observed or observed[0] != "PAUSED" or observed[1] < expected_frame:
                # The target file stays, so later commands are refused as after an adapter step timeout.
                raise RunFailure("step-timeout", f"not PAUSED at frame {expected_frame} (last status {observed})")
            self.step_target.unlink(missing_ok=True)
            with self.log_path.open("a") as log:
                log.write(f"{utc_now()} direct GET_STATUS -> {observed[0]} frame={observed[1]}\n")
            if observed[1] != expected_frame:
                raise RunFailure("step-timeout", f"stepped past frame {expected_frame} to {observed[1]}")


SESSIONS: dict[str, type[Session]] = {"adapter": Session, "direct": DirectSession}


# --------------------------------------------------------------------------
# Process survival


WATCHDOG_PID_FILE = "session.watchdog.pid"


def process_table() -> dict[int, tuple[int, int, str]]:
    """pid -> (ppid, pgid, args) of every process."""
    listing = subprocess.run(["ps", "-axww", "-o", "pid=,ppid=,pgid=,args="],
                             capture_output=True, text=True, check=False).stdout
    rows: dict[int, tuple[int, int, str]] = {}
    for line in listing.splitlines():
        parts = line.split(None, 3)
        if len(parts) == 4 and parts[0].isdigit():
            rows[int(parts[0])] = (int(parts[1]), int(parts[2]), parts[3])
    return rows


def bundle_processes(bundle: Path, rows: dict[int, tuple[int, int, str]] | None = None) -> list[tuple[int, int, str]]:
    """Processes whose command line names this bundle, excluding this runner's ancestry."""
    rows = process_table() if rows is None else rows
    own: set[int] = set()
    pid = os.getpid()
    while pid > 1 and pid not in own:
        own.add(pid)
        pid = rows.get(pid, (0, 0, ""))[0]
    needle = re.compile(re.escape(str(bundle)) + r"(?=/|\s|$)")
    return [(p, pgid, args) for p, (_, pgid, args) in rows.items()
            if p not in own and needle.search(args)]


def watchdog_pid(bundle: Path) -> int | None:
    """The adapter's TTL watchdog, as the adapter marked it in the bundle (None when it started none)."""
    with contextlib.suppress(OSError, ValueError):
        return int((bundle / WATCHDOG_PID_FILE).read_text().strip())
    return None


def descends_from(pid: int, ancestor: int, rows: dict[int, tuple[int, int, str]]) -> bool:
    seen: set[int] = set()
    while pid > 1 and pid not in seen:
        if pid == ancestor:
            return True
        seen.add(pid)
        pid = rows.get(pid, (0, 0, ""))[0]
    return False


def signal_process(pid: int, pgid: int, sig: signal.Signals) -> None:
    with contextlib.suppress(ProcessLookupError, PermissionError):
        if pgid > 1 and pgid != os.getpgrp():
            os.killpg(pgid, sig)
        else:
            os.kill(pid, sig)


def reap_survivors(bundle: Path, grace: float) -> tuple[list[str], list[str]]:
    """Return (reaped, remaining) command lines of frontend processes left after stop.

    The adapter's own TTL watchdog also names the bundle; it exits by itself
    shortly after the session, so it and anything it started are terminated
    quietly and not counted. It is known by the pid the adapter wrote to
    BUNDLE/session.watchdog.pid, not by its command line, so a wrapper adapter
    (whose path the watchdog's command line does not contain) works too.
    """
    watchdog = watchdog_pid(bundle)

    def frontend() -> list[tuple[int, int, str]]:
        found = []
        rows = process_table()
        for pid, pgid, args in bundle_processes(bundle, rows):
            if watchdog is not None and descends_from(pid, watchdog, rows):
                with contextlib.suppress(ProcessLookupError, PermissionError):
                    os.kill(pid, signal.SIGTERM)
            else:
                found.append((pid, pgid, args))
        return found

    deadline = time.monotonic() + grace
    survivors = frontend()
    while survivors and time.monotonic() < deadline:
        time.sleep(0.25)
        survivors = frontend()
    if not survivors:
        return [], []
    for sig in (signal.SIGTERM, signal.SIGKILL):
        for pid, pgid, _ in frontend():
            signal_process(pid, pgid, sig)
        settle = time.monotonic() + 3
        while frontend() and time.monotonic() < settle:
            time.sleep(0.2)
    return [args for *_, args in survivors], [args for *_, args in frontend()]


# --------------------------------------------------------------------------
# Log evidence


@dataclass(frozen=True)
class RendererFailure:
    """A message paraLLEl-RDP or its Granite Vulkan backend logs when it failed.

    `sources` are the `path:line` sites that print it, relative to
    RENDERER_SOURCE_ROOT. The regression runner contract reads each cited line
    and checks that `regex` matches the message printed there, so a renderer
    update that moves or rewords a message fails that test instead of leaving
    the pattern stale.
    """

    name: str
    regex: re.Pattern[str]
    sources: tuple[str, ...]


RENDERER_SOURCE_ROOT = "mupen64plus-video-paraLLEl/parallel-rdp"
# A session whose renderer failed to create a pipeline or shader, dropped GPU
# work or lost its device rendered less than the content asked for: its
# captures and timings are not evidence, so every tool that reads a session
# log rejects it. LOGE and LOGW reach retroarch.log with the frontend's
# prefixes, so the patterns are unanchored.
RENDERER_FAILURES = tuple(RendererFailure(name, re.compile(regex), tuple(sources)) for name, regex, sources in (
    # Pipeline and shader creation: the object comes back null and whatever
    # needed it is not recorded.
    ("compute-pipeline", r"Failed to create compute pipeline!",
     ("vulkan/command_buffer.cpp:1152", "vulkan/device_fossilize.cpp:368")),
    ("graphics-pipeline", r"Failed to create graphics pipeline!",
     ("vulkan/command_buffer.cpp:1552", "vulkan/device_fossilize.cpp:321")),
    ("group-pipeline", r"Failed to compile group pipeline\.", ("vulkan/command_buffer.cpp:1511",)),
    ("subgroup-size", r"Subgroup size configuration not supported\.",
     ("vulkan/command_buffer.cpp:1129", "vulkan/command_buffer.cpp:1459")),
    # A slow compile that succeeded (success: yes) is benign, and so is a
    # fail-on-compile-required miss: VK_PIPELINE_COMPILE_REQUIRED is not an
    # error, and the pipeline is then compiled another way.
    ("compile-failed", r"Stalled compile \((?:compute|graphics), [0-9a-f]+\): .*"
                       r"\(mode: (?!fail-on-compile-required,)[^,]*, success: no\)",
     ("vulkan/command_buffer.cpp:1063",)),
    ("shader-module", r"Failed to create shader module\.", ("vulkan/shader.cpp:605",)),
    ("shader-reflection", r"Failed to reflect resource layout\.", ("vulkan/shader.cpp:615",)),
    ("pipeline-layout", r"Failed to create pipeline layout\.", ("vulkan/shader.cpp:105",)),
    ("update-template", r"Failed to create descriptor update template\.", ("vulkan/shader.cpp:303",)),
    ("set-layout", r"Failed to create descriptor set layout\.",
     ("vulkan/descriptor_set.cpp:189", "vulkan/descriptor_set.cpp:203")),
    ("render-pass", r"Failed to create render pass\.",
     ("vulkan/render_pass.cpp:109", "vulkan/render_pass.cpp:833")),
    ("framebuffer", r"Failed to create framebuffer\.", ("vulkan/render_pass.cpp:933",)),
    # Dropped or skipped GPU work.
    ("dropped-work", r"Failed to flush (?:render|compute) state, (?:draw call|dispatch) will be dropped\.",
     tuple(f"vulkan/command_buffer.cpp:{line}" for line in
           (2709, 2723, 2742, 2762, 2785, 2798, 2819, 2840, 2853, 2864, 2881, 2889, 2946))),
    ("dropped-draw", r"not supported(?: in multiview)?, dropping draw call\.",
     tuple(f"vulkan/command_buffer.cpp:{line}" for line in (2732, 2752, 2773, 2807, 2828))),
    ("descriptor-pool", r"Failed to create descriptor pool\.",
     ("vulkan/descriptor_set.cpp:258", "vulkan/descriptor_set.cpp:319")),
    ("descriptor-sets", r"Failed to allocate descriptor(?: sets\.|s on a fresh descriptor pool!)",
     ("vulkan/descriptor_set.cpp:333", "vulkan/descriptor_set.cpp:521")),
    # The pack's replacement is dropped, so a pack-on session renders pack-off work.
    ("hires-unavailable", r"Hi-res resources unavailable \(descriptor pool or frame-context limit\)\.",
     ("parallel-rdp/rdp_hires.cpp:380",)),
    # The VI pass is skipped.
    ("vi-image", r"Failed to allocate (?:scale|downscale|deinterlace) image\.",
     ("parallel-rdp/video_interface.cpp:842", "parallel-rdp/video_interface.cpp:1197")),
    # Submission failure and device loss: a frame's GPU work may never run.
    ("queue-submit", r"vkQueueSubmit2 failed \(code: -?\d+\)", ("vulkan/device.cpp:1413", "vulkan/device.cpp:1647", "vulkan/device.cpp:1855")),
    ("device-wait-idle", r"vkDeviceWaitIdle failed with code: -?\d+", ("vulkan/device.cpp:2451",)),
    ("fence-wait", r"Failed to wait for (?:fence|timeline semaphore)!", ("vulkan/fence.cpp:63", "vulkan/fence.cpp:70")),
    ("end-command-buffer", r"Failed to end command buffer\.", ("vulkan/command_buffer.cpp:3141",)),
    # Granite prints the numeric result; loaders, layers and frontends print its name.
    ("device-lost", r"\bVK_ERROR_DEVICE_LOST\b", ("vulkan-headers/include/vulkan/vulkan_core.h:150",)),
    ("vulkan-assert", r"Vulkan error at \S+:\d+\.", ("vulkan/vulkan_headers.hpp:55",)),
))
# One pass over a long session log; only the rare matching lines try each pattern.
RENDERER_FAILURE_RE = re.compile("|".join(f"(?:{failure.regex.pattern})" for failure in RENDERER_FAILURES))


def renderer_failures(log_text: str) -> list[dict[str, Any]]:
    """Each renderer failure a session log shows: its first line (1-based) and how many lines match."""
    hits: dict[str, dict[str, Any]] = {}
    for line_no, line in enumerate(log_text.splitlines(), 1):
        if not RENDERER_FAILURE_RE.search(line):
            continue
        for failure in RENDERER_FAILURES:
            if failure.regex.search(line):
                if failure.name in hits:
                    hits[failure.name]["count"] += 1
                else:
                    hits[failure.name] = {"pattern": failure.name, "line_no": line_no,
                                          "line": line.strip()[:300], "count": 1}
    return sorted(hits.values(), key=lambda hit: hit["line_no"])


def describe_renderer_failures(hits: list[dict[str, Any]]) -> str:
    """One-line reason a session with renderer failures is rejected."""
    shown = "; ".join(f"{hit['pattern']} at log line {hit['line_no']}"
                      + (f" ({hit['count']} lines)" if hit["count"] > 1 else "") + f": {hit['line']}"
                      for hit in hits[:3])
    more = f"; {len(hits) - 3} more kinds" if len(hits) > 3 else ""
    return f"renderer failure (rendered less than the content asked for): {shown}{more}"


def parse_upscaling(log_text: str) -> str | None:
    """The scale the core's renderer used, or None when the log never shows it start."""
    scales = UPSCALING_RE.findall(log_text)
    if scales:
        return f"{scales[-1]}x"
    return "1x" if RDP_INIT_LINE in log_text else None


def parse_hires(log_text: str) -> dict[str, Any]:
    """Summarize hi-res evidence; the last keying summary line wins.

    Periodic summaries (PARALLEL_RDP_HIRES_SUMMARY_INTERVAL_FRAMES, where the
    core supports it) and the shutdown summary share one prefix, so a session
    that was killed before shutdown still has its latest periodic line.
    """
    lines = [m.group(0) for m in map(SUMMARY_RE.search, log_text.splitlines()) if m]
    hires: dict[str, Any] = {
        "summary_lines": lines[-3:], "summary_count": len(lines),
        "cache_load_failed": CACHE_FAILED in log_text,
        "provider": None, "entries": None, "hits": None, "misses": None, "draw_hits": None,
        "jabo": None, "residency": None, "rules": None, "fallback_reasons": {},
    }
    residency = RESIDENCY_RE.findall(log_text)
    if residency:
        fields = dict(re.findall(r"(\w+)=([^\s]+)", residency[-1].rstrip(".")))
        hires["residency"] = {
            key: value if key == "mode" else float(value) if "_ms_" in key else int(value)
            for key, value in fields.items()
        }
    rules = RULES_RE.findall(log_text)
    if rules:
        hires["rules"] = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", rules[-1])}
    jabo = JABO_SUMMARY_RE.findall(log_text)
    if jabo:
        entries, hits, misses = map(int, jabo[-1])
        hires["jabo"] = {"entries": entries, "hits": hits, "misses": misses}
    for reason in FILTERED_RE.findall(log_text):
        hires["fallback_reasons"][reason] = hires["fallback_reasons"].get(reason, 0) + 1
    if not lines:
        return hires
    body = SUMMARY_RE.search(lines[-1]).group(1)
    fields: dict[str, int] = {}
    for key, value in re.findall(r"(\w+)=(\d+)", body):
        fields.setdefault(key, int(value))  # top-level keys precede nested repeats
    provider = re.search(r"\bprovider=(\w+)", body)
    hires.update(
        provider=provider.group(1) if provider else None,
        entries=fields.get("entries"),
        hits=fields.get("hits"),
        misses=fields.get("misses"),
        draw_hits=fields.get("compat_draw_hits"),
    )
    return hires


# --------------------------------------------------------------------------
# Running one scenario


@dataclass
class RunContext:
    args: argparse.Namespace
    adapter: Path
    out: Path
    condition: str
    identities: dict[str, str | int | None]
    pack_map: dict[str, Path] = field(default_factory=dict)
    rom_sha_cache: dict[Path, str] = field(default_factory=dict)
    pack_sha_cache: dict[Path, str] = field(default_factory=dict)
    defaults_cache: dict[str, dict[str, Any] | None] = field(default_factory=dict)

    def core_defaults(self) -> dict[str, Any] | None:
        """The core's option defaults (core_info.py), cached by core sha256; None when unreadable."""
        args = self.args
        digest = self.identities.get("core_sha256") or sha256_file(args.core)
        if digest not in self.defaults_cache:
            given = getattr(args, "core_defaults", None)
            try:
                if given:
                    data = json.loads(Path(given).read_text())
                    self.defaults_cache[digest] = (data if "defaults" in data
                                                   else profiles.defaults_record(data, digest))
                else:
                    self.defaults_cache[digest] = profiles.core_defaults(args.core, self.out / "core-defaults", digest)
            except (OSError, ValueError, subprocess.SubprocessError) as error:
                print(f"[regression] core option defaults unreadable: {error}", file=sys.stderr)
                self.defaults_cache[digest] = None
        return self.defaults_cache[digest]

    def rom_sha(self, path: Path) -> str:
        if path not in self.rom_sha_cache:
            self.rom_sha_cache[path] = sha256_file(path)
        return self.rom_sha_cache[path]

    def pack_for(self, scenario: Scenario) -> Path | None:
        """The hi-res pack for this scenario's game: --pack for every game, else its --pack-map entry."""
        if self.args.mode != "on":
            return None
        return self.args.pack or self.pack_map.get(scenario.rom_sha256)

    def pack_sha(self, path: Path) -> str:
        if path not in self.pack_sha_cache:
            self.pack_sha_cache[path] = sha256_file(path)
        return self.pack_sha_cache[path]


def resolve_rom(scenario: Scenario, ctx: RunContext) -> Path:
    args = ctx.args
    if args.rom:
        candidates = [args.rom]
    elif args.rom_map:
        mapped = json.loads(args.rom_map.read_text()).get(scenario.rom_sha256)
        candidates = [Path(mapped)] if mapped else []
    elif args.blobs:
        candidates = sorted((args.blobs / "roms").glob(f"{scenario.rom_sha256}.*"))
    else:
        candidates = []
    if not candidates or not candidates[0].is_file():
        raise RunFailure("not-run", f"no ROM available for {scenario.rom_sha256}")
    rom = candidates[0].resolve()
    if ctx.rom_sha(rom) != scenario.rom_sha256:
        raise RunFailure("not-run", f"ROM {rom.name} does not match game.rom_sha256")
    return rom


def resolve_blob(blobs: Path | None, kind: str, sha: str, suffix: str, stage_dir: Path) -> Path:
    """Path to the blob's raw bytes, which must hash to `sha`.

    A raw `<sha><suffix>` is used in place. Otherwise a gzip `<sha><suffix>.gz`
    is decompressed into `stage_dir` (streamed, never held in memory), so
    compressed stores stay content-addressed by their decompressed bytes.
    """
    name = f"{sha}{suffix}"
    raw = blobs / kind / name if blobs else None
    if raw is not None and raw.is_file():
        if sha256_file(raw) != sha:
            raise RunFailure("not-run", f"blob {kind}/{name} does not match its name")
        return raw
    packed = raw.with_name(f"{name}.gz") if raw is not None else None
    if packed is None or not packed.is_file():
        raise RunFailure("not-run", f"missing blob {kind}/{name}")
    staged = stage_dir / kind / name
    staged.parent.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256()
    try:
        with gzip.open(packed, "rb") as source, staged.open("wb") as target:
            for chunk in iter(lambda: source.read(1 << 20), b""):
                digest.update(chunk)
                target.write(chunk)
    except (OSError, EOFError, zlib.error) as error:
        raise RunFailure("not-run", f"blob {kind}/{name}.gz does not decompress: {error}") from error
    if digest.hexdigest() != sha:
        raise RunFailure("not-run", f"blob {kind}/{name}.gz does not match its name")
    return staged


def step_plan(scenario: Scenario, chunk: int) -> list[tuple[str, Any]]:
    """Expand the program into sends, bounded steps and checkpoint stops."""
    stops = {c.after_frames: c for c in scenario.checkpoints}
    plan: list[tuple[str, Any]] = []
    frames = 0
    if 0 in stops:
        plan.append(("checkpoint", stops[0]))
    for command in scenario.program:
        if not command.startswith("STEP_FRAME"):
            plan.append(("send", command))
            continue
        remaining = int(command.split()[1])
        while remaining:
            next_stop = min((f for f in stops if f > frames), default=None)
            size = min(remaining, chunk)
            if next_stop is not None:
                size = min(size, next_stop - frames)
            plan.append(("step", size))
            frames += size
            remaining -= size
            if frames in stops:
                plan.append(("checkpoint", stops[frames]))
    return plan


def read_ram(session: Session, cue: RamCue) -> tuple[str | None, str | None]:
    reply = session.send(f"READ_CORE_MEMORY {cue.address:x} {cue.length}")
    if not reply.ok:
        raise session.fail(reply, "timeout", f"READ_CORE_MEMORY {cue.name}")
    line = next((l for l in reversed(reply.stdout.splitlines()) if l.startswith("READ_CORE_MEMORY")), "")
    fields = line.split()
    if len(fields) < 3 or fields[2] == "-1":
        return None, line or "no reply"
    value = "".join(fields[2:]).lower()
    if not re.fullmatch(r"[0-9a-f]*", value) or len(value) != 2 * cue.length:
        return None, f"unexpected reply: {line}"
    return value, None


def take_checkpoint(session: Session, cp: Checkpoint, out: Path) -> dict[str, Any]:
    observed: dict[str, Any] = {"after_frames": cp.after_frames, "ram": {}, "ram_errors": {},
                                "capture_path": None, "capture_sha256": None, "uniform_black": None}
    for cue in cp.ram:
        value, error = read_ram(session, cue)
        observed["ram"][cue.name] = value
        if error:
            observed["ram_errors"][cue.name] = error
    if cp.capture:
        reply = session.call("screenshot", "--timeout-seconds", str(CAPTURE_WAIT_SECONDS),
                             timeout=CAPTURE_WAIT_SECONDS + 30)
        if not reply.ok:
            raise session.fail(reply, "timeout", f"screenshot at {cp.after_frames}")
        paths = reply.stdout.strip().splitlines()
        if not paths:
            raise RunFailure("capture-failed", f"screenshot at {cp.after_frames}: empty reply")
        capture = Path(paths[-1])
        if not capture.is_file():
            raise RunFailure("capture-failed", f"screenshot at {cp.after_frames}: missing file {capture}")
        warnings = session.bundle / "logs" / "capture.warnings.log"
        observed["capture_path"] = os.path.relpath(capture, out)
        observed["capture_sha256"] = sha256_file(capture)
        observed["uniform_black"] = warnings.is_file() and str(capture) in warnings.read_text()
    return observed


def end_state_sha(session: Session) -> str:
    reply = session.call("save-slot", "--slot", str(END_SLOT), timeout=90)
    if not reply.ok:
        raise session.fail(reply, "timeout", "save-slot")
    saved = [p for p in (session.bundle / "states").rglob(f"*.state{END_SLOT}") if p.is_file()]
    if not saved:
        raise RunFailure("timeout", f"save-slot {END_SLOT} produced no .state{END_SLOT} file")
    body = unwrap(max(saved, key=lambda p: p.stat().st_mtime_ns).read_bytes())
    if body[:8] != STATE_MAGIC:
        raise RunFailure("timeout", "saved end state is not an M64+SAVE body")
    return sha256_bytes(body)


@dataclass(frozen=True)
class Inputs:
    rom: Path
    state: Path | None
    savefile: Path | None


def resolve_inputs(scenario: Scenario, ctx: RunContext, stage_dir: Path) -> Inputs:
    rom = resolve_rom(scenario, ctx)
    blobs = ctx.args.blobs
    state = (resolve_blob(blobs, "states", scenario.start["state_sha256"], ".state", stage_dir)
             if scenario.start["kind"] == "state" else None)
    srm_sha = scenario.start.get("savefile_sha256")
    savefile = resolve_blob(blobs, "savefiles", srm_sha, ".srm", stage_dir) if srm_sha else None
    return Inputs(rom, state, savefile)


# Variables the runner strips from the inherited environment; the rest reach the adapter.
def stripped(name: str) -> bool:
    return name.startswith(("PARALLEL_RDP_", "RDP_")) or name in ("PARALLEL_N64_CPUCORE_OVERRIDE", ACCURATE_TIMING_ENV)


def runs_accurate_timing(declaration: profiles.Declaration) -> bool:
    """Whether the session turns accurate timing on: its own condition, last in the name."""
    return declaration.core_options.get(ACCURATE_TIMING_KEY) == "enabled"


def session_declaration(args: argparse.Namespace, defaults: dict[str, Any] | None = None) -> profiles.Declaration:
    """Everything a session sets, with reasons: the option profile plus the runner's own axes.

    Callers that build their own namespace (the sweep) may pass a finished
    `option_declaration`; conformance passes its engine and RSP as --env.
    `defaults` are the core's own (RunContext.core_defaults).
    """
    given = getattr(args, "option_declaration", None)
    declaration = given if given is not None else profile_declaration(args)
    if given is None:
        declaration.pin_paks((defaults or {}).get("values", {}))
    if HIRES_LOAD_ENV not in declaration.env:
        # Every session loads replacements synchronously, whatever the core's
        # default (async since ADR-0029's 2026-12-16 amendment): a capture must
        # not depend on how fast the loader's worker ran. It is set in off mode
        # too, so no session of any mode can run the default by accident. An
        # async run is an explicit --env override, and so its own condition;
        # the hires.load_policy gate checks that the core ran what was asked.
        declaration.add_axis("env", HIRES_LOAD_ENV, "sync",
                             "the runner loads hi-res replacements synchronously in every session, so a capture "
                             "never depends on loader speed (ADR-0029 amendment)", "axis:hires-load")
    return declaration


def profile_declaration(args: argparse.Namespace) -> profiles.Declaration:
    """The option profile plus the caller's --env overrides, the scale and the budget."""
    declaration = profiles.resolve(getattr(args, "option_profile", None))
    inherited = {k: v for k, v in os.environ.items() if k in profiles.ADAPTER_OPTION_ENV and not stripped(k)}
    profiles.adapter_env_entries(declaration, inherited, "inherited")
    explicit = getattr(args, "env", {}) or {}
    profiles.adapter_env_entries(declaration, explicit, "--env")
    for name, value in explicit.items():
        if name not in profiles.ADAPTER_OPTION_ENV:
            declaration.put(profiles.Entry("env", name, value, "explicit --env from the caller (part of the condition)",
                                           f"--env:{name}"))
    scale = getattr(args, "upscaling", None)
    if scale:
        declaration.add_axis("core-option", profiles.UPSCALING_KEY, scale,
                             "runtime-class scale (--upscaling or the -Nx suffix)", "axis:scale")
    budget = getattr(args, "hires_budget_mb", None)
    if args.mode == "on" and budget is not None:
        declaration.put(profiles.Entry("env", profiles.BUDGET_ENV, str(budget), "explicit --hires-budget-mb",
                                       "--hires-budget-mb"))
    declaration.pin_presentation()
    return declaration


def stage_system_pack(pack: Path, rom: Path, bundle: Path) -> Path:
    """Link the pack where the shipped core looks for it: system/parallel-n64/hires/<ident>/."""
    from hires_pack_install import hires_game_ident, read_rom_header  # the pack tooling, only when needed
    try:
        ident = hires_game_ident(read_rom_header(rom))
    except ValueError as error:
        raise RunFailure("not-run", f"ROM {rom.name}: {error}") from error
    if not ident:
        raise RunFailure("not-run", f"ROM {rom.name} has no hi-res ident; the system-directory lookup cannot find a pack")
    target = bundle / "system" / "parallel-n64" / "hires" / ident / pack.name
    target.parent.mkdir(parents=True, exist_ok=True)
    target.unlink(missing_ok=True)
    target.symlink_to(pack.resolve())
    return target


def options_gate(ctx: RunContext, declaration: profiles.Declaration, bundle: Path, log_text: str) -> dict[str, Any]:
    """The record's options block, with the gate under "gate".

    A caller that points the frontend at its own options file (the sweep) names
    it as `core_options_file`, with its launch copy beside it.
    """
    if getattr(ctx.args, "no_option_check", False):
        return {"profile": declaration.profile, "declaration_sha256": declaration.to_json()["sha256"],
                "gate": gate("options", "skip", "the caller turned the option check off")}
    written = Path(getattr(ctx.args, "core_options_file", None) or bundle / "core-options.opt")
    launch = written.with_name("core-options.launch.opt")
    written_back = None
    if written.is_file() and (not launch.is_file() or written.read_bytes() != launch.read_bytes()):
        written_back = profiles.parse_opt(written.read_text(errors="replace"))
    result, block = profiles.check(declaration, ctx.core_defaults(), log_text, written_back, bundle)
    frontend = bundle / "retroarch.effective.cfg"
    if frontend.is_file():
        block["frontend_effective"] = "retroarch.effective.cfg"
    return {**block, "gate": result}


def execute(scenario: Scenario, ctx: RunContext, session: Session, record: dict[str, Any],
            inputs: Inputs, stage_dir: Path, declaration: profiles.Declaration) -> None:
    args = ctx.args
    # The declared core options, in the order the adapters write them.
    template = stage_dir / "core-options.template.opt"
    template.write_text(profiles.render_opt(declaration.core_options))
    start = ["--rom", str(inputs.rom), "--core", str(args.core), "--mode", args.mode,
             "--retroarch-bin", str(args.retroarch_bin), "--base-config", str(args.base_config),
             "--ttl-seconds", str(args.ttl or max(600, 180 + scenario.total_frames // 10)),
             "--core-options-template", str(template), "--start-paused"]
    if declaration.pack_delivery == "system-directory" and record.get("pack_sha256"):
        record["pack_staged"] = os.path.relpath(stage_system_pack(ctx.pack_for(scenario), inputs.rom, session.bundle),
                                                session.bundle)
    # Frontend notifications must not contaminate captures in either mode.
    extra_config = stage_dir / "capture.cfg"
    extra_config.write_text((args.extra_append_config.read_text() if args.extra_append_config else "")
                            + '\nvideo_font_enable = "false"\nmenu_enable_widgets = "false"\n'
                            # Frames are stepped, so audio sync only throttles the session.
                            + ('audio_sync = "false"\n' if session.transport == "direct" else ""))
    start += ["--extra-append-config", str(extra_config)]
    if inputs.state:
        # The adapter copies a "ParaLLEish" source into the core's sorted
        # state directory; RetroArch names slots after the content basename.
        state_dir = stage_dir / CORE_STATE_DIR
        state_dir.mkdir(parents=True)
        shutil.copyfile(inputs.state, state_dir / f"{inputs.rom.stem}.state{START_SLOT}")
        start += ["--state-source", str(state_dir)]
    if inputs.savefile:
        start += ["--savefile-source", str(inputs.savefile)]

    reply = session.call("start", *start, timeout=180)
    if not reply.ok:
        raise RunFailure("nonzero", f"start: {reply.describe()}")
    status = session.status()
    if not status:
        raise RunFailure("timeout", "no GET_STATUS reply after start")
    frame = status[1]
    if scenario.start["kind"] == "state":
        # IL-19: the paused load needs one presented core frame first.
        session.step(1, frame + 1)
        reply = session.call("load-slot", "--slot", str(START_SLOT), "--paused", timeout=60)
        if not reply.ok:
            raise RunFailure("load-failed", f"load-slot: {reply.describe()}")
        record["load"] = "ok"
        status = session.status()
        if not status or status[0] != "PAUSED":
            raise RunFailure("timeout", f"not paused after load (status {status})")
        frame = status[1]

    base = frame
    for kind, item in step_plan(scenario, args.step_chunk):
        if kind == "send":
            reply = session.send(item)
            if not reply.ok:
                raise session.fail(reply, "timeout", item)
        elif kind == "step":
            frame += item
            session.step(item, frame)
            record["frames_run"] = frame - base
        else:
            record["checkpoints"].append(take_checkpoint(session, item, ctx.out))
    if scenario.save_end:
        record["end_state_sha256"] = end_state_sha(session)
        reply = session.send("SAVE_FILES", timeout=30)
        if not reply.ok or "[SRAM] Saved successfully to" not in reply.stdout:
            raise RunFailure("savefile-failed", "SAVE_FILES did not acknowledge flushed save memory")
        saves = list((session.bundle / "savefiles").rglob(f"{inputs.rom.stem}.srm"))
        if len(saves) == 1:
            record["end_savefile_sha256"] = sha256_file(saves[0])
        elif scenario.start.get("savefile_sha256"):
            raise RunFailure("savefile-failed", "no unambiguous end savefile")


def run_scenario(scenario: Scenario, ctx: RunContext) -> dict[str, Any]:
    args = ctx.args
    # One bundle per condition, so runs of another runtime class in the same
    # output directory never replace the evidence an earlier record points to.
    declaration = session_declaration(args, ctx.core_defaults())
    runtime_slug = re.sub(r"[^A-Za-z0-9._-]+", "_", args.runtime_class)
    budget = budget_mb(declaration)
    if args.mode == "on" and budget is not None and budget != 8192:
        runtime_slug += f"__hires-budget-{budget}mb"
    for tag in declaration.conditions:
        runtime_slug += f"__{tag}"
    if getattr(args, "env", {}):
        runtime_slug += "__env-" + sha256_bytes(json.dumps(args.env, sort_keys=True).encode())
    accurate = runs_accurate_timing(declaration)
    if accurate:
        runtime_slug += "__accurate-timing"
    bundle = ctx.out / "bundles" / f"{scenario.id}__{args.mode}__{runtime_slug}"
    archive_bundle(bundle)
    (bundle / "logs").mkdir(parents=True)
    (bundle / "option-declaration.json").write_text(json.dumps(declaration.to_json(), indent=1) + "\n")
    env = {key: value for key, value in os.environ.items() if not stripped(key)}
    # The declaration's switches: sync hi-res loading in every session (the
    # runner's own axis, see session_declaration) and the profile's
    # (hires-gating: sync shader compile and a fixed budget, so gating captures
    # depend on neither worker speed nor GPU heap). An explicit --env override
    # replaces one and is its own condition.
    env.update(declaration.env)
    pack = ctx.pack_for(scenario)
    pack_sha = ctx.pack_sha(pack) if pack else None
    for key in ("PARALLEL_RDP_HIRES_CACHE_PATH", "PARALLEL_RDP_HIRES_CACHE_SHA256"):
        env.pop(key, None)
    if pack:
        if declaration.pack_delivery == "env-path":
            env["PARALLEL_RDP_HIRES_CACHE_PATH"] = str(pack)
            env["PARALLEL_RDP_HIRES_CACHE_SHA256"] = pack_sha or ""
        env["PARALLEL_RDP_HIRES_SUMMARY_INTERVAL_FRAMES"] = str(args.hires_summary_interval)
    # The scale reaches the core through the profile's options file; it is
    # recorded so the upscaling gate can compare it with the core's report.
    requested_scale = getattr(args, "upscaling", None)
    # Coverage counting changes no pixel or machine state, so it is not part
    # of the condition: a covered run pairs and resumes with an uncovered one.
    coverage = getattr(args, "rdp_coverage", False)
    if coverage:
        env["PARALLEL_RDP_COVERAGE"] = str(bundle / RDP_COVERAGE_FILE)
        env["PARALLEL_RDP_COVERAGE_INTERVAL_FRAMES"] = str(args.rdp_coverage_interval)
    # Nor does recording the sound.
    record_audio = getattr(args, "record_audio", False)
    if record_audio:
        env["PARALLEL_N64_AUDIO_RECORD"] = "enabled"
    env.update(getattr(args, "env", {}))
    # Callers that build their own namespace (conformance, sweep, benchmark)
    # keep the adapter transport unless they ask for another.
    session = SESSIONS[getattr(args, "transport", "adapter")](ctx.adapter, bundle, env)

    record: dict[str, Any] = {
        "scenario": scenario.id, "condition": ctx.condition, "mode": args.mode,
        "transport": session.transport,
        "env": getattr(args, "env", {}),
        "renderer_change": getattr(args, "renderer_change", False),
        "runtime_class": args.runtime_class, **ctx.identities, "pack_sha256": pack_sha,
        "option_profile": declaration.profile, "options": None, "pack_staged": None,
        "rom_sha256": scenario.rom_sha256,
        "scenario_file": str(scenario.path), "bundle": os.path.relpath(bundle, ctx.out),
        "start_kind": scenario.start["kind"], "started": utc_now(), "ended": None,
        "exit_class": "clean", "error": None, "load": None, "frames_run": 0,
        "wall_seconds": None, "fps": None, "checkpoints": [], "end_state_sha256": None, "end_savefile_sha256": None,
        "hires": None, "renderer_failures": [], "orphans": [], "gates": [], "log_flags": [],
        "upscaling": {"requested": requested_scale, "core": None},
        # The wait policy the session asked for and the one the core reported.
        "hires_load": {"requested": env[HIRES_LOAD_ENV], "core": None},
        "rdp_coverage": RDP_COVERAGE_FILE if coverage else None,
        "audio": AUDIO_FILE if record_audio else None,
        "accurate_timing": {"requested": True, "core": None} if accurate else None,
    }
    flags: set[str] = set()
    started = time.monotonic()
    stage_dir = Path(tempfile.mkdtemp(prefix="regression-stage-"))
    launched = False
    try:
        inputs = resolve_inputs(scenario, ctx, stage_dir)
        launched = True
        execute(scenario, ctx, session, record, inputs, stage_dir, declaration)
    except (OSError, ValueError, EOFError, zlib.error, struct.error) as failure:
        record["exit_class"] = "artifact-failed"
        record["error"] = str(failure)
    except RunFailure as failure:
        record["exit_class"] = failure.exit_class
        record["error"] = str(failure)
        if failure.exit_class == "load-failed":
            record["load"] = "failed"
    finally:
        shutil.rmtree(stage_dir, ignore_errors=True)
        if launched:
            stop = session.call("stop", timeout=60)
            if "QUIT timed out" in stop.stdout or stop.timed_out:
                flags.add("quit-timeout")
                if record["exit_class"] == "clean":
                    record["exit_class"] = "forced"
            elif not stop.ok:
                flags.add("stop-failed")
                if record["exit_class"] == "clean":
                    record["exit_class"] = "nonzero"
                    record["error"] = f"stop: {stop.describe()}"
            reaped, remaining = reap_survivors(bundle, args.orphan_grace)
            record["orphans"] = reaped
            if reaped:
                flags.add("orphan-reaped")
                if record["exit_class"] in ("clean", "forced"):
                    record["exit_class"] = "orphan-reaped"
            if remaining:
                flags.add("orphan-survived")
                record["orphans_remaining"] = remaining
        if record["pack_staged"]:
            # A link to a multi-gigabyte pack must not be copied when the bundle is published.
            (bundle / record["pack_staged"]).unlink(missing_ok=True)

    record["ended"] = utc_now()
    record["wall_seconds"] = round(time.monotonic() - started, 3)
    if session.step_seconds > 0 and record["frames_run"]:
        record["fps"] = round(record["frames_run"] / session.step_seconds, 2)

    log_path = bundle / "logs" / "retroarch.log"
    log_text = log_path.read_text(errors="replace") if log_path.is_file() else ""
    if launched:
        record["upscaling"]["core"] = parse_upscaling(log_text)
        if record["accurate_timing"]:
            record["accurate_timing"]["core"] = ACCURATE_TIMING_LINE in log_text
        record["hires"] = parse_hires(log_text)
        record["hires_load"]["core"] = (record["hires"]["residency"] or {}).get("mode")
        record["options"] = options_gate(ctx, declaration, bundle, log_text)
        if record["hires"]["cache_load_failed"]:
            flags.add("hires-cache-load-failed")
        if args.mode == "on" and not record["hires"]["summary_count"]:
            flags.add("hires-summary-missing")
    if STATE_LOAD_FAILED in log_text:
        flags.add("state-load-failed")
        # The refusal can reach the log after the adapter has reported the load.
        # Such a run went on from power-on. A retry that worked logs another load.
        if record["load"] == "ok" and log_text.rfind(STATE_LOAD_FAILED) > log_text.rfind(STATE_LOADING):
            record["load"] = "failed"
            if record["exit_class"] in ("clean", "forced", "orphan-reaped"):
                record["exit_class"] = "load-failed"
                record["error"] = "the core refused the state; the run went on without it"
    record["renderer_failures"] = renderer_failures(log_text)
    if record["renderer_failures"]:
        flags.add("renderer-failure")
        # The session rendered less than the content asked for. A run that only
        # failed to shut down (its flags say how) becomes a renderer failure;
        # a run that failed before its end keeps that class.
        if record["exit_class"] in ("clean", "forced", "orphan-reaped"):
            record["exit_class"] = "renderer-failure"
            record["error"] = describe_renderer_failures(record["renderer_failures"])
    end_reason = bundle / "logs" / "session.end-reason"
    if end_reason.is_file() and "ttl" in end_reason.read_text():
        flags.add("ttl-expired")
    if any(cp.get("uniform_black") for cp in record["checkpoints"]):
        flags.add("uniform-black-capture")
    record["log_flags"] = sorted(flags)
    return record


# --------------------------------------------------------------------------
# Expectations and gates


def archive_bundle(bundle: Path) -> None:
    if bundle.exists():
        bundle.rename(bundle.with_name(f"{bundle.name}.interrupted-{time.time_ns()}"))


def run_with_local_bundle(scenario: Scenario, ctx: RunContext, local_root: Path) -> dict[str, Any]:
    """Keep the live session local and publish its bundle before writing the result."""
    scratch = Path(tempfile.mkdtemp(prefix="regression-", dir=local_root))
    try:
        record = run_scenario(scenario, replace(ctx, out=scratch))
        if "orphan-survived" in record["log_flags"]:
            raise OSError("a frontend process survived reaping")
        bundle = ctx.out / record["bundle"]
        bundle.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".publish-", dir=bundle.parent) as staging:
            copy = Path(staging) / bundle.name
            shutil.copytree(scratch / record["bundle"], copy, symlinks=True,
                            ignore=shutil.ignore_patterns("retroarch.stdin"))
            archive_bundle(bundle)
            copy.rename(bundle)
    except OSError as err:
        raise OSError(f"{err}; local bundle retained in {scratch}") from err
    try:
        shutil.rmtree(scratch)
    except OSError as err:
        print(f"[regression] could not remove published scratch {scratch}: {err}", file=sys.stderr)
    return record


def load_expectation(scenario: Scenario, ctx: RunContext) -> tuple[dict[str, Any], str | None]:
    """Sibling expectation files (explicit golden runs) override embedded `expect`."""
    if ctx.args.expectations:
        path = ctx.args.expectations / f"{scenario.id}.expect.json"
        if path.is_file():
            entry = (json.loads(path.read_text()).get("conditions") or {}).get(ctx.condition)
            if entry:
                return entry, str(path)
    entry = (scenario.data.get("expect") or {}).get(ctx.condition)
    return (entry, "scenario") if entry else ({}, None)


def budget_mb(declaration: profiles.Declaration) -> int | None:
    """The declared hi-res budget in MiB, or None when the core derives it (shipped)."""
    value = declaration.env.get(profiles.BUDGET_ENV)
    return int(value) if value is not None else None


def gate(name: str, status: str, detail: str = "") -> dict[str, str]:
    return {"name": name, "status": status, "detail": detail}


def compare(name: str, observed: str | None, expected: str | None, on_mismatch: str = "fail") -> dict[str, str]:
    if expected is None:
        return gate(name, "skip", "no expectation")
    if observed is None:
        return gate(name, "fail", f"not observed; expected {expected}")
    if observed == expected:
        return gate(name, "pass")
    return gate(name, on_mismatch, f"observed {observed}, expected {expected}")


def on_core(result: dict[str, Any], expected: dict[str, Any], record: dict[str, Any]) -> dict[str, Any]:
    """Mark a failed state gate whose expectation was recorded on another core.

    State bytes are exact only on the core that recorded them (ADR-0019), so
    such a failure says the expectation is stale for this core, not that this
    core regressed; outcome() reports it as `other-core`.
    """
    recorded, running = expected.get("core_sha256"), record.get("core_sha256")
    if result["status"] == "fail" and recorded and running and recorded != running:
        result["core_mismatch"] = {"expectation_core_sha256": recorded, "core_sha256": running}
        result["detail"] += (f"; expectation recorded on core {recorded}, run on core {running}: "
                             "re-record or justify")
    return result


def liveness(record: dict[str, Any], expected: dict[str, Any]) -> dict[str, str]:
    """Detect frozen tails and newly black captures without decoding PNGs.

    Older expectations lack uniform_black; unknown blackness is not evidence
    that the reference was nonblack. Static reference tails are legitimate.
    """
    references = expected.get("checkpoints") or {}
    pairs = []
    checked_black = False
    for seen in sorted(record["checkpoints"], key=lambda cp: cp["after_frames"]):
        frame = seen["after_frames"]
        want = references.get(str(frame)) or {}
        reference = want.get("reference_capture_sha256") or want.get("capture_sha256")
        observed = seen.get("capture_sha256")
        if not reference or not observed:
            continue
        pairs.append((frame, observed, reference))
        if isinstance(want.get("uniform_black"), bool) and isinstance(seen.get("uniform_black"), bool):
            checked_black = True
            if seen["uniform_black"] and not want["uniform_black"]:
                return gate("liveness", "fail", f"newly uniform black at {frame}")
    for index in range(len(pairs) - 1):
        tail = pairs[index:]
        if len({seen for _, seen, _ in tail}) == 1 and len({want for _, _, want in tail}) > 1:
            return gate("liveness", "fail", f"static tail from {tail[0][0]} where reference changed")
    if len(pairs) >= 2 or checked_black:
        return gate("liveness", "pass")
    return gate("liveness", "skip", "insufficient reference captures or blackness flags")


def evaluate(scenario: Scenario, record: dict[str, Any], expected: dict[str, Any], mode: str,
             renderer_change: bool = False) -> list[dict[str, str]]:
    gates = [gate("exit", "pass" if record["exit_class"] == "clean" else "fail",
                  "" if record["exit_class"] == "clean" else f"{record['exit_class']}: {record['error'] or ''}".strip())]
    if scenario.start["kind"] == "state":
        load = record["load"]
        gates.append(gate("load", {"ok": "pass", "failed": "fail"}.get(load, "skip"),
                          {"ok": "", "failed": record["error"] or ""}.get(load, "not reached")))
    if record.get("options"):
        gates.append(dict(record["options"]["gate"]))
    scale = record.get("upscaling")
    if scale and scale["requested"]:
        if scale["core"] is None:
            gates.append(gate("upscaling", "fail" if record["exit_class"] == "clean" else "skip",
                              f"core did not report its scale; requested {scale['requested']}"))
        else:
            gates.append(gate("upscaling", "pass" if scale["core"] == scale["requested"] else "fail",
                              f"requested {scale['requested']}, core {scale['core']}"))
    # A run of the accurate-timing condition must show the core applied the
    # option, or its goldens would record the default machine.
    timing = record.get("accurate_timing")
    if timing:
        if timing["core"] is None:
            gates.append(gate("accurate_timing", "fail" if record["exit_class"] == "clean" else "skip",
                              "no core log to read"))
        else:
            gates.append(gate("accurate_timing", "pass" if timing["core"] else "fail",
                              "" if timing["core"] else "core did not log the accurate-timing option"))
    observed_by_frame = {cp["after_frames"]: cp for cp in record["checkpoints"]}
    expected_cps = expected.get("checkpoints") or {}
    gates.append(liveness(record, expected))
    for cp in scenario.checkpoints:
        seen = observed_by_frame.get(cp.after_frames)
        want = expected_cps.get(str(cp.after_frames)) or {}
        for cue in cp.ram:
            name = f"ram@{cp.after_frames}:{cue.name}"
            if seen is None:
                gates.append(gate(name, "skip", "not reached"))
            elif cue.name in seen["ram_errors"]:
                gates.append(gate(name, "fail", f"read failed: {seen['ram_errors'][cue.name]}"))
            else:
                gates.append(compare(name, seen["ram"].get(cue.name), (want.get("ram") or {}).get(cue.name)))
        if cp.capture:
            name = f"capture@{cp.after_frames}"
            if seen is None:
                gates.append(gate(name, "skip", "not reached"))
            elif mode == "off":
                gates.append(compare(name, seen["capture_sha256"], want.get("capture_sha256")))
            else:
                # Declared renderer changes require visual review of changed output.
                reference = want.get("reference_capture_sha256") or want.get("capture_sha256")
                gates.append(compare(name, seen["capture_sha256"], reference, on_mismatch="review" if renderer_change else "fail"))
    if scenario.save_end:
        # Both modes are deterministic, so the end state gates in each (ADR-0019, ADR-0020).
        gates.append(on_core(compare("end_state", record["end_state_sha256"], expected.get("end_state_sha256")),
                             expected, record))
    if expected.get("end_savefile_sha256"):
        gates.append(on_core(compare("end_savefile", record.get("end_savefile_sha256"),
                                     expected["end_savefile_sha256"]), expected, record))
    if mode == "on" and expected.get("pack_sha256"):
        # Goldens recorded with another pack describe different replacement content.
        gates.append(compare("pack", record["pack_sha256"], expected["pack_sha256"], on_mismatch="review"))
    hires = record["hires"]
    if hires is not None:
        if mode == "on":
            residency = hires.get("residency") or {}
            bounded = (residency.get("budget", 0) > 0
                       and residency.get("resident_bytes", -1) >= 0
                       and residency["resident_bytes"] <= residency["budget"])
            gates.append(gate("hires.residency", "pass" if bounded else "fail",
                              f"mode={residency.get('mode')} resident_bytes={residency.get('resident_bytes')} "
                              f"budget={residency.get('budget')}"))
            # A core that reports no policy predates the loader's wait policies.
            load = record.get("hires_load") or {}
            ran = load.get("core")
            gates.append(gate("hires.load_policy",
                              "skip" if ran is None else "pass" if ran == load.get("requested") else "fail",
                              f"requested={load.get('requested')} core={ran}"))
            loaded = not hires["cache_load_failed"] and hires["provider"] == "on"
            gates.append(gate("hires.provider", "pass" if loaded else "fail",
                              "" if loaded else ("cache load failed" if hires["cache_load_failed"]
                                                 else f"no provider=on summary (provider {hires['provider']})")))
            entries = hires["entries"]
            gates.append(gate("hires.entries", "pass" if (entries or 0) >= 1 else "fail", f"entries={entries}"))
            # A replacement is served when any lookup path binds a resident
            # image to a tile: texture-load lookups (hits), the draw-time
            # re-key (compat_draw_hits) or the Jabo MD5 lane. Residency
            # uploads are excluded; they count admissions, not bindings.
            jabo = hires.get("jabo") or {}
            served = (hires["hits"] or 0) + (hires["draw_hits"] or 0) + jabo.get("hits", 0)
            looked_up = served + (hires["misses"] or 0) + jabo.get("misses", 0)
            detail = f"hits={hires['hits']} draw_hits={hires['draw_hits']} misses={hires['misses']}"
            if jabo:
                detail += f" jabo_hits={jabo['hits']} jabo_misses={jabo['misses']}"
            gates.append(gate("hires.served", "pass" if served >= 1 else "skip" if looked_up == 0 else "fail",
                              detail if looked_up else "no texture lookups"))
        else:
            active = hires["provider"] == "on"
            gates.append(gate("hires.inert", "fail" if active else "pass",
                              "provider=on in a feature-off session" if active else ""))
    return gates


def expectation_entry(scenario: Scenario, record: dict[str, Any], mode: str) -> dict[str, Any]:
    capture_key = "capture_sha256" if mode == "off" else "reference_capture_sha256"
    checkpoints = {}
    for cp in record["checkpoints"]:
        entry: dict[str, Any] = {}
        if cp["ram"]:
            entry["ram"] = dict(cp["ram"])
        if cp["capture_sha256"]:
            entry[capture_key] = cp["capture_sha256"]
            entry["uniform_black"] = cp["uniform_black"]
        checkpoints[str(cp["after_frames"])] = entry
    entry = {
        "recorded": record["ended"],
        "core_sha256": record["core_sha256"],
        "frontend_sha256": record["frontend_sha256"],
        "rom_sha256": record["rom_sha256"],
        "pack_sha256": record["pack_sha256"],
        "hires_budget_mb": record["hires_budget_mb"],
        "checkpoints": checkpoints,
    }
    if scenario.save_end:
        entry["end_state_sha256"] = record["end_state_sha256"]
        entry["end_savefile_sha256"] = record.get("end_savefile_sha256")
    return entry


def record_expectation(scenario: Scenario, record: dict[str, Any], ctx: RunContext) -> str:
    complete = record["exit_class"] == "clean" and not any(
        cp["ram_errors"] for cp in record["checkpoints"])
    complete = complete and not any(g["status"] == "fail" for g in record["gates"])
    if not complete:
        return "not recorded: run was not clean"
    path = ctx.out / "expectations" / f"{scenario.id}.expect.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    document = json.loads(path.read_text()) if path.is_file() else {
        "schema": EXPECT_SCHEMA, "scenario": scenario.id, "conditions": {}}
    document["conditions"][ctx.condition] = expectation_entry(scenario, record, ctx.args.mode)
    path.write_text(json.dumps(document, indent=2, sort_keys=True) + "\n")
    return os.path.relpath(path, ctx.out)


# --------------------------------------------------------------------------
# Results and report


def read_results(path: Path) -> list[dict[str, Any]]:
    if not path.is_file():
        return []
    return [json.loads(line) for line in path.read_text().splitlines() if line.strip()]


def latest_records(records: list[dict[str, Any]]) -> list[dict[str, Any]]:
    latest: dict[tuple[str, str], dict[str, Any]] = {}
    for rec in records:
        latest[(rec["scenario"], rec["condition"])] = rec
    return list(latest.values())


def outcome(rec: dict[str, Any]) -> str:
    statuses = {g["status"] for g in rec["gates"]}
    failing = [g for g in rec["gates"] if g["status"] == "fail"]
    if failing:
        # Only state gates against an expectation from another core: stale, not a regression on this core.
        return "other-core" if all(g.get("core_mismatch") for g in failing) else "fail"
    comparisons = [g for g in rec["gates"] if g["name"].startswith(("ram@", "capture@"))
                   or g["name"] in ("end_state", "end_savefile")]
    if not comparisons or all(g["status"] == "skip" for g in comparisons):
        return "no-coverage"
    return "review" if "review" in statuses else "pass"


def result_fails(record: dict[str, Any], strict: bool) -> bool:
    status = outcome(record)
    if strict and status == "no-coverage":
        diagnostic = (record.get("source_kind") == "play-finding" and
                      record.get("exit_class") == "clean" and record.get("expectation_source") is None)
        return not diagnostic
    return status in ("fail", "other-core")


def write_report(out: Path, records: list[dict[str, Any]]) -> None:
    lines = ["# Regression scenario report", ""]
    counts = {k: sum(outcome(r) == k for r in records) for k in ("pass", "review", "fail", "other-core")}
    lines += [f"Generated {utc_now()}. Scenarios: {len(records)}; pass {counts['pass']}, "
              f"review {counts['review']}, fail {counts['fail']}, other-core {counts['other-core']}.", ""]
    for rec in records[:1]:
        lines += [f"Core `{rec['core_sha256']}`, frontend `{rec['frontend_sha256']}`.", ""]
    packs = sorted({(rec["rom_sha256"], rec["pack_sha256"]) for rec in records if rec["pack_sha256"]})
    if packs:
        lines += ["Packs by ROM: " + ", ".join(f"`{rom[:12]}` → `{pack}`" for rom, pack in packs) + ".", ""]
    lines += ["## Summary", "", "| Scenario | Condition | Outcome | Exit | Frames | FPS | Gates (pass/fail/review/skip) |",
              "|---|---|---|---|---:|---:|---|"]
    for rec in records:
        tally = "/".join(str(sum(g["status"] == s for g in rec["gates"])) for s in ("pass", "fail", "review", "skip"))
        lines.append(f"| {rec['scenario']} | {rec['condition']} | {outcome(rec)} | {rec['exit_class']} | "
                     f"{rec['frames_run']} | {rec['fps'] if rec['fps'] is not None else '-'} | {tally} |")
    failures = [(r, g) for r in records for g in r["gates"] if g["status"] == "fail"]
    lines += ["", "## Failures", ""]
    lines += [f"- `{r['scenario']}` {r['condition']} **{g['name']}**: {g['detail']} (bundle `{r['bundle']}`)"
              for r, g in failures if outcome(r) == "fail"] or ["None."]
    lines += ["", "## Expectations recorded on another core", "",
              "State gates are exact only on the recording core. Re-record these on this core, or justify keeping the old core's values.", ""]
    lines += [f"- `{r['scenario']}` {r['condition']} **{g['name']}**: expectation recorded on core "
              f"`{g['core_mismatch']['expectation_core_sha256']}`, run on core `{g['core_mismatch']['core_sha256']}`: "
              f"re-record or justify (bundle `{r['bundle']}`)"
              for r, g in failures if outcome(r) == "other-core"] or ["None."]
    lines += ["", "## Review queue", "",
              "Changed hi-res-on captures require --renderer-change to enter visual review (ADR-0004).", ""]
    reviews = []
    for rec in records:
        by_frame = {str(cp["after_frames"]): cp for cp in rec["checkpoints"]}
        for g in rec["gates"]:
            if g["status"] == "review":
                frame = g["name"].partition("@")[2]
                path = (by_frame.get(frame) or {}).get("capture_path")
                reviews.append(f"- `{rec['scenario']}` {rec['condition']} {g['name']}: `{path}` ({g['detail']})")
    lines += reviews or ["None."]
    lines += ["", "## No coverage", ""]
    lines += [f"- `{r['scenario']}` {r['condition']}: no comparison expectations"
              for r in records if outcome(r) == "no-coverage"] or ["None."]
    flagged = [r for r in records if r["log_flags"]]
    lines += ["", "## Log flags", ""]
    lines += [f"- `{r['scenario']}` {r['condition']}: {', '.join(r['log_flags'])}" for r in flagged] or ["None."]
    timed = [r for r in records if r["fps"] is not None]
    if timed:
        lines += ["", "## Performance", "",
                  "Frames per second while stepping (reported, not gated).", "",
                  "| Scenario | Condition | Frames | Step FPS | Wall s |", "|---|---|---:|---:|---:|"]
        lines += [f"| {r['scenario']} | {r['condition']} | {r['frames_run']} | {r['fps']} | {r['wall_seconds']} |"
                  for r in timed]
    (out / "report.md").write_text("\n".join(lines) + "\n")


# --------------------------------------------------------------------------
# Entry point


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--scenarios", type=Path, nargs="+", required=True, help="scenario files or directories")
    parser.add_argument("--blobs", type=Path, help="blob store with states/, savefiles/ (raw or .gz), roms/")
    rom = parser.add_mutually_exclusive_group()
    rom.add_argument("--rom", type=Path, help="ROM for every scenario (sha must match)")
    rom.add_argument("--rom-map", type=Path, help="JSON object mapping ROM sha256 to a path")
    parser.add_argument("--core", type=Path, required=True)
    parser.add_argument("--retroarch-bin", type=Path, required=True)
    parser.add_argument("--base-config", type=Path, required=True)
    parser.add_argument("--extra-append-config", type=Path,
                        help="config loaded after the adapter's generated settings (e.g. capture profile)")
    parser.add_argument("--renderer-change", action="store_true",
                        help="review changed hi-res-on captures instead of failing")
    parser.add_argument("--mode", choices=("off", "on"), default="off")
    parser.add_argument("--hires-budget-mb", type=int,
                        help="hi-res memory budget in MiB for on-mode runs (default: the profile's; "
                             "hires-gating sets 8192, shipped derives it from the GPU heap)")
    parser.add_argument("--option-profile", metavar="NAME[+NAME...]",
                        help="option profile(s) from tools/regression/option_profiles.json (default: shipped); "
                             "--mode on needs one that enables hi-res, e.g. hires-gating")
    parser.add_argument("--core-defaults", type=Path, metavar="FILE",
                        help="the core's options as tools/sweep/core_info.py prints them "
                             "(default: query --core and cache under OUT/core-defaults)")
    packs = parser.add_mutually_exclusive_group()
    packs.add_argument("--pack", type=Path, help="hi-res .phrb package for every game (--mode on)")
    packs.add_argument("--pack-map", type=Path,
                       help="JSON object mapping ROM sha256 to that game's .phrb package (--mode on); "
                            "scenarios of unmapped games are not run")
    parser.add_argument("--runtime-class", required=True, help="caller-declared runtime class label")
    parser.add_argument("--upscaling", choices=UPSCALING_VALUES,
                        help="paraLLEl-RDP scale for every session (default: the runtime class's "
                             "-Nx suffix, else the profile's, else 1x); must agree with both")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--local-bundles", type=Path, metavar="DIR",
                        help="stage live bundles in local scratch DIR and publish to OUT after stop")
    parser.add_argument("--select", action="append", default=[],
                        help="id glob or tag=value[,value]; repeated filters must all match")
    parser.add_argument("--record-expectations", action="store_true",
                        help="write observed values to OUT/expectations/<id>.expect.json")
    parser.add_argument("--allow-missing-expectations", action="store_true",
                        help="allow scenarios without comparison expectations")
    parser.add_argument("--env", action="append", default=[], metavar="NAME=VALUE",
                        help="explicit session environment override (repeatable)")
    parser.add_argument("--expectations", type=Path, help="directory of <id>.expect.json files to gate against")
    parser.add_argument("--step-chunk", type=int, default=120, help="largest single STEP_FRAME (default 120)")
    parser.add_argument("--transport", choices=TRANSPORTS, default="direct",
                        help="direct (default): inputs, steps, status and RAM reads go straight to the "
                             "session FIFO, with audio sync off; adapter: one adapter process per command")
    parser.add_argument("--ttl", type=int, help="session TTL seconds (default scales with program length)")
    parser.add_argument("--resume", action="store_true", help="skip scenarios already recorded in OUT")
    parser.add_argument("--adapter", type=Path, default=DEFAULT_ADAPTER, help=argparse.SUPPRESS)
    parser.add_argument("--orphan-grace", type=float, default=3.0,
                        help="seconds to wait for bundle processes to exit after stop")
    parser.add_argument("--hires-summary-interval", type=int, default=600,
                        help="frames between periodic hi-res summaries where the core supports them")
    parser.add_argument("--accurate-timing", action="store_true",
                        help="turn on the core's accurate-timing option (appends the accurate-timing option "
                             "profile); a condition of its own")
    parser.add_argument("--rdp-coverage", action="store_true",
                        help=f"have the core write RDP feature coverage counters to <bundle>/{RDP_COVERAGE_FILE}")
    parser.add_argument("--record-audio", action="store_true",
                        help=f"have the core record the sound to <bundle>/{AUDIO_FILE}, about 20 MB a minute")
    parser.add_argument("--rdp-coverage-interval", type=int, default=600,
                        help="frames between periodic coverage snapshots, so a forced stop leaves counts")
    args = parser.parse_args(argv)
    overrides = {}
    for entry in args.env:
        name, sep, value = entry.partition("=")
        if not sep or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
            parser.error("--env requires NAME=VALUE")
        overrides[name] = value
    args.env = overrides
    if ACCURATE_TIMING_ENV in overrides:
        parser.error(f"--env {ACCURATE_TIMING_ENV}: use --accurate-timing, which names its condition")
    if args.accurate_timing and ACCURATE_TIMING_PROFILE not in (args.option_profile or "").split("+"):
        args.option_profile = f"{args.option_profile or profiles.DEFAULT_PROFILE}+{ACCURATE_TIMING_PROFILE}"
    label = RUNTIME_CLASS_SCALE_RE.search(args.runtime_class)
    label_scale = label.group(1) if label else None
    requested = {name: value for name, value in (("--upscaling", args.upscaling),
                                                 (f"--env {UPSCALING_ENV}", overrides.get(UPSCALING_ENV)),
                                                 ("--runtime-class", label_scale)) if value}
    try:
        profile = profiles.resolve(args.option_profile)
    except (profiles.ProfileError, OSError, ValueError) as error:
        parser.error(str(error))
    profile_scale = profile.core_options.get(profiles.UPSCALING_KEY)
    if profile_scale:
        requested[f"--option-profile {args.option_profile}"] = profile_scale
    if len(set(requested.values())) > 1:
        parser.error("conflicting scales: " + ", ".join(f"{name} {value}" for name, value in requested.items()))
    args.upscaling = next(iter(requested.values()), "1x")
    hires = profile.core_options.get(profiles.HIRES_KEY)
    if args.mode == "on" and hires != "enabled":
        parser.error(f"--mode on needs an option profile that enables hi-res (hires-gating for gating runs, "
                     f"hires-shipped for the shipped-config arm); {profile.profile} does not")
    if args.mode == "off" and hires == "enabled":
        parser.error(f"option profile {profile.profile} enables hi-res; use --mode on")
    if args.upscaling not in UPSCALING_VALUES:
        parser.error(f"unsupported scale {args.upscaling} (one of {', '.join(UPSCALING_VALUES)})")
    # Inherited PARALLEL_RDP_* variables are stripped from sessions; an
    # inherited scale that disagrees would otherwise be dropped silently.
    inherited = os.environ.get(UPSCALING_ENV)
    if inherited and inherited != args.upscaling:
        parser.error(f"inherited {UPSCALING_ENV}={inherited} disagrees with the requested scale "
                     f"{args.upscaling}; pass --upscaling or a matching --runtime-class")
    if args.step_chunk < 1:
        parser.error("--step-chunk must be positive")
    if args.hires_budget_mb is not None and args.hires_budget_mb < 1:
        parser.error("--hires-budget-mb must be positive")
    if args.rdp_coverage_interval < 0:
        parser.error("--rdp-coverage-interval must not be negative")
    if args.mode == "on" and not args.pack_map and (not args.pack or not args.pack.is_file()):
        parser.error("--mode on requires an existing --pack or a --pack-map")
    if args.mode != "on" and (args.pack or args.pack_map):
        parser.error("--pack and --pack-map apply only to --mode on")
    if "|" in str(args.out.resolve()):
        parser.error("--out must not contain '|'")
    if args.local_bundles is not None:
        args.local_bundles = args.local_bundles.resolve()
        if "|" in str(args.local_bundles):
            parser.error("--local-bundles must not contain '|'")
        if args.local_bundles.is_relative_to(args.out.resolve()):
            parser.error("--local-bundles must be outside --out")
    for name in ("core", "retroarch_bin", "base_config"):
        if not getattr(args, name).is_file():
            parser.error(f"--{name.replace('_', '-')} not found: {getattr(args, name)}")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        scenarios = load_scenarios(args.scenarios)
    except ScenarioError as err:
        print(f"[regression] {err}", file=sys.stderr)
        return 2
    selected = [s for s in scenarios if all(matches_filter(s, f) for f in args.select)]
    # A scenario may declare the modes it covers, e.g. feature-off only where its game's
    # pack replaces nothing in that section.
    excluded = [s for s in selected if args.mode not in s.modes]
    if excluded:
        print(f"[regression] {len(excluded)} scenario(s) declare no {args.mode}-mode coverage and are not run: "
              + ", ".join(s.id for s in excluded))
        selected = [s for s in selected if args.mode in s.modes]
    pack_map: dict[str, Path] = {}
    if args.pack_map:
        try:
            raw = json.loads(args.pack_map.read_text())
        except (OSError, ValueError) as err:
            print(f"[regression] unreadable --pack-map: {err}", file=sys.stderr)
            return 2
        if not isinstance(raw, dict) or not all(isinstance(v, str) and v for v in raw.values()):
            print("[regression] --pack-map must map ROM sha256 strings to pack path strings", file=sys.stderr)
            return 2
        pack_map = {sha: Path(path) for sha, path in raw.items()}
        missing = sorted(str(path) for path in pack_map.values() if not path.is_file())
        if missing:
            print(f"[regression] --pack-map packs not found: {', '.join(missing)}", file=sys.stderr)
            return 2
        unpacked = [s for s in selected if s.rom_sha256 not in pack_map]
        for rom_sha in sorted({s.rom_sha256 for s in unpacked}):
            count = sum(1 for s in unpacked if s.rom_sha256 == rom_sha)
            print(f"[regression] no pack mapped for ROM {rom_sha[:12]}: {count} scenario(s) not run")
        selected = [s for s in selected if s.rom_sha256 in pack_map]
    if not selected:
        print(f"[regression] selection matched zero scenarios after mode/pack filtering "
              f"(selectors={args.select or ['all']}, mode={args.mode}); refusing an empty run",
              file=sys.stderr)
        return 2
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    results_path = out / "results.jsonl"
    condition = f"{args.mode}:{args.runtime_class}"
    try:
        declaration = session_declaration(args)
    except profiles.ProfileError as err:
        print(f"[regression] {err}", file=sys.stderr)
        return 2
    budget = budget_mb(declaration)
    if args.mode == "on" and budget is not None and budget != 8192:
        condition += f":hires-budget-{budget}mb"
    for tag in declaration.conditions:
        condition += f":{tag}"
    if args.env:
        condition += ":env-" + sha256_bytes(json.dumps(args.env, sort_keys=True).encode())
    if runs_accurate_timing(declaration):
        condition += ":accurate-timing"
    done = {(r["scenario"], r["condition"]) for r in read_results(results_path)
            if r.get("renderer_change", False) == args.renderer_change} if args.resume else set()
    pending = [s for s in selected if (s.id, condition) not in done]
    print(f"[regression] {len(selected)} selected, {len(selected) - len(pending)} already recorded, "
          f"condition {condition}")

    adapter = args.adapter.resolve()
    ctx = RunContext(args=args, adapter=adapter, out=out, condition=condition, pack_map=pack_map, identities={
        "core_sha256": sha256_file(args.core),
        "frontend_sha256": sha256_file(args.retroarch_bin),
        "hires_budget_mb": budget if args.mode == "on" else None,
    })
    print(f"[regression] option profile {declaration.profile} "
          f"(declaration {declaration.to_json()['sha256'][:12]}): "
          + (", ".join(f"{k}={v}" for k, v in declaration.core_options.items()) or "no core option overrides"))
    if pending:
        doctor = subprocess.run([str(adapter), "doctor"], capture_output=True, text=True, check=False)
        if doctor.returncode != 0:
            print(f"[regression] host is not idle; refusing to start:\n{doctor.stdout}{doctor.stderr}",
                  file=sys.stderr)
            return 2

    if pending and args.local_bundles is not None:
        args.local_bundles.mkdir(parents=True, exist_ok=True)
    for scenario in pending:
        if args.local_bundles is None:
            record = run_scenario(scenario, ctx)
        else:
            try:
                record = run_with_local_bundle(scenario, ctx, args.local_bundles)
            except OSError as err:
                print(f"[regression] {scenario.id}: {err}", file=sys.stderr)
                return 2
        expected, source = load_expectation(scenario, ctx)
        record["source_kind"] = scenario.data.get("source", {}).get("kind")
        record["expectation_source"] = source
        record["expectation_core_sha256"] = expected.get("core_sha256")
        record["gates"] = evaluate(scenario, record, expected, args.mode, args.renderer_change)
        if args.record_expectations:
            record["expectation_recorded"] = record_expectation(scenario, record, ctx)
        with results_path.open("a") as results:
            results.write(json.dumps(record, sort_keys=True) + "\n")
        print(f"[regression] {scenario.id}: {outcome(record)} ({record['exit_class']})")
        if "orphan-survived" in record["log_flags"]:
            print("[regression] a frontend process survived reaping; stopping the run.", file=sys.stderr)
            break

    records = latest_records(read_results(results_path))
    write_report(out, records)
    strict = bool(args.expectations) and not args.allow_missing_expectations
    failed = any(result_fails(r, strict) for r in records)
    print(f"[regression] report: {out / 'report.md'}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
