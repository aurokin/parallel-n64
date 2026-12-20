"""edge_classify.py must
- build class E masks only from a taint run of one core that draws every base capture byte for byte, ran with
  exactly PARALLEL_RDP_HIRES_X=0x600, its dump directory and the base run's own env, and logged both the
  provenance line and the E line that names copy-mode T; never from a taint core that marks the edge clamp alone;
  for pack-off lanes as for pack-on ones, never for 1x;
- explain a mover (class E) only when every differing pixel lies inside its capture's E mask; one pixel outside
  blocks;
- fail any 1x mover, and with MASK_DIR - fail every mover, so 1x and default-option pairs pass only with none;
- refuse a class L mask directory, and base and candidate runs with different runner env;
- sample tainted movers, and only those, for the hand-read.

Sidecars (dump decoding, VI mapping) are lod_classify's and tested by test_lod_classify.

uv run --with numpy --with pillow python3 -m unittest test_edge_classify   (from this directory; a few seconds)

EDGE_CLASSIFY_UNDER_TEST names the tool (default edge_classify.py beside this file); the class L test module
(its run-directory fixture) is found beside lod_classify, as edge_classify finds it.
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
TOOL = Path(os.environ.get('EDGE_CLASSIFY_UNDER_TEST') or HERE/'edge_classify.py')


def load(name, path):
    loader = SourceFileLoader(name, str(path))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
    loader.exec_module(module)
    return module


edge = load('edge_classify_under_test', TOOL)
_lod_dir = Path(edge.lod.__file__).resolve().parent
lodtest = load('test_lod_classify_fixture', next(p for p in (_lod_dir/'test_lod_classify.py.new',
                                                             _lod_dir/'test_lod_classify.py') if p.is_file()))
H, W, REGION = lodtest.H, lodtest.W, lodtest.REGION

NT = {'PARALLEL_RDP_NATIVE_TEXRECT_OVERRIDE': 'disabled'}
TAINT = {'PARALLEL_RDP_HIRES_X': '0x600', 'PARALLEL_RDP_HIRES_DIAG_DIR': '/runs/prov-dumps'}
LOG = lodtest.MARKER.format('/runs/prov-dumps/1-2') + '\n' + edge.E_MARKER


class Fixture(lodtest.Fixture):
    def setUp(self):
        super().setUp()
        self.tool = edge

    def prov_run(self, images, mode='on', scale='4x', env=None, log=LOG, **kw):
        return self.run_dir('prov', images, mode, scale, env={**NT, **TAINT} if env is None else env, log=log, **kw)

    def masks(self, base=None, mode='on', scale='4x', taints=None):
        images = self.base if base is None else base
        b = self.run_dir('base', images, mode, scale, env=NT, core='base-core')
        p = self.prov_run(images, mode, scale)
        self.sidecars(p, self.region(self.KEYS) if taints is None else taints)
        out = self.root/'mask'
        rc, _, err = self.call('mask', b, p, out)
        self.assertEqual(rc, 0, err)
        return b, out

    def classify(self, cand_images, base_run, mask_dir, mode='on', scale='4x', env=NT):
        lodtest.shutil.rmtree(self.root/'cand', ignore_errors=True)
        cand = self.run_dir('cand', cand_images, mode, scale, env=env, core='cand-core')
        return self.call('classify', base_run, cand, mask_dir)


class Mask(Fixture):
    def test_pack_off_and_pack_on_lanes_get_e_masks(self):
        for mode in ('off', 'on'):
            with self.subTest(mode=mode):
                for name in ('base', 'prov', 'mask'):
                    lodtest.shutil.rmtree(self.root/name, ignore_errors=True)
                _, out = self.masks(mode=mode)
                meta = lodtest.json.loads((out/'mask.json').read_text())
                self.assertEqual((meta['schema'], meta['switch'], meta['env']),
                                 ('edge-mask/2', 'PARALLEL_RDP_HIRES_X=0x600', NT))
                rows = self.report((out/'index.tsv').read_text())
                self.assertEqual({r['mode'] for r in rows.values()}, {mode})
                self.assertEqual({int(r['mask_px']) for r in rows.values()}, {4 * 6})

    def refused(self, why, base_env=NT, prov_env=None, prov_log=LOG, scale='4x', prov=None):
        for name in ('base', 'prov', 'mask'):
            lodtest.shutil.rmtree(self.root/name, ignore_errors=True)
        b = self.run_dir('base', self.base, 'off', scale, env=base_env, core='base-core')
        p = self.prov_run(prov or self.base, 'off', scale, env=prov_env, log=prov_log)
        self.sidecars(p, self.region(self.KEYS))
        rc, _, err = self.call('mask', b, p, self.root/'mask')
        self.assertEqual(rc, 1, err)
        self.assertIn(why, err)
        self.assertFalse((self.root/'mask').exists(), 'a refused mask must write nothing')

    def test_a_class_l_provenance_run_builds_no_e_mask(self):
        self.refused('needs exactly PARALLEL_RDP_HIRES_X=0x600', prov_env={**NT, **TAINT, 'PARALLEL_RDP_HIRES_X': '512'})

    def test_a_core_that_did_not_log_the_e_line_builds_no_mask(self):
        self.refused(f'lacks "{edge.E_MARKER}"', prov_log=lodtest.MARKER.format('/runs/prov-dumps/1-2'))

    def test_a_taint_core_that_marks_the_clamp_alone_builds_no_mask(self):
        # Its masks would leave copy-mode native-line T movers outside class E.
        self.refused('marks the edge clamp only',
                     prov_log=lodtest.MARKER.format('/runs/prov-dumps/1-2') + '\n' + edge.E_MARKER_CLAMP_ONLY)

    def test_a_taint_run_under_another_texrect_option_builds_no_mask(self):
        self.refused('otherwise exactly the base run\'s env', prov_env=dict(TAINT))

    def test_a_taint_run_without_its_dump_directory_builds_no_mask(self):
        self.refused('must carry PARALLEL_RDP_HIRES_DIAG_DIR', prov_env={**NT, 'PARALLEL_RDP_HIRES_X': '0x600'})

    def test_a_base_run_with_other_runner_env_builds_no_mask(self):
        self.refused('runner env other than', base_env={**NT, 'PARALLEL_N64_CPUCORE_OVERRIDE': 'block_jit'})

    def test_no_mask_is_built_for_a_1x_lane(self):
        self.refused('no mask for 1x captures', scale='1x')

    def test_a_taint_run_that_does_not_draw_the_base_builds_no_mask(self):
        self.refused('the taint run does not reproduce 1 base captures',
                     prov=self.changed(self.base, (self.KEYS[1], 0, 0)))


class Classify(Fixture):
    def test_movers_inside_the_mask_are_e_and_one_pixel_outside_blocks(self):
        b, out = self.masks()
        (y0, x0) = REGION[0].start, REGION[1].start
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[0], y0, x0)), b, out)
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.report(stdout)[self.KEYS[0]]['class'], 'E')
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[0], y0, x0), (self.KEYS[0], 0, 0)), b, out)
        self.assertEqual(rc, 2, err)
        row = self.report(stdout)[self.KEYS[0]]
        self.assertEqual((row['class'], row['outside_px'], row['outside_bbox']), ('E-OUTSIDE', '1', '0,0,1,1'))

    def test_any_1x_mover_is_forbidden(self):
        b = self.run_dir('base', self.base, 'off', '1x', env=NT, core='base-core')
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[0], 0, 0)), b, '-', mode='off', scale='1x')
        self.assertEqual(rc, 2, err)
        self.assertEqual(self.report(stdout)[self.KEYS[0]]['class'], 'E-FORBIDDEN')

    def test_without_masks_no_movers_pass_and_any_mover_blocks(self):
        b = self.run_dir('base', self.base, 'off', '4x', core='base-core')
        rc, stdout, err = self.classify(self.base, b, '-', mode='off', env=None)
        self.assertEqual((rc, self.report(stdout)), (0, {}), err)
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[1], 3, 3)), b, '-', mode='off', env=None)
        self.assertEqual(rc, 2, err)
        self.assertEqual(self.report(stdout)[self.KEYS[1]]['class'], 'E-NO-MASK')

    def test_a_class_l_or_clamp_only_mask_directory_is_refused(self):
        b, out = self.masks()
        meta = lodtest.json.loads((out/'mask.json').read_text())
        for schema in ('lod-mask/2', 'edge-mask/1'):
            with self.subTest(schema=schema):
                (out/'mask.json').write_text(lodtest.json.dumps(dict(meta, schema=schema)))
                rc, _, err = self.classify(self.changed(self.base, (self.KEYS[0], 2, 3)), b, out)
                self.assertEqual(rc, 1, err)
                self.assertIn('is not a class E mask directory', err)

    def test_base_and_candidate_under_different_runner_env_are_unclean(self):
        b, out = self.masks()
        rc, _, err = self.classify(self.base, b, out, env={'PARALLEL_RDP_NATIVE_TEXRECT_OVERRIDE': 'enabled'})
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
    """Every subcommand names on stderr edge_classify and the lod_classify it loaded, as they ran."""

    def test_every_subcommand_logs_the_classifier_and_its_lod_classify(self):
        want = {'edge_classify': lodtest.proof_of(TOOL), 'lod_classify': lodtest.proof_of(edge.lod.__file__)}
        b, out = self.masks()
        _, _, err = self.classify(self.base, b, out)
        self.assertEqual(lodtest.load_proof(err), want)
        _, _, err = self.call('bogus')
        self.assertEqual(lodtest.load_proof(err), want)

    def test_the_logged_lod_classify_is_the_one_loaded_not_the_one_beside(self):
        copy = self.root/'elsewhere'/'lod_copy.py'
        copy.parent.mkdir()
        copy.write_bytes(Path(edge.lod.__file__).read_bytes() + b'\n# a copy\n')
        with unittest.mock.patch.dict(os.environ, EDGE_CLASSIFY_LOD=str(copy)):
            tool = load('edge_classify_other_lod', TOOL)
        self.tool = tool
        _, _, err = self.call('bogus')
        self.assertEqual(lodtest.load_proof(err)['lod_classify'], lodtest.proof_of(copy))


if __name__ == '__main__':
    unittest.main()
