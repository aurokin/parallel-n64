# SPDX-License-Identifier: MIT
"""Images that a source pack stores under the wrong texture's key.

The converter leaves these out, so the game's own texture shows instead of a picture of something else. An entry
names the key and the image together: a release of the pack that corrects the picture keeps it, and every release
with the same mistake is covered. --keep-known-bad-images converts the pack as it was shipped.
"""
import hashlib

from hires_pack_common import decode_entry_rgba8

# (checksum64, image_hash()) -> what is wrong. An entry needs evidence from three sides: the game's own texture for the
# key, the pack's picture, and GLideN64 showing the same fault with the same pack.
KNOWN_BAD_IMAGES = {
    (0x0000000035B459BD, '236f9d7eed548e8733dd22f87742c9b392ff4f4e8308de84ac4bb929bcb5435c'):
        "Paper Mario Redone HD 4.0.1: Star Haven's floor turns orange halfway to the horizon. The key is the floor's "
        "second detail level, which the game draws blue; the image has the colour of the fourth.",
}


def image_hash(width, height, rgba):
    """SHA-256 over the size and the decoded RGBA8 texels, the same for every container and compression."""
    return hashlib.sha256(f'{width}x{height}\n'.encode() + rgba).hexdigest()


def leave_out_known_bad(entries, cache_path, known=None):
    """Returns the entries to convert, and a report item for each one left out."""
    known = KNOWN_BAD_IMAGES if known is None else known
    keys = {checksum64 for checksum64, _ in known}
    kept, left_out = [], []
    for entry in entries:
        checksum64 = int(entry.get('checksum64') or 0)
        reason = None
        if checksum64 in keys:
            rgba = decode_entry_rgba8(cache_path, entry)
            reason = known.get((checksum64, image_hash(entry['width'], entry['height'], rgba)))
        if reason is None:
            kept.append(entry)
        else:
            left_out.append({'checksum64': f'{checksum64:016x}', 'formatsize': int(entry.get('formatsize') or 0),
                             'reason': reason})
    return kept, left_out
