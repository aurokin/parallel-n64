# Taint variants

A taint variant is a diagnostic build of the core that marks, per upscaled framebuffer sample, which writes a fix
would change. Its masks decide whether a fix's capture movers are explained
([ADR-0037](../../docs/adr/0037-provenance-masks-gate-upscaled-capture-movers.md)).
A variant never ships, never serves a reference capture and is never a landing candidate.

Each variant is a patch against the tree it sits in. The shipping build never reads this directory, so its sources
and shader bank are the same with or without the patch (ADR-0037 section 2).

| Variant | Switch | Marks |
|---|---|---|
| `edge` | `PARALLEL_RDP_HIRES_X=0x600`, dumps under `PARALLEL_RDP_HIRES_DIAG_DIR` | class E: the texture rectangle edge clamp and copy mode's native-line T (ADR-0011 and ADR-0035 amendments of 2026-12-16) |
| `rrect` | `PARALLEL_RDP_HIRES_X=0xa00`, dumps under `PARALLEL_RDP_HIRES_DIAG_DIR` | class P: the footprint clamp of replaced texture rectangles (ADR-0011 and ADR-0010 amendments of 2026-12-20) |
| `nspan` | `PARALLEL_RDP_HIRES_X=0x1200`, dumps under `PARALLEL_RDP_HIRES_DIAG_DIR` | class G: the native span rules of rectangles and flat screen triangles (ADR-0035 and ADR-0011 amendments of 2026-12-24) |
| `lod` | `PARALLEL_RDP_HIRES_X=512`, with dumps under `PARALLEL_RDP_HIRES_DIAG_DIR`. `256` is the paint. | Class L: samples reached by a replaced texel whose clamped LOD the denominator fix changes. |

## Build a variant

From a clean checkout, with the pinned shader toolchain (`SLANGMOSH`, `GRANITE_DEFAULT_ASSET_DIRECTORY`; see
[../parallel-rdp-toolchain-patches/README.md](../parallel-rdp-toolchain-patches/README.md)):

```sh
git switch -c diag/edge-taint        # a branch that never lands
tools/taint-variants/apply.sh --commit edge
./run-build.sh                       # the normal build
```

`apply.sh` applies the patch to the tree and index and regenerates the shader bank. The patch leaves out the bank: a
bank is generated, never patched.

The `edge` variant adds its own lavapipe test, `emu.unit.edge_clamp_taint_lavapipe`. It draws texture rectangles
with the switch off and on, and checks that the mask equals the samples that differ. It also brings in
`emu.unit.hires_lod_paint_lavapipe` from the provenance taint it builds on. That test renders at 8x and needs more
than 4 GB on lavapipe. On a tree with the replacement LOD
fix, it renders the fixed LOD and computes the base LOD only as the LOD-change source, so with its switch unset it
still draws what the tree draws.

## The `rrect` variant

It is the `edge` variant's provenance taint with class P's seed in place of class E's. With the switch at `0xa00`,
upscaled passes render replaced texture rectangles without their footprint clamp, as the clamp's parent does, and
seed the taint where the clamp would change a sampled texel: TEXEL0, or a TEXEL1 that is not pipelined, each fetched
a second time with the clamp. The edge clamp and copy mode's T stay as the tree has them, so class E movers are not
in a class P mask. Unset, the switch changes nothing.

- **Adds its own lavapipe test.** `emu.unit.rrect_clamp_taint_lavapipe` draws the rectangles of
  `emu.unit.replaced_rect_clamp_lavapipe` with the switch off and on, at 1x and 2x, and checks that the mask equals
  the samples that differ, and that it is empty at 1x and with the pack off. Its 4x case,
  `emu.unit.rrect_clamp_taint_lavapipe.4x`, needs about 3.8 GB on lavapipe and is labelled `heavy`.
- **Leaves out the paint test.** `emu.unit.hires_lod_paint_lavapipe` is class L's and stays in the `lod` variant.
- **Checks itself.** `emu.support.taint_variant_rrect` checks that the tree is exactly the patch applied. On a
  shipped tree the same test checks that the patch applies.

[../masks/rrect_classify.py](../masks/rrect_classify.py) builds the masks and classifies movers.

## The `nspan` variant

The native span rules move edges on the native pixel grid and touch no other pixel. So this variant marks on the
CPU, from the draw commands, and changes no shader and no draw. With the switch at `0x1200` it keeps one bit per
native pixel of RDRAM and writes it at every scanout in the format of the other variants.

- **It renders as the landing**, not as the landing's base: its masks belong to the candidate's captures.
- **What it marks.** The native columns and rows that hold an edge a rule can change; the whole rectangle for a
  replaced copy with a fractional left edge, whose S steps from that edge; the last column of a snapped or replaced
  rectangle that reads the next pixel's texel. A right or bottom edge between pixels counts without anti-aliasing too:
  the coverage a draw stores there changes, and the VI reads it.
- **How marks spread and end.** Draws that use depth take the marks of their colour and depth image over to each
  other, over the whole area they are clipped to. Only an opaque rectangle on the native grid removes the marks it
  covers. A mask is therefore larger than the pixels that can differ, and one over more than a tenth of a capture
  decides nothing (`G-WIDE`).
- **Limit.** Marks do not pass through texture loads. TMEM is loaded from native RDRAM, which the rules never change.
  In a tree that also loads textures from the upscaled picture, a draw could show a marked pixel elsewhere: build the
  masks without that, or extend the marks first.
- **Adds its own test.** `emu.unit.native_span_taint` checks the marks of single draws. It needs no Vulkan.
- **Checks itself.** `emu.support.taint_variant_nspan`, as for `rrect`; on a shipped tree it also checks that the
  patch touches no shader.

[../masks/nspan_classify.py](../masks/nspan_classify.py) builds the masks and classifies movers.

## The `lod` variant

The denominator fix in `hires_mip_filter.h` uses 32·O instead of 32·k·O, so it moves pack-on captures at 2x and
above. The variant:

- **Renders as the landing's base.** It restores the old denominator. Unset, the switch changes nothing: the
  variant draws what the base draws.
- **Tracks provenance.** With the switch set to `512`, the variant keeps a taint bit per upscaled sample. A write
  taints its sample in two cases:
  - a replaced sample whose clamped LOD differs between the two denominators reached it;
  - it read a tainted sample's Z, coverage or colour.

  A write that reads no memory clears the bit. The variant dumps the taint at every scanout.
  [../masks/lod_classify.py](../masks/lod_classify.py) maps the dumps onto captures and classifies movers.
- **Reverts the formula test.** The unit test of the fixed formula goes back to its base version, and the
  landing's own LOD lavapipe test is not built.
- **Adds the paint test.** `emu.unit.hires_lod_paint_lavapipe` runs at 1x, 2x and 4x. Its 8x case,
  `emu.unit.hires_lod_paint_lavapipe.8x`, is labelled `heavy`, so only `run-tests.sh --profile emu-heavy`
  runs it. `emu.unit.hires_lod_paint_lavapipe.prov` runs the provenance switch at 1x, 2x and 4x. Its taint must be
  exactly the pixels the paint changes, and it must render exactly the neutral image.
- **Adds the VI footprint probe.** `emu_unit_vi_footprint_lavapipe_test` measures how far the VI filters spread a
  framebuffer change.
  - It is a measurement, not a ctest.
  - For its single-sample plants it uses `CommandProcessor::debug_write_upscaled`, a test-only write into the
    upscaled RDRAM copies that the patch adds and nothing else calls.
  - [../masks/vifp_analyse.py](../masks/vifp_analyse.py) turns its records into the classifier's `VI_FOOTPRINT`
    table.
- **Checks itself.** `emu.support.taint_variant_lod` checks that the tree is exactly the patch applied.

## Why a patch and not a build option

Most of the diagnostic code is shader code. The renderer's shaders ship precompiled in the generated
`slangmosh.hpp`, so a build option would need one of two things:

- a second bank in the tree;
- a single bank that carries the diagnostic programs into every build.

A patch keeps them out of the shipped tree. On every shipped tree, `emu.support.taint_variant_lod` checks three
things:

- `apply.sh --check lod` passes;
- no core source reads `PARALLEL_RDP_HIRES_X` or `PARALLEL_RDP_HIRES_DIAG_*`, so no build can turn the tracking
  on;
- no shipped build file names this directory or `tools/masks`.

## Keep a variant current

`emu.support.taint_variant_edge_applies` runs `apply.sh --check edge`, and `emu.support.taint_variant_rrect`
runs `apply.sh --check rrect` and `emu.support.taint_variant_nspan` runs `apply.sh --check nspan`; each fails once the tree moves under its patch. To refresh the patch, rebase the variant branch onto the new tree and write the diff again without the bank:

```sh
git diff --full-index <landing commit> <variant commit> -- . ':(exclude)*/slangmosh.hpp' > tools/taint-variants/edge.patch
```

`rrect.patch` and `nspan.patch` are written the same way from their own variant branches.

A refreshed variant is a new build: the masks it writes are gated again (ADR-0037 section 2). That means its
switch-unset run equals its base, and each mask-writing run reproduces the base's captures and end states.

For `lod`: `emu.support.taint_variant_lod` fails once the tree moves under the patch. To refresh `lod.patch`:

1. Rebuild the variant branch on the new landing commit. Take the renderer from the landing's base and add the
   provenance changes.
2. Write the diff again without the bank:

   ```sh
   git diff --full-index <landing commit> <variant commit> -- . ':(exclude)*/slangmosh.hpp' > tools/taint-variants/lod.patch
   ```

A refreshed variant is a new build, and the class L gate must pass on it again:

- its NEUTRAL lanes, run with the switch unset, reproduce the base lanes byte for byte;
- each provenance run reproduces the base's captures and end states.

The classifiers that read the masks are in [../masks](../masks).
