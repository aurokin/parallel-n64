#!/usr/bin/env python3
"""State ledger and classified end-state differential (ADR-0025, decision 3).

End-state bytes are exact only within one build, so they are not goldens. A
landing keeps one generation of end states, the ledger, and the next landing
is compared with it:

    state_ledger.py record --ledger DIR --build COMMIT RUN_DIR...
    state_ledger.py diff BASE CANDIDATE --effect neutral
    state_ledger.py diff BASE CANDIDATE --effect moving --classes FILE

`record` copies every end state of the given run_scenarios output directories
into DIR (hash index plus gzip bodies, content-addressed) and replaces the
generation that was there. `diff` compares two sides, each a ledger or a run
directory. A state-neutral change must reproduce every hash. A state-moving
change declares its difference classes, each naming the commit that causes
it; `diff` decodes both bodies and assigns every differing unit to the first
class that matches. Anything left is residue: bisect it to a commit and
declare it, or the landing stops.

The same command checks relations inside one build (CXD4 against
paraLLEl-RSP, 4x against 1x, a repeat): two run directories, `--effect
neutral`, and `--key scenario` when their conditions differ.

Exit status: 0 when no difference is left unexplained, 1 when one is or when a
candidate run has no clean end state to compare, 2 for unusable inputs.
"""

from __future__ import annotations

import argparse
import datetime as dt
import fnmatch
import gzip
import hashlib
import json
import shutil
import struct
import sys
import tempfile
from collections import Counter
from collections.abc import Callable, Iterator
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS_DIR))
import savestate_bridge as bridge  # noqa: E402

LEDGER_SCHEMA = "n64-state-ledger/1"
CLASSES_SCHEMA = "n64-state-classes/1"
REPORT_SCHEMA = "n64-state-differential/1"
END_SLOT = 2
PAGE = 4096
# Residue lines printed per scenario; the report file has every one.
RESIDUE_SHOWN = 12


class StateError(Exception):
    """An input cannot be used: unreadable run, ledger, body or class file."""


# --------------------------------------------------------------------------
# Body layout


@dataclass(frozen=True)
class Section:
    """A fixed span of the body, compared in `unit`-byte little-endian values."""

    name: str
    start: int
    end: int
    unit: int
    # Index reported for the value at `offset`; the default is the unit's number.
    index: Callable[[int], int | str] | None = None

    def index_of(self, offset: int) -> int | str:
        return self.index(offset) if self.index else (offset - self.start) // self.unit


RDRAM_END = bridge.RDRAM + bridge.RDRAM_SIZE
CP0_BASE = bridge.CP0_STATUS - 12 * 4
GPR_BASE = CP0_BASE - 32 * 8
FIXED_END = bridge.HEADER_SIZE + bridge.OURS_BASE_SIZE
FCR_NUMBERS = (0, 31)
TLB_END = bridge.TLB_ENTRIES + 32 * bridge.TLB_ENTRY_SIZE
# Byte spans of one saved TLB entry (main/savestates.c); padding is unnamed.
TLB_FIELDS = {
    "mask": (0, 2), "vpn2": (4, 8), "g": (8, 9), "asid": (9, 10), "pfn_even": (12, 16), "c_even": (16, 17),
    "d_even": (17, 18), "v_even": (18, 19), "pfn_odd": (20, 24), "c_odd": (24, 25), "d_odd": (25, 26),
    "v_odd": (26, 27), "r": (27, 28), "start_even": (28, 32), "end_even": (32, 36), "phys_even": (36, 40),
    "start_odd": (40, 44), "end_odd": (44, 48), "phys_odd": (48, 52),
}
SCHEDULE_FIELDS = ("pc", "next_interrupt", "next_vi", "vi_field")


def tlb_field(offset: int) -> str:
    """The field of a TLB-array byte offset, as `<entry>.<field>`."""
    entry, within = divmod(offset, bridge.TLB_ENTRY_SIZE)
    name = next((name for name, (start, end) in TLB_FIELDS.items() if start <= within < end), "padding")
    return f"{entry}.{name}"


# Every byte before the event queue belongs to exactly one section. Byte
# sections report absolute offsets, RDRAM its address, registers their number,
# TLB bytes their offset in the entry array.
SECTIONS = (
    Section("header", 0, bridge.HEADER_SIZE, 1, index=lambda offset: offset),
    Section("registers", bridge.HEADER_SIZE, bridge.RDRAM, 1, index=lambda offset: offset),
    Section("rdram", bridge.RDRAM, RDRAM_END, 4, index=lambda offset: offset - bridge.RDRAM),
    Section("devices", RDRAM_END, GPR_BASE - 4, 1, index=lambda offset: offset),
    Section("llbit", GPR_BASE - 4, GPR_BASE, 4),
    Section("gpr", GPR_BASE, CP0_BASE, 8),
    Section("cp0", CP0_BASE, CP0_BASE + 32 * 4, 4),
    Section("mult", CP0_BASE + 32 * 4, bridge.CP1_REGS, 8),
    Section("fpr", bridge.CP1_REGS, bridge.CP1_REGS + 32 * 8, 8),
    Section("fcr", bridge.CP1_REGS + 32 * 8, bridge.TLB_ENTRIES, 4,
            index=lambda offset: FCR_NUMBERS[(offset - bridge.CP1_REGS - 32 * 8) // 4]),
    Section("tlb", bridge.TLB_ENTRIES, TLB_END, 1, index=lambda offset: offset - bridge.TLB_ENTRIES),
    Section("schedule", TLB_END, FIXED_END, 4, index=lambda offset: SCHEDULE_FIELDS[(offset - TLB_END) // 4]),
)
assert [a.end for a in SECTIONS[:-1]] == [b.start for b in SECTIONS[1:]] and SECTIONS[-1].end == FIXED_END
SECTION_NAMES = tuple(section.name for section in SECTIONS) + ("queue", "trailers", "layout")
UNPACK = {1: "B", 4: "I", 8: "Q"}


@dataclass(frozen=True)
class Difference:
    """One differing unit. `index` is an offset, address, register number or trailer tag."""

    section: str
    index: int | str
    old: int | None
    new: int | None

    def describe(self) -> str:
        def show(value: int | None) -> str:
            return "-" if value is None else hex(value)
        index = (tlb_field(self.index) if self.section == "tlb" and isinstance(self.index, int)
                 else hex(self.index) if isinstance(self.index, int) and self.section in ("rdram", "devices")
                 else str(self.index))
        return f"{self.section}[{index}] {show(self.old)} -> {show(self.new)}"


def parse_trailers(body: bytes) -> tuple[int, dict[str, bytes], int] | None:
    """Offset of the first trailer, the trailers by tag, and the offset after the last one.

    None when the event queue has no terminator. Follows
    savestate_bridge.trailers: "PRDP" is 12 fixed bytes; every later chunk
    is a tag, a version and a payload length, then the payload. A trailer's
    value here is its version and payload, so either changing is a change.
    """
    start = bridge.trailer_offset(body[bridge.HEADER_SIZE:], bridge.OURS_BASE_SIZE)
    if start is None:
        return None
    start += bridge.HEADER_SIZE
    offset, chunks = start, {}
    if body[offset:offset + 4] == b"PRDP" and offset + 12 <= len(body):
        chunks["PRDP"] = body[offset + 4:offset + 12]
        offset += 12
    while offset + 12 <= len(body):
        size = struct.unpack_from("<I", body, offset + 8)[0]
        if offset + 12 + size > len(body):
            break
        chunks[body[offset:offset + 4].decode("latin-1")] = body[offset + 4:offset + 8] + body[offset + 12:offset + 12 + size]
        offset += 12 + size
    return start, chunks, offset


def span_differences(old: bytes, new: bytes, section: Section) -> Iterator[Difference]:
    """Differing units of one fixed section, found page by page."""
    if old[section.start:section.end] == new[section.start:section.end]:
        return
    for page in range(section.start, section.end, PAGE):
        stop = min(page + PAGE, section.end)
        if old[page:stop] == new[page:stop]:
            continue
        layout = f"<{(stop - page) // section.unit}{UNPACK[section.unit]}"
        for number, (a, b) in enumerate(zip(struct.unpack_from(layout, old, page),
                                            struct.unpack_from(layout, new, page))):
            if a != b:
                yield Difference(section.name, section.index_of(page + number * section.unit), a, b)


def differences(old: bytes, new: bytes) -> Iterator[Difference]:
    """Every differing unit between two M64+SAVE bodies, section by section."""
    for name, body in (("base", old), ("candidate", new)):
        if body[:8] != bridge.MAGIC or len(body) < FIXED_END:
            raise StateError(f"{name} end state is not a complete M64+SAVE body of this core")
    for section in SECTIONS:
        yield from span_differences(old, new, section)
    trailers_old, trailers_new = parse_trailers(old), parse_trailers(new)
    if trailers_old is None or trailers_new is None:
        if old[FIXED_END:] != new[FIXED_END:]:
            yield Difference("layout", "event queue without terminator", len(old) - FIXED_END, len(new) - FIXED_END)
        return
    (start_old, chunks_old, end_old), (start_new, chunks_new, end_new) = trailers_old, trailers_new
    queue_old, queue_new = old[FIXED_END:start_old], new[FIXED_END:start_new]
    if len(queue_old) != len(queue_new):
        yield Difference("layout", "event queue length", len(queue_old), len(queue_new))
    else:
        for offset, (a, b) in enumerate(zip(queue_old, queue_new)):
            if a != b:
                yield Difference("queue", offset, a, b)
    for tag in sorted(chunks_old.keys() | chunks_new.keys()):
        a, b = chunks_old.get(tag), chunks_new.get(tag)
        if a != b:
            yield Difference("trailers", tag, None if a is None else len(a), None if b is None else len(b))
    if old[end_old:] != new[end_new:]:
        yield Difference("layout", "bytes after the last trailer", len(old) - end_old, len(new) - end_new)


@dataclass(frozen=True)
class Pair:
    """The two bodies a difference came from, for rules that look around it."""

    scenario: str
    old: bytes
    new: bytes

    def rdram_word(self, address: int) -> tuple[int, int] | None:
        if not 0 <= address <= bridge.RDRAM_SIZE - 4:
            return None
        offset = bridge.RDRAM + address
        return struct.unpack_from("<I", self.old, offset)[0], struct.unpack_from("<I", self.new, offset)[0]

    def fr_clear(self) -> bool:
        """Status.FR is clear in both bodies, so odd FPR slots are not registers of their own."""
        return not any(struct.unpack_from("<I", body, bridge.CP0_STATUS)[0] & bridge.CP0_STATUS_FR
                       for body in (self.old, self.new))


# --------------------------------------------------------------------------
# Declared difference classes

Rule = Callable[[Difference, Pair], bool]


@dataclass(frozen=True)
class StateClass:
    name: str
    cause: str
    kind: str
    sections: tuple[str, ...]
    scenarios: tuple[str, ...]
    rule: Rule = field(compare=False)

    def matches(self, difference: Difference, pair: Pair) -> bool:
        if difference.section not in self.sections:
            return False
        if self.scenarios and not any(fnmatch.fnmatchcase(pair.scenario, glob) for glob in self.scenarios):
            return False
        return self.rule(difference, pair)


def number(spec: dict[str, Any], key: str, default: int | None = None) -> int:
    value = spec.get(key, default)
    if isinstance(value, bool) or value is None:
        raise StateError(f"class {spec.get('name')!r}: `{key}` must be a number")
    try:
        return value if isinstance(value, int) else int(str(value), 0)
    except ValueError:
        raise StateError(f"class {spec.get('name')!r}: `{key}` is not a number: {value!r}") from None


def index_filter(spec: dict[str, Any]) -> Callable[[Difference], bool]:
    if "index" not in spec:
        return lambda difference: True
    raw = spec["index"]
    if not isinstance(raw, list) or not raw:
        raise StateError(f"class {spec.get('name')!r}: `index` must be a non-empty list")
    wanted = {item if isinstance(item, int) and not isinstance(item, bool) else int(str(item), 0) for item in raw}
    return lambda difference: difference.index in wanted


def rule_xor(spec: dict[str, Any]) -> Rule:
    """The two values differ by exactly `xor`; `old_set` and `old_clear` constrain the base value."""
    xor, at = number(spec, "xor"), index_filter(spec)
    old_set, old_clear = number(spec, "old_set", 0), number(spec, "old_clear", 0)
    return lambda d, pair: (at(d) and d.old is not None and d.new is not None and d.old ^ d.new == xor
                            and d.old & old_set == old_set and not d.old & old_clear)


def rule_bits(spec: dict[str, Any]) -> Rule:
    """The values differ only inside `mask`; with `below`, both are smaller than it."""
    mask, at = number(spec, "mask"), index_filter(spec)
    below = number(spec, "below") if "below" in spec else None
    return lambda d, pair: (at(d) and d.old is not None and d.new is not None and not (d.old ^ d.new) & ~mask
                            and (below is None or (d.old < below and d.new < below)))


def rule_value(spec: dict[str, Any]) -> Rule:
    """Exactly `old` became `new`."""
    old, new, at = number(spec, "old"), number(spec, "new"), index_filter(spec)
    return lambda d, pair: at(d) and d.old == old and d.new == new


def rule_index(spec: dict[str, Any]) -> Rule:
    """Any change at the listed offsets, addresses or registers."""
    if "index" not in spec:
        raise StateError(f"class {spec.get('name')!r}: kind `index` needs `index`")
    at = index_filter(spec)
    return lambda d, pair: at(d)


def rule_double_high_word(spec: dict[str, Any]) -> Rule:
    """The high word of a saved 64-bit float whose low word is unchanged, zero on one side.

    Guest memory is big-endian, so the word at an 8-aligned address is the
    high half. `present` names the side that holds a value: `base` when the
    candidate cleared it, `candidate` when the candidate filled it.
    """
    present = spec.get("present")
    if present not in ("base", "candidate"):
        raise StateError(f"class {spec.get('name')!r}: `present` must be base or candidate")

    def rule(d: Difference, pair: Pair) -> bool:
        if not isinstance(d.index, int) or d.index % 8:
            return False
        low = pair.rdram_word(d.index + 4)
        return low is not None and low[0] == low[1] and (d.new if present == "base" else d.old) == 0
    return rule


def rule_hidden_odd_fpr(spec: dict[str, Any]) -> Rule:
    """An odd FPR slot while Status.FR is clear in both bodies: storage the guest cannot name."""
    return lambda d, pair: isinstance(d.index, int) and d.index % 2 == 1 and pair.fr_clear()


def rule_tlb_field(spec: dict[str, Any]) -> Rule:
    """A change inside one of the named `fields` of any TLB entry."""
    fields = spec.get("fields")
    if not isinstance(fields, list) or not fields or any(name not in TLB_FIELDS for name in fields):
        raise StateError(f"class {spec.get('name')!r}: `fields` must list TLB entry fields "
                         f"({', '.join(TLB_FIELDS)})")
    return lambda d, pair: isinstance(d.index, int) and tlb_field(d.index).partition(".")[2] in fields


def rule_trailer(spec: dict[str, Any]) -> Rule:
    """A trailer with one of `tags` was `added`, `removed` or `changed`."""
    tags, change = spec.get("tags"), spec.get("change")
    if not isinstance(tags, list) or not tags or change not in ("added", "removed", "changed"):
        raise StateError(f"class {spec.get('name')!r}: kind `trailer` needs `tags` and "
                         "`change` (added, removed or changed)")
    return lambda d, pair: d.index in tags and change == (
        "added" if d.old is None else "removed" if d.new is None else "changed")


def rule_attributed(spec: dict[str, Any]) -> Rule:
    """Every difference in the listed scenarios and sections: residue bisected to `cause`."""
    if not spec.get("scenarios"):
        raise StateError(f"class {spec.get('name')!r}: kind `attributed` needs `scenarios`")
    return lambda d, pair: True


# kind -> (rule builder, sections it may apply to; None = any, named by `section` or `sections`)
KINDS: dict[str, tuple[Callable[[dict[str, Any]], Rule], tuple[str, ...] | None]] = {
    "xor": (rule_xor, None),
    "bits": (rule_bits, None),
    "value": (rule_value, None),
    "index": (rule_index, None),
    "double_high_word": (rule_double_high_word, ("rdram",)),
    "hidden_odd_fpr": (rule_hidden_odd_fpr, ("fpr",)),
    "tlb_field": (rule_tlb_field, ("tlb",)),
    "trailer": (rule_trailer, ("trailers",)),
    "attributed": (rule_attributed, None),
}


def parse_class(spec: Any) -> StateClass:
    if not isinstance(spec, dict) or not isinstance(spec.get("name"), str) or not spec["name"]:
        raise StateError(f"a class needs a `name`: {spec!r}")
    name = spec["name"]
    cause, kind = spec.get("cause"), spec.get("kind")
    if not isinstance(cause, str) or not cause.strip():
        raise StateError(f"class {name!r}: `cause` must name the commit that produces the difference")
    if kind not in KINDS:
        raise StateError(f"class {name!r}: unknown kind {kind!r} (one of {', '.join(KINDS)})")
    build, fixed = KINDS[kind]
    sections = spec.get("sections", [spec["section"]] if "section" in spec else None)
    if fixed is not None:
        if sections is not None and tuple(sections) != fixed:
            raise StateError(f"class {name!r}: kind `{kind}` applies to {', '.join(fixed)} only")
        sections = fixed
    elif sections is None:
        if kind != "attributed":
            raise StateError(f"class {name!r}: kind `{kind}` needs `section` or `sections`")
        sections = SECTION_NAMES
    unknown = [section for section in sections if section not in SECTION_NAMES]
    if unknown:
        raise StateError(f"class {name!r}: unknown section {unknown[0]!r} (one of {', '.join(SECTION_NAMES)})")
    scenarios = spec.get("scenarios", [])
    if not isinstance(scenarios, list) or not all(isinstance(glob, str) for glob in scenarios):
        raise StateError(f"class {name!r}: `scenarios` must be a list of id globs")
    return StateClass(name, cause.strip(), kind, tuple(sections), tuple(scenarios), build(spec))


def load_classes(path: Path) -> list[StateClass]:
    try:
        document = json.loads(path.read_text())
    except (OSError, json.JSONDecodeError) as err:
        raise StateError(f"unreadable class file {path}: {err}") from None
    if not isinstance(document, dict) or document.get("schema") != CLASSES_SCHEMA:
        raise StateError(f"{path}: schema must be {CLASSES_SCHEMA!r}")
    classes = [parse_class(spec) for spec in document.get("classes") or []]
    names = [c.name for c in classes]
    duplicates = sorted({n for n in names if names.count(n) > 1})
    if duplicates:
        raise StateError(f"{path}: duplicate class names: {', '.join(duplicates)}")
    return classes


# --------------------------------------------------------------------------
# End-state sources: a run directory or a ledger


@dataclass(frozen=True)
class Entry:
    scenario: str
    condition: str
    end_state_sha256: str
    end_savefile_sha256: str | None
    frames_run: int
    core_sha256: str | None


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


@dataclass
class EndStates:
    """End states by (scenario, condition), with a way to read each body."""

    label: str
    build: str | None
    entries: dict[tuple[str, str], Entry]
    read: Callable[[Entry], bytes]
    # Runs without an entry, by (scenario, condition): how they ended.
    without: dict[tuple[str, str], str] = field(default_factory=dict)

    def body(self, entry: Entry) -> bytes:
        body = self.read(entry)
        if sha256_bytes(body) != entry.end_state_sha256:
            raise StateError(f"{self.label}: body of {entry.scenario} does not hash to its recorded end state")
        return body

    def by_key(self, key: str) -> dict[tuple[str, ...], Entry]:
        """Entries under the comparison key; `scenario` drops the condition."""
        if key == "scenario+condition":
            return dict(self.entries)
        keyed: dict[tuple[str, ...], Entry] = {}
        for entry in self.entries.values():
            if (entry.scenario,) in keyed:
                raise StateError(f"{self.label}: {entry.scenario} has more than one condition; "
                                 "compare with --key scenario+condition")
            keyed[(entry.scenario,)] = entry
        return keyed


def key_of(item: tuple[str, str], key: str) -> tuple[str, ...]:
    """The comparison key of a (scenario, condition), as EndStates.by_key makes it."""
    return item if key == "scenario+condition" else item[:1]


def load_run(run: Path) -> EndStates:
    """End states of a run_scenarios output directory: its latest clean record per condition."""
    results = run / "results.jsonl"
    try:
        records = [json.loads(line) for line in results.read_text().splitlines() if line.strip()]
    except (OSError, json.JSONDecodeError) as err:
        raise StateError(f"unreadable run {run}: {err}") from None
    entries: dict[tuple[str, str], Entry] = {}
    bundles: dict[tuple[str, str], Path] = {}
    without: dict[tuple[str, str], str] = {}
    for record in records:
        key = (record["scenario"], record["condition"])
        entries.pop(key, None)  # a later record replaces an earlier one, clean or not
        without.pop(key, None)
        if record.get("exit_class") != "clean" or not record.get("end_state_sha256"):
            without[key] = record.get("exit_class") or "unknown"
            continue
        entries[key] = Entry(record["scenario"], record["condition"], record["end_state_sha256"],
                             record.get("end_savefile_sha256"), record["frames_run"], record.get("core_sha256"))
        bundles[key] = run / record["bundle"]

    def read(entry: Entry) -> bytes:
        bundle = bundles[(entry.scenario, entry.condition)]
        saved = [p for p in (bundle / "states").rglob(f"*.state{END_SLOT}") if p.is_file()]
        if not saved:
            raise StateError(f"{run}: no end-slot state retained for {entry.scenario}")
        return bridge.unwrap(max(saved, key=lambda p: p.stat().st_mtime_ns).read_bytes())

    return EndStates(str(run), None, entries, read, without)


def load_ledger(ledger: Path) -> EndStates:
    try:
        index = json.loads((ledger / "index.json").read_text())
    except (OSError, json.JSONDecodeError) as err:
        raise StateError(f"unreadable ledger {ledger}: {err}") from None
    if index.get("schema") != LEDGER_SCHEMA:
        raise StateError(f"{ledger}: schema must be {LEDGER_SCHEMA!r}")
    entries = {(e["scenario"], e["condition"]): Entry(
        e["scenario"], e["condition"], e["end_state_sha256"], e.get("end_savefile_sha256"),
        e["frames_run"], e.get("core_sha256")) for e in index["entries"]}

    def read(entry: Entry) -> bytes:
        path = ledger / "bodies" / f"{entry.end_state_sha256}.state.gz"
        try:
            return gzip.decompress(path.read_bytes())
        except (OSError, EOFError, gzip.BadGzipFile) as err:
            raise StateError(f"{ledger}: unreadable body for {entry.scenario}: {err}") from None

    return EndStates(f"{ledger} (build {index['build']})", index["build"], entries, read)


def load_states(path: Path) -> EndStates:
    if (path / "index.json").is_file():
        return load_ledger(path)
    if (path / "results.jsonl").is_file():
        return load_run(path)
    raise StateError(f"{path} is neither a ledger (index.json) nor a run directory (results.jsonl)")


# --------------------------------------------------------------------------
# record


def record(ledger: Path, build: str, runs: list[Path]) -> dict[str, Any]:
    """Write the runs' end states as the ledger's one generation, replacing the previous one."""
    entries: dict[tuple[str, str], Entry] = {}
    sources: dict[tuple[str, str], EndStates] = {}
    for run in runs:
        states = load_run(run)
        if not states.entries:
            raise StateError(f"{run} has no clean end state to record")
        for key, entry in states.entries.items():
            if key in entries:
                raise StateError(f"{entry.scenario} ({entry.condition}) is in more than one run directory")
            entries[key], sources[key] = entry, states
    previous = None
    if (ledger / "index.json").is_file():
        old = json.loads((ledger / "index.json").read_text())
        previous = {"build": old.get("build"), "recorded": old.get("recorded"), "entries": len(old.get("entries", []))}
    elif ledger.exists() and any(ledger.iterdir()):
        raise StateError(f"{ledger} exists and is not a ledger; refusing to replace it")

    ledger.parent.mkdir(parents=True, exist_ok=True)
    staging = Path(tempfile.mkdtemp(prefix=f".{ledger.name}.next-", dir=ledger.parent))
    try:
        (staging / "bodies").mkdir()
        for key in sorted(entries):
            entry = entries[key]
            target = staging / "bodies" / f"{entry.end_state_sha256}.state.gz"
            if not target.exists():  # scenarios that end in the same state share a body
                # mtime=0 keeps the file a function of the body alone.
                with target.open("wb") as raw, gzip.GzipFile(fileobj=raw, mode="wb", compresslevel=6, mtime=0) as out:
                    out.write(sources[key].body(entry))
        index = {
            "schema": LEDGER_SCHEMA, "build": build,
            "recorded": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "replaces": previous,
            "entries": [vars(entries[key]) for key in sorted(entries)],
        }
        (staging / "index.json").write_text(json.dumps(index, indent=1, sort_keys=True) + "\n")
        # One generation: the previous one goes only after the new one is complete.
        retired = None
        if ledger.exists():
            retired = ledger.with_name(f".{ledger.name}.retired-{staging.name[-8:]}")
            ledger.rename(retired)
        staging.rename(ledger)
        if retired is not None:
            shutil.rmtree(retired)
    except BaseException:
        shutil.rmtree(staging, ignore_errors=True)
        raise
    return index


# --------------------------------------------------------------------------
# diff


def classify(pair: Pair, classes: list[StateClass]) -> tuple[Counter[str], list[Difference], Counter[str]]:
    """Units per class, the unclassified differences, and units per section."""
    by_class: Counter[str] = Counter()
    by_section: Counter[str] = Counter()
    residue: list[Difference] = []
    for difference in differences(pair.old, pair.new):
        by_section[difference.section] += 1
        match = next((c for c in classes if c.matches(difference, pair)), None)
        if match is None:
            residue.append(difference)
        else:
            by_class[match.name] += 1
    return by_class, residue, by_section


def diff(base: EndStates, candidate: EndStates, effect: str, classes: list[StateClass], key: str) -> dict[str, Any]:
    old_entries, new_entries = base.by_key(key), candidate.by_key(key)
    scenarios: list[dict[str, Any]] = []
    for item in sorted(new_entries):
        new = new_entries[item]
        row: dict[str, Any] = {"scenario": new.scenario, "condition": new.condition,
                               "end_state_sha256": new.end_state_sha256}
        old = old_entries.get(item)
        if old is None:
            scenarios.append({**row, "status": "new"})
            continue
        row["base_end_state_sha256"] = old.end_state_sha256
        # The savefile is an observable; it is reported here and gated by the runner.
        row["savefile_equal"] = old.end_savefile_sha256 == new.end_savefile_sha256
        row["frames_equal"] = old.frames_run == new.frames_run
        if old.end_state_sha256 == new.end_state_sha256:
            scenarios.append({**row, "status": "equal"})
            continue
        by_class, residue, by_section = classify(Pair(new.scenario, base.body(old), candidate.body(new)), classes)
        scenarios.append({**row, "status": "residue" if residue else "classified",
                          "sections": dict(sorted(by_section.items())), "classes": dict(sorted(by_class.items())),
                          "residue": [vars(d) for d in residue]})
    # A run that ended badly is a failure. One that ended well without a state
    # is one only where the base has a state: some scenarios save none.
    without = {key_of(item, key): how for item, how in candidate.without.items()}
    failed = sorted(f"{item[0]} ({how if how != 'clean' else 'no end state'})"
                    for item, how in without.items() if how != "clean" or item in old_entries)
    absent = sorted(old_entries[item].scenario for item in old_entries.keys() - new_entries.keys() - without.keys())
    counts = Counter(row["status"] for row in scenarios)
    units: Counter[str] = Counter()
    touched: Counter[str] = Counter()
    for row in scenarios:
        for name, count in row.get("classes", {}).items():
            units[name] += count
            touched[name] += 1
    moved = counts["classified"] + counts["residue"]
    unexplained = counts["residue"] if effect == "moving" else moved
    return {
        "schema": REPORT_SCHEMA, "effect": effect, "key": key,
        "base": {"label": base.label, "build": base.build}, "candidate": {"label": candidate.label},
        "counts": {status: counts[status] for status in ("equal", "classified", "residue", "new")},
        "absent": absent, "failed": failed, "unexplained": unexplained,
        "classes": [{"name": c.name, "cause": c.cause, "kind": c.kind, "units": units[c.name],
                     "scenarios": touched[c.name]} for c in classes],
        "scenarios": scenarios,
    }


def print_report(report: dict[str, Any]) -> None:
    counts = report["counts"]
    compared = counts["equal"] + counts["classified"] + counts["residue"]
    print(f"[state] base {report['base']['label']}")
    print(f"[state] candidate {report['candidate']['label']}")
    print(f"[state] effect {report['effect']}: {compared} compared, {counts['equal']} equal, "
          f"{counts['classified']} classified, {counts['residue']} with residue, {counts['new']} new, "
          f"{len(report['absent'])} not run by the candidate, {len(report['failed'])} without a clean end state")
    if report["classes"]:
        print("\n| Class | Cause | Units | Scenarios |\n|---|---|---:|---:|")
        for c in report["classes"]:
            print(f"| {c['name']} | {c['cause']} | {c['units']} | {c['scenarios']} |")
    unused = [c["name"] for c in report["classes"] if not c["units"]]
    if unused:
        print(f"\n[state] declared classes with no difference: {', '.join(unused)}")
    for row in report["scenarios"]:
        observable = [name for name in ("savefile", "frames") if row.get(f"{name}_equal") is False]
        if observable:
            print(f"[state] {row['scenario']}: {' and '.join(observable)} differ")
        if row["status"] == "residue" or (report["effect"] == "neutral" and row["status"] == "classified"):
            sections = ", ".join(f"{name} {count}" for name, count in row["sections"].items())
            print(f"\nresidue: {row['scenario']} ({row['condition']}): {len(row['residue'])} unclassified; "
                  f"differing units by section: {sections}")
            for item in row["residue"][:RESIDUE_SHOWN]:
                print("  " + Difference(**item).describe())
            if len(row["residue"]) > RESIDUE_SHOWN:
                print(f"  ... {len(row['residue']) - RESIDUE_SHOWN} more in the report file")
    if report["effect"] == "neutral":
        verdict = ("every end state compared equals the base" if not report["unexplained"]
                   else f"{report['unexplained']} end states moved under a state-neutral declaration")
    else:
        verdict = ("every difference belongs to a declared class" if not report["unexplained"]
                   else f"{report['unexplained']} scenarios have residue: bisect it to a commit and declare it")
    if report["absent"]:
        verdict += f"; {len(report['absent'])} base scenarios were not run"
    for name in report["failed"]:
        print(f"[state] no clean end state: {name}")
    if report["failed"]:
        verdict = f"{len(report['failed'])} candidate runs have no clean end state; of the others, {verdict}"
    print(f"\n[state] {'FAIL' if report['unexplained'] or report['failed'] else 'PASS'}: {verdict}")


# --------------------------------------------------------------------------
# Entry point


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    rec = commands.add_parser("record", help="write run directories' end states as the ledger's generation")
    rec.add_argument("runs", type=Path, nargs="+", metavar="RUN_DIR", help="run_scenarios output directories")
    rec.add_argument("--ledger", type=Path, required=True, help="ledger directory to write or replace")
    rec.add_argument("--build", required=True, help="commit of the build that produced the runs")
    cmp = commands.add_parser("diff", help="compare a candidate's end states with a base")
    cmp.add_argument("base", type=Path, help="ledger or run directory")
    cmp.add_argument("candidate", type=Path, help="ledger or run directory")
    cmp.add_argument("--effect", choices=("neutral", "moving"), required=True,
                     help="the change's declared state effect")
    cmp.add_argument("--classes", type=Path, help="declared difference classes (required for --effect moving)")
    cmp.add_argument("--key", choices=("scenario+condition", "scenario"), default="scenario+condition",
                     help="what pairs a base entry with a candidate entry (default scenario+condition)")
    cmp.add_argument("--require-base", action="store_true",
                     help="fail when a candidate scenario has no base entry, so a relation covers its whole lane")
    cmp.add_argument("--report", type=Path, help="write the full differential as JSON")
    args = parser.parse_args(argv)
    if args.command == "diff":
        if args.effect == "moving" and args.classes is None:
            parser.error("--effect moving requires --classes")
        if args.effect == "neutral" and args.classes is not None:
            parser.error("--classes applies only to --effect moving")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        if args.command == "record":
            index = record(args.ledger, args.build, args.runs)
            replaced = index["replaces"]
            print(f"[state] ledger {args.ledger}: build {index['build']}, {len(index['entries'])} end states"
                  + (f"; replaced build {replaced['build']} ({replaced['entries']} end states)" if replaced else ""))
            for run in args.runs:
                for (scenario, condition), how in sorted(load_run(run).without.items()):
                    print(f"[state] not recorded, no clean end state: {scenario} ({condition}): {how}")
            return 0
        classes = load_classes(args.classes) if args.classes else []
        report = diff(load_states(args.base), load_states(args.candidate), args.effect, classes, args.key)
    except StateError as err:
        print(f"[state] {err}", file=sys.stderr)
        return 2
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=1, sort_keys=True) + "\n")
    print_report(report)
    if not report["counts"]["equal"] + report["counts"]["classified"] + report["counts"]["residue"]:
        print("[state] nothing to compare: no scenario is on both sides", file=sys.stderr)
        return 2
    if args.require_base and report["counts"]["new"]:
        missing = [row["scenario"] for row in report["scenarios"] if row["status"] == "new"]
        print(f"[state] FAIL: {len(missing)} candidate scenarios have no base entry: {', '.join(missing)}")
        return 1
    return 1 if report["unexplained"] or report["failed"] else 0


if __name__ == "__main__":
    sys.exit(main())
