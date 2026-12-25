# ADR-0027: RDP memory effects take place at acceptance

- Status: Proposed (lands with the Count-budgeted RSP time slice, a
  switched-off development option)
- Date: 2026-12-11
- Revised 2026-12-11, before acceptance: decision 6 follows
  [ADR-0028](0028-one-machine-two-outputs.md). The draft selected the time
  slice per title; ADR-0028 changes timing for every title in one epoch and
  keeps the rest of this record (its decision 5).

## Context

With the RSP time slice the CPU keeps running while a graphics task is in
progress, so RDP commands reach the renderer a few at a time and the CPU, the
RSP and DMA can touch RDRAM while the host GPU is still reading textures from
it and writing the color and depth images back. Without an ordering rule the
emulated result depends on when the GPU ran: repeated Star Fox 64 runs to the
same frame produced a different savestate each time, which
[ADR-0019](0019-deterministic-emulation-state-gates.md) decision 6 classes as
a determinism defect.

Guest software can observe RDP progress in three ways: the order of its
commands, the DPC registers (`DPC_CURRENT` and the busy and valid bits), and
the DP interrupt that Sync Full raises. The core has no model of RDP
execution time: it consumes commands inside the `DPC_END` write (or when
FREEZE is cleared), moves `DPC_CURRENT` to `DPC_END` at once, and raises
MI.DP when it consumes Sync Full.

## Decision

1. **Model.** An accepted RDP command reads and writes RDRAM at the moment
   the core accepts it, in command order. Sync Full raises MI.DP at its own
   acceptance. This is the model the core has with the time slice off, where
   nothing can run between acceptance and Sync Full.
2. **Host progress is unobservable.** The renderer may finish accepted work
   at any later host time. An emulated access that could observe unfinished
   work completes that work first: a writer of bytes an accepted command may
   read or write, and a reader of bytes it may write. Host timing, GPU
   progress and thread scheduling may decide only whether the host blocks,
   never a value that is read or written. Polling the renderer is allowed
   only under that rule.
3. **Marks are a superset.** As each command is accepted, the renderer
   integration records the RDRAM it may access: the source span of a texture
   load, and for drawing commands the color image and, when depth is used,
   the depth image, down to the scissor's lower edge. State it has not seen
   marks all of RDRAM. A span may be too large; it may never be too small.
4. **Every path into RDRAM is checked.** CPU loads and stores on all CPU
   engines, RSP and CPU-started SP DMA, PI, SI and AI DMA, cheats, and the
   RDP's own command-list fetch. A CPU engine whose inline accesses cannot be
   routed through the check completes the accepted work after every accepted
   range instead.
5. **Boundaries complete the work.** Savestates, reset, renderer teardown,
   and every return to a frontend that holds the RDRAM pointer. The savestate
   format carries no marks.
6. **Selection.** The time slice is a development option. It is off unless
   `PARALLEL_N64_RSP_TIMESLICE=1` is set when content loads, and the mode is
   fixed from then on. There is no core option, no list of titles and no
   automatic selection. With it off, emulated state and the savestate format
   are what they were without it; a state saved with it on carries the
   chunks described in the savestate format. It becomes the machine's
   behaviour for every title in the timing epoch of ADR-0028 decision 6, or
   not at all.

   *Amendment (2026-12-14):* PI device time also turns the time slice on
   (ADR-0026's amendment of the same date). Selection is still fixed at
   content load and still a development switch.
   *Amendment (2026-12-22):* the checks of decision 4 no longer depend on the
   time slice. They are on in every session, so Sync Full returns to the guest
   without waiting for the GPU and the CPU runs at most one Sync Full ahead of
   it. `PARALLEL_N64_RDRAM_GUARD=0` (development) brings the wait back; the
   emulated machine is the same either way. Making this the default closed
   three paths that the time slice alone had left open:
   - instruction fetch from pending RDP output, including code decoded before
     the RDP command was accepted;
   - the RDRAM a scanout reads on the GPU after the CPU has moved on, now
     marked as input;
   - the first request for the RDRAM pointer by a frontend, which completes
     outstanding work before the pointer is handed out.

   Two refinements keep the checks cheap. For drawing, decision 3's span down
   to the scissor's lower edge is what a writer waits for; a reader waits only
   for the rows a primitive covers, because no other byte changes. (One game
   keeps vertex data in the row behind a small image that its scissor
   includes, and waited there every frame.) And the block JIT stays inline in
   a routed bank when the access's 4 KiB page carries no conflicting mark.
   *Amendment (2026-12-25):* at full speed the checks are off again and Sync
   Full waits for the GPU. `PARALLEL_N64_RDRAM_GUARD=1` (development) turns
   them on. Two things are open before they can be the default there: long
   pictures at 4x that have not been traced to a cause, and a texture pack
   switched on during a game, which the checks refuse because keying would
   have to move to the emulation thread. With the time slice they stay on.
7. **Direction.** Texture-load source bytes are to be captured on the
   emulation thread at acceptance, so that only RDP output needs marking.
   A load whose source is RDP output still in flight keeps the GPU-ordered
   read, which decision 2 already protects from writers.

## Alternatives not chosen

- **Apply RDP writes at Sync Full, the DP interrupt or VI.** The DPC
  registers would report commands as consumed while memory still held the
  previous frame, which a guest that polls them would see. It needs a private
  GPU copy of RDRAM on every host, and an asynchronous commit needs the same
  checks for the committed frame.
- **Complete all work at fixed emulated points such as every VI.** Correct,
  but it serializes the CPU and the GPU every frame. It is kept only for
  decision 5.
- **A fence per command or per texture load.** The GPU completes work per
  submission; waiting after every upload cost 67–83% in four scenes.
- **Track CPU stores and reconcile afterwards.** A read of pending output
  needs the GPU's result before the load completes, so a check before the
  access is still required.
- **Host page protection on marked pages.** RDRAM is imported into Vulkan as
  host memory; changing its protection under a driver's mapping is not
  portable.
- **A runtime heuristic that turns the time slice on.** It would add a mode
  change inside a session to every save and replay.

## Consequences

- The outcome is the same whether the GPU runs early or late, so savestates
  taken with the time slice on gate under ADR-0019 like any others.
- Results with the time slice on differ from results with it off for every
  scenario, because the CPU observes RSP and RDP activity at different
  times. Switch-on expectations are recorded separately, once the scheduler
  stops changing results.
- The check makes the x86 recompiler's memory slow paths reachable for
  ordinary RDRAM accesses. A slow-path defect that used to need an access
  outside RDRAM now changes game state (an LWC1 slow path zeroed the
  neighbouring FPR). Every load and store opcode therefore needs a test
  through the guarded path on each CPU engine.
- Hi-res keying that reads RDRAM while processing a command must run on the
  emulation thread until decision 7 is implemented.
  It announces every span it hashes, at a load and at a draw: a draw may
  hash more of a texture than its load covered.
  [ADR-0020](0020-replacement-stays-out-of-rdram.md) still keeps
  replacements out of RDRAM.
- The ARM recompilers take the slow fallback in decision 4. Their cost is not
  measured.

## Evidence

December 2026, time-slice branch before it joined the main line, x86-64
Linux, one RADV and one ANV host.

- Repeated power-on runs to VI 3,000 of Star Fox 64 and Mario Kart 64, four
  per LLE RSP, ended in one savestate each; without the checks the Star Fox
  runs ended in eight.
- With the time slice on, the two LLE RSPs agreed on the end state, pictures
  and savefile of all 176 lab scenarios.
- The checks cost under 1% of frame time: a recompiled store or load outside
  a marked 4 KiB page costs what it did before, and a DMA check that finds
  no conflict takes 4–6 ns about 2,000–2,500 times per frame.
- With the checks on in every session (2026-12-22), frame time against
  waiting at each Sync Full, one core, paired runs, on an Intel Arc host
  whose frontend does not wait for the GPU every frame:

  | Scene | 1x | 4x |
  |---|---|---|
  | Super Mario 64 | 0.65 [0.63, 0.75] | 0.86 [0.82, 0.93] |
  | Mario Kart 64 | 0.76 [0.65, 0.80] | 0.75 [0.72, 0.88] |
  | Conker's Bad Fur Day | 0.92 [0.82, 1.00] | 0.93 [0.88, 1.02] |
  | Paper Mario | 0.68 [0.60, 0.72] | 0.63 [0.60, 0.67] |
  | Paper Mario, texture pack | 0.49 [0.43, 0.58] | 0.71 [0.39, 0.73] |

  A frontend that does wait for the GPU every frame hides most of this.
- The time slice as a whole cost a median 19% at 1x and 22% at 4x on the
  headless ANV host before asynchronous Sync Full; that cost is in RSP
  scheduling, renderer command hand-off and GPU waits, not in the checks.
- Not yet established: the gain with a display attached (the frontend above
  is headless), the 21 of 55 hard titles not yet run with the time slice on, and the
  ARM and i386 recompilers.
