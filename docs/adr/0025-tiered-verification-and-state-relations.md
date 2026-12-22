# ADR-0025: Tiered verification, observable expectations and state relations

- Status: Accepted, amended (decision; tooling and migration pending)
- Date: 2026-12-11

## Context

Qualifying one landing had grown to about 70 emulator host-hours. More than
half of that re-ran the release build for comparison or re-recorded goldens,
and the result records show where the rest went:

- The end-state hash of every scenario moved at both recent landings (1,088 of
  1,088, then 147 of 147), because any CPU-visible accuracy fix changes saved
  machine state. The observable results barely moved: one RAM cue and 254
  captures the first time, nothing the second. The state review that mattered
  was a decoded differential between the two builds, which attributed every
  difference to a named change.
- CXD4 and paraLLEl-RSP produced identical end states, save files, cues and
  captures on every corpus scenario at both landings, and identical captures
  on 55 hard titles and 435 library boots. Pack-on end states have equalled
  pack-off ones in every run since
  [ADR-0020](0020-replacement-stays-out-of-rdram.md). Feature-off end states
  were equal at 1x and 4x where checked, and equal across two GPU drivers.
- The library boot sweep is the only gate that caught eight commercial titles
  going blank at one COP1 change, while the conformance ROMs and the hard
  titles passed. In four other sweeps no verdict changed. It costs about 16
  host-hours a build.
- Half of the conformance step was 18 sessions of a suite its manifest marks
  non-gating.
- The scenario runner stepped at a median 18 frames a second with about 11 s
  of fixed overhead per scenario. A direct input transport reproduced 67 gates
  byte for byte 3.7 times faster.
- Six frame-rate samples a cell gave ranges of 5 to 8%, and the same two
  binaries measured −5.3% and −1.4% in separate runs.
- The savestate-equality, held-rewind, hard-title and frame-rate gates ran
  from untracked scripts.

## Decision

### 1. Three tiers with host-hour caps

A cap is emulator host time summed over hosts. A lane that runs 25% over its
budget is a suite defect.

| Tier | When | Cap | Content |
|---|---|---:|---|
| Commit | every change to emulation sources | 0.4 h | `emu-required`; `systemtest.base` on the default condition; the smoke scenarios |
| Landing | once, on the merge commit that will be pushed | 9 h (4 h once the runner is faster) | below |
| Deep | weekly, and before every release candidate | 36 h | full conformance product and timing builds; library sweep; every scenario; full RSP, pack and state matrices; reference lanes; full performance; sanitizer unit runs |

Landing lanes: the unit gate; conformance with each ROM run on the axis it
tests (CPU ROMs on three engines, RSP and RDP ROMs on two RSPs,
`systemtest.base` on all six conditions); state determinism; sentinel boots;
the default scenario lane; pack, RSP and repeat equality lanes; 1x
performance; the state differential.

The default lane is the shipped default configuration: the default CPU
engine (amended 2026-12-14: the block JIT, see below), paraLLEl-RSP, 1x, no
pack. Every other axis value runs an equality lane on a
subset; the full product runs in the deep tier. A landing whose diff touches
the RSPs, the renderer or the savestate code adds that axis's full lane.

A landing does not start when the last clean deep run is more than 14 days or
three landings old. When the deep tier catches what the landing tier missed,
one scenario or title per distinct cause is promoted into the landing tier as
a pinned sentinel, and an unpinned member leaves so the cap holds.

The release build is not re-run in a landing, except as the paired baseline of
the performance lane. Comparisons use retained records.

### 2. Observable expectations gate across builds

RAM cues, the end save file, feature-off capture hashes, liveness and boot
verdicts are recorded per scenario and runtime class and change only with a
justification naming the change, as
[ADR-0019](0019-deterministic-emulation-state-gates.md) decision 3 requires.

### 3. End-state equality is a relation, not a cross-build golden

These are exact, computed between runs of one build, and never re-recorded:

| Relation | Protects |
|---|---|
| a repeat on another host equals the first run | ADR-0019 decision 6 |
| saving every frame, and a fresh load, equal the uninterrupted run | ADR-0019 amendments |
| CXD4 equals paraLLEl-RSP | two independent RSP implementations |
| pack on equals pack off, RDRAM included | ADR-0020; ADR-0019 decision 4 |
| 4x feature-off equals 1x feature-off | upscaling stays out of machine state |

Each landing keeps one generation of end-state hashes and bodies for its
lanes: the state ledger. Every landing declares its state effect:

- **State-neutral** (refactoring, performance, tooling): every end state
  equals the ledger. There is no re-record path.
- **State-moving**: the landing lists its difference classes, each naming the
  commit that causes it. A tracked tool decodes the ledger body and the new
  body and assigns every differing byte to a declared class. Residue is
  bisected to a commit or the landing stops. The new bodies then replace the
  ledger.

This replaces the per-scenario justification of end-state hashes in ADR-0019
decisions 2 and 3. The rest of ADR-0019 and all of ADR-0020 are unchanged.

Evidence is keyed by the build commit. Two builds whose objects are identical
apart from the embedded version string are the same build.

### 4. Reference order for accuracy

1. Hardware-verified test ROMs decide CPU, COP0, COP1, TLB, exception and RSP
   semantics. Their expected-failure lists only shrink.
2. Angrylion decides native RDP output for a given command list and starting
   memory, as a ratchet over a fixed set of single-frame dumps. It stays
   outside this repository and is never linked into the core.
3. Agreement between the two RSPs gates. Pure interpreter against recompiler
   gates at unit level. Whole-game agreement between CPU engines is a tracked
   count, not a gate.
4. Game source classifies play findings. GLideN64 stays within
   [ADR-0005](0005-gliden64-oracle-policy.md).

No game-level comparison with another emulator gates anything.

### 5. Play-derived scenarios

A scenario derived from recorded play is diagnostic until it reproduces its
recording twice and under the other RSP, covers a game place and mode no
gating scenario covers or pins a confirmed defect, carries a RAM cue, a strong
capture or a save-file write, and runs at most 1,800 frames. The landing tier
holds at most 8 per game and the deep tier 40. A scenario pinning a confirmed
emulator fault is exempt. Save games outlive savestate formats: each game
keeps a power-on scenario per save type that loads a play save through the
game's menus, and every state-start gating scenario records how to rebuild
its start from one.

### 6. Performance

Alternate release and candidate processes and take the frame-time ratio of
each adjacent pair. Report the median with a bootstrap 95% interval. Start
with 8 pairs a scene and add 4 at a time, up to 24, until the interval lies
on one side of the limit. Discard pairs taken under measured host contention.
Measure at least 10 s per long process.

Limits are against a pinned anchor build, reset only at a release: at 1x the
geometric mean across scenes is no worse than −5% and no scene worse than
−10%; at 4x, gated for renderer changes only, −3% and −6%. A scene
confidently more than 3% slower than the previous landing is attributed to a
named change. Boot time and rewind throughput are tracked in the deep tier.

### 7. Every gate is a tracked entrypoint

Gate implementations live in this repository. Corpus membership and the lane
list live with the private corpus. Host assignment stays outside both.

## Consequences

- A landing costs hours. A regression confined to titles outside the sentinel
  set can land and is found by the next deep run; with no users yet that
  costs a bisect over the failing ROMs.
- A CXD4-only or 4x-only regression outside the equality subsets waits for
  the deep tier unless its change-area lane runs.
- A declared difference class can hide an unrelated change to the same bits.
  The observable gates and the residue rule bound that.
- Cut from the landing: release reruns, the golden record and replay passes,
  the non-gating timing ROMs, the release-format save lane, the second save
  policy and endpoint of the state matrix, and 4x frame rate for non-renderer
  changes. The `other-core` runner outcome goes when the ledger exists.
- `tools/regression`, `tools/conformance` and `tools/benchmark` gain the
  differential tool, the faster transport, per-ROM subjects and the paired
  statistics. [Emulator Testing](../EMU_TESTING.md) is rewritten when they
  land.

## Amendment 2026-12-14: the default lane's CPU engine

The default CPU engine of x86-64 builds is the block JIT, with verify on
([ADR-0032](0032-block-jit-is-the-default-cpu-engine.md)). The default lane
runs it there. The dynamic recompiler was the default lane's engine before
this date and is now an engine of the equality lanes.

The conformance product gains the block JIT as a fourth engine: CPU ROMs run
on four engines and `systemtest.base` on eight conditions. Every block JIT
result must equal the pure interpreter's in the same RSP and timing; a difference
blocks until explained (ADR-0032). Every default-lane mover against the base must
show block JIT == pure interpreter on that scenario.

## Evidence

Landing records of November 22 and December 9–10, 2026: per-lane wall times,
the pairwise capture, cue, save-file and end-state comparisons, and the
classified end-state differential over 147 scenarios. The November 20–25
conformance, hard-title and library-sweep comparisons, including the
eight-title COP1 bisect. The November 23 replay of 67 play-derived gates
through a direct transport. No emulator was run for this record; the budgets
are measured unit costs multiplied by lane sizes.
