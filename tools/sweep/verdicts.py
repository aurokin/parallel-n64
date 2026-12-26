"""Mechanical verdicts for one boot-sweep run.

`classify` is a pure function of an observation (exit class, log flags, frames
reached, per-capture hash and blank flag) and the plan it ran (frames,
capture frames, frozen threshold). It says nothing about whether a title,
menu or gameplay was reached; contact sheets carry that judgment.
"""

from __future__ import annotations

import re
from typing import Any

VERDICTS = ("pass", "frozen", "stalled", "blank", "quit-fail", "hang", "crash", "load-fail", "error")

# run_scenarios exit classes that mean the harness, not the core, failed.
HARNESS_FAILURES = {"artifact-failed", "not-run", "capture-failed", "savefile-failed"}
# Exit classes of a run whose every step completed but whose frontend had to be forced down.
FORCED_QUIT = {"forced", "orphan-reaped"}
LOAD_FAILURE_TEXT = ("failed to load content", "failed to load rom", "rom rejected")


def load_failure_logged(log_text: str) -> bool:
    lowered = log_text.lower()
    return any(text in lowered for text in LOAD_FAILURE_TEXT)


PICTURES_LINE = re.compile(r"Pictures: (\d+) new in (\d+) fields, the last at field (\d+); at most (\d+) fields")


def logged_pictures(log_text: str) -> dict[str, int] | None:
    """The core's count of new pictures (vi_controller.h), or None for a core without it."""
    found = PICTURES_LINE.findall(log_text)
    return dict(zip(("count", "fields", "last", "longest"), map(int, found[-1]))) if found else None


PAK_LINE = re.compile(r"Controller ([1-4]), Automatic: (Memory Pak|Rumble Pak|no pak), ")
PAK_VALUES = {"Memory Pak": "memory", "Rumble Pak": "rumble", "no pak": "none"}


def logged_paks(log_text: str) -> dict[str, str]:
    """The pak the core gave each controller that is on Automatic, when the game started."""
    paks: dict[str, str] = {}
    for port, pak in PAK_LINE.findall(log_text):
        paks.setdefault(port, PAK_VALUES[pak])  # a reset logs the lines again
    return paks


# Five seconds without a new picture, by the core's count: the game stands still.
STILL_FIELDS = 300


def stopped_black(captures: list[dict[str, Any]], pictures: dict[str, int] | None) -> bool:
    """The run ends on a black capture and the core saw no new picture for STILL_FIELDS.

    Neither alone is a failure: a game may wait at a menu, or be black while it loads. A
    count of 0 says nothing, since the core cannot see a game draw into the shown buffer.
    """
    return bool(pictures and pictures["count"] and captures and captures[-1]["blank"]
                and pictures["fields"] - pictures["last"] >= STILL_FIELDS)


# The VI's dither filter moves a still picture by one level from field to field, so
# captures of a screen that never changes are rarely byte-identical. In the December 22
# library sweep, 16 of 409 titles stood still for five or more captures with a largest
# difference of exactly 1 and passed; every one was waiting at a menu or prompt.
DITHER_MAX_LEVEL = 1


def same_picture(a: Any, b: Any) -> bool:
    """Whether two Pillow images differ by VI dither at most, in every channel of every pixel."""
    from PIL import ImageChops
    if a.size != b.size:
        return False
    extrema = ImageChops.difference(a.convert("RGB"), b.convert("RGB")).getextrema()
    return max(high for _, high in extrema) <= DITHER_MAX_LEVEL


def static_from(captures: list[dict[str, Any]]) -> tuple[int | None, int]:
    """Frame where the trailing run of unchanging captures starts, and its length.

    A capture is unchanged from the last one when the files are identical or its
    `matches_last` says they show the same_picture. The frame is None unless at
    least two trailing captures are the same.
    """
    if not captures:
        return None, 0
    last = captures[-1]["sha256"]
    count = 0
    for capture in reversed(captures):
        if capture["sha256"] != last and not capture.get("matches_last"):
            break
        count += 1
    return (captures[-count]["frame"] if count >= 2 else None), count


# Thumbnails for the near-static rule: 16x12 grayscale, box-filtered. Two captures
# whose thumbnails differ by at most this mean absolute level (0-255) show the same
# picture with local motion only. Measured on the November 20 hard-title sweep:
# Banjo-Tooie stuck on one scene with animated water stays under 2.2 against its
# last capture; a change of screen measures 10 or more.
THUMB_SIZE = (16, 12)
NEAR_STATIC_MAD = 4.0


def capture_thumbnail(image: Any) -> str:
    """Hex string of the capture's 16x12 grayscale thumbnail. `image` is a Pillow image."""
    from PIL import Image
    return image.convert("L").resize(THUMB_SIZE, Image.Resampling.BOX).tobytes().hex()


def thumbnail_distance(a: str, b: str) -> float:
    x, y = bytes.fromhex(a), bytes.fromhex(b)
    return sum(abs(p - q) for p, q in zip(x, y)) / len(x)


def near_static(captures: list[dict[str, Any]]) -> bool:
    """Every capture shows the last capture's picture, give or take local motion."""
    thumbs = [c.get("thumb") for c in captures]
    if len(thumbs) < 2 or not all(thumbs):
        return False
    return all(thumbnail_distance(t, thumbs[-1]) <= NEAR_STATIC_MAD for t in thumbs)


# Progress against a reference run of the same ROM and input pattern. Consecutive
# captures whose thumbnails differ by more than SCENE_CHANGE_MAD show different
# scenes. A run has stalled when the reference went on to change scene at least
# MIN_MISSED_SCENE_CHANGES times after this run's last change. Measured on the
# December 11 hard-title runs (8 captures each): a Conker intro that stopped for
# good at frame 1,420 behind a flickering scene misses 5 changes on both RSPs
# and was a mechanical pass. In 226 other comparisons from those runs no
# verdict changes; the largest miss between two runs that reach play is 2
# (Turok 2, one scene fewer after a timing change).
SCENE_CHANGE_MAD = 6.0
MIN_MISSED_SCENE_CHANGES = 3


def scene_change_frames(captures: list[dict[str, Any]]) -> list[int] | None:
    """Frames of the captures that show a new scene, or None without thumbnails."""
    thumbs = [c.get("thumb") for c in captures]
    if not thumbs or not all(thumbs):
        return None
    return [captures[i + 1]["frame"] for i in range(len(captures) - 1)
            if thumbnail_distance(thumbs[i], thumbs[i + 1]) > SCENE_CHANGE_MAD]


def progress(captures: list[dict[str, Any]], reference: list[dict[str, Any]]) -> dict[str, Any]:
    """Whether a complete run kept changing scene for as long as its reference did.

    `reference` is the capture list of a passing run of the same ROM and
    input pattern. The result is `unknown` when the two series cannot be
    compared: different capture frames, or a capture without a thumbnail.
    """
    changes, expected = scene_change_frames(captures), scene_change_frames(reference)
    result: dict[str, Any] = {"progress": "unknown", "scene_change_frames": changes,
                              "reference_scene_change_frames": expected, "missed_scene_change_frames": None}
    if changes is None or expected is None or [c["frame"] for c in captures] != [c["frame"] for c in reference]:
        return result
    last = changes[-1] if changes else captures[0]["frame"]
    missed = [frame for frame in expected if frame > last]
    stalled = len(missed) >= MIN_MISSED_SCENE_CHANGES
    return {**result, "progress": "stalled" if stalled else "advancing", "missed_scene_change_frames": missed}


def screen_class(captures: list[dict[str, Any]], frozen_min_captures: int) -> dict[str, Any]:
    """Visual class of a complete capture series: blank, frozen or pass.

    Besides unchanging tails (static_from), two cases are not a pass: most captures blank,
    the last one included (`blank`/`mostly-blank`), and every capture the same
    picture apart from local motion (`frozen`/`near-static`). A run that shows
    progress and then waits at a screen with some motion stays a pass.
    """
    first_frame, static_count = static_from(captures)
    nonblank = [c["frame"] for c in captures if not c["blank"]]
    result: dict[str, Any] = {"static_from_frame": first_frame, "static_captures": static_count,
                              "first_nonblank_frame": nonblank[0] if nonblank else None}
    if not nonblank:
        return {**result, "screen": "blank", "screen_sub": None}
    if static_count >= frozen_min_captures:
        sub = "static-from-start" if static_count == len(captures) else "advanced-then-static"
        return {**result, "screen": "frozen", "screen_sub": sub}
    if captures[-1]["blank"] and len(captures) - len(nonblank) >= frozen_min_captures:
        return {**result, "screen": "blank", "screen_sub": "mostly-blank"}
    if near_static(captures):
        return {**result, "screen": "frozen", "screen_sub": "near-static"}
    return {**result, "screen": "pass", "screen_sub": None}


def classify(observation: dict[str, Any], plan: dict[str, Any],
             reference: list[dict[str, Any]] | None = None) -> dict[str, Any]:
    """Verdict, sub-class and supporting fields for one run.

    `observation`: exit_class, log_flags, frames_run, load_failure_logged,
    captures [{frame, sha256, blank}] and the core's pictures (logged_pictures). `plan`: frames, captures (frame list)
    and frozen_min_captures. `reference`: the captures of a passing run of
    the same ROM and input pattern; with it, a run that would pass is
    `stalled` when it stopped changing scene well before the reference did.
    """
    exit_class = observation["exit_class"]
    flags = set(observation.get("log_flags") or [])
    captures = observation.get("captures") or []
    complete = (observation["frames_run"] == plan["frames"]
                and [c["frame"] for c in captures] == list(plan["captures"]))
    screen = screen_class(captures, plan["frozen_min_captures"]) if complete else {
        "screen": None, "screen_sub": None, "static_from_frame": None,
        "static_captures": 0, "first_nonblank_frame": None}
    if screen["screen"] == "pass" and stopped_black(captures, observation.get("pictures")):
        screen = {**screen, "screen": "blank", "screen_sub": "stopped-black"}
    advance = (progress(captures, reference) if complete and reference is not None else
               {"progress": None, "scene_change_frames": scene_change_frames(captures) if complete else None,
                "reference_scene_change_frames": None, "missed_scene_change_frames": None})
    screen = {**screen, **advance}

    def verdict(name: str, sub: str | None, reason: str) -> dict[str, Any]:
        return {"verdict": name, "sub_class": sub, "reason": reason, "complete": complete, **screen}

    if exit_class == "load-failed" or observation.get("load_failure_logged"):
        return verdict("load-fail", None, "frontend could not load the content")
    if exit_class in HARNESS_FAILURES:
        return verdict("error", exit_class, observation.get("error") or exit_class)
    # The renderer dropped work, so the captures are not the game's picture.
    if exit_class == "renderer-failure":
        return verdict("error", exit_class, observation.get("error") or exit_class)
    if complete:
        if exit_class == "clean" and screen["screen"] == "pass" and advance["progress"] == "stalled":
            changes, missed = advance["scene_change_frames"], advance["missed_scene_change_frames"]
            return verdict("stalled", "behind-reference",
                           (f"no scene change after frame {changes[-1]}" if changes else "no scene change at all")
                           + f"; the reference changed scene {len(missed)} more times (frames "
                           + ", ".join(map(str, missed)) + ")")
        if exit_class == "clean":
            return verdict(screen["screen"], screen["screen_sub"], {
                "blank": {None: "every capture is blank",
                          "mostly-blank": "most captures are blank, the last one included",
                          "stopped-black": "black at the end, with no new picture for at least "
                                           f"{STILL_FIELDS} fields"}.get(screen["screen_sub"]),
                "frozen": f"picture unchanged from frame {screen['static_from_frame']} to the end"
                          if screen["screen_sub"] != "near-static"
                          else "every capture shows the same picture apart from local motion",
                "pass": "all frames and captures completed; no failure signal"}[screen["screen"]])
        # Every step finished; only shutdown failed. `screen` keeps the visual class.
        if exit_class in FORCED_QUIT or "stop-failed" in flags:
            sub = ("quit-timeout" if "quit-timeout" in flags else "stop-failed" if "stop-failed" in flags
                   else exit_class)
            return verdict("quit-fail", sub, "all frames completed; the frontend did not quit cleanly")
    if "ttl-expired" in flags:
        return verdict("hang", "ttl", f"session TTL expired at frame {observation['frames_run']}")
    if exit_class == "step-timeout":
        return verdict("hang", "step", f"stopped stepping at frame {observation['frames_run']}")
    if exit_class == "timeout":
        return verdict("hang", "unresponsive",
                       f"a command timed out at frame {observation['frames_run']} with the frontend alive")
    if exit_class == "nonzero":
        return verdict("crash", None, f"frontend exited at frame {observation['frames_run']}")
    return verdict("error", exit_class, f"unclassified exit {exit_class} at frame {observation['frames_run']}")


def capture_is_blank(image: Any) -> bool:
    """At most three colours, or at least 99.5% of pixels with max RGB <= 8.

    The tolerance ignores near-black dither and a few isolated bright pixels.
    `image` is a Pillow image.
    """
    rgb = image.convert("RGB")
    if rgb.getcolors(3) is not None:
        return True
    from PIL import ImageChops
    r, g, b = rgb.split()
    histogram = ImageChops.lighter(ImageChops.lighter(r, g), b).histogram()
    return sum(histogram[:9]) * 1000 >= rgb.width * rgb.height * 995
