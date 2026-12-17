"""Check that the class L taint variant (tools/taint-variants/lod.patch) still applies and that no shipped build
carries a taint variant.

The class L taint core is never built from this tree as is. It is this tree with lod.patch applied and the shader
bank regenerated (tools/taint-variants/apply.sh). The patch is the only way in. So on a shipped tree this checks:

  - `apply.sh --check lod` passes: the patch applies, so the variant still builds from this commit. Its exit 77
    fails here too, because a shipped tree is never the variant itself;
  - no core source reads a diagnostic switch (PARALLEL_RDP_HIRES_X, PARALLEL_RDP_HIRES_DIAG_*): without that code a
    build cannot turn provenance tracking on, whatever its options;
  - no file of the shipped build (run-build.sh, the Makefiles, jni) names tools/taint-variants or tools/masks.

The patch makes this test's ctest entry pass --variant. The variant tree then checks the opposite: it is this tree
with the patch applied (the patch reverses cleanly), and its renderer reads the switch.

This is a source check. It does not prove that the committed shader bank was generated from these sources; the bank
regeneration check does that. Nor does it prove that a variant core renders as the base does; the class L NEUTRAL
lanes do that.
"""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import unittest

REPO = Path(__file__).resolve().parents[3]
APPLY = REPO / "tools/taint-variants/apply.sh"
PATCH = REPO / "tools/taint-variants/lod.patch"
# Everything compiled into the libretro core.
CORE_SOURCES = ("mupen64plus-video-paraLLEl", "mupen64plus-core", "mupen64plus-rsp-paraLLEl",
                "mupen64plus-rsp-cxd4", "libretro")
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".h", ".hpp", ".comp", ".frag", ".vert"}
SWITCH = re.compile(r"PARALLEL_RDP_HIRES_(X|DIAG_[A-Z_]+)\b")
SHIPPED_BUILD = ("run-build.sh", "Makefile", "Makefile.common", "jni/Android.mk", "jni/Application.mk")
VARIANT = "--variant" in sys.argv


def switch_readers():
    """Core source files that name a diagnostic switch, as repository-relative paths."""
    found = []
    for top in CORE_SOURCES:
        for path in sorted((REPO / top).rglob("*")):
            if path.suffix in SOURCE_SUFFIXES and path.is_file():
                if SWITCH.search(path.read_text(errors="replace")):
                    found.append(str(path.relative_to(REPO)))
    return found


def run(*command):
    return subprocess.run(command, cwd=REPO, capture_output=True, text=True, check=False)


@unittest.skipIf(VARIANT, "the variant tree")
class ShippedTree(unittest.TestCase):
    def test_the_lod_variant_applies_to_this_tree(self):
        result = run("bash", str(APPLY), "--check", "lod")
        self.assertEqual(result.returncode, 0, "apply.sh --check lod must pass on a shipped tree "
                         "(77: git is missing, or this tree already is the variant):\n" + result.stdout + result.stderr)

    def test_no_core_source_reads_a_diagnostic_switch(self):
        self.assertEqual(switch_readers(), [])

    def test_the_shipped_build_names_no_variant_or_mask_tool(self):
        named = [name for name in SHIPPED_BUILD if (REPO / name).is_file() and
                 re.search(r"taint-variants|tools/masks", (REPO / name).read_text(errors="replace"))]
        self.assertEqual(named, [])


@unittest.skipUnless(VARIANT, "a shipped tree")
class VariantTree(unittest.TestCase):
    def test_this_tree_is_the_lod_variant(self):
        self.assertIsNotNone(shutil.which("git"), "git is needed to check the patch")
        result = run("git", "apply", "--reverse", "--check", "--", str(PATCH))
        self.assertEqual(result.returncode, 0, "this tree is not exactly lod.patch applied:\n" + result.stderr)

    def test_the_renderer_reads_the_switch(self):
        self.assertIn("mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_renderer.cpp", switch_readers())


if __name__ == "__main__":
    unittest.main(argv=[a for a in sys.argv if a != "--variant"])
