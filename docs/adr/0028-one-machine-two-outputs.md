# ADR-0028: One machine, two outputs: technical strategy

- Status: Proposed (draft for review; nothing here is implemented); amended 2026-12-12, 2026-12-16, 2026-12-22, 2026-12-23 and 2026-12-24
- Date: 2026-12-11

## Context

The goal is an accurate, fast emulator with hi-res textures and good scaling.
A review of this core against ares, gopher64, CEN64, Mupen64Plus and
Mupen64Plus-Next, upstream parallel-n64, upstream paraLLEl-RDP and
paraLLEl-RSP, GLideN64, RT64 and Angrylion found the following.

**Time is where this core is behind.** CPU time is a flat charge per
instruction with 211 per-game overrides. The VI period is a constant and
`VI_V_INTR` is ignored. An RSP task runs to completion inside the write that
starts it and completes after a fixed delay. The RDP is instant and raises
its interrupt on every `DPC_END` write. Cartridge DMA is far faster than the
bus. ares and gopher64 model all of these from hardware state. An
experimental RSP time slice, not on the main line, showed that the pieces are
coupled: giving the RSP real time exposed the cartridge DMA duration, then
RSP pipeline stalls, then a PI status bit, each as a hang in a different
title.

**Nothing else is a structural deficit.** No reference combines an exact
machine with texture packs and upscaling; the pack ecosystem lives on HLE
renderers. No reference has an RSP recompiler that emits vector code: ares
and paraLLEl-RSP call a helper per vector instruction, the others interpret.

**Where the time goes.** In the default model the RSP is 30–53% of
emulation-thread time, most of it in C helpers called once per vector
instruction. The CPU recompiler is 14–37%. Waking the RDP worker is 6–14%,
and the emulation thread blocks at Sync Full for a median 13% of frame time.
At 4x the benchmark scenes are GPU-bound and three of nine run below real
time on the benchmark host.

**The renderer has drifted behind its upstream.** The vendored paraLLEl-RDP
is the December 2022 export. Upstream has since fixed TLUT sampling, the
mid-texel lookup, perspective in copy mode, noise in the second cycle and 8-bit
framebuffer writes, and added a MoltenVK workaround.

Licences decide what may be taken. The renderer directory is MIT-only
([MIT components](../MIT_COMPONENTS.md)).

| Project | Licence | May enter the core | May enter the renderer |
|---|---|---|---|
| ares | ISC | ideas and code | ideas and code |
| paraLLEl-RDP, RT64 | MIT | ideas and code | ideas and code |
| CEN64 | BSD-3-Clause | ideas and code | ideas and code, with the notice |
| Mupen64Plus, Mupen64Plus-Next, upstream parallel-n64, GLideN64 | GPL-2.0 (or later) | ideas and code | ideas only |
| gopher64 | GPL-3.0 | ideas only | ideas only |
| Angrylion RDP Plus | MAME licence (non-commercial) | nothing; external oracle only | nothing |

## Decision

1. **One machine, two outputs.** The emulated machine (CPU, RCP, RDRAM and
   time) is one deterministic model, identical on every host, engine and
   option ([ADR-0019](0019-deterministic-emulation-state-gates.md)). Upscaling,
   replacement textures, VI output scaling and every host thread belong to a
   derived presentation view that cannot feed back
   ([ADR-0020](0020-replacement-stays-out-of-rdram.md)). A design that crosses
   that line is rejected. A host thread may compute the view, or a value the
   machine joins at a deterministic machine time; the native render pass is
   the only such value.

2. **One master clock.** A 64-bit counter in units of 1/187.5 MHz: one CPU
   PClock is 2 units, one RCP clock 3, one COP0 Count tick 4. One event queue
   ordered by time, a fixed device priority and insertion order. Count is
   derived from the clock. Device durations come from hardware state.

3. **CPU time is static instruction cost, an exact cache-tag model and bus
   latency, identical in every engine.** The I-cache and D-cache are modelled
   as tags (valid and dirty bits, every CACHE operation, fill and write-back
   time). Cache contents are not modelled; RDRAM remains the single truth for
   data, and all cached access goes through one load and one store path per
   width so that contents can be added later. An event is taken before the
   first instruction that begins at or after its time. The per-game
   CountPerOp table is deleted, and no flat charge replaces it.

4. **The RSP is scheduled, never threaded.** RSP time is static per block
   (three clock units per cycle, pipeline stalls and dual issue included).
   Between two operations on state it shares with the rest of the machine the
   RSP runs ahead privately; the shared operation then executes as a
   scheduled event at its exact time. A CPU access that depends on RSP
   progress inside such a burst restores the burst's checkpoint and re-runs
   the RSP to the CPU's time. Treating RSP reads of shared registers as
   speculative, validated against later CPU writes, is an optimisation of this
   rule and must be state-identical to it.

5. **RDP effects happen at acceptance; RDP busy time is a model of the
   command stream.** Commands take effect, for every observer, when
   `DPC_END` is written; a read of memory with a pending native-pass write
   waits for it. Busy time, the DP interrupt at Sync Full and the DPC status
   and counter registers come from a deterministic integer model computed
   when commands are accepted. GPU completion time is never an input.

6. **Timing lands as one epoch.** Mechanisms land first, state-identical to
   the current behaviour. The behaviour change is a single landing that also
   deletes the paths it replaces: the instant RSP task and its fixed delays,
   the constant VI period, the per-game CountPerOp, SI, VI and AI tables, the
   remaining per-title timing special cases and the DP interrupt on
   `DPC_END`. A register fix that
   changes a bounded class of state and no duration is not a timing change
   and lands at any time. No per-game entry selects a timing model.

7. **Two CPU engines.** The pure interpreter is the reference. One portable
   block recompiler for x86-64 and AArch64 is built around decisions 2 and 3:
   a time budget in a register, I-cache guards at block entry and line
   crossings, an inline D-cache tag check, and the interpreter's own semantic
   functions for exact-critical operations. It is first proven in a
   legacy-cost mode that is state-identical to the interpreter. The hacktarux
   recompiler, the AArch64 new_dynarec and the cached interpreter are deleted
   at the epoch and receive bug fixes only until then.

8. **The RSP gets a vector recompiler.** Vector instructions are emitted
   inline as SIMD, specialised on their operands, with dead accumulator,
   clamp and flag writes removed by a liveness pass, for x86-64 and AArch64.
   CXD4 remains the reference. GNU Lightning is retired with it.

9. **Rebase the vendored renderer onto current upstream paraLLEl-RDP**, then
   re-apply the hi-res changes, before any further renderer work.

10. **Framebuffer effects are presented-domain tiles.** When a texture load's
    source lies inside a live render target and the mapping is provable (same
    row stride, a handled pixel size, no partial overlap), the presented pass
    copies that rectangle of the presented framebuffer, decoded with the
    tile's own format and with a border of true neighbours, and binds it
    through the replacement sampling path. Otherwise the tile samples TMEM as
    today. The native pass is unchanged. The feature has its own switch whose
    off state is byte-identical
    ([ADR-0002](0002-protected-feature-off-property.md)). ADR-0020's decisions
    are unchanged; what changes is its recorded consequence that effects built
    from a framebuffer copy show the native pass's content.

11. **VI is a line-accurate device and a banded scanout.** The device counts
    half-lines from the VI registers and the master clock; `VI_V_CURRENT`,
    the interrupt line and the field follow from that, and the frontend is
    told the real field and audio rates. Scanout receives the register writes
    of a field with their lines and renders one band per change, each against
    the framebuffer as of the band's end, carrying the vertical accumulator
    across bands. The 1x VI output is the hardware image and is compared
    exactly with the reference rasterizer. The image at scale N is the same
    pipeline on the N-times sample grid; filtering it down by N and comparing
    with the 1x output is a diagnostic for review, never a gate.
    `super_sampled_readback` is never exposed.

12. **Hi-res identity stays conformance-based**
    ([ADR-0006](0006-replacement-identity.md)). Added: a tile sourced from a
    live render target is never keyed; resolution results are memoised per
    pack as a cache of an exact computation; and coverage against the
    reference rig ([ADR-0012](0012-gliden64-reference-rig-and-txdump.md)) is
    reported per title with every miss classified
    ([ADR-0015](0015-pack-content-curation-boundary.md)), as a diagnostic and
    not a gate. No heuristic matching and no new hash.

13. **Accuracy spends only banked performance.** The RSP vector recompiler
    and the RDP feed work land before the epoch. The epoch must land at or
    above the preceding release's throughput at 1x.

14. **Saving is exact at any instant.** A state is the machine at one
    instant of the emulation thread: saving rolls the RSP to that instant, so
    a state does not depend on run-ahead, on the RSP engine or on thread
    timing. New machine state (clock and queue, cache tags, VI counter, RDP
    busy model, transfers in flight) is stored in fixed-size chunks. Hidden
    RDRAM bits become host-visible with the native readback so that a save
    needs no GPU round trip. The presented pass may be skipped for frames
    that are never shown.

## Order

1. Verification tiers and harness; finished class-bounded fixes; cleanup
   deletions; the renderer rebase; measurements (CPU timing instrument, GPU
   time by stage, RSP barrier census).
2. In parallel, each state-identical: the RSP vector recompiler; the RDP
   feed; presented-pass work off the frame path; the master clock; the block
   recompiler in legacy-cost mode; framebuffer-effect tiles; banded scanout;
   saves at arbitrary instants.
3. On one integration branch, in stages with development-only switches:
   device time, RSP time, RDP time, CPU time.
4. The epoch, as one landing with the deletions of decisions 6, 7 and 8.
5. Afterwards: sub-millisecond states and run-ahead; GPU work chosen from the
   attribution; AArch64 platforms; cache contents only if a hardware-verified
   test or a title requires them.

If the block recompiler has not reached legacy parity when the interpreter's
timing model passes the hard-title sweep, hacktarux receives the cost model
and the epoch lands with it on x86-64.

## Consequences

- Variable-rate games run at console frame rates, which is slower than today.
  A CPU clock multiplier may exist as an explicit machine setting recorded in
  the state; it is off in every gate and is never a per-game value.
- The epoch changes every state expectation and desynchronises recorded play
  once. That cost is the reason for one epoch instead of several.
- Presented output may depend on settings and, with asynchronous loading, on
  timing. Machine state may not.
- Work stops on: per-game timing or behaviour entries; optimisation of the
  three engines to be deleted and of the Lightning backend; tuning of RSP
  wake intervals and yield heuristics; HLE paths; shader optimisation before
  attribution; user-visible accuracy switches.
- Two new recompilers are the largest cost and the largest risk in this
  record. Both have an exact in-tree oracle (the pure interpreter and CXD4).

## Verification

- Hardware-verified test ROMs come first: timing, cache, TLB, RSP, RDP and VI
  sub-tests must not regress at any stage, and each stage names the sub-tests
  it is meant to pass.
- Exact relations within one build: interpreter and recompiler agree on the
  time and type of every event; CXD4 and the RSP recompiler agree at every
  shared operation and after every rollback; speculation on and off; worker
  mode and thread count; save, load and continue equals continue at arbitrary
  instants; presented pass skipped and not; 1x and N-times machine state.
- The titles that carry a CountPerOp override today are the regression list
  for decision 3. A failure there is a model defect, never a new table entry.
- The epoch is gated on the full library sweep, the hard-title set, the
  conformance suite, and throughput at or above the preceding release.
- Decisions 10 and 11 cannot change machine state; they are gated by strict
  state parity, byte-identical switch-off captures and reviewed panels.

## Amendment (2026-12-12): speed is a user option

Owner decision. Speed and accuracy are both user options, and the faster CPU
is the default. Accurate console speed is a selectable option, not the
default. This changes the first consequence above: variable-rate games run at
console frame rates only under the accurate option. It also narrows the
stop-work item on user-visible accuracy switches: the speed option is one.
Two things are unchanged:

- Determinism ([ADR-0019](0019-deterministic-emulation-state-gates.md)) holds
  under each option. The option is a machine setting recorded in the state,
  never a per-game value.
- The gates run the accurate option, and the epoch's hardware tests are
  judged on it. The fast-CPU option gets its own lanes.

## Amendment (2026-12-16): the frontend audio rate is fixed

Decision 11 says the frontend "is told the real field and audio rates". For
audio that is replaced by the standing decision of 2026-12-11: the frontend is
told one sample rate, 44,100 Hz, for the whole session, and the core resamples
the DAC's output to it. A game may rewrite AI_DACRATE while it runs; following
it at the libretro boundary would need new system AV info and an audio driver
restart on every change, and would make the host audio path part of what a
title does. The machine's AI rate still decides when buffers end and when the
AI interrupt is raised; only the libretro boundary is fixed. The field rate
reported at load is not changed by this amendment.

## Amendment (2026-12-22): RDP time, first version

Decision 5's busy time is implemented for the DP interrupt at Sync Full, the
busy bits of `DPC_STATUS` and the busy counters, as part of the accurate-timing option
([RDP_TIME.md](../RDP_TIME.md)). An immediate interrupt is not only fast: a
title can finish an update in the video field it began in. RDP time alone does
not end Donkey Kong 64's zero divisors (ADR-0026, 2026-12-22): the game computes
while the RDP draws, so that also needs CPU time.

The model is coarse on purpose. Its pixel costs are console measurements; what
small primitives, loads and 32-bit images cost is inferred. It is a separate
device-time member (`dp`) that needs neither the RSP time slice nor PI time, so
it can later serve default play as a lower bound on how fast a list finishes.
`DPC_CURRENT` still reaches `DPC_END` at once.

## Amendment (2026-12-23): the RSP keeps its fixed slice

Decision 4's scheduler, which wakes the RSP only when it does something the
rest of the machine can see, was built as a prototype, timed and dropped. The
RSP keeps running in slices of 48 Counts under the accurate-timing option.

The prototype ran the RSP ahead on private state up to its next shared
operation (a write to a CP0 register, a semaphore read, BREAK), never past a
queued DP interrupt, and took the run back when a CPU access came first. CPU
time per frame at 1x on an Intel host, prototype against slice, median of
eight paired rounds:

| | Super Mario 64 | Mario Kart 64 | Conker's Bad Fur Day |
|---|---:|---:|---:|
| CPU time, prototype / slice | 0.93 | 0.90 | 0.90 |
| RSP wakes per frame, slice | 1,719 | 2,775 | 4,386 |
| RSP wakes per frame, prototype | 1,275 | 1,754 | 1,560 |
| CPU time, slice of 4,096 Counts / slice of 48 | 0.77 | 0.69 | 0.71 |

The bar, set before the measurement, was 0.85 on all three. The last row is
from an earlier run and bounds what fewer wakes can save: such a slice hardly
ever stops, and gives up the timing. The prototype gets about a third of it,
most likely because microcode reaches shared operations often and every run
ahead first copies the RSP's registers and DMEM. The work also needs a rule for
every device event that changes something the RSP can read, and a way back in
savestates. That is not worth a tenth of the CPU time.

Do not build it again unless one of these has changed: the copy costs next to
nothing, or a title is found that needs exact order between RSP and CPU, which
is a reason of accuracy and not of speed. The prototype was not tested for
equal machine states, so these figures say nothing about its correctness.


## Amendment (2026-12-24): framebuffer effects sample a second TMEM

[ADR-0045](0045-draws-of-the-games-own-picture-sample-its-upscaled-samples.md)
replaces the mechanism of decision 10. A load no longer has to map to one
rectangle of the presented framebuffer: the presented pass follows the loads
into a second TMEM that holds every upscaled sample, and each pixel decides on
the GPU whether its samples still belong to the native data. The aim, the
unchanged native pass and the switch with its byte-identical off state stay.

## Relation to other records

If this record is accepted:

- **[ADR-0026](0026-device-time-from-hardware-state.md)** (proposed) was
  revised before acceptance to agree with this record. Its decisions 2 to 5
  and 8 stand as first drafted: durations from emulated state, the PI and SI
  formulas, no new per-cartridge entry, value-only fixes outside epochs. Its
  decision 1 now takes the time base of decision 2 here: CPU time is counted
  in PClocks, half a Count, and RSP time in RCP clocks, three quarters of a
  Count, so exact ordering needs a unit in which all three are integers. Its
  decision 6 now takes the single epoch of decision 6 here, because RSP time,
  cartridge DMA time and RSP stalls proved to be one system and every epoch
  replaces every expectation. Its decision 7 now takes decision 3 here: the
  cache-tag model is chosen now and the diagnostic model calibrates it. That
  record's own evidence, a cache miss or uncached access costing 32 to 103
  CPU cycles against 1, and the 211 CountPerOp overrides are why a flat
  charge cannot delete the table.
- **[ADR-0025](0025-tiered-verification-and-state-relations.md)** gates
  every item here. The epoch is a state-moving landing under its decision 3
  and a release under its decision 6, so the performance anchor resets there.
  Two dated amendments are proposed for it. The relations listed under
  Verification join the table in its decision 3. And for the block recompiler
  of decision 7, agreement with the pure interpreter over whole scenarios is
  an exact relation; its decision 4 keeps that a tracked count, which remains
  right for the engines being retired.
- **[ADR-0027](0027-rdp-effects-at-acceptance.md)** (RDP effects and
  threading) keeps its
  architecture: effects at acceptance, the memory guard, the feed and Sync
  Full work. Not adopted from it: enabling the RSP time slice per game, and
  the fixed wake interval, which decision 4 replaces.
- **[ADR-0023](0023-hires-residency-budget-and-descriptor-retirement.md)**:
  the pending draft that moves presented-pass work off the frame path is
  adopted unchanged.
- **The cleanup plan's engine set** (four CPU engines, Lightning as owned
  code) is replaced by decisions 7 and 8. Its deletions and boundary fixes
  are otherwise unaffected.
