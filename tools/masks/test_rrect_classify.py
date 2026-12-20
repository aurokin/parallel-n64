"""rrect_classify.py must
- build class P masks only from a taint run of one core that draws every base capture byte for byte, ran with
  exactly PARALLEL_RDP_HIRES_X=0xa00, its dump directory and the base run's own env, and logged both the
  provenance line and the P line; only for pack-on lanes above 1x;
- explain a mover (class P) only when every differing pixel lies inside its capture's P mask; one pixel outside
  blocks;
- fail any 1x or pack-off mover, and with MASK_DIR - fail every mover, so 1x and pack-off pairs pass only with none;
- refuse a class L or class E mask directory, and base and candidate runs with different runner env;
- sample tainted movers, and only those, for the hand-read.

Sidecars (dump decoding, VI mapping) are lod_classify's and tested by test_lod_classify.

uv run --with numpy --with pillow python3 -m unittest test_rrect_classify   (from this directory; a few seconds)

RRECT_CLASSIFY_UNDER_TEST names the tool (default rrect_classify.py beside this file); the class L test module
(its run-directory fixture) is found beside lod_classify, as rrect_classify finds it.
"""
import importlib.util
import os
import unittest
import unittest.mock
from importlib.machinery import SourceFileLoader
from pathlib import Path

import numpy as np
from PIL import Image

HERE = Path(__file__).resolve().parent
TOOL = Path(os.environ.get('RRECT_CLASSIFY_UNDER_TEST') or HERE/'rrect_classify.py')


def load(name, path):
    loader = SourceFileLoader(name, str(path))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
    loader.exec_module(module)
    return module


rrect = load('rrect_classify_under_test', TOOL)
_lod_dir = Path(rrect.lod.__file__).resolve().parent
lodtest = load('test_lod_classify_fixture', next(p for p in (_lod_dir/'test_lod_classify.py.new',
                                                             _lod_dir/'test_lod_classify.py') if p.is_file()))
H, W, REGION = lodtest.H, lodtest.W, lodtest.REGION

NT = {'PARALLEL_RDP_NATIVE_TEXRECT_OVERRIDE': 'enabled'}
TAINT = {'PARALLEL_RDP_HIRES_X': '0xa00', 'PARALLEL_RDP_HIRES_DIAG_DIR': '/runs/prov-dumps'}
LOG = lodtest.MARKER.format('/runs/prov-dumps/1-2') + '\n' + rrect.P_MARKER
E_LOG = ('paraLLEl-RDP edge diag: edge clamp and copy T taint (mask bit E; rendering without the clamp or copy '
         "mode's native-line T)")


class Fixture(lodtest.Fixture):
    def setUp(self):
        super().setUp()
        self.tool = rrect

    def prov_run(self, images, mode='on', scale='4x', env=None, log=LOG, **kw):
        return self.run_dir('prov', images, mode, scale, env={**NT, **TAINT} if env is None else env, log=log, **kw)

    def masks(self, base=None, mode='on', scale='4x', taints=None, refused=()):
        images = self.base if base is None else base
        b = self.run_dir('base', images, mode, scale, env=NT, core='base-core')
        p = self.prov_run(images, mode, scale)
        self.sidecars(p, self.region(self.KEYS) if taints is None else taints)
        self.refuse(p, refused)
        out = self.root/'mask'
        rc, _, err = self.call('mask', b, p, out)
        self.assertEqual(rc, 0, err)
        return b, out

    def classify(self, cand_images, base_run, mask_dir, mode='on', scale='4x', env=NT):
        lodtest.shutil.rmtree(self.root/'cand', ignore_errors=True)
        cand = self.run_dir('cand', cand_images, mode, scale, env=env, core='cand-core')
        return self.call('classify', base_run, cand, mask_dir)


class Mask(Fixture):
    def test_pack_on_lanes_above_1x_get_p_masks(self):
        for scale in ('2x', '4x'):
            with self.subTest(scale=scale):
                for name in ('base', 'prov', 'mask'):
                    lodtest.shutil.rmtree(self.root/name, ignore_errors=True)
                _, out = self.masks(scale=scale)
                meta = lodtest.json.loads((out/'mask.json').read_text())
                self.assertEqual((meta['schema'], meta['switch'], meta['env']),
                                 ('rrect-mask/1', 'PARALLEL_RDP_HIRES_X=0xa00', NT))
                rows = self.report((out/'index.tsv').read_text())
                self.assertEqual({(r['mode'], r['scale']) for r in rows.values()}, {('on', scale)})
                self.assertEqual({int(r['mask_px']) for r in rows.values()}, {4 * 6})

    def refused(self, why, base_env=NT, prov_env=None, prov_log=LOG, mode='on', scale='4x', prov=None):
        for name in ('base', 'prov', 'mask'):
            lodtest.shutil.rmtree(self.root/name, ignore_errors=True)
        b = self.run_dir('base', self.base, mode, scale, env=base_env, core='base-core')
        p = self.prov_run(prov or self.base, mode, scale, env=prov_env, log=prov_log)
        self.sidecars(p, self.region(self.KEYS))
        rc, _, err = self.call('mask', b, p, self.root/'mask')
        self.assertEqual(rc, 1, err)
        self.assertIn(why, err)
        self.assertFalse((self.root/'mask').exists(), 'a refused mask must write nothing')

    def test_a_class_l_or_e_taint_run_builds_no_p_mask(self):
        for switch in ('512', '0x600'):
            with self.subTest(switch=switch):
                self.refused('needs exactly PARALLEL_RDP_HIRES_X=0xa00',
                             prov_env={**NT, **TAINT, 'PARALLEL_RDP_HIRES_X': switch})

    def test_a_core_that_did_not_log_the_p_line_builds_no_mask(self):
        # A class E taint core under the P switch value would log the E line, not the P line.
        self.refused(f'lacks "{rrect.P_MARKER}"', prov_log=lodtest.MARKER.format('/runs/prov-dumps/1-2') + '\n' + E_LOG)

    def test_a_taint_run_under_another_texrect_option_builds_no_mask(self):
        self.refused('otherwise exactly the base run\'s env', prov_env=dict(TAINT))

    def test_a_taint_run_without_its_dump_directory_builds_no_mask(self):
        self.refused('must carry PARALLEL_RDP_HIRES_DIAG_DIR', prov_env={**NT, 'PARALLEL_RDP_HIRES_X': '0xa00'})

    def test_a_base_run_with_other_runner_env_builds_no_mask(self):
        self.refused('runner env other than', base_env={**NT, 'PARALLEL_N64_CPUCORE_OVERRIDE': 'block_jit'})

    def test_no_mask_is_built_for_a_1x_lane(self):
        self.refused('no mask for 1x or pack-off captures', scale='1x')

    def test_no_mask_is_built_for_a_pack_off_lane(self):
        self.refused('no mask for 1x or pack-off captures', mode='off')

    def test_a_taint_run_that_does_not_draw_the_base_builds_no_mask(self):
        self.refused('the taint run does not reproduce 1 base captures',
                     prov=self.changed(self.base, (self.KEYS[1], 0, 0)))


class Classify(Fixture):
    def test_movers_inside_the_mask_are_p_and_one_pixel_outside_blocks(self):
        b, out = self.masks()
        (y0, x0) = REGION[0].start, REGION[1].start
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[0], y0, x0)), b, out)
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.report(stdout)[self.KEYS[0]]['class'], 'P')
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[0], y0, x0), (self.KEYS[0], 0, 0)), b, out)
        self.assertEqual(rc, 2, err)
        row = self.report(stdout)[self.KEYS[0]]
        self.assertEqual((row['class'], row['outside_px'], row['outside_bbox']), ('P-OUTSIDE', '1', '0,0,1,1'))

    def test_a_capture_sidecars_refused_gets_a_refused_row_and_a_mover_there_is_p_no_mask(self):
        # The boot frame before the first RDP frame (zzb0's pm-matrix-01-kmr-00-e0-boot-pre-init@3): no dump, so no
        # taint, so nothing is predicted for it; an empty mask would say no clamped tap is predicted there.
        b, out = self.masks(refused={self.KEYS[1]})
        meta = lodtest.json.loads((out/'mask.json').read_text())
        self.assertEqual([r['capture'] for r in meta['refused']], [f'{self.KEYS[1][0]}@{self.KEYS[1][1]}'])
        self.assertEqual(self.report((out/'index.tsv').read_text())[self.KEYS[1]]['mask'], 'refused')
        (y0, x0) = REGION[0].start, REGION[1].start
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[1], y0, x0)), b, out)
        self.assertEqual(rc, 2, err)
        row = self.report(stdout)[self.KEYS[1]]
        self.assertEqual((row['class'], row['reason']), ('P-NO-MASK', rrect.lod.REFUSED_PROBLEM))

    def test_any_1x_mover_is_forbidden(self):
        b = self.run_dir('base', self.base, 'on', '1x', env=NT, core='base-core')
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[0], 0, 0)), b, '-', mode='on', scale='1x')
        self.assertEqual(rc, 2, err)
        self.assertEqual(self.report(stdout)[self.KEYS[0]]['class'], 'P-FORBIDDEN')

    def test_any_pack_off_mover_is_forbidden(self):
        b = self.run_dir('base', self.base, 'off', '4x', env=NT, core='base-core')
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[0], 0, 0)), b, '-', mode='off')
        self.assertEqual(rc, 2, err)
        self.assertEqual(self.report(stdout)[self.KEYS[0]]['class'], 'P-FORBIDDEN')

    def test_without_masks_no_movers_pass_and_any_mover_blocks(self):
        b = self.run_dir('base', self.base, 'on', '4x', core='base-core')
        rc, stdout, err = self.classify(self.base, b, '-', env=None)
        self.assertEqual((rc, self.report(stdout)), (0, {}), err)
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[1], 3, 3)), b, '-', env=None)
        self.assertEqual(rc, 2, err)
        self.assertEqual(self.report(stdout)[self.KEYS[1]]['class'], 'P-NO-MASK')

    def test_a_class_l_or_e_mask_directory_is_refused(self):
        b, out = self.masks()
        meta = lodtest.json.loads((out/'mask.json').read_text())
        for schema in ('lod-mask/2', 'edge-mask/2'):
            with self.subTest(schema=schema):
                (out/'mask.json').write_text(lodtest.json.dumps(dict(meta, schema=schema)))
                rc, _, err = self.classify(self.changed(self.base, (self.KEYS[0], 2, 3)), b, out)
                self.assertEqual(rc, 1, err)
                self.assertIn('is not a class P mask directory', err)

    def test_base_and_candidate_under_different_runner_env_are_unclean(self):
        b, out = self.masks()
        rc, _, err = self.classify(self.base, b, out, env={'PARALLEL_RDP_NATIVE_TEXRECT_OVERRIDE': 'disabled'})
        self.assertEqual(rc, 1, err)
        self.assertIn('different runner env', err)


class Sample(Fixture):
    def test_the_hand_read_set_is_crops_of_tainted_movers_only(self):
        b, out = self.masks(taints=self.region({self.KEYS[0]}))
        cand = self.run_dir('cand', self.changed(self.base, (self.KEYS[0], 2, 3), (self.KEYS[1], 2, 3)), env=NT,
                            core='cand-core')
        rc, _, err = self.call('sample', b, cand, out, self.root/'sample')
        self.assertEqual(rc, 0, err)
        rows = (self.root/'sample'/'index.tsv').read_text().splitlines()[1:]
        self.assertEqual([r.split('\t')[0] for r in rows], [self.KEYS[0][0]])
        crop = np.asarray(Image.open(self.root/'sample'/rows[0].split('\t')[2]))
        self.assertEqual(crop.shape[:2], (H * 4, (3 * W + 4) * 4))


class LoadProof(Fixture):
    """Every subcommand names on stderr rrect_classify and the lod_classify it loaded, as they ran."""

    def test_every_subcommand_logs_the_classifier_and_its_lod_classify(self):
        want = {'rrect_classify': lodtest.proof_of(TOOL), 'lod_classify': lodtest.proof_of(rrect.lod.__file__)}
        b, out = self.masks()
        _, _, err = self.classify(self.base, b, out)
        self.assertEqual(lodtest.load_proof(err), want)
        _, _, err = self.call('bogus')
        self.assertEqual(lodtest.load_proof(err), want)

    def test_the_logged_lod_classify_is_the_one_loaded_not_the_one_beside(self):
        copy = self.root/'elsewhere'/'lod_copy.py'
        copy.parent.mkdir()
        copy.write_bytes(Path(rrect.lod.__file__).read_bytes() + b'\n# a copy\n')
        with unittest.mock.patch.dict(os.environ, RRECT_CLASSIFY_LOD=str(copy)):
            tool = load('rrect_classify_other_lod', TOOL)
        self.tool = tool
        _, _, err = self.call('bogus')
        self.assertEqual(lodtest.load_proof(err)['lod_classify'], lodtest.proof_of(copy))


if __name__ == '__main__':
    unittest.main()
