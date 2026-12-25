#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import gzip
import hashlib
import json
import os
import re
import struct
import sys
import tempfile
import zlib
from collections import Counter
from pathlib import Path

TXCACHE_FORMAT_VERSION = 0x08000000
REPO_ROOT = Path(__file__).resolve().parent.parent
LEGACY_CACHE_SUFFIXES = (".htc", ".hts", ".dat")
LEGACY_CACHE_SUFFIX_PRIORITY = {".htc": 0, ".hts": 1, ".dat": 2}
GLIDE64_DAT_STORAGE = "glide64-dat"
LOOSE_PNG_STORAGE = "loose-png"
JABO_STORAGE = "jabo-md5"
LEGACY_CACHE_ARCHIVAL_MARKERS = (".pre-", ".bak", ".old", ".orig", ".disabled")
FIELD_RE = re.compile(r"(\w+)=([^\s]+)")
PROVENANCE_LINE_RE = re.compile(
    r"Hi-res keying provenance: "
    r"outcome=(?P<outcome>\w+) "
    r"source_class=(?P<source_class>[\w-]+) "
    r"provenance_class=(?P<provenance_class>[\w-]+) "
    r"mode=(?P<mode>\w+) "
    r"addr=0x(?P<addr>[0-9a-f]+) "
    r"tile=(?P<tile>\d+) "
    r"fmt=(?P<fmt>\d+) "
    r"siz=(?P<siz>\d+) "
    r"pal=(?P<pal>\d+) "
    r"wh=(?P<width>\d+)x(?P<height>\d+) "
    r"key=(?P<key>[0-9a-f]+) "
    r"pcrc=(?P<pcrc>[0-9a-f]+) "
    r"fs=(?P<formatsize>\d+) "
    r"upload=(?P<upload>\w+) "
    r"cycle=(?P<cycle>[\w-]+) "
    r"copy=(?P<copy>\d+) "
    r"tlut=(?P<tlut>\d+) "
    r"tlut_type=(?P<tlut_type>\d+) "
    r"framebuffer=(?P<framebuffer>\d+) "
    r"color_fb=(?P<color_fb>\d+) "
    r"depth_fb=(?P<depth_fb>\d+) "
    r"tmem=0x(?P<tmem>[0-9a-f]+) "
    r"line=(?P<line>\d+) "
    r"key_xy=(?P<key_x>\d+)x(?P<key_y>\d+)",
    re.IGNORECASE,
)


def _legacy_cache_archival_rank(cache_path: Path):
    name = cache_path.name.lower()
    return 1 if any(marker in name for marker in LEGACY_CACHE_ARCHIVAL_MARKERS) else 0


def _legacy_cache_sort_key(cache_path: Path):
    suffix_priority = LEGACY_CACHE_SUFFIX_PRIORITY.get(cache_path.suffix.lower(), len(LEGACY_CACHE_SUFFIX_PRIORITY))
    return (
        _legacy_cache_archival_rank(cache_path),
        suffix_priority,
        len(cache_path.name),
        cache_path.name.lower(),
    )


def resolve_legacy_cache_path(cache_input_path: Path):
    if cache_input_path.is_file():
        if cache_input_path.stem.upper().endswith("_MEMORYCACHE"):
            raise ValueError("This is GLideN64's texture-enhancement cache, not a hi-res pack. There is nothing to convert.")
        if cache_input_path.suffix.lower() not in LEGACY_CACHE_SUFFIXES:
            raise ValueError(f"Unsupported cache format: {cache_input_path}")
        return {
            "input_path": str(cache_input_path),
            "input_kind": "file",
            "resolved_path": str(cache_input_path),
            "resolved_storage": cache_input_path.suffix.lower().lstrip("."),
            "selection_reason": "direct-file",
            "candidate_count": 1,
            "candidate_paths": [str(cache_input_path)],
        }

    if cache_input_path.is_dir():
        candidates = sorted(
            (
                path
                for path in cache_input_path.iterdir()
                if path.is_file()
                and path.suffix.lower() in LEGACY_CACHE_SUFFIXES
                and not path.stem.upper().endswith("_MEMORYCACHE")
            ),
            key=_legacy_cache_sort_key,
        )
        if not candidates:
            storage = _classify_loose_directory(cache_input_path)
            if storage is not None:
                return {
                    "input_path": str(cache_input_path),
                    "input_kind": "directory",
                    "resolved_path": str(cache_input_path),
                    "resolved_storage": storage,
                    "selection_reason": "jabo-directory" if storage == JABO_STORAGE else "loose-png-directory",
                    "candidate_count": 1,
                    "candidate_paths": [str(cache_input_path)],
                }
            if any(path.is_file() and path.stem.upper().endswith("_MEMORYCACHE")
                   for path in cache_input_path.iterdir()):
                raise ValueError("This is GLideN64's texture-enhancement cache, not a hi-res pack. There is nothing to convert.")
            from hires_pack_loose_png import iter_pack_files, port_specific_summary

            port_note = port_specific_summary(rel for rel, skipped in iter_pack_files(cache_input_path) if not skipped)
            if port_note:
                raise ValueError(port_note)
            raise ValueError(
                f"No .hts/.htc/.dat cache files, loose PNG textures or Jabo textures found in directory: {cache_input_path}"
            )

        resolved_path = candidates[0]
        return {
            "input_path": str(cache_input_path),
            "input_kind": "directory",
            "resolved_path": str(resolved_path),
            "resolved_storage": resolved_path.suffix.lower().lstrip("."),
            "selection_reason": "directory-singleton" if len(candidates) == 1 else "directory-ranked-current-first",
            "candidate_count": len(candidates),
            "candidate_paths": [str(path) for path in candidates],
        }

    raise ValueError(f"Legacy cache input does not exist or is not supported: {cache_input_path}")


HTS_RECORD_HEADER = struct.Struct("<IIIHHB")


def damaged_cache_error(cache_path: Path):
    """The refusal for a cache that ends early or is something else: a partial package would hide what is missing."""
    if Path(cache_path).stat().st_size == 0:
        return ValueError(f"{cache_path} is empty. Extract the pack again.")
    return ValueError(f"{cache_path} is incomplete or not a texture pack. Download or extract it again.")


def parse_hts_entries(cache_path: Path):
    """Index a GLideNHQ .hts cache without loading its blobs.

    Only the header, the storage index and each record header are read;
    entries carry `data_offset` so read_entry_blob() can fetch one blob at a
    time. Peak memory therefore follows the entry count, not the cache size.
    """
    file_size = cache_path.stat().st_size
    if file_size < 16:
        raise damaged_cache_error(cache_path)

    with cache_path.open("rb") as fp:
        header = fp.read(16)
        version = struct.unpack_from("<i", header, 0)[0]
        if version == TXCACHE_FORMAT_VERSION:
            storage_pos = struct.unpack_from("<q", header, 8)[0]
            old_version = False
        else:
            storage_pos = struct.unpack_from("<q", header, 4)[0]
            old_version = True

        if storage_pos <= 0 or storage_pos + 4 > file_size:
            raise damaged_cache_error(cache_path)

        fp.seek(storage_pos)
        storage_size = struct.unpack("<i", fp.read(4))[0]
        if storage_size <= 0 or storage_size > (file_size - storage_pos - 4) // 16:
            raise damaged_cache_error(cache_path)
        index = fp.read(storage_size * 16)
        # The size word is followed by the format size in new-version records.
        record_header_size = HTS_RECORD_HEADER.size + (2 if not old_version else 0) + 4
        entries = []

        for checksum64, packed in struct.iter_unpack("<Qq", index):
            record_offset = packed & 0x0000FFFFFFFFFFFF
            formatsize = (packed >> 48) & 0xFFFF
            if record_offset + record_header_size > file_size:
                continue

            fp.seek(record_offset)
            record_header = fp.read(record_header_size)
            width, height, fmt, texture_format, pixel_type, is_hires = HTS_RECORD_HEADER.unpack_from(record_header, 0)
            pos = HTS_RECORD_HEADER.size
            if not old_version:
                record_formatsize = struct.unpack_from("<H", record_header, pos)[0]
                pos += 2
                if formatsize == 0:
                    formatsize = record_formatsize
            data_size = struct.unpack_from("<I", record_header, pos)[0]
            if record_offset + record_header_size + data_size > file_size:
                continue

            entries.append(
                {
                    "checksum64": checksum64,
                    "palette_crc": (checksum64 >> 32) & 0xFFFFFFFF,
                    "texture_crc": checksum64 & 0xFFFFFFFF,
                    "formatsize": formatsize,
                    "width": width,
                    "height": height,
                    "format": fmt,
                    "texture_format": texture_format,
                    "pixel_type": pixel_type,
                    "is_hires": bool(is_hires),
                    "data_size": data_size,
                    "data_offset": record_offset + pos + 4,
                    "source_path": str(cache_path),
                    "storage": "hts",
                    "inline_blob": False,
                }
            )

    if not entries:
        raise damaged_cache_error(cache_path)
    return entries


def parse_htc_entries(cache_path: Path, spool=None):
    """Read a gzip .htc cache, moving each payload to `spool` so entries hold offsets, not bytes."""
    try:
        entries = _read_htc_entries(cache_path, spool if spool is not None else BlobSpool())
    except (EOFError, zlib.error, gzip.BadGzipFile, struct.error) as exc:
        raise damaged_cache_error(cache_path) from exc
    if not entries:
        raise damaged_cache_error(cache_path)
    return entries


def _read_htc_entries(cache_path: Path, spool):
    entries = []
    with gzip.open(cache_path, "rb") as fp:
        version_raw = fp.read(4)
        if len(version_raw) != 4:
            raise EOFError
        version = struct.unpack("<i", version_raw)[0]
        old_version = version != TXCACHE_FORMAT_VERSION
        if not old_version:
            if len(fp.read(4)) != 4:
                raise EOFError

        while True:
            checksum_raw = fp.read(8)
            if not checksum_raw:
                break
            if len(checksum_raw) != 8:
                raise EOFError
            checksum64 = struct.unpack("<Q", checksum_raw)[0]

            header = fp.read(struct.calcsize("<IIIHHB"))
            if len(header) != struct.calcsize("<IIIHHB"):
                raise EOFError
            width, height, fmt, texture_format, pixel_type, is_hires = struct.unpack("<IIIHHB", header)
            formatsize = 0
            if not old_version:
                formatsize_raw = fp.read(2)
                if len(formatsize_raw) != 2:
                    raise EOFError
                formatsize = struct.unpack("<H", formatsize_raw)[0]
            data_size_raw = fp.read(4)
            if len(data_size_raw) != 4:
                raise EOFError
            data_size = struct.unpack("<I", data_size_raw)[0]
            payload = fp.read(data_size)
            if len(payload) != data_size:
                raise EOFError

            entries.append(
                {
                    "checksum64": checksum64,
                    "palette_crc": (checksum64 >> 32) & 0xFFFFFFFF,
                    "texture_crc": checksum64 & 0xFFFFFFFF,
                    "formatsize": formatsize,
                    "width": width,
                    "height": height,
                    "format": fmt,
                    "texture_format": texture_format,
                    "pixel_type": pixel_type,
                    "is_hires": bool(is_hires),
                    "data_size": data_size,
                    "source_path": str(cache_path),
                    "storage": "htc",
                    **spool.entry_location(payload),
                }
            )

    return entries


def parse_cache_entries(cache_path: Path):
    cache_path = Path(cache_path)
    if cache_path.is_dir():
        return load_derived_cache_input(cache_path)["entries"]
    suffix = cache_path.suffix.lower()
    if suffix == ".hts":
        return parse_hts_entries(cache_path)
    if suffix in (".htc", ".dat"):
        return load_derived_cache_input(cache_path)["entries"]
    raise ValueError(f"Unsupported cache format: {cache_path}")


class BlobSpool:
    """Append-only scratch file for blobs of inputs that cannot be read back by offset.

    Loose PNG and Jabo folders, Glide64 .dat caches and gzip .htc caches yield
    their blobs while being decoded or decompressed in one pass. Entries keep
    an offset into this file instead of the bytes, so a conversion never holds
    the whole pack in memory; the spool needs about as much disk as the blobs.
    The file is unlinked on creation and disappears with the process.
    """

    def __init__(self, directory=None):
        self._file = tempfile.TemporaryFile(prefix="hires-blob-spool-", dir=directory or _BLOB_SPOOL_DIR)
        self.size = 0

    def append(self, blob) -> int:
        offset = self.size
        self._file.write(blob)
        self.size += len(blob)
        return offset

    def entry_location(self, blob):
        """Entry fields locating `blob` once appended; read_entry_blob() resolves them."""
        return {"inline_blob": False, "blob_spool": self, "data_offset": self.append(blob), "data_size": len(blob)}

    def read(self, offset: int, size: int) -> bytes:
        # Seek and read, not os.pread: Python on Windows has no pread.
        self._file.seek(offset)
        blob = self._file.read(size)
        self._file.seek(0, os.SEEK_END)
        return blob


# Scratch directory for BlobSpool files; None uses the system temporary directory.
_BLOB_SPOOL_DIR = None


def set_blob_spool_dir(directory):
    """Place later BlobSpool files in `directory` (None restores the system temporary directory)."""
    global _BLOB_SPOOL_DIR
    _BLOB_SPOOL_DIR = str(directory) if directory is not None else None


# Loose PNG and Jabo directories, Glide64 .dat and .htc caches are decoded once
# per process; later parse_cache_entries() calls (migration, package
# materialization, blob streaming) reuse the same entries and spool.
_DERIVED_INPUT_CACHE = {}
_LOOSE_PNG_OPTIONS = {}


def _classify_loose_directory(directory: Path):
    """Name a loose texture folder's loader: Jabo when 32-hex-digit texture names outnumber Rice `#` names."""
    from hires_pack_jabo import is_jabo_texture_name

    rice_count = jabo_count = image_count = 0
    for _dirpath, _dirnames, filenames in os.walk(directory):
        for name in filenames:
            if name.lower().endswith((".png", ".bmp")):
                image_count += 1
                rice_count += "#" in name
            jabo_count += is_jabo_texture_name(name)
    if jabo_count > rice_count:
        return JABO_STORAGE
    return LOOSE_PNG_STORAGE if image_count else None


def configure_loose_png_input(directory: Path, rom_name=None, alpha_mode="full", workers=None):
    """Set the GLideNHQ load options used whenever `directory` is parsed in this process."""
    key = str(Path(directory).resolve())
    options = {"rom_name": rom_name, "alpha_mode": alpha_mode, "workers": workers}
    if _LOOSE_PNG_OPTIONS.get(key) != options:
        _DERIVED_INPUT_CACHE.pop(key, None)
    _LOOSE_PNG_OPTIONS[key] = options


def load_derived_cache_input(cache_path: Path):
    """Return {"entries", "report"} for a loose PNG or Jabo directory, a Glide64 .dat or a .htc cache.

    Entry blobs live in a BlobSpool; read them with read_entry_blob().
    """
    key = str(Path(cache_path).resolve())
    if key not in _DERIVED_INPUT_CACHE:
        spool = BlobSpool()
        if Path(cache_path).is_dir() and _classify_loose_directory(Path(cache_path)) == JABO_STORAGE:
            from hires_pack_jabo import scan_jabo_pack

            entries, report = scan_jabo_pack(
                Path(cache_path), workers=_LOOSE_PNG_OPTIONS.get(key, {}).get("workers"), spool=spool
            )
        elif Path(cache_path).is_dir():
            from hires_pack_loose_png import scan_loose_png_pack

            options = _LOOSE_PNG_OPTIONS.get(key, {})
            entries, report = scan_loose_png_pack(
                Path(cache_path),
                rom_name=options.get("rom_name"),
                alpha_mode=options.get("alpha_mode") or "full",
                workers=options.get("workers"),
                spool=spool,
            )
        elif Path(cache_path).suffix.lower() == ".htc":
            entries, report = parse_htc_entries(Path(cache_path), spool=spool), None
        else:
            entries, report = parse_glide64_dat(Path(cache_path), spool=spool)
        _DERIVED_INPUT_CACHE[key] = {"entries": entries, "report": report}
    return _DERIVED_INPUT_CACHE[key]


def input_size_bytes(path: Path):
    """Bytes on disk for a cache file or every regular file under a pack directory."""
    path = Path(path)
    if path.is_file():
        return path.stat().st_size
    total = 0
    for dirpath, _dirnames, filenames in os.walk(path):
        for name in filenames:
            file_path = Path(dirpath) / name
            if file_path.is_file() and not file_path.is_symlink():
                total += file_path.stat().st_size
    return total


# Glide64 (glide64mk2 GlideHQ TxCache) record header: checksum, width, height,
# 16-bit GR_TEXFMT format, smallLodLog2, largeLodLog2, aspectRatioLog2, tiles,
# untiled_width, untiled_height, is_hires_tex, dataSize.
GLIDE64_DAT_RECORD = struct.Struct("<QiiHiiiiiiBi")
GR_TEXFMT_GZ = 0x8000
GR_TEXFMT_ALPHA_8 = 0x02
GR_TEXFMT_INTENSITY_8 = 0x03
GR_TEXFMT_RGB_565 = 0x0A
GR_TEXFMT_ARGB_1555 = 0x0B
GR_TEXFMT_ARGB_4444 = 0x0C
GR_TEXFMT_ALPHA_INTENSITY_88 = 0x0D
GR_TEXFMT_ARGB_8888 = 0x12
GLIDEHQ_HIRESTEXTURES_MASK = 0x000F0000
GLIDEHQ_RICE_HIRESTEXTURES = 0x00020000


def _glide_texels_to_rgba8(gr_format, width, height, pixels):
    """Convert one GlideHQ texture (Glide byte order) to RGBA8, or None if unsupported."""
    from PIL import Image

    size = (width, height)
    if gr_format == GR_TEXFMT_ARGB_8888:
        return Image.frombytes("RGBA", size, pixels, "raw", "BGRA").tobytes()
    if gr_format == GR_TEXFMT_ALPHA_INTENSITY_88:
        return Image.frombytes("LA", size, pixels).convert("RGBA").tobytes()
    if gr_format == GR_TEXFMT_ALPHA_8:
        # GLideNHQ TxQuantize::A8_ARGB8888 replicates A8 into all four channels.
        channel = Image.frombytes("L", size, pixels)
        return Image.merge("RGBA", (channel, channel, channel, channel)).tobytes()
    if gr_format == GR_TEXFMT_INTENSITY_8:
        return Image.frombytes("L", size, pixels).convert("RGBA").tobytes()
    if gr_format in (GR_TEXFMT_RGB_565, GR_TEXFMT_ARGB_1555, GR_TEXFMT_ARGB_4444):
        rgba = bytearray(width * height * 4)
        for i, (value,) in enumerate(struct.iter_unpack("<H", pixels[: width * height * 2])):
            if gr_format == GR_TEXFMT_RGB_565:
                texel = (_expand_5_to_8(value >> 11), _expand_6_to_8(value >> 5), _expand_5_to_8(value), 255)
            elif gr_format == GR_TEXFMT_ARGB_1555:
                texel = (_expand_5_to_8(value >> 10), _expand_5_to_8(value >> 5), _expand_5_to_8(value),
                         255 if value & 0x8000 else 0)
            else:
                texel = (_expand_4_to_8(value >> 8), _expand_4_to_8(value >> 4), _expand_4_to_8(value),
                         _expand_4_to_8(value >> 12))
            rgba[4 * i:4 * i + 4] = bytes(texel)
        return bytes(rgba)
    return None


def parse_glide64_dat(cache_path: Path, spool=None):
    """Read a Glide64 *_HIRESTEXTURES.dat cache into RGBA8 entries plus a skip report.

    The file is one gzip stream: an int32 GlideHQ option word, then records
    until EOF. Unlike GLideN64 caches there is no version word and no
    formatsize, so entries carry formatsize 0 (match any formatsize). The
    zlib RGBA8 blobs go to `spool`.
    """
    try:
        return _read_glide64_dat(cache_path, spool if spool is not None else BlobSpool())
    except (EOFError, zlib.error, gzip.BadGzipFile) as exc:
        raise damaged_cache_error(cache_path) from exc


def _read_glide64_dat(cache_path: Path, spool):
    entries = []
    skip_reason_counts = Counter()
    format_counts = Counter()
    with gzip.open(cache_path, "rb") as fp:
        config_raw = fp.read(4)
        if len(config_raw) != 4:
            raise EOFError
        config = struct.unpack("<I", config_raw)[0]
        if config == TXCACHE_FORMAT_VERSION:
            raise ValueError(f"{cache_path} is a GLideN64 cache, not a Glide64 .dat cache")
        if (config & GLIDEHQ_HIRESTEXTURES_MASK) != GLIDEHQ_RICE_HIRESTEXTURES:
            raise ValueError(
                f"{cache_path} is not a Glide64 hi-res texture cache (option word 0x{config:08x})"
            )
        while True:
            header = fp.read(GLIDE64_DAT_RECORD.size)
            if not header:
                break
            if len(header) != GLIDE64_DAT_RECORD.size:
                raise EOFError
            (checksum64, width, height, gr_format, _small_lod, _large_lod, _aspect,
             tiles, _untiled_width, _untiled_height, is_hires, data_size) = GLIDE64_DAT_RECORD.unpack(header)
            payload = fp.read(data_size)
            if len(payload) != data_size:
                raise EOFError
            base_format = gr_format & ~GR_TEXFMT_GZ
            format_counts[f"0x{base_format:02x}"] += 1
            if tiles:
                skip_reason_counts["tiled-record"] += 1
                continue
            if checksum64 == 0 or width <= 0 or height <= 0:
                skip_reason_counts["invalid-record"] += 1
                continue
            try:
                pixels = zlib.decompress(payload) if gr_format & GR_TEXFMT_GZ else payload
                rgba = _glide_texels_to_rgba8(base_format, width, height, pixels)
            except (zlib.error, ValueError):
                skip_reason_counts["decode-failed"] += 1
                continue
            if rgba is None:
                skip_reason_counts[f"unsupported-glide-format-0x{base_format:02x}"] += 1
                continue
            blob = zlib.compress(rgba, 6)
            entries.append(
                {
                    "checksum64": checksum64,
                    "palette_crc": (checksum64 >> 32) & 0xFFFFFFFF,
                    "texture_crc": checksum64 & 0xFFFFFFFF,
                    "formatsize": 0,
                    "width": width,
                    "height": height,
                    "format": GL_RGBA8 | GL_TEXFMT_GZ,
                    "texture_format": GL_RGBA,
                    "pixel_type": GL_UNSIGNED_BYTE,
                    "is_hires": bool(is_hires),
                    "source_path": str(cache_path),
                    "storage": GLIDE64_DAT_STORAGE,
                    **spool.entry_location(blob),
                }
            )
    report = {
        "option_word": f"0x{config:08x}",
        "record_count": len(entries) + sum(skip_reason_counts.values()),
        "entry_count": len(entries),
        "skipped_count": sum(skip_reason_counts.values()),
        "skip_reason_counts": dict(sorted(skip_reason_counts.items())),
        "glide_format_counts": dict(sorted(format_counts.items())),
    }
    return entries, report


def resolve_summary_bundle_reference(summary_path: Path, bundle_reference: str):
    raw_path = Path(bundle_reference)
    if raw_path.is_absolute():
        resolved_bundle_path = raw_path
        reference_mode = "absolute"
    else:
        resolved_bundle_path = (summary_path.parent / raw_path).resolve()
        reference_mode = "summary-relative"
    hires_path = resolved_bundle_path / "traces" / "hires-evidence.json"
    return resolved_bundle_path, hires_path, reference_mode


def parse_detail_fields(detail: str):
    fields = {}
    for key, value in FIELD_RE.findall(detail):
        fields[key] = value.rstrip(".")
    return fields


def parse_int_field(value, default=0):
    if value is None:
        return default
    try:
        return int(str(value), 0)
    except ValueError:
        return default


def resolve_artifact_path(bundle_path: Path, raw_path: str | None, artifact_base: Path | None = None):
    if not raw_path:
        return None
    candidate = Path(raw_path)
    if candidate.is_absolute():
        return candidate if candidate.exists() else None
    resolved_candidates = []
    if artifact_base is not None:
        resolved_candidates.append(artifact_base / candidate)
    resolved_candidates.extend([
        bundle_path / candidate,
        bundle_path.parent / candidate,
        REPO_ROOT / candidate,
        candidate,
    ])
    seen = set()
    for resolved in resolved_candidates:
        resolved_key = str(resolved.resolve())
        if resolved_key in seen:
            continue
        seen.add(resolved_key)
        if resolved.exists():
            return resolved
    return None


def _validate_direct_hires_evidence_path(hires_path: Path):
    try:
        data = json.loads(hires_path.read_text())
    except json.JSONDecodeError as exc:
        raise ValueError(f"Direct hires-evidence input is not valid JSON: {hires_path}: {exc}") from exc
    summary = data.get("summary") or {}
    sampled_probe = data.get("sampled_object_probe") or {}
    if not (sampled_probe.get("top_groups") or sampled_probe.get("groups")):
        raise ValueError(f"Direct hires-evidence input has no sampled-probe groups for enrichment: {hires_path}")
    if not isinstance(summary, dict) or not summary:
        raise ValueError(f"Direct hires-evidence input has no hi-res summary provenance: {hires_path}")
    if data.get("available") is not True:
        raise ValueError(f"Direct hires-evidence input is not marked available: {hires_path}")
    if data.get("cache_loaded") is not True:
        raise ValueError(f"Direct hires-evidence input does not report a loaded cache: {hires_path}")
    if summary.get("provider") != "on":
        raise ValueError(f"Direct hires-evidence input is not a hi-res-on enrichment source: {hires_path}")
    if summary.get("source_mode") != "phrb-only":
        raise ValueError(f"Direct hires-evidence input is not PHRB-backed enrichment evidence: {hires_path}")
    source_counts = summary.get("source_counts") or {}
    if int(source_counts.get("phrb") or 0) <= 0:
        raise ValueError(f"Direct hires-evidence input has no explicit PHRB source ownership: {hires_path}")
    for key, value in source_counts.items():
        if key != "phrb" and int(value or 0) != 0:
            raise ValueError(f"Direct hires-evidence input has forbidden non-PHRB source ownership: {hires_path}")
    if summary.get("entry_class") == "compat-only" or int(summary.get("native_sampled_entry_count") or 0) <= 0:
        raise ValueError(f"Direct hires-evidence input has no native sampled enrichment entries: {hires_path}")
    if int(summary.get("compat_entry_count") or 0) != 0:
        raise ValueError(f"Direct hires-evidence input has forbidden compat entry ownership: {hires_path}")
    descriptor_paths = summary.get("descriptor_path_counts") or {}
    if int(descriptor_paths.get("sampled") or 0) <= 0:
        raise ValueError(f"Direct hires-evidence input has no sampled descriptor path evidence: {hires_path}")
    for key in ("native_checksum", "generic", "compat"):
        if int(descriptor_paths.get(key) or 0) != 0:
            raise ValueError(f"Direct hires-evidence input has forbidden {key} descriptor traffic: {hires_path}")
    for key in ("exact_hit_count", "exact_miss_count", "exact_conflict_miss_count", "exact_unresolved_miss_count"):
        if sampled_probe.get(key) is None:
            raise ValueError(f"Direct hires-evidence input is missing sampled-object probe field {key}: {hires_path}")


def _path_within(path: Path, root: Path) -> bool:
    try:
        path.resolve().relative_to(root.resolve())
        return True
    except ValueError:
        return False


def _same_resolved_path(actual, expected: Path) -> bool:
    if actual in (None, ""):
        return False
    try:
        return Path(actual).resolve() == expected.resolve()
    except OSError:
        return str(actual) == str(expected)


def _read_env_file(path: Path):
    if not path.is_file():
        return None
    values = {}
    for line in path.read_text().splitlines():
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        values[key] = value
    return values


def write_json_file(path: Path, value):
    """Write `value` as indented JSON plus a newline, as path.write_text(json.dumps(value, indent=2) + "\n") would.

    Before Python 3.14, json.dumps with indent uses the pure-Python encoder,
    which keeps every token in a list before joining; for the per-entry
    manifests of a large pack that costs several times the file size, so the
    text is streamed instead. From 3.14 the C encoder handles indent and
    dumps() is both faster and compact.
    """
    if sys.version_info >= (3, 14):
        Path(path).write_text(json.dumps(value, indent=2) + "\n")
        return
    with Path(path).open("w") as fp:
        json.dump(value, fp, indent=2)
        fp.write("\n")


def file_sha256(path: Path):
    """SHA-256 of a file read in chunks, so multi-gigabyte caches are never held in memory."""
    digest = hashlib.sha256()
    with Path(path).open("rb") as fp:
        for chunk in iter(lambda: fp.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _command_log_signature(bundle_path: Path):
    executed_log = bundle_path / "retroarch.executed.commands.log"
    expected_log = bundle_path / "retroarch.expected.commands.log"
    if not executed_log.is_file():
        raise ValueError(f"Enrichment fixture bundle is missing executed command provenance: {bundle_path}")
    if not expected_log.is_file():
        raise ValueError(f"Enrichment fixture bundle is missing expected command provenance: {bundle_path}")
    executed_signature = file_sha256(executed_log)
    expected_signature = file_sha256(expected_log)
    if executed_signature != expected_signature:
        raise ValueError(
            f"Enrichment fixture bundle executed command log does not match expected commands: {bundle_path}"
        )
    return executed_signature


def _validate_enrichment_fixture_bundle(
    bundle_path: Path,
    hires_path: Path,
    fixture: dict,
    summary_path: Path,
    expected_cache_path: Path | None = None,
    expected_cache_sha256: str | None = None,
):
    bundle_json_path = bundle_path / "bundle.json"
    fixture_verification_path = bundle_path / "traces" / "fixture-verification.json"
    if not bundle_json_path.is_file():
        raise ValueError(f"Enrichment fixture bundle is missing bundle.json: {bundle_path}")
    if not fixture_verification_path.is_file():
        raise ValueError(f"Enrichment fixture bundle is missing traces/fixture-verification.json: {bundle_path}")
    if not (bundle_path / "config.env").is_file():
        raise ValueError(f"Enrichment fixture bundle is missing config.env snapshot: {bundle_path}")

    try:
        bundle_meta = json.loads(bundle_json_path.read_text())
    except json.JSONDecodeError as exc:
        raise ValueError(f"Enrichment fixture bundle has invalid bundle.json: {bundle_json_path}: {exc}") from exc
    try:
        verification = json.loads(fixture_verification_path.read_text())
    except json.JSONDecodeError as exc:
        raise ValueError(
            f"Enrichment fixture bundle has invalid fixture-verification.json: {fixture_verification_path}: {exc}"
        ) from exc

    expected_fixture_id = fixture.get("fixture_id")
    if not expected_fixture_id:
        raise ValueError(
            "Direct enrichment bundle inputs require a passed validation-summary fixture reference; "
            f"no external fixture_id was available for {summary_path}"
        )
    if bundle_meta.get("fixture_id") != expected_fixture_id:
        raise ValueError(
            f"Enrichment fixture bundle fixture_id mismatch for {summary_path}: "
            f"expected {expected_fixture_id!r}, got {bundle_meta.get('fixture_id')!r}"
        )
    if verification.get("fixture_id") != expected_fixture_id:
        raise ValueError(
            f"Enrichment fixture verification fixture_id mismatch for {summary_path}: "
            f"expected {expected_fixture_id!r}, got {verification.get('fixture_id')!r}"
        )
    if verification.get("passed") is not True:
        raise ValueError(f"Enrichment fixture bundle verification is not passed: {fixture_verification_path}")
    status = bundle_meta.get("status") if isinstance(bundle_meta.get("status"), dict) else {}
    if status.get("runtime_executed") is not True:
        raise ValueError(f"Enrichment fixture bundle was not runtime-executed: {bundle_json_path}")

    hires_evidence = json.loads(hires_path.read_text())
    bundle_inputs = bundle_meta.get("inputs") if isinstance(bundle_meta.get("inputs"), dict) else {}
    bundle_pack_path = bundle_meta.get("hires_pack_path") or bundle_inputs.get("hires_pack_path")
    bundle_pack_sha = bundle_meta.get("hires_pack_sha256") or bundle_inputs.get("hires_pack_sha256")
    evidence_cache_path = hires_evidence.get("cache_path")
    evidence_cache_sha = hires_evidence.get("cache_sha256")
    if not bundle_pack_path or not bundle_pack_sha:
        raise ValueError(f"Enrichment fixture bundle is missing hi-res pack path/SHA provenance: {bundle_json_path}")
    if not Path(bundle_pack_path).is_file():
        raise ValueError(f"Enrichment fixture bundle hi-res pack artifact is missing: {bundle_pack_path}")
    if not evidence_cache_path or not evidence_cache_sha:
        raise ValueError(f"Enrichment hi-res evidence is missing cache path/SHA provenance: {hires_path}")
    if not _same_resolved_path(evidence_cache_path, Path(bundle_pack_path)):
        raise ValueError(
            f"Enrichment hi-res evidence cache path does not match bundle provenance: "
            f"{evidence_cache_path!r} vs {bundle_pack_path!r}"
        )
    if evidence_cache_sha != bundle_pack_sha:
        raise ValueError(
            f"Enrichment hi-res evidence cache SHA does not match bundle provenance: "
            f"{evidence_cache_sha!r} vs {bundle_pack_sha!r}"
        )
    actual_sha = file_sha256(Path(bundle_pack_path))
    if actual_sha != bundle_pack_sha:
        raise ValueError(
            f"Enrichment fixture bundle hi-res pack SHA does not match current artifact: {bundle_json_path}"
        )
    if expected_cache_path is not None and not _same_resolved_path(bundle_pack_path, expected_cache_path):
        raise ValueError(
            f"Enrichment fixture bundle cache path does not match requested --cache: "
            f"{bundle_pack_path!r} vs {str(expected_cache_path)!r}"
        )
    if expected_cache_sha256 is not None and bundle_pack_sha != expected_cache_sha256:
        raise ValueError(
            f"Enrichment fixture bundle cache SHA does not match requested --cache: "
            f"{bundle_pack_sha!r} vs {expected_cache_sha256!r}"
        )
    evidence_log_path = hires_evidence.get("log_path")
    if evidence_log_path:
        resolved_log_path = resolve_artifact_path(bundle_path, evidence_log_path, artifact_base=hires_path.parent)
        if resolved_log_path is None or not _path_within(resolved_log_path, bundle_path):
            raise ValueError(
                f"Enrichment hi-res evidence log_path must resolve inside the validated bundle: "
                f"{evidence_log_path!r}"
            )
        canonical_log_path = bundle_path / "logs" / "retroarch.log"
        if not _same_resolved_path(resolved_log_path, canonical_log_path):
            raise ValueError(
                f"Enrichment hi-res evidence log_path must point to the adapter log: "
                f"{evidence_log_path!r}"
            )
        if not resolved_log_path.is_file():
            raise ValueError(f"Enrichment hi-res evidence log_path is missing: {resolved_log_path}")
    session = _read_env_file(bundle_path / "retroarch.session.env")
    run = _read_env_file(bundle_path / "retroarch.run.env")
    if session is None:
        raise ValueError(f"Enrichment fixture bundle is missing adapter session provenance: {bundle_path}")
    if run is None:
        raise ValueError(f"Enrichment fixture bundle is missing adapter run status provenance: {bundle_path}")
    if run.get("RUNTIME_EXECUTED") != "1":
        raise ValueError(f"Enrichment fixture bundle adapter run was not executed: {bundle_path}")
    if run.get("FORCED_TERMINATION") != "0":
        raise ValueError(f"Enrichment fixture bundle adapter run was forcibly terminated: {bundle_path}")
    if run.get("RETROARCH_EXIT_STATUS") != "0":
        raise ValueError(f"Enrichment fixture bundle adapter run did not exit cleanly: {bundle_path}")
    if session.get("MODE") != "on":
        raise ValueError(f"Enrichment fixture bundle adapter session was not hi-res-on: {bundle_path}")
    for key in ("ROM_PATH", "ROM_SHA256", "CORE_PATH", "CORE_SHA256"):
        if not session.get(key):
            raise ValueError(f"Enrichment fixture bundle adapter session is missing {key}: {bundle_path}")
    rom_path = Path(session["ROM_PATH"])
    core_path = Path(session["CORE_PATH"])
    if not rom_path.is_file():
        raise ValueError(f"Enrichment fixture bundle ROM artifact is missing: {rom_path}")
    if not core_path.is_file():
        raise ValueError(f"Enrichment fixture bundle core artifact is missing: {core_path}")
    if file_sha256(rom_path) != session["ROM_SHA256"]:
        raise ValueError(f"Enrichment fixture bundle ROM SHA does not match current artifact: {bundle_path}")
    if file_sha256(core_path) != session["CORE_SHA256"]:
        raise ValueError(f"Enrichment fixture bundle core SHA does not match current artifact: {bundle_path}")
    for path_key, sha_key in (
        ("BASE_CONFIG", "BASE_CONFIG_SHA256"),
        ("APPEND_CONFIG", "APPEND_CONFIG_SHA256"),
        ("CORE_OPTIONS_FILE", "CORE_OPTIONS_FILE_SHA256"),
    ):
        config_path_value = session.get(path_key)
        config_sha = session.get(sha_key)
        if not config_path_value and not config_sha:
            continue
        if not config_path_value or not config_sha:
            raise ValueError(f"Enrichment fixture bundle adapter session has incomplete {path_key}/{sha_key}: {bundle_path}")
        config_path = Path(config_path_value)
        if not config_path.is_file():
            raise ValueError(f"Enrichment fixture bundle config artifact is missing: {config_path}")
        if file_sha256(config_path) != config_sha:
            raise ValueError(f"Enrichment fixture bundle {sha_key} does not match current artifact: {bundle_path}")
    bundle_rom_path = bundle_inputs.get("rom_path")
    bundle_rom_sha = bundle_inputs.get("rom_sha256")
    if not bundle_rom_path or not bundle_rom_sha:
        raise ValueError(f"Enrichment fixture bundle is missing ROM path/SHA provenance: {bundle_json_path}")
    if not _same_resolved_path(session.get("ROM_PATH"), Path(bundle_rom_path)):
        raise ValueError(f"Enrichment fixture bundle ROM path does not match adapter session: {bundle_path}")
    if bundle_rom_sha != session["ROM_SHA256"]:
        raise ValueError(f"Enrichment fixture bundle ROM SHA does not match adapter session: {bundle_path}")
    if not _same_resolved_path(session.get("HIRES_CACHE_PATH"), Path(bundle_pack_path)):
        raise ValueError(
            f"Enrichment fixture bundle adapter cache path does not match bundle provenance: "
            f"{session.get('HIRES_CACHE_PATH')!r} vs {bundle_pack_path!r}"
        )
    if session.get("HIRES_CACHE_SHA256") != bundle_pack_sha:
        raise ValueError(
            f"Enrichment fixture bundle adapter cache SHA does not match bundle provenance: "
            f"{session.get('HIRES_CACHE_SHA256')!r} vs {bundle_pack_sha!r}"
        )
    command_signature = _command_log_signature(bundle_path)
    if session.get("COMMAND_SIGNATURE") != command_signature:
        raise ValueError(f"Enrichment fixture bundle adapter command signature does not match executed log: {bundle_path}")

    _validate_direct_hires_evidence_path(hires_path)


def _find_direct_bundle_validation_summary(bundle_path: Path, step_frames=None, mode="on"):
    candidate_summaries = [
        bundle_path.parent / "validation-summary.json",
        bundle_path / "validation-summary.json",
        bundle_path.parent.parent / "validation-summary.json",
    ]
    seen = set()
    for summary_path in candidate_summaries:
        summary_key = str(summary_path.resolve())
        if summary_key in seen:
            continue
        seen.add(summary_key)
        if not summary_path.is_file():
            continue
        data = json.loads(summary_path.read_text())
        if data.get("all_passed") is not True and data.get("passed") is not True:
            continue
        steps = data.get("steps") or []
        for step in steps:
            if not isinstance(step, dict):
                continue
            if step.get("passed") is not True or not step.get("fixture_id"):
                continue
            if step_frames is not None and int(step.get("step_frames", -1)) != int(step_frames):
                continue
            bundle_key = f"{mode}_bundle"
            resolved_bundle = step.get(bundle_key)
            if not resolved_bundle:
                continue
            resolved_bundle_path, _, reference_mode = resolve_summary_bundle_reference(summary_path, resolved_bundle)
            if resolved_bundle_path.resolve() != bundle_path.resolve():
                continue
            return {
                "validation_summary_path": str(summary_path),
                "bundle_reference_mode": reference_mode,
                "selected_step_frames": int(step.get("step_frames", 0)),
                "selected_bundle_mode": mode,
                "fixture_id": step.get("fixture_id"),
                "available_step_frames": [
                    int(item.get("step_frames", 0)) for item in steps if isinstance(item, dict)
                ],
            }
    raise ValueError(
        "Direct enrichment bundle inputs require a passed validation-summary.json referencing the bundle; "
        f"none was found for {bundle_path}"
    )


def resolve_bundle_input_path(bundle_input_path: Path, step_frames=None, mode="on"):

    if bundle_input_path.is_dir():
        hires_path = bundle_input_path / "traces" / "hires-evidence.json"
        if hires_path.is_file():
            summary_metadata = _find_direct_bundle_validation_summary(bundle_input_path, step_frames=step_frames, mode=mode)
            result = {
                "input_path": str(bundle_input_path),
                "input_kind": "bundle-dir",
                "resolved_bundle_path": str(bundle_input_path),
                "resolved_hires_path": str(hires_path),
                "selection_reason": "direct-bundle-dir",
            }
            result.update(summary_metadata)
            return result
        if bundle_input_path.name == "traces":
            hires_path = bundle_input_path / "hires-evidence.json"
            if hires_path.is_file():
                bundle_dir = bundle_input_path.parent
                summary_metadata = _find_direct_bundle_validation_summary(bundle_dir, step_frames=step_frames, mode=mode)
                result = {
                    "input_path": str(bundle_input_path),
                    "input_kind": "traces-dir",
                    "resolved_bundle_path": str(bundle_dir),
                    "resolved_hires_path": str(hires_path),
                    "selection_reason": "traces-dir-parent-bundle",
                }
                result.update(summary_metadata)
                return result
        raise ValueError(f"Bundle directory does not contain traces/hires-evidence.json: {bundle_input_path}")

    if not bundle_input_path.is_file():
        raise ValueError(f"Bundle input does not exist: {bundle_input_path}")

    if bundle_input_path.name == "hires-evidence.json":
        traces_dir = bundle_input_path.parent
        bundle_dir = traces_dir.parent if traces_dir.name == "traces" else traces_dir
        summary_metadata = _find_direct_bundle_validation_summary(bundle_dir, step_frames=step_frames, mode=mode)
        result = {
            "input_path": str(bundle_input_path),
            "input_kind": "hires-evidence-json",
            "resolved_bundle_path": str(bundle_dir),
            "resolved_hires_path": str(bundle_input_path),
            "selection_reason": "direct-hires-evidence",
        }
        result.update(summary_metadata)
        return result

    summary_path = bundle_input_path
    if bundle_input_path.name == "validation-summary.md":
        sibling_json = bundle_input_path.with_suffix(".json")
        if not sibling_json.is_file():
            raise ValueError(f"Validation summary markdown has no sibling JSON: {bundle_input_path}")
        summary_path = sibling_json

    if summary_path.name == "validation-summary.json":
        data = json.loads(summary_path.read_text())
        steps = data.get("steps", [])
        if not steps:
            raise ValueError(f"Validation summary contains no steps: {summary_path}")
        if data.get("all_passed") is not True and data.get("passed") is not True:
            raise ValueError(f"Step validation summary is not marked passed: {summary_path}")

        selected_step = None
        selection_reason = "validation-summary-single-step"
        if step_frames is not None:
            for step in steps:
                if not isinstance(step, dict):
                    raise ValueError(f"Validation summary contains a non-object step entry: {summary_path}")
                if int(step.get("step_frames", -1)) == int(step_frames):
                    selected_step = step
                    selection_reason = "validation-summary-step-match"
                    break
            if selected_step is None:
                raise ValueError(f"Validation summary does not contain step {step_frames}: {summary_path}")
        elif len(steps) == 1:
            selected_step = steps[0]
        else:
            raise ValueError(
                f"Validation summary contains multiple steps; pass --bundle-step to select one explicitly: {summary_path}"
            )
        if not isinstance(selected_step, dict):
            raise ValueError(f"Validation summary contains a non-object selected step: {summary_path}")
        if selected_step.get("passed") is not True:
            raise ValueError(f"Validation summary selected step is not marked passed: {summary_path}")
        if not selected_step.get("fixture_id"):
            raise ValueError(f"Validation summary selected step has no fixture_id: {summary_path}")

        bundle_key = f"{mode}_bundle"
        resolved_bundle = selected_step.get(bundle_key)
        if not resolved_bundle:
            raise ValueError(f"Validation summary step has no {bundle_key}: {summary_path}")
        resolved_bundle_path, hires_path, bundle_reference_mode = resolve_summary_bundle_reference(summary_path, resolved_bundle)
        if not hires_path.is_file():
            raise ValueError(f"Resolved validation bundle has no hires-evidence.json: {resolved_bundle_path}")
        result = {
            "input_path": str(bundle_input_path),
            "input_kind": "validation-summary",
            "resolved_bundle_path": str(resolved_bundle_path),
            "resolved_hires_path": str(hires_path),
            "bundle_reference_mode": bundle_reference_mode,
            "selection_reason": selection_reason,
            "selected_step_frames": int(selected_step.get("step_frames", 0)),
            "selected_bundle_mode": mode,
            "fixture_id": selected_step.get("fixture_id"),
            "available_step_frames": [int(step.get("step_frames", 0)) for step in steps if isinstance(step, dict)],
        }
        return result

    raise ValueError(f"Unsupported bundle input: {bundle_input_path}")


def resolve_context_bundle_input_paths(bundle_input_path: Path, step_frames=None, mode="on", require_enrichment_evidence=False):
    if bundle_input_path.is_dir():
        hires_path = bundle_input_path / "traces" / "hires-evidence.json"
        if hires_path.is_file():
            if require_enrichment_evidence:
                raise ValueError(
                    "Direct hires-evidence inputs are not accepted as enrichment context; "
                    f"use a passed validation-summary.json instead: {bundle_input_path}"
                )
            return [resolve_bundle_input_path(bundle_input_path, step_frames=step_frames, mode=mode)]

        summary_json = bundle_input_path / "validation-summary.json"
        summary_md = bundle_input_path / "validation-summary.md"
        if summary_json.is_file():
            bundle_input_path = summary_json
        elif summary_md.is_file():
            bundle_input_path = summary_md
        else:
            raise ValueError(
                f"Context bundle directory must contain traces/hires-evidence.json or validation-summary.json: {bundle_input_path}"
            )

    if bundle_input_path.is_file():
        summary_path = bundle_input_path
        if bundle_input_path.name == "validation-summary.md":
            sibling_json = bundle_input_path.with_suffix(".json")
            if not sibling_json.is_file():
                raise ValueError(f"Validation summary markdown has no sibling JSON: {bundle_input_path}")
            summary_path = sibling_json

        if summary_path.name == "validation-summary.json":
            data = json.loads(summary_path.read_text())
            fixtures = data.get("fixtures", [])
            if fixtures:
                if data.get("all_passed") is not True:
                    raise ValueError(f"Fixture validation summary is not all_passed: {summary_path}")
                resolutions = []
                for fixture in fixtures:
                    if not isinstance(fixture, dict):
                        raise ValueError(f"Fixture validation summary contains a non-object fixture entry: {summary_path}")
                    if fixture.get("passed") is not True:
                        raise ValueError(f"Fixture validation summary contains a failed fixture: {summary_path}")
                    if not fixture.get("fixture_id"):
                        raise ValueError(f"Fixture validation summary fixture entry has no fixture_id: {summary_path}")
                    resolved_bundle = fixture.get("bundle_dir")
                    if not resolved_bundle:
                        raise ValueError(f"Fixture validation summary has no bundle_dir: {summary_path}")
                    resolved_bundle_path, hires_path, bundle_reference_mode = resolve_summary_bundle_reference(
                        summary_path, resolved_bundle
                    )
                    if not hires_path.is_file():
                        raise ValueError(f"Resolved fixture bundle has no hires-evidence.json: {resolved_bundle_path}")
                    if require_enrichment_evidence:
                        _validate_enrichment_fixture_bundle(resolved_bundle_path, hires_path, fixture, summary_path)
                    resolutions.append(
                        {
                            "input_path": str(bundle_input_path),
                            "input_kind": "fixture-validation-summary",
                            "resolved_bundle_path": str(resolved_bundle_path),
                            "resolved_hires_path": str(hires_path),
                            "bundle_reference_mode": bundle_reference_mode,
                            "selection_reason": "validation-summary-fixtures",
                            "fixture_label": fixture.get("label"),
                            "fixture_id": fixture.get("fixture_id"),
                        }
                    )
                return resolutions
            if require_enrichment_evidence and data.get("steps"):
                if data.get("all_passed") is not True and data.get("passed") is not True:
                    raise ValueError(f"Step validation summary is not marked passed: {summary_path}")

    resolutions = [resolve_bundle_input_path(bundle_input_path, step_frames=step_frames, mode=mode)]
    if require_enrichment_evidence:
            for resolution in resolutions:
                if resolution.get("input_kind") in {"hires-evidence-json", "bundle-dir", "traces-dir"}:
                    raise ValueError(
                        "Direct hires-evidence inputs are not accepted as enrichment context; "
                        f"use a passed validation-summary.json instead: {bundle_input_path}"
                )
                hires_path = resolution.get("resolved_hires_path")
                if hires_path:
                    if resolution.get("input_kind") == "validation-summary":
                        data = json.loads(Path(summary_path).read_text())
                        selected_frames = resolution.get("selected_step_frames")
                        selected_step = None
                        for step in data.get("steps") or []:
                            if isinstance(step, dict) and int(step.get("step_frames", -1)) == int(selected_frames):
                                selected_step = step
                                break
                        if selected_step is None:
                            raise ValueError(f"Validation summary selected step is unavailable: {summary_path}")
                        if selected_step.get("passed") is not True:
                            raise ValueError(f"Validation summary selected step is not marked passed: {summary_path}")
                        if not selected_step.get("fixture_id"):
                            raise ValueError(f"Validation summary selected step has no fixture_id: {summary_path}")
                        _validate_enrichment_fixture_bundle(
                            Path(resolution["resolved_bundle_path"]),
                            Path(hires_path),
                            {"fixture_id": selected_step.get("fixture_id")},
                            summary_path,
                        )
                    else:
                        _validate_direct_hires_evidence_path(Path(hires_path))
    return resolutions


def parse_bundle_families(bundle_path: Path, hires_path: Path | None = None):
    hires_path = hires_path or (bundle_path / "traces" / "hires-evidence.json")
    data = json.loads(hires_path.read_text())
    families = []
    for record in data.get("ci_palette_probe", {}).get("families", []):
        low32 = record.get("low32")
        formatsize = record.get("fs")
        if low32 is None or formatsize is None:
            continue
        families.append((int(low32, 16), int(formatsize)))
    if families:
        return families

    seen = set()
    for group in data.get("sampled_object_probe", {}).get("top_groups", []):
        fields = group.get("fields", {})
        low32 = fields.get("sampled_low32")
        formatsize = fields.get("fs")
        if low32 is None or formatsize is None:
            continue
        pair = (int(low32, 16), int(formatsize))
        if pair in seen:
            continue
        seen.add(pair)
        families.append(pair)
    return families


def parse_bundle_ci_context(bundle_path: Path, hires_path: Path | None = None):
    hires_path = hires_path or (bundle_path / "traces" / "hires-evidence.json")
    data = json.loads(hires_path.read_text())
    ci_probe = data.get("ci_palette_probe", {})

    usage_by_key = {}
    for record in ci_probe.get("usages", []):
        key = (
            record.get("mode"),
            record.get("wh"),
            int(record.get("fs", "0")),
        )
        usage_by_key[key] = {
            "used_count": int(record.get("used_count", "0")),
            "used_min": int(record.get("used_min", "0")),
            "used_max": int(record.get("used_max", "0")),
            "mask_crc": record.get("mask_crc"),
            "sparse_pcrc": record.get("sparse_pcrc"),
        }

    emulated_tmem_by_key = {}
    for record in ci_probe.get("emulated_tmem", []):
        key = (
            record.get("mode"),
            record.get("wh"),
            int(record.get("fs", "0")),
        )
        emulated_tmem_by_key[key] = {
            "entry_pcrc": record.get("entry_pcrc"),
            "sparse_pcrc": record.get("sparse_pcrc"),
        }

    context = {}
    for family in ci_probe.get("families", []):
        key = (
            int(family.get("low32"), 16),
            int(family.get("fs", "0")),
        )
        observation_key = (
            family.get("mode"),
            family.get("wh"),
            int(family.get("fs", "0")),
        )
        context[key] = {
            "mode": family.get("mode"),
            "runtime_address": family.get("addr"),
            "runtime_wh": family.get("wh"),
            "requested_formatsize": int(family.get("fs", "0")),
            "observed_runtime_pcrc": family.get("pcrc"),
            "active_pool": family.get("active_pool"),
            "preferred_palette_matches": int(family.get("preferred_palette_matches", "0")),
            "uniform_replacement_dims": family.get("uniform_repl_dims") == "1",
            "sample_replacement_dims": family.get("sample_repl"),
            "usage": usage_by_key.get(observation_key),
            "emulated_tmem": emulated_tmem_by_key.get(observation_key),
        }

    family_probe_path = hires_path.parent / "hires-tile-family-report.json"
    if family_probe_path.exists():
        report = json.loads(family_probe_path.read_text())
        family = report.get("family", {})
        formatsize = int(family.get("formatsize", 0))
        runtime_wh = f"{family.get('width')}x{family.get('height')}"
        for item in report.get("rows", []):
            upload_low32 = item.get("key")
            if not upload_low32:
                continue
            key = (int(upload_low32, 16), formatsize)
            context.setdefault(
                key,
                {
                    "mode": family.get("mode"),
                    "runtime_address": item.get("addr"),
                    "runtime_wh": runtime_wh,
                    "requested_formatsize": formatsize,
                    "observed_runtime_pcrc": None,
                    "active_pool": None,
                    "preferred_palette_matches": 0,
                    "uniform_replacement_dims": False,
                    "sample_replacement_dims": None,
                    "usage": None,
                    "emulated_tmem": None,
                },
            )

    return context



def parse_bundle_sampled_object_context(bundle_path: Path, hires_path: Path | None = None):
    hires_path = hires_path or (bundle_path / "traces" / "hires-evidence.json")
    data = json.loads(hires_path.read_text())
    sampled_probe = data.get("sampled_object_probe", {})

    context = {}
    runtime_sampled_objects = []
    runtime_sampled_ids = set()
    runtime_sampled_by_id = {}

    def ingest_sampled_object(sampled_object):
        sampled_object_id = sampled_object.get("sampled_object_id")
        if not sampled_object_id:
            return
        formatsize = int(sampled_object.get("formatsize") or 0)
        if sampled_object_id in runtime_sampled_ids:
            existing = runtime_sampled_by_id[sampled_object_id]
            existing_low32s = {
                item.get("value")
                for item in existing.get("upload_low32s", [])
                if item.get("value")
            }
            for upload in sampled_object.get("upload_low32s", []) or []:
                value = upload.get("value")
                if value and value not in existing_low32s:
                    existing.setdefault("upload_low32s", []).append(upload)
                    existing_low32s.add(value)
            existing_pcrcs = {
                item.get("value")
                for item in existing.get("upload_pcrcs", [])
                if item.get("value")
            }
            for upload in sampled_object.get("upload_pcrcs", []) or []:
                value = upload.get("value")
                if value and value not in existing_pcrcs:
                    existing.setdefault("upload_pcrcs", []).append(upload)
                    existing_pcrcs.add(value)
            existing["runtime_ready"] = bool(existing.get("runtime_ready") or sampled_object.get("runtime_ready"))
            target_sampled_object = existing
        else:
            runtime_sampled_ids.add(sampled_object_id)
            runtime_sampled_by_id[sampled_object_id] = sampled_object
            runtime_sampled_objects.append(sampled_object)
            target_sampled_object = sampled_object

        for upload in target_sampled_object.get("upload_low32s", []):
            value = upload.get("value")
            if not value:
                continue
            key = (int(value, 16), formatsize)
            existing = context.setdefault(key, [])
            if not any(obj.get("sampled_object_id") == target_sampled_object["sampled_object_id"] for obj in existing):
                existing.append(target_sampled_object)

    def ingest_runtime_sampled_probe(sampled_probe_payload):
        raw_groups = []
        raw_groups.extend(sampled_probe_payload.get("groups") or [])
        raw_groups.extend(sampled_probe_payload.get("top_groups") or [])
        for group in raw_groups:
            fields = group.get("fields", group)
            family_available = fields.get("family") == "1"
            unique_repl_dims = parse_int_field(fields.get("unique_repl_dims"), 0)
            sample_repl = fields.get("sample_repl")
            draw_class = (fields.get("draw_class") or "").lower()
            has_concrete_family_signal = (
                family_available or
                unique_repl_dims > 0 or
                (sample_repl is not None and sample_repl != "0x0")
            )
            if draw_class == "triangle" and not has_concrete_family_signal:
                continue
            upload_low32s = group.get("upload_low32s")
            if upload_low32s is None:
                upload_low32 = fields.get("upload_low32")
                upload_low32s = [{"value": upload_low32}] if upload_low32 else []
            upload_pcrcs = group.get("upload_pcrcs")
            if upload_pcrcs is None:
                upload_pcrc = fields.get("upload_pcrc")
                upload_pcrcs = [{"value": upload_pcrc}] if upload_pcrc else []
            formatsize = int(fields.get("fs", "0"))
            sampled_object = {
                "sampled_object_id": (
                    f"sampled-fmt{fields.get('fmt')}-siz{fields.get('siz')}-"
                    f"off{fields.get('off')}-stride{fields.get('stride')}-"
                    f"wh{fields.get('wh')}-fs{fields.get('fs')}-low32{fields.get('sampled_low32')}"
                ),
                "candidate_origin": "runtime-sampled-probe",
                "evidence_authority": "runtime-sampled-probe",
                "draw_class": fields.get("draw_class"),
                "cycle": fields.get("cycle"),
                "fmt": fields.get("fmt"),
                "siz": fields.get("siz"),
                "off": fields.get("off"),
                "stride": fields.get("stride"),
                "wh": fields.get("wh"),
                "formatsize": formatsize,
                "sampled_low32": fields.get("sampled_low32"),
                "sampled_entry_pcrc": fields.get("sampled_entry_pcrc"),
                "sampled_sparse_pcrc": fields.get("sampled_sparse_pcrc"),
                "sampled_entry_count": fields.get("sampled_entry_count"),
                "sampled_used_count": fields.get("sampled_used_count"),
                "runtime_ready": bool(fields.get("sampled_entry_pcrc") or fields.get("sampled_sparse_pcrc")),
                "pack_exact_entry_hit": fields.get("entry_hit") == "1",
                "pack_exact_sparse_hit": fields.get("sparse_hit") == "1",
                "pack_family_available": family_available,
                "unique_replacement_dims": unique_repl_dims,
                "sample_replacement_dims": sample_repl,
                "upload_low32s": upload_low32s,
                "upload_pcrcs": upload_pcrcs,
            }
            ingest_sampled_object(sampled_object)

    ingest_runtime_sampled_probe(sampled_probe)

    def ingest_runtime_provenance_log(log_path_value):
        log_path = resolve_artifact_path(bundle_path, log_path_value, artifact_base=hires_path.parent)
        if log_path is None or not log_path.exists():
            return
        if not _path_within(log_path, bundle_path):
            return
        for line in log_path.read_text(errors="replace").splitlines():
            match = PROVENANCE_LINE_RE.search(line)
            if not match:
                continue
            row = match.groupdict()
            if row.get("outcome") != "hit":
                continue
            sampled_low32 = (row.get("key") or "")[-8:].lower()
            if not sampled_low32:
                continue
            pcrc = (row.get("pcrc") or "").lower()
            upload_pcrcs = []
            if pcrc and pcrc != "00000000":
                upload_pcrcs.append({"value": pcrc})
            sampled_object = {
                "sampled_object_id": (
                    f"sampled-fmt{int(row.get('fmt', 0))}-siz{int(row.get('siz', 0))}-"
                    f"off{int(row.get('tmem', '0'), 16)}-stride{int(row.get('line', 0))}-"
                    f"wh{row.get('width')}x{row.get('height')}-fs{int(row.get('formatsize', 0))}-low32{sampled_low32}"
                ),
                "candidate_origin": "runtime-provenance-hit",
                "transport_hint": None,
                "evidence_authority": "runtime-provenance-hit",
                "draw_class": None,
                "cycle": row.get("cycle"),
                "fmt": int(row.get("fmt", 0)),
                "siz": int(row.get("siz", 0)),
                "off": int(row.get("tmem", "0"), 16),
                "stride": int(row.get("line", 0)),
                "wh": f"{row.get('width')}x{row.get('height')}",
                "formatsize": int(row.get("formatsize", 0)),
                "sampled_low32": sampled_low32,
                "sampled_entry_pcrc": pcrc,
                "sampled_sparse_pcrc": pcrc,
                "sampled_entry_count": None,
                "sampled_used_count": None,
                "runtime_ready": True,
                "pack_exact_entry_hit": True,
                "pack_exact_sparse_hit": True,
                "pack_family_available": True,
                "unique_replacement_dims": None,
                "sample_replacement_dims": None,
                "upload_low32s": [{"value": sampled_low32}],
                "upload_pcrcs": upload_pcrcs,
            }
            ingest_sampled_object(sampled_object)

    ingest_runtime_provenance_log(data.get("log_path"))

    def ingest_runtime_provenance_hits(provenance_payload):
        for bucket in provenance_payload.get("top_buckets") or []:
            fields = bucket.get("fields") or {}
            if fields.get("outcome") != "hit":
                continue
            sample_detail = bucket.get("sample_detail") or ""
            detail_fields = parse_detail_fields(sample_detail)
            key_value = detail_fields.get("key")
            if not key_value:
                continue
            sampled_low32 = key_value[-8:].lower()
            formatsize = parse_int_field(detail_fields.get("fs", fields.get("fs")), 0)
            fmt = parse_int_field(detail_fields.get("fmt", fields.get("fmt")), 0)
            siz = parse_int_field(detail_fields.get("siz", fields.get("siz")), 0)
            wh = detail_fields.get("wh", fields.get("wh")) or "0x0"
            off = parse_int_field(detail_fields.get("tmem"), 0)
            stride = parse_int_field(detail_fields.get("line"), 0)
            pcrc = detail_fields.get("pcrc")
            upload_pcrcs = []
            if pcrc and pcrc != "00000000":
                upload_pcrcs.append({"value": pcrc.lower()})
            sampled_object = {
                "sampled_object_id": (
                    f"sampled-fmt{fmt}-siz{siz}-"
                    f"off{off}-stride{stride}-"
                    f"wh{wh}-fs{formatsize}-low32{sampled_low32}"
                ),
                "candidate_origin": "runtime-provenance-hit",
                "transport_hint": None,
                "evidence_authority": "runtime-provenance-hit",
                "draw_class": None,
                "cycle": fields.get("cycle") or detail_fields.get("cycle"),
                "fmt": fmt,
                "siz": siz,
                "off": off,
                "stride": stride,
                "wh": wh,
                "formatsize": formatsize,
                "sampled_low32": sampled_low32,
                "sampled_entry_pcrc": pcrc,
                "sampled_sparse_pcrc": pcrc,
                "sampled_entry_count": None,
                "sampled_used_count": None,
                "runtime_ready": True,
                "pack_exact_entry_hit": True,
                "pack_exact_sparse_hit": True,
                "pack_family_available": True,
                "unique_replacement_dims": None,
                "sample_replacement_dims": None,
                "upload_low32s": [{"value": sampled_low32}],
                "upload_pcrcs": upload_pcrcs,
            }
            ingest_sampled_object(sampled_object)

    # Runtime provenance hits must come from a validated bundle-local log_path.
    # The JSON payload alone is self-authored evidence and is not an authority.

    def matching_runtime_proxies(fmt, siz, stride, wh):
        proxies = []
        for proxy in runtime_sampled_objects:
            if str(proxy.get("fmt")) != str(fmt):
                continue
            if str(proxy.get("siz")) != str(siz):
                continue
            if str(proxy.get("stride")) != str(stride):
                continue
            if proxy.get("wh") != wh:
                continue
            proxies.append(
                {
                    "sampled_object_id": proxy.get("sampled_object_id"),
                    "candidate_origin": proxy.get("candidate_origin"),
                    "evidence_authority": proxy.get("evidence_authority"),
                    "draw_class": proxy.get("draw_class"),
                    "cycle": proxy.get("cycle"),
                    "fmt": proxy.get("fmt"),
                    "siz": proxy.get("siz"),
                    "off": proxy.get("off"),
                    "stride": proxy.get("stride"),
                    "wh": proxy.get("wh"),
                    "formatsize": proxy.get("formatsize"),
                    "sampled_low32": proxy.get("sampled_low32"),
                    "sampled_entry_pcrc": proxy.get("sampled_entry_pcrc"),
                    "sampled_sparse_pcrc": proxy.get("sampled_sparse_pcrc"),
                    "runtime_ready": proxy.get("runtime_ready"),
                }
            )
        return proxies

    family_probe_path = hires_path.parent / "hires-tile-family-report.json"
    if family_probe_path.exists():
        report = json.loads(family_probe_path.read_text())
        family = report.get("family", {})
        formatsize = int(family.get("formatsize", 0))
        observed_fmt = int(family.get("observed_fmt", 0))
        row_bytes = int(family.get("row_bytes", 0))
        top_draw = None
        if report.get("draw_usage_summary"):
            top_draw = report["draw_usage_summary"][0].get("sample", {})
        for item in report.get("parent_surface_checks", []):
            upload_low32 = item.get("upload_key")
            if not upload_low32:
                continue
            for variant in item.get("variants", []):
                if int(variant.get("delta", 0)) != 0:
                    continue
                sampled_size = int(variant.get("sampled_size", 0))
                if sampled_size >= int(family.get("observed_siz", sampled_size)):
                    continue
                sampled_wh = f"{variant.get('sampled_width')}x{variant.get('sampled_height')}"
                runtime_proxies = matching_runtime_proxies(
                    observed_fmt,
                    sampled_size,
                    row_bytes,
                    sampled_wh,
                )
                sampled_object = {
                    "sampled_object_id": (
                        f"sampled-fmt{observed_fmt}-siz{sampled_size}-"
                        f"off0-stride{row_bytes}-wh{sampled_wh}-fs{formatsize}-low32{variant.get('low32')}"
                    ),
                    "candidate_origin": "tile-family-parent-surface",
                    "transport_hint": "same-start-parent-surface",
                    "evidence_authority": "transport-hint-only",
                    "draw_class": top_draw.get("draw_class") if top_draw else None,
                    "cycle": top_draw.get("cycle") if top_draw else None,
                    "fmt": observed_fmt,
                    "siz": sampled_size,
                    "off": 0,
                    "stride": row_bytes,
                    "wh": sampled_wh,
                    "formatsize": formatsize,
                    "sampled_low32": variant.get("low32"),
                    "sampled_entry_pcrc": None,
                    "sampled_sparse_pcrc": None,
                    "sampled_entry_count": None,
                    "sampled_used_count": None,
                    "runtime_ready": False,
                    "pack_exact_entry_hit": False,
                    "pack_exact_sparse_hit": False,
                    "pack_family_available": int(variant.get("family_entry_count", 0)) > 0,
                    "unique_replacement_dims": len(variant.get("active_replacement_dims", [])),
                    "sample_replacement_dims": (variant.get("active_replacement_dims") or [{}])[0].get("dims"),
                    "runtime_proxy_candidates": runtime_proxies,
                    "runtime_proxy_count": len(runtime_proxies),
                    "runtime_proxy_unique": len(runtime_proxies) == 1,
                    "runtime_proxy_identity_mismatch": any(
                        proxy.get("sampled_low32") != variant.get("low32")
                        for proxy in runtime_proxies
                    ),
                    "upload_low32s": [{"value": upload_low32}],
                    "upload_pcrcs": [],
                }
                key = (int(upload_low32, 16), formatsize)
                existing = context.setdefault(key, [])
                if not any(obj.get("sampled_object_id") == sampled_object["sampled_object_id"] for obj in existing):
                    existing.append(sampled_object)

    return context

def classify_family(summary):
    if summary["active_pool"] == "exact":
        return "exact-authoritative"
    if summary["active_entry_count"] == 0:
        return "missing-active-pool"
    if summary["active_unique_repl_dim_count"] == 1:
        if summary["active_unique_palette_count"] == 1:
            return "compat-unique"
        return "compat-repl-dims-unique"
    return "ambiguous-import-or-policy"


def build_family_summary(entries, texture_crc, formatsize):
    family_entries = collect_family_entries(entries, texture_crc)
    exact_entries = [entry for entry in family_entries if entry["formatsize"] == formatsize]
    generic_entries = [entry for entry in family_entries if entry["formatsize"] == 0]
    active_entries = exact_entries if exact_entries else generic_entries
    active_pool = "exact" if exact_entries else "generic"

    palette_counter = Counter(entry["palette_crc"] for entry in active_entries)
    dims_counter = Counter(f"{entry['width']}x{entry['height']}" for entry in active_entries)
    formatsize_counter = Counter(entry["formatsize"] for entry in family_entries)

    summary = {
        "low32": f"{texture_crc:08x}",
        "formatsize": formatsize,
        "family_entry_count": len(family_entries),
        "exact_formatsize_entries": len(exact_entries),
        "generic_formatsize_entries": len(generic_entries),
        "active_pool": active_pool,
        "active_entry_count": len(active_entries),
        "active_unique_checksum_count": len({entry["checksum64"] for entry in active_entries}),
        "active_unique_palette_count": len(palette_counter),
        "active_unique_repl_dim_count": len(dims_counter),
        "active_palette_crc_counts": [
            {"palette_crc": f"{palette_crc:08x}", "count": count}
            for palette_crc, count in palette_counter.most_common()
        ],
        "active_replacement_dims": [
            {"dims": dims, "count": count}
            for dims, count in dims_counter.most_common()
        ],
        "family_formatsizes": [
            {"formatsize": fs, "count": count}
            for fs, count in sorted(formatsize_counter.items(), key=lambda item: (item[0], item[1]))
        ],
        "sample_checksums": [
            f"{entry['checksum64']:016x}"
            for entry in active_entries[:10]
        ],
    }
    summary["recommended_tier"] = classify_family(summary)
    return summary


def index_cache_entries(cache_path: Path):
    """Index a cache's entries by (checksum64, formatsize), plus formatsize-0 entries by checksum64."""
    exact_index = {}
    generic_index = {}
    for entry in parse_cache_entries(cache_path):
        checksum64 = int(entry.get("checksum64", 0))
        formatsize = int(entry.get("formatsize", 0))
        exact_index[(checksum64, formatsize)] = entry
        if formatsize == 0 and checksum64 not in generic_index:
            generic_index[checksum64] = entry
    return {"cache_path": Path(cache_path), "exact_index": exact_index, "generic_index": generic_index}


def collect_family_entries(entries, texture_crc):
    if isinstance(entries, dict):
        return list(entries.get(texture_crc, []))
    return [entry for entry in entries if entry["texture_crc"] == texture_crc]


def index_entries_by_texture_crc(entries):
    indexed = {}
    for entry in entries:
        indexed.setdefault(int(entry["texture_crc"]), []).append(entry)
    return indexed


GL_TEXFMT_GZ = 0x80000000
GL_RGB = 0x1907
GL_COLOR_INDEX = 0x1900
GL_COLOR_INDEX8_EXT = 0x80E5
GL_RGBA = 0x1908
GL_LUMINANCE = 0x1909
GL_UNSIGNED_BYTE = 0x1401
GL_UNSIGNED_SHORT_4_4_4_4 = 0x8033
GL_UNSIGNED_SHORT_5_5_5_1 = 0x8034
GL_UNSIGNED_SHORT_5_6_5 = 0x8363
GL_RGB8 = 0x8051
GL_RGBA8 = 0x8058


def _expand_4_to_8(value):
    return ((value & 0xF) << 4) | (value & 0xF)


def _expand_5_to_8(value):
    value &= 0x1F
    return ((value << 3) | (value >> 2)) & 0xFF


def _expand_6_to_8(value):
    value &= 0x3F
    return ((value << 2) | (value >> 4)) & 0xFF


def expected_decoded_size(entry):
    fmt = entry.get("texture_format")
    pixel_type = entry.get("pixel_type")
    internal_format = entry.get("format")
    width = int(entry.get("width", 0))
    height = int(entry.get("height", 0))
    if width <= 0 or height <= 0:
        return 0
    bpp = 0
    if fmt == GL_COLOR_INDEX and pixel_type == GL_UNSIGNED_BYTE:
        bpp = 1
    elif fmt == GL_RGBA and pixel_type == GL_UNSIGNED_BYTE:
        bpp = 4
    elif fmt == GL_RGB and pixel_type == GL_UNSIGNED_BYTE:
        bpp = 3
    elif fmt == GL_RGB and pixel_type == GL_UNSIGNED_SHORT_5_6_5:
        bpp = 2
    elif fmt == GL_RGBA and pixel_type in (GL_UNSIGNED_SHORT_4_4_4_4, GL_UNSIGNED_SHORT_5_5_5_1):
        bpp = 2
    elif fmt == GL_LUMINANCE and pixel_type == GL_UNSIGNED_BYTE:
        bpp = 1
    elif internal_format == GL_RGBA8:
        bpp = 4
    elif internal_format == GL_RGB8:
        bpp = 3
    return width * height * bpp if bpp else 0


def read_entry_blob(cache_path: Path, entry):
    """Return one entry's stored blob from its spool, inline bytes or `cache_path` offset."""
    if entry.get("inline_blob"):
        return entry.get("blob", b"")
    data_offset = entry.get("data_offset")
    data_size = entry.get("data_size")
    if data_offset is None or data_size is None:
        raise ValueError("Entry is missing blob location metadata.")
    spool = entry.get("blob_spool")
    if spool is not None:
        blob = spool.read(int(data_offset), int(data_size))
    else:
        with Path(cache_path).open("rb") as fp:
            fp.seek(int(data_offset))
            blob = fp.read(int(data_size))
    if len(blob) != int(data_size):
        raise ValueError("Failed to read full entry blob.")
    return blob


def decompress_entry_blob(entry, blob):
    if (int(entry.get("format", 0)) & GL_TEXFMT_GZ) == 0:
        return blob
    expected_size = expected_decoded_size(entry)
    if expected_size == 0:
        raise ValueError("Unsupported compressed entry format.")
    pixel_data = zlib.decompress(blob)
    if len(pixel_data) != expected_size:
        return pixel_data
    return pixel_data


def decode_pixels_rgba8(entry, pixel_data):
    width = int(entry.get("width", 0))
    height = int(entry.get("height", 0))
    pixel_count = width * height
    fmt = int(entry.get("texture_format", 0))
    pixel_type = int(entry.get("pixel_type", 0))
    internal_format = int(entry.get("format", 0))
    rgba = bytearray(pixel_count * 4)

    if fmt == GL_RGBA and pixel_type == GL_UNSIGNED_BYTE:
        if len(pixel_data) < len(rgba):
            raise ValueError("RGBA8 pixel payload too small.")
        return bytes(pixel_data[:len(rgba)])

    if fmt == GL_RGB and pixel_type == GL_UNSIGNED_BYTE:
        if len(pixel_data) < pixel_count * 3:
            raise ValueError("RGB8 pixel payload too small.")
        for i in range(pixel_count):
            rgba[4 * i + 0] = pixel_data[3 * i + 0]
            rgba[4 * i + 1] = pixel_data[3 * i + 1]
            rgba[4 * i + 2] = pixel_data[3 * i + 2]
            rgba[4 * i + 3] = 255
        return bytes(rgba)

    if fmt == GL_RGB and pixel_type == GL_UNSIGNED_SHORT_5_6_5:
        if len(pixel_data) < pixel_count * 2:
            raise ValueError("RGB565 pixel payload too small.")
        for i in range(pixel_count):
            value = pixel_data[2 * i + 0] | (pixel_data[2 * i + 1] << 8)
            rgba[4 * i + 0] = _expand_5_to_8((value >> 11) & 0x1F)
            rgba[4 * i + 1] = _expand_6_to_8((value >> 5) & 0x3F)
            rgba[4 * i + 2] = _expand_5_to_8(value & 0x1F)
            rgba[4 * i + 3] = 255
        return bytes(rgba)

    if fmt == GL_RGBA and pixel_type == GL_UNSIGNED_SHORT_5_5_5_1:
        if len(pixel_data) < pixel_count * 2:
            raise ValueError("RGBA5551 pixel payload too small.")
        for i in range(pixel_count):
            value = pixel_data[2 * i + 0] | (pixel_data[2 * i + 1] << 8)
            rgba[4 * i + 0] = _expand_5_to_8((value >> 11) & 0x1F)
            rgba[4 * i + 1] = _expand_5_to_8((value >> 6) & 0x1F)
            rgba[4 * i + 2] = _expand_5_to_8((value >> 1) & 0x1F)
            rgba[4 * i + 3] = 255 if (value & 1) else 0
        return bytes(rgba)

    if fmt == GL_RGBA and pixel_type == GL_UNSIGNED_SHORT_4_4_4_4:
        if len(pixel_data) < pixel_count * 2:
            raise ValueError("RGBA4444 pixel payload too small.")
        for i in range(pixel_count):
            value = pixel_data[2 * i + 0] | (pixel_data[2 * i + 1] << 8)
            rgba[4 * i + 0] = _expand_4_to_8((value >> 12) & 0xF)
            rgba[4 * i + 1] = _expand_4_to_8((value >> 8) & 0xF)
            rgba[4 * i + 2] = _expand_4_to_8((value >> 4) & 0xF)
            rgba[4 * i + 3] = _expand_4_to_8(value & 0xF)
        return bytes(rgba)

    if fmt == GL_LUMINANCE and pixel_type == GL_UNSIGNED_BYTE:
        if len(pixel_data) < pixel_count:
            raise ValueError("L8 pixel payload too small.")
        for i in range(pixel_count):
            value = pixel_data[i]
            rgba[4 * i + 0] = value
            rgba[4 * i + 1] = value
            rgba[4 * i + 2] = value
            rgba[4 * i + 3] = 255
        return bytes(rgba)

    if internal_format == GL_RGBA8 and len(pixel_data) >= len(rgba):
        return bytes(pixel_data[:len(rgba)])

    raise ValueError("Unsupported pixel format for RGBA8 decode.")


def find_cache_entry(entries, checksum64, formatsize):
    exact = None
    generic = None
    for entry in entries:
        if int(entry.get("checksum64", 0)) != int(checksum64):
            continue
        entry_formatsize = int(entry.get("formatsize", 0))
        if entry_formatsize == int(formatsize):
            exact = entry
        elif entry_formatsize == 0:
            generic = entry
    return exact or generic


def decode_entry_rgba8(cache_path: Path, entry):
    blob = read_entry_blob(cache_path, entry)
    pixel_data = decompress_entry_blob(entry, blob)
    return decode_pixels_rgba8(entry, pixel_data)
