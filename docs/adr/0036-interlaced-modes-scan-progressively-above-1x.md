# ADR-0036: Interlaced modes are scanned progressively above 1x

- Status: Accepted (2026-12-16), amended 2026-12-24
- Date: 2026-12-16

Code references are `file:line` at commit `3c2107010`, which is the code
before the change. Paths under the renderer omit the
`mupen64plus-video-paraLLEl/` prefix; `P/` stands for
`parallel-rdp/parallel-rdp/`. The change is implemented and not yet landed,
so its own code is named by function, not by line.

## Context

In an interlaced (serrated) VI mode a title shows two fields a frame. The
scanout draws each field into every second output row and keeps the other
rows from the previous image (`P/video_interface.cpp:731-736,853-864`,
`rdp_frame_mapping.hpp:41-62`). At 1x that is what the hardware shows.

Above 1x the same arithmetic is wrong.

- At factor N the two fields are drawn one upscaled row apart. The titles
  examined read the second field from one framebuffer line later, which is N
  upscaled rows later, or from the same line half a line lower. The Y start
  and the origin are scaled by N and the Y step is not
  (`P/video_interface.cpp:1301-1320`).
- Measured on a software Vulkan driver (Evidence), from a framebuffer whose
  upscaled rows all differ:
  - at 4x and 8x the rows came out of order, a comb on every edge of a still
    picture;
  - at 2x the rows were in order but every second upscaled framebuffer row
    was never shown, so 2x had the vertical detail of 1x;
  - with the same registers and the same field every scanout, which is what
    n64-systemtest's interlaced screens do, every second output row was
    black.
- Bob deinterlacing existed in the renderer as an alternative. The core
  always weaves (`rdp.cpp:114`, `rdp_frame_mapping.hpp:57-58`): the function
  that would switch it, `parallel_set_interlacing`
  (`parallel.cpp:183-186`), has no caller, and the bob pass also needs
  Downsampling on above 1x. It was never the answer and was not gated.

[ADR-0035](0035-accurate-and-enhanced-are-conditions-of-the-factor.md) names
the interlaced scan as one of the contents of Enhanced. This record decides
what it is.

## Decision

1. **Above factor 1, an interlaced mode is scanned progressively.** When the
   renderer's factor N is 2, 4 or 8, the mode's serrate bit is set and its Y
   step is even, each scanout draws every output row. Output row U shows the
   field position `c = U − N·(2·VStart + s)`, where `s` is 1 for field 0 and
   0 for field 1 (decision 4), and reads the framebuffer `c` times half the Y
   step below the scaled Y start. With a Y step of 0x800 or less the scan
   steps at most one upscaled framebuffer row per output row,
   so no row inside the shown range is skipped. On the rows a field owns at
   1x this is the value the weave computes; the rows between take the
   framebuffer rows the weave never shows above 1x.
2. **The condition is the renderer's active factor**, whatever the size of
   the frame that leaves the core. With Downsampling on, a 2x frame leaves at
   1x size and is still scanned progressively (ADR-0035 section 8).
3. **Only values computed on the CPU change:** the first output row (the V
   start value passed to the shader), the Y step per output line, the serrate
   mask, and a table of horizontal values indexed by output line instead of
   field line. The Y start is not changed. No shader changes, and the shader
   bank is byte-identical before and after.
4. **The first field.** Field 0 is a scanout whose `V_CURRENT` bit 0 is clear
   (`P/video_interface.cpp:185`). A drawn, progressively scanned field-0
   scanout is remembered by its Control, Width, X scale, Y scale, Origin, V
   start and `V_CURRENT` registers, and serves only the scanout that directly
   follows it.
5. **A field-1 scanout of the same buffer is drawn with field 0's
   registers.** "The same buffer" means the same Control, Width, X scale and
   Y step, and an Origin equal to field 0's or exactly one framebuffer line
   after it. Such a scanout uses field 0's Origin, V start, Y scale and field
   bit. Both fields then present the same picture, so a mode whose fields sit
   a fraction of a line apart does not shimmer at field rate.
6. **Any other field-1 scanout uses its own registers and is counted.** The
   count is `CommandProcessor::Statistics::serrated_own_register_scanouts`,
   logged at every shutdown, zero included, so that a missing line is never
   read as zero. Four things lead here:
   - an ordinary buffer swap that lands between a field-0 scanout and the
     next field-1 scanout. The new buffer's origin is more than one line
     from field 0's, so the "same buffer" test fails. This is the common
     way in, and any double-buffered title can take it;
   - a title that renders each field into a different buffer;
   - a mode change between the fields;
   - a field 1 that follows a blank or skipped scanout.

   **What such a scanout shows.** The new buffer, scanned progressively from
   field 1's own registers and field bit. Every row is drawn and in order.
   The field-0 scanout that follows uses its own registers, as every field-0
   scanout does, and is remembered again. By the scan arithmetic the
   own-register picture sits this far from the field-0 picture of the same
   buffer, in upscaled rows at factor N:

   | Mode | Offset |
   |---|---|
   | pairs one line apart, Y step 0x800 | 0 |
   | Monopoly's pair (one origin, Y offsets half a line apart) | 0 |
   | pairs one line apart, Y step 0x600 | N/4 |
   | pairs one line apart, Y step 0x500 | 3N/8 |
   | identical registers in both fields, Y step 0x400 | N/2 |

   **So a swap on that phase can jump or shimmer.** In a mode of the last
   three rows, the picture steps by the offset for the one scanout after
   each swap that lands between field 0 and field 1. A title that swaps
   every frame on that phase shows the step on every second scanout: a
   shimmer at field rate, of a quarter to a half of a native line. A swap
   that lands between field 1 and the next field 0 never takes this path.
   In the modes of the first two rows the picture does not move. In every
   mode but the identical-register one, the window such a scanout draws
   starts N output rows lower, because field 1's V start is one line later;
   for that one scanout the first N rows of the window keep the previous
   image and N more rows are drawn at the bottom. In the identical-register
   mode the window starts N rows higher instead. As built, the scan test's
   two-buffer case checks scanouts of the first and third rows against this
   arithmetic; Verification 2 extends it to every row. Whether any title
   swaps on the bad phase is not known (Evidence), and Verification 10 is
   the check for it. If a title does,
   the remedy to rule on is to remember how the pair's registers differ, in
   place of field 0's registers, and to derive field 0's registers for the
   new buffer; that is not built and would amend this record.
7. **A load rebuilds the remembered registers; it does not drop them.** They
   are display persistence and are never saved: the savestate format and the
   `PRVI` chunk are unchanged. On a load they are rebuilt from the loaded
   machine's VI registers, when those are the registers of a drawn,
   progressively scanned field-0 scanout. The loaded registers are those of
   the saving run's last scanout, so the scanouts after a load equal the
   saving run's. Dropping the registers on a load was tried and rejected:
   scanouts after the load then differed from the saving run's in every
   register pair but one.

   This relies on a state being saved between a scanout and the next VI
   register write. That holds today: a frame ends at the scanout, and the
   load restores the VI registers before the renderer's load hook runs
   (`mupen64plus-core/src/main/savestates.c:459-472,735-739`). If saves at
   other instants arrive, or presented passes are skipped for frames never
   shown ([ADR-0028](0028-one-machine-two-outputs.md) decision 14), the
   remembered registers either join the savestate or the first scanouts
   after such a load join
   [ADR-0019](0019-deterministic-emulation-state-gates.md)'s exemption.
   That landing amends this record.
8. **Limits, by decision.**
   - Amended 2026-12-22: a mode with an odd Y step kept the weave, because
     the step cannot be halved exactly. Turok 2 and Armorines have one (0x68B),
     as does Rogue Squadron (0x7B9), and showed a comb on every edge above 1x. Two output rows step by exactly the Y step,
     so such a mode now takes its line positions every two output rows and
     scans progressively like the others.
   - A Y step above 0x800 skips framebuffer rows, as it does at 1x.
   - A title that reads its two fields from two half-height buffers would
     show one field a scanout, each from its own registers (decision 6).
9. **Factor 1 and non-interlaced modes are unchanged**, byte for byte, with
   every option combination (ADR-0035 section 2).
10. **Bob deinterlacing is removed, in its own state-neutral commit** ahead
    of the scan change. Every capture at every factor is byte-identical
    before and after it, the previous-frame blend that the same flag switched
    on stays on, and the shader bank stays byte-identical: the two
    deinterlace shaders stay in the bank, unrequested, and their removal is a
    later bank change with its own check. `parallel_set_interlacing` also
    stays; it still has no caller and now only switches the previous-frame
    blend. Removing it is cleanup outside this record.

## Consequences

- Interlaced captures at 2x, 4x and 8x move and are re-minted with the
  landing. The change is visible and intended:
  - n64-systemtest's interlaced screens become a stable line-doubled picture
    in place of alternate black rows;
  - Monopoly's screens (one origin, fields half a line apart) and the hi-res
    titles' screens show every row in order, the same in both fields.
- An interlaced mode above 1x no longer shows the hardware's field
  alternation. A picture that differs between its two fields by design shows
  field 0's picture in both scanouts when both read one buffer.
- The scanout of an interlaced mode above 1x now carries state from one
  scanout to the next that is not the previous image. It is rebuilt on a
  load, so it adds nothing to the exemption in
  [ADR-0019](0019-deterministic-emulation-state-gates.md)'s
  amendment of 2026-11-21: in a progressively scanned mode every row of the
  active area is drawn each scanout, so the dropped previous image is not
  seen inside the active area. Rows and columns outside it still come from
  the previous image, as that amendment already covers.
- A buffer swap between the two fields can step the picture by up to half a
  native line for one scanout in three kinds of mode (decision 6). No title
  is known to do it and none has been checked.
- A progressively scanned frame costs one table of at most 576 entries built
  on the CPU each scanout. A non-interlaced scanout adds one copy of the VI
  registers and a few compares.
- No gate lane held an interlaced scene when this was written. The landing
  adds them, at 1x and above, or records the gates that need them as not run
  (Verification).

## Verification

Gates 1 to 3, 5, 7 and 8, and gate 4 on every existing scene, are required:
the landing passes them. Gates 6, 9 and 10 and the interlaced part of gate 4
need interlaced scenes in the lanes. The landing adds at least one scene for
each register family (a pair one line apart with a Y step of 0x800, a pair
from one origin half a line apart, and a mode whose offset in decision 6's
table is not zero) and passes them too, or it lands with those recorded as
not run; they are run with the first capture re-mint after the landing, and
the landing record stays open until they pass.

1. **The scan test**, `emu.unit.vi_weave_lavapipe`, on a software Vulkan
   driver at 1x, 2x and 4x in the unit suite, and at 8x in one of two forms.
   Either satisfies this gate, and the landing says which it ran:
   - a reduced 8x case that runs within the unit suite's memory limit and
     covers every register pair and every check below; or
   - the full 8x run (`VI_WEAVE_8X=1`), executed at least once for the
     landing on a host with the memory for it, with the reason and the
     memory limit used written in the landing record. The full run peaked
     near 10 GB when measured.

   The framebuffer is drawn by the RDP so that every upscaled row differs,
   and is first read back through non-interlaced scanouts. For each of eight
   register pairs, above 1x, with every VI filter off:
   - going down a column, the framebuffer row shown never decreases;
   - it grows by exactly one per output row with a Y step of 0x800, and by at
     most one with a smaller step, so every upscaled row in range is shown;
   - each output row shows the row the scan arithmetic of decision 1 names;
   - consecutive scanouts of one buffer (field 0, field 1, and on) are
     identical once the previous image is of the same mode.

   With the VI scale filter on, the first and last of these are checked
   again. The eight pairs are: identical registers with the field
   alternating, and with the field held at 0 (both Y step 0x400); Monopoly's
   half-line pair; and five pairs one line apart, of widths 640 and 596 (Y
   step 0x800), 392 (0x600), and 412 and 376 (0x500). At 1x the test checks
   the rows against the weave arithmetic.
2. **Two buffers, and a swap between the fields.** In the same test:
   - two buffers read by alternating fields each show only their own buffer,
     and every such field-1 scanout is counted;
   - the swap of decision 6 is scanned: field 0 of one buffer, then field 1
     and field 0 of another. It runs at every factor gate 1 runs, on one
     pair of each row of decision 6's table: a 0x800 pair, Monopoly's pair,
     the 0x600 pair, a 0x500 pair, and identical registers with the field
     alternating. Every output row of every scanout is checked against the
     scan arithmetic for the registers that scanout uses, and the field-1
     scanout is counted exactly once. In the last three modes the field-1
     scanout and the field-0 scanout after it must read different
     framebuffer rows on the output rows both draw; in the first two they
     must read the same ones.

   The offsets N/4 and 3N/8 are not whole rows at 2x, so the test asserts
   each row's reading against the arithmetic, never a shift by a number of
   rows. This case is the required check that the own-register path is
   exercised in every mode whose offset is not zero. It needs no lane scene
   and cannot be recorded as not run. As built, the test has the first
   bullet only, on the 640-wide pair and the 0x600 pair; the swap case is
   added before the landing.
3. **Save and load.** In the same test, a state saved after a field-0
   scanout and one saved after a field-1 scanout are each loaded into a
   fresh renderer with the loaded VI registers, and the scanouts that follow
   are byte-identical to the uninterrupted run's, for every pair and factor.
4. **1x unchanged.** Every 1x capture, interlaced scenes included, is
   byte-identical to the previous build's on every driver.
5. **Non-interlaced unchanged.** Every non-interlaced capture at every factor
   is byte-identical to the previous build's.
6. **Cross-driver.** The new interlaced captures at 2x, 4x and 8x are
   byte-identical across drivers.
7. **State.** The 1x-and-N state relation
   ([ADR-0025](0025-tiered-verification-and-state-relations.md) decision 3).
8. **Shader bank** byte-identical before and after, for both commits.
9. **The re-mint is read by hand.** For each re-minted interlaced capture the
   reader confirms: no comb on a still edge; no missing or doubled band of
   rows; the picture lies within one native line of the 1x capture of the
   same frame. The confirmation is written in the re-mint's justification,
   one line a capture.
10. **Own-register scanouts and field identity, per scene.** A single
    capture cannot show a one-scanout step, so the hand read does not cover
    decision 6. For each interlaced scene in the lanes above 1x:
    - the run's own-register count is read from its log and recorded. The
      count is logged at every shutdown, zero included. A run whose log has
      no count line fails this gate: absence is never read as zero;
    - one count for each entry into an interlaced mode is expected, because
      a mode entered on field 1 has no remembered registers. A higher count,
      or a count that grows with the run, in a mode whose offset in decision
      6's table is not zero goes to the owner, who rules on it before the
      landing;
    - on a still screen, with the gamma-dither option disabled, the captures
      of two consecutive frames, one of each field, are byte-identical.

    **At least one scene is in a mode whose offset in decision 6's table is
    not zero.** In a mode of offset 0 the own-register picture equals field
    0's, so the still-screen comparison cannot fail there whatever the title
    does. Without such a scene this gate is recorded as not run for those
    modes. It is never recorded as passed on scenes of offset 0 alone.

    **The synthetic part is required whatever the lanes hold.** Gate 2's
    swap case is this gate's check of the scanout itself in the modes whose
    offset is not zero. Gate 10 is not recorded as passed for a mode, with or
    without a lane scene, unless that case has passed for the mode.

    - *What the scenario set holds* (Evidence). One scenario starts in such
      a mode: `re2-lab-20261020-050544-7b2d054a-drive-seg01`, Resident Evil
      2 in its 412-wide mode of Y step 0x500, offset 3N/8. It is the scene
      this gate uses, run above 1x. Whether its screen is still, and for how
      many frames it stays in that mode, is not known until it is run.
    - *Coverage gap.* No scenario was found in a mode of Y step 0x600, or in
      an identical-register mode whose field alternates. For those two modes
      gate 2's swap case is the only check, and it is synthetic: it shows
      what the scanout does on a swap, not whether a title swaps there.

A capture here is the core's presented frame at its own size (ADR-0035
section 9).

Not covered by any gate until the lanes hold interlaced scenes: a
progressive scan with the shipped VI filters on. The scan test runs with
every filter off, and again with the scale filter alone.

## Evidence

- **The fault.** A diagnostic test on a software Vulkan driver (Mesa
  llvmpipe) drew a framebuffer whose upscaled rows differ and scanned it with
  three interlaced register pairs at 1x, 2x, 4x and 8x, VI filters off and
  on: 24 cases. 1x and 2x were in order in every case. 4x and 8x were out of
  order in every case, 12 of 24. A model of the scan arithmetic matched all
  40,380 row readings, and gives the 2x result: 119 of about 240 rows of each
  field's range never shown for the 0x800 pairs.
- **The fix.** The scan test of Verification 1 to 3, run on the code before
  the change, fails 409 checks, all above 1x and none at 1x. On the change it
  passes at 1x, 2x and 4x in the unit suite and at 8x by hand. 146 readback
  files (non-interlaced scans at all four factors, and interlaced scans at
  1x) are byte-identical before and after. The shader bank is byte-identical.
- **Which titles, and how they place their fields.** Saved machine states of
  36 ROM images were read: 86 of 27,567 states were in an interlaced mode,
  from 9 images of 8 titles, all NTSC. The VI mode tables in those states'
  memory give each title's register pair. Every title reads both fields from
  one buffer: either the second field's origin is one line after the first's
  with a Y step of 0x800 (0x600 and 0x500 in Resident Evil 2's own modes), or
  both fields share one origin and differ by half a line in the Y offset
  (Monopoly). So every title's mode addresses both fields within one buffer.
  A mode table cannot show when a title swaps buffers: whether a title swaps
  between the two fields is a run-time fact and has not been measured.
- **The offsets of decision 6.** Computed from the scan arithmetic of
  decision 1 for each register pair. The scan test's two-buffer case runs
  the 640-wide pair, where own registers give field 0's picture, and the
  0x600 pair, where they do not, and expects two counted scanouts in each.
- **The scenario set, searched for interlaced modes.** The VI registers
  were read from the saved machine states the scenario set refers to: the
  start state and the recorded end state of each of the 424 lab scenarios
  (31 titles), the end states in their expectation files, and the end
  states of 9,588 lane-run records (223 scenarios). An interlaced state was
  classed by its Y scale register against decision 6's table.
  - Five scenarios touch an interlaced mode. Four are Pokémon Stadium 2 in
    the 640-wide mode of Y step 0x800, offset 0. One is Resident Evil 2,
    starting in the 412-wide mode of Y step 0x500, offset 3N/8; its recorded
    end state is progressive.
  - No lane-run end state was interlaced.
  - Limits. Only the start and the end of a scenario are seen, so a screen
    in between is not. The start states of 8 scenarios, 194 of 407
    expectation end states and 5,516 of the 9,588 lane-run end states were
    not stored where they could be read. The conformance ROMs have no
    saved states and were not searched this way; of them, n64-systemtest is
    known to hold field 0 in its interlaced screens, so it never draws a
    field 1.
- **Not verified.**
  - Nothing here was run on a hardware driver. All pixel evidence is from the
    renderer driven directly on a software driver.
  - A savestate taken mid-interlace has not been loaded through a frontend.
    That the loaded VI registers are those of the saving run's last scanout
    is read from the core's frame and load order, not run.
  - PAL interlaced modes are handled by the same code and were not exercised.
  - As built, the own-register count is logged only when it is not zero, and
    the scan test has no swap case. Decision 6 and Verification 2 state what
    the landing needs; both are small changes and neither is made yet.
  - The saved states show where a title was when it was saved. An interlaced
    screen that no state caught is not covered, which is what the counter of
    decision 6 is for.
  - The renderer learns the field from the stored `V_CURRENT` register, which
    the core updates when the guest reads it
    (`mupen64plus-core/src/vi/vi_controller.c:433-451`). Whether that tracks
    the field on every title is a separate question at every factor, 1x
    included, and is not settled here.

## Relation to other records

- **[ADR-0035](0035-accurate-and-enhanced-are-conditions-of-the-factor.md).**
  This record is the "Interlaced modes" row of its Enhanced table. Its 1x
  rule, its definition of a capture and its Determinism section apply here.
- **[ADR-0019](0019-deterministic-emulation-state-gates.md),
  amendment of 2026-11-21.** Unchanged and not widened (Consequences).
- **[ADR-0028](0028-one-machine-two-outputs.md) decision 11.** This record
  does not amend ADR-0028.
  - It conflicts with the clause "The image at scale N is the same pipeline
    on the N-times sample grid": above 1x the interlaced scan is not the 1x
    weave on a finer grid. ADR-0028 is itself Proposed, so that clause is
    edited there to name the exception (ADR-0035, Relation to other
    records). This record is Accepted with that edit or after it, not
    before.
  - It depends on "`VI_V_CURRENT`, the interrupt line and the field follow
    from that": decision 4 reads the field from `V_CURRENT` bit 0, so a
    line-accurate device changes how the field reaches the scanout and not
    this decision.
  - It depends on "Scanout receives the register writes of a field with
    their lines and renders one band per change": decision 4 remembers one
    set of registers a scanout. A banded scanout needs them per band, and
    that landing amends this record.
- **ADR-0028 decision 14.** Decision 7 holds while a state is saved at a
  scanout and every frame is scanned out.
- **[ADR-0037](0037-provenance-masks-gate-upscaled-capture-movers.md).** This
  change is gated by its own checks above, not by a mask. Interlaced scanouts
  have no mask until that record's conditions for them are met.

## Amendment (2026-12-24): nothing is read below the mode's last line

In a mode that steps more than one framebuffer line per field line, the last
rows of the scan read up to almost one step below the last field line. That can be
a framebuffer line neither field reads at 1x, with anything in it: Turok 2 (Y step
0x68B) showed a lit row under its picture, taken from line 358 of a picture that a
console reads to line 357.

Above 1x, a row now reads no framebuffer row below the framebuffer line in which
the mode's last output line lies, or the line after it where the vertical filter
mixes that in. The last output line is the field's own last line. For field 0 it is
half a step further down, where field 1's last line lies. The rows below that limit
repeat the last row. The same limit holds for modes that are not interlaced. No
shader changes: a scan that would pass the limit gets one table entry per output row.
