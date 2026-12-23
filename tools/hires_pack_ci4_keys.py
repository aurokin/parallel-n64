# SPDX-License-Identifier: MIT
"""Which palette bytes a source pack's CI4 keys cover.

GLideN64 can dump and look up 4-bit colour-indexed textures in two ways. The normal key of a texture drawn with
palette bank k covers bank k. With txHresAltCRC on, it covers bank 2k of a table whose second half is empty. A file
name does not say which way its key was made, and a pack looked up the wrong way misses every bank but 0.

A package therefore carries one mark for all of its keys (record_flags bit 1). Packs known to need it are named here
by a hash of their CI4 keys, which is the same for every container and converter version. Any other pack gets normal
keys unless --ci4-palette-keys says otherwise.
"""
import hashlib

RECORD_FLAG_ALTERNATIVE_CI4_KEYS = 1 << 1
CI4_FORMATSIZE = 2

# Hash of the CI4 keys -> the pack. An entry needs evidence: keys seen while playing the game that only the
# alternative rule finds in the pack, and none that only the normal rule finds.
ALTERNATIVE_KEY_PACKS = {
    'd0a515d35b0bfe77679d73518fc577b50b6f936f75241d4f26e49f3fa8461a75': 'Star Fox 64, Razius resource pack',
    'c61c6f572315019e9173d5b53838de5d679d05475a9f96b7f0c3846fb6cc0873': 'Sin and Punishment, vanit English translation',
    'f8d1a81c4f590455a8f4c710a23fa401c0cb662a9ddf4108de3444d36aa3c1dc': 'Castlevania: Legacy of Darkness, gitech',
}


def ci4_key_hash(records):
    """SHA-256 over the distinct CI4 checksum64 keys of a package's records, sorted, one hex line each."""
    keys = {
        int(str(candidate.get('legacy_checksum64') or '0'), 16)
        for record in records
        for candidate in record.get('asset_candidates', [])
        if int(candidate.get('legacy_formatsize') or 0) == CI4_FORMATSIZE
    }
    return hashlib.sha256(''.join(f'{key:016x}\n' for key in sorted(keys)).encode()).hexdigest()


def mark_ci4_keys(records, choice='auto'):
    """Marks every record when the pack has alternative keys. Returns the kind and why it was chosen, for the report."""
    if choice == 'auto':
        known = ALTERNATIVE_KEY_PACKS.get(ci4_key_hash(records))
        kind, reason = ('alternative', f'known pack: {known}') if known else ('normal', 'default')
    else:
        kind, reason = choice, 'requested'
    for record in records:
        flags = int(record.get('record_flags', 0) or 0) & ~RECORD_FLAG_ALTERNATIVE_CI4_KEYS
        record['record_flags'] = flags | (RECORD_FLAG_ALTERNATIVE_CI4_KEYS if kind == 'alternative' else 0)
    return {'kind': kind, 'reason': reason}
