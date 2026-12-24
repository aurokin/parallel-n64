#!/usr/bin/env python3
"""run-tests.sh refuses test files that cannot do real work, and empty selections;
it keeps the heavy tier out of every profile but emu-heavy and names what it left out;
with --no-skips a skipped test fails the run.

Each case copies the real run-tests.sh beside a tiny CMake project (no
compiler) whose tests run files the case plants in the build dir, so a refusal
is shown on the script itself without building the core.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]

CMAKE_PROJECT = """cmake_minimum_required(VERSION 3.16)
project(run_tests_contract NONE)
enable_testing()
add_test(NAME emu.unit.planted COMMAND "${CMAKE_BINARY_DIR}/planted_test")
add_test(NAME emu.support.planted_contract COMMAND python3 "${CMAKE_SOURCE_DIR}/planted_contract.py")
add_test(NAME emu.unit.planted_heavy COMMAND python3 "${CMAKE_SOURCE_DIR}/planted_heavy.py")
set_tests_properties(emu.unit.planted_heavy PROPERTIES LABELS heavy)
set_tests_properties(emu.support.planted_contract PROPERTIES SKIP_RETURN_CODE 77)
"""
HEAVY_SKIPPED = "[tests] heavy-skipped=1: emu.unit.planted_heavy"


class RunTestsContract(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="run-tests-contract-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        shutil.copy2(REPO / "run-tests.sh", self.root / "run-tests.sh")
        (self.root / "CMakeLists.txt").write_text(CMAKE_PROJECT)
        self.build = self.root / "build/ctest"
        self.build.mkdir(parents=True)
        self.ran = self.root / "ran"
        self.plant_binary(Path(shutil.which("true")).read_bytes())
        self.plant_script(f"open({str(self.ran)!r}, 'a').write('contract\\n')\n")
        (self.root / "planted_heavy.py").write_text(f"open({str(self.ran)!r}, 'a').write('heavy\\n')\n")

    def plant_binary(self, content):
        binary = self.build / "planted_test"
        binary.write_bytes(content)
        binary.chmod(0o755)

    def plant_script(self, text):
        (self.root / "planted_contract.py").write_text(text)

    def run_tests(self, *args, **extra):
        env = {**os.environ, "PARALLEL_JOBS": "1", **extra}
        return subprocess.run(["bash", str(self.root / "run-tests.sh"), *args], cwd=self.root, env=env,
                              text=True, capture_output=True, timeout=120, check=False)

    def assert_refused(self, result, reason):
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn(reason, result.stderr)
        self.assertNotIn("[tests] run", result.stdout)
        self.assertFalse(self.ran.exists(), "a test ran after the refusal")

    def test_real_files_run(self):
        result = self.run_tests("--profile", "emu-required")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("100% tests passed, 0 tests failed out of 2", result.stdout)
        self.assertEqual(self.ran.read_text(), "contract\n")

    def test_the_default_suite_names_the_heavy_tests_it_skips(self):
        result = self.run_tests("--profile", "emu-required")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        lines = result.stdout.splitlines()
        self.assertEqual(lines.count(HEAVY_SKIPPED), 2, result.stdout)
        # Once more under ctest's summary, where a reader checks what passed.
        summary = lines.index("100% tests passed, 0 tests failed out of 2")
        self.assertIn(HEAVY_SKIPPED, lines[summary:])
        self.assertNotIn("heavy", self.ran.read_text())

    def test_the_list_names_the_skipped_heavy_tests_before_the_listing(self):
        result = self.run_tests("--list", "--profile", "emu-required")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        lines = result.stdout.splitlines()
        self.assertLess(lines.index(HEAVY_SKIPPED), lines.index("[tests] list"))
        self.assertNotIn("emu.unit.planted_heavy", "\n".join(lines[lines.index("[tests] list"):]))

    def test_a_failure_still_fails_after_the_heavy_report(self):
        self.plant_script("raise SystemExit(3)\n")
        result = self.run_tests("--profile", "emu-required")
        self.assertEqual(result.returncode, 8, result.stdout + result.stderr)  # ctest's "tests failed"
        self.assertEqual(result.stdout.splitlines()[-2], HEAVY_SKIPPED)

    def test_a_skipped_test_fails_only_with_no_skips(self):
        self.plant_script("raise SystemExit(77)\n")
        result = self.run_tests("--profile", "emu-required")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("100% tests passed", result.stdout)
        result = self.run_tests("--profile", "emu-required", "--no-skips")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("emu.support.planted_contract", result.stderr)

    def test_no_skips_passes_when_every_test_ran(self):
        # Printed by a test, not by ctest.
        self.plant_script("print('1/2 ***Skipped')\n")
        result = self.run_tests("--profile", "emu-required", "--no-skips", "--", "-V")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_emu_tsan_without_thread_sanitizer_is_no_success(self):
        result = self.run_tests("--profile", "emu-tsan", CXX="false", EMU_TSAN_FORCE="0")
        self.assertEqual(result.returncode, 77, result.stdout + result.stderr)
        self.assertIn("ThreadSanitizer is unavailable", result.stderr)

    def test_emu_heavy_runs_only_the_heavy_tier(self):
        result = self.run_tests("--profile", "emu-heavy")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("100% tests passed, 0 tests failed out of 1", result.stdout)
        self.assertEqual(self.ran.read_text(), "heavy\n")
        self.assertNotIn("heavy-skipped", result.stdout)

    def test_an_empty_test_binary_is_refused(self):
        self.plant_binary(b"")
        self.assert_refused(self.run_tests("--profile", "emu-required"),
                            f"emu.unit.planted: {self.build / 'planted_test'} is empty")

    def test_a_text_file_in_place_of_an_elf_is_refused(self):
        self.plant_binary(f"#!/bin/sh\necho binary >> '{self.ran}'\n".encode())
        self.assert_refused(self.run_tests("--profile", "emu-required"),
                            f"emu.unit.planted: {self.build / 'planted_test'} is not an ELF executable")

    def test_an_empty_contract_script_is_refused(self):
        self.plant_script("")
        self.assert_refused(self.run_tests("--profile", "emu-required"),
                            f"emu.support.planted_contract: {self.root / 'planted_contract.py'} is empty")

    def test_a_selection_without_tests_fails(self):
        result = self.run_tests("-R", "^emu\\.nothing$")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("No tests were found", result.stdout + result.stderr)
        self.assertFalse(self.ran.exists())


if __name__ == "__main__":
    unittest.main()
