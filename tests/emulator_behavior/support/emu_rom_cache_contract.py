#!/usr/bin/env python3
"""The benchmark's shared read-only ROM cache: one extracted file per content sha256, linked into each cell."""
import argparse
import errno
import gzip
import hashlib
import json
import multiprocessing
import os
import stat
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "tools" / "benchmark"))
import rom_cache
import run_benchmark as bench

ROM = b"\x80\x37\x12\x40" + bytes(range(256)) * 64
MEMBER = "nested/Game (USA).z64"


def make_inputs(root, member=MEMBER, payload=ROM):
    """An archive, its ROM map and a state blob, as run_benchmark's inputs."""
    archive = root / "game.zip"
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr(member, payload)
    state_sha = hashlib.sha256(b"state").hexdigest()
    (root / "states").mkdir()
    (root / "states" / (state_sha + ".state.gz")).write_bytes(gzip.compress(b"state"))
    archive_sha = rom_cache.sha256_file(archive)
    rom_map = root / "rom-map.json"
    rom_map.write_text(json.dumps({archive_sha: str(archive)}))
    scene = {"scene": "game", "scenario": "group/anchor.json", "rom_sha256": archive_sha, "state_sha256": state_sha}
    return archive, archive_sha, rom_map, scene


def populate(cache, archive, archive_sha):
    return str(rom_cache.entry_for(Path(cache), Path(archive), archive_sha))


class RomCache(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.archive, self.archive_sha, rom_map, self.scene = make_inputs(self.root)
        self.cache = self.root / "cache"
        self.args = argparse.Namespace(rom=None, rom_map=rom_map, blobs=self.root, rom_cache=self.cache)

    def tearDown(self):
        for path in self.root.rglob("*"):
            if path.is_dir() and not path.is_symlink():
                path.chmod(0o700)
        self.temp.cleanup()

    def prepare(self, name, rom_cache_root):
        self.args.rom_cache = rom_cache_root
        return bench.prepare_scene(self.scene, self.args, self.root / "out" / name / "inputs" / "game")

    def test_two_cells_share_one_read_only_inode(self):
        first, second = self.prepare("cell1", self.cache), self.prepare("cell2", self.cache)
        a, b = first["rom"].stat(), second["rom"].stat()
        self.assertEqual((a.st_dev, a.st_ino), (b.st_dev, b.st_ino))
        self.assertNotEqual(first["rom"], second["rom"])
        entry = rom_cache.entry_for(self.cache, self.archive, self.archive_sha)
        self.assertEqual(entry.stat().st_ino, a.st_ino)
        self.assertEqual(a.st_nlink, 3)   # the cache entry and the two cells
        self.assertEqual(len(list((self.cache / "content").iterdir())), 1)
        self.assertEqual(stat.S_IMODE(a.st_mode), 0o444)
        self.assertEqual(stat.S_IMODE(entry.parent.stat().st_mode), 0o555)
        if os.geteuid() != 0:   # root ignores the mode
            with self.assertRaises(PermissionError):
                first["rom"].open("r+b")

    def test_cached_cell_matches_the_old_private_copy(self):
        # The old staging, kept as --no-rom-cache: same name in the cell, same bytes, same recorded sha.
        old, new = self.prepare("old", None), self.prepare("new", self.cache)
        self.assertEqual(old["rom"].relative_to(self.root / "out" / "old"),
                         new["rom"].relative_to(self.root / "out" / "new"))
        self.assertEqual(new["rom"].name, "Game (USA).z64")
        self.assertEqual(old["rom"].read_bytes(), new["rom"].read_bytes())
        self.assertEqual(old["rom_content_sha256"], hashlib.sha256(ROM).hexdigest())
        self.assertEqual(old["rom_content_sha256"], new["rom_content_sha256"])
        self.assertEqual(old["rom"].stat().st_nlink, 1)

    def test_entry_is_keyed_by_content_and_indexed_by_archive(self):
        entry = rom_cache.entry_for(self.cache, self.archive, self.archive_sha)
        self.assertEqual(entry.parent.name, hashlib.sha256(ROM).hexdigest())
        self.assertEqual((self.cache / "archives" / self.archive_sha).resolve(), entry)
        # A second lookup reads the index and extracts nothing.
        with patch.object(rom_cache, "extract", side_effect=AssertionError("extracted again")):
            self.assertEqual(rom_cache.entry_for(self.cache, self.archive, self.archive_sha), entry)

    def test_concurrent_population_publishes_one_entry(self):
        with multiprocessing.get_context("spawn").Pool(6) as pool:
            entries = pool.starmap(populate, [(self.cache, self.archive, self.archive_sha)] * 12)
        self.assertEqual(len(set(entries)), 1)
        self.assertEqual([p.name for p in (self.cache / "content").iterdir()], [hashlib.sha256(ROM).hexdigest()])
        self.assertEqual(sorted(p.name for p in (self.cache / "archives").iterdir()), [self.archive_sha])

    def test_losing_writer_discards_its_extraction(self):
        # Content another writer published first, under another archive's member name, with no index yet.
        published = self.cache / "content" / hashlib.sha256(ROM).hexdigest()
        published.mkdir(parents=True)
        (published / "Other.z64").write_bytes(ROM)
        entry = rom_cache.entry_for(self.cache, self.archive, self.archive_sha)
        self.assertEqual(entry, published / "Other.z64")
        self.assertEqual(sorted(p.name for p in (self.cache / "content").iterdir()), [published.name])
        # The cell still gets the archive member's name: RetroArch names states and saves after it.
        staged = rom_cache.stage(self.archive, self.archive_sha, self.root, self.cache, log=lambda line: None)
        self.assertEqual((staged.method, staged.path.name), ("hardlink", "Game (USA).z64"))

    def test_cross_filesystem_cell_reads_the_entry_then_copies(self):
        logged = []
        cross = OSError(errno.EXDEV, "Invalid cross-device link")
        with patch.object(rom_cache.os, "link", side_effect=cross):
            staged = rom_cache.stage(self.archive, self.archive_sha, self.root, self.cache, log=logged.append)
        entry = rom_cache.entry_for(self.cache, self.archive, self.archive_sha)
        self.assertEqual((staged.method, staged.path), ("cache-path", entry))
        self.assertEqual(staged.path.name, "Game (USA).z64")
        self.assertIn("cannot link", logged[0])
        # When the entry's name differs from this archive's member, the path cannot stand in for it: copy.
        entry.parent.chmod(0o755)
        entry.rename(entry.with_name("Other.z64"))
        logged.clear()
        with patch.object(rom_cache.os, "link", side_effect=cross):
            staged = rom_cache.stage(self.archive, self.archive_sha, self.root / "states", self.cache,
                                     log=logged.append)
        self.assertEqual((staged.method, staged.path.name), ("copy", "Game (USA).z64"))
        self.assertEqual(staged.path.read_bytes(), ROM)
        self.assertIn("copying", logged[0])

    def test_unusable_cache_falls_back_to_a_private_copy(self):
        blocker = self.root / "not-a-directory"
        blocker.write_text("")
        logged = []
        staged = rom_cache.stage(self.archive, self.archive_sha, self.root, blocker / "cache", log=logged.append)
        self.assertEqual((staged.method, staged.path), ("copy", self.root / "Game (USA).z64"))
        self.assertEqual(staged.content_sha256, hashlib.sha256(ROM).hexdigest())
        self.assertIn("unavailable", logged[0])

    def test_corrupt_entry_is_refused(self):
        entry = rom_cache.entry_for(self.cache, self.archive, self.archive_sha)
        entry.chmod(0o644)
        entry.write_bytes(b"not the rom")
        with self.assertRaisesRegex(ValueError, "does not match its name"):
            rom_cache.stage(self.archive, self.archive_sha, self.root, self.cache, log=lambda line: None)

    def test_unarchived_rom_is_used_in_place(self):
        raw = self.root / "raw.z64"
        raw.write_bytes(ROM)
        staged = rom_cache.stage(raw, rom_cache.sha256_file(raw), self.root / "out", self.cache)
        self.assertEqual((staged.method, staged.path), ("in-place", raw))
        self.assertFalse(self.cache.exists())


if __name__ == "__main__":
    unittest.main()
