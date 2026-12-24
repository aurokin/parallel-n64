#!/usr/bin/env python3
"""Compare the sound of two runs and name the first difference that matters.

    compare_audio.py A B            two recordings, two directories of them (matched by
                                    name) or two runs of run_scenarios.py --record-audio
                                    (matched by scenario)
    compare_audio.py --check FILE   one recording: what a player would hear as a fault
    compare_audio.py --wav FILE OUT.wav   what the frontend received

A recording is what the core writes with PARALLEL_N64_AUDIO_RECORD
(mupen64plus-core/src/plugin/audio_libretro/audio_record.h). The comparison is
of the samples the AI handed over, before the resampler, so it does not
depend on how a buffer was cut into pieces. Differences, worst first:

  content   other samples are played: the report says from when, how loud the
            difference is, and names a shape it recognises (channels
            exchanged, silence, a gap, a repeat)
  rate      the DAC runs at another rate
  length    one run ends earlier
  timing    the same samples, handed over in other frames
  output    the same samples and frames, but the frontend received others
            (resampler, idle output)

Exit status: 0 when nothing differs, or only what --allow names; 1 for a
difference (or a fault, with --check); 2 for unusable input.
"""
from __future__ import annotations

import argparse
import array
import json
import struct
import sys
import wave
from dataclasses import dataclass, field
from pathlib import Path

MAGIC = b"N64AUDIO"
KINDS = ("content", "rate", "length", "timing", "output")
WITH_SAMPLES = frozenset("GO")
# A step this large between neighbouring samples is audible as a click when
# the sound around it does not move like that (see clicks()).
CLICK_STEP = 6000


class RecordingError(Exception):
    pass


@dataclass
class Recording:
    path: Path
    out_rate: int = 44100
    frames: int = 0
    guest: bytearray = field(default_factory=bytearray)     # pairs the AI handed over
    output: bytearray = field(default_factory=bytearray)    # pairs the frontend received
    handed: list[tuple[int, int]] = field(default_factory=list)   # (frame, first pair) of each hand-over
    rates: list[tuple[int, int]] = field(default_factory=list)    # (first pair, Hz)
    idle: list[tuple[int, int, int]] = field(default_factory=list)  # (frame, first pair after it, pairs)
    loads: list[int] = field(default_factory=list)
    truncated: bool = False

    def pairs(self) -> int:
        return len(self.guest) // 4

    def rate_at(self, pair: int) -> int:
        rate = 0
        for first, hz in self.rates:
            if first > pair and rate:
                break
            rate = hz
        return rate

    def frame_of(self, pair: int) -> int:
        """The frame in which a pair was handed over."""
        low, high = 0, len(self.handed)
        while low < high:
            mid = (low + high) // 2
            if self.handed[mid][1] <= pair:
                low = mid + 1
            else:
                high = mid
        return self.handed[low - 1][0] if low else 0


def load(path: Path) -> Recording:
    data = memoryview(path.read_bytes())
    if len(data) < 16 or bytes(data[:8]) != MAGIC:
        raise RecordingError(f"{path}: not a recording")
    version, out_rate = struct.unpack_from("<II", data, 8)
    if version != 1:
        raise RecordingError(f"{path}: version {version}, this tool reads 1")
    rec, at = Recording(path, out_rate), 16
    while at + 16 <= len(data):
        tag, frame, a, b = struct.unpack_from("<IIII", data, at)
        at += 16
        kind = chr(tag) if tag < 128 else "?"
        if kind in WITH_SAMPLES:
            size = a * 4
            if at + size > len(data):
                rec.truncated = True
                break
            if kind == "G":
                rec.handed.append((frame, rec.pairs()))
                rec.guest += data[at:at + size]
            else:
                rec.output += data[at:at + size]
            at += size
        elif kind == "R":
            if not rec.rates or rec.rates[-1][1] != a:
                rec.rates.append((rec.pairs(), a))
        elif kind == "I":
            rec.idle.append((frame, rec.pairs(), a))
        elif kind == "F":
            rec.frames = frame + 1
        elif kind == "L":
            rec.loads.append(frame)
    # A session that was killed leaves part of a record behind.
    rec.truncated = rec.truncated or at != len(data)
    return rec


def samples(data: bytes | bytearray) -> array.array:
    out = array.array("h", bytes(data))
    if sys.byteorder == "big":
        out.byteswap()
    return out


def first_difference(a: bytearray, b: bytearray) -> int | None:
    """The first differing pair within the common length."""
    size = min(len(a), len(b))
    if a[:size] == b[:size]:
        return None
    step = 1 << 16
    for at in range(0, size, step):
        if a[at:at + step] != b[at:at + step]:
            low = next(i for i in range(at, min(at + step, size)) if a[i] != b[i])
            return low // 4
    return None


def find_block(needle: bytes, hay: bytearray, around: int, reach: int) -> int | None:
    """Where the pairs `needle` occur in `hay` nearest to `around`, as a shift in pairs."""
    low = max(0, (around - reach) * 4)
    window = bytes(hay[low:(around + reach) * 4 + len(needle)])
    best, at = None, window.find(needle)
    while at >= 0:
        if at % 4 == 0:
            shift = (low + at) // 4 - around
            if best is None or abs(shift) < abs(best):
                best = shift
        at = window.find(needle, at + 1)
    return best


def shape(a: Recording, b: Recording, pair: int) -> tuple[str, dict[str, object]]:
    """What the difference at `pair` looks like: a recognised shape and its numbers."""
    rate = a.rate_at(pair) or 32000
    span = rate // 4
    left, right = samples(a.guest[pair * 4:(pair + span) * 4]), samples(b.guest[pair * 4:(pair + span) * 4])
    size = min(len(left), len(right))
    peak = max((abs(left[i] - right[i]) for i in range(size)), default=0)
    changed = sum(left[i] != right[i] or left[i + 1] != right[i + 1] for i in range(0, size, 2))
    facts: dict[str, object] = {"peak": peak, "changed_share": round(changed * 2 / size, 3) if size else 0.0}
    if size and any(left[:size]):
        swapped = 0
        for i in range(0, size, 2):
            if left[i] != right[i + 1] or left[i + 1] != right[i]:
                break
            swapped += left[i] != left[i + 1]
        if swapped >= 16:
            return "channels exchanged", facts
    if size and not any(right[:size]):
        return "B is silent", facts
    if size and not any(left[:size]):
        return "A is silent", facts
    # The same sound later or earlier in the other run: something was added or left out.
    probe = pair + span // 2
    block = bytes(a.guest[probe * 4:(probe + 256) * 4])
    if len(set(block)) > 8:
        shift = find_block(block, b.guest, probe, rate * 2)
        if shift:
            facts["shift_ms"] = round(shift * 1000 / rate, 1)
            return ("B has something more" if shift > 0 else "B lacks something"), facts
        if shift == 0:
            return "a short difference", facts
    return "other sound", facts


def seconds(rec: Recording, pair: int) -> float:
    """Machine time of a pair, from the rates in force (idle time not counted)."""
    total, rates = 0.0, rec.rates or [(0, 32000)]
    for i, (first, hz) in enumerate(rates):
        start = 0 if i == 0 else first
        end = rates[i + 1][0] if i + 1 < len(rates) else pair
        if pair <= start or hz == 0:
            break
        total += (min(pair, end) - start) / hz
    return total


def compare(a: Recording, b: Recording) -> list[dict[str, object]]:
    found: list[dict[str, object]] = []

    def add(kind: str, frame: int, text: str, **facts: object) -> None:
        found.append({"kind": kind, "frame": frame, "text": text, **facts})

    pair = first_difference(a.guest, b.guest)
    if pair is not None:
        what, facts = shape(a, b, pair)
        add("content", a.frame_of(pair),
            f"{what}, from {seconds(a, pair):.3f} s of sound (frame {a.frame_of(pair)} in A, {b.frame_of(pair)} in B)",
            shape=what, pair=pair, **facts)
    if a.rates != b.rates:
        i = next((i for i, (x, y) in enumerate(zip(a.rates, b.rates)) if x != y), min(len(a.rates), len(b.rates)))
        x, y = (r.rates[i] if i < len(r.rates) else None for r in (a, b))
        if [r[1] for r in a.rates] != [r[1] for r in b.rates]:
            where = min(r[0] for r in (x, y) if r)
            add("rate", a.frame_of(where), f"rate change {i}: {x[1] if x else 'none'} Hz in A, {y[1] if y else 'none'} Hz in B")
        elif pair is None:
            add("timing", a.frame_of(min(x[0], y[0])), f"the change to {x[1]} Hz comes at another sample")
    if len(a.guest) != len(b.guest) and pair is None:
        short, name = (a, "A") if len(a.guest) < len(b.guest) else (b, "B")
        diff = abs(a.pairs() - b.pairs())
        add("length", short.frame_of(short.pairs()), f"{name} ends {diff * 1000 / (a.rate_at(short.pairs()) or 32000):.1f} ms of sound earlier",
            pairs=diff)
    if pair is None:
        # How much had been handed over by each frame's end, up to where the shorter run stops.
        common = min(a.pairs(), b.pairs())

        def by_frame(rec: Recording) -> dict[int, int]:
            ends = [first for _, first in rec.handed[1:]] + [rec.pairs()]
            return {frame: min(end, common) for (frame, _), end in zip(rec.handed, ends)}
        x, y, had, late = by_frame(a), by_frame(b), [0, 0], None
        for frame in sorted(x.keys() | y.keys()):
            had = [x.get(frame, had[0]), y.get(frame, had[1])]
            if had[0] != had[1]:
                late = frame
                break
        if late is not None:
            add("timing", late, f"the same sound, handed over differently from frame {late}")
        elif len(a.guest) == len(b.guest) and a.output != b.output:
            where = first_difference(a.output, b.output)
            where = min(len(a.output), len(b.output)) // 4 if where is None else where
            add("output", 0, f"the frontend received other samples from {where / a.out_rate:.3f} s")
    return found


def clicks(rec: Recording) -> list[dict[str, object]]:
    """Steps in what the frontend received that the sound around them does not explain.

    A step counts when the samples beside it move far less and the 10 ms
    around it hold at most one more like it (a pop goes out and back). A loud
    waveform with steep edges repeats them, and so does noise.
    """
    data, found = samples(rec.output), []
    reach = rec.out_rate // 100
    for channel in (0, 1):
        line = data[channel::2]
        steps = [i for i in range(1, len(line)) if not -CLICK_STEP < line[i] - line[i - 1] < CLICK_STEP]
        last = -rec.out_rate
        for n, i in enumerate(steps):
            step = line[i] - line[i - 1]
            if i - last < reach or i < 8 or i > len(line) - 9:
                continue
            around = [abs(line[j] - line[j - 1]) for j in range(i - 7, i + 8) if abs(j - i) > 2]
            alike = sum(0 < abs(j - i) <= reach and abs(line[j] - line[j - 1]) * 2 >= abs(step)
                        for j in steps[max(0, n - 40):n + 40])
            if abs(step) > 8 * (max(around) + 32) and alike <= 1:
                last = i
                found.append({"seconds": round(i / rec.out_rate, 4), "channel": "LR"[channel], "step": step})
    return sorted(found, key=lambda c: c["seconds"])


def check(rec: Recording, fps: float) -> dict[str, object]:
    guest_time = seconds(rec, rec.pairs())
    idle_time = sum(n / (rec.rate_at(first) or 32000) for _, first, n in rec.idle)
    found = clicks(rec)
    machine = rec.frames / fps
    return {"file": rec.path.name, "frames": rec.frames, "seconds": round(machine, 2),
            "sound_seconds": round(guest_time, 3), "idle_seconds": round(idle_time, 3),
            "delivered_seconds": round(len(rec.output) / 4 / rec.out_rate, 3),
            "rates": [hz for _, hz in rec.rates], "hand_overs": len(rec.handed),
            "clicks": len(found), "first_clicks": found[:8], "truncated": rec.truncated}


def recordings(path: Path) -> dict[str, Path]:
    results = path / "results.jsonl"
    if results.is_file():
        found, conditions = {}, {}
        for line in results.read_text().splitlines():
            if not line.strip():
                continue
            record = json.loads(line)
            scenario, condition = record["scenario"], record.get("condition")
            if conditions.setdefault(scenario, condition) != condition:
                raise RecordingError(f"{path}: {scenario} ran under two conditions; compare runs with one each")
            # A scenario run again replaces its earlier record, also when it left
            # no sound: the session may have died before the core opened its file.
            found.pop(scenario, None)
            sound = path / record["bundle"] / record["audio"] if record.get("audio") else None
            if sound and sound.is_file() and sound.stat().st_size >= 16:
                found[scenario] = sound
        if not found:
            raise RecordingError(f"{path}: the run has no sound (run_scenarios.py --record-audio)")
        return found
    if path.is_dir():
        found = {str(p.relative_to(path)): p for p in sorted(path.rglob("*.n64audio"))}
        if not found:
            raise RecordingError(f"{path}: no recordings")
        return found
    return {"": path}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("a", type=Path)
    parser.add_argument("b", type=Path, nargs="?")
    parser.add_argument("--check", action="store_true", help="look for faults in one recording or directory")
    parser.add_argument("--wav", action="store_true", help="write recording A's output to B as a WAV file")
    parser.add_argument("--allow", default="", help="comma-separated kinds that do not fail: " + ", ".join(KINDS))
    parser.add_argument("--fps", type=float, default=60.0, help="frames a second, for --check (50 for PAL)")
    parser.add_argument("--json", action="store_true", help="one JSON object per recording")
    args = parser.parse_args(argv)
    allowed = {kind for kind in args.allow.split(",") if kind}
    if allowed - set(KINDS):
        parser.error(f"--allow: unknown kind {', '.join(sorted(allowed - set(KINDS)))}")
    try:
        if args.check:
            failed = False
            for path in recordings(args.a).values():
                result = check(load(path), args.fps)
                failed |= bool(result["clicks"]) or bool(result["truncated"])
                print(json.dumps(result))
            return int(failed)
        if args.b is None:
            parser.error("two recordings are needed")
        if args.wav:
            rec = load(args.a)
            with wave.open(str(args.b), "wb") as out:
                out.setnchannels(2)
                out.setsampwidth(2)
                out.setframerate(rec.out_rate)
                out.writeframes(bytes(rec.output))
            return 0
        a, b = recordings(args.a), recordings(args.b)
        if args.a.is_dir() != args.b.is_dir():
            parser.error("compare two files or two directories")
        failed = False
        for name in sorted(a.keys() | b.keys()):
            if name not in a or name not in b:
                found = [{"kind": "length", "frame": 0, "text": f"no recording in {'A' if name not in a else 'B'}"}]
            else:
                found = compare(load(a[name]), load(b[name]))
            found.sort(key=lambda d: KINDS.index(d["kind"]))
            failed |= any(d["kind"] not in allowed for d in found)
            label = name or args.a.name
            if args.json:
                print(json.dumps({"name": label, "differences": found}))
            elif found:
                print(f"{label}: " + "; ".join(f"{d['kind']}: {d['text']}" for d in found))
            else:
                print(f"{label}: same")
        return int(failed)
    except (OSError, RecordingError) as error:
        print(f"compare_audio: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
