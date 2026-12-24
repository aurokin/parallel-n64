"""Movers class L: captures moved by the hi-res LOD denominator fix, explained by LOD-change provenance.

  lod_classify.py sidecars [--resume] PROV_RUN                       a taint sidecar beside every capture of a
                                                                     provenance run (lane.py does this, --resume)
  lod_classify.py mask BASE_RUN PROV_RUN MASK_DIR                    build the masks (once per base lane)
  lod_classify.py classify BASE_RUN CAND_RUN MASK_DIR > classes.tsv  the movers report state_gate.py reads
                                                                     (MASK_DIR may be - for a pack-off or 1x pair)
  lod_classify.py sample BASE_RUN CAND_RUN MASK_DIR OUT_DIR [N]      the hand-read set of tainted movers

Needs numpy and pillow; on hosts without them run it as
`uv run --with numpy --with pillow python3 lod_classify.py ...`.

The fix changes the replacement LOD denominator from 32*k*O to 32*O, so at k x the replacement LOD of a trilinear
sample was log2(k) levels too fine. The provenance core (the landing's base plus diagnostic commits, never landing)
renders exactly as the base does and, with PARALLEL_RDP_HIRES_X=512, keeps a taint bit per upscaled framebuffer
sample: a write taints its sample when a replaced sample whose clamped LOD differs between the old and the new
denominator reached it, or when it read the Z, coverage or colour of a tainted sample; a write that reads no memory
clears it. That is provenance, whatever the mechanism (combiner, blender, alpha, coverage, framebuffer feedback):
a sample the fix can change is tainted. With PARALLEL_RDP_HIRES_DIAG_DIR the core dumps the taint of every scanout
and stamps the dump with the presented image's size and the VI options; `sidecars` maps the dump of the scanout
each capture shows (the last one written before the capture: the runner captures while paused) through the VI
geometry and the frontend's reduction onto the capture:

  mask(capture) = { pixel : some framebuffer sample the pixel shows is tainted }

The VI filters that read neighbouring samples (AA, divot, dither filter, bilinear scale) spread a change: a
presented pixel showing sample s can change when a sample s + d changes, for d in the filter state's footprint.
`sidecars` therefore dilates the taint by the footprint of the filters on in that scanout (VI_FOOTPRINT, measured on
lavapipe, not read from the code) before mapping it; with every filter off the footprint is the sample itself and the
taint does not grow. An interlaced scanout above 1x is unattributable (UNATTRIBUTABLE below): its capture gets an
empty sidecar that says so, so a mover there is explained by no class. It refuses a serrated 1x or degenerate
scanout, downscaling with previous-frame blending, a
1x scanout whose filters take the fetch-bug path (YScale below 1; not measured), and a scanout above 4x with any
VI filter on (8x alone measured narrower than the table). Where the VI draws nothing, the
previous scanout's drawn pixels persist and carry its taint, dilated by its own footprint. A capture older than
every dump of its scenario (a boot frame before the game's first RDP frame: the core dumps no scanout before it) has
no taint to map: it gets a refusal record (<capture>.taint-refused.json) instead of a sidecar, and the run goes on.

mask refuses, writing nothing, unless all of these hold:
  - BASE and PROV hold the same scenarios and capture checkpoints, every record clean;
  - every scenario has the same pack mode and scale in both runs, the mode is "on" and the scale is not 1x
    (pack-off and 1x lanes get no mask: nothing may move there);
  - PROV ran one core with exactly PARALLEL_RDP_HIRES_X=512 plus PARALLEL_RDP_HIRES_DIAG_DIR and no other runner
    env (records' env), BASE with none, and PROV's retroarch.log carries PROV_MARKER;
  - PROV reproduces every BASE capture byte for byte and ends in the BASE end state (the provenance core draws
    what the base core draws);
  - every PROV capture has its sidecar, made for that capture, or the refusal record sidecars wrote for it;
  - the two runs' driver/kernel identities agree (gates/hostenv.py; a field missing on a run only warns).
MASK_DIR (new) gets mask.json (provenance, and the refused captures), index.tsv (one row per capture, empty masks
included) and masks/*.png (8-bit, 255 = in the mask; written only when the mask is not empty). A refused capture's
row names REFUSED_MASK, never an empty mask: an empty mask says no change is predicted there, a refused capture
says nothing, so a mover there is L-NO-MASK.

classify lists every capture whose sha256 differs between BASE_RUN and CAND_RUN, one TSV row each, in the first
of these classes that applies:

  L-FORBIDDEN  the capture's lane is pack-off, or its scale is 1x: nothing may move there, mask or not.
  L-NO-MASK    the capture is not in the predicted set: MASK_DIR has no row for it, or the row is for another
               scale or mode, or was made against another base capture (its base_sha256 is not this BASE capture's),
               or sidecars refused the capture, or the mask is empty.
  L-OUTSIDE    at least one pixel that differs (any channel, any amount) lies outside the mask.
  L            every pixel that differs lies inside the mask.

Matching is exact: same scenario and after_frames, same scale and pack mode as recorded in the runs' results.jsonl,
and the BASE capture's sha256 equal to the mask row's; then pixel by pixel at capture resolution, with no colour
tolerance and no growth of the mask. stderr summarises classes by game and counts captures with a non-empty mask
that did not move (information only).

The limit of class L: it guarantees only that nothing moved where no LOD-differing sample reached. An unrelated
regression whose moved pixels all fall inside the taint is class L as well; class L cannot detect it. So the
re-mint hand-read must look at tainted movers themselves, not only count them: `sample` writes, per scenario, up
to N (default 6) crops of base | candidate | taint around tainted movers, with index.tsv.

Exit status: 2 if any capture is L-FORBIDDEN, L-OUTSIDE or L-NO-MASK; 1 for unclean input (or a refused mask or
sidecar); else 0. An empty report (no movers) exits 0: that is the result pack-off and 1x lane pairs must give.

Load proof: every subcommand (and a usage error) first prints one line on stderr naming each classifier module the
run loaded, its resolved path and the sha256 of the bytes that ran (LOAD_PROOF; rrect_classify and edge_classify
print theirs with the lod_classify they loaded):
  masks-tools: {"lod_classify": {"path": "/abs/lod_classify.py", "sha256": "<64 hex>"}}
state_gate.py's capture_class checks this line in the classify log against the declared tools.
"""
from __future__ import annotations

import collections
import hashlib
import json
import re
import struct
import sys
import zlib
from pathlib import Path
from typing import NamedTuple

import numpy as np
from PIL import Image

try:
    import hostenv
except ImportError:   # a copy deployed alone
    hostenv = None

PROV_ENV = 'PARALLEL_RDP_HIRES_X'
PROV_DIR_ENV = 'PARALLEL_RDP_HIRES_DIAG_DIR'
SCHEMA = 'lod-mask/2'
MOVER_CLASSES = ('L',)
BLOCKING = ('L-FORBIDDEN', 'L-NO-MASK', 'L-OUTSIDE')
CLASSES = MOVER_CLASSES + BLOCKING
INDEX_COLUMNS = ('scenario', 'after_frames', 'scale', 'mode', 'base_sha256', 'prov_sha256', 'mask', 'mask_sha256',
                 'mask_px', 'width', 'height', 'dump')
REPORT_COLUMNS = ('scenario', 'after_frames', 'class', 'changed_px', 'max_delta', 'scale', 'mode', 'mask_px',
                  'inside_px', 'outside_px', 'outside_bbox', 'mask_sha256', 'reason')
SHOWN = 5
LOAD_PROOF = 'masks-tools:'


def source_proof(path, source: bytes) -> tuple[str, str]:
    """(resolved path, sha256) of a classifier module, from the very bytes that ran."""
    return str(Path(path).resolve()), hashlib.sha256(source).hexdigest()


# This file as it ran: read again at import, just after Python compiled it from the same path.
SELF_PROOF = source_proof(__file__, Path(__file__).read_bytes())


def print_load_proof(modules: dict[str, tuple[str, str]]) -> None:
    """The load proof line (module docstring) for {tree name: (resolved path, sha256)}."""
    print(f'{LOAD_PROOF} ' + json.dumps({name: {'path': path, 'sha256': digest}
                                         for name, (path, digest) in sorted(modules.items())}), file=sys.stderr)


class Unclean(Exception):
    pass


class NoDump(Unclean):
    """A capture older than every provenance dump of its scenario: no scanout to map (write_sidecars refuses that
    capture alone)."""


class Capture(NamedTuple):
    path: Path
    sha256: str
    scale: str
    mode: str


class Record(NamedTuple):
    core: str
    env: dict
    log: Path
    end_state: str


def shown(items) -> str:
    items = list(items)
    return ', '.join(map(str, items[:SHOWN])) + (f' (+{len(items) - SHOWN} more)' if len(items) > SHOWN else '')


def read_run(root: Path) -> tuple[dict, dict]:
    """({(scenario, after_frames): Capture}, {scenario: Record}) of one lane run's results.jsonl."""
    path = root/'results.jsonl'
    if not path.is_file():
        raise Unclean(f'{path} is missing')
    caps, records = {}, {}
    for line in path.read_text().splitlines():
        r = json.loads(line)
        if r['scenario'] in records or r['exit_class'] != 'clean' or r['error']:
            raise Unclean(f'unusable or duplicate scenario {r["scenario"]} in {root}')
        records[r['scenario']] = Record(r.get('core_sha256'), r.get('env') or {}, root/r['bundle']/'logs/retroarch.log',
                                        r.get('end_state_sha256'))
        for p in r['checkpoints']:
            if p.get('capture_sha256'):
                caps[(r['scenario'], p['after_frames'])] = Capture(root/p['capture_path'], p['capture_sha256'],
                                                                   r['upscaling']['core'], r['mode'])
    return caps, records


def load_rgb(path: Path, sha: str) -> np.ndarray:
    """The capture as an H x W x 3 int16 array, checked against its recorded sha256."""
    if not path.is_file():
        raise Unclean(f'missing capture {path}')
    if hashlib.sha256(path.read_bytes()).hexdigest() != sha:
        raise Unclean(f'hash mismatch {path}')
    return np.asarray(Image.open(path).convert('RGB')).astype(np.int16)


def same_conditions(runs: dict, keys) -> None:
    """Every capture has one scale and one pack mode across the named runs."""
    for key in keys:
        seen = {(name, caps[key].scale, caps[key].mode) for name, caps in runs.items()}
        if len({(s, m) for _, s, m in seen}) != 1:
            raise Unclean(f'{key[0]}@{key[1]}: scale or mode differs between runs: {sorted(seen)}')


def identities_agree(pairs) -> bool:
    if hostenv is None:
        print('HOSTENV WARNING: hostenv.py is not beside lod_classify.py: driver/kernel identity not checked',
              file=sys.stderr)
        return True
    return all([hostenv.check(hostenv.load(a), hostenv.load(b), 'lod_classify', names=names,
                              out=lambda m: print(m, file=sys.stderr)) for a, b, names in pairs])


# ------------------------------------------------------------------ mask

def check_mask_inputs(base: Path, prov: Path) -> tuple[dict, dict, dict, dict]:
    """The two runs' captures and records, or Unclean naming the first rule they break (module docstring)."""
    (bc, br), (pc, pr) = read_run(base), read_run(prov)
    if not (bc.keys() == pc.keys() and br.keys() == pr.keys()):
        raise Unclean('base and provenance runs differ in scenarios or capture checkpoints')
    same_conditions({'base': bc, 'provenance': pc}, bc)
    off = sorted(f'{s}@{f} {c.mode} {c.scale}' for (s, f), c in bc.items() if c.mode != 'on' or c.scale == '1x')
    if off:
        raise Unclean(f'no mask for pack-off or 1x captures (nothing may move there): {shown(off)}')
    cores = {r.core for r in pr.values()}
    if len(cores) != 1 or None in cores:
        raise Unclean(f'the provenance run must run one core; records name {sorted(map(str, cores))}')
    for s in br:
        env = pr[s].env
        if env.get(PROV_ENV) is None or int(str(env[PROV_ENV]), 0) != PROV_BIT:
            raise Unclean(f'{s}: the provenance run needs exactly {PROV_ENV}={PROV_BIT}, it has {env.get(PROV_ENV)}')
        extra = sorted(set(env) - {PROV_ENV, PROV_DIR_ENV})
        if PROV_DIR_ENV not in env or extra:
            raise Unclean(f'{s}: the provenance run must carry {PROV_DIR_ENV} and no other runner env, it has '
                          f'{sorted(env)}')
        if br[s].env:
            raise Unclean(f'{s}: the base run carries runner env {br[s].env}')
        if not pr[s].log.is_file() or PROV_MARKER not in pr[s].log.read_text(errors='replace'):
            raise Unclean(f'{s}: the provenance run\'s retroarch.log lacks "{PROV_MARKER}"')
        if pr[s].end_state != br[s].end_state:
            raise Unclean(f'{s}: the provenance run ends in another state than the base run')
    differing = sorted(f'{s}@{f}' for (s, f) in bc if pc[(s, f)].sha256 != bc[(s, f)].sha256)
    if differing:
        raise Unclean(f'the provenance run does not reproduce {len(differing)} base captures, so its core is not '
                      f'the base core: {shown(differing)}')
    if not identities_agree([(base, prov, ('base', 'provenance'))]):
        raise Unclean('base and provenance ran under different driver/kernel identities')
    return bc, pc, br, pr


def read_sidecar(cap: Capture) -> tuple[np.ndarray, dict]:
    """A capture's taint sidecar (write_sidecars), checked against the capture and its own record."""
    png, meta = Path(str(cap.path) + SIDECAR_SUFFIX), Path(str(cap.path) + '.taint.json')
    if refusal_path(cap.path).is_file():
        reason = json.loads(refusal_path(cap.path).read_text()).get('reason')
        raise Unclean(f'{cap.path}: sidecars refused it ({reason}); this mask takes no refused capture')
    if not png.is_file() or not meta.is_file():
        raise Unclean(f'{cap.path} has no taint sidecar ({png.name}); run `lod_classify.py sidecars` on the '
                      'provenance run')
    m = json.loads(meta.read_text())
    if m.get('schema') != SIDECAR_SCHEMA or m.get('capture_sha256') != cap.sha256:
        raise Unclean(f'{meta} is not this capture\'s sidecar')
    if hashlib.sha256(png.read_bytes()).hexdigest() != m.get('sidecar_sha256'):
        raise Unclean(f'{png} does not match {meta.name}')
    return np.asarray(Image.open(png).convert('L')) > 0, m


def read_taint(cap: Capture) -> tuple[np.ndarray | None, dict]:
    """read_sidecar, or (None, the record) for a capture write_sidecars refused (refusal_path)."""
    ref = refusal_path(cap.path)
    if not ref.is_file():
        return read_sidecar(cap)
    m = json.loads(ref.read_text())
    if m.get('schema') != REFUSED_SCHEMA or m.get('capture_sha256') != cap.sha256:
        raise Unclean(f'{ref} is not this capture\'s refusal record')
    if Path(str(cap.path) + SIDECAR_SUFFIX).exists():
        raise Unclean(f'{cap.path} has both a taint sidecar and a refusal record')
    return None, m


def mask_rows(bc: dict, pc: dict, out: Path) -> tuple[list, int, list, dict]:
    """Makes MASK_DIR out with masks/*.png and returns (index.tsv rows, non-empty count, refused, sidecar records)
    for every capture. A capture write_sidecars refused gets a REFUSED_MASK row without pixels and an entry in
    refused: never an empty mask, which would say that no change is predicted there. mask_problem names the refusal,
    so a mover there gets its class's no-mask class and blocks. Shared by every class whose masks take refusals."""
    taints = {key: read_taint(pc[key]) for key in sorted(bc)}
    out.mkdir(parents=True, exist_ok=False)
    (out/'masks').mkdir()
    rows, nonempty, refused = [], 0, []
    for key in sorted(bc):
        b = bc[key]
        mask, meta = taints[key]
        shape = load_rgb(b.path, b.sha256).shape[:2]
        if mask is None:
            refused.append(dict(capture=f'{key[0]}@{key[1]}', reason=meta.get('reason')))
            rows.append((key[0], key[1], b.scale, b.mode, b.sha256, pc[key].sha256, REFUSED_MASK, '-', 0,
                         shape[1], shape[0], '-'))
            continue
        if mask.shape != shape:
            raise Unclean(f'{key[0]}@{key[1]}: sidecar {mask.shape} is not the capture\'s size')
        name, digest = '-', '-'
        if mask.any():
            nonempty += 1
            name = f'masks/{key[0]}@{key[1]}.png'
            Image.fromarray(mask.astype(np.uint8) * 255, 'L').save(out/name)
            digest = hashlib.sha256((out/name).read_bytes()).hexdigest()
        rows.append((key[0], key[1], b.scale, b.mode, b.sha256, pc[key].sha256, name, digest, int(mask.sum()),
                     mask.shape[1], mask.shape[0], Path(meta['dump']).name))
    with (out/'index.tsv').open('w') as f:
        f.write('\t'.join(INDEX_COLUMNS) + '\n')
        f.writelines('\t'.join(map(str, r)) + '\n' for r in rows)
    return rows, nonempty, refused, {key: meta for key, (_, meta) in taints.items()}


def make_masks(base: Path, prov: Path, out: Path) -> int:
    bc, pc, br, pr = check_mask_inputs(base, prov)
    rows, nonempty, refused, metas = mask_rows(bc, pc, out)
    (out/'mask.json').write_text(json.dumps(dict(
        schema=SCHEMA, base=str(base), provenance=str(prov), provenance_core_sha256=next(iter(pr.values())).core,
        switch=f'{PROV_ENV}={PROV_BIT}', captures=len(rows), nonempty=nonempty, refused=refused,
        unattributable=[f'{k[0]}@{k[1]}' for k in sorted(bc) if metas[k].get('unattributable')]), indent=1) + '\n')
    print(f'{len(rows)} captures, {nonempty} with a non-empty LOD-change taint'
          + (f', {len(refused)} refused ({shown(r["capture"] for r in refused)})' if refused else '')
          + f'; masks in {out}', file=sys.stderr)
    return 0


# ------------------------------------------------------------------ provenance sidecars
#
# The provenance core (PARALLEL_RDP_HIRES_X bit 0x200) keeps, per upscaled framebuffer sample, a taint bit:
# set where a replaced sample whose LOD the fix changes was written, or where a write read the Z, coverage or
# colour of a tainted sample. With PARALLEL_RDP_HIRES_DIAG_DIR it dumps the taint of every scanout's framebuffer
# range into <dir>/<pid>-<ns>/frame-NNNNNN.bin, and its retroarch.log line names that subdirectory. A sidecar is
# that taint at capture time mapped onto the capture: <capture>.taint.png (255 = tainted) and <capture>.taint.json.

PROV_BIT = 512
PROV_MARKER = 'paraLLEl-RDP hires diag: LOD-change provenance'
PROV_DIR_RE = re.compile(re.escape(PROV_MARKER) + r' \([^)]*\), dump (.+) \((taint|full)\)\s*$')
DUMP_MAGIC = 0x564f5250
SIDECAR_SCHEMA = 'lod-taint/1'
SIDECAR_SUFFIX = '.taint.png'
# A capture older than every dump of its scenario gets this record instead of a sidecar (write_sidecars), and its
# index.tsv row names REFUSED_MASK instead of a mask file (mask_rows).
REFUSED_SCHEMA = 'lod-taint-refused/1'
REFUSED_SUFFIX = '.taint-refused.json'
REFUSED_MASK = 'refused'
REFUSED_PROBLEM = 'sidecars refused the capture (no provenance dump before it): nothing is predicted for it'
# rdp_common.hpp
VI_H_OFFSET = {False: 108, True: 128}
VI_V_OFFSET = {False: 34, True: 44}
VI_V_RES = {False: 480, True: 576}
VI_SCANOUT_WIDTH = 640
VI_MAX_OUTPUT_SCANLINES = 576 >> 1
OPTION_NAMES = ('aa', 'scale', 'serrate', 'dither_filter', 'divot_filter', 'gamma_dither', 'blend_previous_frame',
                'upscale_deinterlacing', 'persist_frame_on_invalid_input', 'downscale_steps', 'crop_overscan_pixels',
                'crop_rect', 'crop_left', 'crop_right', 'crop_top', 'crop_bottom')


class Dump(NamedTuple):
    path: Path
    frame: int
    factor: int
    slice_entries: int
    hw0: int
    nhw: int
    vi: tuple           # VideoInterface::get_diag_scanout_info
    options: dict       # ScanoutOptions of the scanout
    size: tuple         # presented image (width, height)
    taint: list         # per slice: (first word index, uint32 words)
    color: list | None  # per slice: (first byte, bytes), full dumps only
    image: np.ndarray | None  # presented image H x W x 4, full dumps only


def load_dump(path: Path) -> Dump:
    """A version 2 provenance dump (Renderer::hires_provenance_frame_end)."""
    data = path.read_bytes()
    h = np.frombuffer(data, '<u4', 64)
    if int(h[0]) != DUMP_MAGIC or int(h[1]) != 2:
        raise Unclean(f'{path} is not a version 2 provenance dump')
    k, nhw, attr, packed = int(h[5]), int(h[10]), bool(h[13]), bool(h[35])
    pos, taint, color = 256, [], []
    for _ in range(k * k):
        pos += 4 * nhw if attr else 0
        csrc, csize = struct.unpack_from('<II', data, pos)
        color.append((csrc, np.frombuffer(data, 'u1', csize, pos + 8)))
        pos += 8 + csize
        if packed:
            tsrc, tcount, tsize = struct.unpack_from('<III', data, pos)
            words = zlib.decompress(data[pos + 12:pos + 12 + tsize])
            pos += 12 + tsize
        else:
            tsrc, tcount = struct.unpack_from('<II', data, pos)
            words = data[pos + 8:pos + 8 + 4 * tcount]
            pos += 8 + 4 * tcount
        if len(words) != 4 * tcount:
            raise Unclean(f'{path}: a slice\'s taint words are truncated')
        taint.append((tsrc, np.frombuffer(words, '<u4')))
    width, height = int(h[14]), int(h[15])
    image = None
    if h[34]:
        image = np.frombuffer(data, 'u1', width * height * 4, pos).reshape(height, width, 4)
        pos += width * height * 4
    if pos != len(data):
        raise Unclean(f'{path}: {len(data) - pos} unexpected trailing bytes')
    return Dump(path, int(h[2]), k, int(h[6]) // 2, int(h[9]), nhw, tuple(int(x) for x in h[16:32]),
                dict(zip(OPTION_NAMES, (int(x) for x in h[48:64]))), (width, height), taint,
                color if h[11] else None, image)


def vi_path(d: Dump) -> dict:
    """The scanout's geometry and effective filters, as VideoInterface::scanout derives them (video_interface.cpp:
    decode_vi_registers, analyze_line, scanout). Assumes the registers are constant over the frame."""
    vi, o, k = d.vi, d.options, d.factor
    status, pal = vi[2], bool(vi[10])
    xscale, yscale, hstart, vstart = vi[11], vi[12], vi[13], vi[14]
    x_start, x_add = (xscale >> 16) & 0xfff, xscale & 0xfff
    y_start, y_add = (yscale >> 16) & 0xfff, yscale & 0xfff
    v_end_max = (VI_V_OFFSET[pal] + VI_V_RES[pal]) | 1
    v_start = min((vstart >> 16) & 0x3ff, v_end_max)
    v_end = min(vstart & 0x3ff, v_end_max)
    v_res = (v_end - v_start) >> 1
    v_start = int((v_start - VI_V_OFFSET[pal]) / 2)   # C division truncates toward zero
    if v_start < 0:
        y_start -= y_add * v_start
        v_res += v_start
        v_start = 0
    v_res = min(v_res, VI_MAX_OUTPUT_SCANLINES - v_start)
    h_start = ((hstart >> 16) & 0x3ff) - VI_H_OFFSET[pal]
    h_end = (hstart & 0x3ff) - VI_H_OFFSET[pal]
    left = right = False
    if h_start < 0:
        x_start -= x_add * h_start
        h_start, left = 0, True
    if h_end > VI_SCANOUT_WIDTH:
        h_end, right = VI_SCANOUT_WIDTH, True
    aa_mode = status & (3 << 8)
    serrate = bool(status & (1 << 6)) and bool(o['serrate']) and not o['upscale_deinterlacing']
    aa = aa_mode < (2 << 8) and bool(o['aa'])
    filters = dict(aa=aa, bilinear=aa_mode < (3 << 8) and bool(o['scale']),
                   dither_filter=bool(status & (1 << 16)) and bool(o['dither_filter']),
                   divot=bool(status & (1 << 4)) and bool(o['divot_filter']))   # its pass runs without AA too
    scale_h = (VI_V_RES[pal] >> int(not serrate)) * k
    if o['crop_rect']:
        crop = [o['crop_left'], o['crop_top'], o['crop_right'], o['crop_bottom']]
        if serrate:
            crop[1] *= 2; crop[3] *= 2
    else:
        cy = o['crop_overscan_pixels'] * (2 if serrate else 1)
        cx = int(np.floor(cy * (VI_SCANOUT_WIDTH * k / scale_h) + 0.5))
        crop = [cx, cy, cx, cy]
    return dict(k=k, h_start=h_start * k, h_start_clamp=(h_start + (0 if left else 8)) * k,
                h_end_clamp=(h_end - (0 if right else 7)) * k, h_end=h_end * k, x_start=x_start * k, x_add=x_add,
                v_start=v_start * k, v_res=v_res * k, y_start=y_start * k, y_add=y_add,
                degenerate=h_end - h_start <= 0 or v_res <= 0, serrate=serrate, filters=filters,
                gamma_dither=bool(status & (1 << 2)) and bool(o['gamma_dither']),
                scale_size=(VI_SCANOUT_WIDTH * k, scale_h), crop=[c * k for c in crop],
                downscale=min(o['downscale_steps'], int(np.log2(k)) if k > 1 else 0),
                blend_previous=bool(o['blend_previous_frame']), fb32=(status & 3) == 3,
                width=vi[0], origin=vi[15] & 0xffffff)


def presented_source(d: Dump, g: dict):
    """Per pixel of the scale image after the crop (before downscaling): (drawn, fb_y, fb_x) in upscaled
    framebuffer pixels relative to the VI origin (vi_scale.frag; the extract and fetch offsets cancel)."""
    w, h = g['scale_size']
    left, top, right, bottom = g['crop']
    ys = np.arange(top, h - bottom)[:, None]
    xs = np.arange(left, w - right)[None, :]
    drawn = ((xs >= g['h_start_clamp']) & (xs < g['h_end_clamp']) & (xs >= g['h_start']) & (xs < g['h_end'])
             & (ys >= g['v_start']) & (ys < g['v_start'] + g['v_res']))
    fx = ((xs - g['h_start']) * g['x_add'] + g['x_start']) >> 10
    fy = ((ys - g['v_start']) * g['y_add'] + g['y_start']) >> 10
    return np.broadcast_to(drawn, (len(ys), xs.shape[1])), np.broadcast_to(fy, drawn.shape), \
        np.broadcast_to(fx, drawn.shape)


# The VI filters' footprint, measured on lavapipe by emu_unit_vi_footprint_lavapipe_test (lodmask-prov) and
# vifp_analyse.py: per filter state (aa, divot, dither filter, bilinear, as vi_path derives them), the box
# (x0, x1, y0, y1) of offsets d, in upscaled framebuffer samples, such that a presented pixel showing sample s
# changed when sample s + d did. Each box is the union over both framebuffer formats (they agree), factors 1, 2, 4
# and 8 and three VI scales; gamma and gamma dither spread nothing. See the lodmask README for the measurement.
# Only the factors in VI_FOOTPRINT_FACTORS may use it with a filter on: 8x alone measured one column narrower than
# the union in 8 states, and a box wider than measured widens what class L lets through. An 8x lane would need its
# own measured box.
VI_FOOTPRINT = {
    # (aa, divot, dither, bilinear): (x0, x1, y0, y1)
    (False, False, False, False): (0, 0, 0, 0),
    (False, True, False, False): (0, 0, 0, 0),
    (False, False, True, False): (-1, 1, -1, 1),
    (False, True, True, False): (-1, 1, -1, 1),
    (False, False, False, True): (0, 1, 0, 1),
    (False, True, False, True): (0, 1, 0, 1),
    (False, False, True, True): (-1, 2, -1, 2),
    (False, True, True, True): (-1, 2, -1, 2),
    (True, False, False, False): (-2, 2, -1, 1),
    (True, True, False, False): (-3, 3, -1, 1),
    (True, False, True, False): (-2, 2, -1, 1),
    (True, True, True, False): (-3, 3, -1, 1),
    (True, False, False, True): (-2, 3, -1, 2),
    (True, True, False, True): (-3, 4, -1, 2),
    (True, False, True, True): (-2, 3, -1, 2),
    (True, True, True, True): (-3, 4, -1, 2),
}
VI_FOOTPRINT_FACTORS = (1, 2, 4)


def footprint(d: Dump, g: dict) -> tuple:
    """The footprint box of the scanout's filter state (VI_FOOTPRINT)."""
    f = g['filters']
    if any(f.values()) and d.factor not in VI_FOOTPRINT_FACTORS:
        raise Unclean(f'{d.path}: {d.factor}x scanout with a VI filter on; the footprint is accepted at '
                      f'{", ".join(f"{k}x" for k in VI_FOOTPRINT_FACTORS)} only (8x was measured narrower than the '
                      'table)')
    box = VI_FOOTPRINT[(f['aa'], f['divot'], f['dither_filter'], f['bilinear'])]
    if box != (0, 0, 0, 0) and d.factor == 1 and g['y_add'] < 1024:
        raise Unclean(f'{d.path}: 1x scanout with YScale below 1 takes the VI fetch-bug path, whose footprint was not '
                      'measured')
    return box


def sample_taint(d: Dump, g: dict):
    """A lookup (fy, fx) -> (taint, in range) over upscaled framebuffer samples relative to the VI origin, addressed
    as extract_vram.comp addresses them (linear in RDRAM, so x below 0 is the previous row's end)."""
    k = d.factor
    s = int(np.log2(k)) if k > 1 else 0
    bits = np.zeros((k * k, d.nhw), bool)
    for i, (tsrc, words) in enumerate(d.taint):
        first = d.hw0 + i * d.slice_entries - 32 * tsrc
        bits[i] = np.unpackbits(words.view(np.uint8), bitorder='little')[first:first + d.nhw].astype(bool)

    def look(fy: np.ndarray, fx: np.ndarray):
        if g['fb32']:
            word = g['origin'] // 4 + (fy >> s) * g['width'] + (fx >> s)
            entries = (2 * word, 2 * word + 1)
        else:
            entries = (g['origin'] // 2 + (fy >> s) * g['width'] + (fx >> s),)
        sl = (fy & (k - 1)) * k + (fx & (k - 1))
        inside = np.ones(fy.shape, bool)
        for e in entries:
            inside &= (e >= d.hw0) & (e < d.hw0 + d.nhw)
        taint = np.zeros(fy.shape, bool)
        for e in entries:
            taint |= bits[sl, np.where(inside, e - d.hw0, 0)] & inside
        return taint, inside
    return look


def dilated_taint(d: Dump, g: dict, fy: np.ndarray, fx: np.ndarray, box: tuple):
    """(taint, in range) per presented pixel: whether a tainted sample lies within the footprint box of the one it
    shows. A neighbour outside the dumped range is not one the VI fetched (the range is its fetch range)."""
    look = sample_taint(d, g)
    taint, inside = look(fy, fx)
    x0, x1, y0, y1 = box
    for dy in range(y0, y1 + 1):
        for dx in range(x0, x1 + 1):
            if dx or dy:
                taint = taint | look(fy + dy, fx + dx)[0]
    return taint, inside


def fb_lookup(d: Dump, g: dict, fy: np.ndarray, fx: np.ndarray):
    """(taint, rgb or None, in range) of upscaled framebuffer pixels (fy, fx) relative to the origin."""
    k = d.factor
    s = int(np.log2(k)) if k > 1 else 0
    word = g['origin'] // (4 if g['fb32'] else 2) + (fy >> s) * g['width'] + (fx >> s)
    taint, inside = sample_taint(d, g)(fy, fx)
    rgb = None
    if d.color is not None:
        rgb = np.zeros(fy.shape + (3,), np.int16)
        for i, (csrc, data) in enumerate(d.color):
            sel = inside & ((fy & (k - 1)) * k + (fx & (k - 1)) == i)
            if g['fb32']:
                b = (word[sel] + i * d.slice_entries // 2) * 4 - csrc
                for c in range(3):   # a little-endian word 0xRRGGBBAA
                    rgb[..., c][sel] = data[b + 3 - c]
            else:
                e = word[sel] + i * d.slice_entries
                b = (e ^ 1) * 2 - csrc   # VRAM16 stores halfword i at i ^ 1
                v = data[b].astype(np.uint16) | (data[b + 1].astype(np.uint16) << 8)
                for c, shift in enumerate((11, 6, 1)):
                    rgb[..., c][sel] = ((v >> shift) & 31) << 3
    return taint, rgb, inside


def block_any(mask: np.ndarray, ry: int, rx: int) -> np.ndarray:
    h, w = mask.shape
    return mask[:h // ry * ry, :w // rx * rx].reshape(h // ry, ry, w // rx, rx).any((1, 3))


# Since weavefix (ADR-0036) the VI scans an interlaced mode above 1x progressively, drawing field 1 from field 0's
# registers. vi_path does not model that scan, and stamp slot 7 (upscale_deinterlacing; bob deinterlacing is removed)
# is always 0, so vi_path would take such a scanout for a serrated one. It is not modelled: such a capture is
# unattributable by design (ADR-0037 section 7). Its sidecar is empty and says why, so a mover on it gets no class
# and goes to the zero-class bisect, never to a PASS. A 1x interlaced scanout is refused as before (presented_taint).
UNATTRIBUTABLE = 'interlaced scanout above 1x: unattributable by design after weavefix (ADR-0037 section 7)'


def unattributable(d: Dump) -> str:
    """Why the dump's scanout cannot be attributed to any class, or ''."""
    interlaced = bool(d.vi[2] & (1 << 6)) and bool(d.options['serrate'])
    if interlaced and d.factor >= 2:
        return f'{d.factor}x {UNATTRIBUTABLE}'
    return ''


def presented_taint(d: Dump, previous: Dump | None) -> tuple[np.ndarray, dict]:
    """The dump's taint on its presented image, dilated by the footprint of the scanout's VI filters (Unclean for a
    VI path without a measured rule)."""
    g = vi_path(d)
    if g['serrate']:
        raise Unclean(f'{d.path}: serrated (interlaced) scanout: not handled')
    if g['degenerate']:
        raise Unclean(f'{d.path}: degenerate VI frame (the presented image is a persisted earlier one)')
    if g['downscale'] and g['blend_previous']:
        raise Unclean(f'{d.path}: downscaling with previous-frame blending reads the previous image at other '
                      'coordinates (video_interface.cpp): not handled')
    g['footprint'] = footprint(d, g)
    drawn, fy, fx = presented_source(d, g)
    taint, inside = dilated_taint(d, g, fy, fx, g['footprint'])
    if (drawn & ~inside).any():
        raise Unclean(f'{d.path}: the VI reads outside the dumped framebuffer range')
    taint &= drawn
    if g['blend_previous'] and previous is not None:
        # vi_blend_fields.frag: where this pass draws nothing, the previous frame's freshly drawn pixels persist.
        pg = vi_path(previous)
        if not pg['degenerate'] and pg['scale_size'] == g['scale_size'] and pg['crop'] == g['crop']:
            pdrawn, pfy, pfx = presented_source(previous, pg)
            ptaint, pinside = dilated_taint(previous, pg, pfy, pfx, footprint(previous, pg))
            taint |= ~drawn & pdrawn & pinside & ptaint
    for _ in range(g['downscale']):
        taint = block_any(taint, 2, 2)   # each step is a 2:1 linear blit
    if taint.shape != (d.size[1], d.size[0]):
        raise Unclean(f'{d.path}: modelled presented image {taint.shape[::-1]} is not the stamped {d.size}')
    return taint, g


def dump_dirs(log: Path) -> list[Path]:
    """The provenance dump directories a scenario's retroarch.log names (one per renderer instance)."""
    dirs = []
    for line in log.read_text(errors='replace').splitlines():
        m = PROV_DIR_RE.search(line)
        if m:
            dirs.append(Path(m.group(1)))
    return dirs


def dump_at(dumps: list[Path], capture: Path) -> tuple[Path, Path | None]:
    """The dump of the scanout a capture shows, and the one before it. The runner captures while emulation is
    paused at the checkpoint, so that is the last dump written before the capture file."""
    t = capture.stat().st_mtime_ns
    before = [p for p in dumps if p.stat().st_mtime_ns <= t]
    if not before:
        raise NoDump(f'{capture}: no provenance dump was written before it')
    return before[-1], (before[-2] if len(before) > 1 else None)


def refusal_path(capture: Path) -> Path:
    return Path(str(capture) + REFUSED_SUFFIX)


def sidecar_current(capture: Path, sha: str, dirs: list[Path]) -> bool:
    """Whether the capture's sidecar, or its refusal record, is its own and was made from a dump in one of dirs (the
    directories the scenario's retroarch.log names now: a scenario the runner ran again names new ones). A refusal
    names no dump; it must have been made with these very dirs."""
    ref = refusal_path(capture)
    if ref.is_file():
        m = json.loads(ref.read_text())
        return (m.get('schema') == REFUSED_SCHEMA and m.get('capture_sha256') == sha
                and m.get('dirs') == [str(d) for d in dirs])
    png, meta = Path(str(capture) + SIDECAR_SUFFIX), Path(str(capture) + '.taint.json')
    if not png.is_file() or not meta.is_file():
        return False
    m = json.loads(meta.read_text())
    return (m.get('schema') == SIDECAR_SCHEMA and m.get('capture_sha256') == sha
            and Path(m.get('dump', '')).parent in dirs
            and m.get('sidecar_sha256') == hashlib.sha256(png.read_bytes()).hexdigest())


def capture_sidecar(capture: Path, sha: str, cur: Path, prev: Path | None) -> int:
    """Writes the capture's sidecar from the dump of the scanout it shows (cur) and the one before it (prev); returns
    its tainted pixel count."""
    d = load_dump(cur)
    cap_h, cap_w = np.asarray(Image.open(capture)).shape[:2]
    if why := unattributable(d):
        png = Path(str(capture) + SIDECAR_SUFFIX)
        Image.fromarray(np.zeros((cap_h, cap_w), np.uint8), 'L').save(png)
        meta = dict(schema=SIDECAR_SCHEMA, capture_sha256=sha, dump=str(cur),
                    previous=str(prev) if prev else None, frame=d.frame, presented=list(d.size),
                    reduction=None, taint_px=0, unattributable=why,
                    sidecar_sha256=hashlib.sha256(png.read_bytes()).hexdigest(), vi=None)
        Path(str(capture) + '.taint.json').write_text(json.dumps(meta, indent=1) + '\n')
        return 0
    taint, g = presented_taint(d, load_dump(prev) if prev else None)
    ph, pw = taint.shape
    if ph % cap_h or pw % cap_w:
        raise Unclean(f'{capture}: capture {cap_w}x{cap_h} is not an integer reduction of the presented '
                      f'{pw}x{ph} image')
    # The frontend reduces the presented image by (pw / cap_w, ph / cap_h): a capture pixel may show any
    # presented pixel of its block.
    side = block_any(taint, ph // cap_h, pw // cap_w)
    png = Path(str(capture) + SIDECAR_SUFFIX)
    Image.fromarray(side.astype(np.uint8) * 255, 'L').save(png)
    meta = dict(schema=SIDECAR_SCHEMA, capture_sha256=sha, dump=str(cur),
                previous=str(prev) if prev else None, frame=d.frame, presented=list(d.size),
                reduction=[pw // cap_w, ph // cap_h], taint_px=int(side.sum()),
                sidecar_sha256=hashlib.sha256(png.read_bytes()).hexdigest(),
                vi={x: g[x] for x in ('k', 'h_start', 'h_end', 'v_start', 'v_res', 'x_start', 'x_add',
                                      'y_start', 'y_add', 'crop', 'downscale', 'blend_previous',
                                      'gamma_dither', 'filters', 'footprint')})
    Path(str(capture) + '.taint.json').write_text(json.dumps(meta, indent=1) + '\n')
    return meta['taint_px']


def write_sidecars(run: Path, resume: bool = False) -> int:
    """A sidecar beside every capture of a provenance run; returns the number of captures with one. With resume,
    a scenario whose sidecars are all current (sidecar_current) keeps them and needs no dumps: a resumed lane
    removed the dumps of the scenarios it had finished.

    A capture older than every dump of its scenario gets a refusal record (refusal_path) instead, and the run goes
    on: the core dumps a scanout only once a primitive pass bound the provenance buffers and the VI scanned a
    non-empty range, so a boot capture before the game's first RDP frame has none to map. Every other Unclean still
    stops the run."""
    path = run/'results.jsonl'
    if not path.is_file():
        raise Unclean(f'{path} is missing')
    done, refused = [], []
    for line in path.read_text().splitlines():
        r = json.loads(line)
        points = [cp for cp in r['checkpoints'] if cp.get('capture_path')]
        log = run/r['bundle']/'logs/retroarch.log'
        dirs = dump_dirs(log) if log.is_file() else []
        if not dirs:
            raise Unclean(f'{r["scenario"]}: {log} names no provenance dump directory')
        if resume and all(sidecar_current(run/cp['capture_path'], cp['capture_sha256'], dirs) for cp in points):
            for cp in points:
                key = f'{r["scenario"]}@{cp["after_frames"]}'
                (refused if refusal_path(run/cp['capture_path']).is_file() else done).append(key)
            continue
        dumps = sorted((p for d in dirs for p in d.glob('frame-*.bin')), key=lambda p: p.stat().st_mtime_ns)
        for cp in points:
            capture, key = run/cp['capture_path'], f'{r["scenario"]}@{cp["after_frames"]}'
            try:
                cur, prev = dump_at(dumps, capture)
            except NoDump as e:
                for stale in (Path(str(capture) + SIDECAR_SUFFIX), Path(str(capture) + '.taint.json')):
                    stale.unlink(missing_ok=True)
                refusal_path(capture).write_text(json.dumps(dict(
                    schema=REFUSED_SCHEMA, capture_sha256=cp['capture_sha256'], dump=None,
                    dirs=[str(d) for d in dirs], reason=str(e)), indent=1) + '\n')
                refused.append(key)
                continue
            refusal_path(capture).unlink(missing_ok=True)
            capture_sidecar(capture, cp['capture_sha256'], cur, prev)
            done.append(key)
    print(f'{len(done)} sidecars in {run}'
          + (f'; {len(refused)} refused (no provenance dump before the capture): {" ".join(refused)}'
             if refused else ''), file=sys.stderr)
    return len(done)


# ------------------------------------------------------------------ classify

class MaskRow(NamedTuple):
    scale: str
    mode: str
    base_sha256: str
    mask: str
    mask_sha256: str
    mask_px: int
    shape: tuple

    def pixels(self, root: Path) -> np.ndarray:
        if self.mask in ('-', REFUSED_MASK):
            return np.zeros(self.shape, bool)
        path = root/self.mask
        if not path.is_file() or hashlib.sha256(path.read_bytes()).hexdigest() != self.mask_sha256:
            raise Unclean(f'mask {path} is missing or does not match index.tsv')
        return np.asarray(Image.open(path).convert('L')) > 0


def load_masks(root: Path) -> dict:
    """{(scenario, after_frames): MaskRow} from a MASK_DIR that `mask` wrote."""
    meta = root/'mask.json'
    if not meta.is_file() or json.loads(meta.read_text()).get('schema') != SCHEMA:
        raise Unclean(f'{root} is not a mask directory ({SCHEMA} mask.json)')
    lines = (root/'index.tsv').read_text().splitlines()
    if tuple(lines[0].split('\t')) != INDEX_COLUMNS:
        raise Unclean(f'{root}/index.tsv: unexpected columns')
    out = {}
    for line in lines[1:]:
        f = dict(zip(INDEX_COLUMNS, line.split('\t')))
        out[(f['scenario'], int(f['after_frames']))] = MaskRow(
            f['scale'], f['mode'], f['base_sha256'], f['mask'], f['mask_sha256'], int(f['mask_px']),
            (int(f['height']), int(f['width'])))
    return out


def mask_problem(row: MaskRow | None, base: Capture) -> str:
    """Why the capture is not in the predicted set, or '' when the row is this capture's non-empty mask."""
    if row is None:
        return 'no mask row for this capture'
    if (row.scale, row.mode) != (base.scale, base.mode):
        return f'the mask is for {row.mode} {row.scale}, the capture is {base.mode} {base.scale}'
    if row.base_sha256 != base.sha256:
        return 'the mask was made against another base capture'
    if row.mask == REFUSED_MASK:
        return REFUSED_PROBLEM
    if not row.mask_px:
        return 'the mask is empty: no LOD change is predicted here'
    return ''


def classify_capture(old: np.ndarray, new: np.ndarray, base: Capture, row: MaskRow | None, root: Path) -> dict:
    """One mover's class and metrics (module docstring)."""
    delta = np.abs(new - old).max(-1)
    moved = delta > 0
    out = dict(changed_px=int(moved.sum()), max_delta=int(delta.max()), scale=base.scale, mode=base.mode,
               mask_px=row.mask_px if row else 0, inside_px=0, outside_px=0, outside_bbox='-',
               mask_sha256=row.mask_sha256 if row else '-')
    if base.mode != 'on':
        return dict(out, **{'class': 'L-FORBIDDEN', 'reason': 'pack-off lane: no capture may move'})
    if base.scale == '1x':
        return dict(out, **{'class': 'L-FORBIDDEN', 'reason': '1x lane: the LOD is exact at 1x, no capture may move'})
    inside = row.pixels(root) if row else np.zeros(moved.shape, bool)
    if inside.shape != moved.shape:
        raise Unclean(f'mask {row.mask} is {inside.shape}, the capture {moved.shape}')
    problem = mask_problem(row, base)
    if problem:
        return dict(out, **{'class': 'L-NO-MASK', 'reason': problem})
    outside = moved & ~inside
    out.update(inside_px=int((moved & inside).sum()), outside_px=int(outside.sum()))
    if out['outside_px']:
        ys, xs = np.nonzero(outside)
        out['outside_bbox'] = f'{xs.min()},{ys.min()},{xs.max() + 1},{ys.max() + 1}'
        return dict(out, **{'class': 'L-OUTSIDE', 'reason': f'{out["outside_px"]} moved pixels outside the mask'})
    return dict(out, **{'class': 'L', 'reason': 'every moved pixel is inside the LOD-change mask'})


def classify_runs(base: Path, cand: Path, mask_dir: Path) -> int:
    (bc, _), (cc, _) = read_run(base), read_run(cand)
    if bc.keys() != cc.keys():
        raise Unclean('scenario or capture sets differ')
    same_conditions({'base': bc, 'candidate': cc}, bc)
    if not identities_agree([(base, cand, ('base', 'candidate'))]):
        raise Unclean('base and candidate ran under different driver/kernel identities')
    movers = [k for k in sorted(bc) if bc[k].sha256 != cc[k].sha256]
    # Pack-off and 1x pairs need no mask (give any MASK_DIR, e.g. -): a mover there is L-FORBIDDEN whatever a mask says.
    needs_masks = any(bc[k].mode == 'on' and bc[k].scale != '1x' for k in bc)
    masks = load_masks(mask_dir) if needs_masks or (mask_dir/'mask.json').is_file() else {}
    print('\t'.join(REPORT_COLUMNS))
    counts = collections.Counter()
    for key in movers:
        b, c = bc[key], cc[key]
        old, new = load_rgb(b.path, b.sha256), load_rgb(c.path, c.sha256)
        if old.shape != new.shape:
            raise Unclean(f'size mismatch {b.path} {old.shape} vs {c.path} {new.shape}')
        r = classify_capture(old, new, b, masks.get(key), mask_dir)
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
        print(f'{len(still)} captures with a non-empty mask did not move (allowed): {shown(f"{s}@{f}" for s, f in still)}',
              file=sys.stderr)
    if any(by_class[c] for c in BLOCKING):
        print('L-FORBIDDEN, L-NO-MASK or L-OUTSIDE: a mover the LOD-change model does not explain; this stops a '
              're-mint', file=sys.stderr)
        return 2
    return 0


# ------------------------------------------------------------------ hand-read sample

SAMPLE_TILE = 64
SAMPLE_PER_SCENARIO = 6
SAMPLE_ZOOM = 4   # crops are written enlarged, nearest neighbour
SAMPLE_COLUMNS = ('scenario', 'after_frames', 'crop', 'x0', 'y0', 'x1', 'y1', 'moved_px', 'tainted_px', 'max_delta')


def sample_tiles(moved: np.ndarray, taint: np.ndarray) -> list[tuple[int, int, int]]:
    """(moved_px, y0, x0) of every SAMPLE_TILE tile holding tainted movers, most movers first."""
    tiles = []
    for y0 in range(0, moved.shape[0], SAMPLE_TILE):
        for x0 in range(0, moved.shape[1], SAMPLE_TILE):
            n = int((moved & taint)[y0:y0 + SAMPLE_TILE, x0:x0 + SAMPLE_TILE].sum())
            if n:
                tiles.append((n, y0, x0))
    return sorted(tiles, key=lambda t: (-t[0], t[1], t[2]))


def triptych(old: np.ndarray, new: np.ndarray, moved: np.ndarray, taint: np.ndarray) -> np.ndarray:
    """base | candidate | taint (base in grey, tainted pixels blue, moved pixels red), 2-pixel white gaps,
    enlarged SAMPLE_ZOOM times."""
    grey = old.mean(-1, keepdims=True).repeat(3, -1) * 0.5
    view = np.where(taint[..., None], [40, 90, 255], grey)
    view = np.where(moved[..., None], [255, 40, 40], view)
    gap = np.full((old.shape[0], 2, 3), 255)
    out = np.concatenate([old, gap, new, gap, view], 1).clip(0, 255).astype(np.uint8)
    return out.repeat(SAMPLE_ZOOM, 0).repeat(SAMPLE_ZOOM, 1)


def sample_movers(base: Path, cand: Path, mask_dir: Path, out: Path, per_scenario: int = SAMPLE_PER_SCENARIO) -> int:
    """The re-mint hand-read set: per scenario, crops of base, candidate and taint around tainted movers.

    Class L proves only that nothing moved where no LOD-differing sample reached; an unrelated regression whose
    pixels all fall inside the taint is class L too. So the hand-read looks at tainted movers themselves. Per
    scenario it takes up to per_scenario tiles: round robin over the scenario's moved captures in frame order, each
    turn the capture's tile with the most tainted movers not yet taken. Deterministic for given runs."""
    (bc, _), (cc, _) = read_run(base), read_run(cand)
    if bc.keys() != cc.keys():
        raise Unclean('scenario or capture sets differ')
    masks = load_masks(mask_dir)
    out.mkdir(parents=True, exist_ok=False)
    rows = []
    for scenario in sorted({s for s, _ in bc}):
        queues = []
        for key in sorted(k for k in bc if k[0] == scenario and bc[k].sha256 != cc[k].sha256):
            row = masks.get(key)
            if row is None or mask_problem(row, bc[key]):
                continue
            old, new = load_rgb(bc[key].path, bc[key].sha256), load_rgb(cc[key].path, cc[key].sha256)
            delta = np.abs(new - old).max(-1)
            taint = row.pixels(mask_dir)
            queues.append((key, old, new, delta, taint, sample_tiles(delta > 0, taint)))
        taken = 0
        while taken < per_scenario and any(q[-1] for q in queues):
            for key, old, new, delta, taint, tiles in queues:
                if not tiles or taken >= per_scenario:
                    continue
                n, y0, x0 = tiles.pop(0)
                y1, x1 = min(y0 + SAMPLE_TILE, old.shape[0]), min(x0 + SAMPLE_TILE, old.shape[1])
                moved = delta[y0:y1, x0:x1] > 0
                name = f'{key[0]}@{key[1]}-{x0}-{y0}.png'
                Image.fromarray(triptych(old[y0:y1, x0:x1], new[y0:y1, x0:x1], moved, taint[y0:y1, x0:x1]),
                                'RGB').save(out/name)
                rows.append((key[0], key[1], name, x0, y0, x1, y1, n, int(taint[y0:y1, x0:x1].sum()),
                             int(delta[y0:y1, x0:x1].max())))
                taken += 1
    with (out/'index.tsv').open('w') as f:
        f.write('\t'.join(SAMPLE_COLUMNS) + '\n')
        f.writelines('\t'.join(map(str, r)) + '\n' for r in rows)
    print(f'{len(rows)} hand-read crops of tainted movers in {out}', file=sys.stderr)
    return 0


def main(argv: list[str]) -> int:
    print_load_proof({'lod_classify': SELF_PROOF})
    try:
        if argv[:1] == ['sidecars'] and len(argv) in (2, 3) and argv[1:-1] in ([], ['--resume']):
            write_sidecars(Path(argv[-1]), resume=len(argv) == 3)
            return 0
        if argv[:1] == ['mask'] and len(argv) == 4:
            return make_masks(*map(Path, argv[1:]))
        if argv[:1] == ['classify'] and len(argv) == 4:
            return classify_runs(*map(Path, argv[1:]))
        if argv[:1] == ['sample'] and len(argv) in (5, 6):
            return sample_movers(*map(Path, argv[1:5]), *(int(x) for x in argv[5:]))
    except Unclean as e:
        print(f'unclean input: {e}', file=sys.stderr)
        return 1
    print(__doc__.split('\n\n')[0], file=sys.stderr)
    return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
