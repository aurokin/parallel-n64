"""nspan_classify.py must
- build class G masks only from a taint run of one core that draws every candidate capture byte for byte, ran with
  exactly PARALLEL_RDP_HIRES_X=0x1200, its dump directory and the candidate run's own env, and logged both the
  provenance line and the G line; only for lanes above 1x, with the pack off or on;
- explain a mover (class G) only when every differing pixel lies inside its candidate capture's G mask; one pixel
  outside blocks, and so does a mask over more than a tenth of the capture;
- fail any 1x mover, and with MASK_DIR - fail every mover, so 1x pairs pass only with none;
- refuse another class's mask directory, masks made for the base's captures, and base and candidate runs with
  different runner env;
- sample tainted movers, and only those, for the hand-read.

Sidecars (dump decoding, VI mapping) are lod_classify's and tested by test_lod_classify.

uv run --with numpy --with pillow python3 -m unittest test_nspan_classify   (from this directory; a few seconds)

NSPAN_CLASSIFY_UNDER_TEST names the tool (default nspan_classify.py beside this file); the class L test module
(its run-directory fixture) is found beside lod_classify, as nspan_classify finds it.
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
TOOL = Path(os.environ.get('NSPAN_CLASSIFY_UNDER_TEST') or HERE/'nspan_classify.py')


def load(name, path):
    loader = SourceFileLoader(name, str(path))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
    loader.exec_module(module)
    return module


nspan = load('nspan_classify_under_test', TOOL)
_lod_dir = Path(nspan.lod.__file__).resolve().parent
lodtest = load('test_lod_classify_fixture', next(p for p in (_lod_dir/'test_lod_classify.py.new',
                                                             _lod_dir/'test_lod_classify.py') if p.is_file()))
H, W, REGION = lodtest.H, lodtest.W, lodtest.REGION

P_LOG = ('paraLLEl-RDP rrect diag: replaced rectangle footprint clamp taint (mask bit P; rendering without the '
         'replaced-rectangle clamp)')
NT = {'PARALLEL_RDP_NATIVE_TEXRECT_OVERRIDE': 'enabled'}
TAINT = {'PARALLEL_RDP_HIRES_X': '0x1200', 'PARALLEL_RDP_HIRES_DIAG_DIR': '/runs/prov-dumps'}
LOG = lodtest.MARKER.format('/runs/prov-dumps/1-2') + '\n' + nspan.G_MARKER


class Fixture(lodtest.Fixture):
    def setUp(self):
        super().setUp()
        self.tool = nspan

    def prov_run(self, images, mode='on', scale='4x', env=None, log=LOG, **kw):
        return self.run_dir('prov', images, mode, scale, env={**NT, **TAINT} if env is None else env, log=log, **kw)

    def masks(self, mode='on', scale='4x', taints=None, refused=()):
        """The candidate run (the fixture's images) and its masks."""
        c = self.run_dir('cand', self.base, mode, scale, env=NT, core='cand-core')
        p = self.prov_run(self.base, mode, scale)
        self.sidecars(p, self.region(self.KEYS) if taints is None else taints)
        self.refuse(p, refused)
        out = self.root/'mask'
        rc, _, err = self.call('mask', c, p, out)
        self.assertEqual(rc, 0, err)
        return c, out

    def classify(self, base_images, cand_run, mask_dir, mode='on', scale='4x', env=NT):
        lodtest.shutil.rmtree(self.root/'base', ignore_errors=True)
        base = self.run_dir('base', base_images, mode, scale, env=env, core='base-core')
        return self.call('classify', base, cand_run, mask_dir)


class Mask(Fixture):
    def test_lanes_above_1x_get_g_masks_with_the_pack_off_and_on(self):
        for mode, scale in (('off', '2x'), ('off', '4x'), ('on', '4x')):
            with self.subTest(mode=mode, scale=scale):
                for name in ('cand', 'prov', 'mask'):
                    lodtest.shutil.rmtree(self.root/name, ignore_errors=True)
                _, out = self.masks(mode, scale)
                meta = lodtest.json.loads((out/'mask.json').read_text())
                self.assertEqual((meta['schema'], meta['switch'], meta['env']),
                                 ('nspan-mask/1', 'PARALLEL_RDP_HIRES_X=0x1200', NT))
                rows = self.report((out/'index.tsv').read_text())
                self.assertEqual({(r['mode'], r['scale']) for r in rows.values()}, {(mode, scale)})
                self.assertEqual({int(r['mask_px']) for r in rows.values()}, {4 * 6})

    def refused(self, why, cand_env=NT, prov_env=None, prov_log=LOG, mode='on', scale='4x', prov=None):
        for name in ('cand', 'prov', 'mask'):
            lodtest.shutil.rmtree(self.root/name, ignore_errors=True)
        c = self.run_dir('cand', self.base, mode, scale, env=cand_env, core='cand-core')
        p = self.prov_run(prov or self.base, mode, scale, env=prov_env, log=prov_log)
        self.sidecars(p, self.region(self.KEYS))
        rc, _, err = self.call('mask', c, p, self.root/'mask')
        self.assertEqual(rc, 1, err)
        self.assertIn(why, err)
        self.assertFalse((self.root/'mask').exists(), 'a refused mask must write nothing')

    def test_another_class_s_taint_run_builds_no_g_mask(self):
        for switch in ('512', '0x600', '0xa00'):
            with self.subTest(switch=switch):
                self.refused('needs exactly PARALLEL_RDP_HIRES_X=0x1200',
                             prov_env={**NT, **TAINT, 'PARALLEL_RDP_HIRES_X': switch})

    def test_a_core_that_did_not_log_the_g_line_builds_no_mask(self):
        self.refused(f'lacks "{nspan.G_MARKER}"', prov_log=lodtest.MARKER.format('/runs/prov-dumps/1-2') + '\n' + P_LOG)

    def test_a_taint_run_under_another_texrect_option_builds_no_mask(self):
        self.refused('otherwise exactly the candidate run\'s env', prov_env=dict(TAINT))

    def test_a_taint_run_without_its_dump_directory_builds_no_mask(self):
        self.refused('must carry PARALLEL_RDP_HIRES_DIAG_DIR', prov_env={**NT, 'PARALLEL_RDP_HIRES_X': '0x1200'})

    def test_a_candidate_run_with_other_runner_env_builds_no_mask(self):
        self.refused('runner env other than', cand_env={**NT, 'PARALLEL_N64_CPUCORE_OVERRIDE': 'block_jit'})

    def test_no_mask_is_built_for_a_1x_lane(self):
        self.refused('no mask for 1x captures', scale='1x')

    def test_a_taint_run_that_does_not_draw_the_candidate_builds_no_mask(self):
        self.refused('the taint run does not reproduce 1 candidate captures',
                     prov=self.changed(self.base, (self.KEYS[1], 0, 0)))


class Classify(Fixture):
    def test_movers_inside_the_mask_are_g_and_one_pixel_outside_blocks(self):
        (y0, x0) = REGION[0].start, REGION[1].start
        taint = np.zeros((H, W), bool)   # REGION alone is more than a tenth of these small captures
        taint[y0, REGION[1]] = True
        c, out = self.masks(taints={key: taint for key in self.KEYS})
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[0], y0, x0)), c, out)
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.report(stdout)[self.KEYS[0]]['class'], 'G')
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[0], y0, x0), (self.KEYS[0], 0, 0)), c, out)
        self.assertEqual(rc, 2, err)
        row = self.report(stdout)[self.KEYS[0]]
        self.assertEqual((row['class'], row['outside_px'], row['outside_bbox']), ('G-OUTSIDE', '1', '0,0,1,1'))

    def test_a_capture_sidecars_refused_gets_a_refused_row_and_a_mover_there_is_g_no_mask(self):
        c, out = self.masks(refused={self.KEYS[1]})
        meta = lodtest.json.loads((out/'mask.json').read_text())
        self.assertEqual([r['capture'] for r in meta['refused']], [f'{self.KEYS[1][0]}@{self.KEYS[1][1]}'])
        self.assertEqual(self.report((out/'index.tsv').read_text())[self.KEYS[1]]['mask'], 'refused')
        (y0, x0) = REGION[0].start, REGION[1].start
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[1], y0, x0)), c, out)
        self.assertEqual(rc, 2, err)
        row = self.report(stdout)[self.KEYS[1]]
        self.assertEqual((row['class'], row['reason']), ('G-NO-MASK', nspan.lod.REFUSED_PROBLEM))

    def test_a_mask_over_more_than_a_tenth_of_the_capture_decides_nothing(self):
        for rows, want in ((H // 10, 'G'), (H // 10 + 1, 'G-WIDE')):
            with self.subTest(rows=rows):
                for name in ('cand', 'prov', 'mask'):
                    lodtest.shutil.rmtree(self.root/name, ignore_errors=True)
                taint = np.zeros((H, W), bool)
                taint[:rows] = True
                c, out = self.masks(taints={key: taint for key in self.KEYS})
                _, stdout, err = self.classify(self.changed(self.base, (self.KEYS[0], 0, 0)), c, out)
                self.assertEqual(self.report(stdout)[self.KEYS[0]]['class'], want, err)

    def test_any_1x_mover_is_forbidden(self):
        c = self.run_dir('cand', self.base, 'on', '1x', env=NT, core='cand-core')
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[0], 0, 0)), c, '-', scale='1x')
        self.assertEqual(rc, 2, err)
        self.assertEqual(self.report(stdout)[self.KEYS[0]]['class'], 'G-FORBIDDEN')

    def test_without_masks_no_movers_pass_and_any_mover_blocks(self):
        c = self.run_dir('cand', self.base, 'on', '4x', core='cand-core')
        rc, stdout, err = self.classify(self.base, c, '-', env=None)
        self.assertEqual((rc, self.report(stdout)), (0, {}), err)
        rc, stdout, err = self.classify(self.changed(self.base, (self.KEYS[1], 3, 3)), c, '-', env=None)
        self.assertEqual(rc, 2, err)
        self.assertEqual(self.report(stdout)[self.KEYS[1]]['class'], 'G-NO-MASK')

    def test_another_class_s_mask_directory_is_refused(self):
        c, out = self.masks()
        meta = lodtest.json.loads((out/'mask.json').read_text())
        for schema in ('lod-mask/2', 'edge-mask/2', 'rrect-mask/1'):
            with self.subTest(schema=schema):
                (out/'mask.json').write_text(lodtest.json.dumps(dict(meta, schema=schema)))
                rc, _, err = self.classify(self.changed(self.base, (self.KEYS[0], 2, 3)), c, out)
                self.assertEqual(rc, 1, err)
                self.assertIn('is not a class G mask directory', err)

    def test_masks_made_for_the_base_s_captures_explain_nothing(self):
        moved = self.changed(self.base, (self.KEYS[0], REGION[0].start, REGION[1].start))
        c, out = self.masks()
        base = self.run_dir('base', moved, env=NT, core='base-core')
        rc, stdout, err = self.call('classify', c, base, out)
        self.assertEqual(rc, 2, err)
        row = self.report(stdout)[self.KEYS[0]]
        self.assertEqual((row['class'], row['reason']),
                         ('G-NO-MASK', 'the mask was made against another candidate capture'))

    def test_base_and_candidate_under_different_runner_env_are_unclean(self):
        c, out = self.masks()
        rc, _, err = self.classify(self.base, c, out, env={'PARALLEL_RDP_NATIVE_TEXRECT_OVERRIDE': 'disabled'})
        self.assertEqual(rc, 1, err)
        self.assertIn('different runner env', err)


class Sample(Fixture):
    def test_the_hand_read_set_is_crops_of_tainted_movers_only(self):
        c, out = self.masks(taints=self.region({self.KEYS[0]}))
        base = self.run_dir('base', self.changed(self.base, (self.KEYS[0], 2, 3), (self.KEYS[1], 2, 3)), env=NT,
                            core='base-core')
        rc, _, err = self.call('sample', base, c, out, self.root/'sample')
        self.assertEqual(rc, 0, err)
        rows = (self.root/'sample'/'index.tsv').read_text().splitlines()[1:]
        self.assertEqual([r.split('\t')[0] for r in rows], [self.KEYS[0][0]])
        crop = np.asarray(Image.open(self.root/'sample'/rows[0].split('\t')[2]))
        self.assertEqual(crop.shape[:2], (H * 4, (3 * W + 4) * 4))


class LoadProof(Fixture):
    """Every subcommand names on stderr nspan_classify and the lod_classify it loaded, as they ran."""

    def test_every_subcommand_logs_the_classifier_and_its_lod_classify(self):
        want = {'nspan_classify': lodtest.proof_of(TOOL), 'lod_classify': lodtest.proof_of(nspan.lod.__file__)}
        c, out = self.masks()
        _, _, err = self.classify(self.base, c, out)
        self.assertEqual(lodtest.load_proof(err), want)
        _, _, err = self.call('bogus')
        self.assertEqual(lodtest.load_proof(err), want)

    def test_the_logged_lod_classify_is_the_one_loaded_not_the_one_beside(self):
        copy = self.root/'elsewhere'/'lod_copy.py'
        copy.parent.mkdir()
        copy.write_bytes(Path(nspan.lod.__file__).read_bytes() + b'\n# a copy\n')
        with unittest.mock.patch.dict(os.environ, NSPAN_CLASSIFY_LOD=str(copy)):
            tool = load('nspan_classify_other_lod', TOOL)
        self.tool = tool
        _, _, err = self.call('bogus')
        self.assertEqual(lodtest.load_proof(err)['lod_classify'], lodtest.proof_of(copy))


if __name__ == '__main__':
    unittest.main()
