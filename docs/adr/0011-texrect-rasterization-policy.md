# ADR-0011: Texrect policy: native snap by default, evidence-narrowed exemptions

- Status: Accepted
- Date: pre-reboot (default); exemptions 2026-06-10 and 2026-06-11; round-up
  amended 2026-11-20; edge clamp and copy-mode T amended 2026-12-16; replaced
  rectangles' footprint clamp amended 2026-12-20; unreplaced copy strips
  snapped under either option value amended 2026-12-20; lifted rectangles
  keep their native pixels amended 2026-12-24

## Context

Texrects are the highest-risk primitive for hi-res scaling: fixed-point coordinates
with non-trivial rounding, COPY/FILL vs 1-/2-cycle disagreement on lower-right edge
behavior, COPY-mode fetch-width step requirements. Historically, unsnapped copy
strips broke visibly — but with the default options (4x + native-texrect quirk),
replaced HUD/menu art was being snapped back to native resolution, defeating the
replacement.

## Decision

`native_resolution_tex_rect` (native snap) stays the **default for unreplaced
content** — a correctness-preserving strategy, not a hack. It is narrowed only by
falsification-backed exemptions for replaced content:

1. **Replaced non-copy, non-flip texrects** are exempted per-draw (4f79390b): the
   snap bit is GPU-only and patched on the queued setup after the draw-time CRC
   fallback resolves, so the OFF path is untouched by construction.
2. **Replaced COPY-mode texrects** are lifted too (2026-06-11, 8dd25b02), with:
   the sub-native S phase (dx remainder) recovered for the replacement coordinate;
   a **plain ratio map** (`st * scale`) instead of the centered remap, because copy
   walks a texel footprint from its sample point and the centered remap straddles
   texel boundaries at strip seams; and, in the lift arm only, a fractional `yl`
   rounded up to the next whole native line (`(yl+3) & ~3`) because Paper Mario
   ends strips at fractional `yl` and the span clip dropped the last upscaled
   sub-rows. (Amended November 20, 2026.) The round-up is a tile-byte bit that
   only upscaled span setup honors; the queued `yl` stays the game's, because the
   native pass reads the same setup and writes RDRAM (ADR-0020). It applies to
   rects that were snapped or are copy mode; an unsnapped 1- or 2-cycle rect keeps
   its partial last line. See `rdp_hires_tex_rect_policy.hpp`.
3. **Flip texrects and unreplaced copy strips keep the snap.**

## Consequences

- Default options show hi-res texrect content (PM title diorama, SM64 PRESS START
  at replacement resolution) while the fragile-path protection stays.
- The copy-path plain-ratio mapping was re-falsified during the 2026-06-12
  star-family investigation and stands; that family's root cause was orig-dims
  (ADR-0014).
- The 1px vertical strip-junction seam (S-axis analog of the yl round-up class)
  was fixed 2026-06-12: COPY coverage natively includes the whole pixel
  containing `xl`, but at upscale the inclusive `end_x` covered only that
  pixel's first sub-column; `span_setup.comp` now completes the native pixel
  for unsnapped copy rects, capped by the scissor.

## Evidence

- `rdp_tex_rect_policy.hpp`; commits 4f79390b, 1f38a85e, 8dd25b02;
  artifacts/experiments/texrect-exempt-135246, copy-lift-111824.

## Amendment 2026-12-16: the edge clamp of unsnapped rectangles

An unsnapped 1- or 2-cycle texture rectangle evaluates S and T at every
upscaled sample. The sub-samples past its last native sample (and before its
first, at a fractional edge) filter texels the console never filtered for that
rectangle: the opposite edge of a wrapping tile, or a neighbour in an atlas.
At upscale the renderer now evaluates S and T at the sample's position clamped,
per axis, to the rectangle's first and last native samples
(`shaders/tex_rect_edge_clamp.h`).

- **Where it applies:** upscaled passes (factor 2, 4 or 8), texture rectangles
  of either orientation that are drawn unsnapped and sample no replacement. The
  draw carries `INSTANCE_TEX_RECT_BIT`, set only when upscaling.
- **What it covers today:** with `native_resolution_tex_rect` off, every
  unreplaced 1- and 2-cycle rectangle. Copy mode does not filter and never
  reaches it; its own fix is the next amendment. Fill rectangles and flipped
  rectangles stay snapped. With the option on (the default) unreplaced
  rectangles are snapped, so the clamp changes nothing there.
- **Replaced draws are excluded.** A rectangle whose sampled tile is replaced
  keeps the replacement addressing of ADR-0010; its last native texel's area is
  replacement detail, not past the footprint. Clamping replaced rectangles is
  a separate, queued change ("clamp for replaced rectangles under class L/N",
  for seams in pack HUDs); this landing does not do it. *It landed as the
  amendment of 2026-12-20 below, in replacement texel space.*
- **The footprint** is the set of pixels the native pass shades for the
  rectangle: its edges, the anti-aliasing mode and the interlaced field decide
  it, the scissor does not. Only S and T move; coverage, shade, Z and dither
  keep the sample's position.
- **1x is unchanged by construction:** the clamp runs only where
  `SCALING_FACTOR > 1`, and the native pass of an upscaled run never applies it,
  so RDRAM and emulated state do not change (ADR-0020).
- **Evidence:** `emu.unit.tex_rect_edge_clamp_lavapipe` (seven rectangles at 1x,
  2x and 4x, and snapped at 4x) and, in the heavy test tier,
  `emu.unit.tex_rect_edge_clamp_lavapipe.8x` (the same rectangles at 8x; an
  8x renderer on lavapipe needs about 5.5 GB). Both fail on the shader bank
  without the clamp.

## Amendment 2026-12-16: copy-mode T at the native line

An unsnapped copy-mode texture rectangle took S once per native pixel
(`interpolate_st_copy` reduces the sample's offset to native pixels) but T at
every upscaled row. With a fractional T origin the lower rows of each native
line showed the next texel row, and those of the last line a row the console
never shows for the rectangle: a neighbouring texel, though nothing filters.

- **The change:** at upscale, an unsnapped copy-mode rectangle that copies
  native texels takes T at its native line: the T span setup gives the line's
  first upscaled row, which is the native pass's T for that line
  (`tex_rect_copy_native_row_t`, `shaders/tex_rect_edge_clamp.h`). Its edges
  stay where they were, and S is unchanged: it steps once per native pixel
  width from the rectangle's left edge.
- **Not changed:** a copy rectangle whose tile is replaced keeps the upscaled
  row's T, which the replacement path uses for detail past the native grid
  (ADR-0010). Snapped copy rectangles (the default, and every flipped one) are
  not touched. 1x is unchanged by construction: the change runs only where
  `SCALING_FACTOR > 1`.
- **Evidence:** `emu.unit.tex_rect_copy_bleed_lavapipe` draws nine copy
  rectangles with fractional edges and fractional S and T origins at 1x, 2x
  and 4x unsnapped, and 4x snapped. Unsnapped, every sample shows a texel
  inside the rectangle's 1x range and its native line's T. Snapped, each image
  matches a digest the renderer drew before this change. On the shader banks
  without the change (the clamp's, and the one before it) the two fractional
  T origin cases fail at 2x and 4x and the snapped digests still match.

## Amendment 2026-12-20: the footprint clamp of replaced rectangles

A replaced, unsnapped 1- or 2-cycle texture rectangle still filtered
replacement texels past its native footprint at upscale. The replacement
filter's tap pair reached one replacement texel past the last native texel
the rectangle shows, and upscaled samples past its last native sample (or
before its first, at a fractional edge) took coordinates outside it. What they
reached is the next native texel's replacement block: a neighbour in an atlas,
or with wrap or mirror the opposite edge of the tile. Pack HUDs showed it as
seams and bleed at rectangle edges.

- **The change:** at upscale the replacement taps of such a rectangle are
  clamped to its footprint in replacement texel space
  (`shaders/tex_rect_replaced_clamp.h`; `hires_footprint_taps` in
  `shaders/hires_addressing.h`). The edge clamp's screen-space clamp would
  flatten the replacement detail inside the last native pixel; this one keeps
  every sample's own coordinate and limits only which replacement texels its
  filter reads.
- **The footprint:** the native texels the rectangle's native samples read.
  The native sample box is the edge clamp's (`tex_rect_footprint`: edges, AA
  mode and interlaced field, not the scissor). S and T are taken at its four
  corners as the native pass takes them there. Per sampled tile, after its
  shift and origin, that is the half-open native texel range
  `[floor(lo), floor(hi) + 1)` for point sampling and
  `[floor(lo), ceil(hi) + 1)` under the native bilinear filter, which reads
  the next texel at a fractional `hi`.
- **In replacement texels,** per mip level with `r` = level size / native
  size: linear taps stay in `[lo * r, hi * r - 1]`, the convention ADR-0010
  rule 8 uses for a clamped tile (`[0, extent * r - 1]`): the last native
  texel keeps its whole replacement block, and the far tap of the last
  position has weight 0. Nearest reads texels `floor(lo * r)` to
  `ceil(hi * r) - 1`. Trilinear clamps each level with its own `r`. The tile's
  own clamp, wrap and mirror apply after it, unchanged; the bounds are
  unmasked, so interior period seams of a rectangle that spans several
  periods filter as before.
- **Where it applies:** upscaled passes, draws carrying `INSTANCE_TEX_RECT_BIT`
  drawn unsnapped, 1- and 2-cycle mode, each replaced tile that TEXEL0 or
  TEXEL1 samples. Replaced 1- and 2-cycle rectangles are unsnapped by
  decision 1, so this covers them at the default options. Pipelined TEXEL1
  reads the next pixel, past the footprint on the console too, and keeps its
  address. An unreplaced tile of the same draw keeps today's behaviour.
- **Not changed:** copy mode (it reads one replacement texel inside the native
  texel it shows; ADR-0010's centred copy addressing), fill and flipped
  rectangles, triangles, LOD selection, and every unreplaced draw.
- **1x and pack off are unchanged by construction.** The clamp runs only where
  `SCALING_FACTOR > 1` and only in the replacement rasterizer variants, on a
  replaced tile. Only `rasterizer_SMALL_TYPES0_HIRES_REPLACEMENT1` and
  `rasterizer_SMALL_TYPES1_HIRES_REPLACEMENT1` change in the regenerated bank;
  every other program is byte-identical. At 1x with a pack the presented pass
  still reads past the footprint where the replacement coordinate does (a
  trilinear level over an atlas, the point origin rebase at a fractional
  edge); that is out of this change's reach.
- **Evidence:** `emu.unit.replaced_rect_clamp_lavapipe` draws twelve replaced
  rectangles (bilinear, 2-cycle, linear filter, point, negative and minified
  rates, fractional edges under trilinear, linear and nearest, and one whole
  period of a wrapping tile three ways) with a pack at twice the native size,
  at 1x, 2x and 4x. Upscaled, pack on: no sample shows an atlas marker, a
  wrap ramp never falls across the period's end, and the last native pixel
  keeps replacement detail. Pack off at 1x, 2x and 4x and pack on at 1x match
  48 digests pinned from the renderer before the change. On that renderer the
  test fails 25 checks at 2x and 4x and matches every digest. In the heavy
  tier `emu.unit.replaced_rect_clamp_lavapipe.8x` runs the same at 8x.
  `emu.unit.hires_addressing` checks the integer bounds.
- **Mask class: P** ([ADR-0037](0037-provenance-masks-gate-upscaled-capture-movers.md),
  amendment of 2026-12-20). Its movers are pack-on captures above 1x; a 1x or
  pack-off mover is not this change's.

## Amendment 2026-12-20: unreplaced copy strips keep the snap under either option value

Decision 3 said unreplaced copy strips keep the snap, but only the default
`native_resolution_tex_rect` gave them one: with the option off,
`build_texture_rectangle_policy` left every non-flip rectangle unsnapped.
It now sets the snap on every copy-mode rectangle, whatever the option.
This is step 2 of [ADR-0035](0035-accurate-and-enhanced-are-conditions-of-the-factor.md)
section 5; that record's amendment of 2026-12-20 states the change and its
evidence.

- **Decisions 1 to 3 hold under both option values.** With the option off,
  only unreplaced, non-flip 1- and 2-cycle rectangles are unsnapped, and the
  edge clamp covers exactly those.
- **The lift is unchanged.** A replaced copy rectangle reaches it snapped
  under either value, so the lift reports a cleared snap. Its bottom edge
  rounds up as before. The lift's copy clause is now covered by its snapped
  clause, and is kept.
- **Copy-mode T at the native line** (amendment of 2026-12-16) has no draw
  left to act on: it needs an unsnapped copy rectangle with no replacement.
  Its shader code stays, so the bank is unchanged.
  `emu.unit.tex_rect_copy_bleed_lavapipe` now checks that its copy
  rectangles at 2x and 4x with the option off equal 1x scaled.

## Amendment 2026-12-24: a lifted rectangle keeps its native pixels

- **The fault.** Lifting the snap of a replaced rectangle also moved its left,
  right and top edges off the native grid, to their own quarter pixels. What
  the game drew beside it stayed on the grid, so the replacement covered part
  of its frame or left a strip of background. Only the bottom edge was handled,
  by the round-up of decision 2.
- **The rule.** Lifting the snap changes which texel an upscaled sample shows,
  not which samples the rectangle covers. A lifted rectangle, 1-cycle, 2-cycle
  or copy, covers the native pixels its snapped draw covers, with their
  coverage. The tile-byte bit of the round-up marks it
  (`TRIANGLE_SETUP_TILE_HIRES_NATIVE_SPAN_BIT`); the queued edges stay the
  game's, and the native pass does not read the bit
  ([ADR-0020](0020-replacement-stays-out-of-rdram.md)).
- **It replaces** the bottom round-up, which is its case for one edge, and the
  completion of a copy rectangle's right edge, which no queued setup reached
  any more.
- **Unchanged:** the sample positions, the footprint clamp (amendment of
  2026-12-20), rectangles without a replacement, rectangles that were not
  snapped, and factor 1.
- **What it costs.** A replaced sprite at a fractional position moves in whole
  native pixels, as it does without a pack, not in quarter pixels.
- **Evidence:** `emu.unit.replaced_rect_clamp_lavapipe` now checks that no
  sample is drawn outside the native pixels the 1x pass draws;
  `emu.unit.hires_tex_rect_lift` checks which setups carry the bit.
