"""Read conformance-ROM verdicts out of a saved `M64+SAVE` body.

None of the public suites writes a single pass/fail word to RDRAM, so each
decoder reads the evidence the suite does leave in machine state:

* `krom`: PeterLemon's tests draw 8x8 "PASS" (white on green) and "FAIL"
  (white on red) cells with the CPU into a 32bpp framebuffer. The decoder
  finds those cells in RDRAM, pixel-exact, and returns their positions.
* `dillon`: Dillonb's n64-tests leave r30 = -1 when every case passed, or the
  1-based number of the failing case; r30 stays 0 while the test runs.
* `systemtest`: n64-systemtest (nemu64-test) prints "Running <test>..."
  before every test, a "Test '<test>' ... failed" message per failure and a
  "Finished in ... <Category>: Failed F of N tests" summary through its debug
  output, one category line per test level the build ran (Base for the
  default build; Timing, Cycle or CP0-hazards for the feature builds). With
  PARALLEL_N64_ISVIEWER set the core logs that output
  ("isviewer: <line>"), and the decoder reads a per-test list from the log.
  Without the log it falls back to scanning RDRAM for the summary and the
  failure messages the ROM formatted into heap memory.
* `krom_image`: PeterLemon's RDP tests draw a picture with the RDP and check
  nothing themselves, and a few of the CPU tests only print values. The decoder reads the colour image the VI shows and
  compares it, pixel for pixel and exactly, with the `.png` committed next to
  the ROM upstream. Nobody has established whether those PNGs come from a
  console or an emulator, so the suites only report, but for the tests marked
  as a baseline.
* `repeater64`: three of repeater64's demos compare their own framebuffer
  with reference dumps stored in the ROM and keep one mismatch count per test
  case in RAM; the decoder finds those counts in RDRAM. The other demos show
  their result only on screen, and their runs are captures for a person to
  compare with the hardware footage.

Decoders work on the unwrapped body (`savestate_bridge.unwrap`), so they need
no running emulator and are unit-tested with synthetic bodies.
"""

from __future__ import annotations

import array
import re
import zlib
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from savestate_bridge import FLASH, RDRAM, RDRAM_SIZE  # noqa: E402

MAGIC = b"M64+SAVE"
VI_STATUS = 248                  # VI section: STATUS, ORIGIN, WIDTH, ..., X_SCALE, Y_SCALE
VI_ORIGIN = 252
VI_WIDTH = 256
VI_Y_SCALE = 300
# use_flashram, flash mode/status/offsets (24 bytes), both TLB LUTs, llbit.
GPRS = FLASH + 24 + 2 * 0x400000 + 4

# krom font glyphs (white pixels on a coloured 8x8 cell), from FontGreen8x8.bin.
GLYPHS = {
    "P": (".XXXXX..", ".XX..XX.", ".XXXXXX.", ".XXXXX..", ".XX.....", ".XX.....", "........", "........"),
    "A": ("...XX...", "..XXXX..", "..X..X..", ".XXXXXX.", ".XX..XX.", ".XX..XX.", "........", "........"),
    "S": ("..XXXX..", ".XX...X.", ".XXXXX..", "..XXXXX.", ".X...XX.", "..XXXX..", "........", "........"),
    "F": (".XXXXXX.", ".XX.....", ".XXXXX..", ".XX.....", ".XX.....", ".XX.....", "........", "........"),
    "I": (".XXXXXX.", "...XX...", "...XX...", "...XX...", ".XXXXXX.", ".XXXXXX.", "........", "........"),
    "L": (".XX.....", ".XX.....", ".XX.....", ".XX.....", ".XXXXXX.", ".XXXXXX.", "........", "........"),
}
WHITE = 0xFFFFFFFF
GREEN = 0x008000FF
RED = 0xFF0000FF
KROM_HEIGHT = 480                # tallest krom screen; shorter screens just end in black

# n64-systemtest's summary categories (src/tests/mod.rs), in print order.
CATEGORIES = r"(Base|Timing|Cycle|CP0-hazards|Poorly-understood-quirk)"
SUMMARY_RE = re.compile(rb"Finished in [0-9.]+s\. " + CATEGORIES.encode() + rb": Failed (\d+) of (\d+) tests")
FAILED_TEST_RE = re.compile(rb"Test '([^'\x00\n]{1,120})'([^\x00\n]{0,200}?) failed")


# Decoders whose verdict lists every sub-test the ROM ran. Their ROMs are gated
# per sub-test against tools/conformance/expectations/, not as one verdict.
SUBTEST_DECODERS = frozenset({"systemtest"})


class DecodeError(ValueError):
    """The body is not a state this decoder can read."""


@dataclass
class Verdict:
    """`status` is pass, fail or incomplete (the test had not finished)."""

    status: str
    detail: str
    observed: dict = field(default_factory=dict)


def _check(body: bytes) -> None:
    if body[:8] != MAGIC or len(body) < GPRS + 32 * 8:
        raise DecodeError("not an M64+SAVE body from this core")


def rdram(body: bytes) -> bytes:
    """RDRAM in N64 (big-endian) byte order; the state stores little-endian words."""
    _check(body)
    words = array.array("I")
    words.frombytes(body[RDRAM:RDRAM + RDRAM_SIZE])
    if sys.byteorder == "little":
        words.byteswap()
    return words.tobytes()


def vi_framebuffer(body: bytes) -> tuple[int, int]:
    """(physical origin, width in pixels) from the VI registers."""
    _check(body)
    origin, width = struct.unpack_from("<II", body, VI_ORIGIN)
    return origin & 0x00FFFFFF, width & 0xFFF


def gpr(body: bytes, index: int) -> int:
    _check(body)
    return struct.unpack_from("<q", body, GPRS + 8 * index)[0]


def _cell_pattern(text: str, background: int) -> tuple[bytes, ...]:
    rows = []
    for y in range(8):
        pixels = [WHITE if GLYPHS[ch][y][x] == "X" else background for ch in text for x in range(8)]
        rows.append(struct.pack(f">{len(pixels)}I", *pixels))
    return tuple(rows)


PATTERNS = {"PASS": _cell_pattern("PASS", GREEN), "FAIL": _cell_pattern("FAIL", RED)}


def find_krom_cells(fb: bytes, width: int) -> list[tuple[int, int, str]]:
    """Every PASS/FAIL cell in a big-endian 32bpp framebuffer, as (y, x, text) in raster order."""
    stride = width * 4
    found = []
    for text, rows in PATTERNS.items():
        start = fb.find(rows[0])
        while start != -1:
            if start % 4 == 0:
                y, x = divmod(start // 4, width)
                if x + 32 <= width and all(
                        fb[start + r * stride:start + r * stride + len(rows[r])] == rows[r] for r in range(1, 8)):
                    found.append((y, x, text))
            start = fb.find(rows[0], start + 1)
    return sorted(found)


def decode_krom(body: bytes, expected: list[list]) -> Verdict:
    return decode_krom_screen(rdram(body), *vi_framebuffer(body), expected)


def decode_krom_screen(memory: bytes, origin: int, width: int, expected: list[list]) -> Verdict:
    """Pass when the drawn PASS/FAIL counts equal the reference screenshot's.

    Counts, not positions, are compared: several upstream screenshots are
    resampled a pixel or two off the framebuffer grid, while the ROM always
    draws at its source coordinates. Positions are kept for triage.
    """
    if width not in (320, 400, 640):
        return Verdict("incomplete", f"VI width {width} is not a krom screen (origin 0x{origin:06x})")
    fb = memory[origin:origin + width * KROM_HEIGHT * 4]
    observed = [[x, y, text] for y, x, text in find_krom_cells(fb, width)]
    passes = sum(c[2] == "PASS" for c in observed)
    fails = [c for c in observed if c[2] == "FAIL"]
    want_pass = sum(c[2] == "PASS" for c in expected)
    want_fail = sum(c[2] == "FAIL" for c in expected)
    summary = {"pass_cells": passes, "fail_cells": len(fails), "reference_pass_cells": want_pass,
               "reference_fail_cells": want_fail, "cells": observed}
    if (passes, len(fails)) == (want_pass, want_fail):
        return Verdict("pass", f"{passes} PASS cells, as in the reference", summary)
    if len(fails) > want_fail:
        where = ", ".join(f"({x},{y})" for x, y, _ in fails[:8])
        return Verdict("fail", f"{len(fails)} FAIL cell(s) at {where}; {passes} of {want_pass} PASS", summary)
    if passes < want_pass:
        return Verdict("incomplete", f"{passes} of {want_pass} PASS cells drawn", summary)
    return Verdict("fail", f"{passes} PASS and {len(fails)} FAIL cells; the reference has "
                           f"{want_pass} and {want_fail}", summary)


def decode_dillon(body: bytes) -> Verdict:
    return decode_dillon_r30(gpr(body, 30))


def decode_dillon_r30(r30: int) -> Verdict:
    if r30 == -1:
        return Verdict("pass", "r30 = -1 (all cases passed)", {"r30": r30})
    if r30 == 0:
        return Verdict("incomplete", "r30 = 0 (test still running)", {"r30": r30})
    return Verdict("fail", f"r30 = {r30} (first failing case)", {"r30": r30})


def decode_systemtest(body: bytes) -> Verdict:
    memory = rdram(body)
    summaries = {(category.decode(), int(f), int(n)) for category, f, n in SUMMARY_RE.findall(memory)}
    names = sorted({(name + rest).decode("ascii", "replace").strip()
                    for name, rest in FAILED_TEST_RE.findall(memory)})
    observed = {"failed_tests": names}
    if not summaries:
        return Verdict("incomplete", "no 'Finished in' summary in RDRAM", observed)
    if len(summaries) > 1:
        return Verdict("fail", f"conflicting summaries in RDRAM: {sorted(summaries)}", observed)
    category, failed, total = summaries.pop()
    observed.update({"failed": failed, "total": total, "categories": {category: [failed, total]}})
    if failed == 0:
        return Verdict("pass", f"0 of {total} tests failed", observed)
    return Verdict("fail", f"{failed} of {total} tests failed", observed)


ISVIEWER_LINE = re.compile(r"isviewer([:+]) (.*)$")
SUMMARY_LINE = re.compile(r"Finished in [0-9.]+s\. (.*)$")
CATEGORY_LINE = re.compile(CATEGORIES + r": Failed (\d+) of (\d+) tests")
NO_TESTS_LINE = "Done, but no tests were executed"
RUNNING_LINE = re.compile(r"Running (.+)\.\.\.$")


def isviewer_lines(log_text: str) -> list[str]:
    """The lines the ROM printed through the IS-Viewer, in order.

    The core logs each line as "isviewer: <text>"; a line too long for one log
    message arrives as "isviewer+ <piece>" pieces before its final part.
    """
    lines, pending = [], ""
    for raw in log_text.splitlines():
        match = ISVIEWER_LINE.search(raw)
        if not match:
            continue
        pending += match.group(2)
        if match.group(1) == ":":
            lines.append(pending)
            pending = ""
    if pending:
        lines.append(pending)
    return lines


def decode_systemtest_log(lines: list[str]) -> Verdict:
    """Per-test verdicts from n64-systemtest's printed output.

    Every test announces itself with "Running <name>..." and passes unless a
    "Test '<name>'[ with '<value>'] failed..." message follows before the next
    announcement (one message per failing value). The summary line ends the
    run: one "<Category>: Failed F of N tests" line per test level the build
    ran, the first on the "Finished in" line itself. Without the summary the
    last announced test is where the ROM stopped.
    """
    tests: list[dict] = []
    categories: dict[str, list[int]] = {}
    finished = False
    for index, line in enumerate(lines):
        running = RUNNING_LINE.fullmatch(line)
        if running:
            tests.append({"name": running.group(1), "status": "pass", "failures": []})
            continue
        found = SUMMARY_LINE.search(line)
        if found or line == NO_TESTS_LINE:
            finished = True
            for text in ([found.group(1)] if found else []) + lines[index + 1:]:
                category = CATEGORY_LINE.match(text)
                if not category:
                    break
                categories[category.group(1)] = [int(category.group(2)), int(category.group(3))]
            break
        if line.startswith("n64-systemtest "):
            continue  # the version line that precedes the summary
        if tests and line.startswith(f"Test '{tests[-1]['name']}'"):
            tests[-1]["status"] = "fail"
            tests[-1]["failures"].append(line[len(f"Test '{tests[-1]['name']}'"):].strip())
        elif tests and tests[-1]["failures"] and line:
            # Messages can span lines (soft asserts print arrays).
            tests[-1]["failures"][-1] += "\n" + line
    failed = [t["name"] for t in tests if t["status"] == "fail"]
    observed = {"tests": tests, "failed_tests": failed,
                "passed_tests": sum(t["status"] == "pass" for t in tests)}
    if not finished:
        if not tests:
            return Verdict("incomplete", "no IS-Viewer output from the ROM", observed)
        tests[-1]["status"] = "unfinished"
        observed["failed_tests"] = [t["name"] for t in tests if t["status"] == "fail"]
        observed["stopped_in"] = tests[-1]["name"]
        return Verdict("incomplete", f"stopped in '{tests[-1]['name']}' after {len(tests) - 1} tests, "
                                     f"{len(observed['failed_tests'])} failed", observed)
    failures = sum(f for f, _ in categories.values())
    total = sum(n for _, n in categories.values())
    observed.update({"failed": failures, "total": total, "categories": categories})
    if total == 0:
        return Verdict("fail", "the ROM finished without running a test", observed)
    if failures == 0:
        return Verdict("pass", f"0 of {total} tests failed", observed)
    return Verdict("fail", f"{failures} of {total} tests failed: " + ", ".join(failed[:12])
                   + (" ..." if len(failed) > 12 else ""), observed)


# ---------------------------------------------------------------------------
# krom_image: the VI's colour image against a reference picture.

PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
PNG_CHANNELS = {2: 3, 6: 4}      # 8-bit RGB and RGBA; the references use nothing else
# The VI's active lines per NTSC field, the mode every krom RDP ROM sets up
# (LIB/N64_GFX.INC ScreenNTSC: Y_SCALE = 0x100 * height / 60).
NTSC_FIELD_LINES = 240
MAX_REPORTED_DIFFS = 8
# The 2014-2015 grabber pictures repeat three or four scanlines in 240; twice that bounds the search.
MAX_DUPLICATED_SCANLINES = 8


def read_png(data: bytes) -> tuple[int, int, list[bytes]]:
    """(width, height, rows of packed 8-bit RGB) from a non-interlaced 8-bit RGB or RGBA PNG."""
    if data[:8] != PNG_SIGNATURE:
        raise DecodeError("reference is not a PNG")
    header, idat, pos = None, bytearray(), 8
    while pos + 8 <= len(data):
        length, kind = struct.unpack_from(">I4s", data, pos)
        chunk = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            header = struct.unpack(">IIBBBBB", chunk)
        elif kind == b"IDAT":
            idat += chunk
        elif kind == b"IEND":
            break
    if header is None:
        raise DecodeError("reference PNG has no IHDR")
    width, height, depth, colour, _, _, interlace = header
    if depth != 8 or interlace or colour not in PNG_CHANNELS:
        raise DecodeError(f"reference PNG layout (depth {depth}, colour type {colour}, interlace {interlace}) "
                          "is not 8-bit RGB or RGBA")
    channels = PNG_CHANNELS[colour]
    stride = width * channels
    raw = zlib.decompress(bytes(idat))
    if len(raw) != (stride + 1) * height:
        raise DecodeError("reference PNG data is truncated")
    rows, previous = [], bytearray(stride)
    for y in range(height):
        base = y * (stride + 1)
        kind, row = raw[base], bytearray(raw[base + 1:base + 1 + stride])
        for i in range(stride if kind else 0):
            left = row[i - channels] if i >= channels else 0
            up = previous[i]
            if kind == 1:
                row[i] = (row[i] + left) & 0xFF
            elif kind == 2:
                row[i] = (row[i] + up) & 0xFF
            elif kind == 3:
                row[i] = (row[i] + ((left + up) >> 1)) & 0xFF
            elif kind == 4:
                corner = previous[i - channels] if i >= channels else 0
                estimate = left + up - corner
                pa, pb, pc = abs(estimate - left), abs(estimate - up), abs(estimate - corner)
                row[i] = (row[i] + (left if pa <= pb and pa <= pc else up if pb <= pc else corner)) & 0xFF
            elif kind != 0:
                raise DecodeError(f"reference PNG row {y} uses unknown filter {kind}")
        previous = row
        rows.append(bytes(row) if channels == 3 else bytes(b for x in range(width) for b in row[x * 4:x * 4 + 3]))
    return width, height, rows


def vi_image(status: int, origin: int, width: int, y_scale: int) -> tuple[int, int, int, int]:
    """(origin, width, height, bytes per pixel) of the colour image the VI displays.

    Height is the number of framebuffer rows the VI scales onto one NTSC
    field. Bytes per pixel is 0 when the VI is blank or in a reserved mode.
    """
    pixel = {2: 2, 3: 4}.get(status & 3, 0)
    return origin & 0x00FFFFFF, width & 0xFFF, (y_scale & 0xFFF) * NTSC_FIELD_LINES // 1024, pixel


def _expand5(value: int) -> int:
    """A 5-bit channel as the 8 bits the reference PNGs use: bit replication."""
    return (value << 3) | (value >> 2)


def framebuffer_rgb(memory: bytes, origin: int, width: int, height: int, pixel: int) -> list[bytes]:
    """Rows of packed 8-bit RGB from a big-endian RGBA5551 or RGBA8888 colour image.

    Alpha (coverage) is dropped: the VI does not display it and the reference
    pictures do not carry it.
    """
    rows = []
    for y in range(height):
        line = memory[origin + y * width * pixel:origin + (y + 1) * width * pixel]
        if pixel == 4:
            rows.append(bytes(b for x in range(width) for b in line[x * 4:x * 4 + 3]))
        else:
            out = bytearray()
            for (word,) in struct.iter_unpack(">H", line):
                out += bytes((_expand5(word >> 11), _expand5((word >> 6) & 31), _expand5((word >> 1) & 31)))
            rows.append(bytes(out))
    return rows


def downscale_reference(rows: list[bytes], width: int, height: int, fb_width: int,
                        fb_height: int) -> list[bytes]:
    """The reference at framebuffer size, if it is an integer pixel-replicated enlargement of it.

    Some references are 640x480 or 320x240 pictures of a smaller screen; every
    block standing for one framebuffer pixel must be a single colour, so the
    comparison stays exact.
    """
    if fb_width == 0 or fb_height == 0 or width % fb_width or height % fb_height:
        raise DecodeError(f"reference {width}x{height} is not a whole multiple of the "
                          f"{fb_width}x{fb_height} framebuffer")
    sx, sy = width // fb_width, height // fb_height
    if (sx, sy) == (1, 1):
        return rows
    out = []
    for y in range(fb_height):
        block_rows = rows[y * sy:(y + 1) * sy]
        line = bytearray()
        for x in range(fb_width):
            colour = block_rows[0][x * sx * 3:x * sx * 3 + 3]
            if any(row[(x * sx + i) * 3:(x * sx + i) * 3 + 3] != colour for row in block_rows for i in range(sx)):
                raise DecodeError(f"reference is not a {sx}x{sy} pixel-replicated image of the framebuffer "
                                  f"(block at framebuffer pixel {x},{y} is not one colour)")
            line += colour
        out.append(bytes(line))
    return out


def _row_mismatches(got: bytes, want: bytes, width: int) -> int:
    if got == want:
        return 0
    return sum(got[x * 3:x * 3 + 3] != want[x * 3:x * 3 + 3] for x in range(width))


def align_duplicated_scanlines(actual: list[bytes], expected: list[bytes], width: int,
                               max_duplicates: int = MAX_DUPLICATED_SCANLINES) -> list[int]:
    """The framebuffer row each reference row shows, for a reference with duplicated scanlines.

    The 2014-2015 krom RDP pictures were taken with a screen grabber that
    repeated a few scanlines (upstream commit e53fc60f re-shot the CPU and RSP
    pictures for this reason; the RDP ones were never re-shot), so reference
    row y shows framebuffer row y - d(y), where d starts at 0, never falls and
    grows by at most one per row. Returns the mapping with the fewest
    mismatching pixels, preferring fewer duplicated rows on ties. Each row is
    still compared exactly; only the row correspondence is searched.
    """
    rows = min(len(actual), len(expected))
    # cost[d]: fewest mismatches over the rows so far with reference row y showing framebuffer row y - d.
    cost, back = [0] + [None] * max_duplicates, []
    for y in range(rows):
        step, choice = [None] * (max_duplicates + 1), [0] * (max_duplicates + 1)
        for d in range(min(y, max_duplicates) + 1):
            stay, grow = cost[d], cost[d - 1] if d else None
            if stay is None and grow is None:
                continue
            before, came = (stay, d) if grow is None or (stay is not None and stay <= grow) else (grow, d - 1)
            step[d] = before + _row_mismatches(actual[y - d], expected[y], width)
            choice[d] = came
        cost = step
        back.append(choice)
    d = min((c, d) for d, c in enumerate(cost) if c is not None)[1]
    mapping = []
    for y in range(rows - 1, -1, -1):
        mapping.append(y - d)
        d = back[y][d]
    return mapping[::-1]


def decode_krom_image(body: bytes, reference: bytes, duplicated_scanlines: bool = False) -> Verdict:
    _check(body)
    registers = (*struct.unpack_from("<III", body, VI_STATUS), *struct.unpack_from("<I", body, VI_Y_SCALE))
    return decode_krom_picture(rdram(body), registers, reference, duplicated_scanlines)


def decode_krom_picture(memory: bytes, registers: tuple[int, int, int, int], reference: bytes,
                        duplicated_scanlines: bool = False) -> Verdict:
    """Pass when every displayed pixel equals the reference picture exactly.

    RGBA5551 pixels are compared after expanding each 5-bit channel by bit
    replication, the form every 16-bit reference uses, so a reference pixel
    that is not such an expansion can never match: there is no tolerance.
    `duplicated_scanlines` marks a reference taken with the scanline-repeating
    grabber (`align_duplicated_scanlines`); its rows are matched to framebuffer
    rows first, and the pixels are then compared exactly. `registers` are the
    VI's status, origin, width and Y scale; `memory` is RDRAM in N64 byte order.
    """
    origin, width, height, pixel = vi_image(*registers)
    if not pixel or not width or not height:
        return Verdict("incomplete", f"the VI shows no colour image (width {width}, {height} rows, "
                                     f"{pixel * 8} bpp)")
    ref_width, ref_height, ref_rows = read_png(reference)
    expected = downscale_reference(ref_rows, ref_width, ref_height, width, height)
    if origin + width * height * pixel > RDRAM_SIZE:
        return Verdict("incomplete", f"colour image at 0x{origin:06x} runs past RDRAM")
    actual = framebuffer_rgb(memory, origin, width, height, pixel)
    mapping = list(range(height))
    if duplicated_scanlines:
        mapping = align_duplicated_scanlines(actual, expected, width)
    diffs, first, box = 0, [], None
    for y, want in enumerate(expected):
        got = actual[mapping[y]]
        if got == want:
            continue
        for x in range(width):
            g, w = got[x * 3:x * 3 + 3], want[x * 3:x * 3 + 3]
            if g != w:
                diffs += 1
                if len(first) < MAX_REPORTED_DIFFS:
                    first.append({"x": x, "y": y, "got": g.hex(), "want": w.hex()})
                box = (min(box[0], x), min(box[1], y), max(box[2], x), max(box[3], y)) if box else (x, y, x, y)
    observed = {"origin": f"0x{origin:06x}", "width": width, "height": height, "bpp": pixel * 8,
                "reference_size": [ref_width, ref_height], "differing_pixels": diffs, "first_differences": first,
                "difference_box": list(box) if box else None}
    aligned = ""
    if duplicated_scanlines:
        repeated = [y for y in range(1, height) if mapping[y] == mapping[y - 1]]
        observed["duplicated_reference_rows"] = repeated
        aligned = f" after aligning {len(repeated)} duplicated reference scanlines"
    if not diffs:
        return Verdict("pass", f"{width}x{height} {pixel * 8}bpp image equals the reference{aligned}", observed)
    return Verdict("fail", f"{diffs} of {width * height} pixels differ from the reference{aligned}, within "
                           f"({box[0]},{box[1]})-({box[2]},{box[3]})", observed)


# ---------------------------------------------------------------------------
# repeater64: the ROM's own per-case mismatch counts.

# src/rdpDumpTest.h (v2, commit ec567bd6): an RDPDumpTest holds testIdx,
# autoMode, then testCases[20], testRes[20] and testRegion[4] back to back.
# testRes[i] counts the pixels of case i that differ from the ROM's reference
# dump, 0xFFFFFFFF until the case has run. Every demo uses the test region
# {16, 48, SCREEN_WIDTH - 16, SCREEN_HEIGHT - 48}. Once every case has run,
# autoMode is cleared and the demo redraws case testIdx every frame, zeroing
# its count and counting again pixel by pixel; a state saved during that loop
# holds a partial count for that one case.
DUMP_TEST_CASES = 20
DUMP_TEST_REGION = struct.pack(">4i", 16, 48, 320 - 16, 240 - 48)
DUMP_TEST_NOT_RUN = 0xFFFFFFFF


def find_dump_test_results(memory: bytes, cases: list[int]) -> list[tuple[int, bool, list[int]]]:
    """(testIdx, autoMode, testRes) of every RDPDumpTest in RDRAM whose testCases are `cases`."""
    signature = struct.pack(f">{DUMP_TEST_CASES}I", *cases)
    found, start = [], memory.find(signature)
    while start != -1:
        results = start + 4 * DUMP_TEST_CASES
        region = results + 4 * DUMP_TEST_CASES
        if start % 4 == 0 and start >= 8 and memory[region:region + len(DUMP_TEST_REGION)] == DUMP_TEST_REGION:
            test_idx, auto_mode = struct.unpack_from(">IB", memory, start - 8)
            found.append((test_idx, bool(auto_mode),
                          list(struct.unpack_from(f">{DUMP_TEST_CASES}I", memory, results))))
        start = memory.find(signature, start + 1)
    return found


def decode_repeater64(body: bytes, check: dict) -> Verdict:
    if check["kind"] == "capture-only":
        _check(body)
        return Verdict("capture-only", "the demo shows its result only on screen; compare the capture with "
                                       "the hardware reference footage", {})
    cases = [int(c, 16) for c in check["cases"]]
    if len(cases) != DUMP_TEST_CASES:
        raise DecodeError(f"a dump-test check lists {DUMP_TEST_CASES} cases, not {len(cases)}")
    found = find_dump_test_results(rdram(body), cases)
    if not found:
        return Verdict("incomplete", "the demo's test cases are not in RDRAM: it never started "
                                     "(check the menu position) or the ROM crashed first", {})
    if len(found) > 1:
        return Verdict("incomplete", f"{len(found)} copies of the demo's test state in RDRAM", {})
    test_idx, auto_mode, results = found[0]
    per_case = {f"{case:08X}": (None if count == DUMP_TEST_NOT_RUN else count)
                for case, count in zip(cases, results)}
    # The case the demo keeps redrawing has a count that may stop anywhere in its
    # counting loop: a lower bound, which differs from run to run.
    recounting = f"{cases[test_idx]:08X}" if not auto_mode and test_idx < DUMP_TEST_CASES else None
    observed = {"mismatched_pixels": per_case, "recounting_case": recounting}
    not_run = [case for case, count in per_case.items() if count is None]
    failed = {case: count for case, count in per_case.items() if count}
    note = (f"; {recounting} is counted again every frame, so its count is a lower bound"
            if recounting and per_case[recounting] else "")
    if failed:
        listed = ", ".join(f"{case}: {count}" for case, count in list(failed.items())[:8])
        return Verdict("fail", f"{len(failed)} of {DUMP_TEST_CASES} cases differ from the ROM's reference "
                               f"({listed})" + (f"; {len(not_run)} not run" if not_run else "") + note, observed)
    if not_run:
        return Verdict("incomplete", f"{len(not_run)} of {DUMP_TEST_CASES} cases had not run", observed)
    return Verdict("pass", f"all {DUMP_TEST_CASES} cases match the ROM's reference", observed)


def decode(kind: str, body: bytes, test: dict, log_text: str | None = None,
           reference: bytes | None = None) -> Verdict:
    """`log_text` is the session log; suites that print through the IS-Viewer read it.

    `reference` is the staged reference file a `krom_image` test names.
    """
    if kind == "krom":
        return decode_krom(body, test["reference_cells"])
    if kind == "krom_image":
        if reference is None:
            raise DecodeError(f"{test['id']}: no reference picture staged")
        return decode_krom_image(body, reference, test["reference"].get("duplicated_scanlines", False))
    if kind == "repeater64":
        return decode_repeater64(body, test["check"])
    if kind == "dillon":
        return decode_dillon(body)
    if kind == "systemtest":
        lines = isviewer_lines(log_text or "")
        return decode_systemtest_log(lines) if lines else decode_systemtest(body)
    raise DecodeError(f"unknown decoder {kind!r}")
