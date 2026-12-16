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
than 4 GB on lavapipe.

## Keep a variant current

`emu.support.taint_variant_edge_applies` runs `apply.sh --check edge`, and it fails once the tree moves under the
patch. To refresh the patch, rebase the variant branch onto the new tree and write the diff again without the bank:

```sh
git diff --full-index <landing commit> <variant commit> -- . ':(exclude)*/slangmosh.hpp' > tools/taint-variants/edge.patch
```

A refreshed variant is a new build: the masks it writes are gated again (ADR-0037 section 2). That means its
switch-unset run equals its base, and each mask-writing run reproduces the base's captures and end states.

The classifiers that read the masks are in [../masks](../masks).
