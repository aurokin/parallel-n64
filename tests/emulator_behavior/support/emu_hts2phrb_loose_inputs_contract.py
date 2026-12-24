"""Check loose Rice PNG and Glide64 .dat ingestion against GLideNHQ load semantics."""
import contextlib
import gzip
import io
import json
import struct
import subprocess
import sys
import tempfile
import unittest
import unittest.mock
import zlib
from pathlib import Path

from PIL import Image

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'tools'))

from hires_pack_ci4_keys import ALTERNATIVE_KEY_PACKS, ci4_key_hash, mark_ci4_keys  # noqa: E402
import hires_pack_common  # noqa: E402
import hts2phrb  # noqa: E402
from hires_pack_common import parse_glide64_dat, read_entry_blob, resolve_legacy_cache_path  # noqa: E402
from hires_pack_loose_png import (  # noqa: E402
    _apply_rice_alpha_fixup,
    load_rice_texture,
    parse_rice_texture_name,
    scan_loose_png_pack,
)
from hires_pack_known_bad import KNOWN_BAD_IMAGES, image_hash  # noqa: E402

ROM = 'SUPER MARIO 64'


def save(path: Path, mode, size, color):
    path.parent.mkdir(parents=True, exist_ok=True)
    Image.new(mode, size, color).save(path)


def rgba(entry):
    return zlib.decompress(read_entry_blob(None, entry))


def save_ci_bmp(path, bits, pixels, top_down=False, grayscale=False):
    width, height = 3, 2
    palette_count = 1 << bits
    stride = ((width * bits + 31) // 32) * 4
    offset = 54 + palette_count * 4
    rows = [pixels[y * width:(y + 1) * width] for y in range(height)]
    if not top_down:
        rows.reverse()
    data = bytearray()
    for row in rows:
        packed = bytes(row) if bits == 8 else bytes(((row[0] << 4) | row[1], row[2] << 4))
        data.extend(packed + bytes(stride - len(packed)))
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(
        struct.pack('<2sIHHI', b'BM', offset + len(data), 0, 0, offset)
        + struct.pack('<IiiHHIIiiII', 40, width, -height if top_down else height, 1, bits, 0,
                      len(data), 0, 0, palette_count, 0)
        + (b"".join(bytes((i, i, i, 0)) for i in range(palette_count)) if grayscale
           else bytes((55, 66, 77, 0)) * palette_count) + data)


class RiceNameParsing(unittest.TestCase):
    def parse(self, name, ident=ROM):
        return parse_rice_texture_name(name, ident)

    def test_key_and_formatsize_composition(self):
        fields, _ = self.parse(f'{ROM}#1234ABCD#2#1#89ABCDEF_ciByRGBA.png')
        self.assertEqual(fields['checksum64'], 0x89ABCDEF1234ABCD)
        self.assertEqual(fields['formatsize'], 2 | (1 << 8))
        fields, _ = self.parse(f'{ROM}#1234ABCD#0#2_all.png')
        self.assertEqual((fields['checksum64'], fields['formatsize']), (0x1234ABCD, 512))

    def test_wildcards_follow_txhirescache_key_rules(self):
        any_palette, _ = self.parse(f'{ROM}#1234ABCD#2#1#$_ciByRGBA.png')
        self.assertEqual((any_palette['checksum64'], any_palette['wildcard']), (0x1234ABCD, 'palette'))
        any_texture, _ = self.parse(f'{ROM}#$#2#1#89ABCDEF_ciByRGBA.png')
        self.assertEqual((any_texture['checksum64'], any_texture['wildcard']), (0x89ABCDEF, 'texture'))

    def test_accepts_every_glidenhq_suffix_case_insensitively(self):
        for suffix in ('all.png', 'allciByRGBA.png', 'ciByRGBA.png', 'rgb.png', 'rgb.bmp', 'a.png', 'a.bmp',
                       'ALL.PNG', 'cibyrgba.png'):
            fields, reason = self.parse(f'{ROM}#1234ABCD#2#1_{suffix}')
            self.assertIsNotNone(fields, (suffix, reason))
        self.assertIsNotNone(self.parse(f'super mario 64#1234abcd#2#1_all.png')[0])

    def test_rejects_names_glidenhq_would_skip(self):
        cases = {
            f'{ROM}#1234ABC#0#2_all.png': 'not-rice-naming',
            f'{ROM}#1234ABCD#00#2_all.png': 'not-rice-naming',
            f'{ROM}#1234ABCD#0#2_all - Copy.png': 'unsupported-suffix',
            f'{ROM}#1234ABCD#0#2_all.bmp': 'unsupported-suffix',
            f'{ROM}#1234ABCD#0#0#89ABCDEF_ci.bmp': 'invalid-ci-formatsize',
            f'{ROM}#00000000#0#2_all.png': 'zero-crc',
            f'MARIOKART64#1234ABCD#0#2_all.png': 'rom-name-mismatch',
            f'{ROM}#1234ABCD#0#2_all.dds': 'not-png-or-bmp',
            'tex1_32x32_0123456789abcdef_3.png': 'rom-name-mismatch',
        }
        for name, reason in cases.items():
            self.assertEqual(self.parse(name), (None, reason), name)


class RiceAlphaPreparation(unittest.TestCase):
    def test_behavior_spec_vectors(self):
        cases = (
            ((2, 2),
             [(90, 0, 0, 255), (0, 90, 0, 254), (0, 0, 90, 255), (9, 8, 7, 0)],
             [(90, 0, 0, 255), (45, 0, 45, 0), (0, 0, 90, 255), (45, 0, 45, 0)]),
            ((2, 1),
             [(7, 8, 9, 254), (30, 40, 50, 0)],
             [(7, 8, 9, 0), (30, 40, 50, 0)]),
            ((1, 3),
             [(10, 20, 30, 255), (200, 201, 202, 127), (50, 60, 70, 255)],
             [(10, 20, 30, 255), (30, 40, 50, 0), (50, 60, 70, 255)]),
        )
        for size, pixels, expected in cases:
            with self.subTest(size=size):
                data = bytearray(channel for pixel in pixels for channel in pixel)
                _apply_rice_alpha_fixup(data, *size)
                self.assertEqual(data, bytes(channel for pixel in expected for channel in pixel))

    def test_only_alpha_255_is_opaque(self):
        for alpha in range(256):
            with self.subTest(alpha=alpha):
                data = bytearray((7, 80, 209, alpha))
                _apply_rice_alpha_fixup(data, 1, 1)
                self.assertEqual(data, bytes((7, 80, 209, 255 if alpha == 255 else 0)))

    def test_all_eight_neighbors_contribute_with_floor_division(self):
        pixels = [(value + 1, value + 10, value + 30, 255) for value in range(8)]
        pixels.insert(4, (200, 201, 202, 254))
        data = bytearray(channel for pixel in pixels for channel in pixel)
        expected = data[:]
        expected[16:20] = bytes((4, 13, 33, 0))
        _apply_rice_alpha_fixup(data, 3, 3)
        self.assertEqual(data, expected)

    def test_image_edges_do_not_wrap(self):
        data = bytearray((9, 8, 7, 0)) * 8
        data[12:16] = bytes((20, 40, 60, 255))
        expected = data[:]
        for pixel in (2, 6, 7):
            expected[4 * pixel:4 * pixel + 4] = bytes((20, 40, 60, 0))
        _apply_rice_alpha_fixup(data, 4, 2)
        self.assertEqual(data, expected)

    def test_color_does_not_propagate_through_nonopaque_pixels(self):
        data = bytearray((100, 110, 120, 255, 1, 2, 3, 254, 4, 5, 6, 0,
                          7, 8, 9, 128, 10, 11, 12, 1))
        _apply_rice_alpha_fixup(data, 5, 1)
        self.assertEqual(data, bytes((100, 110, 120, 255, 100, 110, 120, 0, 4, 5, 6, 0,
                                      7, 8, 9, 0, 10, 11, 12, 0)))


class LoosePngLoad(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name) / ROM

    def tearDown(self):
        self.tmp.cleanup()

    def scan(self, **kwargs):
        entries, report = scan_loose_png_pack(self.root, workers=1, **kwargs)
        return {(entry['checksum64'], entry['formatsize']): entry for entry in entries}, report

    def test_ci_bmp_indices_survive_conversion(self):
        from hires_pack_common import GL_COLOR_INDEX, GL_COLOR_INDEX8_EXT
        from hires_pack_inspect_binary_package import inspect_binary_package
        for bits, siz, pixels, top_down in ((4, 0, [0, 15, 3, 2, 1, 4], False),
                                            (8, 1, [0, 255, 16, 7, 8, 9], True)):
            save_ci_bmp(self.root / f'{ROM}#11111111#2#{siz}#AABBCCDD_ci.bmp', bits, pixels, top_down)
        entries, _ = self.scan(alpha_mode='rice')
        for siz, pixels in ((0, [0, 15, 3, 2, 1, 4]), (1, [0, 255, 16, 7, 8, 9])):
            entry = entries[(0xAABBCCDD11111111, 2 | (siz << 8))]
            self.assertEqual(rgba(entry), bytes(pixels))
            self.assertEqual(entry['texture_format'], GL_COLOR_INDEX)
            self.assertEqual(entry['format'] & 0x7FFFFFFF, GL_COLOR_INDEX8_EXT)
        output = Path(self.tmp.name) / 'converted'
        subprocess.run([sys.executable, str(REPO / 'tools/hts2phrb.py'), '--cache', str(self.root),
                        '--output-dir', str(output), '--all-families', '--loose-png-workers', '1'],
                       check=True, capture_output=True)
        package_path = output / 'package.phrb'
        package = inspect_binary_package(package_path)
        self.assertEqual(package['version'], 7)
        self.assertEqual(package['record_count'], 2)
        raw = package_path.read_bytes()
        blob_offset = struct.unpack_from('<4s7I', raw)[-1]
        for asset in (asset for record in package['records'] for asset in record['asset_candidates']):
            self.assertEqual(asset['texture_format'], GL_COLOR_INDEX)
            start = blob_offset + asset['rgba_blob_offset']
            data = zlib.decompress(raw[start:start + asset['rgba_blob_size']])
            expected = [0, 15, 3, 2, 1, 4] if asset['legacy_formatsize'] == 2 else [0, 255, 16, 7, 8, 9]
            self.assertEqual(data, bytes(expected))

    def test_ci_bmp_grayscale_preview_keeps_indices(self):
        pixels = [0, 255, 17, 3, 4, 5]
        save_ci_bmp(self.root / f'{ROM}#11111111#2#1_ci.bmp', 8, pixels, grayscale=True)
        entries, report = self.scan()
        self.assertEqual(report['entry_count'], 1)
        self.assertEqual(rgba(entries[(0x11111111, 258)]), bytes(pixels))

    def test_rgb_alpha_pair_takes_alpha_from_red_channel(self):
        save(self.root / f'{ROM}#11111111#0#2_rgb.png', 'RGB', (2, 2), (10, 20, 30))
        save(self.root / f'{ROM}#11111111#0#2_a.png', 'RGB', (2, 2), (77, 5, 5))
        save(self.root / f'{ROM}#22222222#0#2_rgb.png', 'RGBA', (2, 2), (1, 2, 3, 9))
        save(self.root / f'{ROM}#33333333#0#2_a.png', 'L', (2, 2), 50)
        save(self.root / f'{ROM}#44444444#0#2_rgb.png', 'RGB', (2, 2), (1, 2, 3))
        save(self.root / f'{ROM}#44444444#0#2_a.png', 'L', (4, 4), 50)
        entries, report = self.scan()
        self.assertEqual(rgba(entries[(0x11111111, 512)]), bytes((10, 20, 30, 77)) * 4)
        self.assertEqual(rgba(entries[(0x22222222, 512)]), bytes((1, 2, 3, 255)) * 4)
        self.assertNotIn((0x33333333, 512), entries)
        self.assertNotIn((0x44444444, 512), entries)
        self.assertEqual(report['skip_reason_counts'], {
            'alpha-without-rgb': 1,
            'rgb-alpha-pair-member': 1,
            # Each file of a mismatched pair retries the pair load and fails.
            'rgb-alpha-size-mismatch': 2,
        })

    def test_intensity_alpha_and_rice_alpha_mode(self):
        save(self.root / f'{ROM}#11111111#4#1_all.png', 'RGB', (2, 2), (30, 60, 91))
        texel = Image.new('RGBA', (2, 2), (200, 100, 50, 255))
        texel.putpixel((1, 1), (0, 0, 0, 128))
        texel.save(self.root / f'{ROM}#22222222#2#1#AAAAAAAA_ciByRGBA.png')
        full, _ = self.scan()
        self.assertEqual(rgba(full[(0x11111111, 4 | (1 << 8))]), bytes((30, 60, 91, 60)) * 4)
        self.assertEqual(rgba(full[(0xAAAAAAAA22222222, 258)])[12:], bytes((0, 0, 0, 128)))
        rice, _ = self.scan(alpha_mode='rice')
        # Rice mode rounds alpha to 0/255 and fills the hole with the opaque neighbours' average.
        self.assertEqual(rgba(rice[(0xAAAAAAAA22222222, 258)])[12:], bytes((200, 100, 50, 0)))

    def test_rice_alpha_caller_gate(self):
        source = bytes((90, 0, 0, 255, 0, 90, 0, 254, 0, 0, 90, 255, 9, 8, 7, 0))
        prepared = bytes((90, 0, 0, 255, 45, 0, 45, 0, 0, 0, 90, 255, 45, 0, 45, 0))
        path = Path(self.tmp.name) / 'gate.png'
        Image.frombytes('RGBA', (2, 2), source).save(path)
        for mode in ('full', 'rice'):
            for fmt in range(5):
                for siz in range(4):
                    with self.subTest(mode=mode, fmt=fmt, siz=siz):
                        loaded = load_rice_texture({
                            'path': str(path), 'kind': 'all', 'fmt': fmt, 'siz': siz, 'alpha_mode': mode,
                        })
                        self.assertTrue(loaded['ok'])
                        expected = prepared if mode == 'rice' and (fmt == 2 or (fmt, siz) == (0, 2)) else source
                        self.assertEqual(zlib.decompress(loaded['blob']), expected)

    def test_rice_alpha_runs_after_png_or_bmp_pairing(self):
        self.root.mkdir(parents=True)
        for crc, extension in ((0x11111111, 'png'), (0x22222222, 'bmp')):
            stem = self.root / f'{ROM}#{crc:08X}#0#2'
            Image.frombytes('RGB', (2, 2), bytes((90, 0, 0, 0, 90, 0, 0, 0, 90, 9, 8, 7))).save(
                f'{stem}_rgb.{extension}')
            Image.frombytes('RGB', (2, 2), bytes((255, 17, 18, 254, 17, 18, 255, 17, 18, 0, 17, 18))).save(
                f'{stem}_a.{extension}')
        full, _ = self.scan(alpha_mode='full')
        rice, _ = self.scan(alpha_mode='rice')
        for crc in (0x11111111, 0x22222222):
            with self.subTest(crc=crc):
                self.assertEqual(rgba(full[(crc, 512)]),
                                 bytes((90, 0, 0, 255, 0, 90, 0, 254, 0, 0, 90, 255, 9, 8, 7, 0)))
                self.assertEqual(rgba(rice[(crc, 512)]),
                                 bytes((90, 0, 0, 255, 45, 0, 45, 0, 0, 0, 90, 255, 45, 0, 45, 0)))

    def test_first_loadable_file_wins_in_case_insensitive_depth_first_order(self):
        save(self.root / 'a' / f'{ROM}#11111111#0#2_all.png', 'RGB', (2, 2), (1, 1, 1))
        save(self.root / 'B' / f'{ROM}#11111111#0#2_all.png', 'RGB', (2, 2), (2, 2, 2))
        (self.root / 'A0').mkdir(parents=True)
        (self.root / 'A0' / f'{ROM}#22222222#0#2_all.png').write_bytes(b'not a png')
        save(self.root / 'b2' / f'{ROM}#22222222#0#2_all.png', 'RGB', (2, 2), (3, 3, 3))
        save(self.root / '.hidden' / f'{ROM}#33333333#0#2_all.png', 'RGB', (2, 2), (4, 4, 4))
        save(self.root / '~!~off' / f'{ROM}#44444444#0#2_all.png', 'RGB', (2, 2), (5, 5, 5))
        entries, report = self.scan()
        self.assertEqual(sorted(entries), [(0x11111111, 512), (0x22222222, 512)])
        self.assertEqual(entries[(0x11111111, 512)]['source_file'], f'a/{ROM}#11111111#0#2_all.png')
        self.assertEqual(rgba(entries[(0x22222222, 512)])[:4], bytes((3, 3, 3, 255)))
        self.assertEqual(report['skip_reason_counts'], {
            'decode-failed': 1,
            'duplicate-key': 1,
            'hidden-or-skip-prefix': 2,
        })

    def test_parallel_scan_matches_serial_scan(self):
        # Workers finish out of order and spool blobs as they arrive; the
        # entries, blobs and skip report must still follow traversal order.
        for index in range(12):
            save(self.root / f'{ROM}#{index + 1:08X}#0#2_all.png', 'RGB', (2 + index, 3), (index, 2 * index, 3))
        (self.root / 'a').mkdir()
        (self.root / 'a' / f'{ROM}#00000001#0#2_all.png').write_bytes(b'not a png')
        save(self.root / 'b' / f'{ROM}#00000002#0#2_all.png', 'RGB', (2, 2), (9, 9, 9))

        def loaded(workers):
            entries, report = scan_loose_png_pack(self.root, workers=workers)
            located = ('blob_spool', 'data_offset')
            return [({k: v for k, v in entry.items() if k not in located}, rgba(entry)) for entry in entries], report

        serial = loaded(1)
        self.assertEqual(loaded(3), serial)
        self.assertEqual(serial[1]['skip_reason_counts'], {'decode-failed': 1, 'duplicate-key': 1})

    def test_spool_reads_do_not_move_later_blobs(self):
        spool = hires_pack_common.BlobSpool(self.tmp.name)
        first = spool.append(b'first')
        self.assertEqual(spool.read(first, 5), b'first')
        second = spool.append(b'second')
        self.assertEqual((spool.read(second, 6), spool.read(first, 5)), (b'second', b'first'))

    def test_sixteen_bit_gray_keeps_its_transparency_key(self):
        image = Image.new('I;16', (2, 2), 0x12FF)
        image.putpixel((1, 1), 0xABCD)
        self.root.mkdir(parents=True)
        path = self.root / f'{ROM}#11111111#0#2_all.png'
        image.save(path)
        # Distribution Pillow versions read a tRNS chunk in this mode but cannot write one, so add it here.
        key = b'tRNS' + struct.pack('>H', 0xABCD)
        png, end_of_header = path.read_bytes(), 8 + 25  # signature, IHDR
        path.write_bytes(png[:end_of_header] + struct.pack('>I', 2) + key + struct.pack('>I', zlib.crc32(key))
                         + png[end_of_header:])
        entries, _ = self.scan()
        self.assertEqual(rgba(entries[(0x11111111, 512)]), bytes((0x12, 0x12, 0x12, 0xFF)) * 3 + bytes((0xAB, 0xAB, 0xAB, 0)))

    def test_pair_partner_symlink_is_not_followed(self):
        outside = Path(self.tmp.name) / 'outside.png'
        save(outside, 'RGB', (2, 2), (9, 9, 9))
        self.root.mkdir(parents=True)
        (self.root / f'{ROM}#11111111#0#2_rgb.png').symlink_to(outside)
        save(self.root / f'{ROM}#11111111#0#2_a.png', 'L', (2, 2), 50)
        entries, report = self.scan()
        self.assertEqual(entries, {})
        self.assertEqual(report['skip_reason_counts']['symlink-not-followed'], 1)

    def test_renaming_a_nested_texture_changes_the_reuse_fingerprint(self):
        from hts2phrb import fingerprint_path
        save(self.root / 'sub' / f'{ROM}#11111111#0#2_all.png', 'RGB', (2, 2), (1, 1, 1))
        before = fingerprint_path(str(self.root))
        (self.root / 'sub' / f'{ROM}#11111111#0#2_all.png').rename(self.root / 'sub' / f'{ROM}#22222222#0#2_all.png')
        self.assertNotEqual(fingerprint_path(str(self.root)), before)

    def test_same_key_with_different_formatsize_is_kept(self):
        save(self.root / f'{ROM}#11111111#0#2_all.png', 'RGB', (2, 2), (1, 1, 1))
        save(self.root / f'{ROM}#11111111#3#1_all.png', 'RGB', (2, 2), (2, 2, 2))
        entries, _ = self.scan()
        self.assertEqual(sorted(entries), [(0x11111111, 3 | (1 << 8)), (0x11111111, 512)])


def write_glide64_dat(path: Path, config, records):
    with gzip.open(path, 'wb') as fp:
        fp.write(struct.pack('<I', config))
        for checksum64, width, height, gr_format, pixels in records:
            payload = zlib.compress(pixels)
            fp.write(struct.pack('<QiiHiiiiiiBi', checksum64, width, height, gr_format | 0x8000,
                                 0, 0, 0, 0, 0, 0, 1, len(payload)))
            fp.write(payload)


class Glide64DatAndConverter(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_glide64_dat_records_decode_to_rgba8(self):
        dat = self.dir / f'{ROM}_HIRESTEXTURES.dat'
        write_glide64_dat(dat, 0x40820000, [
            (0xAAAAAAAA11111111, 2, 2, 0x12, bytes((30, 20, 10, 40)) * 4),  # ARGB8888 stored as B, G, R, A
            (0x22222222, 2, 2, 0x0D, bytes((90, 7)) * 4),                     # AI88 stored as I, A
            (0x33333333, 2, 2, 0x16, bytes(8)),                               # DXT1: unsupported
        ])
        entries, report = parse_glide64_dat(dat)
        by_key = {entry['checksum64']: entry for entry in entries}
        self.assertEqual(rgba(by_key[0xAAAAAAAA11111111]), bytes((10, 20, 30, 40)) * 4)
        self.assertEqual(rgba(by_key[0x22222222]), bytes((90, 90, 90, 7)) * 4)
        self.assertEqual({entry['formatsize'] for entry in entries}, {0})
        self.assertEqual(report['skip_reason_counts'], {'unsupported-glide-format-0x16': 1})
        memory_cache = self.dir / f'{ROM}_MEMORYCACHE.dat'
        write_glide64_dat(memory_cache, 0x00400000, [])
        with self.assertRaises(ValueError):
            parse_glide64_dat(memory_cache)
        self.assertEqual(resolve_legacy_cache_path(self.dir)['resolved_path'], str(dat))

    def run_hts2phrb(self, cache, out, *extra):
        return subprocess.run(
            [sys.executable, str(REPO / 'tools/hts2phrb.py'), '--cache', str(cache), '--output-dir', str(out),
             '--stdout-format', 'json', *extra],
            capture_output=True, text=True,
        )

    def test_glide64_alpha8_survives_binary_package_conversion(self):
        from hires_pack_inspect_binary_package import inspect_binary_package

        dat = self.dir / f'{ROM}_HIRESTEXTURES.dat'
        pixels = bytes((0, 17, 128, 255))
        expected = b''.join(bytes((value,)) * 4 for value in pixels)
        write_glide64_dat(dat, 0x40820000, [(0xAABBCCDD12345678, 2, 2, 0x02, pixels)])
        entries, source = parse_glide64_dat(dat)
        self.assertEqual(source['record_count'], 1)
        self.assertEqual(source['skipped_count'], 0)
        self.assertEqual(rgba(entries[0]), expected)
        self.assertEqual(entries[0]['formatsize'], 0)

        out = self.dir / 'alpha8'
        result = self.run_hts2phrb(dat, out, '--accept-glide64-pow2-padding')
        self.assertEqual(result.returncode, 0, result.stderr)
        package_path = out / 'package.phrb'
        package = inspect_binary_package(package_path)
        self.assertEqual(package['record_count'], 1)
        candidate, = package['records'][0]['asset_candidates']
        self.assertEqual(candidate['legacy_checksum64'], 'aabbccdd12345678')
        self.assertEqual(candidate['legacy_formatsize'], 0)
        raw = package_path.read_bytes()
        blobs = raw[len(raw) - package['blob_bytes']:]
        start = candidate['rgba_blob_offset']
        blob = blobs[start:start + candidate['rgba_blob_size']]
        self.assertEqual(zlib.decompress(blob), expected)

    def test_hts2phrb_converts_loose_png_directory(self):
        pack = self.dir / 'hires_texture' / ROM
        save(pack / f'{ROM}#11111111#0#2_all.png', 'RGBA', (4, 4), (10, 20, 30, 128))
        save(pack / 'sub' / f'{ROM}#22222222#2#1#AAAABBBB_ciByRGBA.png', 'RGB', (4, 4), (200, 0, 0))
        save(pack / f'{ROM}#11111111#0#2_all - Copy.png', 'RGB', (4, 4), (0, 0, 0))
        out = self.dir / 'out'
        result = self.run_hts2phrb(pack, out)
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads((out / 'hts2phrb-report.json').read_text())
        self.assertEqual(report['resolved_cache_storage'], 'loose-png')
        self.assertEqual(report['source_input_report']['entry_count'], 2)
        self.assertEqual(report['source_input_report']['skip_reason_counts'], {'unsupported-suffix': 1})
        self.assertEqual(report['conversion_outcome'], 'promotable-runtime-package')
        inspected = subprocess.run(
            [sys.executable, str(REPO / 'tools/hires_pack_inspect_binary_package.py'), '--package', str(out / 'package.phrb')],
            capture_output=True, text=True, check=True,
        )
        package = json.loads(inspected.stdout)
        candidates = [candidate for record in package['records'] for candidate in record['asset_candidates']]
        self.assertEqual(
            sorted((candidate['legacy_checksum64'], candidate['legacy_formatsize']) for candidate in candidates),
            [('0000000011111111', 512), ('aaaabbbb22222222', 258)],
        )
        # The blob section ends the file; candidate offsets are relative to it.
        data = (out / 'package.phrb').read_bytes()
        blob_section = data[len(data) - package['blob_bytes']:]
        candidate = next(item for item in candidates if item['legacy_checksum64'] == '0000000011111111')
        blob = blob_section[candidate['rgba_blob_offset']:candidate['rgba_blob_offset'] + candidate['rgba_blob_size']]
        self.assertEqual(zlib.decompress(blob), bytes((10, 20, 30, 128)) * 16)

    def test_ci4_key_kind_marks_every_record_or_none(self):
        pack = self.dir / 'hires_texture' / ROM
        save(pack / f'{ROM}#11111111#0#2_all.png', 'RGBA', (4, 4), (10, 20, 30, 128))
        save(pack / f'{ROM}#22222222#2#0#AAAABBBB_ciByRGBA.png', 'RGB', (4, 4), (200, 0, 0))
        kinds = {}
        for choice in ('auto', 'normal', 'alternative'):
            out = self.dir / choice
            result = self.run_hts2phrb(pack, out, '--ci4-palette-keys', choice)
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads((out / 'hts2phrb-report.json').read_text())['ci4_palette_keys']
            package = json.loads(subprocess.run(
                [sys.executable, str(REPO / 'tools/hires_pack_inspect_binary_package.py'), '--package', str(out / 'package.phrb')],
                capture_output=True, text=True, check=True).stdout)
            kinds[choice] = (report['kind'], report['reason'], {r['alternative_ci4_keys'] for r in package['records']})
        self.assertEqual(kinds, {'auto': ('normal', 'default', {False}), 'normal': ('normal', 'requested', {False}),
                                 'alternative': ('alternative', 'requested', {True})})

    def test_known_ci4_key_pack_is_recognised_by_its_ci4_keys_alone(self):
        def record(*keys):
            return {'asset_candidates': [{'legacy_checksum64': key, 'legacy_formatsize': size} for key, size in keys]}
        first = [record(('aaaabbbb22222222', 2), ('0000000011111111', 512)), record(('0000000133333333', 2))]
        # The same CI4 keys in another order, one of them twice, among other textures.
        second = [record(('0000000133333333', 2)), record(('aaaabbbb22222222', 2), ('0000000133333333', 2), ('44444444', 258))]
        self.assertEqual(ci4_key_hash(first), ci4_key_hash(second))
        with unittest.mock.patch.dict(ALTERNATIVE_KEY_PACKS, {ci4_key_hash(first): 'a pack'}):
            self.assertEqual(mark_ci4_keys(second), {'kind': 'alternative', 'reason': 'known pack: a pack'})
            self.assertEqual({r['record_flags'] for r in second}, {2})
            self.assertEqual(mark_ci4_keys(second, 'normal')['kind'], 'normal')
            self.assertEqual({r['record_flags'] for r in second}, {0})
            self.assertEqual(mark_ci4_keys([record(('0000000133333333', 2))])['kind'], 'normal')

    def test_known_bad_image_is_left_out_by_key_and_picture_together(self):
        bad, good = bytes((217, 160, 65, 255)) * 16, bytes((66, 124, 195, 255)) * 16

        def convert(name, picture, *extra):
            pack, out = self.dir / name / ROM, self.dir / f'{name}-out'
            pack.mkdir(parents=True)
            for crc, pixels in (('11111111', picture), ('22222222', bad)):
                Image.frombytes('RGBA', (4, 4), pixels).save(pack / f'{ROM}#{crc}#0#2_all.png')
            argv = ['hts2phrb.py', '--cache', str(pack), '--output-dir', str(out), '--all-families', *extra]
            log = io.StringIO()
            with unittest.mock.patch.dict(KNOWN_BAD_IMAGES, {(0x11111111, image_hash(4, 4, bad)): 'wrong level'}), \
                    unittest.mock.patch.object(sys, 'argv', argv), \
                    unittest.mock.patch.object(hires_pack_common, '_BLOB_SPOOL_DIR', None), \
                    contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(log):
                hts2phrb.main()
            report = json.loads((out / 'hts2phrb-report.json').read_text())
            return (report['binary_package']['record_count'], [item['checksum64'] for item in report['known_bad_images_left_out']],
                    'wrong level' in log.getvalue())

        self.assertEqual(convert('shipped', bad), (1, ['0000000011111111'], True))
        self.assertEqual(convert('corrected', good), (2, [], False))
        self.assertEqual(convert('kept', bad, '--keep-known-bad-images'), (2, [], False))

    def test_hts2phrb_requires_opt_in_for_glide64_dat(self):
        dat = self.dir / f'{ROM}_HIRESTEXTURES.dat'
        write_glide64_dat(dat, 0x40820000, [(0x11111111, 2, 2, 0x12, bytes((1, 2, 3, 4)) * 4)])
        refused = self.run_hts2phrb(dat, self.dir / 'refused')
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn('--accept-glide64-pow2-padding', refused.stderr)
        accepted = self.run_hts2phrb(dat, self.dir / 'accepted', '--accept-glide64-pow2-padding')
        self.assertEqual(accepted.returncode, 0, accepted.stderr)
        report = json.loads((self.dir / 'accepted' / 'hts2phrb-report.json').read_text())
        self.assertEqual(report['source_input_report']['entry_count'], 1)


if __name__ == '__main__':
    unittest.main()
