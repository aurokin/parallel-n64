"""Check the conformance-ROM decoders, manifest and runner without an emulator.

The decoders read verdicts out of synthetic M64+SAVE bodies laid out like this
core's states (little-endian RDRAM words, VI registers, GPRs); the runner runs
against a fake adapter that serves prepared end states. The per-sub-test
expectation checks live in emu_conformance_expectations_contract.py and run
from here, this file being the registered test.
"""
import hashlib
import io
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
import urllib.error
import zlib

REPO = Path(__file__).resolve().parents[3]
TOOLS = REPO / "tools"
sys.path.insert(0, str(TOOLS))
from conformance import run_test_roms as runner
from conformance import conditions, decoders, expectations, fetch_test_roms  # noqa: E402
from conformance.decoders import GPRS, PATTERNS, VI_ORIGIN, VI_STATUS, VI_WIDTH, VI_Y_SCALE  # noqa: E402
from savestate_bridge import RDRAM  # noqa: E402
sys.path.insert(0, str(Path(__file__).resolve().parent))
from emu_conformance_expectations_contract import ComparisonContract, ParityContract, UpdateContract  # noqa: E402,F401

RUNNER = TOOLS / "conformance" / "run_test_roms.py"
MANIFEST = TOOLS / "conformance" / "test_roms.json"
FB = 0x100000


class Body:
    """A synthetic state body; RDRAM writes take N64 (big-endian) bytes."""

    def __init__(self) -> None:
        self.data = bytearray(GPRS + 32 * 8)
        self.data[:8] = b"M64+SAVE"

    def rdram(self, address: int, payload: bytes) -> None:
        assert address % 4 == 0 and len(payload) % 4 == 0
        for i in range(0, len(payload), 4):
            (word,) = struct.unpack(">I", payload[i:i + 4])
            struct.pack_into("<I", self.data, RDRAM + address + i, word)

    def vi(self, origin: int, width: int) -> None:
        struct.pack_into("<I", self.data, VI_ORIGIN, origin)
        struct.pack_into("<I", self.data, VI_WIDTH, width)

    def vi_mode(self, status: int, y_scale: int) -> None:
        struct.pack_into("<I", self.data, VI_STATUS, status)
        struct.pack_into("<I", self.data, VI_Y_SCALE, y_scale)

    def gpr(self, index: int, value: int) -> None:
        struct.pack_into("<q", self.data, GPRS + 8 * index, value)

    def cell(self, x: int, y: int, text: str, width: int) -> None:
        for row, pixels in enumerate(PATTERNS[text]):
            self.rdram(FB + ((y + row) * width + x) * 4, pixels)

    def bytes(self) -> bytes:
        return bytes(self.data)


def krom_body(cells, width=640) -> bytes:
    body = Body()
    body.vi(0xA0000000 | FB, width)
    for x, y, text in cells:
        body.cell(x, y, text, width)
    return body.bytes()


class DecoderContract(unittest.TestCase):
    REFERENCE = [[528, 32, "PASS"], [528, 56, "PASS"], [88, 56, "PASS"]]

    def test_krom_matches_reference_cells(self):
        verdict = decoders.decode_krom(krom_body(self.REFERENCE), self.REFERENCE)
        self.assertEqual(verdict.status, "pass", verdict.detail)
        self.assertEqual(verdict.observed["pass_cells"], 3)

    def test_krom_fail_cell_fails(self):
        cells = self.REFERENCE[:2] + [[88, 56, "FAIL"]]
        verdict = decoders.decode_krom(krom_body(cells), self.REFERENCE)
        self.assertEqual(verdict.status, "fail")
        self.assertIn("(88,56)", verdict.detail)

    def test_krom_compares_counts_not_positions(self):
        # Upstream screenshots can sit a pixel or two off the framebuffer grid.
        shifted = [[x, y + 1, text] for x, y, text in self.REFERENCE]
        self.assertEqual(decoders.decode_krom(krom_body(self.REFERENCE), shifted).status, "pass")

    def test_krom_missing_rows_are_incomplete(self):
        verdict = decoders.decode_krom(krom_body(self.REFERENCE[:1]), self.REFERENCE)
        self.assertEqual(verdict.status, "incomplete")

    def test_krom_uses_vi_width_as_stride(self):
        cells = [[16, 8, "PASS"]]
        self.assertEqual(decoders.decode_krom(krom_body(cells, width=400), cells).status, "pass")
        # A cell drawn with another stride is not a cell.
        body = Body()
        body.vi(FB, 640)
        body.cell(16, 8, "PASS", 400)
        self.assertEqual(decoders.decode_krom(body.bytes(), cells).status, "incomplete")

    def test_krom_cell_split_across_rows_is_not_found(self):
        width = 320
        fb = bytearray(width * 16 * 4)
        for row, pixels in enumerate(PATTERNS["PASS"]):
            start = ((row + 1) * width - 8) * 4  # starts 8 pixels before the right edge
            fb[start:start + len(pixels)] = pixels
        self.assertEqual(decoders.find_krom_cells(bytes(fb), width), [])

    def test_dillon_reads_r30(self):
        for value, status in ((-1, "pass"), (0, "incomplete"), (7, "fail")):
            body = Body()
            body.gpr(30, value)
            body.gpr(29, -1)
            self.assertEqual(decoders.decode_dillon(body.bytes()).status, status, value)

    def systemtest_body(self, *texts: str) -> bytes:
        body = Body()
        address = 0x200000
        for text in texts:
            raw = text.encode() + b"\x00" * (-len(text) % 4 or 4)
            body.rdram(address, raw)
            address += len(raw) + 64
        return body.bytes()

    def test_systemtest_summary_and_failed_names(self):
        passed = self.systemtest_body(
            "n64-systemtest 3.0.0 (base=1 timing=0 cycle=0 cp0-hazards=0)\n"
            "Finished in 12.40s. Base: Failed 0 of 1125 tests (100% success rate)\n")
        verdict = decoders.decode_systemtest(passed)
        self.assertEqual((verdict.status, verdict.observed["total"]), ("pass", 1125))

        failed = self.systemtest_body(
            "Test 'TLB: Read after 4k page' failed: expected TLBL\n",
            "Test 'Syscall'(1) failed with exception: Reserved\n",
            "Finished in 12.40s. Base: Failed 2 of 1125 tests (99% success rate)\n")
        verdict = decoders.decode_systemtest(failed)
        self.assertEqual(verdict.status, "fail")
        self.assertEqual(verdict.observed["failed_tests"], ["Syscall(1)", "TLB: Read after 4k page"])

        self.assertEqual(decoders.decode_systemtest(Body().bytes()).status, "incomplete")

    SYSTEMTEST_LOG = (
        "[libretro INFO] mupen64plus: isviewer: Running StartupTest...\n"
        "[libretro INFO] mupen64plus: isviewer: Running RSP BREAK (within delay slot of a branch that wasn't taken)...\n"
        "[libretro INFO] mupen64plus: isviewer: Running MULT...\n"
        "[libretro INFO] mupen64plus: isviewer: Test 'MULT' with '(1, 2)' failed: a == b expected, but a=[\n"
        "[libretro INFO] mupen64plus: isviewer:     0x1,\n"
        "[libretro INFO] mupen64plus: isviewer: ]. Result\n"
        "[libretro INFO] mupen64plus: isviewer: \n"
        "[libretro INFO] mupen64plus: isviewer: Test 'MULT' with '(3, 4)' failed with exception: Overflow\n")

    def test_systemtest_log_lists_every_test(self):
        log = self.SYSTEMTEST_LOG + (
            "[libretro INFO] mupen64plus: isviewer: n64-systemtest 3.0.0 (base=1 timing=0 cycle=0 cp0-hazards=0)\n"
            "[libretro INFO] mupen64plus: isviewer: Finished in 9.10s. Base: Failed 2 of 4 tests (50% success rate)\n")
        verdict = decoders.decode("systemtest", Body().bytes(), {}, log)
        self.assertEqual(verdict.status, "fail", verdict.detail)
        self.assertEqual((verdict.observed["failed"], verdict.observed["total"]), (2, 4))
        statuses = {t["name"]: t["status"] for t in verdict.observed["tests"]}
        self.assertEqual(statuses, {"StartupTest": "pass", "MULT": "fail",
                                    "RSP BREAK (within delay slot of a branch that wasn't taken)": "pass"})
        mult = verdict.observed["tests"][2]["failures"]
        self.assertEqual(len(mult), 2)
        self.assertTrue(mult[0].startswith("with '(1, 2)' failed: a == b expected") and mult[0].endswith("]. Result"))
        self.assertEqual(mult[1], "with '(3, 4)' failed with exception: Overflow")

    def test_systemtest_log_names_where_the_rom_stopped(self):
        verdict = decoders.decode("systemtest", Body().bytes(), {}, self.SYSTEMTEST_LOG)
        self.assertEqual(verdict.status, "incomplete")
        self.assertEqual(verdict.observed["stopped_in"], "MULT")
        self.assertEqual(verdict.observed["tests"][2]["status"], "unfinished")
        # Without IS-Viewer lines the RDRAM scan still applies.
        state = self.systemtest_body("Finished in 1.00s. Base: Failed 0 of 3 tests (100% success rate)\n")
        self.assertEqual(decoders.decode("systemtest", state, {}, "no viewer output\n").status, "pass")

    def test_systemtest_feature_build_summaries(self):
        # Feature builds report their own categories, the first on the
        # "Finished in" line and the rest on the lines after it.
        log = ("[x] isviewer: Running Timing: Just NOPs...\n"
               "[x] isviewer: Test 'Timing: Just NOPs' with '3' failed: Measured cycles: 23 expected 3\n"
               "[x] isviewer: Running Count (overflow)...\n"
               "[x] isviewer: n64-systemtest 3.0.0 (base=0 timing=1 cycle=1 cp0-hazards=0)\n"
               "[x] isviewer: Finished in 0.50s. Timing: Failed 1 of 2 tests (50% success rate)\n"
               "[x] isviewer: Cycle: Failed 0 of 6 tests (100% success rate)\n"
               "[x] isviewer: \n")
        verdict = decoders.decode("systemtest", Body().bytes(), {}, log)
        self.assertEqual(verdict.status, "fail", verdict.detail)
        self.assertEqual(verdict.observed["categories"], {"Timing": [1, 2], "Cycle": [0, 6]})
        self.assertEqual((verdict.observed["failed"], verdict.observed["total"]), (1, 8))
        self.assertEqual(verdict.observed["failed_tests"], ["Timing: Just NOPs"])
        empty = decoders.decode("systemtest", Body().bytes(), {}, "[x] isviewer: Done, but no tests were executed\n")
        self.assertEqual(empty.status, "fail")
        state = self.systemtest_body("Finished in 0.50s. CP0-hazards: Failed 2 of 5 tests (60% success rate)\n")
        verdict = decoders.decode_systemtest(state)
        self.assertEqual((verdict.status, verdict.observed["categories"]), ("fail", {"CP0-hazards": [2, 5]}))

    def test_isviewer_pieces_are_joined(self):
        log = ("x isviewer+ Test 'a' fai\n"
               "unrelated line\n"
               "x isviewer: led: why\n")
        self.assertEqual(decoders.isviewer_lines(log), ["Test 'a' failed: why"])

    def test_rejects_foreign_body(self):
        with self.assertRaises(decoders.DecodeError):
            decoders.decode_dillon(b"RASTATE\x01" + bytes(64))


def png(width: int, height: int, pixels, channels: int = 3, filters=(0,)) -> bytes:
    """An 8-bit RGB (or RGBA) PNG; row y uses filters[y % len(filters)]."""
    stride = width * channels
    raw, previous = bytearray(), bytes(stride)
    for y in range(height):
        row = bytes(v for x in range(width) for v in (pixels(x, y) + (255,))[:channels])
        kind = filters[y % len(filters)]
        out = bytearray()
        for i, value in enumerate(row):
            a = row[i - channels] if i >= channels else 0
            b = previous[i]
            c = previous[i - channels] if i >= channels else 0
            if kind == 4:
                p = a + b - c
                predictor = min((abs(p - a), 0, a), (abs(p - b), 1, b), (abs(p - c), 2, c))[2]
            else:
                predictor = (0, a, b, (a + b) // 2)[kind]
            out.append((value - predictor) & 0xFF)
        raw += bytes([kind]) + out
        previous = row

    def chunk(kind: bytes, payload: bytes) -> bytes:
        return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload))

    header = struct.pack(">IIBBBBB", width, height, 8, 2 if channels == 3 else 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(bytes(raw)))
            + chunk(b"IEND", b""))


def rgba5551(r: int, g: int, b: int) -> int:
    return (r << 11) | (g << 6) | (b << 1) | 1


def expand5(v: int) -> int:
    return (v << 3) | (v >> 2)


def y_scale_for(rows: int) -> int:
    """The smallest VI Y scale that shows `rows` framebuffer rows on a 240-line field."""
    return -(-rows * 1024 // 240)


def image_body(width: int, height: int, pixel_at, bpp: int = 16) -> bytes:
    """A state whose VI shows a width x height colour image of 5-bit (r, g, b) pixels at FB."""
    body = Body()
    body.vi(0xA0000000 | FB, width)
    body.vi_mode(2 if bpp == 16 else 3, y_scale_for(height))
    if bpp == 16:
        words = [rgba5551(*pixel_at(x, y)) for y in range(height) for x in range(width)]
        if len(words) % 2:
            words.append(0)
        body.rdram(FB, struct.pack(f">{len(words)}H", *words))
    else:
        body.rdram(FB, b"".join(bytes(pixel_at(x, y)) + b"\xff" for y in range(height) for x in range(width)))
    return body.bytes()


class KromImageContract(unittest.TestCase):
    W, H = 8, 6

    @staticmethod
    def scene(x, y):
        return ((x * 4) & 31, (y * 5) & 31, (x + y) & 31)

    def reference(self, scale=(1, 1), **kwargs):
        sx, sy = scale
        return png(self.W * sx, self.H * sy,
                   lambda x, y: tuple(map(expand5, self.scene(x // sx, y // sy))), **kwargs)

    def test_read_png_undoes_every_filter(self):
        pixels = lambda x, y: ((x * 37 + y) & 255, (y * 91) & 255, (x * y * 13) & 255)  # noqa: E731
        for channels in (3, 4):
            width, height, rows = decoders.read_png(png(5, 5, pixels, channels, filters=(0, 1, 2, 3, 4)))
            self.assertEqual((width, height), (5, 5))
            self.assertEqual(rows, [bytes(v for x in range(5) for v in pixels(x, y)) for y in range(5)], channels)

    def test_16bpp_image_equal_to_reference_passes(self):
        verdict = decoders.decode_krom_image(image_body(self.W, self.H, self.scene), self.reference())
        self.assertEqual(verdict.status, "pass", verdict.detail)
        self.assertEqual((verdict.observed["width"], verdict.observed["height"]), (self.W, self.H))

    def test_one_channel_step_fails_and_is_located(self):
        changed = lambda x, y: (1, 2, 3) if (x, y) == (5, 4) else self.scene(x, y)  # noqa: E731
        verdict = decoders.decode_krom_image(image_body(self.W, self.H, changed), self.reference())
        self.assertEqual(verdict.status, "fail")
        self.assertEqual(verdict.observed["differing_pixels"], 1)
        self.assertEqual(verdict.observed["first_differences"][0]["x"], 5)
        self.assertEqual(verdict.observed["difference_box"], [5, 4, 5, 4])

    def test_reference_off_the_5bit_grid_never_matches(self):
        # A picture of a filtered or blended VI output is not this framebuffer; there is no tolerance.
        reference = png(self.W, self.H, lambda x, y: tuple(map(expand5, self.scene(x, y)))
                        if (x, y) != (0, 0) else (expand5(self.scene(0, 0)[0]) ^ 1, *map(expand5, self.scene(0, 0)[1:])))
        self.assertEqual(decoders.decode_krom_image(image_body(self.W, self.H, self.scene), reference).status, "fail")

    def test_32bpp_compares_eight_bit_channels(self):
        scene = lambda x, y: (x * 30, y * 40, 200)  # noqa: E731
        reference = png(self.W, self.H, scene)
        body = image_body(self.W, self.H, scene, bpp=32)
        self.assertEqual(decoders.decode_krom_image(body, reference).status, "pass")
        off = image_body(self.W, self.H, lambda x, y: (x * 30, y * 40, 201), bpp=32)
        self.assertEqual(decoders.decode_krom_image(off, reference).observed["differing_pixels"], self.W * self.H)

    def test_enlarged_reference_is_reduced_only_when_pixel_replicated(self):
        body = image_body(self.W, self.H, self.scene)
        self.assertEqual(decoders.decode_krom_image(body, self.reference(scale=(2, 2))).status, "pass")
        self.assertEqual(decoders.decode_krom_image(body, self.reference(scale=(2, 1))).status, "pass")
        smooth = png(self.W * 2, self.H * 2, lambda x, y: (x, y, 0))
        with self.assertRaisesRegex(decoders.DecodeError, "pixel-replicated"):
            decoders.decode_krom_image(body, smooth)
        with self.assertRaisesRegex(decoders.DecodeError, "whole multiple"):
            decoders.decode_krom_image(body, png(self.W + 1, self.H, lambda x, y: (0, 0, 0)))

    def grabbed_reference(self, scene, repeated_row):
        """A picture that shows `repeated_row` twice and loses the last row, as the 2014 grabber did."""
        return png(self.W, self.H, lambda x, y: tuple(map(expand5, scene(x, y if y <= repeated_row else y - 1))))

    def test_duplicated_scanline_reference_passes_only_when_marked(self):
        body, reference = image_body(self.W, self.H, self.scene), self.grabbed_reference(self.scene, 2)
        self.assertEqual(decoders.decode_krom_image(body, reference).status, "fail")
        verdict = decoders.decode_krom_image(body, reference, duplicated_scanlines=True)
        self.assertEqual(verdict.status, "pass", verdict.detail)
        self.assertEqual(verdict.observed["duplicated_reference_rows"], [3])

    def test_aligned_rows_are_still_compared_exactly(self):
        changed = lambda x, y: (1, 2, 3) if (x, y) == (6, 1) else self.scene(x, y)  # noqa: E731
        verdict = decoders.decode_krom_image(image_body(self.W, self.H, changed),
                                             self.grabbed_reference(self.scene, 2), duplicated_scanlines=True)
        self.assertEqual(verdict.status, "fail")
        self.assertEqual(verdict.observed["differing_pixels"], 1)
        self.assertEqual(verdict.observed["difference_box"], [6, 1, 6, 1])

    def test_blank_vi_is_incomplete(self):
        body = Body()
        body.vi(FB, 320)
        self.assertEqual(decoders.decode_krom_image(body.bytes(), self.reference()).status, "incomplete")


def dump_test_body(cases, results, region=(16, 48, 304, 192), address=0x123450, test_idx=3,
                   auto_mode=True) -> bytes:
    body = Body()
    body.rdram(address, struct.pack(">II", test_idx, 0x01000000 if auto_mode else 0) + struct.pack(">20I", *cases)
               + struct.pack(">20I", *results) + struct.pack(">4i", *region))
    return body.bytes()


class Repeater64Contract(unittest.TestCase):
    CASES = [0x10000000 | i for i in range(20)]
    CHECK = {"kind": "dump-test", "cases": [f"{c:08X}" for c in CASES]}

    def test_all_cases_matching_the_rom_reference_pass(self):
        verdict = decoders.decode_repeater64(dump_test_body(self.CASES, [0] * 20), self.CHECK)
        self.assertEqual(verdict.status, "pass", verdict.detail)

    def test_mismatch_counts_fail_per_case(self):
        results = [0] * 20
        results[3] = 0x12
        verdict = decoders.decode_repeater64(dump_test_body(self.CASES, results), self.CHECK)
        self.assertEqual(verdict.status, "fail")
        self.assertEqual(verdict.observed["mismatched_pixels"]["10000003"], 0x12)
        self.assertIn("10000003: 18", verdict.detail)

    def test_the_case_redrawn_after_the_run_is_reported_as_a_lower_bound(self):
        results = [0] * 20
        results[5] = 40
        body = dump_test_body(self.CASES, results, test_idx=5, auto_mode=False)
        verdict = decoders.decode_repeater64(body, self.CHECK)
        self.assertEqual(verdict.status, "fail")
        self.assertEqual(verdict.observed["recounting_case"], "10000005")
        self.assertIn("10000005 is counted again every frame", verdict.detail)
        running = decoders.decode_repeater64(dump_test_body(self.CASES, results, test_idx=5), self.CHECK)
        self.assertIsNone(running.observed["recounting_case"])

    def test_cases_not_run_are_incomplete(self):
        results = [0] * 19 + [decoders.DUMP_TEST_NOT_RUN]
        verdict = decoders.decode_repeater64(dump_test_body(self.CASES, results), self.CHECK)
        self.assertEqual(verdict.status, "incomplete")
        self.assertIsNone(verdict.observed["mismatched_pixels"]["10000013"])

    def test_demo_that_never_started_is_incomplete(self):
        self.assertEqual(decoders.decode_repeater64(Body().bytes(), self.CHECK).status, "incomplete")
        # The same case list without the test region is not the demo's state.
        other = dump_test_body(self.CASES, [0] * 20, region=(0, 0, 320, 240))
        self.assertEqual(decoders.decode_repeater64(other, self.CHECK).status, "incomplete")

    def test_capture_only_demo_has_no_machine_verdict(self):
        verdict = decoders.decode_repeater64(Body().bytes(), {"kind": "capture-only"})
        self.assertEqual(verdict.status, "capture-only")

    def test_menu_program_moves_the_cursor_then_selects(self):
        suite = {"menu": {"boot_frames": 100, "press_frames": 3, "run_frames": 500,
                          "down_mask": "0x20", "select_mask": "0x1"}}
        steps = runner.program({"menu_index": 3}, suite)
        self.assertEqual(steps[0], "STEP_FRAME 100")
        presses = [s for s in steps if s.startswith("SET_INPUT_PORT")]
        self.assertEqual(presses, ["SET_INPUT_PORT 0 0x20", "SET_INPUT_PORT 0 0x20", "SET_INPUT_PORT 0 0x1"])
        self.assertEqual(steps.count("CLEAR_INPUT_PORT 0"), 3)
        self.assertEqual(steps[-1], "STEP_FRAME 500")
        self.assertEqual(runner.program({}, {"frames": 300}), ("STEP_FRAME 300",))


class FetchContract(unittest.TestCase):
    def test_references_and_shared_release_files_are_staged_by_sha256(self):
        files = {"https://raw.githubusercontent.com/o/r/c/a/t.N64": b"rom",
                 "https://raw.githubusercontent.com/o/r/c/a/t.png": b"picture",
                 "https://example.invalid/demo.z64": b"demo"}
        sha = {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}
        github = {"fetch": {"kind": "github-raw", "repo": "o/r", "commit": "c"}}
        tests = [{"id": "x.t", "suite": "x", "path": "a/t.N64", "sha256": sha["https://raw.githubusercontent.com/o/r/c/a/t.N64"],
                  "reference": {"path": "a/t.png", "sha256": sha["https://raw.githubusercontent.com/o/r/c/a/t.png"]}}]
        release = {"fetch": {"kind": "url", "url": "https://example.invalid/demo.z64", "path": "demo.z64",
                             "sha256": sha["https://example.invalid/demo.z64"]}}
        demos = [{"id": f"y.{n}", "suite": "y", "path": "demo.z64", "sha256": release["fetch"]["sha256"]}
                 for n in ("one", "two")]
        fetched = []
        original = fetch_test_roms.download
        fetch_test_roms.download = lambda url: fetched.append(url) or files[url]
        try:
            with tempfile.TemporaryDirectory() as tmp:
                dest = Path(tmp)
                self.assertEqual(fetch_test_roms.fetch_suite("x", github, tests, dest), 0)
                self.assertEqual((dest / "x/a/t.png").read_bytes(), b"picture")
                self.assertEqual(fetch_test_roms.fetch_suite("y", release, demos, dest), 0)
                self.assertEqual((dest / "y/demo.z64").read_bytes(), b"demo")
                self.assertEqual(len(fetched), 3)  # the shared release file once
                (dest / "x/a/t.png").unlink()
                fetch_test_roms.fetch_suite("x", github, tests, dest)
                self.assertEqual(fetched[-1], "https://raw.githubusercontent.com/o/r/c/a/t.png")
                # A test's own commit replaces the suite's.
                (dest / "x/a/t.png").unlink()
                files["https://raw.githubusercontent.com/o/r/old/a/t.png"] = b"picture"
                fetch_test_roms.fetch_suite("x", github, [dict(tests[0], commit="old")], dest)
                self.assertEqual(fetched[-1], "https://raw.githubusercontent.com/o/r/old/a/t.png")
                tests[0]["reference"]["sha256"] = "0" * 64
                (dest / "x/a/t.png").unlink()
                with self.assertRaisesRegex(RuntimeError, "does not match"):
                    fetch_test_roms.fetch_suite("x", github, tests, dest)
        finally:
            fetch_test_roms.download = original

    def test_a_busy_server_is_asked_again_and_a_missing_file_is_not(self):
        def answers(*codes):
            replies = list(codes)

            def urlopen(request, timeout):
                code = replies.pop(0)
                if code != 200:
                    raise urllib.error.HTTPError(request.full_url, code, "refused", None, None)
                return io.BytesIO(b"rom")
            return urlopen

        def download(*codes):
            with mock.patch("urllib.request.urlopen", answers(*codes)), mock.patch("time.sleep") as sleep:
                try:
                    return fetch_test_roms.download("https://example.invalid/t.N64"), sleep.call_count
                except urllib.error.HTTPError as error:
                    return error.code, sleep.call_count

        self.assertEqual(download(503, 429, 200), (b"rom", 2))
        self.assertEqual(download(404, 200), (404, 0))
        self.assertEqual(download(*[503] * 5, 200), (503, 4))


class ManifestContract(unittest.TestCase):
    def test_manifest_is_consistent(self):
        manifest = json.loads(MANIFEST.read_text())
        self.assertEqual(manifest["schema"], "n64-conformance-roms/2")
        suites = manifest["suites"]
        ids = [t["id"] for t in manifest["tests"]]
        self.assertEqual(len(ids), len(set(ids)), "duplicate test ids")
        for test in manifest["tests"]:
            self.assertRegex(test["id"], r"^[A-Za-z0-9._-]+$")
            self.assertRegex(test["sha256"], r"^[0-9a-f]{64}$")
            self.assertIn(test["suite"], suites)
            self.assertFalse(Path(test["path"]).is_absolute() or ".." in Path(test["path"]).parts)
            if "gating" in test:
                # A test's own flag only promotes it out of a report-only suite.
                self.assertIs(test["gating"], True, test["id"])
                self.assertIs(suites[test["suite"]].get("gating", True), False, test["id"])
            if "commit" in test:
                self.assertRegex(test["commit"], r"^[0-9a-f]{40}$", test["id"])
                self.assertEqual(suites[test["suite"]]["fetch"]["kind"], "github-raw", test["id"])
            if "build_features" in test:
                self.assertEqual(suites[test["suite"]]["fetch"]["kind"], "build", test["id"])
            if suites[test["suite"]]["decoder"] == "krom":
                cells = test["reference_cells"]
                self.assertTrue(cells, test["id"])
                self.assertTrue(all(c[2] in ("PASS", "FAIL") for c in cells), test["id"])
            if suites[test["suite"]]["decoder"] == "krom_image":
                self.assertRegex(test["reference"]["sha256"], r"^[0-9a-f]{64}$", test["id"])
                self.assertEqual(Path(test["reference"]["path"]).parent, Path(test["path"]).parent, test["id"])
                self.assertIn(test["reference"].get("duplicated_scanlines", False), (False, True), test["id"])
            if suites[test["suite"]]["decoder"] == "repeater64":
                self.assertEqual(test["sha256"], suites[test["suite"]]["fetch"]["sha256"], test["id"])
                self.assertGreaterEqual(test["menu_index"], 1, test["id"])
                self.assertIn(test["check"]["kind"], ("dump-test", "capture-only"), test["id"])
                if test["check"]["kind"] == "dump-test":
                    self.assertEqual(len(test["check"]["cases"]), decoders.DUMP_TEST_CASES, test["id"])
        for name, suite in suites.items():
            self.assertIn(suite["decoder"], ("krom", "dillon", "systemtest", "krom_image", "repeater64"), name)
            self.assertIn(suite["fetch"]["kind"], ("github-raw", "zip", "build", "url"), name)
            if suite["decoder"] in ("krom_image", "repeater64"):
                # Neither reference has been confirmed on a console: they report, never gate.
                self.assertIs(suite["gating"], False, name)
            for key in ("source", "version", "license", "redistribution"):
                self.assertTrue(suite.get(key), f"{name}.{key}")
            self.assertIsInstance(suite.get("gating", True), bool, name)
        subtest_roms = {t["id"]: t for t in manifest["tests"]
                        if suites[t["suite"]]["decoder"] in decoders.SUBTEST_DECODERS}
        for entry in manifest["known_failures"]:
            self.assertIn(entry["test"], ids)
            self.assertTrue(entry["conditions"] and all(map(conditions.valid_pattern, entry["conditions"])), entry)
            self.assertIn(entry.get("cause", "unclassified"), ("reference", "emulator", "unclassified"), entry)
            self.assertTrue(entry["reason"], entry)
            # Sub-test ROMs are gated per sub-test; a whole-ROM waiver would hide new failures.
            self.assertNotIn(entry["test"], subtest_roms, entry)
        for test_id, test in subtest_roms.items():
            expectation = expectations.load(test_id)
            self.assertIsNotNone(expectation, f"{test_id} has no expectation file")
            self.assertEqual(expectation["rom_sha256"], test["sha256"], f"{test_id}: expectation is for another ROM")


FAKE_ADAPTER = r'''#!/usr/bin/env python3
import json, os, shutil, sys
from pathlib import Path

plan = json.loads(os.environ.get("FAKE_ADAPTER_PLAN", "{}"))
sub, rest, opts = sys.argv[1], sys.argv[2:], {}
while rest:
    if rest[0].startswith("--") and len(rest) > 1 and not rest[1].startswith("--"):
        opts[rest[0]] = rest[1]
        del rest[:2]
    else:
        del rest[:1]
if sub == "doctor":
    raise SystemExit(0)
bundle = Path(opts["--bundle-dir"])
state = bundle / "fake.json"
if sub == "start":
    stem = Path(opts["--rom"]).stem
    engines = {"dynamic_recompiler": "Dynamic Recompiler", "cached_interpreter": "Cached Interpreter",
               "pure_interpreter": "Pure Interpreter", "block_jit": "Block JIT"}
    engine = plan.get("engine", {}).get(stem, engines[os.environ["PARALLEL_N64_CPUCORE_OVERRIDE"]])
    (bundle / "logs").mkdir(parents=True, exist_ok=True)
    rsp = plan.get("rsp", {}).get(stem, os.environ.get("PARALLEL_N64_RSPPLUGIN_OVERRIDE", ""))
    # The runner's options file carries the timing (the accurate-timing
    # profile); the real adapter copies it and ignores its override variables.
    template = Path(opts["--core-options-template"]).read_text() if "--core-options-template" in opts else ""
    timing = next((line.split("=", 1)[1].strip().strip('"') for line in template.splitlines()
                   if line.split("=", 1)[0].strip() == "parallel-n64-accurate-timing"), None)
    (bundle / "core-options.launch.opt").write_text(
        f'parallel-n64-rspplugin = "{rsp}"\n' + (f'parallel-n64-accurate-timing = "{timing}"\n' if timing else ""))
    rsp_name = plan.get("rsp_log", {}).get(stem, {"cxd4": "CXD4", "parallel": "paraLLEl-RSP"}.get(rsp))
    log = f"[libretro INFO] mupen64plus: Starting R4300 emulator: {engine}\n"
    if rsp_name:
        log += f"[libretro INFO] mupen64plus: Starting RSP: {rsp_name}\n"
    if stem in plan.get("options_line", {}):
        log += "[libretro INFO] Core options [load 1/1]: " + plan["options_line"][stem] + "\n"
    # The core applies the option unless the plan says it did not (a core without it).
    if plan.get("timing_log", {}).get(stem, timing == "enabled"):
        log += "[libretro INFO] Accurate timing (core option): members 0x1, RSP time slice on, stalls on.\n"
    if os.environ.get("PARALLEL_N64_ISVIEWER") == "1":
        log += "".join(f"[libretro INFO] mupen64plus: isviewer: {line}\n" for line in plan.get("isviewer", {}).get(stem, []))
    (bundle / "logs/retroarch.log").write_text(log)
    state.write_text(json.dumps({"stem": stem, "frame": 0}))
    raise SystemExit(0)
st = json.loads(state.read_text())
if sub == "status":
    print(f"GET_STATUS PAUSED n64,{st['stem']},crc32=1,frame={st['frame']}")
elif sub == "send":
    verb, *args = opts["--command"].split()
    if verb == "STEP_FRAME":
        st["frame"] += int(args[0])
    print("[SRAM] Saved successfully to savefile" if verb == "SAVE_FILES" else opts["--command"])
elif sub == "save-slot":
    target = bundle / "states/ParaLLEish" / f"{st['stem']}.state{opts['--slot']}"
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(plan["bodies"][st["stem"]], target)
elif sub == "stop":
    print("[interactive] session exited cleanly.")
state.write_text(json.dumps(st))
'''


class RunnerContract(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.adapter = self.root / "fake_adapter.py"
        self.adapter.write_text(FAKE_ADAPTER)
        self.adapter.chmod(0o755)
        for name in ("retroarch", "base.cfg"):
            (self.root / name).write_bytes(name.encode())
        # The strings a core built with both RSPs exports, and its library version.
        (self.root / "core.so").write_bytes(b"\x00cxd4DoRspCycles\x00parallelRSPDoRspCycles\x000.4.0-dev 1234abcd\x00")
        (self.root / "cxd4-only.so").write_bytes(b"\x00cxd4DoRspCycles\x00")
        # The stub cores cannot be loaded, so their option defaults come from a file.
        self.defaults = self.root / "core-defaults.json"
        self.defaults.write_text(json.dumps({"library": "stub", "options": {
            "parallel-n64-cpucore": {"default": "dynamic_recompiler", "values": ["dynamic_recompiler", "pure_interpreter"]},
            "parallel-n64-rspplugin": {"default": "auto", "values": ["auto", "parallel", "cxd4"]},
            "parallel-n64-parallel-rdp-upscaling": {"default": "auto", "values": ["auto", "1x"]},
            "parallel-n64-parallel-rdp-hirestex": {"default": "enabled", "values": ["disabled", "enabled"]}}}))
        self.roms = self.root / "roms"
        (self.roms / "dillon").mkdir(parents=True)
        tests, bodies = [], {}
        for stem, r30 in (("good", -1), ("bad", 3), ("known", 2), ("wrongengine", -1)):
            rom = stem.encode() * 8
            (self.roms / "dillon" / f"{stem}.z64").write_bytes(rom)
            tests.append({"id": f"dillon.{stem}", "suite": "dillon", "path": f"{stem}.z64",
                          "sha256": hashlib.sha256(rom).hexdigest()})
            body = Body()
            body.gpr(30, r30)
            bodies[stem] = str(self.root / f"{stem}.body")
            Path(bodies[stem]).write_bytes(body.bytes())
        tests.append({"id": "dillon.unstaged", "suite": "dillon", "path": "unstaged.z64", "sha256": "0" * 64})
        self.plan = {"bodies": bodies, "engine": {"wrongengine": "Pure Interpreter"}}
        self.manifest = self.root / "manifest.json"
        self.manifest.write_text(json.dumps({
            "schema": "n64-conformance-roms/2",
            "suites": {"dillon": {"title": "Dillon", "decoder": "dillon", "frames": 30,
                                  "fetch": {"kind": "zip"}}},
            "tests": tests,
            "known_failures": [{"test": "dillon.known", "conditions": ["dynamic_recompiler/*"], "reason": "listed"}],
        }))

    def tearDown(self):
        self.tmp.cleanup()

    def test_session_that_ran_other_options_fails_and_is_never_waived(self):
        # The runner names the scale and hi-res, whose shipped defaults depend on the host.
        rest = ("parallel-n64-rspplugin=cxd4(frontend) parallel-n64-parallel-rdp-upscaling=1x(frontend) "
                "parallel-n64-parallel-rdp-hirestex=disabled(frontend)")
        self.plan["options_line"] = {
            "good": f"parallel-n64-cpucore=dynamic_recompiler(frontend) {rest}",
            "known": f"parallel-n64-cpucore=pure_interpreter(frontend) {rest}"}
        _, records = self.run_runner("options", "dillon.[gk]*")
        self.assertEqual((records["dillon.good"]["outcome"], records["dillon.good"]["options"]["gate"]["status"]),
                         ("pass", "pass"))
        self.assertEqual(records["dillon.good"]["option_profile"], "shipped")
        known = records["dillon.known"]
        self.assertEqual((known["verdict"], known["outcome"]), ("wrong-options", "fail"))
        self.assertIn("parallel-n64-cpucore", known["detail"])

    def run_runner(self, out, *select, rsp="cxd4", core="core.so", extra=(), cpucore="dynamic_recompiler",
                   inherited=None):
        argv = [sys.executable, str(RUNNER), "--manifest", str(self.manifest), "--roms", str(self.roms),
                "--core", str(self.root / core), "--retroarch-bin", str(self.root / "retroarch"),
                "--base-config", str(self.root / "base.cfg"), "--runtime-class", "fake", "--rsp", rsp,
                "--out", str(self.root / out), "--adapter", str(self.adapter), "--orphan-grace", "0.2",
                "--no-capture", "--expectations", str(self.root / "expectations"),
                "--core-defaults", str(self.defaults),
                *(("--cpucore", cpucore) if cpucore else ()), *extra]
        for selector in select:
            argv += ["--select", selector]
        env = {**os.environ, "FAKE_ADAPTER_PLAN": json.dumps(self.plan)}
        env.pop("PARALLEL_N64_CPUCORE_OVERRIDE", None)
        env.pop("PARALLEL_N64_RSPPLUGIN_OVERRIDE", None)
        env.pop("PARALLEL_N64_ACCURATE_TIMING_OVERRIDE", None)
        env.update(inherited or {})
        result = subprocess.run(argv, capture_output=True, text=True, env=env, timeout=120)
        path = self.root / out / "results.jsonl"
        records = [json.loads(l) for l in path.read_text().splitlines()] if path.is_file() else []
        return result, {r["test"]: r for r in records}

    def test_outcomes_and_skips(self):
        result, records = self.run_runner("all")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        outcomes = {test: r["outcome"] for test, r in records.items()}
        self.assertEqual(outcomes, {"dillon.good": "pass", "dillon.bad": "fail", "dillon.known": "known-fail",
                                    "dillon.wrongengine": "fail"})
        self.assertIn("engine 'Pure Interpreter' started", records["dillon.wrongengine"]["detail"])
        # Passing and known-failing bundles are removed; failing ones stay for triage.
        self.assertIsNone(records["dillon.good"]["bundle"])
        self.assertTrue((self.root / "all" / records["dillon.bad"]["bundle"]).is_dir())
        report = (self.root / "all" / "report.md").read_text()
        self.assertIn("1 ROM(s) not staged (skipped): dillon.unstaged", report)
        self.assertNotIn("dillon.unstaged", records)

    def test_waiver_counts_and_session_errors(self):
        known = {"counts": {"pass": 4, "fail": 2}}
        self.assertEqual(runner.classify("fail", known, {"pass_cells": 4, "fail_cells": 2}), "known-fail")
        self.assertEqual(runner.classify("fail", known, {"pass_cells": 3, "fail_cells": 3}), "fail")
        known = {"cells": [[340, 96]]}
        passed, listed, other = [340, 16, "PASS"], [340, 96, "FAIL"], [340, 32, "FAIL"]
        screen = {"reference_pass_cells": 2, "reference_fail_cells": 0}
        self.assertEqual(runner.classify("fail", known, {**screen, "cells": [passed, listed]}), "known-fail")
        for drawn in ([other, listed], [passed, other], [listed]):   # the last one stopped early
            self.assertEqual(runner.classify("fail", known, {**screen, "cells": drawn}), "fail", drawn)
        self.assertEqual(runner.classify("pass", known, {**screen, "cells": [passed]}), "fixed")
        known = {"observed": {"differing_pixels": 136}}
        self.assertEqual(runner.classify("fail", known, {"differing_pixels": 136, "width": 640}), "known-fail")
        self.assertEqual(runner.classify("fail", known, {"differing_pixels": 137, "width": 640}), "fail")
        for verdict in ("error", "incomplete", "wrong-engine"):
            self.assertEqual(runner.classify(verdict, {"reason": "old failure"}, {}), "fail")

    def test_known_failure_that_passes_is_stale(self):
        self.plan["bodies"]["known"] = self.plan["bodies"]["good"]
        result, records = self.run_runner("fixed", "dillon.known")
        self.assertEqual(result.returncode, 4, result.stdout + result.stderr)
        self.assertEqual(records["dillon.known"]["outcome"], "fixed")
        self.assertIn("stale expectations", result.stderr)

    def test_records_state_engine_and_rsp(self):
        result, records = self.run_runner("parallel", "dillon.good", rsp="parallel")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        record = records["dillon.good"]
        self.assertEqual((record["cpucore"], record["rsp"], record["condition"]),
                         ("dynamic_recompiler", "parallel", "dynamic_recompiler/parallel"))
        self.assertEqual((record["rsp_option"], record["core_build_commit"]), ("parallel", "1234abcd"))

    def test_engine_is_named_never_the_cores_default(self):
        result, records = self.run_runner("noengine", "dillon.good", cpucore=None)
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("--cpucore", result.stderr)
        self.assertEqual(records, {})

    def test_block_jit_condition_runs_and_its_engine_is_checked(self):
        result, records = self.run_runner("bjit", "dillon.[gw]*", cpucore="block_jit")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        good, wrong = records["dillon.good"], records["dillon.wrongengine"]
        self.assertEqual((good["condition"], good["engine_logged"], good["outcome"]),
                         ("block_jit/cxd4", "Block JIT", "pass"))
        self.assertEqual((wrong["verdict"], wrong["outcome"]), ("wrong-engine", "fail"))
        self.assertIn("expected 'Block JIT'", wrong["detail"])

    def test_known_failure_can_name_one_rsp(self):
        manifest = json.loads(self.manifest.read_text())
        manifest["known_failures"][0]["conditions"] = ["*/parallel"]
        self.manifest.write_text(json.dumps(manifest))
        _, on_parallel = self.run_runner("kp", "dillon.known", rsp="parallel")
        _, on_cxd4 = self.run_runner("kc", "dillon.known", rsp="cxd4")
        self.assertEqual((on_parallel["dillon.known"]["outcome"], on_cxd4["dillon.known"]["outcome"]),
                         ("known-fail", "fail"))

    def test_gating_test_in_report_only_suite_fails_the_run(self):
        manifest = json.loads(self.manifest.read_text())
        manifest["suites"]["dillon"]["gating"] = False
        self.manifest.write_text(json.dumps(manifest))
        result, records = self.run_runner("reported", "dillon.bad")
        self.assertEqual((result.returncode, records["dillon.bad"]["outcome"]), (0, "reported"),
                         result.stdout + result.stderr)
        # Report-only does not cover a run that measured nothing.
        result, records = self.run_runner("reported-wrong", "dillon.wrongengine")
        self.assertEqual((result.returncode, records["dillon.wrongengine"]["outcome"]), (1, "fail"),
                         result.stdout + result.stderr)
        next(t for t in manifest["tests"] if t["id"] == "dillon.bad")["gating"] = True
        self.manifest.write_text(json.dumps(manifest))
        result, records = self.run_runner("gated", "dillon.bad")
        self.assertEqual((result.returncode, records["dillon.bad"]["outcome"]), (1, "fail"),
                         result.stdout + result.stderr)
        _, records = self.run_runner("gating-only", extra=("--gating-only",))
        self.assertEqual(set(records), {"dillon.bad"})

    def test_rsp_the_core_lacks_is_refused(self):
        # A core without paraLLEl-RSP would run CXD4 under a paraLLEl label.
        result, records = self.run_runner("lacks", "dillon.good", rsp="parallel", core="cxd4-only.so")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("contains only ['cxd4']", result.stderr)
        self.assertEqual(records, {})

    def test_core_options_that_select_another_rsp_are_refused(self):
        options = self.root / "other.opt"
        options.write_text('parallel-n64-rspplugin = "cxd4"\n')
        extra = self.root / "extra.cfg"
        extra.write_text(f'core_options_path = "{options}"\n')
        result, _ = self.run_runner("redirect", "dillon.good", rsp="parallel",
                                    extra=("--extra-append-config", str(extra)))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("selects RSP 'cxd4', not 'parallel'", result.stderr)

    def test_session_on_another_rsp_fails(self):
        self.plan["rsp"] = {"known": "parallel"}
        result, records = self.run_runner("wrongrsp", "dillon.known", rsp="cxd4")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertEqual((records["dillon.known"]["verdict"], records["dillon.known"]["outcome"]),
                         ("wrong-rsp", "fail"))

    def test_session_whose_core_logs_another_rsp_fails(self):
        # The launch option is right, but the core started the other RSP.
        self.plan["rsp_log"] = {"good": "paraLLEl-RSP"}
        result, records = self.run_runner("loggedrsp", "dillon.[gb]*", rsp="cxd4")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        good, bad = records["dillon.good"], records["dillon.bad"]
        self.assertEqual((good["rsp_option"], good["rsp_logged"], good["verdict"], good["outcome"]),
                         ("cxd4", "paraLLEl-RSP", "wrong-rsp", "fail"))
        self.assertIn("RSP 'paraLLEl-RSP' started, expected 'CXD4'", good["detail"])
        self.assertEqual((bad["rsp_logged"], bad["verdict"]), ("CXD4", "fail"))

    def test_accurate_timing_is_a_condition_the_core_must_confirm(self):
        # The same ROMs on the option path: their own condition and bundles,
        # and the manifest's engine/RSP patterns apply on either timing.
        result, records = self.run_runner("accurate", "dillon.[gk]*", rsp="parallel", extra=("--accurate-timing",))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        good = records["dillon.good"]
        self.assertEqual((good["condition"], good["accurate_timing"], good["accurate_timing_option"],
                          good["accurate_timing_logged"], good["outcome"]),
                         ("dynamic_recompiler/parallel/accurate-timing", True, "enabled", True, "pass"))
        self.assertEqual(records["dillon.known"]["outcome"], "known-fail")
        self.assertIn("timing `accurate-timing`", (self.root / "accurate" / "report.md").read_text())
        # The option runs through its profile; naming the profile is the same condition.
        self.assertEqual(good["option_profile"], "shipped+accurate-timing")
        _, named = self.run_runner("named", "dillon.good", rsp="parallel",
                                   extra=("--option-profile", "shipped+accurate-timing"))
        self.assertEqual((named["dillon.good"]["condition"], named["dillon.good"]["outcome"]),
                         ("dynamic_recompiler/parallel/accurate-timing", "pass"))
        _, plain = self.run_runner("plain", "dillon.good", rsp="parallel")
        self.assertEqual((plain["dillon.good"]["condition"], plain["dillon.good"]["accurate_timing"],
                          plain["dillon.good"]["accurate_timing_logged"]),
                         ("dynamic_recompiler/parallel", False, False))

    def test_session_whose_core_did_not_apply_the_timing_fails(self):
        # A core without the option runs the default timing under the option's label.
        self.plan["timing_log"] = {"good": False}
        result, records = self.run_runner("ignored", "dillon.good", rsp="parallel", extra=("--accurate-timing",))
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertEqual((records["dillon.good"]["verdict"], records["dillon.good"]["outcome"]), ("wrong-timing", "fail"))
        self.assertIn("did not log", records["dillon.good"]["detail"])
        # And a default run whose core applied the option is not a default record.
        self.plan["timing_log"] = {"good": True}
        result, records = self.run_runner("stray", "dillon.good", rsp="parallel")
        self.assertEqual((result.returncode, records["dillon.good"]["verdict"]), (1, "wrong-timing"))

    def test_inherited_option_override_does_not_change_the_condition(self):
        result, records = self.run_runner("inherited", "dillon.good", rsp="parallel",
                                          inherited={"PARALLEL_N64_ACCURATE_TIMING_OVERRIDE": "enabled"})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual((records["dillon.good"]["condition"], records["dillon.good"]["accurate_timing_option"]),
                         ("dynamic_recompiler/parallel", None))

    def test_core_options_that_disagree_on_timing_are_refused(self):
        options = self.root / "lane.opt"
        extra = self.root / "extra.cfg"
        extra.write_text(f'core_options_path = "{options}"\n')
        options.write_text('parallel-n64-rspplugin = "parallel"\n')
        result, _ = self.run_runner("noopt", "dillon.good", rsp="parallel",
                                    extra=("--extra-append-config", str(extra), "--accurate-timing"))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("sets parallel-n64-accurate-timing to None, but the run is with --accurate-timing", result.stderr)
        options.write_text('parallel-n64-rspplugin = "parallel"\nparallel-n64-accurate-timing = "enabled"\n')
        result, _ = self.run_runner("nopflag", "dillon.good", rsp="parallel", extra=("--extra-append-config", str(extra)))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("but the run is without --accurate-timing", result.stderr)
        result, records = self.run_runner("agree", "dillon.good", rsp="parallel",
                                          extra=("--extra-append-config", str(extra), "--accurate-timing"))
        self.assertEqual((result.returncode, records["dillon.good"]["outcome"]), (0, "pass"),
                         result.stdout + result.stderr)

    def test_parts_run_each_rom_once(self):
        parts = [set(self.run_runner(f"part{i}", extra=("--part", f"{i}/2"))[1]) for i in (1, 2)]
        self.assertEqual([len(part) for part in parts], [2, 2])
        self.assertEqual(parts[0] | parts[1], {"dillon.good", "dillon.bad", "dillon.known", "dillon.wrongengine"})
        for bad in ("0/2", "3/2", "2"):
            result, _ = self.run_runner("none", extra=("--part", bad))
            self.assertEqual(result.returncode, 2)
            self.assertIn("is not I/N", result.stderr)

    def test_partially_staged_suite_fails(self):
        result, records = self.run_runner("partial", "dillon.[gu]*")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertEqual(records["dillon.good"]["outcome"], "pass")
        self.assertIn("partially staged suite(s): dillon", result.stderr)

    def test_suite_env_reaches_the_session_and_its_log_is_decoded(self):
        manifest = json.loads(self.manifest.read_text())
        rom = b"systemtest" * 8
        (self.roms / "systemtest").mkdir()
        (self.roms / "systemtest" / "st.z64").write_bytes(rom)
        manifest["suites"]["systemtest"] = {"title": "systemtest", "decoder": "systemtest", "frames": 30,
                                            "fetch": {"kind": "build"}, "env": {"PARALLEL_N64_ISVIEWER": "1"}}
        manifest["tests"].append({"id": "systemtest.base", "suite": "systemtest", "path": "st.z64",
                                  "sha256": hashlib.sha256(rom).hexdigest()})
        self.manifest.write_text(json.dumps(manifest))
        self.plan["bodies"]["st"] = self.plan["bodies"]["good"]
        log = ["Running A...", "Running B...", "Test 'B' failed: no",
               "Finished in 1.00s. Base: Failed 1 of 2 tests (50% success rate)"]
        self.plan["isviewer"] = {"st": log}
        result, records = self.run_runner("st", "suite=systemtest")
        record = records["systemtest.base"]
        self.assertEqual((record["verdict"], record["outcome"]), ("fail", "fail"), record["detail"])
        self.assertEqual(record["observed"]["failed_tests"], ["B"])
        self.assertIn("no expectation file for systemtest.base", result.stdout)

        # B is expected to fail with CXD4 only.
        (self.root / "expectations").mkdir()
        expectation = expectations.build([{**record, "rsp": "cxd4"}], None, "seed 1234abcd", "2026-11-21", "1234abcd")
        (self.root / "expectations/systemtest.base.json").write_text(expectations.dump(expectation))
        result, records = self.run_runner("st-cxd4", "suite=systemtest")
        self.assertEqual((result.returncode, records["systemtest.base"]["outcome"]), (0, "known-fail"),
                         result.stdout + result.stderr)
        self.plan["isviewer"]["st"] = ["Running A...", "Test 'A' failed: slow", *log[1:]]
        result, records = self.run_runner("st-regressed", "suite=systemtest")
        self.assertEqual((result.returncode, records["systemtest.base"]["outcome"]), (1, "fail"))
        self.assertIn("systemtest.base [dynamic_recompiler/cxd4]: REGRESSED 'A': failed: slow", result.stdout)
        self.plan["isviewer"]["st"] = ["Running A...", "Running B...",
                                       "Finished in 1.00s. Base: Failed 0 of 2 tests (100% success rate)"]
        result, records = self.run_runner("st-improved", "suite=systemtest")
        self.assertEqual((result.returncode, records["systemtest.base"]["outcome"]), (4, "improved"))

    def test_failures_of_a_non_gating_suite_are_reported(self):
        manifest = json.loads(self.manifest.read_text())
        rom = b"timing" * 8
        (self.roms / "timing").mkdir()
        (self.roms / "timing" / "t.z64").write_bytes(rom)
        manifest["suites"]["timing"] = {"title": "timing", "decoder": "systemtest", "frames": 30, "gating": False,
                                        "fetch": {"kind": "build"}, "env": {"PARALLEL_N64_ISVIEWER": "1"}}
        manifest["tests"].append({"id": "systemtest.timing", "suite": "timing", "path": "t.z64",
                                  "sha256": hashlib.sha256(rom).hexdigest()})
        self.manifest.write_text(json.dumps(manifest))
        self.plan["bodies"]["t"] = self.plan["bodies"]["good"]
        self.plan["isviewer"] = {"t": ["Running A...", "Test 'A' failed: slow",
                                       "Finished in 1.00s. Timing: Failed 1 of 1 tests (0% success rate)"]}
        result, records = self.run_runner("timing", "suite=timing")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        record = records["systemtest.timing"]
        self.assertEqual((record["verdict"], record["outcome"]), ("fail", "reported"), record["detail"])
        self.assertTrue((self.root / "timing" / record["bundle"]).is_dir())

    def test_reference_is_staged_with_its_rom_and_checked(self):
        manifest = json.loads(self.manifest.read_text())
        rom, picture = b"krom-rdp" * 8, png(4, 4, lambda x, y: (0, 0, 0))
        (self.roms / "krom_rdp").mkdir()
        (self.roms / "krom_rdp" / "t.N64").write_bytes(rom)
        manifest["suites"]["krom_rdp"] = {"title": "rdp", "decoder": "krom_image", "frames": 30, "gating": False,
                                          "fetch": {"kind": "github-raw"}}
        manifest["tests"].append({"id": "krom_rdp.t", "suite": "krom_rdp", "path": "t.N64",
                                  "sha256": hashlib.sha256(rom).hexdigest(),
                                  "reference": {"path": "t.png", "sha256": hashlib.sha256(picture).hexdigest()}})
        self.manifest.write_text(json.dumps(manifest))
        body = Body()
        body.vi(FB, 4)
        body.vi_mode(2, y_scale_for(4))
        body.rdram(FB, struct.pack(">16H", *[rgba5551(0, 0, 0)] * 16))
        self.plan["bodies"]["t"] = str(self.root / "t.body")
        Path(self.plan["bodies"]["t"]).write_bytes(body.bytes())

        result, records = self.run_runner("noref", "suite=krom_rdp")
        self.assertEqual(result.returncode, 77, result.stdout + result.stderr)
        (self.roms / "krom_rdp" / "t.png").write_bytes(picture)
        result, records = self.run_runner("ref", "suite=krom_rdp")
        self.assertEqual(records["krom_rdp.t"]["outcome"], "pass", records["krom_rdp.t"]["detail"])
        (self.roms / "krom_rdp" / "t.png").write_bytes(png(4, 4, lambda x, y: (8, 0, 0)))
        result, records = self.run_runner("badref", "suite=krom_rdp")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("t.png does not match the manifest sha256", records["krom_rdp.t"]["detail"])

    def test_menu_demo_is_selected_with_input_and_capture_only_is_kept(self):
        manifest = json.loads(self.manifest.read_text())
        rom = b"repeat64" * 8
        (self.roms / "repeater64").mkdir()
        (self.roms / "repeater64" / "demo.z64").write_bytes(rom)
        manifest["suites"]["repeater64"] = {
            "title": "r64", "decoder": "repeater64", "gating": False, "fetch": {"kind": "url"},
            "menu": {"boot_frames": 10, "press_frames": 2, "run_frames": 20, "down_mask": "0x20", "select_mask": "0x1"}}
        manifest["tests"].append({"id": "repeater64.sync", "suite": "repeater64", "path": "demo.z64",
                                  "sha256": hashlib.sha256(rom).hexdigest(), "menu_index": 2,
                                  "check": {"kind": "capture-only"}})
        manifest["known_failures"].append({"test": "repeater64.sync", "conditions": ["*"], "reason": "by design"})
        self.manifest.write_text(json.dumps(manifest))
        self.plan["bodies"]["demo"] = self.plan["bodies"]["good"]
        result, records = self.run_runner("r64", "suite=repeater64")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        record = records["repeater64.sync"]
        self.assertEqual((record["verdict"], record["outcome"], record["frames"]), ("capture-only", "captured", 38))
        self.assertEqual(record["known_failure"], "by design")
        self.assertTrue((self.root / "r64" / record["bundle"]).is_dir())

    def test_nothing_staged_skips(self):
        result, records = self.run_runner("unstaged", "dillon.unstaged")
        self.assertEqual(result.returncode, 77, result.stdout + result.stderr)
        self.assertEqual(records, {})
        self.assertRegex(result.stdout, re.compile(r"not staged \(skipped\): dillon.unstaged"))


class WrapperContract(unittest.TestCase):
    """The ctest wrapper runs every engine by name and holds the block JIT to the pure interpreter."""

    WRAPPER = REPO / "tests/emulator_behavior/support/emu_conformance_test_roms.sh"

    def test_default_engines_are_every_engine_an_x86_64_build_has(self):
        text = self.WRAPPER.read_text()
        default = re.search(r'^CPUCORES="\$\{EMU_CONFORMANCE_CPUCORES:-([a-z_ ]+)\}"', text, re.M).group(1).split()
        self.assertEqual(set(default), set(conditions.ENGINES) - {"dynamic_recompiler"})  # AArch64 only
        self.assertIn(conditions.REFERENCE, default)
        self.assertTrue(set(conditions.EXACT) <= set(default))
        self.assertIn("tools/conformance/engine_parity.py\" check", text)


if __name__ == "__main__":
    unittest.main()
