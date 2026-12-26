# ADR-0010: Replacement sampling: sub-texel fp5, direct sampling, CPU mips, trilinear

- Status: Accepted, amended (latest 2026-12-26)
- Date: 2026-06-10 (sequence of commits, each falsification-backed)

## Context

With packs loading and binding correctly, replacement output still looked wrong:
detail decimated to the native texel grid, dark halos on cutout edges, stipple on
fences and speckle on stone paths, and shimmer under minification. Each symptom was
isolated by experiment before its fix (ADR-0004 methodology).

## Decision

Replacement sampling operates in replacement-texel space, with these rules:

1. **Preserve the fp5 sub-texel fraction** (commit cb46b7d2). The sampler
   falsification experiment showed the fraction was discarded before replacement
   sampling — the single real bug between "packs load" and "packs look hi-res".
   The suspected `/SCALING_FACTOR` wrong-region bug was falsified; that
   normalization is correct and retained.
2. **Alpha-weighted RGB filtering** (3da623f5): bilinear taps (and mip reduction)
   weight RGB by alpha because packs store black RGB under transparent texels
   (267/268 sampled cutout textures in the PM pack). Fixed cutout halos.
   The October 11, 2026 correction applies the same opacity weighting between
   mip levels: plain interpolation of their straight RGB reintroduced dark
   fringes when mip opacities differed. Interpolated alpha stays linear. The
   shared production helper is exercised by `emu.unit.hires_mip_filter`;
   feature-off rasterizer SPIR-V remains byte-identical after regeneration.
   Since December 22, 2026 a draw that never reads texture alpha (ADR-0018,
   surface rule) filters RGB unweighted, and the loader keeps the colour a pack
   stores under transparent texels instead of clearing it. Weighting already
   gives those texels no part in any other draw, so the clearing no longer
   prevented halos; it only turned kept pixels black.
3. **Replaced tiles are truly direct-sampled** (e647e357): the N64 3-point combine
   is reduced to `t_base` on replaced draws (frac/sum_frac zeroed, TLUT draws
   included) so hi-res taps are not re-blended at native-texel spacing. This was
   the real cause of fence stipple and stone speckle — vindicating the early
   research warning that N64 3-point filtering must not be composed with modern
   sampling on enhanced paths.
4. **Full CPU-built mip chains** at replacement upload (alpha-weighted 2x2 reduce,
   VRAM-budgeted), with `hirestex-filter` (nearest/bilinear/trilinear) wired
   end-to-end; trilinear LOD from per-pixel ST screen derivatives on replaced
   draws only (e647e357).
5. **`hirestex-filter` defaults to trilinear** (9c0d6ae3) after a 5/5 adversarial
   panel across four breadth titles plus kmr_03 — bilinear-only speckle on
   minified content counted as evidence for the flip.
6. **Pack art renders as UNORM**; the dead `hirestex-srgb` option was deleted
   (a020212b) — sRGB-authored art rendered as UNORM matches GlideN64's behavior.

7. **Replacement texels are served verbatim for every format** (2026-06-12). The
   first-light-era I-format flatten (RGB collapsed to intensity, alpha
   overwritten with it) was removed after the #29 semantics check: the reference
   pipeline uploads replacements verbatim and never recolors them — for I-format
   draws with tlut=1 it palette-qualifies the Rice key but falls back to the
   texture-CRC-only key, which is the only key form packs can carry for non-CI
   art — so packs author I repaints expecting their RGBA (especially the alpha
   mask) to be honored. The same check settled that NO tlut-gated serve rule is
   wanted: serving baked art on I+tlut draws (bypassing the native TLUT recolor)
   is the reference pipeline's own behavior, and content that cannot survive a
   single baked look (per-phase effect recolors, Rice collisions like the sewer
   slate) is pack-curation class, not a renderer gate.

   *Correction (2026-06-12, ADR-0018):* the "sewer slate collision" example was
   wrong — re-verification proved the entries are faithful repaints with no
   collision, and the sewer artifacts were a composition-semantics gap on our
   side, fixed by the cutout/alpha kill rules in ADR-0018. Verbatim serving
   itself stands unchanged.

   *Jabo import qualification (2026-11-02):* direct Jabo MD5 packages lack
   native-format metadata at conversion time. On a native I draw only, a
   source image whose alpha bytes are all at least 254 derives opacity as the
   integer average of RGB, retaining RGB. Any alpha below 254 preserves the
   entire image; IA and all other formats retain authored alpha. This matches the
   format-aware Rice import convention without applying it to already
   imported Rice/cache art. The provider decodes this Jabo-only variant at
   draw time, and the resident key includes native format/size so one MD5
   cannot reuse another format's alpha interpretation. No reference code is
   incorporated.

8. **Addressing happens in replacement-texel space** (2026-10-15). The sampler
   takes the tile-relative coordinate before the N64 clamp and mask, scales it
   to the replacement, and wraps, mirrors or clamps each bilinear tap with the
   replacement-scaled period (`shaders/hires_addressing.h`, exercised by
   `emu.unit.hires_addressing`). Clamped tiles extend to the end of the last
   native texel. Native-space addressing had clamped taps at the image edge at
   every wrap (SM64 Hazy Maze Cave wall blocks and floor seams) and pinned
   clamped strips to the last texel's origin, freezing the replacement rows
   inside it (Paper Mario title-logo banding). Point-sampled draws map native
   texel i's footprint [i, i + 1) to its replacement block; bilinear draws keep
   the integer-centered convention. The copy pipe keeps its own mapping.
   Feature-off output is unchanged.

   *Correction to rule 1 (2026-10-15):* the retained `/SCALING_FACTOR`
   normalization was a preprocessor `#if` on a GLSL constant and never
   compiled; non-copy replacement ST has always been native-domain. The dead
   block was removed with no behavior change.

   *Point reconstruction phase (2026-11-02):* non-copy point draws evaluate
   replacement ST at the output pixel's center. Feeding the N64 upper-left
   sample directly into continuous filtering mixes opposite edges of wrapping
   replacement tiles (Big Mountain 2000's title logo). General triangles offset
   S, T and W by half their signed screen derivatives before perspective divide.

   Texture rectangles additionally rebase the authored, tile-relative origin
   to the selected native texel's low edge for positive traversal, or its high
   edge for negative traversal. With origin q0, signed native-pixel rate d and
   effective output scale N, reconstruction is q(j) - fract(q0) +
   (d < 0 ? 1 : 0) + d/(2N). This retains both integer and fractional flipped
   origins and handles positive half-texel starts. For a negative unit-rate
   rectangle starting at 31, the correction is +1/2 at 1x and +7/8 at 4x;
   a literal absolute half-step at 4x would still fetch across the opposite edge.
   Origin phase is removed after each sampled tile's shift and origin
   subtraction. Constant axes keep their phase. Swapped-axis rectangles retain
   their existing native-pixel snapping, using N=1 for the reconstruction center.

   This is continuous replacement reconstruction, not exact native floor
   sampling at every fractional texture rate; authored subtexel scrolling can
   change phase. General triangles retain signed centering and do not receive
   rectangle origin rebasing. Native point sampling, bilinear draws, copy draws,
   addressing periods and lookup remain unchanged. Only replacement rasterizer
   SPIR-V changes.

Replaced draws thereby diverge deliberately from N64 filter semantics — sanctioned,
because direct sampling is the point of replacement. Feature-off is provably inert
for every rule (digest checks, ADR-0002).

Supporting toolchain decision: shader regeneration uses the slangmosh that matches
the vendored parallel-rdp snapshot (other vintages emit an incompatible interface;
since the move to `65f4f4da` this is Granite `194abc80`, see
`tools/parallel-rdp-toolchain-patches/`); `tools/regen-parallel-rdp-shaders.sh` rewrites the
Granite include path at run time. This is what makes shader-level fixes and probes
possible without modernizing the Vulkan backend.

## Consequences

- Minification quality now depends on the CPU mip chain.
- Later sampling work builds on replacement-texel space; the combine reduction is
  the template for future "replaced draws diverge deliberately" decisions.
- Forced shader regenerations are byte-identical to the committed header, and
  a mutation canary proved the pinned pipeline end-to-end.

## Evidence

- Commits cb46b7d2, 3da623f5, e647e357, 9c0d6ae3, a020212b;
  artifacts/experiments/sampler-falsification-062900, mips-trilinear-195816,
  trilinear-default-204024.

## Amendment (2026-12-11)

The supporting toolchain decision follows the vendored snapshot to
paraLLEl-RDP `1cecd042`. The shader bank is now regenerated with the slangmosh
of Granite `b8cc8335` built without the SPIR-V optimizer, which reproduces
upstream's `1cecd042` bank byte for byte; for `65f4f4da` it was Granite
`194abc80`. The regeneration command drops `--vk11`, which that tool no
longer has. See `tools/parallel-rdp-toolchain-patches/`.

## Amendment (2026-12-14) — portable replacement filtering

The same replacement draw must resolve to the same RGBA bytes on every
driver. The console supplies no reference for a repaint's subtexel phase.
A capture that depended on one driver's reciprocal or multiply-add rounding
can therefore change when this rule is introduced. Native sampling and
RDRAM stay unchanged.

Map the RDP's integer ST coordinates by the ratio of image dimensions.
Copy strips round half up. Other taps floor the signed position and retain
eight fractional bits. Compute the mip level from the RDP's own integer
ST differences with a fixed-point binary logarithm. Use explicit mip and
texel indices to fetch the authored UNORM8 bytes. Weight RGB by alpha
before bilinear and mip interpolation, then unpremultiply once. The same
operations apply whether or not the combiner reads RGB. This supersedes
the special handling of alpha-only mip interpolation.

## Amendment (2026-12-14) — centred copy addressing

This replaces "Copy strips round half up" in the amendment above. That rule
put copy subpixel j of native texel s at replacement texel
`round_half_up((s + j/k) * r)`, with k output subpixels per native pixel
and r = replacement / native size. With k = 4 and r ≡ 2 (mod 4), for
example a 2x pack, the odd subpixels fall exactly on ties. Rounding them up
puts the replacement 1/4 native pixel left of the native draw, and a 1x
pack differs from the native draw at subpixels 2 and 3. The float code
before it rounded those ties down on some drivers, which was centred by
accident.

Each copy subpixel now samples its own centre:
`floor((s + (j + 1/2)/k) * r)`, computed as
`floor((2(s*k + j) + 1) * r_num / (2k * r_den))` for every upscale factor
the core exposes (1x, 2x, 4x and 8x).

- **S** is the copy pipe's whole native texel, so the native pixel spans
  exactly [s, s + 1).
- **T** is the upscaled row's top edge plus half of one row's T step. With a
  unit step and an integer origin this is the same rule as S. A texture
  rectangle first rebases T to the low edge of the native texel it shows,
  or to the high edge when T decreases, as point rectangles do; otherwise a
  vertically flipped copy would centre its rows in the texel above.
- **Snapped draws** sample once per native pixel and use k = 1.
- **Results.** A 1x pack reproduces the native texel at every k. A 2x pack
  splits each native texel evenly. A 4x pack at 4x is unchanged.
- **Edge hits.** There is no rounding step, so no tie. A centre lands
  exactly on a replacement texel edge only when 2k divides the numerator of
  r in lowest terms, for example a 2x pack at 1x. floor then takes the upper
  texel, as the point path does from the same centre.
- **Mask and mirror** stay per native texel. A mirrored texel samples the
  mirror image of the unmirrored one.

Non-copy paths keep their mapping. Point draws already sample the output
pixel's centre. Bilinear and trilinear taps evaluate the native filter's
own ST, so a 1x pack matches the native draw. Native rasterizer SPIR-V is
byte-identical. `emu.unit.hires_copy_addressing` checks the rule, the
identity, the 2x split, the edge condition, T and mirroring.

## Amendment (2026-12-14) — copy tie convention

The centred copy rule has no rounding step, but its centre can land exactly
on the edge between two replacement texels ("Edge hits" above). This
amendment fixes which texel is shown there and records what that changes.

- **Convention: the upper texel (floor).** Replacement texel cells are
  half-open, `[u, u + 1)`. That is the RDP's own boundary rule: it takes the
  texel as `S >> 5`, so a coordinate exactly on a boundary belongs to the
  texel above it. The point path already resolves a tied centre this way, so
  one texture shows the same texel in copy and point mode at the same place,
  at every upscale factor.
  - Taking the lower texel instead would either move every point-sampled
    tie as well or make copy and point disagree.
  - Averaging the two texels would be a decimation filter that applies only
    when a ratio happens to tie. That is a separate decision, not a
    tie-break.
  - At a tie the two texels are each half a replacement texel from the true
    centre; neither is closer.
- **The exact tie set.** Write `r = p/q` in lowest terms and the output
  subpixel as `X = s*k + j`. The centre `(2X + 1) * p / (2k * q)` is an
  integer exactly when `2k` divides `p`, at the subpixels where `q` divides
  `2X + 1`; with `q = 1` that is every subpixel.

  | Upscale k | Ties when | For example |
  |---|---|---|
  | 1x | p even | 2x, 4x and 8x packs |
  | 2x | 4 divides p | 4x and 8x packs |
  | 4x | 8 divides p | 8x and 16x packs; 8/3 at X ≡ 1 (mod 3) |
  | 8x | 16 divides p | 16x packs |

- **What moves against pre-pkm goldens, on purpose.** The rule this
  replaces, `round_half_up((s + j/k) * r)`, showed the lower texel at these
  ties. Copy draws of an 8x or 16x pack at 4x therefore move by half an
  upscaled pixel up and to the left, on both axes. That is one replacement
  texel at 8x and two at 16x, or 1/8 of a native pixel.
  - In the regression corpus the moved draws are Super Mario 64's HUD
    glyphs and Mario Kart 64's race HUD, minimap icons and menu
    backgrounds, all 8x packs.
  - At 8/3 and 4x, floor keeps the texel the old rule showed, so nothing
    moves there.
- **A move that is not a tie.** The float code before the portable-filtering
  amendment had exact halves of its own in `round_half_up`. A driver whose
  `repl / orig` landed below the exact ratio resolved them downwards.
  - Example: Paper Mario's 296x6 copy strips with a 9/2 pack. At 4x the old
    float code showed one replacement texel lower at rows `Y ≡ 4 (mod 8)` on
    such a driver, on T only.
  - The exact integers show the upper texel there, and the centred rule
    gives the same texels: it has no tie at 9/2 and 4x.
  - That move arrives with the portable-filtering amendment, not with
    centring.
- **Checks.** `emu.unit.hires_copy_addressing` checks the edge condition and
  that a 2x pack at 1x takes the upper texel. The lab's replacement identity
  case asserts the upper texel on both axes on the GPU at the smallest tie
  of each factor:
  - 2x at 1x, 4x at 2x and 8x at 4x;
  - 8/3 at 4x;
  - 9/2 background strips, a control without a tie.

## Amendment (2026-12-15) — replacement LOD units

The trilinear replacement LOD is `log2(max(1, δ · L / (32 · O)))` per axis,
with L the replacement level-0 size and O the native tile size. The
denominator carries no upscale factor.

- **δ is per output pixel.** The rasterizer steps the RDP's per-native-pixel
  ST increments by `>> SCALING_LOG2` for each output pixel, and takes the
  neighbour one output pixel away. Under the native-texture-LOD quirk the
  neighbour is one native pixel away, and the shading loop divides that
  difference by the factor. At upscale k, δ is therefore the native step
  divided by k in every case.
- **LOD is defined in native terms.** One output pixel covers δ / 32 native
  texels, so δ · L / (32 · O) replacement texels. A k-times pack at k-times
  upscale thus takes the native LOD, `log2(native step / 32)`: level 0 at a
  step of 32, level 1 at 64. A 1x pack takes the native LOD plus log2(k)
  levels. At 1x the formula is the native LOD of the replacement itself.
- **Why there is no factor.** The original float form and its integer port
  divided by `32 · k · O`. Since δ is already per output pixel, that counted
  k twice. At 2x, 4x and 8x replacements took a level 1, 2 and 3 levels too
  fine, and minified replacements under-filtered at upscale. 1x was exact.
- **Consequence at k.** At 2x and above, minified replacements now take a
  level log2(k) coarser than before. More replaced samples leave level 0 and
  blend a second level, which costs GPU time at upscale. Output at 1x, the
  linear and nearest filters, and native rasterizer SPIR-V are unchanged.
  Only the two replacement rasterizer variants are regenerated.
- **Checks.** `emu.unit.hires_mip_filter` checks the units: a k-times pack
  given δ / k takes the native LOD at k = 1, 2, 4 and 8.
  `emu.unit.hires_lod_lavapipe` draws perspective triangles at native LOD 0,
  just above 0, just below 1, 1 and a 0-to-1 perspective sweep, at 1x, 2x,
  4x and 8x on lavapipe, and decodes the replacement LOD from mip contrast.
  With the factor in the denominator, every case but LOD 0 fails at 2x and
  4x. At 8x the step just above LOD 0 rounds to whole 1/32-texel steps that
  admit LOD 0, so that case cannot tell the two apart; the other three
  non-zero cases still fail.

## Amendment (2026-12-15) — LOD at the coordinate wrap

Draws with TEX_LOD_EN take the LOD from the full-width S/T difference between
neighbouring pixels, in both the native path and the replacement path. The
difference is not reduced to 16 bits. When S or T crosses the 16-bit wrap
inside a primitive (0x7fff to 0x8000), the pixel whose neighbour lies past the
wrap sees a difference near 2^16. Its LOD saturates, so the pixel is distant:
it takes the last level, with LOD fraction 0xff. This is the hardware-faithful
behaviour as far as it can be established today, and it stays.

- **The reference RDP model.** It forms the difference from the
  sign-extended coordinates, one bit wider than the coordinates, and does not
  wrap it back to 16 bits. A difference that overflows the LOD range forces
  the maximum LOD, which makes the pixel distant. Every LOD variant uses the
  same rule, in either span direction, and the result does not depend on
  whether the model is built with wrapping signed arithmetic.
- **Ours matches it.** `emu.unit.native_lod_wrap_lavapipe` draws a 1x,
  2-cycle TEX_LOD_EN scene over a two-level mip chain. In it, S wraps in
  left-major and right-major spans, at LOD 0 and at an LOD fraction of 0x80;
  T wraps down the rows; and a control band does not wrap. The same commands,
  replayed through the reference model outside this repository, agree with
  our renderer on all 76,800 pixels of the colour image. Both show one
  distant pixel per row at the S wrap and a distant row at the T wrap.
- **A 16-bit reduction breaks exactly the wrap pixels.** With the difference
  reduced to 16 bits on the native path, 88 pixels differ from the reference:
  the wrap pixels and no others. The test then fails four of its five bands.
- **The documentation is silent.** The hardware documentation gives the
  coordinate formats and describes LOD as the difference of adjacent
  perspective-corrected coordinates. It does not state the width of that
  difference, or what happens past the 16-bit coordinate limit.
- **Pending: a console probe.** The scene has not been run on a console. A
  probe that submits the same commands and reads back the colour image would
  settle it. A distant pixel at the wrap confirms this section. A non-distant
  one means the difference is reduced; both paths would then change, native
  first, and that is a native-output change that needs its own landing.
- **Scope.** This covers draws with TEX_LOD_EN. Replacement trilinear on a
  draw without it computes its own LOD, so it can step to the last
  replacement level at a wrap where native output has no seam. That is a
  separate question and is not settled here.

## Amendment (2026-12-16) — area mips for odd sizes

Decision 4's 2x2 reduce read texels 2i and 2i+1 of each row and column. On an
odd size the last row or column was never read, so every replacement whose
side is not a power of two lost texels at the first odd level and below. Level
n was also addressed as if it covered the whole image, while its content
covered only `2^n · (dim >> n)` level-0 texels, so coarse levels were
stretched towards the far edge.

- **The reduce is an exact area filter.** Level dimensions stay the floor
  halvings `max(dim >> 1, 1)` that the shaders address. Output texel i of a
  side covers source texels `[i · src / dst, (i + 1) · src / dst)`. On an even
  side that is texels 2i and 2i+1, equally weighted. On an odd side
  `2m + 1` it is texels 2i, 2i+1 and 2i+2 with integer weights `m − i`, `m` and
  `i + 1`, so every source texel contributes the same total and the last row
  and column are kept. The two sides' weights multiply.
- **Alpha weighting and rounding are unchanged in kind.** RGB is weighted by
  area times alpha and renormalized; alpha is the area-weighted mean. Both
  round to nearest, half up, in exact 64-bit integers.
- **POT is unchanged byte for byte.** Where both sides of a level are even (or
  1) the weights are equal and the reduce is the previous 2x2 box. A
  power-of-two replacement therefore keeps its whole chain, and an even NPOT
  side keeps every level down to its first odd one.
- **What moves.** Only trilinear samples that read a level built, directly or
  through coarser levels, from a level with an odd side above 1. Nearest and
  linear read level 0 and do not move. Shaders and the shader bank do not
  change.
- **Checks.** `emu.unit.hires_mip_chain` compares every NPOT level with a
  reference area filter built from interval overlaps and with the real-valued
  area mean (within half a step), every POT chain with the previous reduce,
  keeps constant images constant, checks the chain's dimensions, and checks
  that the last column and row of an odd level reach the next level.

## Amendment (2026-12-20) — replaced rectangles stay inside their footprint

Above 1x, the replacement taps of an unsnapped 1- or 2-cycle texture rectangle
are clamped to the replacement texels of the native texels its native samples
read, with rule 8's clamped-tile convention: linear taps in
`[lo * r, hi * r - 1]`, nearest texels `floor(lo * r)` to `ceil(hi * r) - 1`,
per mip level. Rule 8's addressing, the point reconstruction phase and the
copy path are otherwise unchanged. The footprint, scope and evidence are in
[ADR-0011](0011-texrect-rasterization-policy.md), amendment of 2026-12-20.

## Amendment (2026-12-26) — filtered rectangles keep their place above 1x

Rule 8 maps a coordinate of the native filter to a replacement by adding half
a texel, because that filter puts texel i's centre on the integer i. At 1x
this shows the middle of texel i's block on the pixel that shows texel i. An
upscaled replaced rectangle evaluated the coordinate at each output pixel's
upper-left corner and added the same half texel, so its picture lay
`1/2 - 1/(2N)` native pixels too far to the upper left: 1/4 at 2x, 3/8 at 4x.
F-Zero X's race portraits, one 32x32 picture with a frame one texel wide,
showed it: with a pack the frame was thin at the left and top and wide at the
right and bottom. Point-sampled rectangles were centred already
(2026-11-02) and did not have this fault.

Above 1x, a filtered, non-copy, replaced texture rectangle now adds
`d/(2N) - sign(d) * min(|d|, 1)/2` to S and T, with d the signed step in
texels per native pixel.

- **Steps up to one texel** (same size or magnified): the coordinate the
  hardware computes for a native pixel belongs to that pixel's centre at every
  factor, as at 1x.
- **Longer steps** (minified): the hardware skips the texels between two
  native pixels. Half such a step before the first texel's centre lies outside
  the texture, where the clamp would hold the first samples and leave a wider
  step at the join with a neighbour. Going back only half a texel starts at the
  first texel's edge and spreads the output pixels over the skipped texels, as
  the point path does.

A picture drawn in tiles or strips therefore goes through their joins evenly.
The footprint clamp (2026-12-20) is unchanged and still limits this in two
cases: a minified tile does not show the last texels that its native samples
skip, and a magnified one repeats or blends its last texel as on the console.

The offset is 0 at 1x, and for swapped-axis rectangles, which stay snapped.
The pipelined TEXEL1 and the second cycle's next pixel take the same offset.
Triangles are unchanged: a game that draws a flat picture as two triangles
keeps the old place, because a triangle's coordinates carry no such pixel grid.

`emu.unit.replaced_rect_clamp_lavapipe` checks the point of the replacement
that every sample shows at 2x, 4x and 8x: rectangles at one and two texels a
pixel, mirrored, with fractional edges, and four of them joined to one picture.
