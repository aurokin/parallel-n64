"""tools/regression/compare_arms.py: pairing, pixel counts, state checks and the shipped-arm classes."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

REPO = Path(__file__).resolve().parents[3]
TOOL = REPO / "tools/regression/compare_arms.py"
sys.path.insert(0, str(REPO / "tools"))
from regression import compare_arms  # noqa: E402
import savestate_bridge as bridge  # noqa: E402

STATE_SIZE = bridge.RDRAM + bridge.RDRAM_SIZE + 64


def png(width, height, pixels, filter_type=0):
    """An RGB PNG; pixels maps (x, y) to a colour, the rest is black. filter_type 1 (Sub) exercises unfiltering."""
    rows = bytearray()
    for y in range(height):
        row = bytearray()
        for x in range(width):
            row += bytes(pixels.get((x, y), (0, 0, 0)))
        if filter_type == 1:
            row = bytearray((row[i] - (row[i - 3] if i >= 3 else 0)) & 0xFF for i in range(len(row)))
        rows += bytes([filter_type]) + row

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(rows))) + chunk(b"IEND", b""))


def rzip(body: bytes) -> bytes:
    packed = zlib.compress(body)
    return b"#RZIPv\x01#" + struct.pack("<IQ", 1 << 24, len(body)) + struct.pack("<I", len(packed)) + packed


def residency(**changed):
    return {"mode": "sync", "budget": 8 << 30, "resident": 3, "uploads": 3, "evictions": 0, "refused_saturated": 0,
            "refused_too_large": 0, "refused_deferred": 0, "decode_failures": 0, "load_ms_total": 1.5,
            "load_ms_max_frame": 0.75, **changed}


class CompareArmsContract(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def arm(self, name, scenarios, mode="on", profile="hires-gating"):
        """A run directory: scenarios maps id -> dict(captures={frame: pixels}, state=bytes, **record overrides)."""
        run = self.root / name
        lines = []
        for scenario, spec in scenarios.items():
            bundle = run / "bundles" / scenario
            (bundle / "captures").mkdir(parents=True)
            (bundle / "states/ParaLLEish").mkdir(parents=True)
            (bundle / "states/ParaLLEish/game.state2").write_bytes(rzip(spec.get("state", bytes(STATE_SIZE))))
            checkpoints = []
            for frame, pixels in spec.get("captures", {30: {}}).items():
                path = bundle / "captures" / f"shot-{frame}.png"
                path.write_bytes(png(4, 3, pixels, spec.get("filter", 0)))
                checkpoints.append({"after_frames": frame, "ram": spec.get("ram", {"cue": "00"}),
                                    "capture_path": str(path.relative_to(run)),
                                    "capture_sha256": compare_arms.__name__ + str(sorted(pixels.items()))})
            record = {"scenario": scenario, "mode": mode, "exit_class": "clean", "core_sha256": "c" * 64,
                      "pack_sha256": "p" * 64, "bundle": str(bundle.relative_to(run)), "wall_seconds": 10.0,
                      "option_profile": profile, "checkpoints": checkpoints,
                      "options": {"gate": {"name": "options", "status": "pass"},
                                  "effective": {"parallel-n64-parallel-rdp-hirestex": "enabled"},
                                  "effective_sha256": profile},
                      "hires": {"provider": "on", "entries": 12, "hits": 4, "misses": 1, "draw_hits": 3,
                                "residency": residency()}}
            for key, value in spec.items():
                if key not in ("captures", "state", "ram", "filter"):
                    record[key] = value
            lines.append(json.dumps(record))
        run.mkdir(parents=True, exist_ok=True)
        (run / "results.jsonl").write_text("\n".join(lines) + "\n")
        return run

    def test_png_decoder_counts_differing_pixels_through_filters(self):
        a, b = self.root / "a.png", self.root / "b.png"
        a.write_bytes(png(4, 3, {(1, 1): (10, 20, 30)}, filter_type=1))
        b.write_bytes(png(4, 3, {(1, 1): (10, 20, 31), (3, 2): (255, 0, 0)}))
        self.assertEqual(compare_arms.pixel_diff(a, b), {"pixels": 2, "of": 12, "max_channel_delta": 255})
        b.write_bytes(png(5, 3, {}))
        self.assertIsNone(compare_arms.pixel_diff(a, b)["pixels"])

    def test_shipped_arm_classes(self):
        moved = {30: {(0, 0): (9, 9, 9)}}
        drifted = bytearray(STATE_SIZE)
        drifted[bridge.RDRAM + 16] = 1
        gating = self.arm("gating", {s: {} for s in ("same", "fallback", "residency", "lookup", "state")})
        shipped = self.arm("shipped", {
            "same": {},
            "fallback": {"captures": moved},
            "residency": {"captures": moved, "hires": {"provider": "on", "entries": 12, "hits": 4, "misses": 1,
                                                       "draw_hits": 3, "residency": residency(refused_saturated=2)}},
            "lookup": {"hires": {"provider": "off", "entries": 0, "hits": 0, "misses": 0, "draw_hits": 0,
                                 "residency": residency(resident=0)}},
            "state": {"state": bytes(drifted)},
        }, profile="hires-shipped")
        report = {e["scenario"]: e for e in compare_arms.compare(gating, shipped, "hires-shipped")}
        self.assertEqual({k: e["class"] for k, e in report.items()}, {
            "same": "same", "fallback": "generic-fallback-in-replaced-draws", "residency": "residency-differs",
            "lookup": "pack-lookup-failed", "state": "state-differs"})
        self.assertEqual(report["fallback"]["captures"][0]["pixels"], 1)
        self.assertEqual(report["state"]["state"]["end_state"], "RDRAM differs")
        self.assertEqual(report["same"]["options"]["a"]["profile"], "hires-gating")
        done = subprocess.run([sys.executable, str(TOOL), str(gating), str(shipped), "--kind", "hires-shipped",
                               "--json", str(self.root / "report.json")], capture_output=True, text=True, timeout=60)
        self.assertEqual(done.returncode, 0, done.stderr)  # report-only
        high = [line for line in done.stdout.splitlines() if line.startswith("HIGH ")]
        self.assertEqual(len(high), 3, done.stdout)
        self.assertTrue(any("generic-fallback-in-replaced-draws" in line and "fallback" in line for line in high))
        self.assertEqual(len(json.loads((self.root / "report.json").read_text())), 5)

    def test_requirements_fail_the_exit_status(self):
        drifted = bytearray(STATE_SIZE)
        drifted[0] = 1  # outside RDRAM
        a = self.arm("lod-off", {"s": {}}, mode="off", profile="enhanced-4x+native-lod-off")
        b = self.arm("lod-on", {"s": {"captures": {30: {(2, 2): (1, 1, 1)}}}}, mode="off", profile="enhanced-4x")
        c = self.arm("drift", {"s": {"state": bytes(drifted)}}, mode="off", profile="enhanced-4x")
        run = lambda *args: subprocess.run([sys.executable, str(TOOL), *map(str, args)], capture_output=True,
                                           text=True, timeout=60)
        self.assertEqual(run(a, b, "--require-same-state").returncode, 0)
        self.assertEqual(run(a, b, "--require-same-captures").returncode, 1)
        done = run(a, c, "--require-same-state")
        self.assertEqual(done.returncode, 1)
        self.assertIn("differs outside RDRAM", done.stdout)
        self.assertEqual(run(a, a).returncode, 2)

    def test_unpaired_or_unclean_records_are_not_comparable(self):
        a = self.arm("a", {"s": {}, "only-a": {}})
        b = self.arm("b", {"s": {"exit_class": "capture-failed"}})
        report = {e["scenario"]: e for e in compare_arms.compare(a, b, "hires-shipped")}
        self.assertEqual({k: e["class"] for k, e in report.items()}, {"s": "not-comparable", "only-a": "not-comparable"})
        c = self.arm("c", {"s": {"core_sha256": "d" * 64}})
        self.assertIn("core sha256", compare_arms.compare(a, c)[1]["problems"][0])


if __name__ == "__main__":
    unittest.main()
