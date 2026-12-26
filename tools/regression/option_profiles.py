#!/usr/bin/env python3
"""Option profiles: what a run declares, and the gate that proves it ran that way.

A run names a profile from option_profiles.json (or several joined by '+',
later ones overriding earlier ones key by key). Resolving it gives a
Declaration: every core option, environment switch and pack delivery the run
sets, each with the reason it differs from (or restates) what ships. Runners
add the entries their own axes need (a runtime-class scale, an RSP or engine
override from the caller) with a reason of their own, so nothing a session
sets goes undeclared.

The `options` gate compares three things:

* the declaration;
* what the core says it ran with: its `Core options [load i/n]:` log lines
  (libretro/core_options_log.h), with the written-back core options file as
  the fallback for cores older than that line;
* the reference defaults of the core binary under test (tools/sweep/core_info.py,
  first value of each option), cached by core sha256.

It fails on any undeclared difference from the defaults, on a declared value
the core did not apply, on a key the frontend did not supply, on an option
changed mid-session that was not declared live, and on environment switches
the core log shows without a declaration (or declares without the log
showing them, where the core logs them).

Command line (no emulator):
  option_profiles.py show PROFILE           resolved declaration as JSON
  option_profiles.py render PROFILE [--order runner]   the core options file
  option_profiles.py check --declaration D --log L --defaults F [--written-back OPT]
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterable

HERE = Path(__file__).resolve().parent
PROFILES_PATH = HERE / "option_profiles.json"
CORE_INFO = HERE.parent / "sweep" / "core_info.py"
SCHEMA = "n64-option-profile/1"
DECLARATION_SCHEMA = "n64-option-declaration/1"
DEFAULT_PROFILE = "shipped"
KINDS = ("core-option", "env", "pack")
PACK_DELIVERIES = ("env-path", "system-directory")
UPSCALING_KEY = "parallel-n64-parallel-rdp-upscaling"
HIRES_KEY = "parallel-n64-parallel-rdp-hirestex"
PAK_KEYS = tuple(f"parallel-n64-pak{port}" for port in range(1, 5))
BUDGET_ENV = "PARALLEL_RDP_HIRES_GPU_BUDGET_MB"
CACHE_PATH_ENV = "PARALLEL_RDP_HIRES_CACHE_PATH"

# The adapters' override variables and the core option each one sets. A runner
# that passes its own core options file turns them into declared entries.
ADAPTER_OPTION_ENV = {
    "PARALLEL_RDP_UPSCALING_OVERRIDE": UPSCALING_KEY,
    "PARALLEL_RDP_NATIVE_TEXRECT_OVERRIDE": "parallel-n64-parallel-rdp-native-tex-rect",
    "PARALLEL_RDP_HIRES_FILTER_OVERRIDE": "parallel-n64-parallel-rdp-hirestex-filter",
    "PARALLEL_N64_CPUCORE_OVERRIDE": "parallel-n64-cpucore",
    "PARALLEL_N64_RSPPLUGIN_OVERRIDE": "parallel-n64-rspplugin",
    "PARALLEL_RDP_HIRES_DUMP_OVERRIDE": "parallel-n64-parallel-rdp-hirestex-dump",
    "PARALLEL_N64_ACCURATE_TIMING_OVERRIDE": "parallel-n64-accurate-timing",
}

# Environment switches whose effect the core logs. An entry maps the variable
# to (pattern the log shows when it is set to `value`, pattern it shows when
# it is not set at all). `{value}` is replaced by the declared value.
ENV_EVIDENCE = {
    "PARALLEL_RDP_FORCE_SYNC_SHADER": (r"Overriding force sync shader = {value}\b", r"Overriding force sync shader"),
    BUDGET_ENV: (r"Hi-res memory budget: bytes=(\d+) basis=environment\b", r"basis=environment\b"),
    "PARALLEL_RDP_HIRES_LOAD": (r"Hi-res loading: policy={value}\b", None),
    "PARALLEL_RDP_UBERSHADER": (r"Overriding ubershader = ", r"Overriding ubershader = "),
    "PARALLEL_RDP_FORCE_GENERIC_SHADER": (r"Forcing generic rasterizer shader\.", r"Forcing generic rasterizer shader\."),
}
# Switches the core reads only when hi-res replacement is on: without it the
# log never shows them, so their evidence is checked on hi-res sessions only.
HIRES_ONLY_ENV = {"PARALLEL_RDP_HIRES_LOAD"}
# The development switches log "<name> (development switch)" when they act
# (libretro.c: main/device_time.h, r4300/cpu_time_model.h, ri/rdram_guard.h).
# No profile declares one; an fps arm that sets one declares it
# (run_benchmark.py --declared-env).
DEV_SWITCH_LINE = "(development switch)"
DEV_SWITCH_ENV = {"Device time": "PARALLEL_N64_DEVICE_TIME", "CPU time": "PARALLEL_N64_CPU_TIME",
                  "RDRAM guard": "PARALLEL_N64_RDRAM_GUARD"}

LOG_LINE_RE = re.compile(r"Core options \[(load|change) (\d+)/(\d+)\]: ?(.*)$")
LOG_ENTRY_RE = re.compile(r"(\S+?)=(\S*)\((frontend|fallback)\)")
CAPABILITY_PATH_RE = re.compile(r"Hi-res capability check: .* cache_path=(.*)\.$")
PACK_LOOKUP_RE = re.compile(r"Hi-res pack lookup: (override|system-directory)\b")
PACK_LOADED_RE = re.compile(r"Hi-res textures enabled \(path=(.*), filter=")


class ProfileError(ValueError):
    """A profile file, profile name or declaration that cannot be used."""


@dataclass(frozen=True)
class Entry:
    kind: str
    key: str
    value: str
    reason: str
    source: str
    live: bool = False

    def to_json(self) -> dict[str, Any]:
        out = {"kind": self.kind, "key": self.key, "value": self.value, "reason": self.reason, "source": self.source}
        if self.live:
            out["live"] = True
        return out


@dataclass
class Declaration:
    """The resolved entries of a profile spec plus whatever a runner adds.

    Entries are keyed by (kind, key); a later entry replaces an earlier one and
    the replaced one is kept in `replaced`, so the record says what moved.
    """
    profile: str
    entries: dict[tuple[str, str], Entry] = field(default_factory=dict)
    conditions: list[str] = field(default_factory=list)
    replaced: list[dict[str, Any]] = field(default_factory=list)

    def put(self, entry: Entry) -> None:
        if entry.kind not in KINDS:
            raise ProfileError(f"{entry.source}: unknown kind {entry.kind!r}")
        if not entry.reason.strip():
            raise ProfileError(f"{entry.source}: {entry.key} has no reason")
        if entry.kind == "pack" and (entry.key != "delivery" or entry.value not in PACK_DELIVERIES):
            raise ProfileError(f"{entry.source}: pack entries are delivery={'|'.join(PACK_DELIVERIES)}")
        old = self.entries.get((entry.kind, entry.key))
        if old and old.value != entry.value:
            self.replaced.append({**old.to_json(), "replaced_by": entry.source})
        self.entries[(entry.kind, entry.key)] = entry

    def add_axis(self, kind: str, key: str, value: str, reason: str, source: str) -> None:
        """A runner's own entry. It may restate a profile value, never contradict it."""
        old = self.entries.get((kind, key))
        if old and old.value != value:
            raise ProfileError(f"{source} sets {key}={value}, but profile {self.profile} declares {old.value} "
                               f"({old.source}); pick a profile that agrees")
        if not old:
            self.put(Entry(kind, key, value, reason, source))

    def pin_presentation(self) -> None:
        """Declare 1x and no hi-res replacement where nothing chose otherwise.

        What ships depends on the machine: the scale is picked by the kind of
        GPU, and an installed pack loads. A run that names neither must still
        be the same run on every host, so runners always write both.
        """
        for key, value in ((UPSCALING_KEY, "1x"), (HIRES_KEY, "disabled")):
            if ("core-option", key) not in self.entries:
                self.put(Entry("core-option", key, value, "the shipped default depends on the host (GPU kind, "
                               "installed packs); a run names it", "axis:presentation"))

    def pin_paks(self, values: dict[str, list[str]]) -> None:
        """Declare empty controllers where nothing chose otherwise.

        What ships plugs in what the game can use. The scenes are recorded
        without a pak. `values` is what each option of the core offers: 0.4.0
        and older call an empty slot `none`.
        """
        for key in PAK_KEYS:
            if key in values and ("core-option", key) not in self.entries:
                self.put(Entry("core-option", key, "none" if "none" in values[key] else "empty",
                               "the shipped default picks a pak for the game; scenes are recorded without one",
                               "axis:paks"))

    def of_kind(self, kind: str) -> dict[str, str]:
        return {k: e.value for (kd, k), e in self.entries.items() if kd == kind}

    @property
    def core_options(self) -> dict[str, str]:
        return self.of_kind("core-option")

    @property
    def env(self) -> dict[str, str]:
        return self.of_kind("env")

    @property
    def pack_delivery(self) -> str | None:
        return self.of_kind("pack").get("delivery")

    def to_json(self) -> dict[str, Any]:
        body = {"schema": DECLARATION_SCHEMA, "profile": self.profile, "conditions": list(self.conditions),
                "entries": [e.to_json() for e in self.entries.values()], "replaced": list(self.replaced)}
        return {**body, "sha256": canonical_sha256({k: body[k] for k in ("profile", "entries")})}

    @classmethod
    def from_json(cls, data: dict[str, Any]) -> "Declaration":
        if data.get("schema") != DECLARATION_SCHEMA:
            raise ProfileError(f"not a {DECLARATION_SCHEMA} document")
        out = cls(profile=data["profile"], conditions=list(data.get("conditions", [])))
        for item in data["entries"]:
            out.put(Entry(item["kind"], item["key"], item["value"], item["reason"], item["source"],
                          bool(item.get("live"))))
        out.replaced = list(data.get("replaced", []))
        return out


def canonical_sha256(value: Any) -> str:
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


# --------------------------------------------------------------------------
# Profiles


def load(path: Path = PROFILES_PATH) -> dict[str, Any]:
    """The profile document, checked: kinds, reasons, extends targets, no cycles."""
    doc = json.loads(path.read_text())
    if doc.get("schema") != SCHEMA:
        raise ProfileError(f"{path}: expected schema {SCHEMA}")
    profiles = doc.get("profiles") or {}
    if DEFAULT_PROFILE not in profiles:
        raise ProfileError(f"{path}: no {DEFAULT_PROFILE} profile")
    for name, profile in profiles.items():
        if "+" in name:
            raise ProfileError(f"{path}: profile name {name!r} contains '+'")
        for parent in profile.get("extends", []):
            if parent not in profiles:
                raise ProfileError(f"{path}: {name} extends unknown profile {parent}")
        for item in profile.get("overrides", []):
            missing = [k for k in ("kind", "key", "value", "reason") if not str(item.get(k, "")).strip()]
            if missing:
                raise ProfileError(f"{path}: {name} has an override without {', '.join(missing)}")
            if item["kind"] not in KINDS:
                raise ProfileError(f"{path}: {name}: unknown kind {item['kind']!r}")
    for name in profiles:
        _expand(profiles, name, ())
    for name, front in (doc.get("frontend_profiles") or {}).items():
        for item in front.get("entries", []):
            if not all(str(item.get(k, "")).strip() for k in ("key", "value", "reason")):
                raise ProfileError(f"{path}: frontend profile {name} has an entry without key, value or reason")
    return doc


def _expand(profiles: dict[str, Any], name: str, seen: tuple[str, ...]) -> list[str]:
    """name's ancestry in application order (parents first), name last."""
    if name in seen:
        raise ProfileError(f"profile cycle: {' -> '.join((*seen, name))}")
    order: list[str] = []
    for parent in profiles[name].get("extends", []):
        for item in _expand(profiles, parent, (*seen, name)):
            if item not in order:
                order.append(item)
    order.append(name)
    return order


def resolve(spec: str | None, doc: dict[str, Any] | None = None) -> Declaration:
    """The declaration of a spec such as `enhanced-4x+pinned-defaults+hires-gating`."""
    doc = doc or load()
    profiles = doc["profiles"]
    spec = spec or DEFAULT_PROFILE
    names = spec.split("+")
    unknown = [n for n in names if n not in profiles]
    if unknown or not all(names):
        raise ProfileError(f"unknown option profile {', '.join(unknown) or spec!r} "
                           f"(known: {', '.join(sorted(profiles))})")
    out = Declaration(profile=spec)
    for name in names:
        for member in _expand(profiles, name, ()):
            profile = profiles[member]
            tag = profile.get("condition")
            if tag and tag not in out.conditions:
                out.conditions.append(tag)
            for item in profile.get("overrides", []):
                out.put(Entry(item["kind"], item["key"], str(item["value"]), item["reason"], member,
                              bool(item.get("live"))))
    return out


def frontend_profile(name: str, doc: dict[str, Any] | None = None) -> dict[str, Any]:
    doc = doc or load()
    try:
        return doc["frontend_profiles"][name]
    except KeyError:
        raise ProfileError(f"unknown frontend profile {name}") from None


def adapter_env_entries(declaration: Declaration, env: dict[str, str], origin: str) -> None:
    """Declare the adapters' override variables set in env (origin says where they came from)."""
    for name, key in ADAPTER_OPTION_ENV.items():
        value = env.get(name)
        if value:
            declaration.add_axis("core-option", key, value, f"{origin} {name}={value}", f"{origin}:{name}")


# --------------------------------------------------------------------------
# Core options files


def key_order(doc: dict[str, Any] | None = None) -> list[str]:
    return list((doc or load()).get("opt_key_order", []))


def render_opt(options: dict[str, str], order: Iterable[str] | None = None) -> str:
    """A RetroArch core options file: keys in `order` first, the rest sorted."""
    order = list(order if order is not None else key_order())
    keys = [k for k in order if k in options] + sorted(k for k in options if k not in order)
    for key in keys:
        if any(c in options[key] for c in '"\r\n'):
            raise ProfileError(f"core option {key} has a value with a quote or newline")
    return "".join(f'{key} = "{options[key]}"\n' for key in keys)


def parse_opt(text: str) -> dict[str, str]:
    """`key = "value"` lines of a core options file (the last assignment wins)."""
    options = {}
    for line in text.splitlines():
        key, sep, value = line.partition("=")
        value = value.strip()
        if sep and key.strip() and not key.lstrip().startswith("#") and len(value) >= 2 and value[0] == value[-1] == '"':
            options[key.strip()] = value[1:-1]
    return options


# --------------------------------------------------------------------------
# Reference defaults from the core binary


def core_defaults(core: Path, cache_dir: Path | None = None, core_sha256: str | None = None) -> dict[str, Any]:
    """{"core_sha256", "defaults": {key: first value}, "values": {key: [values]}} of the core under test.

    core_info.py loads the core in a child process (only retro_get_system_info
    and retro_set_environment run). The answer is cached by core sha256 under
    cache_dir, so a default flip in a new build is picked up automatically.
    """
    digest = core_sha256 or hashlib.sha256(core.read_bytes()).hexdigest()
    cached = cache_dir / f"{digest}.json" if cache_dir else None
    if cached and cached.is_file():
        return json.loads(cached.read_text())
    done = subprocess.run([sys.executable, "-I", str(CORE_INFO), str(core)], capture_output=True, text=True,
                          timeout=120)
    if done.returncode != 0:
        raise ProfileError(f"core_info.py failed on {core} (rc {done.returncode}): {done.stderr.strip()[-300:]}")
    return defaults_record(json.loads(done.stdout), digest, cached)


def defaults_record(info: dict[str, Any], digest: str, cached: Path | None = None) -> dict[str, Any]:
    options = info["options"]
    record = {"core_sha256": digest, "library": info.get("library"),
              "defaults": {k: v["default"] for k, v in sorted(options.items())},
              "values": {k: v["values"] for k, v in sorted(options.items())}}
    record["sha256"] = canonical_sha256(record["defaults"])
    if cached:
        cached.parent.mkdir(parents=True, exist_ok=True)
        tmp = cached.with_name(cached.name + ".tmp")
        tmp.write_text(json.dumps(record, indent=1, sort_keys=True) + "\n")
        tmp.replace(cached)
    return record


# --------------------------------------------------------------------------
# What the core logged


def parse_log(text: str) -> list[dict[str, Any]]:
    """The core's option sets in log order: [{"event": "load"|"change", "options": {key: (value, source)}}].

    The core splits one set over numbered lines (RetroArch builds with a fixed
    log buffer truncate long lines); a set whose parts are not all present is
    reported with "complete": False.
    """
    sets: list[dict[str, Any]] = []
    current: dict[str, Any] | None = None
    for line in text.splitlines():
        match = LOG_LINE_RE.search(line)
        if not match:
            continue
        event, part, total, body = match.group(1), int(match.group(2)), int(match.group(3)), match.group(4)
        if part == 1 or current is None or current["event"] != event or current["parts"] + 1 != part:
            current = {"event": event, "options": {}, "parts": 0, "total": total}
            sets.append(current)
        current["parts"] = part
        for key, value, source in LOG_ENTRY_RE.findall(body):
            current["options"][key] = (value.replace("%20", " ").replace("%25", "%"), source)
    for item in sets:
        item["complete"] = item.pop("parts") == item.pop("total")
    return sets


def env_evidence(log_text: str, declared_env: dict[str, str], hires: bool = True) -> list[str]:
    """Problems with environment switches: declared but not shown, or shown but not declared."""
    problems = []
    for name, (when_set, when_unset) in ENV_EVIDENCE.items():
        if name in HIRES_ONLY_ENV and not hires:
            continue
        if name in declared_env:
            value = declared_env[name]
            pattern = when_set.replace("{value}", re.escape(value))
            match = re.search(pattern, log_text)
            if not match:
                problems.append(f"{name}={value} declared, but the core log does not show it")
            elif name == BUDGET_ENV and match.group(1) != str(int(value) * 1024 * 1024):
                problems.append(f"{name}={value} declared, the core log shows a {match.group(1)}-byte budget")
        elif when_unset and re.search(when_unset, log_text):
            problems.append(f"the core log shows {name} in effect, but the run does not declare it")
    for line in log_text.splitlines():
        if DEV_SWITCH_LINE not in line:
            continue
        name = next((n for n in DEV_SWITCH_ENV if f"{n} {DEV_SWITCH_LINE}" in line), None)
        if name is None:
            problem = f"the core log shows a development switch no run declares: {line.strip()[:160]}"
        elif DEV_SWITCH_ENV[name] not in declared_env:
            problem = (f"the core log shows the {name.lower()} development switch, but the run does not declare "
                       f"{DEV_SWITCH_ENV[name]}")
        else:
            continue
        if problem not in problems:
            problems.append(problem)
    return problems


def pack_evidence(log_text: str, declaration: Declaration, bundle: Path | None) -> list[str]:
    """Problems with how the session found its pack, judged from the capability and load lines."""
    hires = declaration.core_options.get(HIRES_KEY) == "enabled"
    delivery = declaration.pack_delivery
    lookups = PACK_LOOKUP_RE.findall(log_text)
    paths = CAPABILITY_PATH_RE.findall(log_text)
    if not hires:
        return []
    problems = []
    seen = lookups[-1] if lookups else ("system-directory" if paths and paths[-1] == "<auto>"
                                         else "override" if paths else None)
    want = {"env-path": "override", "system-directory": "system-directory", None: "system-directory"}[delivery]
    if seen is None:
        problems.append("hi-res is enabled, but the core log shows no pack lookup line")
    elif seen != want:
        problems.append(f"the core looked up the pack by {seen}, the declaration says {delivery or 'shipped'}")
    loaded = PACK_LOADED_RE.findall(log_text)
    if want == "system-directory" and loaded and bundle is not None:
        if "/system/parallel-n64/hires/" not in loaded[-1]:
            problems.append(f"the pack was loaded from {loaded[-1]}, not the system directory")
    return problems


# --------------------------------------------------------------------------
# The gate


def check(declaration: Declaration, defaults: dict[str, Any] | None, log_text: str,
          written_back: dict[str, str] | None = None, bundle: Path | None = None) -> tuple[dict[str, str], dict[str, Any]]:
    """The `options` gate and the record's `options` block."""
    record: dict[str, Any] = {"profile": declaration.profile, "declaration_sha256": declaration.to_json()["sha256"],
                              "defaults_sha256": defaults and defaults.get("sha256"), "source": None,
                              "effective": None, "diff": None, "problems": []}
    if defaults is None:
        return gate("fail", "the core's option defaults could not be read"), record
    sets = parse_log(log_text)
    loads = [s for s in sets if s["event"] == "load"]
    problems: list[str] = []
    if loads:
        record["source"] = "core-log"
        first = loads[0]
        if not first["complete"]:
            problems.append("the core's load-time option lines are incomplete")
        effective = {k: v for k, (v, _) in first["options"].items()}
        fallback = sorted(k for k, (_, source) in first["options"].items() if source == "fallback")
        if fallback:
            problems.append("the frontend did not supply " + ", ".join(fallback) + " (core fallback used)")
        live = {e.key for e in declaration.entries.values() if e.live}
        for later in sets[1:]:
            moved = sorted(k for k, (v, _) in later["options"].items() if effective.get(k) != v and k not in live)
            if moved:
                problems.append(f"{', '.join(moved)} changed mid-session ({later['event']}) without a live declaration")
    elif written_back:
        record["source"] = "written-back"
        effective = dict(written_back)
    else:
        record["problems"] = []
        return gate("skip", "no core option log line (older core) and no written-back options file"), record

    known = defaults["defaults"]
    declared = declaration.core_options
    diff = {k: {"default": known[k], "effective": effective.get(k)} for k in sorted(known)
            if k in effective and effective[k] != known[k]}
    undeclared = sorted(k for k in diff if k not in declared)
    unknown = sorted(k for k in declared if k not in known)
    not_applied = sorted(k for k, v in declared.items() if effective.get(k) != v and k not in unknown)
    if undeclared:
        problems.append("undeclared: " + ", ".join(f"{k}={diff[k]['effective']} (default {diff[k]['default']})"
                                                   for k in undeclared))
    if not_applied:
        problems.append("declared but not applied: " + ", ".join(
            f"{k}={declared[k]} (ran {effective.get(k, 'absent')})" for k in not_applied))
    if unknown:
        problems.append("declared keys the core does not offer: " + ", ".join(unknown))
    if record["source"] == "core-log":
        problems += env_evidence(log_text, declaration.env, declaration.core_options.get(HIRES_KEY) == "enabled")
        problems += pack_evidence(log_text, declaration, bundle)
    record.update(effective=dict(sorted(effective.items())), diff=diff, problems=problems,
                  effective_sha256=canonical_sha256(dict(sorted(effective.items()))))
    note = "" if record["source"] == "core-log" else "from the written-back options file (core predates the log line); "
    if problems:
        return gate("fail", note + "; ".join(problems)), record
    return gate("pass", note + f"profile {declaration.profile}: {len(diff)} declared difference(s) from the defaults"), record


def gate(status: str, detail: str) -> dict[str, str]:
    return {"name": "options", "status": status, "detail": detail}


# --------------------------------------------------------------------------
# Command line


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    show = sub.add_parser("show", help="print a profile's resolved declaration")
    show.add_argument("profile")
    render = sub.add_parser("render", help="print a profile's core options file")
    render.add_argument("profile")
    run = sub.add_parser("check", help="judge a finished session")
    run.add_argument("--declaration", type=Path, required=True)
    run.add_argument("--log", type=Path, required=True)
    run.add_argument("--defaults", type=Path, help="core_info.py output or a cached defaults record")
    run.add_argument("--core", type=Path, help="query this core for its defaults instead")
    run.add_argument("--written-back", type=Path)
    args = parser.parse_args(argv)
    try:
        if args.command == "show":
            print(json.dumps(resolve(args.profile).to_json(), indent=1))
        elif args.command == "render":
            print(render_opt(resolve(args.profile).core_options), end="")
        else:
            declaration = Declaration.from_json(json.loads(args.declaration.read_text()))
            if args.defaults:
                data = json.loads(args.defaults.read_text())
                defaults = data if "defaults" in data else defaults_record(data, "unknown")
            elif args.core:
                defaults = core_defaults(args.core)
            else:
                parser.error("--defaults or --core is required")
            written = parse_opt(args.written_back.read_text()) if args.written_back and args.written_back.is_file() else None
            result, record = check(declaration, defaults, args.log.read_text(errors="replace"), written)
            print(json.dumps({"gate": result, "options": record}, indent=1))
            return 0 if result["status"] != "fail" else 1
    except ProfileError as error:
        print(f"option_profiles: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
