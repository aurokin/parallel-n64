"""One read-only extracted ROM per content sha256 per host, shared by benchmark cells.

Every benchmark process pair (a "cell") used to stream its own copy of the ROM
out of the mapped archive into its output directory, so a long fps run left one
8-64 MB copy per cell. This cache extracts each archive once and gives every
cell a hard link to the same read-only file; the cell keeps the archive
member's basename, so RetroArch's state and save names are unchanged.

Layout under the cache root:

    content/<sha256>/<name>    the extracted ROM (0444) in a 0555 directory;
                               <sha256> is the hash of the extracted bytes
    content/.extract-*         extractions in progress
    archives/<archive sha256>  symlink to ../content/<sha256>/<name>

Population takes no lock. Each writer extracts and hashes into its own
content/.extract-* directory, makes it read-only, and renames it onto
content/<sha256> (the same parent, so the read-only directory may move).
rename(2) refuses to replace a non-empty directory, so the first writer wins
and a later one discards its copy and uses the winner's. A writer killed
mid-extraction leaves a .extract-* directory that nothing reads. The archive
index is a symlink swapped in with rename(2); every writer writes the same
target for an archive.
Entries are never modified after publication; removing the cache needs
`chmod -R u+w` first, and is safe whenever no run is starting a cell.
"""
from __future__ import annotations

import hashlib
import os
import shutil
import tempfile
import uuid
import zipfile
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

ROM_SUFFIXES = (".z64", ".n64", ".v64")


@dataclass(frozen=True)
class Staged:
    """The ROM a cell runs and how it got there.

    method: "in-place" (an unarchived ROM, used where it is), "hardlink" (a link
    in the cell to the cache entry), "cache-path" (the read-only cache entry
    itself, when the cell cannot link to it) or "copy" (a private extraction or
    copy in the cell, the old staging).
    """
    path: Path
    content_sha256: str
    method: str


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def default_root(environ=os.environ) -> Path:
    """PARALLELISH_ROM_CACHE, else the user's XDG cache directory."""
    if environ.get("PARALLELISH_ROM_CACHE"):
        return Path(environ["PARALLELISH_ROM_CACHE"])
    base = environ.get("XDG_CACHE_HOME") or str(Path.home() / ".cache")
    return Path(base) / "paralleish" / "rom-cache"


def archive_member(archive: zipfile.ZipFile) -> str:
    members = [m for m in archive.namelist() if m.lower().endswith(ROM_SUFFIXES)]
    if len(members) != 1:
        raise ValueError(f"ROM archive must contain exactly one ROM: {archive.filename}")
    return members[0]


def extract(archive_path: Path, directory: Path) -> tuple[Path, str]:
    """Stream the archive's ROM into a new file in `directory`; return it and its sha256."""
    with zipfile.ZipFile(archive_path) as archive:
        member = archive_member(archive)
        target = directory / Path(member).name
        digest = hashlib.sha256()
        with archive.open(member) as source, target.open("xb") as out:
            for chunk in iter(lambda: source.read(1 << 20), b""):
                digest.update(chunk)
                out.write(chunk)
    return target, digest.hexdigest()


def _discard(directory: Path) -> None:
    """Remove an unpublished extraction, read-only or not."""
    for path in (directory, *directory.iterdir()):
        path.chmod(0o700 if path.is_dir() else 0o600)
    shutil.rmtree(directory)


def _publish_index(cache: Path, archive_sha256: str, entry: Path) -> None:
    index = cache / "archives" / archive_sha256
    staging = index.with_name(f".{archive_sha256}.{uuid.uuid4().hex}")
    os.symlink(os.path.relpath(entry, index.parent), staging)
    os.replace(staging, index)


def entry_for(cache: Path, archive_path: Path, archive_sha256: str) -> Path:
    """The read-only cache file for an archive whose sha256 the caller has verified.

    Extracts and publishes it on first use. The entry's directory name is the
    sha256 of its bytes; the caller still hashes the entry before trusting it.
    """
    content = cache / "content"
    index = cache / "archives" / archive_sha256
    if index.is_file():
        entry = index.resolve(strict=True)
        if entry.parent.parent == content.resolve():
            return entry
    for folder in ("content", "archives"):
        (cache / folder).mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=".extract-", dir=content))
    try:
        rom, sha = extract(archive_path, work)
        rom.chmod(0o444)
        work.chmod(0o555)
        published = content / sha
        try:
            os.rename(work, published)
            work = None
        except OSError:
            # Another writer (or an earlier run) published this content first.
            if not published.is_dir():
                raise
        entry = published / rom.name
        if not entry.is_file():
            # The same bytes were first published under another archive's member name.
            entry = next(p for p in published.iterdir() if p.is_file())
    finally:
        if work is not None:
            _discard(work)
    _publish_index(cache, archive_sha256, entry)
    return entry


def stage(rom: Path, rom_sha256: str, cell: Path, cache: Path | None,
          log: Callable[[str], None] = print) -> Staged:
    """The ROM a cell in directory `cell` runs, for the verified source `rom`.

    An unarchived ROM is used in place. An archive's ROM comes from `cache`
    (a hard link named after the archive member; else, across filesystems, the
    read-only entry itself; else a private copy). With `cache` None, or when the
    cache cannot be populated, the ROM is extracted privately into `cell`.
    Every fallback is logged.
    """
    if not zipfile.is_zipfile(rom):
        return Staged(rom, sha256_file(rom), "in-place")
    with zipfile.ZipFile(rom) as archive:
        name = Path(archive_member(archive)).name
    if cache is None:
        target, sha = extract(rom, cell)
        return Staged(target, sha, "copy")
    try:
        entry = entry_for(cache, rom, rom_sha256)
    except OSError as error:
        log(f"[rom-cache] cache {cache} unavailable ({error}); extracting a private copy into {cell}")
        target, sha = extract(rom, cell)
        return Staged(target, sha, "copy")
    sha = sha256_file(entry)
    if sha != entry.parent.name:
        raise ValueError(f"ROM cache entry {entry} does not match its name (sha256 {sha}); "
                         "remove its directory (chmod u+w first) and rerun")
    target = cell / name
    try:
        os.link(entry, target)
        return Staged(target, sha, "hardlink")
    except OSError as error:
        if entry.name == name:
            log(f"[rom-cache] cannot link {entry} into {cell} ({error}); the cell reads the read-only entry")
            return Staged(entry, sha, "cache-path")
        log(f"[rom-cache] cannot link {entry} into {cell} ({error}); copying it")
        shutil.copyfile(entry, target)
        return Staged(target, sha, "copy")
