# ParaLLEish

ParaLLEish is a libretro N64 core based on Mupen64Plus and paraLLEl-RDP, with
GlideN64-compatible high-resolution texture replacement, replacement-aware
scaling, deterministic regression tooling, and conformance tests.

The renderer is the correctness authority. External orchestration may supply
paths and launch parameters, but this repository remains buildable and testable
without a fleet controller or private workspace.

The shipped core uses Mupen64Plus with Vulkan paraLLEl-RDP. Angrylion, Rice,
Glide64/Glitch64 and gln64 renderers are not included. Both RSPs are low-level.
A default build on x86-64 Linux contains paraLLEl-RSP and CXD4, and the RSP
option's `auto` selects paraLLEl-RSP. Every other platform builds CXD4 only
until it is built and tested with paraLLEl-RSP (`HAVE_PARALLEL_RSP=1` opts
in); `HAVE_PARALLEL_RSP=0` or `./run-build.sh --no-parallel-rsp` builds CXD4
only anywhere.

## Playing

ParaLLEish runs in [RetroArch](https://www.retroarch.com/) on Linux and
Windows. It needs Vulkan 1.1 with 16-bit and 8-bit storage: by public driver
reports an NVIDIA GeForce GTX 600, AMD Radeon HD 7700, Intel HD Graphics 520 or
newer, with a driver from late 2018 or later. If the driver lacks something,
ParaLLEish says what on screen.

**What has been tested.** Not every platform has had the same testing:

- **Linux on x86-64** is where ParaLLEish is developed: the full test suite and
  many games run there, on real graphics cards.
- **Windows**: no game has been run on a real Windows PC yet. Super Mario 64 ran
  in Wine only, with RetroArch 1.21.0 and software graphics, and gave the same
  picture as on Linux.
- **Linux on ARM**: no game has been run on a real ARM machine yet. The CPU tests
  pass on one. Super Mario 64, Ocarina of Time and GoldenEye ran under ARM
  emulation with software graphics and gave the same pictures as on x86-64
  Linux.

**Install.** Download the archive for your system from
[Releases](https://github.com/aurokin/parallel-n64/releases). In RetroArch,
set **Settings > Drivers > Video** to `vulkan`. Copy `paralleish_libretro.so`
(Linux) or `paralleish_libretro.dll` (Windows) from the archive into
RetroArch's `cores` folder and `paralleish_libretro.info` into its `info`
folder, and restart it. Choose **Load Core > Nintendo - Nintendo 64
(ParaLLEish)**, then **Load Content** and your game. There are no games
included.

**Picture.** 3D is drawn above the console's resolution by default: 4x on a
graphics card with its own memory (4 GB or more), 2x on other graphics. For the
console's own picture, set **Core Options > Picture > Upscaling** to
`1x (Original)` and restart the game. If a game runs slowly, choose a lower
factor.

**Texture packs.** Extract a pack (`.hts`, `.htc` or a folder of pictures) into
`parallel-n64/hires` in RetroArch's system folder and start the game; a message
names the pack in use. A pack you keep in `Mupen64plus/cache` is found there.
A Project64 (Jabo) pack needs a folder with the ROM's name, such as
`SUPER MARIO 64`. Glide64 `.dat` packs have to be converted first, and any other pack
can be, which makes it load faster: [`tools/hts2phrb.py`](tools/README.md)
checks a pack against your game and installs it:

```sh
python3 tools/hts2phrb.py --cache "pack folder or file" --rom "game.z64" \
  --install "RetroArch system folder"
```

See [pack setup](assets/TEXTURE_PACKS.md) for doing it by hand.

**Saves.** RetroArch writes the game's save to disk when you close the game, and
on x86, Windows and Android also every 10 seconds. On Linux on ARM it does not:
a crash or a power cut loses everything since the game was started. Set
**Settings > Saving > SaveRAM Autosave Interval** to 10 seconds there.

**Two speeds.** **Core Options > Game Speed** chooses between:

- **Full speed** (default): most of the console's slowdown is left out.
  A few games would play too fast that way, or stop; for them drawing takes its
  time here too (`lut_full_speed_rdp_time_id` in `main/rom_luts.c`).
- **N64 speed**: much of the console's slowdown and load times return. It needs
  about twice the CPU work, so heavy games may drop frames on slower devices,
  and a restart of the game.
  - These take about the time they took on the console: cartridge transfers (PI),
    reading the controllers and EEPROM saves (SI), the graphics and audio
    processor's run time and stalls (RSP) and the length of a video field (VI). Drawing time (RDP) is an estimate.
  - Not timed yet: what each CPU instruction and memory access really costs (every
    instruction counts as the same time) and audio output (AI). These use simple fixed or calculated times.

## Current Capabilities

- GlideN64/Rice-compatible draw-time texture identity.
- Texture packs from GLideN64 `.hts` files as published, and from `.phrb`
  packages converted from other forms.
- Replacement-aware texrect, sampling, mip, alpha, and view-key behavior.
- Deterministic RetroArch control through the maintained `agent-control`
  frontend branch.
- Portable regression scenarios and pre-merge runtime qualification.
- Class-level runtime evidence and explicit fallback reporting.

Paper Mario is the strict renderer-validation title. The other games exercise
compatibility breadth and do not define renderer policy.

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
[regression scenario runner](tools/regression/README.md).

Run emulator-facing tests one at a time. See
[Emulator Testing](docs/EMU_TESTING.md) for profiles and prerequisites, and
[ADR-0025](docs/adr/0025-tiered-verification-and-state-relations.md) for what
gates a change.

## Existing Saves And States

The core now reports `ParaLLEish` and builds as `paralleish_libretro.<ext>`.
With RetroArch closed, copy existing files from `ParaLLEl N64/` to
`ParaLLEish/` under your savefile and savestate directories. Copy per-core
configuration/override folders in the same way, and update any explicit
core paths from `parallel_n64_libretro.<ext>`. Keep backups of the old
folders. Savestate bytes and core-option keys (`parallel-n64-*`) are unchanged;
texture packs still use `system/parallel-n64/hires/`.

If you build from an existing checkout, run `make clean` once after updating:
the removed renderers' headers are still listed in old dependency files.

## Transfer Pak

To play with a Game Boy cartridge in player 1's Transfer Pak, load both files
as the "Cartridge and Game Boy Cartridge (Transfer Pak)" subsystem (RetroArch:
Load Core, then the subsystem's entry in the main menu; or
`--subsystem n64_cart_gb <n64 rom> <gb rom>`). Plain, MBC1, MBC2,
MBC3, MBC5, HuC1 and HuC3 cartridges work, MBC3's with their clock; HuC3's
clock, infrared ports and the camera do not. The Game Boy save is its own
`.srm` file, named after the Game Boy ROM; another emulator's save works if it
is copied there, with the clock if that emulator appends it.

## Runtime Inputs

ROMs, texture packs, savestates, binaries, and generated evidence are not
tracked. Scenario runners accept repository-relative inputs and existing
environment overrides; the primary pack override is
`PARALLEL_RDP_HIRES_CACHE_PATH`. Without that override, packs load from
`<system>/parallel-n64/hires/<ident>.phrb` and/or matching `<ident>/`
directories, case-insensitively; without one, from
`<ident>_HIRESTEXTURES.hts` below `hires/` or in `<system>/Mupen64plus/cache/`. The ident is the header Name through its first
NUL, with trailing spaces trimmed and `:` and `/` replaced by `-`. CPSJ/CP2J
and names unusable as filenames use the four-character game code instead.
Packages load in name order, files before directories; later packages win.
Notifications name a pack that is there but not usable (wrong name, wrong game,
not converted) and warn about mostly hidden packages; no pack at all is only
logged.
See [pack setup](assets/TEXTURE_PACKS.md#format-contract).
Do not add machine names or personal
checkout roots as product defaults.

RetroArch is discovered on `PATH` unless explicitly selected. Deterministic
scenarios require `RETROARCH_BASE_CONFIG`; they do not use a personal desktop
configuration. See the [regression runner](tools/regression/README.md#usage).

Pack source and conversion provenance lives in
[Texture Pack Tracking](assets/TEXTURE_PACKS.md). Generated output belongs under
`artifacts/`.

## Repository Map

- [ParaLLEl video implementation](mupen64plus-video-paraLLEl/)
- [Libretro integration](libretro/libretro.c)
- [Renderer behavior tests](tests/emulator_behavior/)
- [Regression scenario runner](tools/regression/)
- [Conformance test ROMs](tools/conformance/)
- [RetroArch adapters](tools/adapters/)
- [Architecture decisions](docs/adr/README.md)
- [Technical issues](docs/ISSUE_LOG.md)

The [documentation index](docs/README.md) is the shortest route to deeper
material. Agent-specific commands and invariants are in [AGENTS.md](AGENTS.md).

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

## License

Downloaded ParaLLEish cores are under **GPLv3**. The Mupen64Plus sources they
contain are GPLv2 or any later version ([LICENSE](LICENSE));
[LICENSES.md](LICENSES.md) gives the reason and lists every component.

The hi-res renderer (paraLLEl-RDP and our replacement additions) and the pack
converter, including the PHRB format, are **MIT** and can be used separately
from the GPL core. Third-party dependencies retain their own licenses. See
[LICENSES.md](LICENSES.md), the [MIT file inventory](docs/MIT_COMPONENTS.md),
and the [converter license and file list](tools/README.md#license).
