# Building and testing ParaLLEish

ParaLLEish is a libretro N64 core based on Mupen64Plus and paraLLEl-RDP, with
GLideN64-compatible high-resolution texture replacement, deterministic
regression tooling and conformance tests.

The shipped core uses Mupen64Plus with Vulkan paraLLEl-RDP. Angrylion, Rice,
Glide64/Glitch64 and gln64 renderers are not included. Both RSPs are low-level.
A default build on x86-64 Linux contains paraLLEl-RSP and CXD4, and the RSP
option's `auto` selects paraLLEl-RSP. Every other platform builds CXD4 only
until it is built and tested with paraLLEl-RSP (`HAVE_PARALLEL_RSP=1` opts
in); `HAVE_PARALLEL_RSP=0` or `./run-build.sh --no-parallel-rsp` builds CXD4
only anywhere.

## Build And Test

No package manager is used.

```sh
./run-build.sh                    # both RSPs on x86-64 Linux
./run-build.sh --no-parallel-rsp  # CXD4 only
./run-tests.sh --profile emu-required
```

The required profile is display-free. Runtime qualification launches
RetroArch, occupies a display or headless Vulkan device, and needs locally
staged inputs: the public conformance ROMs
(`./run-tests.sh --profile emu-conformance-roms`) and the
[regression scenario runner](../tools/regression/README.md).

Run emulator-facing tests one at a time. See
[Emulator Testing](EMU_TESTING.md) for profiles and prerequisites, and
[ADR-0025](adr/0025-tiered-verification-and-state-relations.md) for what
gates a change.

If you build from an existing checkout, run `make clean` once after updating:
the removed renderers' headers are still listed in old dependency files.

## Runtime Inputs

ROMs, texture packs, savestates, binaries, and generated evidence are not
tracked. Scenario runners accept repository-relative inputs and existing
environment overrides; the primary pack override is
`PARALLEL_RDP_HIRES_CACHE_PATH`. Without that override, packs load from
`<system>/parallel-n64/hires/<ident>.phrb` and/or matching `<ident>/`
directories, case-insensitively; without one, from
`<ident>_HIRESTEXTURES.hts` below `hires/` or in
`<system>/Mupen64plus/cache/`. The ident is the header Name through its first NUL, with trailing spaces trimmed and `:` and `/` replaced by `-`. CPSJ/CP2J
and names unusable as filenames use the four-character game code instead.
Packages load in name order, files before directories; later packages win.
Notifications name a pack that is there but not usable (wrong name, wrong game,
not converted) and warn about mostly hidden packages; no pack at all is only
logged.
See [pack setup](../assets/TEXTURE_PACKS.md#format-contract).
Do not add machine names or personal
checkout roots as product defaults.

RetroArch is discovered on `PATH` unless explicitly selected. Deterministic
scenarios require `RETROARCH_BASE_CONFIG`; they do not use a personal desktop
configuration. See the [regression runner](../tools/regression/README.md#usage).

Pack source and conversion provenance lives in
[Texture Pack Tracking](../assets/TEXTURE_PACKS.md). Generated output belongs under
`artifacts/`.

## Repository Map

- [ParaLLEl video implementation](../mupen64plus-video-paraLLEl/)
- [Libretro integration](../libretro/libretro.c)
- [Renderer behavior tests](../tests/emulator_behavior/)
- [Regression scenario runner](../tools/regression/)
- [Conformance test ROMs](../tools/conformance/)
- [RetroArch adapters](../tools/adapters/)
- [Architecture decisions](adr/README.md)
- [Technical issues](ISSUE_LOG.md)

The [documentation index](README.md) is the shortest route to deeper
material. Agent-specific commands and invariants are in [AGENTS.md](../AGENTS.md).

## Project Boundaries

- This repository owns core and renderer behavior, the gate implementations,
  portable adapters, and renderer evidence.
- RetroArch owns generic frontend control, capture, state, and replay transport.
- Eval scoring, private fleet scheduling, and gameplay/TAS research belong to
  their respective external systems.
- Nothing here may require a private orchestration repository to build or run.

## Upstream

This repository descends from
[libretro/parallel-n64](https://github.com/libretro/parallel-n64) through the
[Parallel Launcher edition](https://gitlab.com/parallel-launcher/parallel-n64).
That edition credits Matt Pharoah, Wiseguy, Aglab2, and devwizard64 for its
fork-specific work. Additional component authors and licenses remain recorded
beside their source.
