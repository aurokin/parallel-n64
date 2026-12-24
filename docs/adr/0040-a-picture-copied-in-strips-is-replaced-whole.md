# ADR-0040: A picture copied in strips is replaced whole

- Status: Accepted (December 23, 2026), amended 2026-12-24 (decision 6)

## Context

TMEM holds 4 KB, so a game that shows a prerendered picture copies it to the
colour image strip by strip, with COPY-mode texture rectangles. A pack names
such a picture by the Rice checksum of all its rows, as an HLE renderer sees it
in one background command. Our lookup keys what one load brings into TMEM, so
no strip ever matched, and the room pictures stayed native among HD characters:
about 3,200 images of each Resident Evil 2 pack, and the 1280x960 room pictures
of the Ocarina of Time packs.

The two games copy in different shapes. Ocarina of Time loads 320x6 texels per
strip with LoadTile. Resident Evil 2 loads 4 KB per strip with LoadBlock and
copies through a view of the colour image 512 pixels wide; it then draws to the
same image 328 wide, and that second width is the picture's.

## Decision

1. The renderer follows COPY-mode rectangles of whole 16-bit rows of the colour
   image, each strip continuing the last both where it is read in RDRAM and
   where it is written (`HiresPictureCopy`). Anything else ends the copy.
2. When a copy of at least two strips ends, the picture is the texels that were
   loaded. Its width is the colour image's: first the width the game uses for
   that image besides the copy's own view, then the copy's. Its height is the
   number of whole rows copied.
3. The texels are taken when a strip is loaded, as TMEM takes them. A CPU write
   to the source after that does not change which picture is shown.
4. On a hit a compute pass of its own (`picture_copy.comp`) writes the
   replacement over the strips in the presented image. It places texels as a
   COPY-mode rectangle over the whole picture would, one replacement texel per
   output pixel and no filter. RDRAM, hidden RDRAM and the noise seeds of the
   game's own primitives are as without a pack
   ([ADR-0020](0020-replacement-stays-out-of-rdram.md)). When only the strips
   are buffered and the copy has no alpha compare, the presented pass does not
   draw them: the picture hides them all. The native pass always draws them.
   The pass's pipeline is built when a pack with such pictures is attached, so
   no frame waits for it
   ([ADR-0029](0029-presented-pass-work-never-stalls-the-frame.md)).
5. A copy ends before the next draw that does not continue it, when the colour
   image changes, at SyncFull and before a scanout. What the game draws next
   therefore lies on top. A timeline signal does not end it, because the host
   may wait for RDRAM between two strips. A loaded savestate forgets the strips
   before it.
6. The texels are read from RDRAM only when it holds all that was drawn into
   them. A strip the RDP drew into since the last timeline signal is no part of
   a picture; a draw of an earlier list is waited for (amended 2026-12-24: the
   strips were read as they were, so a draw still on its way was hidden by the
   picture of the old texels).
7. On a miss the strips stay as drawn. A copy that stops early, scrolls or skips
   rows, or reads a source the game has drawn into, has another checksum. While
   the image still loads
   ([ADR-0029](0029-presented-pass-work-never-stalls-the-frame.md)), the native
   picture shows too. It is always one or the other, never a mix of strips.
8. Copies are followed only while a loaded pack has a 16-bit image at least 256
   pixels wide. That is a bound, not a guess at a size: the renderer presents no
   narrower colour image upscaled, and a pack image is at least as large as what
   it replaces. The loader finds this out from the package it reads, so packages
   that exist need no new conversion.
9. The source's texels are kept and compared, and the checksum is computed only
   when one differs. The last four sources are kept.

## Consequences

- An effect the game builds from a copy of its own colour image shows the native
  picture, as with any replacement (ADR-0020). A pause menu drawn over such a
  copy has the native room behind it.
- The part of a row that a copy leaves over stays native: Resident Evil 2 copies
  215.4 rows of 328, and the pack's picture has 215.
- The first frame that copies to an image through another view shows the native
  picture, if the frame ends before the game sets the image's own width.
- A picture built from small tiles, columns or scaled rectangles is not followed.
- The texture dump (ADR-0038) does not write such pictures.

## Alternatives rejected

- One rectangle through the replacement rasterizer. It gives the same pixels,
  but its spans, bins and generic per-pixel shader cost 5 to 6 ms per picture
  at 4x on a small integrated GPU, and the strips below were still drawn.

## Verification

- `emu.unit.hires_picture_copy`: both games' shapes; partial, scrolled and broken
  copies; writes to the source before, between and after; two pictures a frame;
  reuse of a checksum.
- `emu.unit.hires_renderer_lavapipe`: the same on the real renderer at 1x, with
  the presented image and native RDRAM checked, a draw on top, each way a copy
  ends, an image still loading, and a savestate between two strips.
