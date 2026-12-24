# ADR-0045: Draws of the game's own picture sample its upscaled samples

- Status: Proposed (December 24, 2026)

## Context

Games build effects from the picture they have drawn: they load strips of the
colour or depth buffer into TMEM and draw them again, whole, tinted, zoomed or
blended with the next picture. TMEM is loaded from native RDRAM. Above 1x such a
draw is a low-resolution patch in a sharp picture: the background of a pause
menu, a motion blur, a transition.

[ADR-0028](0028-one-machine-two-outputs.md) decision 10 reserved a fix: copy the
source rectangle of the presented framebuffer and bind it as a replacement
texture, where the mapping can be proven on the CPU. Two things speak against
that form. A load does not say how it will be drawn: the same strip can be read
as 16-bit texels, as bytes through a palette, or by several tiles at once, and
each needs a rule of its own. And whether the picture in RDRAM is still the one
the renderer drew cannot be known on the CPU without waiting for the GPU.

## Decision

This record replaces the mechanism of ADR-0028 decision 10. Its aim, its switch
and its byte-identical off state stay.

1. **A second TMEM.** For draws that sample a picture, a compute pass
   (`tmem_update.comp`, `FB_EFFECT`) follows the same loads as the native one and
   writes every upscaled sample of each TMEM word beside the native word. Tile
   formats, palettes, strides and block loads need no rules: TMEM is addressed as
   on the console, once per sample.
2. **Native data wins, per pixel, on the GPU.** A pixel takes upscaled samples only
   where it equals the copy those samples belong to (the reference copy the
   upscaled domain already keeps). What the CPU, the cartridge or a native-only
   pass wrote is drawn as native texels. Where more than half of an 8-byte group
   was written, the whole group is native, so that a chance match in a new image
   brings no sample of the old one back. A game that smooths the edges of its
   stored picture on the CPU changes only those edge pixels. The CPU side only
   decides which loads and draws are worth the work (`rdp_fb_effects.hpp`); a
   wrong guess there costs time or sharpness, never a wrong picture.
3. **Sampling runs on the fine grid** (`fb_effect.h`). A native texel is N x N
   fine texels. The coordinate is scaled, the clamp covers the whole last native
   texel, mask and mirror act on native texels, and the filter runs between fine
   texels. If a texel the filter weighs has no upscaled samples, the draw's pixel
   takes the native path, bit for bit.
4. **A rectangle starts from its native sample** and adds the way to the
   subsample. Coverage and edges are those of today, snapped or not, and
   neighbouring strips meet.
5. **Only the upscaled pass uses it.** The native pass, RDRAM and every image at
   1x do not change. It is also off with the ubershader and with super-sampled
   readback. A tile with a replacement keeps the replacement.
6. **Every picture a tile can hold is drawn upscaled**: 16-bit and 32-bit colour
   and 8-bit targets of any width. Up to now only targets at least 256 pixels
   wide were, as nothing could show the samples of a smaller one: a character's
   portrait, a shadow or a coverage image.
7. **No frame waits.** The two programs are built in the background at the first
   load that reads a picture; until they are ready, draws are native.
8. **Switch.** `PARALLEL_RDP_FB_EFFECTS=1` turns it on. It is off by default until
   the pass criterion below is met. Off, nothing changes: the programs of all other
   draws are byte-identical to those before this change.

With a texture pack the presented picture shows the pack's art, and now its copies
do too. Before, a pause menu drew the room behind it in the original textures.

A blur made by the texture filter alone is N times narrower than on the console,
because the filter runs between fine texels. Effects that blend pictures or shift
them keep their size.

## Pass criterion

[ADR-0035](0035-accurate-and-enhanced-are-conditions-of-the-factor.md) asks for one
before the default is on:

- `emu.unit.fb_effect_lavapipe` passes: one-to-one copies in every tested mode equal
  the picture sample for sample, strips have no seams, CPU writes win, and RDRAM
  equals 1x.
- Every scene in the corpus that reads its own picture shows no wrong pixel at 2x
  and 4x, and every other scene is unchanged.
- The cost is below 5 % of GPU time at 4x in those scenes.

## Not covered

- 4-bit and 16-bit IA targets are not rendered upscaled, so draws that sample them
  stay native.
- Pictures the CPU processes before it draws them stay native, by decision 2.
- Perspective-corrected texture rectangles stay native.
