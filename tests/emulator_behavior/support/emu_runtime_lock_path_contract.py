#!/usr/bin/env python3
"""Every runtime-lock user resolves one host-wide path, whatever TMPDIR says.

One RetroArch per host holds only if every caller contends for the same lock.
A caller with a private TMPDIR (as test suites and lane jobs have) once got a
private lock. These tests read the path each user would lock through its print
mode or path function; none of them opens or locks the host lock.
"""
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
ADAPTERS = REPO / "tools/adapters"
sys.path.insert(0, str(REPO / "tools/benchmark"))
import run_benchmark as bench

HOST_LOCK = "/tmp/parallel-n64-retroarch-runtime.lock"


class RuntimeLockPathContract(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="runtime-lock-")
        self.addCleanup(temp.cleanup)
        self.private = Path(temp.name)
        self.env = {k: v for k, v in os.environ.items() if k != "PARALLEL_N64_RUNTIME_LOCK"}
        self.env["TMPDIR"] = str(self.private)

    def resolved(self, env):
        """The lock path each of the three users would take under env."""
        def adapter(*args):
            return subprocess.run(["bash", *map(str, args)], env=env, text=True, capture_output=True,
                                  timeout=30, check=True).stdout.strip()
        return {
            "interactive": adapter(ADAPTERS / "retroarch_interactive_session.sh", "runtime-lock"),
            "batch": adapter(ADAPTERS / "retroarch_stdin_session.sh", "--print-runtime-lock"),
            "benchmark": str(bench.runtime_lock_path(env)),
        }

    def test_a_private_tmpdir_does_not_move_the_lock(self):
        for empty_override in (False, True):
            env = dict(self.env)
            if empty_override:
                env["PARALLEL_N64_RUNTIME_LOCK"] = ""
            with self.subTest(empty_override=empty_override):
                self.assertEqual(self.resolved(env), dict.fromkeys(("interactive", "batch", "benchmark"), HOST_LOCK))
        self.assertEqual(list(self.private.iterdir()), [])

    def test_the_test_override_is_the_only_way_to_move_it(self):
        private_lock = str(self.private / "parallel-n64-retroarch-runtime.lock")
        env = {**self.env, "PARALLEL_N64_RUNTIME_LOCK": private_lock}
        self.assertEqual(self.resolved(env), dict.fromkeys(("interactive", "batch", "benchmark"), private_lock))
        self.assertFalse(Path(private_lock).exists())


if __name__ == "__main__":
    unittest.main()
