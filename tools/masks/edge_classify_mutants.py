#!/usr/bin/env python3
"""Mutation check of edge_classify.py: each mutant must fail at least one test of test_edge_classify.

Each mutant takes out one rule the tests exist for. The check runs the tests once on the unchanged tool (they must
pass), then once per mutant (they must fail). A mutant whose pattern no longer matches the tool fails the check too,
so the list cannot rot into a no-op. Exits 77 (skipped) when numpy or Pillow is missing, like run_tests.py.

  edge_classify_mutants.py
"""
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOL = HERE/'edge_classify.py'

# (what the mutant breaks, pattern, replacement); patterns are multiline regular expressions over the tool's source.
MUTANTS = [
    ('masks from a class L provenance switch', r'^SWITCH = 0x600', 'SWITCH = 0x200'),
    ('no 1x rule', r"^    if base\.scale == '1x':", '    if False:'),
    ('no check of the E log line', r'for marker in \(lod\.PROV_MARKER, E_MARKER\):', 'for marker in (lod.PROV_MARKER,):'),
    ('masks written under the clamp-only schema', r"^SCHEMA = 'edge-mask/2'", "SCHEMA = 'edge-mask/1'"),
    ('a clamp-only taint core accepted', r'if E_MARKER_CLAMP_ONLY in text and E_MARKER not in text:', 'if False:'),
    ('the clamp-only log line taken for the E line', r'for marker in \(lod\.PROV_MARKER, E_MARKER\):',
     'for marker in (lod.PROV_MARKER, E_MARKER_CLAMP_ONLY):'),
    ('no load proof', r"^    lod\.print_load_proof\(\{'edge_classify': SELF_PROOF, 'lod_classify': LOD_PROOF\}\)$",
     '    pass'),
    ('a load proof without the lod_classify it loaded',
     r"^    lod\.print_load_proof\(\{'edge_classify': SELF_PROOF, 'lod_classify': LOD_PROOF\}\)$",
     "    lod.print_load_proof({'edge_classify': SELF_PROOF})"),
    ('a load proof naming the lod_classify beside the tool', r'^lod, LOD_PROOF = _load_lod\(\)$',
     "lod, _loaded = _load_lod()\nLOD_PROOF = (str(Path(__file__).resolve().parent/'lod_classify.py'), _loaded[1])"),
    ('a load proof of other bytes', r'^SELF_PROOF = lod\.source_proof\(__file__, Path\(__file__\)\.read_bytes\(\)\)$',
     "SELF_PROOF = lod.source_proof(__file__, b'')"),
]


def run_tests(tool):
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1', EDGE_CLASSIFY_UNDER_TEST=str(tool),
               EDGE_CLASSIFY_LOD=str(HERE/'lod_classify.py'))
    r = subprocess.run([sys.executable, '-m', 'unittest', 'test_edge_classify'], cwd=HERE, env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    return r.returncode, (r.stdout.strip().splitlines() or [''])[-1]


def main():
    missing = [m for m in ('numpy', 'PIL') if importlib.util.find_spec(m) is None]
    if missing:
        print(f'edge_classify_mutants: {", ".join(missing)} not importable by {sys.executable}: skipped')
        return 77
    rc, last = run_tests(TOOL)
    print(f'unchanged: {last}')
    if rc != 0:
        print('edge_classify_mutants: the tests fail on the unchanged tool', file=sys.stderr)
        return 1
    source = TOOL.read_text()
    survivors = []
    with tempfile.TemporaryDirectory(prefix='edge-mutants-') as tmp:
        for i, (what, pattern, replacement) in enumerate(MUTANTS, 1):
            mutant, n = re.subn(pattern, replacement, source, flags=re.M)
            if n == 0:
                print(f'm{i} ({what}): pattern not found in edge_classify.py')
                survivors.append(i)
                continue
            path = Path(tmp)/f'm{i}.py'
            path.write_text(mutant)
            rc, last = run_tests(path)
            print(f'm{i} ({what}): {last}')
            if rc == 0:
                survivors.append(i)
    if survivors:
        print(f'edge_classify_mutants: mutants {survivors} survive the tests', file=sys.stderr)
        return 1
    print(f'edge_classify_mutants: all {len(MUTANTS)} mutants fail the tests')
    return 0


if __name__ == '__main__':
    sys.exit(main())
