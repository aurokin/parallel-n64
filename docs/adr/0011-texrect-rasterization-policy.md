# ADR-0011: Texrect policy: native snap by default, evidence-narrowed exemptions

- Status: Accepted
- Date: pre-reboot (default); exemptions 2026-06-10 and 2026-06-11; round-up
  amended 2026-11-20; edge clamp and copy-mode T amended 2026-12-16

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
  for seams in pack HUDs); this landing does not do it.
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
