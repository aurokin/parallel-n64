"""Check that the upscaling fit's test-only override can never be reached in a shipped build.

The renderer lowers a factor that exceeds the device's limits (rdp_upscaling_fit.hpp). The 8x lavapipe tests need 8x
itself, past lavapipe's 128 MiB storage range, so rdp_renderer.cpp has an override that keeps the requested factor
when PARALLEL_RDP_TEST_UPSCALING_FIT=off. It is compiled only under PARALLEL_RDP_TEST_UPSCALING_FIT_OVERRIDE, which
tests/emulator_behavior/CMakeLists.txt defines on its renderer library and nothing else defines. Without the macro
the code that reads the variable does not exist, whatever the environment holds. So on this tree this checks:

  - outside tests/ and docs/, the macro appears only in preprocessor conditionals: no source #defines it and no
    build file (run-build.sh, the Makefiles, config.mk, jni, the root CMakeLists.txt, tools) passes it;
  - outside tests/ and docs/, the variable appears only in C/C++ core source lines inside an
    #ifdef PARALLEL_RDP_TEST_UPSCALING_FIT_OVERRIDE (or #if defined(...)) block, never in an #else branch;
  - a taint variant (tools/taint-variants/*.patch) is read by diff section: a section aimed at tests/ or docs/ is
    test-only like those files, so the variants' own 8x tests may set the override as the tree's do; every other
    section is scanned like any other file, and a section whose target is not certain is scanned too;
  - the test build does define the macro on emu_parallel_rdp, so the 8x lavapipe tests really get the override
    (they also check the factor they got);
  - with UPSCALING_FIT_SHIPPED_CORE naming a core built by the shipped build (build_core.sh, run-build.sh), that
    binary holds neither the variable's name nor the override's log text. Skipped when unset.

This is a source check, like emu.support.taint_variant_*: it does not build a core. That the clamp engages without
the override is emu.unit.upscaling_fit_lavapipe; that the override keeps 8x is the heavy tier's 8x tests.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import unittest

REPO = Path(__file__).resolve().parents[3]
MACRO = "PARALLEL_RDP_TEST_UPSCALING_FIT_OVERRIDE"
VARIABLE = "PARALLEL_RDP_TEST_UPSCALING_FIT"
OVERRIDE_LINE = b"Upscaling fit overridden"
# Files that may name the macro and the variable freely: the test build, its tests, and the docs.
TEST_ONLY_PREFIXES = ("tests/", "docs/")
C_SUFFIXES = {".c", ".cc", ".cpp", ".h", ".hpp"}
CONDITIONAL = re.compile(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)$")
GUARD = re.compile(r"^(?:ifdef\s+%s\b|if\s+defined\s*\(?\s*%s\b)" % (MACRO, MACRO))
# No word boundaries: "-DPARALLEL_RDP_..." has none before the name. The variable is the macro's prefix, so it is
# matched only where "_OVERRIDE" does not follow.
NAMED_VARIABLE = re.compile(VARIABLE + r"(?!_OVERRIDE)")
# The taint variants: diffs no shipped build applies. Each section's lines belong to the file it targets.
VARIANT_DIR = "tools/taint-variants/"
DIFF_HEADER = re.compile(r"^diff --git a/(\S+) b/(\S+)$")
FILE_LINE = re.compile(r"^(?:---|\+\+\+) (?:[ab]/(\S+)|/dev/null)$")


def patch_test_only_lines(text):
    """Line numbers (from 1) of a patch's lines that sit in a section aimed at tests/ or docs/.

    A section's target is certain only when its header is "diff --git a/P b/P" with one path P and every
    "--- a/"/"+++ b/" line before its first hunk names P (or /dev/null). Any other header, a file line naming
    another path, and the lines before the first header leave the section without a target: it is scanned."""
    exempt = set()
    target = None
    in_hunk = False
    for number, line in enumerate(text.splitlines(), 1):
        if line.startswith("diff "):
            header = DIFF_HEADER.match(line)
            target = header.group(1) if header and header.group(1) == header.group(2) else None
            in_hunk = False
        elif line.startswith("@@"):
            in_hunk = True
        elif not in_hunk and line.startswith(("--- ", "+++ ")):
            named = FILE_LINE.match(line)
            if not named or (named.group(1) is not None and named.group(1) != target):
                target = None
        test_only = target is not None and target.startswith(TEST_ONLY_PREFIXES)
        if test_only:
            exempt.add(number)
    return exempt


def tracked_files():
    result = subprocess.run(["git", "ls-files", "-z"], cwd=REPO, capture_output=True, check=False)
    if result.returncode != 0:
        raise unittest.SkipTest("not a git checkout: " + result.stderr.decode(errors="replace").strip())
    return [name for name in result.stdout.decode().split("\0") if name]


def mentions():
    """(path, line number, line, guarded) for each line outside tests/ and docs/ that names the macro or variable.
    guarded says the line sits inside an #ifdef MACRO / #if defined(MACRO) branch of a C/C++ file."""
    found = []
    for name in tracked_files():
        if name.startswith(TEST_ONLY_PREFIXES):
            continue
        path = REPO / name
        if not path.is_file():
            continue
        text = path.read_text(errors="replace")
        if MACRO not in text and VARIABLE not in text:
            continue
        is_c = path.suffix in C_SUFFIXES
        exempt = patch_test_only_lines(text) if name.startswith(VARIANT_DIR) and name.endswith(".patch") else set()
        stack = []  # one bool per open conditional: is this branch the macro's own?
        for number, line in enumerate(text.splitlines(), 1):
            if number in exempt:
                continue
            cond = CONDITIONAL.match(line) if is_c else None
            if cond:
                kind, rest = cond.group(1), cond.group(2).strip()
                if kind.startswith("if"):
                    stack.append(bool(GUARD.match(f"{kind} {rest}")))
                elif kind in ("else", "elif") and stack:
                    stack[-1] = False
                elif kind == "endif" and stack:
                    stack.pop()
            if MACRO in line or NAMED_VARIABLE.search(line):
                found.append((name, number, line.strip(), is_c and any(stack), bool(cond)))
    return found


class ShippedTreeCannotReachTheOverride(unittest.TestCase):
    def test_the_macro_appears_only_in_preprocessor_conditionals(self):
        bad = [f"{name}:{number}: {line}" for name, number, line, _, cond in mentions()
               if MACRO in line and not (cond and not re.match(r"^\s*#\s*define\b", line))]
        self.assertEqual(bad, [], "only the test build may define the override's macro")

    def test_the_variable_is_read_only_under_the_macro(self):
        bad = [f"{name}:{number}: {line}" for name, number, line, guarded, cond in mentions()
               if NAMED_VARIABLE.search(line) and not guarded and not cond]
        self.assertEqual(bad, [], f"every line outside tests/ and docs/ naming {VARIABLE} must sit under #ifdef {MACRO}")

    def test_the_renderer_holds_the_override(self):
        # Guards the check above from passing on an empty tree: the override exists, and only under the macro.
        guarded = [name for name, _, line, g, _ in mentions() if g and NAMED_VARIABLE.search(line)]
        self.assertIn("mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_renderer.cpp", guarded)

    def test_the_test_build_defines_the_macro(self):
        cmake = (REPO / "tests/emulator_behavior/CMakeLists.txt").read_text(errors="replace")
        self.assertRegex(cmake, r"target_compile_definitions\(\s*emu_parallel_rdp\s+PRIVATE\s+%s\b" % MACRO)

    def test_a_shipped_core_carries_no_override(self):
        core = os.environ.get("UPSCALING_FIT_SHIPPED_CORE")
        if not core:
            self.skipTest("UPSCALING_FIT_SHIPPED_CORE is not set")
        data = Path(core).read_bytes()
        self.assertNotIn(VARIABLE.encode(), data)
        self.assertNotIn(OVERRIDE_LINE, data)


ENV_LINE = "+  ENVIRONMENT " + VARIABLE + "=off)"
# The line the mutant below replaces. Split so this file holds it once.
MUTANT_SITE = "test_only = target is not None and " "target.startswith(TEST_ONLY_PREFIXES)"


def file_section(path, body=ENV_LINE, old=None, new=None, header=None):
    header = header or f"diff --git a/{path} b/{path}"
    return (f"{header}\nindex 1111111..2222222 100644\n--- {old or 'a/' + path}\n+++ {new or 'b/' + path}\n"
            f"@@ -1,2 +1,3 @@\n context\n{body}\n context\n")


def flagged(text, test_only_lines=patch_test_only_lines):
    """The lines of a variant patch that name the variable outside a test-only section."""
    exempt = test_only_lines(text)
    return [number for number, line in enumerate(text.splitlines(), 1)
            if NAMED_VARIABLE.search(line) and number not in exempt]


class TaintVariantSections(unittest.TestCase):
    def test_a_section_aimed_at_tests_may_set_the_override(self):
        text = (file_section("tests/emulator_behavior/CMakeLists.txt")
                + file_section("docs/adr/0001-x.md", "+" + VARIABLE + "=off keeps 8x."))
        self.assertEqual(flagged(text), [])

    def check_a_shipped_section_is_scanned(self, test_only_lines):
        test_section = file_section("tests/emulator_behavior/CMakeLists.txt")
        for path in ("src/x.cpp", "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_renderer.cpp",
                     "CMakeLists.txt", "tools/masks/x.py", "testsuite/x.cpp"):
            text = test_section + file_section(path)
            first = len(test_section.splitlines())
            self.assertEqual([text.splitlines()[n - 1] for n in flagged(text, test_only_lines) if n > first],
                             [ENV_LINE], path)

    def test_the_same_line_aimed_at_a_shipped_path_is_scanned(self):
        self.check_a_shipped_section_is_scanned(patch_test_only_lines)

    def test_a_malformed_or_ambiguous_section_fails_closed(self):
        t = "tests/emulator_behavior/CMakeLists.txt"
        cases = {
            "a rename": file_section(t, new="b/src/x.txt", header=f"diff --git a/{t} b/src/x.txt"),
            "no b/ path": file_section(t, header=f"diff --git a/{t}"),
            "a path with a space": file_section("tests/a b.txt"),
            "a +++ line naming another path": file_section(t, new="b/src/x.txt"),
            "a --- line naming another path": file_section(t, old="a/src/x.txt"),
            "a file line without a/ or b/": file_section(t, new=t),
            "a line before any header": ENV_LINE + "\n" + file_section(t),
            "a header that is not diff --git": file_section(t, header=f"diff -u a/{t} b/{t}"),
        }
        for case, text in cases.items():
            self.assertEqual(len(flagged(text)), 1, case)

    def test_a_mutant_exempting_every_patch_line_is_caught(self):
        source = Path(__file__).read_text()
        self.assertEqual(source.count(MUTANT_SITE), 1)
        namespace = {"__name__": "upscaling_fit_override_mutant", "__file__": __file__}
        exec(compile(source.replace(MUTANT_SITE, "test_only = True"), "mutant", "exec"), namespace)
        with self.assertRaises(AssertionError):
            self.check_a_shipped_section_is_scanned(namespace["patch_test_only_lines"])


if __name__ == "__main__":
    if shutil.which("git") is None:
        print("SKIP: git is needed to list the tree")
        raise SystemExit(77)
    unittest.main()
