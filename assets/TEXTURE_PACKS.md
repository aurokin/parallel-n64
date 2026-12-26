# Texture Pack Sources And Conversion

Texture packs and generated packages are local, untracked inputs. This file
records portable source provenance and the conversion contract; it does not
record which private host currently stores an artifact.

The converter, PHRB format and this conversion documentation are MIT; see
[`tools/LICENSE-hires-converter`](../tools/LICENSE-hires-converter) and the
[covered converter files](../tools/README.md#license). Texture artwork retains
its own rights.

## Format Contract

- The core reads packs as they are published, GLideN64 `.hts` and `.htc` caches,
  folders of Rice-named pictures and Project64 packs, as well as `.phrb` packages
  ([ADR-0043](../docs/adr/0043-packs-are-read-as-they-are-published.md)). The
  "Use Texture Packs" core option is on by default. Below the frontend's system
  directory, the first of these places that has a pack for the game is used:
  1. `parallel-n64/hires/<ident>.phrb` for a single package, and/or
     `parallel-n64/hires/<ident>/` for multiple top-level `*.phrb` files;
  2. `<GLideN64 name>_HIRESTEXTURES.hts` in `parallel-n64/hires/` or up to six
     folders below it, whatever those are called, so an archive can be
     extracted there; and any top-level `.hts` in `parallel-n64/hires/<ident>/`;
  3. the same with `.htc`;
  4. a folder in `parallel-n64/hires/` with a picture named
     `<GLideN64 name>#<CRC>#...` up to six folders down, or a folder
     `parallel-n64/hires/<ident>/` with pictures named that way for any game;
     and for Project64 packs, whose pictures are named by 32 hex digits, a folder
     `<ident>` or `<GLideN64 name>` up to six folders down that holds them. One
     whose folders do not have the ROM's name has to be renamed, or put into
     `parallel-n64/hires/<ident>/`;
  5. `Mupen64plus/cache/<GLideN64 name>_HIRESTEXTURES.hts`, then `.htc`, then the
     folder `Mupen64plus/hires_texture/<GLideN64 name>/`.
  Matching is ASCII case-insensitive. Matching `.phrb` files load first in byte
  order, then matching directories in byte order, each with its files in byte
  order; caches and folders load in byte order of their paths. Dotfiles and other games'
  packs are skipped. Later packs win on equal keys; an add-on should sort after
  the full pack it modifies.
- A pack of many thousand textures takes a few seconds to index on a slow
  disk. The game starts meanwhile, the textures appear when it is done, and the
  result is kept beside the pack as `<pack>.index`. A `.htc` is unpacked once
  into `<pack>.htc.unpacked`, which is as large as the textures in it. Both
  files may be deleted at any time. The pack itself is never changed.
- Folders of pictures are read by the rules under
  [Loose PNG packs](#loose-png-packs), with `--loose-png-alpha full`, or
  [Jabo packs](#jabo-packs) when most names are an MD5.
- `<ident>` starts with the ROM header's 20-byte Name, stopped at the first
  NUL and trimmed of trailing spaces. Replace `:` and `/` with `-`, as GLideN64
  does: `Turok 3: Shadow of O` becomes `Turok 3- Shadow of O` and
  `WCW / nWo  REVENGE` becomes `WCW - nWo  REVENGE`.
  Use the four-character game code instead for CPSJ and CP2J (Japanese
  Stadium games with Western-shared Names), blank Names, non-ASCII or
  unprintable Names, or Names containing `<>"\|?*`. If that code is not
  printable ASCII either, no package is selected. NP3E still uses
  `POKEMON STADIUM 2`. There is no region, revision or CRC restriction.
  Hacks retaining a base game's header select its packs too; this is deliberate.
- Punctuation and space differences are diagnostic only. `Mario Kart 64/`
  does not match `MARIOKART64`, and `FZEROX.phrb` does not match `F-ZERO X`.
  A notification names a close-but-wrong entry instead of silently loading it.
  For CPSJ/CP2J, a shared GLideN64-name entry is a pack for a different game,
  so the notification does not suggest renaming it.
- Mixing is visible: the log lists each package's unique runtime key count
  (`records`) and `hidden_by_later`. A package with more than half its keys
  replaced by later packages produces one warning per content load. Keys are
  Rice checksum64 + formatsize + selector, or Jabo MD5, counted in separate
  namespaces. Rice and Jabo do not hide each other; at draw time Rice wins
  before Jabo is tried, so cross-lane competition cannot be diagnosed this way.
- A texture is looked up at the size of its tile. A flat picture whose tile is
  one texel larger than the part that shows is then looked up at that part's
  size too, so a pack may hold it under either
  ([ADR-0006](../docs/adr/0006-replacement-identity.md)).
- `PARALLEL_RDP_HIRES_CACHE_PATH` overrides game scoping. It loads only the
  named `.phrb`, `.hts` or `.htc` file, or the sorted top-level `*.phrb` files in the
  named directory (without any, its `*.hts` files, then its `*.htc` files). Any other path, including an extension-less file, logs
  `Hi-res replacement cache load failed` and renders native textures.
- `tools/hts2phrb.py --cache <input>` converts these inputs offline:
  - GlideN64/GLideNHQ `.hts` or `.htc` caches, or a directory holding one.
  - Loose Rice-named PNG directories (Rice and GLideN64 PNG releases). Pass
    the texture folder, normally `hires_texture/<ROM name>`; it is used when
    the directory holds no cache file. See [Loose PNG packs](#loose-png-packs).
  - Project64/Jabo packs named by 32-digit MD5. Pass the texture folder; it
    is converted as Jabo when its MD5 names outnumber its Rice names. See
    [Jabo packs](#jabo-packs).
  - Glide64 `*_HIRESTEXTURES.dat` caches, only with
    `--accept-glide64-pow2-padding`. Glide64 stores every texture padded to
    power-of-two size by edge replication and does not record the original
    size, so non-power-of-two textures convert at the wrong scale. Prefer the
    same pack's Rice PNG or GLideN64 release.
- A pack whose 4-bit textures show the wrong picture or stay native may be made
  with GLideN64's "alternative method for High-Res Checksums". Convert it with
  `--ci4-palette-keys alternative`; `normal` forces the usual keys. The default,
  `auto`, knows three such packs and takes every other pack as normal
  ([ADR-0041](../docs/adr/0041-one-kind-of-ci4-palette-key-per-package.md)).
- Rice `_ci.bmp` textures keep one byte per palette index (CI4 or CI8); the
  renderer colours them with the live TMEM TLUT, ignoring the BMP preview palette.
  In the existing v7 asset fields, `format=GL_COLOR_INDEX8_EXT (0x80e5)`
  (with the zlib flag when compressed, as for RGBA), `texture_format=GL_COLOR_INDEX (0x1900)`, and
  `pixel_type=GL_UNSIGNED_BYTE (0x1401)` identify this encoding.
  Older cores cannot decode indexed assets.
- Not convertible: port-specific folders such as Dolphin `tex1_*` or rt64
  names, which the loose loaders skip by name.
- Packages are PHRB version 7, or version 8 when they hold Jabo records.
  Version 8 appends a key kind (0 Rice, 1 Jabo MD5) and a 16-byte key to
  every record; Jabo records have zero format, size and view fields and one
  version-7 asset. Rice-only conversions stay byte-identical version 7.
  Cores without Jabo support reject version 8 packages. The byte layout,
  load checks and limits are in [PHRB format](../tools/PHRB_FORMAT.md); the
  core rejects a package that fails any check as a whole and logs why.
- ROMs, pack archives, extracted caches, and generated packages are never
  committed.
- Record the source URL and archive SHA-256 before promoting a new source.

## Install And Load Diagnostics

A pack that is a `.hts`, a `.htc` or a folder of pictures needs no conversion:
extract it into `<system>/parallel-n64/hires/` and start the game.
Archives themselves are not read; a message names one that seems meant for the
game.

For Glide64 `.dat` packs, extract the pack and run the converter with your ROM and the
frontend's system directory:

```sh
python3 tools/hts2phrb.py --cache "extracted/SUPER MARIO 64_HIRESTEXTURES.dat" \
  --rom "roms/Super Mario 64.z64" --install "system" --accept-glide64-pow2-padding
```

This checks the pairing before conversion and installs to
`<system>/parallel-n64/hires/<ident>/<source stem>.phrb`, printing the path.
ROM headers are read from `.z64`, `.v64` and `.n64` byte orders, or the first
member with one of those extensions in ZIP archive order. ROM data is never
extracted or modified. Pack archives must be extracted first.

If the source directory contains a Jabo supported-ROM list in `pack.xml`
(`supported/rdb`) or `roms.ini` (`[Supported] CRC`), the ROM's header CRC pair
and country must be listed. Jabo packs without a supported-ROM list accept any
ROM with a notice and report method `jabo-unlisted`, because their texture-content
MD5 keys only match textures used by the game. Otherwise the cache stem without
`_HIRESTEXTURES` or dominant Rice filename prefix must equal the ROM ident,
case-insensitively. `--rom-name` selects loose input textures; it does not
override this pairing check. A label such as `Mario Kart 64` therefore refuses
`MARIOKART64`, and `POKEMON STADIUM 2` refuses a CP2J ROM. Review the pairing
and pass `--force-target` only when you intend that mismatch.

Use `--name <name>` to name the installed package and `--replace` to overwrite
an existing file. The converter lists other packages already in the target
folder: later names win. Its JSON report records source label/list, ROM header
fields, ident, target path, match method (`exact`, `allowlist`, `jabo-unlisted`, `forced`) and
whether a mismatch was forced in `install`. Metadata lists must be inside the
source directory you pass, so pass the extracted pack root if it holds both
metadata and a texture subfolder.

`--install` requires `--rom`; `--rom`, `--name`, `--force-target` and `--replace`
require `--install`. Without install mode, conversion still writes to
`--output-dir` (or its existing artifacts default) for manual copying and
tooling. In install mode the report and working files are kept only with
`--output-dir`, `--reuse-existing` or `--stdout-format json`.
There is no core pack picker or automatic conversion.

The existing notification path uses `SET_MESSAGE_EXT` (with `SET_MESSAGE`
fallback), once per event per content load. On success it reports the pack's
file name and folder, how many more packs load, the texture count and the memory budget (or “unlimited memory budget” for
the explicit tooling override). A mostly hidden package also warns once. So does
a pack of which no texture was asked for in its first 3,600 frames: it was made
for another game or version, or for another way of naming textures.
When no package loads, a near miss takes priority over an unconverted hint,
then an unusable header identity, then “no pack”. Rejected packages, GPU support,
memory pressure and read failures retain their independent memory diagnostics.

Unconverted hints use the GLideN64 Name ident, even for code-selected carts:
a matching `hires/<ident>/` below the system directory that holds pictures or
DDS files but none with a Rice name, and no PHRB, HTS or HTC. The Mupen64plus
locations are checked only at their exact paths, without listing them.
These sources and punctuation near misses are never runtime inputs. An explicit
`PARALLEL_RDP_HIRES_CACHE_PATH` bypasses this discovery and its hints.

## Memory And Disk

The converter streams texture data, so peak memory does not grow with the
total size of the pack's textures:

- `.hts` blobs are read by offset from the cache file while the package is
  written. The cache is never loaded whole.
- Loose PNG, Jabo, Glide64 `.dat`, and `.htc` inputs are decoded or
  decompressed in one pass. Each blob goes to an unlinked scratch file in the
  output directory, which disappears when the process exits. These inputs need
  free disk space for about the package size twice: once for the scratch file
  and once for the package.
- At most two textures per decoder process are in flight. Each process holds
  about one decoded texture. `--loose-png-workers` lowers the process count.

Per-entry manifests and reports stay in memory, at about 20 KB per cache
entry. For example, a 43,000-entry pack peaks below 1 GB.

## Loose PNG Packs

```sh
python3 tools/hts2phrb.py --cache "hires_texture/SUPER MARIO 64" \
  --output-dir artifacts/hts2phrb/sm64-png
```

The loader reproduces the records GLideNHQ (`TxHiResCache`/`TxHiResLoader`)
would write to a cache from that folder:

- Names must be `<ROM>#<CRC>#<fmt>#<siz>[#<PALCRC>]_<suffix>` with suffix
  `all.png`, `allciByRGBA.png`, `ciByRGBA.png`, `rgb.png`, `rgb.bmp`,
  `a.png` or `a.bmp`, or a `$` wildcard form (`#<CRC>#<fmt>#<siz>#$_`,
  `#$#<fmt>#<siz>#<PALCRC>_`). The key is `PALCRC << 32 | CRC` (the
  palette-only form keys on `PALCRC`) and the formatsize is `fmt | siz << 8`.
  A CI texture with no palette field, or with `$` there, keys on `CRC` alone.
  At a CI draw the core looks for the full key, then the palette alone, then
  the texels alone, the order GLideNHQ uses.
- `<ROM>` defaults to the most common prefix in the folder. Rice-era packs
  often use Rice's game names (`Mario Kart 64`) instead of the ROM header
  name; the key does not depend on it. Override it with `--rom-name`.
- Subfolders are searched; names starting with `.` or `~!~` are skipped. The
  first loadable file for a key and formatsize wins.
- `_rgb` + `_a` pairs take alpha from the red channel of `_a`; `_rgb` alone is
  opaque. fmt 4 (I) textures without alpha get alpha `(R + G + B) / 3`.
- `--loose-png-alpha full` (default) matches GlideN64's
  `txHiresFullAlphaChannel=True`. `rice` matches `False`, the libretro
  default, which rounds alpha and fills transparent texels for fmt 0/siz 2
  and CI textures.
- `source-input-report.json` in the output directory lists every skipped file
  and its reason.

Deliberate differences from current GLideNHQ, which this converter treats as
GLideNHQ defects:

- Name matching is case-insensitive, as GLideNHQ behaves on Windows. On other
  systems it requires exact case.
- Traversal is depth-first in case-insensitive name order (the NTFS order), so
  duplicate resolution is deterministic. GLideNHQ uses directory order.
- `_rgb`/`_a` partners are resolved in the file's own folder. Current
  GLideNHQ checks for the partner relative to the process working directory
  and so drops these pairs; the older GlideHQ changed into the folder first.
- BMP colors are decoded as stored. GLideNHQ copies BMP bytes without swapping
  blue and red.
- Textures larger than 4096 pixels are kept at full size, where GLideNHQ would
  downscale them. The report lists them as `oversize`.
- A wildcard name whose key is zero is skipped. In GLideNHQ it aborts the whole
  load.

## Dumping Textures

The core option "Dump Textures" (off by default) writes the textures
this core looks up and no loaded pack serves, as loose PNGs in the form above
([ADR-0038](../docs/adr/0038-core-owned-texture-dump.md)):

- Files go to `<system>/parallel-n64/hires-dump/<ROM>/`, beside the pack
  folder, where `<ROM>` is the ROM header name. `PARALLEL_RDP_HIRES_DUMP_PATH` names the exact directory
  instead.
- Each file is named `<ROM>#<CRC>#<fmt>#<siz>[#<PALCRC>]_all.png` with the key
  the draw-time lookup used, and holds the texture at its native size.
- Existing files are never overwritten, so a dump can be resumed and files can
  be painted in place.
- Paint the files you want (at any size) and delete the ones you did not
  change, since an unchanged file would still be loaded as a replacement. Then
  convert the folder as a loose PNG pack and install the package as usual:

```sh
python3 tools/hts2phrb.py --cache "<system>/parallel-n64/hires-dump/SUPER MARIO 64" \
  --output-dir artifacts/hts2phrb/sm64-dump
```

With a pack loaded, only textures the pack does not cover are dumped. A pack
with no compat or Jabo entries leaves nothing to dump; the core logs one line
saying so. No pack is needed to dump, and the dump does not change what is
drawn.

## Jabo Packs

```sh
python3 tools/hts2phrb.py --cache "hires_textures/MARIOKART64" \
  --output-dir artifacts/hts2phrb/mk64-jabo
```

Jabo names each texture `<MD5>.<ext>` after the MD5 of the draw view as it
uploaded the texture to Direct3D: the GLideN64-compat window (SetTileSize
clamped by the masks, with LoadTile source rows), each texel converted to
Jabo's surface format and written little-endian, rows packed without padding.

| N64 format | Jabo surface | Texel |
|------------|--------------|-------|
| RGBA16 | A1R5G5B5 | N64 value rotated right by one bit |
| RGBA32 | A8R8G8B8 | bytes B, G, R, A |
| IA16 | A8R8G8B8 | I, I, I, A |
| IA8 | A4R4G4B4 | A4, I4, I4, I4 |
| IA4 | A4R4G4B4 | I4 = I3 << 1 (no low-bit fill), A4 = 0xF or 0 |
| I8 | A8R8G8B8 | I, I, I, I |
| I4 | A4R4G4B4 | every nibble = I |
| CI4/CI8, RGBA16 TLUT | A1R5G5B5 | palette entry, rendering tile's CI4 bank |
| CI4/CI8, IA16 TLUT | A8R8G8B8 | I, I, I, A of the entry (unverified) |

The key holds no palette field. Mappings were established offline from ROM
data against real pack names; see the issue log for unverified load shapes.

The converter (`tools/hires_pack_jabo.py`):

- Accepts names of exactly 32 hex digits with `.png`, `.dds`, `.jpg` or
  `.jpeg`, in any case. Suffixed copies (`<MD5> - Copy.png`, `<MD5>xx.png`),
  other image formats (`.pspimage`, `.bmp`), `Thumbs.db` and other files are
  skipped. `pack.xml` and `roms.ini` are listed in the source report and their
  supported-ROM lists are checked in install mode.
- Traverses depth-first in case-insensitive name order without following
  symlinks. The first loadable file for an MD5 wins; later ones are reported
  as `duplicate-key`.
- Decodes by content, not extension: PNG and JPEG through Pillow (RGB gets
  alpha 255), DDS DXT1/DXT3/DXT5 or uncompressed 32-bit top mip through its
  own decoder. Alpha is kept verbatim.
- Emits one record per MD5 with no Rice family migration, sorted by MD5.
  `--bundle`, `--low32` and the review inputs do not apply and are refused.
- Writes `source-input-report.json` with every skipped file and its reason.

At runtime the draw-time compat lane computes the Jabo key only after the
Rice key misses, and only when the loaded packages hold Jabo records. Keys
are memoized per view. The `Hi-res Jabo summary` log line reports hits,
misses, MD5 computations and memo hits; Jabo hits are not counted in
`compat_draw_hits`.

## Source Catalog

| Game | Source | Cache format | Source URL | Archive SHA-256 |
|------|--------|--------------|------------|----------------|
| Paper Mario | Paper Mario Redone HD 4.0.1 | old-version `.hts` | Unknown; acquisition predates this ledger | Unknown; recover before redistribution |
| Super Mario 64 | SM64 Reloaded 2.6.0 HD | GLideNHQ `.hts` | [download](https://evilgames.eu/files/texture-packs/sm64-reloaded-v2.6.0-gliden64-hts-hd.7z) | `c641cdd7ff590ac3e5fd5936ad7cbc8af139bbd392276e14871a81cf075873e6` |
| Ocarina of Time | OoT Reloaded 11.0.0 HD | GLideNHQ `.hts` | [release page](https://evilgames.eu/texture-packs/oot-reloaded.htm) | `7a68eaf94e62d2059cca011d7a03fefb98f1fbc923809ff8b96dbb45bfa267d2` |
| Mario Kart 64 | MK64 Reloaded 2026.04.03 HD | GLideNHQ `.hts` | [release page](https://evilgames.eu/texture-packs/mk64-reloaded.htm) | `de63c1d640aad8dbad7701b47b5ba38ba522262d92668d028766e5c388f10bd0` |
| Majora's Mask | MM Reloaded 11.0.2 HD | GLideNHQ `.hts` | [download](https://evilgames.eu/files/texture-packs/mm-reloaded-v11.0.2-gliden64-hts-hd.7z) | `23e96dce91a41c13861685b43b51f2a588458262c756be55eec78d43d0e5854d` |

Formats keyed for a PC port, Ship of Harkinian, Citra, or another console are
not interchangeable with GlideN64/Rice identities.

## Package Selection

The regression runner takes explicit `--pack` or `--pack-map` inputs and records
the package hash. See [runtime qualification](../tools/regression/README.md).

## Paper Mario Curation

Two tracked exclusion reviews describe known pack-content removals:

- `tools/hires_pack_curation_pm64_exclusions.json` excludes the
  `fbebebeb` transparency-grid placeholder.
- `tools/hires_pack_curation_pm64_jungle_exclusions.json` excludes
  the `816a81b8` and `23ff3d81` overlay pair.

Apply both reviews to a fresh exact-variant-set conversion:

```sh
python3 tools/hires_pack_apply_exclusion_review.py \
  --loader-manifest artifacts/hts2phrb-review/local-pm64-exact-variant-set/loader-manifest.json \
  --exclusion-review tools/hires_pack_curation_pm64_exclusions.json \
  --exclusion-review tools/hires_pack_curation_pm64_jungle_exclusions.json \
  --output-dir artifacts/hts2phrb-review/local-pm64-curated
```

The converter itself leaves out one image: the second detail level of Star
Haven's floor holds the colour of the fourth, which turns the floor orange
halfway to the horizon. `tools/hires_pack_known_bad.py` names it by texture key
and picture, so a corrected pack keeps its picture. `--keep-known-bad-images`
converts the pack exactly as shipped.

Run conversion commands from the repository root so relative source paths
resolve consistently. Use `python3 tools/hts2phrb.py --help` for the
current converter interface.
