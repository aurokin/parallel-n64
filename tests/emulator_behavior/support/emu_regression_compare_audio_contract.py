#!/usr/bin/env python3
"""compare_audio.py names each kind of difference on recordings made here."""
import json
import math
import struct
import subprocess
import sys
import tempfile
import wave
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tools" / "regression"))
import compare_audio  # noqa: E402

RATE, FRAMES, PER_FRAME = 32000, 120, 533


def tone(count, start=0):
    """Two channels that never repeat within a second: a sweep each."""
    out = []
    for i in range(start, start + count):
        t = i / RATE
        out.append((int(9000 * math.sin(2 * math.pi * (300 + 170 * t) * t)), int(7000 * math.sin(2 * math.pi * (500 + 230 * t) * t))))
    return out


def record(tag, frame, a=0, b=0, pairs=()):
    return struct.pack("<IIII", ord(tag), frame, a, b) + b"".join(struct.pack("<hh", *p) for p in pairs)


def recording(path, pairs, *, rate=RATE, cut=PER_FRAME, late=0, output=None, tail=b""):
    """`pairs` handed over `cut` to a frame, `late` frames after they played."""
    data = [b"N64AUDIO", struct.pack("<II", 1, 44100), record("R", 0, rate, 16)]
    out = output if output is not None else pairs
    for frame in range(FRAMES + late):
        chunk = pairs[(frame - late) * cut:(frame - late + 1) * cut] if frame >= late else []
        if chunk:
            data += [record("G", frame, len(chunk), 0x1000, chunk)]
            sent = out[(frame - late) * cut:(frame - late + 1) * cut]
            data += [record("O", frame, len(sent), 0, sent)]
        data.append(record("F", frame))
    path.write_bytes(b"".join(data) + tail)
    return path


def main():
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        base = tone(FRAMES * PER_FRAME)
        a = recording(d / "a.n64audio", base)

        def kinds(other):
            return [(x["kind"], x.get("shape")) for x in compare_audio.compare(compare_audio.load(a), compare_audio.load(other))]

        assert kinds(recording(d / "same.n64audio", base)) == []
        at = 30000
        assert kinds(recording(d / "swap.n64audio", base[:at] + [(r, l) for l, r in base[at:]])) == [("content", "channels exchanged")]
        assert kinds(recording(d / "mute.n64audio", base[:at] + [(0, 0)] * (len(base) - at))) == [("content", "B is silent")]
        assert kinds(recording(d / "lost.n64audio", base[:at] + base[at + 320:])) == [("content", "B lacks something")]
        assert kinds(recording(d / "more.n64audio", base[:at] + [(0, 0)] * 320 + base[at:]))[0] == ("content", "B has something more")
        assert kinds(recording(d / "pop.n64audio", base[:at] + [(20000, 0)] * 8 + base[at + 8:])) == [("content", "a short difference")]
        assert kinds(recording(d / "rate.n64audio", base, rate=22050))[0] == ("rate", None)
        assert kinds(recording(d / "short.n64audio", base[:-2000])) == [("length", None)]
        # The same sound two frames later.
        assert kinds(recording(d / "late.n64audio", base, late=2))[0] == ("timing", None)
        other = list(base)
        other[500] = (0, 0)
        assert kinds(recording(d / "out.n64audio", base, output=other)) == [("output", None)]

        # The report places a difference in time and in frames.
        found = compare_audio.compare(compare_audio.load(a), compare_audio.load(d / "lost.n64audio"))[0]
        assert found["pair"] == at and found["frame"] == at // PER_FRAME and found["shift_ms"] == -10.0, found

        # A click is a step the sound around it does not explain; loud sound is not one.
        assert compare_audio.clicks(compare_audio.load(a)) == []
        loud = [(32000 if i % 40 < 20 else -32000, 0) for i in range(len(base))]
        assert compare_audio.clicks(compare_audio.load(recording(d / "square.n64audio", loud))) == []
        jump = base[:at] + [(l // 2 + 15000, r) for l, r in base[at:]]
        hits = compare_audio.clicks(compare_audio.load(recording(d / "jump.n64audio", jump)))
        assert [(h["seconds"], h["channel"]) for h in hits] == [(round(at / 44100, 4), "L")], hits

        # A killed session leaves part of a record: what is whole still counts.
        cut = recording(d / "cut.n64audio", base, tail=record("G", FRAMES, 100, 0, base[:40]))
        assert compare_audio.load(cut).truncated and compare_audio.load(cut).guest == compare_audio.load(a).guest

        def run(*args):
            done = subprocess.run([sys.executable, str(ROOT / "tools/regression/compare_audio.py"), *map(str, args)],
                                  capture_output=True, text=True, check=False)
            return done.returncode, done.stdout + done.stderr
        assert run(a, d / "same.n64audio")[0] == 0
        rc, text = run(a, d / "swap.n64audio")
        assert rc == 1 and "channels exchanged, from 0.938 s" in text and f"frame {at // PER_FRAME}" in text, text
        assert run(a, d / "late.n64audio")[0] == 1 and run("--allow", "timing", a, d / "late.n64audio")[0] == 0
        assert run(a, d / "missing.n64audio")[0] == 2 and run("--allow", "nonsense", a, a)[0] == 2
        (d / "bad.n64audio").write_bytes(b"not one")
        assert run(a, d / "bad.n64audio")[0] == 2
        # Directories are matched by name; a recording only one side has is a difference.
        for side in ("x", "y"):
            (d / side).mkdir()
            recording(d / side / "one.n64audio", base)
        assert run(d / "x", d / "y")[0] == 0
        recording(d / "x" / "two.n64audio", base)
        rc, text = run(d / "x", d / "y")
        assert rc == 1 and "two.n64audio: length: no recording in B" in text, text
        # Runs of run_scenarios.py are matched by scenario, wherever their bundles
        # are; a scenario run again counts once, and one without sound not at all.
        for side, last in (("run1", base), ("run2", base[:-2000])):
            rows = []
            for bundle, scenario, sound in (("old", "dam", base[:-900]), (side + "-b", "dam", last), ("c", "menu", None)):
                if sound:
                    (d / side / bundle / "system").mkdir(parents=True)
                    recording(d / side / bundle / "system" / "audio.n64audio", sound)
                rows.append({"scenario": scenario, "bundle": bundle, "audio": "system/audio.n64audio" if sound else None})
            (d / side / "results.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
        assert run(d / "run1", d / "run1")[0] == 0
        rc, text = run(d / "run1", d / "run2")
        assert rc == 1 and text.startswith("dam: length: ") and "menu" not in text, text
        # A scenario whose last session left no sound is a difference, not the end of
        # the comparison and not its earlier sound; two conditions cannot be told apart.
        with (d / "run1" / "results.jsonl").open("a") as rows:
            rows.write(json.dumps({"scenario": "eel", "bundle": "old", "audio": "system/audio.n64audio"}) + "\n")
        full = (d / "run1" / "results.jsonl").read_text()

        def then(**row: object) -> tuple[int, str]:
            (d / "run2" / "results.jsonl").write_text(full + json.dumps(row) + "\n")
            return run(d / "run1", d / "run2")
        for bundle, sound in (("c", None), ("died", "system/audio.n64audio")):
            rc, text = then(scenario="dam", bundle=bundle, audio=sound)
            assert rc == 1 and "dam: length: no recording in B" in text and "eel: " in text, text
        assert then(scenario="dam", bundle="old", audio="system/audio.n64audio", condition="other")[0] == 2
        (d / "run2" / "results.jsonl").write_text(json.dumps({"scenario": "dam", "bundle": "old", "audio": None}))
        assert run(d / "run1", d / "run2")[0] == 2
        assert run("--wav", a, d / "a.wav")[0] == 0
        with wave.open(str(d / "a.wav")) as w:
            assert (w.getframerate(), w.getnchannels(), w.getnframes()) == (44100, 2, len(base))
    print("ok")


if __name__ == "__main__":
    main()
