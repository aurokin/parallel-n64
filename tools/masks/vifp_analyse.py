"""The VI filters' measured footprint, from emu_unit_vi_footprint_lavapipe_test's records.

  uv run --no-project --with numpy --with pillow python3 tools/masks/vifp_analyse.py RECORD_DIR [--per-factor] [--json OUT.json]

Each presented pixel that differs between the two scanouts is mapped back, with lod_classify.py's own VI geometry
(vi_path, presented_source), to the framebuffer sample it shows. The footprint is the box of offsets
d = planted sample - shown sample that the classifier must dilate the taint by: dilated(s) = any taint(s + d).

A plant at 2x and above is a k x k block of samples B. A changed shown sample s needs some d in the box with s + d
in B, so the box must reach max(B.min - s) on the high side and min(B.max - s) on the low side, per axis. At 1x B is
one sample and both are B - s. If the filters act per sample, every factor gives the same box.

Prints one row per (format, filter state, factor, scale) and the union per (format, filter state); --json writes
the per-state union, the table lod_classify.py carries. Refuses (exit 1) if a changed pixel is undrawn or further
than 8 samples from every plant's block.
"""
import gzip
import importlib.util
import json
import struct
import sys
from collections import defaultdict
from importlib.machinery import SourceFileLoader
from pathlib import Path
from types import SimpleNamespace

import numpy as np

HERE = Path(__file__).resolve().parent
_loader = SourceFileLoader('lod_classify_vifp', str(HERE/'lod_classify.py'))
lc = importlib.util.module_from_spec(importlib.util.spec_from_loader(_loader.name, _loader))
_loader.exec_module(lc)

HEADER = ('magic', 'fmt', 'k', 'xscale', 'yscale', 'status', 'aa', 'scale', 'divot', 'dither', 'gamma_dither',
          'hstart', 'vstart', 'width', 'origin', 'w', 'h', 'round', 'plants', 'changed')
FILTERS = ('aa', 'divot', 'dither', 'bilinear')


def records(path):
    data = gzip.decompress(path.read_bytes())
    pos = 0
    while pos < len(data):
        h = dict(zip(HEADER, struct.unpack_from('<20I', data, pos)))
        pos += 80
        assert h['magic'] == 0x50464956, path
        plants = np.frombuffer(data, '<u2', 3 * h['plants'], pos).reshape(-1, 3)
        pos += 6 * h['plants']
        changed = np.frombuffer(data, '<u2', 2 * h['changed'], pos).reshape(-1, 2)
        pos += 4 * h['changed']
        yield h, plants, changed


def geometry(h):
    """lod_classify's view of the record's scanout: (drawn, fy, fx) per presented pixel."""
    vi = [h['width'], 0, h['status'], 0, 0, 0, 0, 0, 0, 0, 0, h['xscale'], h['yscale'], h['hstart'], h['vstart'],
          h['origin']]
    options = dict.fromkeys(lc.OPTION_NAMES, 0)
    options.update(aa=h['aa'], scale=h['scale'], divot_filter=h['divot'], dither_filter=h['dither'],
                   gamma_dither=h['gamma_dither'])
    d = SimpleNamespace(vi=tuple(vi), options=options, factor=h['k'])
    g = lc.vi_path(d)
    drawn, fy, fx = lc.presented_source(d, g)
    if drawn.shape != (h['h'], h['w']):
        raise SystemExit(f'modelled presented image {drawn.shape} is not the probe\'s {h["h"]}x{h["w"]}')
    return drawn, fy, fx


def state_of(h):
    s = dict(aa=h['aa'], divot=h['divot'], dither=h['dither'], bilinear=h['scale'],
             gamma=int(bool(h['status'] & 8)), gamma_dither=h['gamma_dither'])
    return tuple(sorted(s.items()))


def main(argv):
    root = Path(argv[0])
    rows = {}
    union = {}
    bad = 0
    cache = {}
    for path in sorted(root.glob('*.bin.gz')):
        for h, plants, changed in records(path):
            gkey = (h['k'], h['xscale'], h['yscale'], h['hstart'], h['vstart'], h['status'] & 3)
            if gkey not in cache:
                cache[gkey] = geometry(h)
            drawn, fy, fx = cache[gkey]
            k = h['k']
            key = ('rgba5551' if h['fmt'] == 2 else 'rgba8888', state_of(h), k, (h['xscale'], h['yscale']))
            row = rows.setdefault(key, dict(box=None, changed=0, plants=0, spread=0))
            row['plants'] += len(plants)
            row['changed'] += len(changed)
            if not len(changed):
                continue
            X, Y = changed[:, 0].astype(int), changed[:, 1].astype(int)
            if not drawn[Y, X].all():
                print(f'UNDRAWN changed pixels in {path.name} round {h["round"]} {dict(state_of(h))}')
                bad += 1
            sy, sx = fy[Y, X].astype(int), fx[Y, X].astype(int)
            # A block plant (kind 0-2) is its pixel's k x k samples; a single-sample plant (kind 3-5) is one sample,
            # recorded in sample coordinates.
            one = plants[:, 2].astype(int) >= 3
            size = np.where(one, 1, k)
            bx0 = np.where(one, plants[:, 0].astype(int), plants[:, 0].astype(int) * k)
            by0 = np.where(one, plants[:, 1].astype(int), plants[:, 1].astype(int) * k)
            # Each changed sample against the nearest plant block (Chebyshev distance outside the block).
            dx = np.maximum(bx0[None, :] - sx[:, None], sx[:, None] - (bx0[None, :] + size[None, :] - 1)).clip(0)
            dy = np.maximum(by0[None, :] - sy[:, None], sy[:, None] - (by0[None, :] + size[None, :] - 1)).clip(0)
            dist = np.maximum(dx, dy)
            near = dist.argmin(1)
            if (dist[np.arange(len(sx)), near] > 8).any():
                print(f'UNATTRIBUTED changed pixels in {path.name} round {h["round"]} {dict(state_of(h))}')
                bad += 1
            px, py, ps = bx0[near], by0[near], size[near]
            hi_x, lo_x = int((px - sx).max()), int((px + ps - 1 - sx).min())
            hi_y, lo_y = int((py - sy).max()), int((py + ps - 1 - sy).min())
            # A plant whose change shows only on its own samples needs no box at all.
            box = (min(lo_x, 0), max(hi_x, 0), min(lo_y, 0), max(hi_y, 0))
            row['spread'] += len(set(near.tolist()))
            row['box'] = box if row['box'] is None else (min(row['box'][0], box[0]), max(row['box'][1], box[1]),
                                                       min(row['box'][2], box[2]), max(row['box'][3], box[3]))
    print('format\tstate\tk\tscale\tplants\tplants_seen\tchanged_px\tbox x0..x1 y0..y1 (samples)')
    for key in sorted(rows, key=lambda k: (k[0], k[1], k[2], k[3])):
        fmt, state, k, sc = key
        r = rows[key]
        on = '+'.join(n for n, v in state if v) or 'none'
        b = r['box'] or (0, 0, 0, 0)
        print(f'{fmt}\t{on}\t{k}\t{sc[0]:#x},{sc[1]:#x}\t{r["plants"]}\t{r["spread"]}\t{r["changed"]}\t'
              f'{b[0]}..{b[1]} {b[2]}..{b[3]}')
        u = union.setdefault((fmt, state), [0, 0, 0, 0, set()])
        u[0], u[1], u[2], u[3] = min(u[0], b[0]), max(u[1], b[1]), min(u[2], b[2]), max(u[3], b[3])
        u[4].add((k, b))
    print('\nunion per format and state (and whether every factor gave the same box)')
    out = {}
    for (fmt, state), u in sorted(union.items()):
        on = '+'.join(n for n, v in state if v) or 'none'
        per_k = defaultdict(set)
        for k, b in u[4]:
            per_k[k].add(b)
        boxes = {k: (min(b[0] for b in v), max(b[1] for b in v), min(b[2] for b in v), max(b[3] for b in v))
                 for k, v in per_k.items()}
        same = len(set(boxes.values())) == 1
        print(f'{fmt}\t{on}\t{u[0]}..{u[1]} {u[2]}..{u[3]}\t{"same at every factor" if same else boxes}')
        out[f'{fmt}:{on}'] = dict(format=fmt, state=dict(state), box=u[:4], per_factor={str(k): v for k, v in boxes.items()})
    # The classifier's box must equal the measured union: a spread beyond it is a mover class L would miss, and a
    # box wider than measured is growth nothing measured asks for.
    print('\nclassifier VI_FOOTPRINT against the measured union')
    for (fmt, state), u in sorted(union.items()):
        s = dict(state)
        want = tuple(u[:4])
        have = lc.VI_FOOTPRINT[tuple(bool(s[n]) for n in ('aa', 'divot', 'dither', 'bilinear'))]
        on = '+'.join(n for n, v in state if v) or 'none'
        if have != want:
            beyond = want[0] < have[0] or want[1] > have[1] or want[2] < have[2] or want[3] > have[3]
            print(f'{"BEYOND THE BOX" if beyond else "BOX WIDER THAN MEASURED"}\t{fmt}\t{on}\t'
                  f'measured {want}\tclassifier {have}')
            bad += 1
        if '--per-factor' in argv:
            for k, box in sorted(out[f'{fmt}:{on}']['per_factor'].items()):
                if tuple(box) != have:
                    print(f'FACTOR {k}x DIFFERS\t{fmt}\t{on}\tmeasured {tuple(box)}\tclassifier {have}')
                    bad += 1
    print(f'{len(union)} states checked, {bad} problems')
    if '--json' in argv:
        Path(argv[argv.index('--json') + 1]).write_text(json.dumps(out, indent=1) + '\n')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
