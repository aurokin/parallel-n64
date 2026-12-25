"""Movers class G: captures moved by the native span rules, explained by mask bit G.

  nspan_classify.py sidecars [--resume] TAINT_RUN                     a taint sidecar beside every capture of a
                                                                      taint run (lod_classify's sidecars, unchanged)
  nspan_classify.py mask CAND_RUN TAINT_RUN MASK_DIR                  build the masks (once per candidate lane)
  nspan_classify.py classify BASE_RUN CAND_RUN MASK_DIR > classes.tsv the movers report (MASK_DIR - : no masks, so
                                                                      every mover blocks; for 1x pairs)
  nspan_classify.py sample BASE_RUN CAND_RUN MASK_DIR OUT_DIR [N]     the hand-read set of tainted movers

This is lod_classify.py (class L) with the class G policy, as rrect_classify.py is with class P's. It imports
lod_classify for everything that does not depend on the class: reading runs, decoding version 2 provenance dumps,
mapping a dump's taint through the VI and the frontend onto a capture (sidecars), hostenv checks and the hand-read
crops. It looks for lod_classify in $NSPAN_CLASSIFY_LOD, else beside this file as lod_classify.py, else
lod_classify.py.new. Needs numpy and pillow.

The changes class G covers (ADR-0035 and ADR-0011 amendments of 2026-12-24), all at factor N above 1 and all on the
native pixel grid: a snapped rectangle takes its span from the native line; a rectangle whose snap was lifted for a
replacement covers the native pixels of its snapped draw; the right and bottom edge of a flat screen triangle go out
to the end of their native pixel. The taint core (the landing plus tools/taint-variants/nspan.patch, never landing)
with PARALLEL_RDP_HIRES_X=0x1200 marks the native pixels these draws can change on the CPU, from the draw commands.

Unlike the other classes' taint cores it changes no draw, so it renders as the CANDIDATE, and the masks belong to the
candidate's captures. Marks cover whole native pixels, last until an opaque fill or copy rectangle covers them, and
spread between a colour and a depth image over the whole area their draws are clipped to: too large, never too small.
So a mask over more than MAX_MASK_SHARE of its capture decides nothing (G-WIDE): a regression would pass inside it.

mask refuses, writing nothing, unless all of these hold:
  - CAND and TAINT hold the same scenarios and capture checkpoints, every record clean, with one scale and pack
    mode per capture across both runs; no capture is 1x (the rules are off there, nothing may move);
  - CAND carries no runner env but COMMON_ENV; TAINT carries exactly CAND's env plus PARALLEL_RDP_HIRES_X=0x1200 and
    PARALLEL_RDP_HIRES_DIAG_DIR; TAINT ran one core and its retroarch.log has both the provenance line and G_MARKER;
  - TAINT reproduces every CAND capture byte for byte and ends in the CAND end state;
  - every TAINT capture has its sidecar, made for that capture, or the refusal record sidecars wrote for it (a
    capture older than every dump of its scenario); the two runs' driver/kernel identities agree.
MASK_DIR (new) gets mask.json (schema SCHEMA, so another class's mask directory is refused, and the reverse; and the
refused captures), index.tsv (its base_sha256 column holds the CAND capture's) and masks/*.png, as class L's. A
refused capture's row names lod's REFUSED_MASK, never an empty mask, so a mover there is G-NO-MASK.

classify lists every capture whose sha256 differs between BASE_RUN and CAND_RUN, in the first class that applies:

  G-FORBIDDEN  the capture is 1x: the rules are off there, nothing may move.
  G-NO-MASK    MASK_DIR is -, has no row for the capture, or the row is for another scale or mode, or was made
               against another candidate capture, or sidecars refused the capture, or the mask is empty.
  G-OUTSIDE    at least one differing pixel lies outside the mask.
  G-WIDE       every differing pixel lies inside the mask, but the mask covers more than MAX_MASK_SHARE of the capture.
  G            every differing pixel lies inside the mask.

BASE and CAND must carry the same runner env.

The limit of class G is class L's: it proves only that nothing moved where no changed edge reached. The hand-read
(`sample`) looks at tainted movers themselves.

Exit status: 2 if any capture is G-FORBIDDEN, G-NO-MASK, G-OUTSIDE or G-WIDE; 1 for unclean input or a refused mask; else 0.
An empty report exits 0: the result 1x pairs must give.

Every subcommand first prints lod_classify's load proof line on stderr, naming this file and the lod_classify it
loaded (resolved path and sha256 of the bytes that ran): "masks-tools: {...}".
"""
from __future__ import annotations

import collections
import hashlib
import importlib.util
import json
import os
import sys
from importlib.machinery import SourceFileLoader
from pathlib import Path

import numpy as np
from PIL import Image


def _load_lod():
    here = Path(__file__).resolve().parent
    named = os.environ.get('NSPAN_CLASSIFY_LOD')
    candidates = [Path(named)] if named else [here/'lod_classify.py', here/'lod_classify.py.new']
    path = next((p for p in candidates if p.is_file()), None)
    if path is None:
        raise SystemExit(f'nspan_classify: lod_classify not found ({", ".join(map(str, candidates))})')
    # A private module name: this tool's copy of class L's helpers is never the lod_classify another tool imports.
    loader = SourceFileLoader('lod_classify_for_nspan', str(path))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
    # Run the bytes that are hashed, so the load proof names exactly what ran.
    source = path.read_bytes()
    exec(compile(source, str(path), 'exec'), module.__dict__)
    return module, module.source_proof(path, source)


lod, LOD_PROOF = _load_lod()
SELF_PROOF = lod.source_proof(__file__, Path(__file__).read_bytes())
Unclean = lod.Unclean
read_run, load_rgb, shown = lod.read_run, lod.load_rgb, lod.shown
SIDECAR_SCHEMA = lod.SIDECAR_SCHEMA

SWITCH_ENV, DIR_ENV = lod.PROV_ENV, lod.PROV_DIR_ENV
SWITCH = 0x1200
TAINT_KEYS = {SWITCH_ENV, DIR_ENV}
# Runner env a lane may carry on every run of a pair: the native texture rectangle option, which decides whether 1-
# and 2-cycle texture rectangles are snapped. Fill and copy rectangles and bars are under the rules either way.
COMMON_ENV = {'PARALLEL_RDP_NATIVE_TEXRECT_OVERRIDE'}
G_MARKER = 'paraLLEl-RDP nspan diag: native span taint (mask bit G; rendering unchanged)'
SCHEMA = 'nspan-mask/1'
# Set before any mask was seen.
MAX_MASK_SHARE = 0.10
MOVER_CLASSES = ('G',)
BLOCKING = ('G-FORBIDDEN', 'G-NO-MASK', 'G-OUTSIDE', 'G-WIDE')
CLASSES = MOVER_CLASSES + BLOCKING
INDEX_COLUMNS, REPORT_COLUMNS = lod.INDEX_COLUMNS, lod.REPORT_COLUMNS


def forbidden(capture) -> str:
    """Why nothing may move in this capture, or '' when the rules can act there."""
    return '1x: the native span rules are off at 1x' if capture.scale == '1x' else ''


# ------------------------------------------------------------------ mask

def check_mask_inputs(cand: Path, taint: Path) -> tuple[dict, dict, dict, dict]:
    """The two runs' captures and records, or Unclean naming the first rule they break (module docstring)."""
    (cc, cr), (tc, tr) = read_run(cand), read_run(taint)
    if not (cc.keys() == tc.keys() and cr.keys() == tr.keys()):
        raise Unclean('candidate and taint runs differ in scenarios or capture checkpoints')
    lod.same_conditions({'candidate': cc, 'taint': tc}, cc)
    off = sorted(f'{s}@{f} {c.mode} {c.scale}' for (s, f), c in cc.items() if forbidden(c))
    if off:
        raise Unclean(f'no mask for 1x captures (the rules are off there, nothing may move): {shown(off)}')
    cores = {r.core for r in tr.values()}
    if len(cores) != 1 or None in cores:
        raise Unclean(f'the taint run must run one core; records name {sorted(map(str, cores))}')
    for s in cr:
        cenv, tenv = cr[s].env, tr[s].env
        if set(cenv) - COMMON_ENV:
            raise Unclean(f'{s}: the candidate run carries runner env other than {sorted(COMMON_ENV)}: {cenv}')
        if tenv.get(SWITCH_ENV) is None or int(str(tenv[SWITCH_ENV]), 0) != SWITCH:
            raise Unclean(f'{s}: the taint run needs exactly {SWITCH_ENV}={SWITCH:#x}, it has {tenv.get(SWITCH_ENV)}')
        if DIR_ENV not in tenv or {k: v for k, v in tenv.items() if k not in TAINT_KEYS} != cenv:
            raise Unclean(f'{s}: the taint run must carry {DIR_ENV} and otherwise exactly the candidate run\'s env '
                          f'{cenv}, it has {tenv}')
        text = tr[s].log.read_text(errors='replace') if tr[s].log.is_file() else ''
        for marker in (lod.PROV_MARKER, G_MARKER):
            if marker not in text:
                raise Unclean(f'{s}: the taint run\'s retroarch.log lacks "{marker}"')
        if tr[s].end_state != cr[s].end_state:
            raise Unclean(f'{s}: the taint run ends in another state than the candidate run')
    differing = sorted(f'{s}@{f}' for (s, f) in cc if tc[(s, f)].sha256 != cc[(s, f)].sha256)
    if differing:
        raise Unclean(f'the taint run does not reproduce {len(differing)} candidate captures, so it does not render '
                      f'as the candidate core: {shown(differing)}')
    if not lod.identities_agree([(cand, taint, ('candidate', 'taint'))]):
        raise Unclean('candidate and taint ran under different driver/kernel identities')
    return cc, tc, cr, tr


def make_masks(cand: Path, taint: Path, out: Path) -> int:
    cc, tc, cr, tr = check_mask_inputs(cand, taint)
    rows, nonempty, refused, _ = lod.mask_rows(cc, tc, out)
    (out/'mask.json').write_text(json.dumps(dict(
        schema=SCHEMA, candidate=str(cand), taint=str(taint), taint_core_sha256=next(iter(tr.values())).core,
        switch=f'{SWITCH_ENV}={SWITCH:#x}', env=next(iter(cr.values())).env, captures=len(rows),
        nonempty=nonempty, refused=refused), indent=1) + '\n')
    print(f'{len(rows)} captures, {nonempty} with a non-empty class G taint'
          + (f', {len(refused)} refused ({shown(r["capture"] for r in refused)})' if refused else '')
          + f'; masks in {out}', file=sys.stderr)
    return 0


# ------------------------------------------------------------------ classify

def load_masks(root: Path) -> dict:
    """{(scenario, after_frames): MaskRow} from a MASK_DIR that `mask` wrote."""
    meta = root/'mask.json'
    if not meta.is_file() or json.loads(meta.read_text()).get('schema') != SCHEMA:
        raise Unclean(f'{root} is not a class G mask directory ({SCHEMA} mask.json)')
    lines = (root/'index.tsv').read_text().splitlines()
    if tuple(lines[0].split('\t')) != INDEX_COLUMNS:
        raise Unclean(f'{root}/index.tsv: unexpected columns')
    out = {}
    for line in lines[1:]:
        f = dict(zip(INDEX_COLUMNS, line.split('\t')))
        out[(f['scenario'], int(f['after_frames']))] = lod.MaskRow(
            f['scale'], f['mode'], f['base_sha256'], f['mask'], f['mask_sha256'], int(f['mask_px']),
            (int(f['height']), int(f['width'])))
    return out


def mask_problem(row, cand) -> str:
    """Why the capture is not in the predicted set, or '' when the row is this capture's non-empty mask."""
    if row is None:
        return 'no mask row for this capture'
    if (row.scale, row.mode) != (cand.scale, cand.mode):
        return f'the mask is for {row.mode} {row.scale}, the capture is {cand.mode} {cand.scale}'
    if row.base_sha256 != cand.sha256:
        return 'the mask was made against another candidate capture'
    if row.mask == lod.REFUSED_MASK:
        return lod.REFUSED_PROBLEM
    if not row.mask_px:
        return 'the mask is empty: no changed edge is predicted here'
    return ''


def classify_capture(old: np.ndarray, new: np.ndarray, cand, row, root: Path | None) -> dict:
    """One mover's class and metrics (module docstring)."""
    delta = np.abs(new - old).max(-1)
    moved = delta > 0
    out = dict(changed_px=int(moved.sum()), max_delta=int(delta.max()), scale=cand.scale, mode=cand.mode,
               mask_px=row.mask_px if row else 0, inside_px=0, outside_px=0, outside_bbox='-',
               mask_sha256=row.mask_sha256 if row else '-')
    why = forbidden(cand)
    if why:
        return dict(out, **{'class': 'G-FORBIDDEN', 'reason': f'{why}, no capture may move'})
    problem = 'no masks were given (MASK_DIR -)' if root is None else mask_problem(row, cand)
    if problem:
        return dict(out, **{'class': 'G-NO-MASK', 'reason': problem})
    inside = row.pixels(root)
    if inside.shape != moved.shape:
        raise Unclean(f'mask {row.mask} is {inside.shape}, the capture {moved.shape}')
    outside = moved & ~inside
    out.update(inside_px=int((moved & inside).sum()), outside_px=int(outside.sum()))
    if out['outside_px']:
        ys, xs = np.nonzero(outside)
        out['outside_bbox'] = f'{xs.min()},{ys.min()},{xs.max() + 1},{ys.max() + 1}'
        return dict(out, **{'class': 'G-OUTSIDE', 'reason': f'{out["outside_px"]} moved pixels outside the mask'})
    if row.mask_px > MAX_MASK_SHARE * moved.size:
        return dict(out, **{'class': 'G-WIDE', 'reason': f'not decided: the mask covers {row.mask_px / moved.size:.0%} '
                                                         f'of the capture, more than {MAX_MASK_SHARE:.0%}'})
    return dict(out, **{'class': 'G', 'reason': 'every moved pixel is inside the native span mask'})


def same_env(br: dict, cr: dict) -> None:
    for s in br:
        if br[s].env != cr[s].env:
            raise Unclean(f'{s}: base and candidate ran with different runner env ({br[s].env} vs {cr[s].env})')


def classify_runs(base: Path, cand: Path, mask_dir: str) -> int:
    (bc, br), (cc, cr) = read_run(base), read_run(cand)
    if bc.keys() != cc.keys() or br.keys() != cr.keys():
        raise Unclean('scenario or capture sets differ')
    lod.same_conditions({'base': bc, 'candidate': cc}, bc)
    same_env(br, cr)
    if not lod.identities_agree([(base, cand, ('base', 'candidate'))]):
        raise Unclean('base and candidate ran under different driver/kernel identities')
    root = None if mask_dir == '-' else Path(mask_dir)
    masks = load_masks(root) if root else {}
    movers = [k for k in sorted(bc) if bc[k].sha256 != cc[k].sha256]
    print('\t'.join(REPORT_COLUMNS))
    counts = collections.Counter()
    for key in movers:
        b, c = bc[key], cc[key]
        old, new = load_rgb(b.path, b.sha256), load_rgb(c.path, c.sha256)
        if old.shape != new.shape:
            raise Unclean(f'size mismatch {b.path} {old.shape} vs {c.path} {new.shape}')
        r = classify_capture(old, new, c, masks.get(key), root)
        counts[(key[0].split('-')[0], r['class'])] += 1
        print(*key, *(r[col] for col in REPORT_COLUMNS[2:]), sep='\t', flush=True)
    by_class = collections.Counter()
    for (_, cls), n in counts.items():
        by_class[cls] += n
    print(f'{len(movers)}/{len(bc)} captures moved: ' + ', '.join(f'{c} {by_class[c]}' for c in CLASSES),
          file=sys.stderr)
    for game in sorted({g for g, _ in counts}):
        print(f'  {game}: ' + ', '.join(f'{c} {counts[(game, c)]}' for c in CLASSES if counts[(game, c)]),
              file=sys.stderr)
    still = [k for k, row in masks.items() if row.mask_px and k in bc and k not in movers]
    if still:
        print(f'{len(still)} captures with a non-empty mask did not move (allowed): '
              f'{shown(f"{s}@{f}" for s, f in still)}', file=sys.stderr)
    if any(by_class[c] for c in BLOCKING):
        print('G-FORBIDDEN, G-NO-MASK, G-OUTSIDE or G-WIDE: a mover the native span rules do not explain',
              file=sys.stderr)
        return 2
    return 0


# ------------------------------------------------------------------ hand-read sample

SAMPLE_COLUMNS = lod.SAMPLE_COLUMNS


def sample_movers(base: Path, cand: Path, mask_dir: Path, out: Path, per_scenario: int = lod.SAMPLE_PER_SCENARIO) -> int:
    """class L's hand-read set (lod_classify.sample_movers, same selection and crops) over class G masks."""
    (bc, _), (cc, _) = read_run(base), read_run(cand)
    if bc.keys() != cc.keys():
        raise Unclean('scenario or capture sets differ')
    masks = load_masks(mask_dir)
    out.mkdir(parents=True, exist_ok=False)
    rows, tile = [], lod.SAMPLE_TILE
    for scenario in sorted({s for s, _ in bc}):
        queues = []
        for key in sorted(k for k in bc if k[0] == scenario and bc[k].sha256 != cc[k].sha256):
            row = masks.get(key)
            if row is None or mask_problem(row, cc[key]):
                continue
            old, new = load_rgb(bc[key].path, bc[key].sha256), load_rgb(cc[key].path, cc[key].sha256)
            delta = np.abs(new - old).max(-1)
            taint = row.pixels(mask_dir)
            queues.append((key, old, new, delta, taint, lod.sample_tiles(delta > 0, taint)))
        taken = 0
        while taken < per_scenario and any(q[-1] for q in queues):
            for key, old, new, delta, taint, tiles in queues:
                if not tiles or taken >= per_scenario:
                    continue
                n, y0, x0 = tiles.pop(0)
                y1, x1 = min(y0 + tile, old.shape[0]), min(x0 + tile, old.shape[1])
                name = f'{key[0]}@{key[1]}-{x0}-{y0}.png'
                Image.fromarray(lod.triptych(old[y0:y1, x0:x1], new[y0:y1, x0:x1], delta[y0:y1, x0:x1] > 0,
                                             taint[y0:y1, x0:x1]), 'RGB').save(out/name)
                rows.append((key[0], key[1], name, x0, y0, x1, y1, n, int(taint[y0:y1, x0:x1].sum()),
                             int(delta[y0:y1, x0:x1].max())))
                taken += 1
    with (out/'index.tsv').open('w') as f:
        f.write('\t'.join(SAMPLE_COLUMNS) + '\n')
        f.writelines('\t'.join(map(str, r)) + '\n' for r in rows)
    print(f'{len(rows)} hand-read crops of tainted movers in {out}', file=sys.stderr)
    return 0


def main(argv: list[str]) -> int:
    lod.print_load_proof({'nspan_classify': SELF_PROOF, 'lod_classify': LOD_PROOF})
    try:
        if argv[:1] == ['sidecars'] and len(argv) in (2, 3) and argv[1:-1] in ([], ['--resume']):
            lod.write_sidecars(Path(argv[-1]), resume=len(argv) == 3)
            return 0
        if argv[:1] == ['mask'] and len(argv) == 4:
            return make_masks(*map(Path, argv[1:]))
        if argv[:1] == ['classify'] and len(argv) == 4:
            return classify_runs(Path(argv[1]), Path(argv[2]), argv[3])
        if argv[:1] == ['sample'] and len(argv) in (5, 6):
            return sample_movers(*map(Path, argv[1:5]), *(int(x) for x in argv[5:]))
    except Unclean as e:
        print(f'unclean input: {e}', file=sys.stderr)
        return 1
    print(__doc__.split('\n\n')[0], file=sys.stderr)
    return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
