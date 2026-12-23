# ADR-0041: A package has one kind of CI4 palette key

- Status: Accepted (December 23, 2026)

## Context

GLideN64 keys a 4-bit colour-indexed texture by its texels and its palette. With
`txHresAltCRC` on, it takes the palette from another place: for bank *k* it reads
bank 2*k* of a 512-entry table whose second half is empty. Bank 0 has the same
key either way, and banks 8 to 15 have one key for any palette. A pack made that
way does not say so, and with the normal key only its bank 0 is found.

Of the packs whose keys we compared with those of the running games, three need
the alternative key: Razius's Star Fox 64 pack, vanit's English Sin and
Punishment and gitech's Castlevania: Legacy of Darkness. Every other pack that
could be decided is normal.

## Decision

1. A package has CI4 keys of one kind, marked in its records
   ([format](../../tools/PHRB_FORMAT.md)). No mark means normal keys.
2. The core computes the package's kind only. It never tries the other kind after
   a miss: a wrong picture is worse than a missing one, and alternative keys of
   banks 8 to 15 do not name a palette.
3. A package that mixes both kinds is rejected. So is a package of the other kind
   than those loaded before it.
4. The converter sets the mark for packs it knows by a hash of their CI4 keys
   (`tools/hires_pack_ci4_keys.py`), or as `--ci4-palette-keys` says. The core
   has no list of packs and does not count hits to guess the kind.

## Consequences

- The three packs must be converted again. Their pictures are the same bytes.
- A pack with alternative keys that the list does not name keeps missing its
  textures until it is converted with `--ci4-palette-keys alternative`.
- Packages with normal keys are looked up as before.
