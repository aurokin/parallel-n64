# ADR-0043: Packs are read as they are published

- Status: Accepted; the pictures-equal and speed checks under Verification
  are recorded there as they are run
- Date: 2026-12-24
- Supersedes: [ADR-0007](0007-pack-pipeline-phrb-only.md)

## Context

[ADR-0007](0007-pack-pipeline-phrb-only.md) made `.phrb` the only form the core
reads, so that every pack passes the converter first. In play this is the
largest cost of a texture pack: a player who extracts a pack where the folder
name suggests sees no texture, only a message naming a Python command.

Most packs are published as GLideN64 texture storage (`.hts`). Its reasons in
ADR-0007 no longer hold for that form:

- Layout: the file has one index and one record per texture, in two known
  variants. The converter already reads both.
- Fallback: a converted `.hts` pack becomes family records with the file's own
  checksum and formatsize. The core can build the same entries from the file.
  Which draw finds which texture does not change.
- Payload: the pixels in a `.phrb` made from a `.hts` are the file's bytes.

## Decision

1. The core reads `.phrb` packages and `.hts` caches. An entry made from a
   `.hts` record equals the one its conversion would give: key, size, pixel
   form, the kind of palette key ([ADR-0041](0041-one-kind-of-ci4-palette-key-per-package.md))
   and the known-bad picture left out. The converter remains, for forms the
   core does not read, for curation and for smaller files.
2. Every GLideN64/Rice or Jabo identity source ADR-0007 accepted stays
   accepted. Pack policy still happens in conversion and curation, not as
   scene-specific runtime rules.
3. **Order.** One place is used, the first that has a pack for the game:
   1. `.phrb` files in `system/parallel-n64/hires/`, as in
      [ADR-0024](0024-pack-selection-identity.md);
   2. `.hts` caches in `hires/`: any file named
      `<GLideN64 name>_HIRESTEXTURES.hts`, up to six folders down, so an
      archive can be extracted there as it is; and any `.hts` directly in the
      game's own folder. In byte order of their paths, later ones win;
   3. `system/Mupen64plus/cache/<GLideN64 name>_HIRESTEXTURES.hts`, where
      the Mupen64Plus-Next core keeps it.

   A package keeps caches out because it is often made from one of them, with
   pictures left out on purpose. A name that two games share (CPSJ, CP2J)
   selects a cache only in the game's own folder.
4. **The pack is never written to, moved or renamed.**
5. **A pack is untrusted data.** Every count, offset and size is checked
   against the file and the limits of the [PHRB reader](../../tools/PHRB_FORMAT.md)
   before it is used, in 64 bits. A record that fails is left out and counted;
   a file without a usable index or texture is rejected with its reason.
6. **A game does not wait for its pack.** The search and the index run on a
   thread of their own. A start waits for it at most 250 ms, which covers
   packages and indexed caches; after that the game runs and the pack is
   attached at a frame boundary, by the path that already served turning the
   option on during a game. The thread owns its inputs and touches neither
   the renderer nor the emulated machine, so loading a state does not concern
   it. Closing the game asks it to stop and waits for the read in progress.
   Under the `sync` load policy, which every harness run selects
   ([ADR-0029](0029-presented-pass-work-never-stalls-the-frame.md)), the start
   waits for the whole pack. A message tells the player only once the search
   has found files for this game.
7. **An index file.** A `.hts` describes each texture beside its pixels, so
   indexing one reads all over the file. When that took longer than 200 ms the
   result is written to `<pack>.index`. It is used only while the pack's size,
   modification time and own index are the ones it was made from, its checksum
   holds and every record passes the checks of item 5. It is written under a
   temporary name and renamed. It may be deleted at any time; without it, or
   in a folder that cannot be written, a start only takes longer.
8. The start message names the pack and its folder.
9. **The `.htc` form.** It is one gzip stream, so no texture in it can be read
   without everything before it. The first start unpacks it in the background
   into `<pack>.htc.unpacked`, which has the `.hts` form and is then read in
   place like one. The end of that file holds the size and modification time of
   the pack it was made from; a copy without a matching end is made again. It is
   written under a temporary name and renamed, may be deleted at any time, and
   leaves 1 GiB of the disk free. Unlike the index file it is needed: in a
   folder that cannot be written, or without the space, the pack is refused and
   the message says why. A `.htc` counts only where there is no `.hts`, since
   packs are often published in both forms.

10. **Folders of pictures.** A folder in `hires/` is a pack when a picture in
    it is named `<GLideN64 name>#...`, or when it has the game's name and holds
    pictures named the Rice way for some game; so is
    `system/Mupen64plus/hires_texture/<GLideN64 name>/`. It counts only where
    there is no `.phrb`, `.hts` or `.htc`. The files stay where they are and are
    decoded when a draw needs them, on the loader's threads. Names, order,
    pairs of colour and alpha files and the alpha of intensity textures follow
    the rules the converter has (`tools/hires_pack_loose_png.py`), so a folder
    and its conversion give the same pictures. The start reads the size from
    every file's header and keeps the sizes in `<folder>.index`, under the rules
    of item 7; that file belongs to the pack as long as the file names are the
    same. Pictures that could not be used are read again at every start, so one
    that is repaired appears. PNG is decoded by code of our own
    (`texture_image_file.hpp`), since the renderer has no dependency but zlib.

11. **Project64 packs.** Their pictures are named by the MD5 of the texture and
    not by game, but Project64 wants them in a folder with the ROM's name. A
    folder below `hires/` that has the game's name and holds such pictures is a
    pack; of 20 such archives we have, 11 bring that folder. One without the
    name is pointed out when nothing else is installed. The rules are those of
    `tools/hires_pack_jabo.py`. The packs also use DDS (DXT1, DXT3, DXT5, 32-bit)
    and JPEG files, sequential and progressive. Those are decoded by our own code
    too, for the same reason. JPEG leaves rounding to the decoder, so its texels can differ
    slightly from those of a conversion; all others are equal.

## Consequences

- Extracting a pack below `hires/` is enough. "Use Texture Packs" still turns
  all of this off.
- Someone who kept a pack for another core in `Mupen64plus/cache` sees it here
  without doing anything.
- Evidence for a run names the pack file, whichever form it has.
- A `.htc` pack takes the disk space of its unpacked copy as well as its own.
- Glide64 `.dat` caches are still a conversion input; the message says so.
- A folder of pictures takes longer per texture than a `.hts` with stored
  pixels: a PNG has to be decompressed and its rows rebuilt. Converting it is an
  optimisation now, not a requirement.

## Verification

- Unit: `emu.unit.hires_hts_cache` (both variants, every truncation, every
  byte damaged, the index file, unpacking `.htc`, cancelling); `emu.unit.hires_folder_pack` (every PNG form,
  JPEG and DDS, damaged files, names and pairs, the size file); `emu.unit.hires_cache_path`
  (order and names).
