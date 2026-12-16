# ADR-0038: Core-owned texture dump

- Status: Proposed
- Date: 2026-12-16

## Context

A pack author needs the key this core looks a texture up by. Until now the
core wrote no textures and logged no misses; the only way to learn a key was
the GLideN64 txDump patch for a different core
([ADR-0012](0012-gliden64-reference-rig-and-txdump.md)), which is a
hash-coverage oracle, not a statement of what this core looks up. Packs are
converted offline from Rice-named PNG directories
([ADR-0007](0007-pack-pipeline-phrb-only.md), `tools/hires_pack_loose_png.py`),
so a dump in that naming closes the loop: dump, paint, convert, load.

The renderer is MIT and does no file I/O; replacement never reaches machine
state ([ADR-0020](0020-replacement-stays-out-of-rdram.md)).

## Decision

1. **The core owns the dump and it is off by default.** The core option
   "Hi-res texture dump" (`parallel-n64-parallel-rdp-hirestex-dump`,
   `disabled|enabled`) turns it on. It is independent of "Hi-res texture
   replacement": no pack is needed to dump. The option applies at the next
   frame boundary.
2. **What is dumped is what the draw-time lookup keys and no pack serves.**
   The hook sits where the draw-time compat lane computes its key
   ([ADR-0006](0006-replacement-identity.md)): the Rice key over the rendering
   tile's masked view and LoadTile source layout. With no pack attached, every
   key that lane computes is offered. With a pack, a key is offered only when
   no Rice, strong-hash ([ADR-0022](0022-strong-hash-lookup-after-rice-miss.md))
   or Jabo candidate resolves; the decision is taken before residency, so the
   budget never changes what is dumped
   ([ADR-0023](0023-hires-residency-budget-and-descriptor-retirement.md)).
   Textures served at upload are not offered.
3. **The key is the file name.** Files are named
   `<GLideN64 ROM name>#<TEXCRC>#<fmt>#<siz>[#<PALCRC>]_all.png`, the palette
   field present exactly when the key carries a palette CRC, so the converter
   parses the name back to the key that was looked up. A key with a zero
   texture CRC cannot be named and is not dumped. Strong-hash and Jabo keys are
   not written.
4. **The image is the keyed view at its native size**, decoded to RGBA8 as the
   texture unit expands each format: RGBA16/32, IA4/8/16, I4/8 (alpha equals
   intensity), CI4/8 through the live TLUT (RGBA16 or IA16 entries, the tile's
   bank for CI4). YUV, the unused sizes and CI drawn without a TLUT are not
   dumped.
5. **The renderer offers; the frontend writes.** `HiresReplacement` hands a
   decoded, keyed texture to a `HiresDumpSink` once per key and does no file
   I/O. The GPL frontend's writer encodes PNG and writes on its own thread
   from a queue bounded at 32 MiB of pixels; a full queue refuses and the
   renderer offers the key again on a later draw. One session offers at most
   65,536 keys and no view above 2^20 texels.
6. **Where files go.** Beside the pack root, outside it, under the frontend's
   system directory: `<system>/parallel-n64/hires-dump/<GLideN64 ROM name>/`,
   so the pack search never lists it.
   `PARALLEL_RDP_HIRES_DUMP_PATH` names the exact directory instead.
   Directories are created on the first write. An existing file is never
   overwritten, so an earlier dump, or a file being painted, is kept; files are
   written under a `.part` name and renamed.
7. **Render-neutral.** With the option off the code paths are those of a build
   without the dump. With it on and no pack, the load-origin and source
   tracking the draw-time key needs runs as it does for a pack, without
   lookups or bindings, so nothing GPU-visible changes. With a pack, the sink
   only observes.
8. **A pack that leaves nothing to dump is named once.** With a pack
   attached, the draw-time key runs only when the pack has compat or Jabo
   entries. While a pack without them is attached and the option is on, the
   core logs one line saying nothing will be dumped and why, each time that
   state begins.

## Consequences and verification

- `emu.unit.hires_dump`: names, the decode of every supported format and byte
  order, directory resolution (outside the pack listing), when the
  nothing-to-dump line is logged, PNG content and the no-clobber rule.
- `emu.unit.hires_dump_roundtrip_lavapipe`: on lavapipe, a dump-on draw leaves
  RDRAM and the presented image byte-identical to dump-off and writes one PNG
  under the lookup key holding the native texels; the script paints it,
  converts it with `tools/hts2phrb.py`, checks the package's key equals the
  name's, and the reloaded package is sampled by the draw. With the pack
  attached, dumping changes no pixel and writes nothing for the served key.
- Lanes run with the option at its default (off); they must show 0 movers.
- Not covered by a gate: a long session's file count and I/O cost, CI textures
  through a real game's TLUT on hardware drivers, Android or Windows paths.
- The dump runs the draw-time key on every draw that misses, as a pack-on
  session already does for its misses; with no pack that is every textured
  draw. The cost is CPU time on the rendering thread when the option is on.
