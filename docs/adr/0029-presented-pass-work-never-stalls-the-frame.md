# ADR-0029: Presented-pass work never stalls the frame

- Status: Accepted; the `sync` qualification passed on 2026-12-12 (see
  Runtime qualification). `sync` stays the default wait policy until the
  `async` gates pass. Amended 2026-12-16: `async` is the default, every
  harness run selects `sync` (see the amendment); the long 4x pack-on session
  stays open
- Date: 2026-12-11

## Context

Two kinds of work that only serve the presented image run on the render
thread and block it.

**Replacement loads.** The first use of a replacement reads its payload,
inflates it, converts it to RGBA8, builds the mip chain and uploads it, all
inside the draw that needs it ([ADR-0023](0023-hires-residency-budget-and-descriptor-retirement.md):
"Hi-res loading stays synchronous"). The residency summary already measures
this. Over the 140-scenario pack-on lab lane at 4x (six games, December 2026)
the worst frame of a scenario spent a median 37.7 ms loading, 62.4 ms at the
90th percentile and 130.9 ms at most; 139 of 140 scenarios loaded something.
The worst frame is usually the first-use burst after a state load, which in
play corresponds to entering an area. Larger packs scale this with texture
size.

**Pipeline probes.** For each new static raster state the rasterizer asks the
driver for a specialized pipeline with
`VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT`, and falls back to
the generic variant while a worker compiles the specialized one. The probe is
meant to be free. It is not: retained session logs hold 826 "Stalled compile
(… mode: fail-on-compile-required …)" warnings from two Mesa drivers, 5 to
73 ms each with a median of 11.6 ms, and 40 of them returned "compile
required" after stalling. The stall is the driver call, whether or not it
finds the pipeline. No `VkPipelineCache` exists in this build either: the
vendored `Device::init_pipeline_cache()` is compiled out without Granite's
filesystem, so every lookup goes to the driver's own cache.

Neither kind of work can change emulation state: replacements are sampled
only by the presented pass ([ADR-0020](0020-replacement-stays-out-of-rdram.md)),
and the generic and specialized rasterizer variants compute the same pixels.

## Decision

1. **Replacement payloads are decoded off the render thread.** A draw that
   resolves a replacement which is not resident reserves its slot and bytes
   (admission stays as in ADR-0023, before decode), queues a decode job and
   renders that draw with the game's own texture. A worker reads, inflates,
   converts, clears RGB under zero alpha and builds the mip chain. The render
   thread uploads finished images at the frame boundary, after the command
   ring has drained, within a per-frame byte budget, and only then points a
   descriptor at them.
2. **One loader, two wait policies.** `async` never waits. `sync` queues the
   same job and waits for it inside the draw, so the draw samples the
   replacement in the frame that first needs it, as before this decision.
   Regression on-mode runs pin `sync`; their capture references stay valid and
   gate the shared machinery. The residency summary's `mode=` field reports
   the policy. `async` becomes the default once the long session under
   Verification has run; until then `sync` is, and
   `PARALLEL_RDP_HIRES_LOAD=async` selects the other.
3. **Resolution does not depend on residency or timing.** A pending binding
   keeps the identity it resolved to and binds when its image becomes
   resident, without re-keying. Which asset serves a draw is the same under
   both policies; only the frame in which it first appears differs.
4. **Decode jobs own their inputs.** A job carries the key that names its
   record in the attached provider, the native format a Jabo decode needs
   and, for indexed records, a copy of the palette taken at the draw
   ([ADR-0021](0021-indexed-replacements-resolve-against-live-palette.md)).
   The provider does not change while it is attached. A job never reads
   RDRAM, TMEM or a TLUT shadow, so it is independent of how the RDP is
   scheduled against the CPU.
5. **Reservations are bounded and released.** A reserved slot is not evictable
   and never reaches a descriptor. Bytes reserved but not yet uploaded have a
   fixed cap under `async`; beyond it a request reserves nothing and the next
   draw that resolves the key asks again. A failed decode or upload releases
   its reservation and suppresses retries for that key until the provider
   changes. Detaching or replacing the provider waits for the worker first.
6. **The render thread does not ask the driver for a specialized rasterizer
   pipeline.** If the program does not already hold the pipeline, the state is
   queued for the worker and the draw uses the generic variant. This is the
   path the renderer already takes on devices without pipeline-creation cache
   control and on the NVIDIA proprietary driver, where the vendored Vulkan
   layer disables the probe.
7. **No ahead-of-time warm-up list and no Fossilize replay.** With decision 6
   nothing waits on a specialized pipeline, so a recorded per-game state list
   would only shorten the time spent on the generic variant.
8. **A persistent `VkPipelineCache` is allowed, not required.** The frontend
   glue may load and save one size-capped blob through the vendored
   `Device::init_pipeline_cache(data, size)` and
   `get_pipeline_cache_data()`; the MIT renderer gains no file access. It is
   adopted only if a run with the driver's disk cache disabled shows a lower
   first-boot compile total; drivers that persist their own cache gain
   nothing from it.

This supersedes the first sentence of ADR-0023's decision. The rest of
ADR-0023 (budget, eviction after eight unused frames, descriptor retirement)
is unchanged; the eight frames of a loaded image count from its upload.

## What is deterministic

- **Emulation state, always.** A binding changes only what the presented pass
  samples ([ADR-0020](0020-replacement-stays-out-of-rdram.md)), so RDRAM, save
  states and save files are the same with packs off, under `sync` and under
  `async` at any worker speed. Strict state parity gates both policies.
- **Presented output under `sync`, with specialized pipelines pinned.** Every
  replacement is resident at the draw that first uses it. Decision 6 adds one
  input the scenario does not fix: whether a draw early in a session is shaded
  by the generic rasterizer variant or by the specialized one, which depends
  on how fast the pipeline worker ran. The two variants compute the same
  native pixels, which feature-off captures gate, but on a replaced draw,
  filtered in floating point, they can differ by one step in a channel: one
  pack-on capture three frames into a session moved by six such pixels.
  Gating sessions therefore set `PARALLEL_RDP_FORCE_SYNC_SHADER=1`, so every
  draw waits for its specialized variant, and a capture is then a function of
  the scenario and gates against its reference. A player's first frames may
  show the generic variant's result.
- **Presented output under `async`, once settled.** While `pending` in the
  residency summary is not zero a frame may show the game's texture where a
  replacement is loading, and which frames do depends on the host. That is
  not gated. When nothing is pending, a paused panel shows what `sync` shows.
- **Not deterministic under `async`:** the counters of draws that sampled a
  replacement (alpha kill, texrect snap lift, cutout), the frame in which a
  decode failure is known, and, when the budget is saturated, admission
  itself: a reservation cannot be evicted, so a slow load can refuse a
  request that a finished one would have made room for. None of these reach
  emulation state. Lookup hit counts match `sync` unless a load fails or the
  budget saturates: a key counts as a hit when it resolves to a slot,
  reserved or resident.

## Consequences

- Under `async`, a replacement can appear one or more frames after its first
  draw. Presented output is then timing-dependent; emulation state is not.
- The fixed pipelines (binning, depth blend, VI and the generic rasterizer)
  still compile synchronously at first use. On a cold driver cache that is a
  start-up cost, measured at about 0.2 s and 1.7 s on the two drivers
  observed.
- Raw package compression no longer costs render-thread time and can become
  the converter's default.
- No PHRB change and no new dependency. The worker reuses the renderer's
  existing `WorkerThread`.
- `sync` now hands each load to the worker and waits for it, so both policies
  run the same decode, reservation and upload code.
- A frame uploads at least one finished image whatever its size, so one image
  larger than the per-frame budget still costs its whole staging copy in one
  frame.

## Verification

- Unit: reservation, upload and release accounting with a fake decoder;
  refusal at the pending-bytes cap; a pending slot is never evicted or bound;
  provider change with jobs in flight; the two policies resolve the same
  record for the same request sequence.
- `sync` lane: every existing on-mode capture reference and strict
  feature-off state parity reproduce unchanged.
- `async` lane: strict feature-off state parity on the same scenarios;
  render-thread load time per frame stays within the upload budget; after the
  queue empties the capture equals the `sync` capture of the same frame on a
  paused, settled panel; visual review of area transitions for pop-in.
- Pipelines: feature-off and on-mode captures and end states are unchanged;
  logs hold no `fail-on-compile-required` stall; paired throughput is within
  noise.
- A long pack-on session at 4x under the automatic budget, with periodic
  residency summaries and process memory sampling, before `async` becomes the
  default.

## Implementation status (2026-12-11)

Decisions 1 to 6 are implemented. Decision 7 declines work. Decision 8 is not
implemented.

- The loader is `parallel-rdp/rdp_hires_loader.hpp`, free of Vulkan so that
  `emu.unit.hires_loader` covers its state machine and both wait policies.
  [ADR-0023](0023-hires-residency-budget-and-descriptor-retirement.md)'s
  policy now reserves and commits in two steps.
- The frame-boundary upload runs where the frame context advances, with the
  command ring drained. With a threaded ring that is the emulation thread,
  while the ring's thread is idle.
- Fixed values: 256 MiB of reserved bytes may wait for upload; a frame uploads
  8 MiB of mip-chain bytes. `PARALLEL_RDP_HIRES_UPLOAD_BUDGET_MB` overrides
  the second for measurement.
- The residency summary appends `pending`, `refused_deferred`,
  `pending_frames_max` and `load_ms_worker` after `heap_budget`.
  `load_ms_total` and `load_ms_max_frame` remain the drawing thread's time,
  which under `sync` includes waiting for the worker.
- Verified: the unit items above, also under thread and address sanitizers,
  and the regression runner's contract for the pinned policy. Nothing under
  Verification that needs a running core has been run.

## Runtime qualification (2026-12-12)

The `sync` qualification passed on the landing that introduced the loader and
the probe removal, with specialized pipelines pinned in on mode:

- (a) Feature-off lane, 147 scenarios: every capture, RAM cue and save file
  equal to the previous landing's; end states differ only in the landing's
  declared classes.
- (b) Pack-on lane, 140 scenarios: every capture equal to its reference, end
  states equal to the feature-off lane's, no stall in the logs. Before the pin
  one capture differed (the variant effect above); with it none does, also
  with the driver's shader cache disabled.
- (c) The same 140 scenarios under `async` on a second driver (ANV, against
  RADV for (b)): every end state equal to `sync`'s.

The `async` gates (a long pack-on session under the automatic budget, and
settled-panel capture equality) are not yet run; they decide the default.

## Amendment (2026-12-16): `async` by default, `sync` in every harness run

Decided before the long session under Verification has run, so this
replaces the condition in decision 2 under which `async` was to become the
default.

1. **The built-in policy is `async`.** A player's frame never waits for a
   replacement. `PARALLEL_RDP_HIRES_LOAD=sync` still selects the other policy.
   There is no core option for it; a platform without environment variables
   gets `async`.
2. **Every harness run selects `sync` explicitly**, so no lane runs the
   default by accident and every existing capture reference stays valid. The
   regression runner pins it in both modes and replaces any inherited value;
   its records keep the policy requested and the `mode=` the core reported,
   and the `hires.load_policy` gate fails an on-mode session whose core ran
   another. The benchmark runner pins it in every Linux process, checks it
   on pack cells and refuses to compare summaries taken under different
   policies. Both adapters default a session to `sync` when the caller has
   not chosen. An `async` run is always an explicit choice and its own
   condition.
3. **The settled-panel gate**, made exact. A frame is *settled* when no slot
   is reserved at its end, before the next boundary's uploads. Only the
   frame-boundary upload and a drain release a reservation, so a frame that
   ends with none had none at any point: every replacement its draws resolved
   was resident when they resolved it and no binding was waiting. The gate
   holds when:
   - **in every frame**, a draw samples either the game's texture or the
     whole replacement. A slot reaches the rasterizer's binding only once it
     is resident, that is with its full mip chain uploaded and its descriptor
     written; a reserved, decoding or decoded-but-not-uploaded slot never
     does;
   - **in every settled frame**, the presented output equals what `sync`
     presents for the same draws. The exceptions are those under "What is
     deterministic": a failed load and a saturated budget.

   Under `sync` every frame is settled. The residency summary appends
   `unsettled_frames`, always zero under `sync`, and the core logs
   `Hi-res loading settled: frame=N unsettled_frames=K` when a run of unsettled
   frames ends. A capture taken after that line, with no unsettled frame since,
   is a settled panel and can be compared with the `sync` capture of the same
   frame. `frame` counts the renderer's frame boundaries, not emulated frames.

Verified: `emu.unit.hires_loader` drives the loader, the binding split the
renderer uses and the settle tracker with images whose every texel is
checked. It covers a half-decoded image held for six frames, an image left
over the per-frame upload budget, failed decodes and uploads, a tile bound
once and drawn in later frames, and a scripted scene under `sync`, a prompt
`async` worker and a stalled one: every settled frame equals `sync`, and
every other draw shows `sync`'s replacement or the game's texture.
`emu.unit.hires_renderer_lavapipe` checks the same gate through the real
renderer on lavapipe: under `async` the frame that binds the replacement
presents the whole native texture and is counted unsettled, and the next
presents the whole replacement, counted settled, equal to the `sync` draw.
The runner, benchmark and adapter contracts cover the forcing.

Not verified: settled-panel capture equality on a running core, and whether
the GPU can ever read an uploaded image before its copy completes under
`async`. That ordering is Granite's upload synchronisation, the same as under
`sync`; only the moment of upload differs, so synchronisation validation
should run once under `async`. The landing gates both with one RADV `async`
session under the validation layer and synchronization validation, whose
settled captures must equal `sync`'s, and gates the frame time of `async`
against `sync` over settled frames only.

Open: the long pack-on session at 4x under the automatic budget. It is not a
gate for this amendment, which was decided without it, and it stays open
after the amendment lands.

## Amendment (2026-12-24): several workers, newest first

Decoding uses half the hardware threads, one to four, instead of one worker.
A job that a later frame still asks for goes before one that only an earlier
frame did, so after a change of place the new place's textures are not queued
behind the old one's; among equals the oldest goes first. A drain forgets the
queued jobs and waits for those in flight. The summary appends `wait_ms_total`
and `wait_ms_max`, the time from request to upload.
