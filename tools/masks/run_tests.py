#!/usr/bin/env python3
"""Runs one of this directory's test modules or checks for ctest, and skips (exit 77) when numpy or Pillow is missing.

  run_tests.py test_edge_classify      a unittest module (a name starting with test_)
  run_tests.py edge_classify_mutants   a script (any other name)

MASKS_PYTHON=PATH runs it under that interpreter instead of this one. It is an explicit override: a PATH that is not
an executable file fails (exit 1) instead of skipping. A gate sets it to its own venv; without it the ctest's
python3 runs, and skips where numpy is missing.

MASKS_HOSTENV_DIR=DIR puts DIR, which holds the lane infrastructure's hostenv.py, on the module path of the run, so
that lod_classify's driver identity check (and its two tests) run instead of being skipped.

Before the run it prints one line, so the caller can record what the run used:
  run_tests: python=PATH VERSION numpy=VERSION Pillow=VERSION
"""
import importlib.util
import os
import platform
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SKIP = 77
ACTIVE = 'MASKS_PYTHON_ACTIVE'   # set on the re-executed run, so it does not re-execute again


def main():
    if len(sys.argv) != 2 or not (HERE/f'{sys.argv[1]}.py').is_file():
        print(__doc__, file=sys.stderr)
        return 2
    name = sys.argv[1]
    override = os.environ.get('MASKS_PYTHON')
    if override and os.environ.get(ACTIVE) != override:
        if not (os.path.isfile(override) and os.access(override, os.X_OK)):
            print(f'run_tests: MASKS_PYTHON={override} is not an executable file', file=sys.stderr)
            return 1
        sys.stdout.flush()
        os.execve(override, [override, str(HERE/'run_tests.py'), name], dict(os.environ, **{ACTIVE: override}))
    missing = [m for m in ('numpy', 'PIL') if importlib.util.find_spec(m) is None]
    if missing:
        print(f'run_tests: {", ".join(missing)} not importable by {sys.executable}: skipped')
        return SKIP
    import numpy
    import PIL
    print(f'run_tests: python={sys.executable} {platform.python_version()} numpy={numpy.__version__} '
          f'Pillow={PIL.__version__}', flush=True)
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1')
    if hostenv_dir := os.environ.get('MASKS_HOSTENV_DIR'):
        env['PYTHONPATH'] = os.pathsep.join(p for p in (hostenv_dir, env.get('PYTHONPATH')) if p)
    command = [sys.executable, '-m', 'unittest', name] if name.startswith('test_') else \
        [sys.executable, str(HERE/f'{name}.py')]
    return subprocess.run(command, cwd=HERE, env=env).returncode


if __name__ == '__main__':
    sys.exit(main())
