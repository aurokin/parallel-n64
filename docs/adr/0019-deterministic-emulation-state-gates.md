# ADR-0019: Deterministic emulation-state gates for regression scenarios

- Status: Accepted, amended
- Date: 2026-10-16

## Context

Recorded gameplay — frame-stepped agent and TAS sessions with hashed start and end
savestates — is the cheapest source of broad regression coverage: playing games is
hard for agents, replaying their recordings is not. Repeated programs from power-on
have produced byte-identical savestates in every observed group, including across
hosts, and an immediate re-save reproduces the loaded state exactly. ADR-0002 limits
pixel-digest gates to feature-off parity and remints; it does not address emulation
state.

Replaying 90 recorded eval segments on their recording core reproduced all 9
power-on segments and 69 of 81 savestate-start segments byte for byte. A second
replay of the 12 that differed reproduced the first replay exactly, so the
difference is between the recording and any fresh load, not run-to-run noise.
Replaying three of them as one continuous program from power-on, without the
load, reproduced the recording each time: the savestate omits some emulator
state that affects later timing (see the issue log).

Running the 153 nightly scenarios (Paper Mario, Mario Kart 64 and Super Mario 64)
with and without hi-res replacement left every savestate byte outside RDRAM and
every checkpoint RAM cue identical. RDRAM differed in the frame and depth
buffers, plus two small Paper Mario regions whose role is unconfirmed: a
651-word block in one segment and a single word in one scene.

## Decision

1. A regression scenario is a start (power-on or a savestate identified by the
   sha256 of its decompressed body), a frame program of input and step commands,
   and checkpoints ([`tools/regression/SCENARIO_SCHEMA.md`](../../tools/regression/SCENARIO_SCHEMA.md)).
2. With hi-res replacement disabled, the savestate body hash at the end of a
   scenario and the named RAM cues at its checkpoints are exact gates for a
   runtime class. This extends feature-off parity from pixels to emulation state.
3. Expectations are recorded by an explicit runner pass, store the core identity
   they were recorded with, and change only with a justification naming the change
   that moved them.
4. With hi-res replacement enabled, RAM cues and every savestate byte outside RDRAM
   must equal the feature-off run of the same scenario (`compare_modes.py`).
   RDRAM differences are reported for review: replacement legitimately changes the
   framebuffer and depth contents the renderer writes back. End-state hashes stay
   report-only in that mode, and captures remain review-only (ADR-0004).
5. A scenario built from a recording is qualified before it gates: replaying the
   recorded program on the recording core must reproduce the recorded end state.
   A segment that fails qualification is excluded from gating and kept as a
   finding with its cause; it is not re-recorded into a golden.
6. Gates are fresh-process per scenario. A scenario that is not reproducible
   across two runs on the same core and runtime class is a determinism defect,
   not a flaky test.

Amendment (2026-10-18): with [ADR-0020](0020-replacement-stays-out-of-rdram.md)
replacement no longer reaches RDRAM when upscaling. The on-mode end-state hash
now gates like the off-mode one, and `compare_modes.py --strict-rdram` requires
the on-mode end state to equal the off-mode one at upscaled runtime classes.

Amendment (2026-10-19): savestates now carry the RDP noise seed and saving
resumes like a load (issue log, "Savestate load does not reproduce the saving
run"), so recordings made by such cores reproduce from their saves. Decision 5
still applies: recordings made before the fix keep their qualification
outcome on their recording core.

Amendment (2026-11-20): states also end with a `PRSP` trailer carrying the RSP
task lock and an RSP-neutral register file ([savestate trailers](../SAVESTATE_FORMAT.md)),
so a state saved while an RSP task is yielded continues as the saving run did,
under either LLE RSP. It is written in every state, so every end-state hash
recorded before it changes by the appended bytes; goldens are replaced with a
justification naming this amendment. Older states load as before.

Amendment (2026-12-24): a state without a chunk loads fixed values in its place,
never what the process held before the load. Four places kept the old values: the
RSP registers (`PRSP`), the RDP noise count (`PRDP`), the COP0 latch (`PRCP`), and
with the RSP time slice the RDP registers and TMEM (`PRRG`). They now get their
power-on values, which are what a fresh process that loads after one frame had
in them, so end states recorded that way stay. Not covered: a state made at full
speed never holds the RDP registers and TMEM, and a load there still keeps the
live ones. One value is filled in: loaded before the game has set a scissor, such
a state gets one from its VI registers, since the start value lets nothing be
drawn and some games set theirs only at boot.

Amendment (2026-12-25): with ParaLLEl-RDP every state holds the RDP registers and
TMEM (`PRRG`), not only one with the RSP time slice, so the exception above is
left only for states made before and for one saved while no renderer ran, which
holds none (a mark in the chunk tells). They keep the live ones on purpose: some
games set a register once, at boot, and power-on values would take it from them in
the middle of a session. Every full-speed end state recorded before grows by 6,424
bytes, so its hash changes. N64-speed ones grow by 1,292 and have the mark.
Goldens are replaced with a justification naming this amendment. The 1,292 bytes
(`PRTL`) name the texture loads TMEM came from: with a texture pack a tile would
otherwise draw the image bound before the load over the restored texels. They are
kept without a pack too, as pack-on end states must equal pack-off ones. TMEM
comes back in the GPU copy that hidden RDRAM needs anyway, as run-ahead saves a
state every frame.

Amendment (2026-11-21): with ParaLLEl-RDP, states also end with a `PRVI` chunk
carrying the VI frame counter that seeds gamma-dither noise
([savestate trailers](../SAVESTATE_FORMAT.md)), so a loaded state presents the
saving run's pixels and capture digests after a load can gate like any other.
The previous presented image is display persistence, not machine state, and a
load drops it, so the first presented frame after a load may differ from the
saving run in interlaced output and across invalid frames.
The upscaled copies of RDRAM are derived display state too, not machine state:
after a load at an upscaled runtime class, regions the game has not yet redrawn
are shown from native-resolution RDRAM until it redraws them. At 1x there is no
such exemption.
Every ParaLLEl-RDP end-state hash recorded before it changes by the appended
bytes; goldens are replaced with a justification naming this amendment. Older
states load with a fresh renderer's counter, which is what the scenario runner's
fresh-process loads already had.

Amendment (2026-11-22): states also carry a `PRCP` chunk, the first after the
queue section (after `PRDP`), with bits 63:32 of the six 64-bit COP0 registers
and the 64-bit CP0 latch ([savestate trailers](../SAVESTATE_FORMAT.md)), so a
loaded state continues as the saving run did where a program left values
there that are not a 32-bit program's sign extension, or read a nonexistent
COP0 register. It is written in every state, so every end-state hash recorded
before it changes by the inserted 44 bytes; goldens are replaced with a
justification naming this amendment. Older states load as before (upper halves
derived from the low halves, latch kept).

Amendment (2026-12-10): states also carry a `PRPI` chunk, before `PRSP`, with
the PI bus value of a CPU write to cartridge space still in flight
([savestate trailers](../SAVESTATE_FORMAT.md)); the write's end is already in
the event queue. A state saved during such a write (about 100 Count after
it) continues as the saving run did. It is written in every state, so every
end-state hash recorded before it changes; goldens are replaced with a
justification naming this amendment. Older states load with no write in
flight.

Amendment (2026-12-11): [ADR-0025](0025-tiered-verification-and-state-relations.md)
changes how decisions 2 and 3 apply to the end-state hash. It stays an exact
gate between runs of one build and, for a change declared state-neutral,
against the previous landing's recorded states. A state-moving landing is
accepted by a classified differential that names the commit behind each
difference, instead of a per-scenario justification. RAM cues, save files and
captures keep decision 3 as written. This takes effect when the state ledger
and the differential tool land; until then the rules above apply unchanged.

## Consequences

- Recorded agent play becomes a durable regression corpus; future play follows the
  recording contract so it qualifies.
- A changed end-state hash fails until explained, even when pictures look the same.
- Runtime classes must stay explicit; headless and headed baselines remain separate.

## Evidence

Recorded-segment qualification and continuous-chain replays of October 15–16,
2026 ([issue log](../ISSUE_LOG.md#savestate-load-does-not-reproduce-the-saving-run));
the savestate bridge round-trip and immediate re-save identity checks; the
off/on comparison in [`tools/regression/README.md`](../../tools/regression/README.md#hi-res-presentation-only-check).
