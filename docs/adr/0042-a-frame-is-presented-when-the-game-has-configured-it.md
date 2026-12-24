# ADR-0042: A frame is presented when the game has configured it

- Status: Proposed (December 24, 2026)

## Context

The core gave the frontend one frame per video field, at the field's end, and
raised the retrace interrupt just after it. A game says what the next field shows
in its retrace handler. libultra's VI manager writes all the VI registers there,
`VI_ORIGIN` first and `VI_CTRL` last, and only then wakes the game, which reads the
controllers and draws. So the core showed the registers of the field that had just
ended, and every new picture reached the player one field (17 or 20 ms) after the
game had finished it and asked for it. No game we measured answered a button within
one field.

## Decision

1. A field's end makes a frame *due*. The first `VI_CTRL` write that follows a
   `VI_ORIGIN` write presents the due frame, with the registers as they stand, and
   the frame ends after that instruction.
2. A game that does not write the registers this way has its due frame presented at
   the next field's end, as before. There is one frame per field either way.
3. The rule looks at register writes only. There is no list of games.
4. The machine does not change. What moves is the point at which the frontend gets
   control, so a run of N frames covers the same emulated time, from handler to
   handler instead of from field end to field end.
   `emu.unit.cpu_present_time` holds this for generated programs. Scenes of Ocarina
   of Time run the same events, with the same RDRAM at every field end, either way.
5. The frontend's input is read again at the game's first controller read after a
   frame, because the frame now ends just before that and the frontend may have
   waited since.
6. Whether a frame is due is part of the savestate. An older state loads as "none
   due": its first frame lasts until the next handler.
7. `new_dynarec` (64-bit ARM, not the default engine) cannot end a frame in a store.
   It keeps presenting at the field's end.

## Consequences

- A picture is shown one field earlier, in every mode and at every scale, if the
  game writes its VI registers in each retrace handler, as libultra does. Other
  games keep the old lag.
- The first frame after power-on covers two fields, as no game has set the VI by
  then. A tool that loads a state after one frame lets the boot code run a field
  longer, which no longer reaches the loaded state
  ([ADR-0019](0019-deterministic-emulation-state-gates.md), amendment of the same day).
- Frame N shows what frame N + 1 showed before. Recorded captures and end states
  move by that one field and are recorded again.
- Major League Baseball Featuring Ken Griffey Jr. no longer shows cut-off logos at full
  brightness during and after the fades of its power-on logos.
- A game that draws into the picture being shown is the exception. Its field used
  to be shown after a field of drawing and is now shown before it. A console sends
  the picture out while the game draws, so neither is exact.
- A 64-bit store that covers `VI_CTRL` and `VI_ORIGIN`, in a field whose origin was
  already written, ends the frame between its two halves. A state saved there loses
  the second half when it is loaded. No game is known to do it.
- Register changes in the middle of a picture are still not shown.
  [ADR-0028](0028-one-machine-two-outputs.md) decision 11 (a scanout in bands) needs
  the whole field's writes, so for a game that makes such changes it has to present
  at the field's end.
- The VI registers in a savestate are those of the last presented frame, as
  [ADR-0036](0036-interlaced-modes-scan-progressively-above-1x.md) decision 7 needs.
- `PARALLEL_N64_PRESENT_AT_FIELD_END=1` keeps the old point, to compare the two.
