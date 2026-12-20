"""Check that the class P taint variant (tools/taint-variants/rrect.patch) still applies to this tree.

The class P taint core is this tree with rrect.patch applied and the shader bank regenerated
(tools/taint-variants/apply.sh); it is never built from this tree as is. On a shipped tree this checks that
`apply.sh --check rrect` passes, so the variant still builds from this commit. Its exit 77 fails here too, because a
shipped tree is never the variant itself. That no shipped source reads a diagnostic switch, and that no shipped build
file names the variants, is emu.support.taint_variant_lod's check, and holds for every variant.

The patch makes this test's ctest entry pass --variant. The variant tree then checks the opposite: it is this tree
with the patch applied (the patch reverses cleanly), and its renderer reads the class P switch (0x800) and logs the
line rrect_classify.py requires of a taint run.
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
PATCH = REPO / "tools/taint-variants/rrect.patch"
RENDERER = REPO / "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_renderer.cpp"
CLASSIFIER = REPO / "tools/masks/rrect_classify.py"
VARIANT = "--variant" in sys.argv


def run(*command):
    return subprocess.run(command, cwd=REPO, capture_output=True, text=True, check=False)


@unittest.skipIf(VARIANT, "the variant tree")
class ShippedTree(unittest.TestCase):
    def test_the_rrect_variant_applies_to_this_tree(self):
        result = run("bash", str(APPLY), "--check", "rrect")
        self.assertEqual(result.returncode, 0, "apply.sh --check rrect must pass on a shipped tree "
                         "(77: git is missing, or this tree already is the variant):\n" + result.stdout + result.stderr)


@unittest.skipUnless(VARIANT, "a shipped tree")
class VariantTree(unittest.TestCase):
    def test_this_tree_is_the_rrect_variant(self):
        self.assertIsNotNone(shutil.which("git"), "git is needed to check the patch")
        result = run("git", "apply", "--reverse", "--check", "--", str(PATCH))
        self.assertEqual(result.returncode, 0, "this tree is not exactly rrect.patch applied:\n" + result.stderr)

    def test_the_renderer_reads_the_p_switch_and_logs_the_p_line(self):
        source = RENDERER.read_text(errors="replace")
        self.assertIn("& 0x800u", source)
        # The classifier's P_MARKER, read without importing the classifier (it needs numpy).
        marker = next(ast.literal_eval(node.value) for node in ast.parse(CLASSIFIER.read_text()).body
                      if isinstance(node, ast.Assign) and getattr(node.targets[0], "id", "") == "P_MARKER")
        # Adjacent C string literals joined, as the compiler joins them.
        self.assertIn(marker, re.sub(r'"\s*\n\s*"', "", source))


if __name__ == "__main__":
    unittest.main(argv=[a for a in sys.argv if a != "--variant"])
