"""Check that the class G taint variant (tools/taint-variants/nspan.patch) still applies to this tree.

The class G taint core is this tree with nspan.patch applied (tools/taint-variants/apply.sh); it is never built from
this tree as is. On a shipped tree this checks that
`apply.sh --check nspan` passes, so the variant still builds from this commit. Its exit 77 fails here too, because a
shipped tree is never the variant itself. That no shipped source reads a diagnostic switch, and that no shipped build
file names the variants, is emu.support.taint_variant_lod's check, and holds for every variant.

The patch makes this test's ctest entry pass --variant. The variant tree then checks the opposite: it is this tree
with the patch applied (the patch reverses cleanly), the patch changes no shader, its renderer reads the class G switch (0x1200) and logs the
line nspan_classify.py requires of a taint run.
"""
from pathlib import Path
import ast
import re
import shutil
import subprocess
import sys
import unittest

REPO = Path(__file__).resolve().parents[3]
APPLY = REPO / "tools/taint-variants/apply.sh"
PATCH = REPO / "tools/taint-variants/nspan.patch"
RENDERER = REPO / "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_renderer.cpp"
CLASSIFIER = REPO / "tools/masks/nspan_classify.py"
VARIANT = "--variant" in sys.argv


def run(*command):
    return subprocess.run(command, cwd=REPO, capture_output=True, text=True, check=False)


@unittest.skipIf(VARIANT, "the variant tree")
class ShippedTree(unittest.TestCase):
    def test_the_nspan_variant_applies_to_this_tree(self):
        result = run("bash", str(APPLY), "--check", "nspan")
        self.assertEqual(result.returncode, 0, "apply.sh --check nspan must pass on a shipped tree "
                         "(77: git is missing, or this tree already is the variant):\n" + result.stdout + result.stderr)

    def test_the_nspan_variant_changes_no_shader(self):
        # It renders as the landing; a mask made from another rendering would explain nothing.
        self.assertNotIn("/shaders/", PATCH.read_text(errors="replace"))


@unittest.skipUnless(VARIANT, "a shipped tree")
class VariantTree(unittest.TestCase):
    def test_this_tree_is_the_nspan_variant(self):
        self.assertIsNotNone(shutil.which("git"), "git is needed to check the patch")
        result = run("git", "apply", "--reverse", "--check", "--", str(PATCH))
        self.assertEqual(result.returncode, 0, "this tree is not exactly nspan.patch applied:\n" + result.stderr)

    def test_the_renderer_reads_the_g_switch_and_logs_the_g_line(self):
        source = RENDERER.read_text(errors="replace")
        self.assertIn("== 0x1200u", source)
        # The classifier's G_MARKER, read without importing the classifier (it needs numpy).
        marker = next(ast.literal_eval(node.value) for node in ast.parse(CLASSIFIER.read_text()).body
                      if isinstance(node, ast.Assign) and getattr(node.targets[0], "id", "") == "G_MARKER")
        # Adjacent C string literals joined, as the compiler joins them.
        self.assertIn(marker, re.sub(r'"\s*\n\s*"', "", source))


if __name__ == "__main__":
    unittest.main(argv=[a for a in sys.argv if a != "--variant"])
