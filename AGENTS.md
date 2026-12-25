# Agent Instructions

## Start Here

- [README.md](README.md)
- [Documentation index](docs/README.md)
- [Architecture decisions](docs/adr/README.md)
- [Technical issues](docs/ISSUE_LOG.md)

## Commands

| Task | Command |
|------|---------|
| Build core | `./run-build.sh` |
| Run one test | `./run-tests.sh -R '<test-regex>'` |
| Required gate (display-free) | `./run-tests.sh --profile emu-required` |
| Conformance ROMs (launches RetroArch) | `./run-tests.sh --profile emu-conformance-roms` |
| Regression scenarios (launches RetroArch) | `tools/regression/run_scenarios.py` ([usage](tools/regression/README.md)) |
| Clean profile build | `./run-tests.sh --clean --profile <profile>` |

No package manager is used. Profiles and prerequisites:
[docs/EMU_TESTING.md](docs/EMU_TESTING.md).

## Scope

- The core, renderer, pack converter, regression runner, adapters and their
  tests live here.
- Generic frontend control belongs in RetroArch.
- Recorded gameplay, the scenario corpus, eval scoring and host scheduling stay
  outside this repository.
- Do not add a dependency on a private workspace or a machine-specific host.

## Invariants

- With hi-res and scaling off, behavior stays at least upstream-grade; a
  divergence is deliberate, attributable and tested (ADR-0002).
- Hi-res replacement never changes emulated state: pack-on end states equal
  pack-off (ADR-0020).
- RAM cues, save files and feature-off captures gate exactly across builds.
  End-state equality is a relation within one build (repeat, save/load, both
  RSPs, pack on/off, 1x/4x), not a re-recorded golden (ADR-0019, ADR-0025).
- Hi-res-on regression captures fail on a reference hash change unless
  `--renderer-change` declares it (ADR-0004).
- Core code that reads or writes RDRAM directly calls the guard first
  (`mupen64plus-core/src/ri/rdram_guard.h`): the GPU may still be drawing
  there. A missing call is a rare wrong read that ordinary runs do not show.
- Never gate on image similarity, exact replacement-hit counts or another
  emulator's game output.
- Verification is tiered with host-hour caps: commit, landing, deep
  (ADR-0025). Its tooling is still landing; until then use the lanes in
  [tools/regression/README.md](tools/regression/README.md).
- GlideN64 is a source, key and content reference, not an image target
  (ADR-0005).
- No scene-specific or descriptor-specific renderer overrides.
- No GPL-derived code in the MIT components
  ([docs/MIT_COMPONENTS.md](docs/MIT_COMPONENTS.md)): read references, write
  from documented behavior.
- Emulator-facing runs are serial: one RetroArch per host, held by the
  adapters' runtime lock.
- Before the first release nothing owes backward compatibility: change
  formats, options and savestate layouts when that is the better design.

## Decisions

- A durable decision is an ADR. Take the next free number in
  [docs/adr/README.md](docs/adr/README.md); it lists the reserved ones.
- Change a decision with a dated amendment or a superseding ADR, not by
  editing the original text.

## Inputs And Output

- ROMs, packs, states, binaries, and captures are local inputs, not tracked
  source.
- Generated workflow output belongs under `artifacts/`.
- Accept paths through existing arguments or environment variables; do not
  document personal roots as defaults.

## Commit Attribution

AI commits must identify the actual agent and provider with a
`Co-Authored-By` trailer.
