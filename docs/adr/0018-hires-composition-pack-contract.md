# ADR-0018: Replaced-draw composition follows the HLE pack contract (cutout kill, alpha kill, view-keyed serving)

- Status: Accepted, amended (latest 2026-12-22)
- Date: 2026-06-13

## Context

The sewer/stage attract artifacts (#34: dark boxed silhouettes around
characters, large black ovals/blob on walls, persistent white boxes around
characters) were originally classified as a pack-content collision and
queued for curation (ADR-0015 lane). Re-verification ordered by the user
overturned that story end to end:

- The pack entries are faithful repaints, not foreign collisions. Rendering
  the native RDRAM windows (I4 views) proved d7f736aa is the slate panels
  and 18b5e3be's repaint is a white field with a hard transparent-black
  disc.
- GlideN64 with the same .hts serves all five effect-family checksums
  (txdump miss-set proof, ADR-0012 rig) and composes the same scene clean.
- The artifacts reproduce at 1x (not an upscale mapping bug) and are
  insensitive to texel alpha policy (flatten vs verbatim A/B) and to texel
  RGB (tracer-pack recolors) at the affected pixels.
- Combine forensics (the per-draw "Hi-res draw combine" telemetry added for
  this hunt) decoded two distinct mechanisms:

**Dark boxes / black ovals.** Wall-redraw quads: 2-cycle
`RGB = T0 * T1 * SHADE`, final blend `P*A_in + M*A_mem` with
**force_blend off**, AA on. With force_blend off the faithful blender
writes interior (full-coverage) pixels **unblended** — pixel alpha is
irrelevant there. These quads are invisible natively only because their
texel products color-match the background. HLE renderers (GlideN64, Rice)
have no coverage pipeline and apply GL src-alpha blending to every pixel,
so a pack texel with alpha == 0 simply vanishes there. Packs are authored
and tested against that behavior: alpha == 0 means "nothing here", full
stop. Serving such texels verbatim into a faithful blender materializes
them as opaque black (packs store black RGB under transparent texels).
Substituting the native texel per-pixel (tried first) repairs
background-redraw quads but cannot repair quads whose product must match a
background composed from *different* pack texels — falsified by the
then-persisting white box.

**White boxes.** The character flash-stencil draws (2-cycle, tlut=1,
T0 = the CI sprite replacement, T1 = an effect-mask buffer, combiner alpha
= **T1 alpha only**, CVG_TIMES_ALPHA) read T1 as a 32x56 view of a window
whose checksum key covers only 16x32 (512 bytes). The "texture" is a
dynamic effect-compositing buffer; the rows past the keyed window are
other live buffers, and the stencil alpha is per-frame game content. We
served the static 128x128 repaint stretched over the 56-row view,
replacing the dynamic stencil alpha with the repaint's opaque white field
— materializing the flash quad as a persistent white box around each
character (94-frame paired review: white boxes in 36 parallel frames, zero
in 97 glide frames, including a programmatic bright-cluster scan).
GlideN64 keys its draw-time lookup over the rendering view, so its CRC
over the 56-row window is a different key, misses the pack, and serves
native — that is the reference pipeline's clean mechanism, and the same
keying-convention family as ADR-0013/0014.

## Decision

Three class-level rules, all hi-res-gated (feature-off provably inert,
ADR-0002), no per-scene or per-descriptor overrides (ADR-0005):

1. **The combined alpha cuts** (single cut, 2026-12-24; it replaces the
   per-texel cutout, which rejected a pixel as soon as one sampled replacement
   texel was empty). A draw that samples a replacement is under the alpha kill
   of rule 2 when a texture reaches an alpha the draw consumes: pixels whose
   combined alpha is < 8 are not written.

   The consumed alphas are the final cycle's, where something reads it, and
   with alpha compare on also cycle 0's reference. Three things read the final
   alpha: a blender cycle in use that weighs a colour by it, `cvg_times_alpha`,
   and alpha compare. A colour mixed with itself by alpha and `1 - alpha` is
   that colour, so this blender setting counts as no reader. A render mode that
   puts coverage in place of the combined alpha (`alpha_cvg_select`
   without `cvg_times_alpha`, the usual opaque modes) consumes neither. Where
   no texture reaches a consumed alpha, an empty texel says nothing about the
   pixel: the console never looks at that alpha, and an HLE renderer does not
   blend by it either. RGB plays no part.

   Why not the texel: a pack's empty texel means "nothing here" for that
   texture only. The draw may fade it out, invert it or add another texture,
   and then the pixel still has content. The texel cut ended the glow around
   Ocarina's and Majora's Mask's fairies and the lightning of Paper Mario's
   storybook at a hard edge, and it needed an exception for Ocarina's
   name-entry letters, `alpha = (T1 - T0) * PRIM_LOD_FRAC + T0`.

   What an empty replacement texel does to each kind of draw.
   `emu.unit.hires_cutout_policy` holds at least one case per row:

   | Draw | Empty texel | Why |
   |---|---|---|
   | Texture in RGB only; alpha is ONE, a constant or SHADE | kept | Nothing reads the texture's alpha |
   | Texture alpha selected but cancelled, or in a first cycle nobody reads | kept | It has no effect on the pixel |
   | Texture alpha selected, but the render mode replaces it with coverage | kept | The combined alpha is thrown away, also for alpha compare |
   | Texture alpha selected, but no blender cycle, coverage or compare reads it (`OPA_SURF`) | kept | The pixel is written whole, however faint its alpha |
   | Alpha compare on a texture-free alpha | kept | The compare does not see the texture |
   | Sprite: RGB and alpha from one texture | cut | The combined alpha is empty too |
   | Redraw effect: `T0 * T1 * SHADE` with a texture alpha | cut where the product's alpha is empty | Without force_blend the RDP would write the product as black |
   | Coverage multiplied by a texture alpha | cut where the combined alpha is empty | The console's coverage becomes zero too |
   | Two pictures cross-faded in RGB and alpha | combined alpha decides | The other picture may still be visible |
   | Two textures in RGB, alpha from one | combined alpha decides | The other one's alpha is unread |
   | Inverted texture alpha (`1 - T0`) | kept | The combined alpha is full there |
   | Alpha compare on a first-cycle texture alpha, final alpha texture-free | the compare decides | As on the console |
   | Copy and fill pipes | outside this rule | They bypass the combiner; copy keeps its alpha-bit test |

   Mux inputs are followed symbolically at draw enqueue, with the constants
   uploaded for the draw: equal selectors with different resolved constants do
   not cancel, products by zero do, and COMBINED is followed back through cycle
   0 with the two-cycle texel swap. Anything not proven texture-free counts as
   read. "No texture reaches a consumed alpha" is carried by
   `RASTERIZATION_HIRES_CUTOUT_SURFACE_BIT`, set only with a replacement
   provider attached. The kill is compiled only into hi-res variants, so native
   passes are unchanged.

   A kept pixel shows the colour the pack stores under the transparent texel.
   Pure white within eight texels of a visible one is the exception: editors and
   exporters leave it where a picture has no colour, and it showed as lines along
   the seams of Ocarina of Time's sky. It takes the colour of the nearest visible
   texel, or of a hidden colour in between, when the picture is loaded
   (`rdp_hires_edge_fill.hpp`). Black stays: it
   can be a drawn outline, as on Paper Mario's leaves. I and IA textures are left
   out, since a game may read their colour as data.
   Where the draw reads no texture alpha the sampler filters RGB unweighted
   (ADR-0010 rule 2), as the console and an HLE renderer do. Reduced mip levels
   are the exception: a block that mixes opaque and transparent texels holds
   the opaque colour.

   Checked: Batman Beyond's figures and pillars (lit texture, constant alpha of
   one, a pack that is transparent where the game's palette is) need the kept
   rows. Coverage in place of alpha was checked against GLideN64 with the
   original pack (ADR-0005), which keeps those pixels too: Paper Mario's black
   leaf outlines in battle, and the black under the empty texels on its story
   scene's roof beams and one sewer wall. Of the lab's 140 pack-on scenes at 4x
   the single cut moved six: the fairies, the lightning, and the outline of
   Mario Kart 64's portraits, which is about one pixel thinner.

2. **HLE alpha kill** (`INSTANCE_HIRES_ALPHA_KILL_BIT`): draws under rule 1, and
   draws that sample a replaced texture and whose final blend cycle is a
   src-alpha-over-memory closure (`1b == A_in`, `2a == MEM`,
   `2b == A_mem | 1-A_in`) kill pixels whose combined alpha is < 8
   (threshold absorbs alpha dither; an HLE renderer leaves such pixels
   under ~3% contribution). The eligibility bit is computed CPU-side at
   draw enqueue — where replacement hit state and depth-blend state meet —
   and set on the draw's instance (triangle lane only; see the amendment
   below).
   No firing case exists in the PM64 attract family (its draws route
   alpha through coverage), so this rule is a contract-completion guard
   for alpha-choreographed replaced content; it survives the full gate
   and probe battery without visible effect.

3. **View-keyed serving** (rdp_renderer draw-time rebase): a rendering
   tile view whose RDRAM byte extent exceeds the bound replacement's
   keyed window is served native for that draw
   ("Hi-res view exceeds keyed window" telemetry). The reference pipeline
   could never serve it (its view-keyed CRC is a different key), and the
   replacement provably does not cover the view. Draw-time compat hits
   key over the view itself and always pass; in-window sub-views
   (atlases) keep serving; the binding re-applies on the next in-window
   view. This fixed the white-box family.

## Consequences

- The attract dark-box/black-oval/blob and white-box families are fixed
  (94-frame paired attract-segment review against GlideN64, iflat-probe
  A-J evidence chain in artifacts/experiments/iflat-probe-202533).
- ADR-0010 rule 7's closing claim — that content like "the sewer slate"
  collision is pack-curation class — is **corrected**: there was no
  collision and nothing to curate. Verbatim serving (rule 7) stands; what
  was missing was composition semantics and view-keyed serving, recorded
  here.
- Dynamic effect-compositing buffers (windows that the game rewrites
  per frame and views across keyed-window boundaries) are now structurally
  excluded from mis-serving by rule 3 without any content denylist.
- Checksum-shaped evidence got a worked counterexample: the "dump set =
  miss set" oracle proved glide *served* the entries, but every inference
  about *why* glide looked clean required combine-level forensics; the
  final mechanism (draw-time view keying) was invisible to checksum
  reasoning alone.

## Amendment (2026-12-11)

Rule 2's eligibility mark moves from `RASTERIZATION_HIRES_ALPHA_KILL_BIT`
(static raster flag bit 25) to `INSTANCE_HIRES_ALPHA_KILL_BIT` in
`InstanceIndices::hires_flags`, a per-draw byte the shading stage already
loads. paraLLEl-RDP `1cecd042` assigns bit 25 to
`RASTERIZATION_NEED_NOISE_DUAL_BIT`, after which no static raster flag and no
`TriangleSetup::tile` bit is free. Eligibility, the alpha threshold and the
triangle-lane scope are unchanged, and the byte stays zero unless a
replacement is bound.
