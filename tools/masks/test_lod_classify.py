"""lod_classify.py must
- map a provenance dump's taint onto the capture that shows it: through the VI geometry, the previous frame where
  the VI draws nothing, and the frontend's integer reduction; from the last dump written before the capture; and
  refuse a scanout whose VI filters read neighbouring pixels, or a capture that is no integer reduction;
- mark an interlaced scanout above 1x unattributable (an empty sidecar that says so: no class explains a mover
  there) and refuse a 1x one as before; without the guard, or with it at 1x too, those tests fail;
- on resume, keep only sidecars made from the dumps the scenario's log names now;
- give a capture older than every dump (no RDP frame yet) a refusal record instead of aborting, keep that record on
  resume, and turn it into a refused mask row, never an empty mask, so a mover there is L-NO-MASK (NoDumpMutants:
  the half-revert and the mutant each fail these tests);
- build a capture's LOD-change mask only from the taint sidecar of a provenance run of one core that draws every
  base capture byte for byte, ran with exactly the provenance switch and its dump directory and logged it, on the
  base's driver identity; and never for a pack-off or 1x lane;
- explain a mover (class L) only when its capture is in the predicted set (a non-empty mask of the same scale and
  mode, made against this very base capture) and every pixel that differs lies inside the mask; a mover planted
  outside every taint blocks;
- fail any mover in a pack-off or 1x lane, whatever a mask says;
- sample tainted movers, and only those, for the hand-read.

uv run --with numpy --with pillow python3 -m unittest test_lod_classify   (from gates/; a few seconds)

Each test writes lane run directories the way lane.py and the runner write them (results.jsonl, capture PNGs,
retroarch.log), taint sidecars or synthetic version 2 provenance dumps, and runs the tool. No emulator runs.

LOD_CLASSIFY_UNDER_TEST names the script (default lod_classify.py.new while it exists, else lod_classify.py).
"""
import contextlib
import csv
import hashlib
import importlib.util
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from importlib.machinery import SourceFileLoader
from pathlib import Path

import numpy as np
from PIL import Image

GATES = Path(__file__).resolve().parent
sys.path.insert(0, str(GATES))
TOOL = Path(os.environ.get('LOD_CLASSIFY_UNDER_TEST') or
            (GATES/'lod_classify.py.new' if (GATES/'lod_classify.py.new').exists() else GATES/'lod_classify.py'))
H, W = 12, 16
PROV = {'PARALLEL_RDP_HIRES_X': '512', 'PARALLEL_RDP_HIRES_DIAG_DIR': '/runs/prov-dumps'}
MARKER = ('paraLLEl-RDP hires diag: LOD-change provenance (old 32*k*O vs new 32*O denominator), dump {} (taint)')
# The tainted region of every pack-on capture: where LOD-differing samples reach the output.
REGION = (slice(2, 6), slice(3, 9))


def load_tool():
    loader = SourceFileLoader('lod_classify_under_test', str(TOOL))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
    loader.exec_module(module)
    return module


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


class Fixture(unittest.TestCase):
    """Base captures for two scenarios at frame 300; helpers for runs, sidecars and candidates."""

    KEYS = (('sm64-1', 300), ('mk64-1', 300))

    def needs_hostenv(self):
        # The driver identity check is the lane infrastructure's hostenv.py, which is not in this repository. The
        # tool warns and skips the check without it, so a test of the check needs it beside the tool.
        if self.tool.hostenv is None:
            self.skipTest('hostenv.py is not beside lod_classify.py')

    def setUp(self):
        self.tool = load_tool()
        self.root = Path(tempfile.mkdtemp(prefix='lod-classify-test-'))
        self.addCleanup(shutil.rmtree, self.root)
        rng = np.random.default_rng(11)
        self.base = {k: rng.integers(0, 256, (H, W, 3), dtype=np.uint8) for k in self.KEYS}

    def run_dir(self, name, images, mode='on', scale='4x', env=None, core='mask-core', log='', host='host-a',
                end='end', cores=None):
        """A lane run directory holding images {(scenario, frame): H x W x 3 uint8}; cores maps a scenario to
        another core."""
        root = self.root/name
        records = []
        for scenario in sorted({s for s, _ in images}):
            bundle = f'bundles/{scenario}__{mode}__linux-radv-headless-vk-{scale}'
            (root/bundle/'logs').mkdir(parents=True)
            (root/bundle/'logs/retroarch.log').write_text(f'[INFO] start\n{log}\n')
            points = []
            for (s, frame), image in sorted(images.items()):
                if s != scenario:
                    continue
                png = root/bundle/'captures'/f'{frame}.png'
                png.parent.mkdir(exist_ok=True)
                Image.fromarray(image, 'RGB').save(png)
                points.append(dict(after_frames=frame, capture_path=str(png.relative_to(root)),
                                   capture_sha256=sha(png), ram={}))
            records.append(dict(scenario=scenario, checkpoints=points, exit_class='clean', error=None, mode=mode,
                                upscaling=dict(core=scale, requested=scale), env=dict(env or {}), bundle=bundle,
                                core_sha256=(cores or {}).get(scenario, core), end_state_sha256=end))
        (root/'results.jsonl').write_text(''.join(json.dumps(r) + '\n' for r in records))
        (root/'lane.json').write_text(json.dumps(dict(mode=mode, hostenv=dict(host=host, kernel='7.0.0'))))
        return root

    def sidecars(self, run, taints, capture_sha=None):
        """Sidecars as write_sidecars writes them: taints {(scenario, frame): H x W bool} (absent: no taint)."""
        for line in (run/'results.jsonl').read_text().splitlines():
            r = json.loads(line)
            for p in r['checkpoints']:
                taint = taints.get((r['scenario'], p['after_frames']), np.zeros((H, W), bool))
                png = run/(p['capture_path'] + '.taint.png')
                Image.fromarray(taint.astype(np.uint8) * 255, 'L').save(png)
                (run/(p['capture_path'] + '.taint.json')).write_text(json.dumps(dict(
                    schema=self.tool.SIDECAR_SCHEMA, capture_sha256=capture_sha or p['capture_sha256'],
                    dump='/runs/prov-dumps/1-2/frame-000001.bin', taint_px=int(taint.sum()),
                    sidecar_sha256=sha(png))))

    def refuse(self, run, keys):
        """Refusal records in place of the sidecars of keys, as write_sidecars writes them for a capture older than
        every dump."""
        lod = getattr(self.tool, 'lod', self.tool)
        for line in (run/'results.jsonl').read_text().splitlines():
            r = json.loads(line)
            for p in r['checkpoints']:
                if (r['scenario'], p['after_frames']) in keys:
                    cap = run/p['capture_path']
                    for f in (str(cap) + '.taint.png', str(cap) + '.taint.json'):
                        Path(f).unlink(missing_ok=True)
                    lod.refusal_path(cap).write_text(json.dumps(dict(
                        schema=lod.REFUSED_SCHEMA, capture_sha256=p['capture_sha256'], dump=None,
                        dirs=['/runs/prov-dumps/1-2'], reason=f'{cap}: no provenance dump was written before it')))

    @staticmethod
    def region(keys):
        taint = np.zeros((H, W), bool)
        taint[REGION] = True
        return {k: taint for k in keys}

    def prov_run(self, images, mode='on', scale='4x', env=PROV, log=MARKER.format('/runs/prov-dumps/1-2'), **kw):
        return self.run_dir('prov', images, mode, scale, env=env, log=log, **kw)

    @staticmethod
    def changed(images, *where, by=3):
        """images with pixel (y, x) of key changed by `by` in red, for each (key, y, x) in where."""
        out = {k: v.copy() for k, v in images.items()}
        for key, y, x in where:
            out[key][y, x, 0] = (int(out[key][y, x, 0]) + by) % 256
        return out

    def call(self, *argv):
        """(exit status, stdout, stderr) of the tool's main()."""
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = self.tool.main([str(a) for a in argv])
        return rc, out.getvalue(), err.getvalue()

    def masks(self, base=None, mode='on', scale='4x', taints=None, refused=()):
        """Base and provenance runs and their mask directory, with refusal records for the keys in refused; returns
        (base run, mask dir)."""
        images = self.base if base is None else base
        b = self.run_dir('base', images, mode, scale, core='base-core')
        p = self.prov_run(images, mode, scale)
        self.sidecars(p, self.region(self.KEYS) if taints is None else taints)
        self.refuse(p, refused)
        out = self.root/'mask'
        rc, _, err = self.call('mask', b, p, out)
        self.assertEqual(rc, 0, err)
        return b, out

    def report(self, stdout):
        return {(r['scenario'], int(r['after_frames'])): r
                for r in csv.DictReader(io.StringIO(stdout), delimiter='\t', quoting=csv.QUOTE_NONE)}


class Mask(Fixture):
    def test_the_mask_is_the_provenance_runs_taint_sidecar(self):
        base_run, out = self.masks()
        base_caps = self.tool.read_run(base_run)[0]
        rows = self.report((out/'index.tsv').read_text())
        self.assertEqual(rows.keys(), set(self.KEYS))
        for key, row in rows.items():
            self.assertEqual(int(row['mask_px']), 4 * 6)
            self.assertEqual((row['scale'], row['mode'], row['dump']), ('4x', 'on', 'frame-000001.bin'))
            self.assertEqual(row['base_sha256'], sha(base_caps[key].path))
            pixels = np.asarray(Image.open(out/row['mask'])) > 0
            want = np.zeros((H, W), bool)
            want[REGION] = True
            self.assertTrue((pixels == want).all())

    def test_a_capture_without_taint_gets_an_empty_mask_row(self):
        _, out = self.masks(taints=self.region({self.KEYS[0]}))
        rows = (out/'index.tsv').read_text().splitlines()[1:]
        empty = [r for r in rows if r.startswith('mk64-1\t')]
        self.assertEqual(len(empty), 1)
        self.assertIn('\t-\t-\t0\t', empty[0])

    def test_a_refused_capture_gets_a_refused_row_never_an_empty_mask(self):
        _, out = self.masks(refused={self.KEYS[1]})
        rows = self.report((out/'index.tsv').read_text())
        self.assertEqual((rows[self.KEYS[1]]['mask'], rows[self.KEYS[1]]['mask_px'], rows[self.KEYS[1]]['dump']),
                         ('refused', '0', '-'))
        self.assertEqual(rows[self.KEYS[0]]['mask_px'], str(4 * 6))
        meta = json.loads((out/'mask.json').read_text())
        self.assertEqual([r['capture'] for r in meta['refused']], ['mk64-1@300'])
        self.assertIn('no provenance dump was written before it', meta['refused'][0]['reason'])

    def refused(self, why, prov=None, prov_env=PROV, prov_log=MARKER.format('/runs/prov-dumps/1-2'), base_env=None,
                mode='on', scale='4x', prov_host='host-a', prov_cores=None, prov_end='end', sidecars=True,
                capture_sha=None, tamper=False):
        for name in ('base', 'prov', 'mask'):   # a subtest's leftovers
            shutil.rmtree(self.root/name, ignore_errors=True)
        b = self.run_dir('base', self.base, mode, scale, env=base_env, core='base-core')
        p = self.prov_run(prov or self.base, mode, scale, env=prov_env, log=prov_log, host=prov_host,
                          cores=prov_cores, end=prov_end)
        if sidecars:
            self.sidecars(p, self.region(self.KEYS), capture_sha)
        if tamper:
            png = next(p.rglob('*.taint.png'))
            Image.fromarray(np.full((H, W), 255, np.uint8), 'L').save(png)
        rc, _, err = self.call('mask', b, p, self.root/'mask')
        self.assertEqual(rc, 1, err)
        self.assertIn(why, err)
        self.assertFalse((self.root/'mask').exists(), 'a refused mask must write nothing')

    def test_a_provenance_run_that_does_not_reproduce_the_base_builds_no_mask(self):
        self.refused('the provenance run does not reproduce 1 base captures',
                     prov=self.changed(self.base, (self.KEYS[1], 0, 0)))

    def test_a_provenance_run_that_ends_elsewhere_builds_no_mask(self):
        self.refused('the provenance run ends in another state', prov_end='other')

    def test_a_provenance_run_without_the_switch_builds_no_mask(self):
        self.refused('the provenance run needs exactly PARALLEL_RDP_HIRES_X=512',
                     prov_env={'PARALLEL_RDP_HIRES_DIAG_DIR': '/d'})

    def test_a_provenance_run_with_another_diag_switch_builds_no_mask(self):
        for value in ('256', '0x201'):
            with self.subTest(value=value):
                self.refused('the provenance run needs exactly PARALLEL_RDP_HIRES_X=512',
                             prov_env=dict(PROV, PARALLEL_RDP_HIRES_X=value))

    def test_a_provenance_run_without_its_dump_directory_or_with_more_env_builds_no_mask(self):
        for env in ({'PARALLEL_RDP_HIRES_X': '512'}, dict(PROV, PARALLEL_RDP_FORCE_GENERIC_SHADER='1')):
            with self.subTest(env=env):
                self.refused('must carry PARALLEL_RDP_HIRES_DIAG_DIR and no other runner env', prov_env=env)

    def test_a_base_run_with_runner_env_builds_no_mask(self):
        self.refused('the base run carries runner env', base_env={'PARALLEL_RDP_HIRES_X': '512'})

    def test_a_core_that_did_not_log_the_provenance_builds_no_mask(self):
        self.refused('the provenance run\'s retroarch.log lacks', prov_log='')

    def test_a_provenance_run_on_two_cores_builds_no_mask(self):
        self.refused('the provenance run must run one core', prov_cores={'mk64-1': 'other-core'})

    def test_provenance_under_another_driver_identity_builds_no_mask(self):
        self.needs_hostenv()
        self.refused('different driver/kernel identities', prov_host='host-b')

    def test_no_mask_is_built_for_a_pack_off_lane(self):
        self.refused('no mask for pack-off or 1x captures', mode='off')

    def test_no_mask_is_built_for_a_1x_lane(self):
        self.refused('no mask for pack-off or 1x captures', scale='1x')

    def test_a_capture_without_its_sidecar_builds_no_mask(self):
        self.refused('has no taint sidecar', sidecars=False)

    def test_a_sidecar_made_for_another_capture_builds_no_mask(self):
        self.refused('is not this capture\'s sidecar', capture_sha='0' * 64)

    def test_a_tampered_sidecar_builds_no_mask(self):
        self.refused('does not match', tamper=True)


class Classify(Fixture):
    """Movers against masks built from the base; a candidate is the base with some pixels changed."""

    def classify(self, cand_images, base_run=None, masks=None, mode='on', scale='4x'):
        if base_run is None:
            base_run, masks = self.masks()
        cand = self.run_dir('cand', cand_images, mode, scale, core='cand-core')
        rc, out, err = self.call('classify', base_run, cand, masks)
        return rc, self.report(out), err

    def test_movers_inside_the_mask_are_l(self):
        cand = self.changed(self.base, (self.KEYS[0], 2, 3), (self.KEYS[0], 5, 8), (self.KEYS[1], 4, 4))
        rc, rows, err = self.classify(cand)
        self.assertEqual(rc, 0, err)
        self.assertEqual({k: r['class'] for k, r in rows.items()}, {k: 'L' for k in self.KEYS})
        self.assertEqual(rows[self.KEYS[0]]['inside_px'], '2')
        self.assertIn('2/2 captures moved: L 2, L-FORBIDDEN 0, L-NO-MASK 0, L-OUTSIDE 0', err)

    def test_one_moved_pixel_outside_the_mask_is_l_outside(self):
        # The no-provenance mutation: (6, 3), one row below the taint, moves by 1 beside movers inside it. No growth
        # of the mask, no tolerance.
        cand = self.changed(self.base, (self.KEYS[0], 2, 3), (self.KEYS[0], 6, 3), by=1)
        rc, rows, err = self.classify(cand)
        self.assertEqual(rc, 2, err)
        self.assertEqual(rows[self.KEYS[0]]['class'], 'L-OUTSIDE')
        self.assertEqual((rows[self.KEYS[0]]['outside_px'], rows[self.KEYS[0]]['outside_bbox']), ('1', '3,6,4,7'))

    def test_unmoved_captures_are_not_listed(self):
        rc, rows, err = self.classify(self.changed(self.base, (self.KEYS[1], 3, 3)))
        self.assertEqual(rc, 0, err)
        self.assertEqual(list(rows), [self.KEYS[1]])
        self.assertIn('1 captures with a non-empty mask did not move (allowed): sm64-1@300', err)

    def test_no_movers_exit_0_with_an_empty_report(self):
        rc, rows, err = self.classify(self.base)
        self.assertEqual((rc, rows), (0, {}), err)

    def test_a_mover_without_a_mask_row_is_l_no_mask(self):
        base_run, masks = self.masks()
        lines = (masks/'index.tsv').read_text().splitlines()
        (masks/'index.tsv').write_text('\n'.join(l for l in lines if not l.startswith('sm64-1\t')) + '\n')
        rc, rows, err = self.classify(self.changed(self.base, (self.KEYS[0], 2, 3)), base_run, masks)
        self.assertEqual(rc, 2, err)
        self.assertEqual((rows[self.KEYS[0]]['class'], rows[self.KEYS[0]]['reason']),
                         ('L-NO-MASK', 'no mask row for this capture'))

    def test_a_mover_whose_capture_has_no_taint_is_l_no_mask(self):
        base_run, masks = self.masks(taints=self.region({self.KEYS[0]}))
        rc, rows, err = self.classify(self.changed(self.base, (self.KEYS[1], 2, 3)), base_run, masks)
        self.assertEqual(rc, 2, err)
        self.assertEqual(rows[self.KEYS[1]]['class'], 'L-NO-MASK')

    def test_a_mover_on_a_refused_capture_is_l_no_mask(self):
        # Inside where a mask would be: a refused capture predicts nothing, so it explains no mover.
        base_run, masks = self.masks(refused={self.KEYS[1]})
        rc, rows, err = self.classify(self.changed(self.base, (self.KEYS[1], 2, 3)), base_run, masks)
        self.assertEqual(rc, 2, err)
        self.assertEqual((rows[self.KEYS[1]]['class'], rows[self.KEYS[1]]['reason']),
                         ('L-NO-MASK', self.tool.REFUSED_PROBLEM))

    def test_a_mask_made_against_another_base_capture_explains_nothing(self):
        # The masks come from an older base whose mk64 capture differed; the mask covers the mover all the same.
        older = self.changed(self.base, (self.KEYS[1], 0, 0))
        _, masks = self.masks(base=older)
        base_run = self.run_dir('base-now', self.base, core='base-core')
        rc, rows, err = self.classify(self.changed(self.base, (self.KEYS[1], 3, 4)), base_run, masks)
        self.assertEqual(rc, 2, err)
        self.assertEqual((rows[self.KEYS[1]]['class'], rows[self.KEYS[1]]['reason']),
                         ('L-NO-MASK', 'the mask was made against another base capture'))

    def test_a_mask_for_another_scale_explains_nothing(self):
        _, masks = self.masks(scale='2x')
        base_run = self.run_dir('base-4x', self.base, core='base-core')
        rc, rows, err = self.classify(self.changed(self.base, (self.KEYS[0], 3, 4)), base_run, masks)
        self.assertEqual(rc, 2, err)
        self.assertEqual((rows[self.KEYS[0]]['class'], rows[self.KEYS[0]]['reason']),
                         ('L-NO-MASK', 'the mask is for on 2x, the capture is on 4x'))

    def whole_frame_masks(self, mode, scale):
        """A mask directory claiming every pixel of every capture, for a lane the builder refuses (hand-made)."""
        b = self.run_dir('base', self.base, mode, scale, core='base-core')
        out = self.root/'mask'
        (out/'masks').mkdir(parents=True)
        rows = []
        for (s, f), cap in sorted(self.tool.read_run(b)[0].items()):
            Image.fromarray(np.full((H, W), 255, np.uint8), 'L').save(out/f'masks/{s}@{f}.png')
            rows.append([s, f, scale, mode, cap.sha256, cap.sha256, f'masks/{s}@{f}.png',
                         sha(out/f'masks/{s}@{f}.png'), H * W, W, H, 'frame-000001.bin'])
        (out/'index.tsv').write_text('\t'.join(self.tool.INDEX_COLUMNS) + '\n'
                                     + ''.join('\t'.join(map(str, r)) + '\n' for r in rows))
        (out/'mask.json').write_text(json.dumps(dict(schema=self.tool.SCHEMA)))
        return b, out

    def test_any_mover_in_a_pack_off_lane_fails_even_inside_a_mask(self):
        base_run, masks = self.whole_frame_masks('off', '4x')
        rc, rows, err = self.classify(self.changed(self.base, (self.KEYS[0], 3, 4)), base_run, masks, mode='off')
        self.assertEqual(rc, 2, err)
        self.assertEqual(rows[self.KEYS[0]]['class'], 'L-FORBIDDEN')
        self.assertIn('pack-off lane', rows[self.KEYS[0]]['reason'])

    def test_any_mover_in_a_1x_lane_fails_even_inside_a_mask(self):
        base_run, masks = self.whole_frame_masks('on', '1x')
        rc, rows, err = self.classify(self.changed(self.base, (self.KEYS[0], 3, 4)), base_run, masks, scale='1x')
        self.assertEqual(rc, 2, err)
        self.assertEqual(rows[self.KEYS[0]]['class'], 'L-FORBIDDEN')
        self.assertIn('1x lane', rows[self.KEYS[0]]['reason'])

    def test_a_pack_off_pair_without_movers_needs_no_mask(self):
        base_run = self.run_dir('base', self.base, 'off', core='base-core')
        rc, rows, err = self.classify(self.base, base_run, '-', mode='off')
        self.assertEqual((rc, rows), (0, {}), err)

    def test_a_tampered_mask_file_is_unclean(self):
        base_run, masks = self.masks()
        path = next((masks/'masks').glob('sm64-1@*.png'))
        Image.fromarray(np.full((H, W), 255, np.uint8), 'L').save(path)
        rc, _, err = self.classify(self.changed(self.base, (self.KEYS[0], 9, 9)), base_run, masks)
        self.assertEqual(rc, 1, err)
        self.assertIn('does not match index.tsv', err)

    def test_base_and_candidate_under_two_driver_identities_are_unclean(self):
        self.needs_hostenv()
        base_run, masks = self.masks()
        cand = self.run_dir('cand', self.changed(self.base, (self.KEYS[0], 2, 3)), host='host-b')
        rc, _, err = self.call('classify', base_run, cand, masks)
        self.assertEqual(rc, 1, err)
        self.assertIn('HOSTENV REFUSED', err)


class Sample(Fixture):
    def test_the_hand_read_set_is_crops_of_tainted_movers_only(self):
        # sm64 moves inside its taint and outside it; mk64 moves only outside (no tainted mover to read).
        cand = self.changed(self.base, (self.KEYS[0], 2, 3), (self.KEYS[0], 3, 4), (self.KEYS[0], 10, 14),
                            (self.KEYS[1], 10, 14))
        base_run, masks = self.masks()
        cand_run = self.run_dir('cand', cand, core='cand-core')
        rc, _, err = self.call('sample', base_run, cand_run, masks, self.root/'sample')
        self.assertEqual(rc, 0, err)
        rows = list(csv.DictReader(io.StringIO((self.root/'sample/index.tsv').read_text()), delimiter='\t'))
        self.assertEqual([(r['scenario'], r['moved_px'], r['tainted_px']) for r in rows], [('sm64-1', '2', '24')])
        crop = np.asarray(Image.open(self.root/'sample'/rows[0]['crop']))
        z = self.tool.SAMPLE_ZOOM
        self.assertEqual(crop.shape, (H * z, (3 * W + 4) * z, 3))
        # base | candidate | taint view: the moved pixel (2, 3) is red in the view, a tainted one blue.
        view = crop[:, (2 * W + 4) * z:]
        self.assertEqual(tuple(view[2 * z, 3 * z]), (255, 40, 40))
        self.assertEqual(tuple(view[5 * z, 8 * z]), (40, 90, 255))
        self.assertTrue((crop[:, :W * z] == np.asarray(self.base[self.KEYS[0]]).repeat(z, 0).repeat(z, 1)).all())


# ------------------------------------------------------------------ sidecars from synthetic dumps
#
# A 16-bit 320 x 240 framebuffer at 0x100000 in 2 MB RDRAM, at k = 2, scanned out as NTSC 640 x 240 at
# XScale 0.5 (0x200), YScale 1 (0x400), HStart 0x006c02ec (h 0..640), VStart 0x002501ff (v_start 1, v_res 237):
# the presented image is 1280 x 480, framebuffer pixel (fx, fy) (upscaled) shows at X = 2 fx, 2 fx + 1 and
# Y = fy + 2, drawn for 16 <= X < 1266 (the clamp). The frontend's capture is 640 x 480: a 2:1 horizontal reduction.

K = 2
FB_W, FB_H, ORIGIN, RDRAM = 320, 240, 0x100000, 2 << 20
STATUS = 0x302   # 16-bit, AA mode 3 (no AA, no bilinear), no dither filter, no divot
HSTART, VSTART, XSCALE, YSCALE = 0x006c02ec, 0x002501ff, 0x200, 0x400
CAP_W, CAP_H = 640, 480


def write_dump(path, points=(), frame=1, packed=True, status=STATUS, hstart=HSTART, options=None, k=K):
    """A version 2 taint-only dump at factor k; points are (slice, native x, native y) of tainted samples."""
    nhw, hw0 = FB_W * FB_H, ORIGIN // 2
    h = np.zeros(64, '<u4')
    h[:16] = [0x564f5250, 2, frame, 0, 0, k, RDRAM, ORIGIN, 2 * nhw, hw0, nhw, 0, 2, 0, 640 * k, 240 * k]
    h[16:32] = [FB_W, 0, status, 0, 0, 0, 0, 0, 0, 0, 0, XSCALE, YSCALE, hstart, VSTART, ORIGIN]
    h[35] = packed
    opts = dict(options or {})
    h[48:64] = [opts.get(name, 0) for name in OPTION_NAMES]
    body = [h.tobytes()]
    for i in range(k * k):
        words = np.zeros(nhw // 32, '<u4')
        for sl, x, y in points:
            if sl == i:
                e = y * FB_W + x
                words[e >> 5] |= np.uint32(1 << (e & 31))
        tsrc = (hw0 + i * RDRAM // 2) >> 5
        body.append(struct.pack('<II', 0, 0))
        if packed:
            z = zlib.compress(words.tobytes(), 1)
            body.append(struct.pack('<III', tsrc, len(words), len(z)) + z)
        else:
            body.append(struct.pack('<II', tsrc, len(words)) + words.tobytes())
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b''.join(body))
    return path


OPTION_NAMES = ('aa', 'scale', 'serrate', 'dither_filter', 'divot_filter', 'gamma_dither', 'blend_previous_frame',
                'upscale_deinterlacing', 'persist_frame_on_invalid_input', 'downscale_steps', 'crop_overscan_pixels',
                'crop_rect', 'crop_left', 'crop_right', 'crop_top', 'crop_bottom')
BLEND = {'blend_previous_frame': 1}


class Sidecars(unittest.TestCase):
    def setUp(self):
        self.tool = load_tool()
        self.root = Path(tempfile.mkdtemp(prefix='lod-sidecar-test-'))
        self.addCleanup(shutil.rmtree, self.root)
        self.run_ = self.root/'run'
        self.dumps = self.root/'dumps/100-1'

    def prov_run(self, size=(CAP_W, CAP_H), frames=(300,), dump_dir=None):
        """A one-scenario provenance run whose log names dump_dir (default self.dumps); captures are black."""
        bundle = self.run_/'bundles/pm-1'
        (bundle/'logs').mkdir(parents=True, exist_ok=True)
        (bundle/'logs/retroarch.log').write_text('[INFO] start\n' + MARKER.format(dump_dir or self.dumps) + '\n')
        points = []
        for f in frames:
            png = bundle/f'captures/{f}.png'
            png.parent.mkdir(exist_ok=True)
            Image.fromarray(np.zeros((size[1], size[0], 3), np.uint8), 'RGB').save(png)
            points.append(dict(after_frames=f, capture_path=str(png.relative_to(self.run_)), capture_sha256=sha(png)))
        (self.run_/'results.jsonl').write_text(json.dumps(dict(scenario='pm-1', bundle='bundles/pm-1',
                                                               checkpoints=points)) + '\n')
        return [self.run_/p['capture_path'] for p in points]

    @staticmethod
    def at(path, seconds):
        os.utime(path, ns=(seconds * 10**9, seconds * 10**9))

    def sidecar(self, capture):
        return np.asarray(Image.open(str(capture) + '.taint.png')) > 0, \
            json.loads(Path(str(capture) + '.taint.json').read_text())

    def write(self, resume=False):
        rc, err = 0, io.StringIO()
        with contextlib.redirect_stderr(err):
            rc = self.tool.main(['sidecars', *(['--resume'] if resume else []), str(self.run_)])
        return rc, err.getvalue()

    def only(self, mask):
        return [tuple(int(v) for v in p) for p in zip(*np.nonzero(mask))]

    def test_a_tainted_sample_lands_on_the_capture_pixel_that_shows_it(self):
        # Native (100, 50) in slice 2 (sub-row 1, sub-column 0) is upscaled (200, 101): presented X 400 and 401,
        # Y 103; the capture's 2:1 reduction puts both in pixel (200, 103).
        for packed in (True, False):
            with self.subTest(packed=packed):
                shutil.rmtree(self.root, ignore_errors=True)
                self.at(write_dump(self.dumps/'frame-000001.bin', [(2, 100, 50)], packed=packed), 1000)
                (cap,) = self.prov_run()
                self.at(cap, 2000)
                rc, err = self.write()
                self.assertEqual(rc, 0, err)
                mask, meta = self.sidecar(cap)
                self.assertEqual(mask.shape, (CAP_H, CAP_W))
                self.assertEqual(self.only(mask), [(103, 200)])
                self.assertEqual((meta['presented'], meta['reduction'], meta['taint_px']), ([1280, 480], [2, 1], 1))

    def test_the_capture_shows_the_last_dump_written_before_it(self):
        # Native (10, 10) in slice 0 shows at capture (20, 22); the later dump's (20, 20) would at (40, 42).
        self.at(write_dump(self.dumps/'frame-000001.bin', [(0, 10, 10)], frame=1), 1000)
        self.at(write_dump(self.dumps/'frame-000002.bin', [(0, 20, 20)], frame=2), 3000)
        (cap,) = self.prov_run()
        self.at(cap, 2000)
        self.assertEqual(self.write()[0], 0)
        mask, meta = self.sidecar(cap)
        self.assertEqual((self.only(mask), meta['frame']), ([(22, 20)], 1))

    def test_where_the_vi_draws_nothing_the_previous_frames_taint_persists(self):
        # The previous scanout started 12 pixels left (HStart 0x60: the left clamp fired), so it drew presented
        # X 0..15, which this scanout's clamp leaves undrawn: its taint there persists (blend_previous_frame).
        # Upscaled (12, 101) shows at X 0, 1, Y 103 under the previous geometry.
        self.at(write_dump(self.dumps/'frame-000001.bin', [(2, 6, 50)], hstart=0x006002ec, options=BLEND), 1000)
        self.at(write_dump(self.dumps/'frame-000002.bin', [], frame=2, options=BLEND), 1500)
        (cap,) = self.prov_run()
        self.at(cap, 2000)
        self.assertEqual(self.write()[0], 0)
        mask, meta = self.sidecar(cap)
        self.assertEqual(self.only(mask), [(103, 0)])
        self.assertEqual(Path(meta['previous']).name, 'frame-000001.bin')

    def test_a_capture_that_is_no_integer_reduction_gets_no_sidecar(self):
        self.at(write_dump(self.dumps/'frame-000001.bin', [(0, 10, 10)]), 1000)
        (cap,) = self.prov_run(size=(500, 480))
        self.at(cap, 2000)
        rc, err = self.write()
        self.assertEqual(rc, 1)
        self.assertIn('is not an integer reduction', err)

    def test_a_log_that_names_no_dump_directory_gets_no_sidecar(self):
        self.prov_run()
        (self.run_/'bundles/pm-1/logs/retroarch.log').write_text('[INFO] start\n')
        rc, err = self.write()
        self.assertEqual(rc, 1)
        self.assertIn('names no provenance dump directory', err)

    def test_resume_keeps_sidecars_made_from_the_dumps_the_log_names(self):
        self.at(write_dump(self.dumps/'frame-000001.bin', [(0, 10, 10)]), 1000)
        (cap,) = self.prov_run()
        self.at(cap, 2000)
        self.assertEqual(self.write()[0], 0)
        shutil.rmtree(self.dumps)   # the lane removes the dumps once the sidecars are written
        rc, err = self.write(resume=True)
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.only(self.sidecar(cap)[0]), [(22, 20)])
        # The runner ran the scenario again: its log names a new dump directory, whose dumps the sidecar must use.
        again = self.root/'dumps/200-1'
        self.at(write_dump(again/'frame-000001.bin', [(0, 30, 30)]), 1000)
        self.prov_run(dump_dir=again)
        self.at(cap, 2000)
        rc, err = self.write(resume=True)
        self.assertEqual(rc, 0, err)
        mask, meta = self.sidecar(cap)
        self.assertEqual((self.only(mask), Path(meta['dump']).parent), ([(62, 60)], again))

    def test_a_capture_older_than_every_dump_refuses_itself_alone(self):
        # A boot capture taken before the core's first dump (no RDP frame yet) has nothing to map: it gets a refusal
        # record, the run goes on, and a resumed run keeps the record (and the other sidecar) without the dumps.
        self.at(write_dump(self.dumps/'frame-000001.bin', [(0, 10, 10)]), 1000)
        cap3, cap300 = self.prov_run(frames=(3, 300))
        self.at(cap3, 500)
        self.at(cap300, 2000)
        rc, err = self.write()
        self.assertEqual(rc, 0, err)
        self.assertIn('1 sidecars in', err)
        self.assertIn('1 refused (no provenance dump before the capture): pm-1@3', err)
        record = json.loads(self.tool.refusal_path(cap3).read_text())
        self.assertEqual((record['schema'], record['dump'], record['dirs']),
                         (self.tool.REFUSED_SCHEMA, None, [str(self.dumps)]))
        self.assertIn('no provenance dump was written before it', record['reason'])
        self.assertFalse(Path(str(cap3) + '.taint.png').exists())
        self.assertFalse(self.tool.refusal_path(cap300).exists())
        self.assertEqual(self.only(self.sidecar(cap300)[0]), [(22, 20)])
        before = {p: p.read_bytes() for p in (self.tool.refusal_path(cap3), Path(str(cap300) + '.taint.png'),
                                              Path(str(cap300) + '.taint.json'))}
        shutil.rmtree(self.dumps)
        rc, err = self.write(resume=True)
        self.assertEqual(rc, 0, err)
        self.assertIn('1 refused (no provenance dump before the capture): pm-1@3', err)
        self.assertEqual({p: p.read_bytes() for p in before}, before)
        self.assertFalse(self.tool.refusal_path(cap300).exists())

    def test_a_refusal_made_with_other_dump_directories_is_not_kept_on_resume(self):
        # The runner ran the scenario again (a new dump directory) and the capture now has a dump before it.
        self.at(write_dump(self.dumps/'frame-000001.bin', [(0, 10, 10)]), 1000)
        (cap,) = self.prov_run()
        self.at(cap, 500)
        self.assertEqual(self.write()[0], 0)
        self.assertTrue(self.tool.refusal_path(cap).exists())
        again = self.root/'dumps/200-1'
        self.at(write_dump(again/'frame-000001.bin', [(0, 30, 30)]), 100)
        self.prov_run(dump_dir=again)
        self.at(cap, 500)
        rc, err = self.write(resume=True)
        self.assertEqual(rc, 0, err)
        self.assertFalse(self.tool.refusal_path(cap).exists())
        self.assertEqual(self.only(self.sidecar(cap)[0]), [(62, 60)])


# Filter states as Toad Town's VI sets them (status 0x13012: 16-bit, AA mode 0, divot, dither filter) and others.
TOAD_TOWN = (0x13012, {'aa': 1, 'scale': 1, 'dither_filter': 1, 'divot_filter': 1})


class Footprint(Sidecars):
    """The taint grows by the measured footprint of the filters on in the scanout, and by nothing else.

    Native (100, 50) in slice 2 is sample (200, 101): with a footprint box (x0, x1, y0, y1) the presented pixels
    showing samples x in [200 - x1, 200 - x0], y in [101 - y1, 101 - y0] are tainted, which is capture
    x in [200 - x1, 200 - x0], y in [103 - y1, 103 - y0]."""

    def sidecar_for(self, status, options):
        shutil.rmtree(self.root, ignore_errors=True)
        self.at(write_dump(self.dumps/'frame-000001.bin', [(2, 100, 50)], status=status, options=options), 1000)
        (cap,) = self.prov_run()
        self.at(cap, 2000)
        rc, err = self.write()
        self.assertEqual(rc, 0, err)
        return self.sidecar(cap)

    def expected(self, box):
        x0, x1, y0, y1 = box
        want = np.zeros((CAP_H, CAP_W), bool)
        want[103 - y1:103 - y0 + 1, 200 - x1:200 - x0 + 1] = True
        return want

    def test_with_every_vi_filter_off_the_taint_does_not_grow(self):
        # The VI status asks for AA, divot and the dither filter; the scanout options turn them all off (a VI-off run).
        mask, meta = self.sidecar_for(TOAD_TOWN[0], {})
        self.assertEqual(self.only(mask), [(103, 200)])
        self.assertEqual(meta['vi']['footprint'], [0, 0, 0, 0])

    def test_the_taint_grows_by_the_footprint_of_the_filters_on_and_only_those(self):
        for name, (status, options), box in (
                ('toad town: aa, divot, dither filter, bilinear', TOAD_TOWN, (-3, 4, -1, 2)),
                ('dither filter only', (0x10302, {'dither_filter': 1}), (-1, 1, -1, 1)),
                ('bilinear only', (0x202, {'scale': 1}), (0, 1, 0, 1)),
                ('aa only', (0x002, {'aa': 1}), (-2, 2, -1, 1)),
                ('divot without aa', (0x312, {'divot_filter': 1}), (0, 0, 0, 0))):
            with self.subTest(name):
                mask, meta = self.sidecar_for(status, options)
                self.assertEqual(meta['vi']['footprint'], list(box))
                self.assertTrue((mask == self.expected(box)).all(),
                                f'tainted {self.only(mask)[:3]}...{self.only(mask)[-3:]}, box {box}')

    def test_above_4x_a_scanout_with_any_vi_filter_on_gets_no_sidecar(self):
        # 8x alone measured narrower than the table, so the table is not used there; with every filter off the
        # footprint is the sample itself at any factor, and 4x keeps the table.
        for k, status, options, refused in ((8, *TOAD_TOWN, True), (8, 0x312, {'divot_filter': 1}, True),
                                            (8, TOAD_TOWN[0], {}, False), (4, *TOAD_TOWN, False)):
            with self.subTest(k=k, options=options):
                shutil.rmtree(self.root, ignore_errors=True)
                self.at(write_dump(self.dumps/'frame-000001.bin', [(0, 100, 50)], status=status, options=options,
                                   k=k), 1000)
                (cap,) = self.prov_run()
                self.at(cap, 2000)
                rc, err = self.write()
                if refused:
                    self.assertEqual(rc, 1)
                    self.assertIn('8x scanout with a VI filter on', err)
                    self.assertFalse(Path(str(cap) + '.taint.png').exists())
                else:
                    self.assertEqual(rc, 0, err)
                    self.assertTrue(self.sidecar(cap)[0].any())

    def test_an_interlaced_scanout_above_1x_is_unattributable(self):
        # Since weavefix the VI scans an upscaled interlaced mode progressively, which the tool does not model: the
        # capture gets an empty sidecar that says why, so a mover there is explained by no class (an empty mask
        # row: test_a_mover_whose_capture_has_no_taint_is_l_no_mask).
        for k in (2, 4, 8):
            with self.subTest(k=k):
                shutil.rmtree(self.root, ignore_errors=True)
                self.at(write_dump(self.dumps/'frame-000001.bin', [(0, 100, 50)], status=STATUS | 0x40,
                                   options={'serrate': 1}, k=k), 1000)
                (cap,) = self.prov_run()
                self.at(cap, 2000)
                rc, err = self.write()
                self.assertEqual(rc, 0, err)
                mask, meta = self.sidecar(cap)
                self.assertFalse(mask.any())
                self.assertEqual(meta['taint_px'], 0)
                self.assertIn('unattributable by design', meta['unattributable'])

    def test_an_interlaced_1x_scanout_is_refused_as_before(self):
        self.at(write_dump(self.dumps/'frame-000001.bin', [(0, 100, 50)], status=STATUS | 0x40,
                           options={'serrate': 1}, k=1), 1000)
        (cap,) = self.prov_run()
        self.at(cap, 2000)
        rc, err = self.write()
        self.assertEqual(rc, 1)
        self.assertIn('serrated (interlaced) scanout: not handled', err)
        self.assertFalse(Path(str(cap) + '.taint.png').exists())

    def test_the_previous_frames_persisting_taint_grows_by_its_own_footprint(self):
        # As test_where_the_vi_draws_nothing_the_previous_frames_taint_persists, with Toad Town's filters on in
        # both scanouts: the previous one's sample (12, 101) spreads to samples x 8..15, y 99..102. Under its
        # geometry (x_start 12 samples) samples 12..15 show at presented X 0..7, undrawn now: capture x 0..3, y
        # 101..104. Samples 8..11 were never presented.
        blend = dict(TOAD_TOWN[1], blend_previous_frame=1)
        self.at(write_dump(self.dumps/'frame-000001.bin', [(2, 6, 50)], hstart=0x006002ec, status=TOAD_TOWN[0],
                           options=blend), 1000)
        self.at(write_dump(self.dumps/'frame-000002.bin', [], frame=2, status=TOAD_TOWN[0], options=blend), 1500)
        (cap,) = self.prov_run()
        self.at(cap, 2000)
        rc, err = self.write()
        self.assertEqual(rc, 0, err)
        want = np.zeros((CAP_H, CAP_W), bool)
        want[101:105, 0:4] = True
        self.assertEqual(self.only(self.sidecar(cap)[0]), self.only(want))


class FootprintClassify(Fixture):
    """Movers against a mask made from a Toad Town scanout with one tainted sample (sidecars, mask, classify): one
    capture pixel past each edge of the footprint blocks, each corner inside it is L."""

    PAST = {'left': (102, 195), 'right': (102, 204), 'up': (100, 200), 'down': (105, 200)}
    CORNERS = {'top-left': (101, 196), 'top-right': (101, 203), 'bottom-left': (104, 196), 'bottom-right': (104, 203)}

    def test_a_mover_one_pixel_past_the_footprint_blocks_in_each_direction(self):
        dumps = self.root/'dumps/100-1'
        write_dump(dumps/'frame-000001.bin', [(2, 100, 50)], status=TOAD_TOWN[0], options=TOAD_TOWN[1])
        os.utime(dumps/'frame-000001.bin', ns=(10**12, 10**12))
        places = {**self.PAST, **self.CORNERS}
        frames = {name: 300 + i for i, name in enumerate(places)}
        black = {('pm-1', f): np.zeros((CAP_H, CAP_W, 3), np.uint8) for f in frames.values()}
        base = self.run_dir('base', black, core='base-core')
        prov = self.prov_run(black, env=dict(PROV, PARALLEL_RDP_HIRES_DIAG_DIR=str(self.root/'dumps')),
                             log=MARKER.format(dumps))
        rc, _, err = self.call('sidecars', prov)
        self.assertEqual(rc, 0, err)
        rc, _, err = self.call('mask', base, prov, self.root/'mask')
        self.assertEqual(rc, 0, err)
        moved = {}
        for name, (y, x) in places.items():
            image = black[('pm-1', frames[name])].copy()
            image[y, x, 1] = 1
            moved[('pm-1', frames[name])] = image
        cand = self.run_dir('cand', moved, core='cand-core')
        rc, out, err = self.call('classify', base, cand, self.root/'mask')
        rows = self.report(out)
        self.assertEqual(rc, 2, err)
        for name in self.PAST:
            self.assertEqual(rows[('pm-1', frames[name])]['class'], 'L-OUTSIDE', name)
        for name in self.CORNERS:
            self.assertEqual(rows[('pm-1', frames[name])]['class'], 'L', name)


class InterlacedGuardMutants(unittest.TestCase):
    """Each mutant of the interlaced guard fails the test written for it: without the guard an upscaled interlaced
    scanout is refused instead of marked; with the guard at 1x too, a 1x one is marked instead of refused."""

    MUTANTS = (
        ('no guard', r"^    if interlaced and d\.factor >= 2:$", '    if False:',
         'test_an_interlaced_scanout_above_1x_is_unattributable'),
        ('the guard at 1x too', r"^    if interlaced and d\.factor >= 2:$", '    if interlaced:',
         'test_an_interlaced_1x_scanout_is_refused_as_before'),
    )

    def test_each_mutant_fails_its_test(self):
        if os.environ.get('LOD_CLASSIFY_MUTANT'):
            self.skipTest('running under a mutant')
        root = Path(tempfile.mkdtemp(prefix='lod-mutant-'))
        self.addCleanup(shutil.rmtree, root)
        source = TOOL.read_text()
        for name, pattern, replacement, test in self.MUTANTS:
            with self.subTest(mutant=name):
                mutated, n = re.subn(pattern, replacement, source, flags=re.M)
                self.assertEqual(n, 1, f'{name}: the pattern no longer matches the tool')
                tool = root/f'{len(name)}-lod_classify.py'
                tool.write_text(mutated)
                env = dict(os.environ, LOD_CLASSIFY_UNDER_TEST=str(tool), LOD_CLASSIFY_MUTANT='1',
                           PYTHONDONTWRITEBYTECODE='1')
                for under, want in ((TOOL, 0), (tool, 1)):
                    r = subprocess.run([sys.executable, '-m', 'unittest', f'test_lod_classify.Footprint.{test}'],
                                       cwd=GATES, env=dict(env, LOD_CLASSIFY_UNDER_TEST=str(under)),
                                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                    self.assertEqual(r.returncode != 0, bool(want),
                                     f'{name}: {test} under {under.name} gave rc {r.returncode}: {r.stdout[-400:]}')


class NoDumpMutants(unittest.TestCase):
    """Each mutant of the no-dump refusal fails the tests written for it, and the tool passes them: without the
    refusal (the old abort), with the half-revert (resume does not keep a refusal record), and with a refused capture
    written as an empty mask row (it would read as "nothing predicted here")."""

    MUTANTS = (
        ('the old abort', r'^            except NoDump as e:$', '            except ZeroDivisionError as e:',
         ('Sidecars.test_a_capture_older_than_every_dump_refuses_itself_alone',)),
        ('half-revert: resume ignores refusal records', r'^    if ref\.is_file\(\):$', '    if False:',
         ('Sidecars.test_a_capture_older_than_every_dump_refuses_itself_alone',)),
        ('a refused capture as an empty mask row', r"pc\[key\]\.sha256, REFUSED_MASK, '-', 0,",
         "pc[key].sha256, '-', '-', 0,",
         ('Mask.test_a_refused_capture_gets_a_refused_row_never_an_empty_mask',
          'Classify.test_a_mover_on_a_refused_capture_is_l_no_mask')),
    )

    def test_each_mutant_fails_its_tests(self):
        if os.environ.get('LOD_CLASSIFY_MUTANT'):
            self.skipTest('running under a mutant')
        root = Path(tempfile.mkdtemp(prefix='lod-nodump-mutant-'))
        self.addCleanup(shutil.rmtree, root)
        source = TOOL.read_text()
        for i, (name, pattern, replacement, tests) in enumerate(self.MUTANTS):
            with self.subTest(mutant=name):
                mutated, n = re.subn(pattern, replacement, source, flags=re.M)
                self.assertEqual(n, 1, f'{name}: the pattern no longer matches the tool')
                tool = root/f'm{i}-lod_classify.py'
                tool.write_text(mutated)
                for test in tests:
                    for under, fails in ((TOOL, False), (tool, True)):
                        env = dict(os.environ, LOD_CLASSIFY_UNDER_TEST=str(under), LOD_CLASSIFY_MUTANT='1',
                                   PYTHONDONTWRITEBYTECODE='1')
                        r = subprocess.run([sys.executable, '-m', 'unittest', f'test_lod_classify.{test}'],
                                           cwd=GATES, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                           text=True)
                        self.assertEqual(r.returncode != 0, fails,
                                         f'{name}: {test} under {under.name} gave rc {r.returncode}: {r.stdout[-400:]}')


def load_proof(err):
    """The one load proof line's {module: {path, sha256}} in a tool's stderr; AssertionError unless exactly one."""
    lines = [line for line in err.splitlines() if line.startswith('masks-tools: ')]
    assert len(lines) == 1, f'{len(lines)} load proof lines in:\n{err}'
    return json.loads(lines[0][len('masks-tools: '):])


def proof_of(path):
    return {'path': str(Path(path).resolve()), 'sha256': sha(path)}


class LoadProof(Fixture):
    """Every subcommand, and a usage error, names on stderr the module that ran: resolved path and sha256."""

    def test_every_subcommand_logs_the_module_that_ran(self):
        b = self.run_dir('base', self.base, core='base-core')
        c = self.run_dir('cand', self.base, core='cand-core')
        for argv in (('classify', b, c, '-'), ('sidecars', self.root/'absent'), ('bogus',)):
            with self.subTest(argv=argv[0]):
                _, _, err = self.call_unclean(*argv)
                self.assertEqual(load_proof(err), {'lod_classify': proof_of(TOOL)})

    def call_unclean(self, *argv):
        """call() for a subcommand that may raise on its missing input: the load proof is printed before."""
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            try:
                rc = self.tool.main([str(a) for a in argv])
            except Exception:   # noqa: BLE001 (the input is absent on purpose)
                rc = None
        return rc, out.getvalue(), err.getvalue()


class LoadProofMutants(unittest.TestCase):
    """Each mutant of the load proof fails LoadProof, and the tool passes it."""

    MUTANTS = (
        ('no load proof', r"^    print_load_proof\(\{'lod_classify': SELF_PROOF\}\)$", '    pass'),
        ('a load proof of other bytes', r'^SELF_PROOF = source_proof\(__file__, Path\(__file__\)\.read_bytes\(\)\)$',
         "SELF_PROOF = source_proof(__file__, b'')"),
    )

    def test_each_mutant_fails_load_proof(self):
        if os.environ.get('LOD_CLASSIFY_MUTANT'):
            self.skipTest('running under a mutant')
        root = Path(tempfile.mkdtemp(prefix='lod-proof-mutant-'))
        self.addCleanup(shutil.rmtree, root)
        source = TOOL.read_text()
        for i, (name, pattern, replacement) in enumerate(self.MUTANTS):
            with self.subTest(mutant=name):
                mutated, n = re.subn(pattern, replacement, source, flags=re.M)
                self.assertEqual(n, 1, f'{name}: the pattern no longer matches the tool')
                tool = root/f'm{i}-lod_classify.py'
                tool.write_text(mutated)
                for under, fails in ((TOOL, False), (tool, True)):
                    env = dict(os.environ, LOD_CLASSIFY_UNDER_TEST=str(under), LOD_CLASSIFY_MUTANT='1',
                               PYTHONDONTWRITEBYTECODE='1')
                    r = subprocess.run([sys.executable, '-m', 'unittest', 'test_lod_classify.LoadProof'], cwd=GATES,
                                       env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                    self.assertEqual(r.returncode != 0, fails,
                                     f'{name}: LoadProof under {under.name} gave rc {r.returncode}: {r.stdout[-400:]}')


if __name__ == '__main__':
    unittest.main()
