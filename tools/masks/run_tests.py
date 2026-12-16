#!/usr/bin/env python3
"""Runs one of this directory's unittest modules for ctest, and skips (exit 77) when numpy or Pillow is missing.

  run_tests.py test_edge_classify
  run_tests.py test_lod_classify
"""
import importlib.util
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SKIP = 77


def main():
    if len(sys.argv) != 2 or not (HERE/f'{sys.argv[1]}.py').is_file():
        print(__doc__, file=sys.stderr)
        return 2
    missing = [m for m in ('numpy', 'PIL') if importlib.util.find_spec(m) is None]
    if missing:
        print(f'run_tests: {", ".join(missing)} not importable by {sys.executable}: skipped')
        return SKIP
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1')
    return subprocess.run([sys.executable, '-m', 'unittest', sys.argv[1]], cwd=HERE, env=env).returncode


if __name__ == '__main__':
    sys.exit(main())
