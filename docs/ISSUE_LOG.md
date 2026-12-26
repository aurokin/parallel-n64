# Technical Issues

This register holds technical details owned by `parallel-n64`.
Scheduling, priority, fleet rollout, eval operation, and gameplay research are
tracked by their owning systems.

Open entries come first. Resolved entries stay because they record root causes
that ADRs and tool documentation link to; they are not work to do.

## Open

| Issue | Status |
|-------|--------|
| [Public conformance ROMs expose CPU, boot and RSP failures](#public-conformance-roms-expose-cpu-boot-and-rsp-failures) | Open, December 24, 2026; caches, full-speed cartridge writes and user mode are what is left on the CPU side. |
| [Gauntlet Legends RSP special case never applies](#gauntlet-legends-rsp-special-case-never-applies) | Open, November 20, 2026; needs an emulator check. |
| [IL-3: Load-settle input pathology](#il-3-load-settle-input-pathology) | Unconfirmed historical report; needs a minimal reproduction before fix work. |
| [Hi-res pack selection identity and silent layering](#hi-res-pack-selection-identity-and-silent-layering) | Phase 1 implemented October 30, 2026; offline checks only. |
| [Hi-res replacement admission budget](#hi-res-replacement-admission-budget) | Bounded residency implemented October 30, 2026; runtime pressure unqualified. |
| [Prologue shadow and Bowser sprite observations](#prologue-shadow-and-bowser-sprite-observations) | Bounded current replay reviewed October 11, 2026; historical cause unresolved. |
| [Jabo MD5 keys await runtime qualification](#jabo-md5-keys-await-runtime-qualification) | Implemented in source October 19, 2026; first runtime check October 20, 2026 (SM64 only). |
| [Save-slot lands in the wrong slot](#save-slot-lands-in-the-wrong-slot) | Mitigated in the interactive adapter October 19, 2026; display-free contract only. The root cause in the frontend is not confirmed. |
| [Android hi-res summaries go to the Granite logger](#android-hi-res-summaries-go-to-the-granite-logger) | Open, October 29, 2026. |
| [Super Mario 64 attract frame 3 looks native with hi-res on (Android)](#super-mario-64-attract-frame-3-looks-native-with-hi-res-on-android) | Open, October 29, 2026; cause unknown. |
| [Android startup timeout with a lost log](#android-startup-timeout-with-a-lost-log) | Open, October 29, 2026; cause unknown, not reproduced. |
| [Apple arm64 CXD4 shuffles are unqualified](#apple-arm64-cxd4-shuffles-are-unqualified) | Open, October 30, 2026; untested, not a known defect. |
| [Machine-time switches freeze or blank some titles](#machine-time-switches-freeze-or-blank-some-titles) | Open, December 16, 2026; switches off by default, no failure with nothing set. |
| [8x upscaling exceeds a 128 MiB maxStorageBufferRange](#8x-upscaling-exceeds-a-128-mib-maxstoragebufferrange) | Known limitation, December 17, 2026; up to 4x fits every device; 8x not run on such a device. |
| [RSP corners without a console reference](#rsp-corners-without-a-console-reference) | Open, December 16, 2026; both RSPs follow one rule in both run modes, not yet checked on a console. |
| [LOD_FRACTION in 1-cycle mode without a console reference](#lod_fraction-in-1-cycle-mode-without-a-console-reference) | Open, December 25, 2026; computed as in 2-cycle mode, not checked on a console. |
| [San Francisco Rush (Europe) crashes when two players press Start together](#san-francisco-rush-europe-crashes-when-two-players-press-start-together) | Open, December 25, 2026; probably the game's own bug, not checked on a console. |
| [Tom and Jerry can freeze in a fight](#tom-and-jerry-can-freeze-in-a-fight) | Worked around at full speed, December 26, 2026; the game's own faults, not checked on a console. |
| [Ms. Pac-Man freezes in the credits](#ms-pac-man-freezes-in-the-credits) | Worked around at full speed, December 25, 2026; the game's own fault, not checked on a console. |
| [A game closed in its first seconds compiles its shaders again](#a-game-closed-in-its-first-seconds-compiles-its-shaders-again) | Open, December 25, 2026; costs time at the next start only. |

### Public conformance ROMs expose CPU, boot and RSP failures

Status: open, December 24, 2026.

The pinned public ROMs run in the pure interpreter, the cached interpreter and
the block JIT, at full speed and at N64 speed. The engines agree on every ROM
and on every n64-systemtest row. Every Dillon ROM passes, and so does
every Thar0 table of console results. What still fails:

- 16 krom ROMs draw one FAIL cell, the Status row. Their references were taken
  with an EverDrive64, which starts programs with Status `0x241000E0`; a
  console boots with `0x34000000` (n64-systemtest
  `src/tests/startup/mod.rs`), as this core does. The manifest names the cell,
  so another failing cell fails the run.
- Three krom RDP ROMs, through their references: two pictures are older than their
  ROM, and one ROM draws with random noise. With the 16 above these are the 19
  ROMs that no change here can turn green; the manifest gives each its reason.
- Four krom RDP ROMs with YUV textures drawn at twice their size: ragged edges
  here, clean ones in the picture. A software reference renderer agrees with this
  core. Left until a console shows which is right; no recorded scene uses YUV.
- Six krom RSP ROMs with reserved vector opcodes. All but VNULL read their
  registers before the loads just in front have arrived. Left as they are: no game
  is known to use these opcodes, and both RSPs would have to model the delay.
- `krom_text.LL_LLD_SC_SCD`: the picture shows LLAddr as `FFFFFFFF` before the
  first LL, this core starts it at 0. Which one a console shows is not recorded.
- n64-systemtest: 62 of 4637 at full speed and 61 at N64 speed, run without
  a frontend. By cause:
  - 46: the instruction and data caches are not modelled (CACHE operations,
    TagLo, stale lines). Left: a model would cost time in every access, and no
    game is known to need it.
  - 1, at full speed only: the RSP runs each task to its end before the CPU
    continues.
  - 9: reverse-endian user mode, and the privilege checks of user and
    supervisor mode. Left: no known game leaves kernel mode.
  - 1: code cannot run from an address that needs a 64-bit PC.
  - 1: a CPU store past the end of SP memory.
  - 4 RDP status rows need the RDP, which a run without a frontend has not.

The expectation files under `tools/conformance/expectations` list the failing
rows for each condition.

### Gauntlet Legends RSP special case never applies

Status: open, November 20, 2026; needs an emulator check.

With `parallel-n64-rspplugin` at `auto`,
`core_settings_autoselect_rsp_plugin()` in `libretro/libretro.c` picks CXD4
for `GAUNTLET LEGENDS`, then overrides that whenever `vulkan_inited` is set.
It runs only from `emu_step_initialize()`, after `retro_load_game()` has set
`vulkan_inited`, so the override always wins. Gauntlet Legends runs on the
same RSP as every other game: paraLLEl-RSP in a build that contains it (the
default on x86-64 Linux, and the release scripts), CXD4 otherwise. The case may have hidden a
paraLLEl-RSP problem with this game. A boot check exists: in the November 22
tier-1 boot sweep, Gauntlet Legends (USA) and (Japan) on paraLLEl-RSP passed
4,800 frames of the sweep's power-on input pattern, without and with a
Controller Pak, with all eight captures byte-identical to CXD4's. Gameplay
beyond that was not checked; do so before the case is removed or made
effective. The CXD4 module also carries a
name list, Gauntlet Legends included, that sets `CFG_HLE_GFX = 0`
(`mupen64plus-rsp-cxd4/module.c` `update_conf`). That function zeroes the
configuration first, so the list sets a value that is already 0 for every
game.

### IL-3: Load-settle input pathology

Status: unconfirmed historical report; needs a minimal reproduction before fix work.

Input injected during the three-frame settle after a state load has shown
suspect behavior. The fault boundary may be core state restoration, frontend
task completion, or adapter sequencing. Do not change renderer/core behavior
until a minimal fixture identifies the layer. The completed load barrier and
bounded control checks do not reproduce this report or establish that it is
fixed. Do not treat it as a prerequisite for ordinary emulator development;
retain it as a reproduction lead if post-load input fails again.

Acceptance:

- a deterministic minimal reproduction;
- classification to core, RetroArch, or adapter;
- a focused regression test in the owning layer.

### Hi-res pack selection identity and silent layering

Status: Phase 1 implemented October 30, 2026; offline checks only.

[ADR-0024](adr/0024-pack-selection-identity.md) fixes header-name punctuation,
first-NUL handling, ASCII case matching and the CP2J/CPSJ shared-name collision.
Unusable Names fall back to the game code. Punctuation near misses are reported,
never loaded; patched `FZEROX` is not aliased to retail. Selection and directory
reads run only with hi-res enabled, and the explicit harness cache-path override
still bypasses discovery. Package ordering and later-wins lookup are unchanged.

The existing memory notification path now reports pack count, ident and textures
with its budget suffix, plus prioritized missing-pack explanations and one
mostly-hidden warning per content load. Per-package unique-key and hidden-key
counts keep Rice and Jabo separate. These diagnostics do not compare cross-lane
Rice-first/Jabo-second competition.

The shared JSON ident fixture, pure listing tests and synthetic PHRB overlap
tests cover Phase 1 offline. Converter installation checks are Phase 2; no
converter or format change is included. Corpus proof, live notifications and
feature-off capture goldens remain unverified in this task (no emulator launch).

### Hi-res replacement admission budget

Status: bounded residency implemented October 30, 2026; runtime pressure unqualified.

[ADR-0023](adr/0023-hires-residency-budget-and-descriptor-retirement.md) replaces
admission-only accounting with LRU eviction after eight unused frames. Binding
and draw-state touches, a drained frame boundary, the frame-context limit, and
clearing evicted tile bindings protect descriptor reuse. Admission preflights
multiple victims and checks computed mip bytes before decode; failed loads
release their reservation and oversized device dimensions fail before allocation.
The dead provider budget setter is removed. Auto defaults, one memory option,
environment precedence, once-per-content notifications and residency telemetry
make fallback visible. Pool capacity and the variable sampled-image descriptor
layout now fit the device limit rather than accepting 4,096-capable devices and
then declaring or allocating more descriptors than they support.

`emu.unit.hires_residency` covers the N64-14 multi-eviction acceptance and stale
accounting after release, recent-use protection, unchanged state on refusal,
deterministic LRU/free-slot order, capacity clamps, budget-before-decode,
failed-upload rollback and the auto-budget table. The provider and regression
runner contracts cover pack rejection status, pinned synchronous 8 GiB runs,
notification suppression and telemetry gates. These are offline checks; they
do not qualify GPU pressure rendering. The bound is computed resident bytes,
not a physical VRAM ceiling: staging and deferred driver allocations can outlive
an eviction. Long-session memory/teardown checks, wrong-texture inspection,
validation-layer checks, RDRAM/capture parity and throughput remain pending.
Zero environment budget is unlimited for tooling; auto is now the user default.

An October 11 isolated 4x title probe with a 4 MiB admission limit completed
load, step, capture and shutdown with coherent mixed native/replacement output.
Its strict hi-res fixture rejected the missing compatible draw hits; it is a
fallback observation, not a passing replacement qualification or a measured
physical-memory bound. Broader pressure behavior remains unverified.

### Prologue shadow and Bowser sprite observations

Status: bounded current replay reviewed October 11, 2026; historical cause unresolved.

Existing Paper Mario evidence contains a rectangular dark floor region during
Peach/Bowser's castle confrontation, coarse native-looking jaw/chest regions in
an otherwise replaced Bowser closeup, and a later Star Rod frame with separated
torso/leg regions. These are distinct phase-specific observations, not one
established renderer mechanism. The ordinary eval ends at intro-battle start;
third-turn Star Rod use is later. The intro-attract closeup is another scene.

The published confrontation has a strong approximate match to historical
human-controlled emulator footage, whose effective configuration is incomplete.
It is not hardware ground truth or a controlled current-core comparison.
Retained October Linux pre-Peach and confrontation states, original actions,
configs and captures supply nearer replay candidates; current compatibility
has not been tested. Older first-menu states need separate loading/actionability
qualification before a transformation continuation.

A terminal capture's frontend-frame tag agrees with G4 RAM while the image
still depicts the preceding dialogue. Capture freshness and transition
presentation must be established separately before assigning a renderer fault.
A stale reused-slot index entry was also found; immutable copied state bytes
and their corroborated phase evidence take precedence over that slot receipt.

The older balloon-star stale TEXEL1 binding fix (`b3d9be57`) is in current source.
Prior black-hole and tint-loss accusations were overturned by authored content
and unmatched effect phases; they do not close these new observations. Several
historical Bowser filenames identify other scenes, so labels alone are unsafe.

The subsequent serial 4x Linux canary loads the castle dialogue, intro-attract
closeup and old first battle command menu. A literal archived continuation
reaches third-turn Star Rod use and the historical laugh caption with connected
Bowser parts. Matched dense native/replacement phases show cast rays, flare
rings, cyclic colors, expanding glow and dialogue fades in both conditions;
no replacement-only segmentation or opaque chest patch is reproduced there.
A new cold process reloads those starts and the protected pre-cast checkpoint,
then reaches the effect and recovery without a new playthrough.

The earlier arrival route also completes with matching native/replacement input
steps and final GameStatus bytes. Reviewed smash, arrival, dialogue and walking
phases show connected Bowser parts and actor-associated shadows in both; no
isolated floor slab is reproduced in those samples. These negative
observations are limited to the recorded core/pack/RADV/4x/trilinear condition;
the old Mac core/pack and exact website extraction phase are not reconstructed.
No specific historical renderer cause or prologue GPU fix is established.
Follow ADR-0004/0005; do not match GlideN64 geometry or add scene-specific policy.

The subsequent cold replay reproduced the separate Peach hair transition and
traced its cause to the CI4 palette-bank substitution below. The replacement
pack itself contains flat yellow hair; a color difference alone did not prove
this fault. Actual draw roles and binding provenance supply the diagnosis.

### Jabo MD5 keys await runtime qualification

Status: implemented in source October 19, 2026; first runtime check October
20, 2026 (SM64 only).

The Jabo key (see [Jabo packs](../assets/TEXTURE_PACKS.md#jabo-packs)) was
derived offline from ROM data against real SM64, OoT, MK64 and GoldenEye
pack names. `emu.unit.hires_jabo_key` checks the runtime decoder against that
reference for every format on strided views and against one real SM64 name.
Six packs (SM64 Reloaded 2.6.0 Jabo HD, KMan's OoT Hi-Rez, Kerber2k's MK64
1.2, the AeroGauge DDS pack, a DKR pack and Road Rash 64 Remastered with
JPEGs) convert, inspect as version 8 and decode identically through the C++
provider.

A wrong key is a silent miss. Unverified cases:

- LoadTile strided sub-rectangles, views where the mask differs from the
  tile size, 4-bit transport loads, split RGBA32 loads and LoadBlock views;
- CI4 with a nonzero palette bank, CI with an IA16 TLUT, and the TMEM palette
  mirror's byte order, which was read from the load path rather than observed;
- views whose Rice texture CRC is zero (rows under four bytes), which the
  compat lane skips before the Jabo key is tried.

Jabo keys are computed only by the draw-time compat lane, so a compat CRC
override that disables that lane disables Jabo lookups too. Runtime
qualification should compare SM64 Reloaded's Jabo and GLideN64 releases in
the same scenes, then OoT Kokiri, the MK64 attract demo and player select
(strided), a GoldenEye pack and the AeroGauge DDS pack, serially at 4x.

October 20 runtime check (4x, core built from `e1ff0720`): SM64
Reloaded's Jabo release (2,514 records) on the two SM64 power-on scenarios and
seven `lab-depth-sm64` segments (castle grounds through Bob-omb Battlefield)
served Jabo hits in all nine with zero Jabo misses: 175,406 draw hits in the
90 s attract scenario, against 171,066 for the same pack's GLideN64 `.hts`
release in the pack sweep. MD5s were computed 16–218 times per scenario; the
memo served the rest. Every end state matched its feature-off golden. The
runner's `hires.served` gate counted only Rice hits and failed these sessions;
it now adds the Jabo summary's hits. OoT, MK64, GoldenEye and AeroGauge Jabo
packs remain unchecked at runtime.

### Save-slot lands in the wrong slot

Status: mitigated in the interactive adapter October 19, 2026; display-free
contract only. The root cause in the frontend is not confirmed.

`save-slot` moves RetroArch's slot cursor with silent `STATE_SLOT_PLUS`/`MINUS`
keybind events and tracks the slot locally. During the October 19 on-mode
golden run, one save landed a slot short ("Save landed in an unexpected slot"),
so one slot command never took effect. The adapter verified the slot only after
saving, by which point the misdirected save had overwritten another
checkpoint. Before each save, it now copies the state files for the slots a lost
command could leave the cursor on. If the log names another slot, the adapter
restores that slot's previous file, or removes it if it did not exist, and
records the slot actually reached. It then retries with wider command spacing,
up to three attempts. A save that lands outside the backed-up range still
fails without retrying. An explicit save-to-slot frontend command would remove
the race and is not implemented.

`emu.support.interactive_lifecycle_contract` drops one slot command in a fake
frontend and checks that the overwritten slot is restored and the retry lands
in the requested slot. The previous adapter failed it.

### Android hi-res summaries go to the Granite logger

Status: open, October 29, 2026.

On Android, `util/logging.hpp` sends the renderer's `LOGI`/`LOGW`/`LOGE` to
`__android_log_print` with the tag `Granite`. The optional `HAVE_LIBRETRO` path,
which would use the libretro log callback, is not enabled by the build. The
`Hi-res keying summary` lines therefore never reach RetroArch's log.

In an October 29 Android run at 4x with hi-res on and a Super Mario 64 PHRB
package, RetroArch's log showed the package loaded and the hi-res path enabled,
but had no summary lines. The logcat captures kept from that run did not show
them either; why is not established. As a result, replacement use on Android
cannot be confirmed from logs, and on-mode checks there had to rely on visual
review.

### Super Mario 64 attract frame 3 looks native with hi-res on (Android)

Status: open, October 29, 2026; cause unknown.

On Android arm64 at 4x with hi-res on and the uncompressed Super Mario 64 PHRB
package (core `89b1936e`), five checkpoints after state loads were compared
with a hi-res-off control: courtyard frames 150, 220 and 343, and attract frames
3 and 60. Full guest state matched at all five. Replacement art (Mario portrait,
camera HUD, camera lens) was visible in four frames. Attract frame 3 looked
native across the whole frame.

It is not known whether this is a fallback, replacements not yet resident three
frames after the load, or a frame with no replaced textures. Logs could not
answer it (see the Granite logger entry). The same checkpoint was not compared
on Linux.

### Android startup timeout with a lost log

Status: open, October 29, 2026; cause unknown, not reproduced.

The first 4x launch of the `89b1936e` arm64 build in an October 29 Android test
(hi-res off, dynamic recompiler, CXD4, synchronous paraLLEl-RDP, Vulkan, null
audio) did not reach PLAYING within the test harness's 25-second deadline. The
activity started and the app's processes were present at every sample, but
eleven status queries over RetroArch's network command interface returned empty
replies.

The frontend log was not kept. The external test harness's timeout handler
raised its own error before copying it; that defect is in the harness, not in
this repository. No logcat, tombstone or native stack was retained. Later
controlled launches on the same device started normally. If a startup stall
recurs, keep the frontend log and logcat before diagnosing.

### Apple arm64 CXD4 shuffles are unqualified

Status: open, October 30, 2026; untested, not a known defect.

`mupen64plus-rsp-cxd4/su.c` picks its vector shuffle code with
`__ARM_NEON__`, which Apple's clang defines but the Android NDK and Linux
AArch64 compilers do not (they define `__ARM_NEON`). Android and Linux arm64
builds therefore run the SSE2 shuffles through sse2neon, which is the path the
October 28 tablet measurements covered (byte-identical, faster). iOS and macOS
arm64 builds run the hand-written NEON shuffles instead. A source trace finds
them equivalent, but they have never run on AArch64.

Accepting both spellings in `su.c`, as `rsp.c` already does, would move the
measured Android path onto the unmeasured one, so it was not merged. Qualify
one path on Apple hardware, then make both platforms use it.

### Machine-time switches freeze or blank some titles

Status: open, December 16, 2026; switches off by default, no failure with
nothing set.

The machine-time landing adds device time and RSP timing as development
switches ([ADR-0026](adr/0026-device-time-from-hardware-state.md)). Each
title below passes with nothing set and fails with the switch named (4,800
frames; Cruis'n Exotica and Indiana Jones on both RSP implementations, Tetris
64 on paraLLEl-RSP):

| Title | Switch | Result |
|-------|--------|--------|
| Cruis'n Exotica | `PARALLEL_N64_RSP_TIMESLICE=1` without `pi` | Freezes (advances, then static). `pi` fixes it. |
| Cruis'n Exotica | `PARALLEL_N64_DEVICE_TIME=vi` | Froze. The field is 3.4 to 3.8% shorter in Count. Passes with RDP time as well, so `vi` now brings `pi` and `dp` (December 23). |
| Indiana Jones and the Infernal Machine | `PARALLEL_N64_DEVICE_TIME=vi` | Blank screen. The field is 32% shorter in Count. Passes with the RSP time slice on as well (`vi` with `PARALLEL_N64_RSP_TIMESLICE=1`, `pi,vi`, `all`), which `vi` now brings; see below. |
| Tetris 64 (Japan) | `PARALLEL_N64_DEVICE_TIME=si` | Freezes. Passes with `pi,dp,si` since the PIF parses a joybus frame at the write (December 23); see below. |

`pi` itself fails no title tested but costs about 1.4 to 1.6 times the
default frame time on average, and up to about 1.7 times in the heaviest
scene measured (geometric mean over four titles, with the stall charge
table; the measurement of 2026-12-17 read 1.42 times on average and 1.65
times in Conker's Bad Fur Day, and the ratio moves from one run to the next;
1.745 times before the table, in the landing's frame-time gate of 2026-12-15
on a different test machine of the same hardware class), almost all of it
host overhead of the RSP time slice and stall timing it switches on. The
ADR's "Known issues at landing" section has the detail.

The **Game Speed** core option (`parallel-n64-accurate-timing`; "Full speed"
is the default, "N64 speed" takes effect at the next content load) turns on
the `pi`, `si`, `dp` and `vi` members, so it carries that cost (about 1.4 to 1.6 times the
frame time on average and up to about 1.7 times, on the host class above; the
option's info text says "about twice the CPU work", after a later measurement in
ADR-0026, and what is not timed yet) and none of the failures in the table, all of which need
another switch or one member without the others.

Indiana Jones under `vi` (December 16, CXD4, recompiler, one 4,800-frame run
per setting): blank with `vi` alone, a pass with `vi` and the RSP time slice,
with `pi,vi` and with `all`. Lengthening the legacy VI period to 1,650, 1,850
or 2,050 Count per line without the slice stays blank (the title's table
entry, 2,200, passes). So the failure follows the RSP's synchronous task
path, not the field length alone; the likeliest cause is the yield quantum of
a task run inside the CPU's status write, which the slice does not use. Not
yet repeated on paraLLEl-RSP.

Tetris 64 freezes with `si` alone, and passes with PI and RDP time beside it. At its
first EEPROM access the game waits for the serial interface on the queue that also
receives "graphics task done", and takes whichever message comes first for the
EEPROM's. The EEPROM's reply has to win. On December 23 it won by 50 to 81
microseconds. With the whole option on (December 25) the game still runs when every
SI read takes 2.0 ms longer, and freezes at 2.4 ms (900 fields without input,
measured without a renderer).

SI time leaves out the EEPROM's busy time: a console's chip works for up to
about 6 ms after a block is written and reports itself busy meanwhile, and here
it is ready at once. Games poll that status, so it should lengthen saving only.

With `pi,dp,vi,si` all 31 titles of the RDP-time survey pass, 3,000 fields each
(December 23). Against the same run without `si`, 21 keep their update rate
within 1%, and GoldenEye, Mario Kart 64 and Indiana Jones move by 1%. The slower
ones are Wipeout 64 (0.98), Banjo-Tooie (0.95), Super Mario 64 (0.94), Space
Invaders (0.93) and Perfect Dark (0.92). Shadows of the Empire (1.06) and Triple
Play 2000 (1.12) probably reach other scenes, as they do after other small
changes. The option includes `si` since December 25: a console capture of Body Harvest
showed that the CPU cost model is far too slow without it (ADR-0026).

A savestate records whether it was made with the option (`PRAT`, written
only with the option on, so other states are unchanged). Loading it under
the other setting keeps the running setting and logs one warning line naming
both; a state made with the option is refused by a core with it off while an
RSP time slice is due, and the warning says so. The player sees the same on
screen in plain words, with the advice to use an in-game save. Keep the option
as it was when the state was made.

Jet Force Gemini shows why (December 22): states made at "Full speed" and
loaded at "N64 speed" end on the game's own "SP CRASHED" screen after about
170 to 200 frames, on both RSPs, while the same 17,484-frame session played
from power-on at "N64 speed" runs clean. At power-on the game's RSP boot
code tests registers that the cartridge boot program leaves behind and
patches its own entry word with the result (`0x08000440` passed,
`0x08000443` failed, at `0x8009F250`; US version). The word reads "passed"
with the time slice and stall timing on, and "failed" at "Full speed", with
CXD4, and with the slice alone. One tested register has the range of the
wait loop's counter after a 1 MiB load at cartridge-bus speed (inferred from
the code; the register was not read). A console marked "failed" loses the
SP interrupt of a graphics task that is resumed after a yield. At "Full
speed" no task yields, so the mark stays without effect there; both sessions
play to their end. In-game saves are not affected. Passing the check at
"Full speed" would need the boot load on bus time with stall timing, which
moves the power-on timeline of every game with that boot program.

### RSP corners without a console reference

Status: open, December 16, 2026; both RSPs follow one rule in both run modes,
not yet checked on a console.

CXD4 and paraLLEl-RSP used to change some instruction and DMA results with
the run mode: task mode (the default) and the RSP time slice
(`PARALLEL_N64_RSP_TIMESLICE`). Both now give one result in both modes. For
the corners below no console result is known; the rule is the ares rule, or
the behaviour both RSPs already shared under the slice. Each is marked "not
hardware-verified" where it is implemented, and
`tests/emulator_behavior/emu_unit_rsp_run_mode_semantics_test.cpp` holds the
expected values. A console ROM that runs the same programs settles them.

| Corner | Rule now | Before |
|--------|----------|--------|
| RSP-started SP DMA at or past 8 MiB | Reads give zero, writes are dropped | paraLLEl-RSP in task mode wrapped into low RDRAM |
| VMACU with a positive high slice and mid `0x7fff` | `0xffff` (ares; n64-systemtest checks the neighbouring high `0x7fff`, mid `0x8003` on a console) | CXD4 returned `0x7fff` in both modes |
| VMADL and VMADN with mid at exactly `0x7fff` or `0x8000` and the high slice not its sign extension | `0xffff` above, `0` below (ares) | CXD4 in task mode returned the low slice |
| Branch in a delay slot | Two-PC model (ares): each branch links and counts from its own address; the first target runs as the second branch's slot | CXD4 in task mode counted from the first target; paraLLEl-RSP in task mode dropped a conditional branch after an unconditional one |

One run-mode difference remains on purpose, because task mode needs it
to schedule a whole task inside one CPU write: a task gives the host thread
back on SP_STATUS polls, semaphore spins, polls of a frozen RDP and SET_INTR
in task mode, and at the end of its budget under the slice. The task's results
do not change; when the CPU next sees them does.

A frozen RDP is the same in both modes since 0.5.0: the RSP runs,
a DPC_END write moves only the registers, and the write that ends the freeze
has the commands read (`rdp_core.c`). Before, task mode did not start a
graphics task at all while the RDP was frozen, except Perfect Dark's, and read
a list that was written during a freeze at once.

A task that loops without reading SP_STATUS or the semaphore used to keep
task mode, and the frontend with it, for ever. Perfect Dark (Japan) and a
debug build of the USA release reach that state. Such a task now gets 32
fields' worth of RSP instructions in one go and then one field's worth per
field, without an interrupt, until it ends or the CPU sets HALT
(`RSP_TASK_OVERRUN` in `rsp_core.h`). No task that ends comes near the limit.

### LOD_FRACTION in 1-cycle mode without a console reference

Status: open, December 25, 2026; computed as in 2-cycle mode, not checked on a
console.

A 1-cycle draw whose combiner reads LOD_FRACTION with texture LOD off used to
get 0. It gets the fraction 2-cycle mode computes now, which is `0xff` for a
texture rectangle.

- For it: 44 of krom's RDP ROMs (`Cycle1TextureRectangle…`,
  `Cycle1TextureTriangle…`) multiply the texture's alpha by the fraction, and
  their public reference pictures show the texture. All 44 match in every pixel.
  The software reference (Angrylion) gives the same fraction.
- Not known: whether a console made those pictures.
- No document gives the value, and no console test measures it. The Programming
  Manual lists LOD_FRACTION as a combiner input without an exception for 1-cycle
  mode (12.6 Color Combiner) and does not name the cycle type among the things
  the fraction depends on (13.7 Tile Selection, which describes it only with
  texture LOD on). That it is computed the same way is inferred from this. n64brew
  (Reality Display Processor/Commands, Set Combine Mode) speaks against it: it
  calls LOD_FRACTION "not valid" in 1-cycle mode, itself marked TOVERIFY.
- Accu64's LOD fraction rows (2627, 2629) passed on a console, but all of them
  draw in 2-cycle mode. Which pixels' coordinates 1-cycle mode takes the steps
  from is not covered either.

A console that runs one of the 44 ROMs from the commit in the manifest settles
it: the texture shows, or the screen stays empty. If it stays empty, the
condition in `combiner_uses_lod_frac()` (`rdp_renderer.cpp`) goes back.

### San Francisco Rush (Europe) crashes when two players press Start together

Status: open, December 25, 2026; probably the game's own bug, not checked on a
console.

On the screen for choosing players, the game draws no new picture once both
players press Start in the same field. With the two presses 10 or 20 fields
apart it goes on.

The game's thread reads the pointer to the second player's data while it is
still zero (the load at `800ae5e0`, address 1), and dies of the TLB miss. This
is the same in the pure interpreter, the cached interpreter and the block JIT,
at full speed and at N64 speed, with and without a Memory Pak. The USA release goes
on when both press Start in the same field there. It is probably the European
release's own bug. It was not checked on a console, and nothing is changed for it.

### Tom and Jerry can freeze in a fight

Status: worked around at full speed, December 26, 2026; the game's own faults, not checked on a
console. N64 speed is unchanged and can still meet them; no run there did.

In Tom and Jerry in Fists of Furry (USA and Europe) the picture can stand still for good
when the game is paused in a fight. The pieces of broken objects come from a pool of 50
slots. If it is full in a pause, the game refuses to take a slot back and tries again for
ever. At full speed 19 of 120 runs of two minutes with random presses froze (USA; Europe 18
of 110), at N64 speed none of 120 (Europe 0 of 40).

With full slots a second freeze is possible: a thrown object breaks into pieces, and one of
them gets the slot of the object while the game still works on it. The game then reads the
model of a flat piece, which has none (0x800055b8).

At full speed the core changes thirteen words of the game's code, so that a new piece takes
the place of an old one and never that of the object in work (`main/title_code.c`). Both
freezes are gone in the tests. ADR-0026's amendment "Tom and Jerry keeps the object it works
on" has the addresses and the counts.

A third freeze, near 0x8003d7ac, has nothing to do with the slots: a countered attack can put
character 0 at a frame that has no pose, and the sparkles of a held button read it.
Three more words leave the sparkles out then (amendment "Tom and Jerry: no sparkle without a
pose").

### Ms. Pac-Man freezes in the credits

Status: worked around at full speed, December 25, 2026; the game's own fault, not checked on
a console.

The credits of Ms. Pac-Man Maze Madness (USA) have a boat ride that can be played. At full
speed the picture stood still for good 4 to 17 seconds into it, in 24 of 24 rides, in 0.3.0
too. At N64 speed none of 64 rides froze, but one other run did, and nothing is changed
there. We saw no freeze outside the ride.

The ride creates trail objects per picture and removes them by time, so sixty pictures a
second make twice as many as thirty. Then the 180 records for drawing (0x8010ada0) or the
1,024 vertices of a picture run out, and the game goes on with a pointer that is not one
(0x800830c8, 0x8003588c). At full speed the core changes six words of the game's code
(`main/title_code.c`): half as many new objects a picture, and an index that cannot leave the
vertices. None of 64 rides froze with them. ADR-0026's amendment "Ms. Pac-Man's credits
no longer run out of room" has the rest.

### A game closed in its first seconds compiles its shaders again

At its start the renderer compiles shaders in the background, for the first seconds of
play. Since b35cd3619 closing a game no longer waits for those still queued; before, the
frontend could stand still while it closed. A session that ends before the work is done
leaves the rest of it to the next start.

Counted on an Intel GPU with Mesa, ten games in default play at 1x, 1,200 fields each run
as fast as they go (12 to 34 seconds). Each run followed one of 16 fields with the same,
at first empty, cache. All threads together took 46% more instructions than version 0.3.0,
all of it in the first 300 to 450 fields; after that the difference was 1 to 2%. Version
0.3.0 finished the work when the 16 fields were over, so its long run found a full cache.
The 46% is therefore the cost of a start right after so short a session, not of every
start. In Super Mario 64 at 1x, the one game tried, a build with this change and 0.3.0 did
the same work from an empty cache, and also from the one a session of 1,200 fields left:
after that long both had kept their shaders.

The emulation thread took 1.05% more in that count, from all changes since 0.3.0; no part
of it was traced to this one. Not measured: how many seconds such a start loses, and
whether a session closed too early keeps the shaders it had finished.

Open: does it keep them, and can the rest be compiled at the next start without a cost to the
player? This belongs with the pause of 1 to 2 seconds at the very first start.

## Resolved

### Perfect Dark's opening flight looked too fast at N64 speed

Status: resolved, December 25, 2026; the comparison used other settings than the console.

The flight over the city that opens the game draws 384 pictures in 33 seconds in a 60 Hz
capture of a console. The run beside it drew 491, with the first USA version and the
game's default options. The capture was made with the widescreen option on, as its page
says, and in all likelihood with the high-resolution one: the console's menus take 2
fields a picture until a save is chosen and 3 after that, which they take here only in
high resolution.

With both options on, Rev 1 draws 363 pictures at N64 speed and 455 with the flat CPU
charge. The two options come from the save, so a run from power-on without input never
has them. A comparison with a capture has to use the settings of the capture.

### Jangou Simulation Mahjong Dou 64 stopped without a Controller Pak

Status: resolved at full speed, December 25, 2026. No console run.

Jangou Simulation Mahjong Dou 64 (Japan) went black 24 fields after "keep the
name" was chosen, if no Controller Pak was plugged in and the title's demo match
had not played since power-on. It happened in every run at full speed and in none
at N64 speed.

Two of the game's threads race. The end of a picture lets the game thread go on;
at each retrace the drawing thread starts a picture if none is pending. After the
name question the game thread switches drawing off (0x8002e6a4 = -1), loads,
switches it on (2) and waits (0x8000c3d8). Only after that wait does it set the
parents of objects 13 to 19 (0x8000ba7c). With drawing that took no time no
picture was pending, so none could end: at the next retrace the drawing thread
read through a null parent (0x80023498, address 0x48). The demo match sets these
parents and leaves them.

Drawing now takes its time for this title at full speed too, so a picture is
still in the queue and its end lets the game thread go first. The game then draws
12 pictures a second in its menu, as at N64 speed, instead of 60. A press of 4
fields can be lost there at either speed. ADR-0026's
amendment of December 25 has the rule for that and the measurements.

### Single labels stayed native with a pack that replaces them

Status: resolved 2026-12-23.

Castlevania: Legacy of Darkness kept its own STATUS, GOLD and health bar frame.
STATUS and the frame have rows that do not fill their 8-byte texture memory
lines; the check for views larger than their key counted the unused bytes and
dropped a correct match. GOLD is loaded while its tile points inside another
load, and the tile's new address was only looked for if it had one before.
Both can hide replacements in any game that loads textures as blocks.

### Three packs missed most of their 4-bit textures

Razius's Star Fox 64 pack, vanit's English Sin and Punishment and gitech's
Castlevania: Legacy of Darkness were made with GLideN64's `txHresAltCRC`, which
keys a 4-bit texture by other palette bytes. Only textures of palette bank 0
were found: menus stayed Japanese or showed another entry's letters. The
converter now marks these packages and the core uses the marked kind of key
([ADR-0041](adr/0041-one-kind-of-ci4-palette-key-per-package.md)). They must be
converted again.

### A menu entry in another entry's colours

Status: resolved 2026-12-23.

Resident Evil 2's title menu drew NEW GAME as brightly as the selected entry
with a pack that has one image per palette. The game loads the texels first and
their palette second. The replacement was looked up at the first step, under the
palette of the texture before, and kept. A hit is now looked up again at the
draw when the palette changed in between. A savestate also hands its palette to
the lookup, which until then kept the palette from before the load.

### Room pictures stayed native with a pack on

Status: resolved 2026-12-23.

Resident Evil 2 and Ocarina of Time (houses and shops) copy a prerendered
picture to the screen in strips. Their packs replace the whole picture, and the
lookup only ever saw one strip. The strips are now followed and the picture is
replaced as one ([ADR-0040](adr/0040-a-picture-copied-in-strips-is-replaced-whole.md)).
A pause menu that the game draws over a copy of its own screen still shows the
native room.

### Opaque objects lost pieces where the pack is transparent

Status: resolved 2026-12-22.

With a pack on, Batman Beyond's figures and dark pillars had holes. The game
draws them opaque: the texture reaches only the colour, and the combined alpha
is a constant one. The pack stores alpha zero where the original palette entry
was transparent, and the replacement cutout discarded those pixels.

Carnivale's player character had no torso for a second reason: the combiner
does select the texture's alpha, but the render mode then puts coverage in its
place, so the console never sees it.

A texture's alpha now cuts only when the draw reads it (ADR-0018, surface rule,
which has a table of every draw kind). The fix is on the CPU side; no shader
changed. `emu.unit.hires_cutout_policy` has a case per kind.

### Letters lost pieces under a texture nobody sees

Status: resolved 2026-12-22.

With a pack on, Ocarina of Time's name-entry letters
were full of holes ("P" was only its stem). Each letter fades between two glyph
textures, and at rest the second one (a Japanese character) has weight zero. The
replacement cutout still discarded a pixel wherever that invisible character was
empty, so a letter survived only where both had ink. "U", paired with a blank
that no pack replaces, was whole.

When a draw blends by its combined alpha and no texture reaches its RGB, that
alpha now decides (ADR-0018, combined alpha rule). The fix is on the CPU side;
no shader changed. `emu.unit.hires_cutout_policy` holds the captured draw, the
fade halfway, and the draws that keep the cutout.

### CI replacements that name half of the key never appeared

Status: resolved 2026-12-22.

Rice names may give a CI texture's texels without its palette
(`#<CRC>#2#<siz>#$`, or no palette field) or its palette without its texels
(`#$#2#<siz>#<PALCRC>`). The converter kept such records under the half they
name, but the core asked for the full key only, so none could match: 2,332 of
the 15,053 CI records of Mario Kart 64 Reloaded, 480 of Ocarina of Time
Reloaded's 6,480 and one tile of every level picture in the Shadows of the
Empire pack. Indexed records without a palette were already served
([ADR-0021](adr/0021-indexed-replacements-resolve-against-live-palette.md)).
The draw-time lookup now tries the palette alone, then the texels alone, after
the full key, and counts the hits as `compat_wildcard_hits`.

### Interlaced modes woven one upscaled row apart at 2x, 4x and 8x

Status: resolved, December 16, 2026. Interlaced screens change at 2x, 4x and
8x; 1x is unchanged. Nothing is re-minted: serrated or interlaced scenarios
are added in the first lab commit after this fix lands.

In a serrated (interlaced) VI mode the scanout drew each field into every
second output row and kept the other rows from the previous image. At factor N
the two fields stayed one upscaled row apart, while the second field's origin
is one native line, N upscaled rows, later. A lavapipe check of the old
scanout from an RDP-drawn framebuffer whose upscaled rows differ shows:

- 4x and 8x: framebuffer rows out of order (a comb on every edge of a still
  image) in every register pair taken from interlaced titles (640 and 596
  wide with YScale 0x800, Resident Evil 2's 0x600 and 0x500 modes, Monopoly's
  pair from one origin half a line apart);
- 2x: rows in order, but every second upscaled framebuffer row never shown,
  so 2x had the vertical detail of 1x;
- the same registers every scanout with the field bit held at 0
  (n64-systemtest): only one row parity drawn, every other upscaled row black.

From N = 2 up, the VI now scans an interlaced mode progressively: each scanout
draws every output row, stepping at most one upscaled framebuffer row per row
with YScale up to 0x800 (`VideoInterface::scale_stage`, CPU-side values only; the shader bank is
unchanged). A field-1 scanout of the buffer the previous field-0 scanout read
(same origin, or one line after it) is drawn with that scanout's Origin,
VStart, YScale and field bit, so both fields present the same picture and
modes whose fields sit a fraction of a line apart (Resident Evil 2) do not
shimmer at 60 Hz. Any other field-1 scanout uses its own registers and is
counted in `CommandProcessor::Statistics::serrated_own_register_scanouts`,
logged at every shutdown, zero included (`RDP: <n> upscaled interlaced
scanouts used their own field's registers.`), so a log without the line is
never read as zero. A buffer swap between a field-0 and the next field-1
scanout takes this path, as does a mode entered on field 1; none of the
interlaced titles' saved states examined reads its two fields from different
buffers. A mode with an odd YScale
step (Turok 2 and Armorines: 0x68B, Rogue Squadron: 0x7B9) kept the weave until 2026-12-22: at 4x its rows were out
of order, with two black rows and a stray one under the picture. It now scans
progressively too, its positions rebased every two output rows, where the step
is whole. The remembered field-0 registers are presentation
state: never saved, and rebuilt on load from the loaded VI registers, so a
load continues with the saving run's images ([savestate
trailers](SAVESTATE_FORMAT.md)).

Visible change: n64-systemtest's interlaced screens at 2x, 4x and 8x become a
stable line-doubled picture instead of alternate black rows; Monopoly's and
the hi-res titles' interlaced screens show every row in order, the same in
both fields.

Bob deinterlacing (`VideoInterface::upscale_deinterlace` and the
`upscale_deinterlacing` scanout option) was unreachable, since the core always
weaves, and is removed. Its shaders stay in the shader bank, which this change
leaves byte-identical.

Check: `emu.unit.vi_weave_lavapipe` (1x weave, 2x and 4x progressive scan,
alternating buffers, a buffer swap between the fields, save and load;
`VI_WEAVE_8X=1` adds 8x, kept past lavapipe's limits by the
[upscaling fit](#upscaling-factors-above-the-devices-limits)'s test-only
override). Its 8x cases run in the heavy tier
(`emu.unit.vi_weave_lavapipe.8x`, `VI_WEAVE_SCALES=8`): every case at 8x,
one renderer at a time, about 5.4 GB at peak on lavapipe, since an 8x
renderer's tile buffers alone are about 3.5 GB.

### Upscaling factors above the device's limits

Status: resolved, December 16, 2026, by fitting the factor at renderer init.

After the tile work list split, a factor could still need more than a device
allows. At 8x the per-tile shaded colour and depth buffers, one work list
binding and the multisampled RDRAM copy are 512 MiB each, against lavapipe's
128 MiB `maxStorageBufferRange`. At 4x with super-sampled readback, the
multisampled RDRAM copy is 128 MiB plus its 256 KiB write mask, just over
128 MiB. The renderer created and bound them anyway.

Fix: `rdp_upscaling_fit.hpp` computes every buffer whose size depends on the
factor, as the renderer allocates it, and checks the range each is bound with
against `maxStorageBufferRange`, each allocation against
`maxMemoryAllocationSize` and `maxBufferSize` where the device reports them,
and the VI's scaled scanout image against `maxImageDimension2D`. At init, a
factor that fits is used unchanged. One that does not is halved until it
fits, and the renderer logs one warning that names the first resource over
its limit at the requested factor, for example on lavapipe at 8x:

    Upscaling lowered from 8x to 4x: at 8x the tile-work-list needs 536870912 bytes, above the device's maxStorageBufferRange (134217728).

The core's `Using Nx upscaling!` and the renderer's `Enabling upscaling`
lines now report the factor in use, so the regression runner's `upscaling`
gate fails a run whose factor was lowered. Memory heap sizes are not
checked: they bound the total in use, not one resource.
`emu.unit.upscaling_fit` checks the sizes and the fit with synthetic limits;
`emu.unit.upscaling_fit_lavapipe` checks it on lavapipe, without the override
below.

Test builds keep 8x on lavapipe through an override only they compile:
`tests/emulator_behavior` defines `PARALLEL_RDP_TEST_UPSCALING_FIT_OVERRIDE` on
its renderer library, and with `PARALLEL_RDP_TEST_UPSCALING_FIT=off` a factor
over the device's limits is kept, logged as `Upscaling fit overridden (test
build): keeping 8x over the device's limits.` No shipped build defines the
macro, so a shipped core has no code that reads the variable
(`emu.support.upscaling_fit_override_test_only`). An 8x lavapipe test sets the
variable, in its ctest `ENVIRONMENT` or before it creates its
`CommandProcessor`, and checks the factor it got with
`CommandProcessor::get_scaling_factor()`. The override puts lavapipe back in the case
the fit exists to avoid (bindings above its 128 MiB range, which lavapipe
accepts), so it is for testing the 8x render path only.

### 8x upscaling exceeds a 128 MiB maxStorageBufferRange

Status: resolved, December 17, 2026: the renderer now lowers such a factor
([Upscaling factors above the device's limits](#upscaling-factors-above-the-devices-limits)).
Up to 4x every buffer fits on every conformant device.

Vulkan guarantees only 128 MiB for `maxStorageBufferRange`. lavapipe reports
exactly that; RADV and ANV report 4 GiB - 1. Several renderer buffers grow
with the square of the upscaling factor and are bound as one storage range,
so at 8x they reach 512 MiB:

| Buffer | Bound range | 4x | 8x |
|--------|-------------|----|----|
| `per-tile-shaded-color`, `-depth` | whole buffer | 128 MiB | 512 MiB |
| `tile-work-list`, each of its four tile-binning ranges | one range | 128 MiB | 512 MiB |
| `multisampled-rdram` (8 MiB RDRAM) | whole buffer | 128 MiB | 512 MiB |
| `multisampled-hidden-rdram` (4 MiB hidden RDRAM) | whole buffer | 64 MiB | 256 MiB |

On a device with a 128 MiB limit, 8x bound ranges above the limit
(`VUID-VkWriteDescriptorSet-descriptorType-00333`), and what a driver does with
such a binding is undefined. The renderer warned only for the tile work list
and neither refused nor lowered the factor.

The [tile work list fix](#tile-work-list-bound-above-maxstoragebufferrange)
brought the work list down to the size of `per-tile-shaded-color`. The fit
then took the first option recorded here: lower the factor to the largest one
whose buffers fit, checking every buffer in the table. On lavapipe, 8x now
runs at 4x with one warning.

### Tile work list bound above maxStorageBufferRange

Status: resolved, December 16, 2026, by binding the list in four ranges.

Tile binning bound the whole tile work list as one storage buffer: one slice
of `max_num_tile_instances` entries per static raster state, for all 64
states. That is 512 MiB at 4x and 2 GiB at 8x. Vulkan guarantees only
128 MiB for `maxStorageBufferRange`, and lavapipe reports exactly that, so the
validation layer reported `VUID-VkWriteDescriptorSet-descriptorType-00333` on
every binning dispatch at 4x. RADV and ANV report 4 GiB - 1 and accepted it.
The rasterizer binds one slice per dispatch and was never over the limit.

Fix: tile binning binds the list as four consecutive ranges of 16 states each
(set 0, binding 7, an array of four; `shaders/work_list_binding.h`). On the
subgroup path each store indexes the array by its range, with an index that
is the same in every invocation of the loop iteration storing it (the store
loop counts primitives from 0 for that). Four separate bindings and a
four-way branch had cost ANV's binning kernel about 5% more cycles than one
binding in a compile census; one arrayed store, under 1%. The buffer, its
size, the flush points and every entry's byte offset are unchanged, so the
rasterizer reads the same work. One range is the size of the per-tile shaded
colour buffer at every factor: it fits up to 4x on every device, and at 8x
where the limit is at least 512 MiB. The renderer logs a warning where it
does not; [8x upscaling exceeds a 128 MiB maxStorageBufferRange](#8x-upscaling-exceeds-a-128-mib-maxstoragebufferrange)
covers that case. `emu.unit.tile_work_list_bindings` checks the addressing.
Update, December 16, 2026: the renderer now lowers such a factor instead (see
"Upscaling factors above the device's limits").

Upstream parallel-rdp (`1cecd042`) still binds the whole list. libretro's
parallel-n64 fixed it in `54329e41c` by flushing after as many states as fit
in one binding and lowering the upscaling factor where buffers do not fit.
Here, the split keeps the flush points.

### Triangles entering from the left were binned across the whole screen

Status: resolved, December 24, 2026.

Onegai Monsters (Japan) draws its cutscenes at 640x480. Large parts of them were
black or showed 8x8 blocks of other surfaces, at every factor (reported against
ares as issue 139, which uses the same renderer).

Tile binning computes an edge's X position in 64 bits to notice overflow
(`madd_32_64` in `shaders/binning.h`). It added the edge's start position as an
unsigned number. For an edge that starts left of the screen and crosses into
it, the high word came out one too large, the position counted as an overflow
and the triangle was binned across the whole scissor on the lines behind the
crossing. The CPU counts the real extent to decide when a batch is full, so a
batch could need more tile instances than the list has room for (32,768 at 1x).
In a recorded cutscene frame one batch asked for 39,161 where 3,220 were right.
Work past the end of the list is lost.

Fix: the start position joins the sum with its sign, and the overflow test
compares the high word with the low word's sign. The old test let a position from
2^31 to 2^32 pass as a point left of the screen. The binned area is now close to
what the CPU counts: a triangle wholly beside the scissor area still takes tiles
in the column at its border, where the CPU counts none. The CPU's reserve of one
full screen of tiles covers that. Where the list did not overflow the picture is
the same, because the extra tiles held no coverage.
`emu.unit.tile_binning_left_edge_lavapipe` draws two fans of such triangles as one
batch and as one batch each and compares the pictures, and at 1x draws an edge
that really overflows. Upstream parallel-rdp
(`1cecd042`) has the same line.

### Exceptions dropped pending interrupts (Conker deadlock)

Status: resolved, October 20, 2026.

Conker's Bad Fur Day (USA) froze under the dynamic recompiler (CountPerOp 3,
the ROM-database value): from a state saved near a fence, holding the stick
froze the game within about 420 frames, and an earlier recording held on a
cutscene the same way. The cached and pure interpreters kept running, as did
the dynamic recompiler with CountPerOp 1, 2 or 4. mupen64plus-next with
HLE RSP also kept running from a converted state.

In the frozen state every game thread is blocked: the main thread waits on
the SI event queue, the audio thread on its RSP task's done queue, and the
scheduler has no tasks. CP0 Compare holds a value Count has already passed,
so libultra's timer list never advances. An event trace showed why:

1. A Compare interrupt fired while an exception handler ran (EXL set), so
   Cause.IP7 stayed pending.
2. The handler's ERET returned to a TLB-unmapped page. The dynamic recompiler
   and cached interpreter translate the jump target inside ERET, so the TLB
   refill exception was taken before ERET checked for interrupts.
3. `TLB_refill_exception` assigned Cause outright, clearing IP7. The timer
   interrupt was lost; Count would have to wrap (about 90 seconds) to reach
   Compare again.

The pure interpreter faults on the next fetch instead, after ERET has taken
the interrupt, which is why it escaped. On the VR4300 an exception never
clears IP2-IP7; IP7 is cleared only by writing Compare.

Fix: synchronous exceptions (TLB refill, SYSCALL, coprocessor unusable) now
replace only the exception code and keep the IP bits; interrupt delivery sets
its own exception code instead of inheriting a stale one; and an MTC0 Cause
write of zero clears only the software bits IP0-IP1. The x86 dynamic
recompiler's SYSCALL goes through the interpreter so it shares the rule.
`emu.unit.cp0_exception_cause` covers the refill-then-deliver sequence.

Routing SYSCALL through the interpreter also removes a separate recompiler
bug. The native SYSCALL stored ExcCode 8 and then called
`gencallinterp`, whose `free_registers_move_start()` moved the
instruction's entry point past that store. Code that jumped straight to the
SYSCALL raised the exception without setting Cause. Banjo-Tooie (USA) hit
this during boot: its handler saw ExcCode 0 with no pending interrupt and
returned to the SYSCALL, which repeated about 650,000 times in the first 600
frames. Core `611f4255` reproduces the `power-on-bt-start` feature-off
golden, which is black at all eight checkpoints. With the fix, Banjo-Tooie shows the N64
logo, the title and the intro by those frames. Over the same 600 frames its
exception profile matches the pure interpreter's: about 4,600 exceptions, and
every SYSCALL carries ExcCode 8.

Regression replay (feature-off, `linux-radv-headless-vk-4x`, core `e13c6468`)
against the lab expectations:

- `power-on`: 60 of 62 match. `power-on-bt-start` and `power-on-bt-attract`
  change, as described above; their goldens need re-recording.
- `lab-play-goldeneye`: 8 of 8 match. `lab-play`: 65 of 65 match.
- `lab-depth-conker` has no expectations. 36 of 39 segments reproduce their
  recorded end states. Three do not:
  - `053740` and `060845` ended in this deadlock when recorded and now keep
    running.
  - `055156` hit one timer interrupt pending at a TLB refill and now differs
    slightly in timing.

The recording core reproduces all three recordings.

The ARM and AArch64 `new_dynarec` wrote Cause outright in their own paths and
now follow the same rule. The C refill paths (`TLB_refill_exception_new`, and
AArch64's `get_addr`, `get_addr_32` and dynamic linkers) call
`set_exception_cause`. The assembly that raises SYSCALL, coprocessor-unusable
and AArch64 data refills (`linkage_arm.S`, `linkage_aarch64.S`) keeps the IP
bits before storing the code. Its ERET calls `check_interrupt` and delivers a
pending interrupt before translating the return address, so it never had the
ERET ordering above. It lost an interrupt only when one of these exceptions
was taken while the interrupt was disabled or masked. MTC0 already used the
interpreter. SYSCALL stores Cause inside `jump_syscall`, so the entry-point
bug above does not apply. ARM's assembly `exec_pagefault` is unused, and the
x86 `new_dynarec` is not built; both are unchanged. The ARM changes compile
for ARMv7 and AArch64 but have not run on ARM hardware.
`emu.unit.cp0_exception_cause_new_dynarec` covers the `new_dynarec` delivery
branch in `interrupt.c`. macOS builds on Apple Silicon (`platform=osx`,
`uname -p` = `arm`) include no recompiler and use the cached interpreter,
which the fix above covers.

A queued `CHECK_INT` also does not recheck IE and EXL when it fires; that is
unchanged.

### Savestate load does not reproduce the saving run

Status: resolved, October 19, 2026, for states saved by cores with both fixes
below; states saved earlier keep the gap.

Two causes, found with a probe that saves mid-run, continues, and compares the
continuation with a fresh-process load of that save (neutral input, hi-res off):

- **RDP noise seed.** ParaLLEl-RDP seeds each primitive's noise from a running
  primitive count that starts at zero in every process and was not saved. A
  loaded state drew different dither and combiner noise, so only framebuffer
  pixels diverged (Ocarina of Time, Majora's Mask). States now end with a
  12-byte `PRDP` trailer after the event queue carrying the count; states without
  it load as before.
- **Dynamic recompiler entry points.** A load jumps to the saved PC and drops
  recompiled code, but the saving run kept executing blocks compiled from
  earlier entry points, so cycle-count updates, and with them interrupt timing,
  fell elsewhere (CP0 Count, `next_interrupt`, the event queue, then game
  memory; GoldenEye, Paper Mario). The cached and pure interpreters reproduced.
  Saving now applies the same jump and invalidation, so a run that saves
  differs in timing from the same run without the save.

With both, nine probe states across Ocarina of Time, Majora's Mask, GoldenEye and
Paper Mario reproduce, and a seven-chunk Ocarina of Time recording with inputs
replays chunk for chunk from fresh processes (six chunks start from saves).

A third cause, found by code reading in November 2026 and fixed without a
runtime reproduction: a state saved while an RSP task is yielded (SP_STATUS.HALT
clear, `rsp_task_locked` set) lost the lock on load, and with it the CPU's way
to resume the task, while the RSP's registers and the plugins' SP_STATUS timeout
were not saved at all. States now carry a `PRSP` trailer with the lock and an
RSP-neutral register file ([savestate trailers](SAVESTATE_FORMAT.md)). None of
the 288 scenario-corpus start states was saved while a task was yielded; the
five with HALT clear are Banjo-Kazooie/Tooie graphics tasks waiting on a frozen
DP, which resume through the unfreeze and need no lock (full speed did not start
a graphics task during a freeze before 0.5.0). Games whose microcode
polls SP_STATUS or the semaphore (Gauntlet Legends, World Driver Championship,
Stunt Racer 64, Factor 5 titles) are the ones that yield.

Original report (October 16):

Replaying 90 recorded Paper Mario segments with the recording core and
hi-res disabled reproduced all 9 power-on segments and 69 of 81 segments that
start from a mid-run savestate byte for byte. The other 12 end in a different
state. A second replay of those 12 matches the first exactly, so each fresh
load is deterministic but differs from the run that wrote the state. The
differences are the event queue, `next_interrupt` and CP0 Count, plus a few
RDRAM pages; one 808-frame segment diverges widely.

Three of the 12 were replayed again as a single continuous program from power-on
through the end of the failing segment, with no load. All three reproduce the
recorded end state. The savestate bytes are therefore correct, and an immediate
re-save after a load reproduces the file. Emulator state that is not serialized
still changes what happens after the load.

The start states of failing and passing segments do not differ in SP_STATUS
(the RSP is halted in every start state), in any device register word before
RDRAM, or in their pending event types. Code-reading candidates for the
unsaved state include:

- cxd4 RSP yield and timeout state: `rsp_task_locked`,
  `MF_SP_STATUS_TIMEOUT`, and the RSP scalar and vector registers;
- the interrupted call stack that resumes after `retro_unserialize`, because
  the load lands while the emulation coroutine is suspended inside an event
  handler;
- dynarec globals such as `dyna_interp`, `delay_slot` and `skip_jump`;
- the ParaLLEl-RDP partial command buffer.

None is confirmed. Instrumenting save and load points, and an A/B run with the
cached and pure interpreters, are the next steps.

Until this is fixed, regression scenarios that start from a savestate are
qualified individually: a scenario that does not reproduce its recording on the
recording core is excluded from gating
([ADR-0019](adr/0019-deterministic-emulation-state-gates.md)).

### Replacement reaches RDRAM at the default 1x

Status: resolved, October 25, 2026, by the 1x presented pass
([ADR-0020](adr/0020-replacement-stays-out-of-rdram.md), decision 2).

ADR-0020 keeps replacement out of the native pass only when an upscaled pass
exists. At 1x, then the core option's default, the native pass is the only pass, so
it is presented and writes RDRAM. `submit_rasterization()` and
`submit_depth_blend()` set `hires_replacement` whenever `caps.upscaling <= 1`,
so a pack can change game state.

Installed core `14d7f317`, `linux-radv-headless-vk-1x`, 44 lab scenarios
(17 OoT lab-play, 6 OoT lab-depth, 4 MM, 3 SM64, 6 PM lab-play, 4 PM eval, 2 MK64,
2 GoldenEye) with each game's regression pack:

- Feature-off at 1x does not depend on the upscale factor: all 36 end states with
  a 4x feature-off golden equal it.
- Feature-on vs feature-off at 1x, 41 completed: four end states differ outside
  RDRAM (CPU/RSP state) with wide game-memory RDRAM differences: OoT `084941`,
  `085500`, `091231` and MM `094149` (71,000-99,000 differing words each). 36
  differ only in framebuffer/depth RDRAM ranges, which the game can read back.
  One (GoldenEye power-on) is identical. Checkpoint RAM cues agree in all 41.

Fix: while a replacement provider is attached at 1x, the renderer runs a second,
presented pass at native resolution through the upscaled-domain path (factor 1);
the native pass renders without replacements and VI scans out the presented
copy. On the same 44 scenarios all feature-on end states now equal feature-off
byte for byte (`compare_modes.py --strict-rdram`), presented captures still show
pack art (43 of 44 scenarios differ from feature-off), and summed scenario time
changed by +0.2%.

### Replacement changes the native RDRAM render targets

Status: resolved, October 18, 2026, by
[ADR-0020](adr/0020-replacement-stays-out-of-rdram.md): `native` is the default;
`PARALLEL_RDP_HIRES_NATIVE_PASS=replace` restores the earlier behavior.

Hi-res replacement is applied in the native-resolution rasterization pass as
well as the upscaled one: `tile_uses_hires_replacement()` does not depend on the
scale, and both `submit_render_pass()` and `submit_render_pass_upscaled()` bind
the same `HIRES_REPLACEMENT` rasterizer. Replacement alpha therefore decides,
through cutouts, the HLE alpha-kill rule and alpha test, which pixels write
color and depth to RDRAM. A game that reads its render targets back on the CPU
can then run differently with a pack loaded.

Ocarina of Time (USA 1.0, `local-oot-zero-config` pack, core `d574adc6`) shows
it. In a 2,970-frame segment of the opening Kokiri Forest flight, feature-off
and feature-on runs are each deterministic. State saved every frame from the
same start agrees outside the color buffers until frame 2,049. From frame 2,049
to 2,400 the only other differences are words of one 320-pixel-wide 16-bit
buffer (rows 0x280 bytes apart, depth-like values) at 0x80130000-0x80140000,
probably the depth buffer. From frame 2,500 game memory diverges as well, and
by frame 2,700 RSP memory and CPU registers do too. OoT reads its depth buffer
on the CPU for sun lens-flare visibility, which fits this chain, but the reading
code was not traced. Two other OoT segments of the same play diverge the same
way; Paper Mario, Super Mario 64, Mario Kart 64, Majora's Mask and GoldenEye
segments recorded so far do not.

`PARALLEL_RDP_HIRES_NATIVE_PASS=native` skips replacement in that pass when an
upscaled pass exists. Over the 262-scenario nightly lab corpus at 4x (PM, OoT, MM,
GoldenEye, SM64, MK64; the GoldenEye menu segment is feature-off only), every
feature-on run with `native` ended in exactly the feature-off end state, the OoT
segment included. Presented captures matched the earlier feature-on goldens in
255 of 261 scenarios. The six changes are framebuffer-copy effects: an OoT pause
background now sharp where it was blocky; MM pause and boot, the PM storybook and
game over below visible difference; and the PM battle-entry transition, whose
fade now matches feature-off brightness but whose screen copy shows faint native
ground art. Feature-off runs on the same build passed all 262 scenarios against
the feature-off goldens.

Options considered: skipping replacement in the native pass whenever an upscaled
pass exists (RDRAM then matches feature-off byte for byte, but effects built
from CPU-read framebuffers would show native art), or keeping current behavior
(likely closer to HLE renderers that copy their own depth back; not checked)
and gating CPU invariance per game. Evidence: lab regression `lab-play-oot` and the October 18
multi-game regression receipt in the private workspace.

### Replacement decal alpha removes shaded geometry

Status: corrected in source October 11, 2026; isolated live candidate qualified.
Installed-runtime rollout remains separate.

SM64's automatic Big Boo's Haunt demo exposed a hollow front on Boo with the
Reloaded HD pack. Eyes `b11fdc36` and mouth `070e836f` are RGBA16 identities whose
replacement alpha masks color over a shaded body. Their converted payloads equal
the source cache. Actual one-cycle triangle draws use normalized RGB mux
`01040804` and alpha mux `07070705`: `(TEXEL0-SHADE)*TEXEL0_ALPHA+SHADE`, with
environment-controlled output alpha. Rejecting every replacement alpha-zero
sample before the combiner incorrectly removes the shaded face geometry.

The shared shader policy now preserves empty one-cycle TEXEL0-over-SHADE decals
when output alpha is independent of textures. Secondary/pipelined samples,
conversion and two-cycle draws retain the existing cutout policy. Ordinary
sprite/effect cutouts and the later combined-alpha kill remain intact. This is a
combiner class rule, without a game, texture-key or descriptor override.

Two fresh-demo checkpoints reproduce the face hole with replacements enabled
and retain the face in matched native controls. Cold loads briefly show native
fallback output, so the accepted before/candidate comparisons step fifteen
neutral frames after the same state load. The candidate restores shaded Boo
fronts and authored eyes/mouth in both inspected phases; one phase also repairs
small holes in Mario's face. Surrounding replacement art remains coherent.
Both native-off captures are pixel-identical before and after the correction.

`emu.unit.hires_cutout_policy` exercises the production decision helper, the
captured mux and conservative coverage/dependency exclusions. GPU evidence is
separate from that selector test. The tracked shader header is regenerated using
the pinned 2020 packer and the candidate core is built in an isolated source
copy. Other combiner classes, all opacity phases and other backends remain
unqualified in that validation; the October 31 generalization below supersedes
the original shape exclusions.

### Opaque intensity replacement punches holes in a colored surface

Status: corrected in source October 31, 2026; isolated candidate qualified.
No deployment is included.

PLAY-OOT-001's gold specks on OoT's Deku Nut are holes in the brown shell,
exposing gold geometry behind it. The shell uses I8 key `655e3ed8`, not the
two-tile `840eac57` specular texture initially suspected. The Reloaded shell
replacement has zero-alpha texels; the independent Community pack does not
replace this key. Keeping only the shell replacement reproduces the specks;
removing only it clears them. A fragment mask identifies replacement cutout
rejection at the affected pixels.

The shell's two-cycle RGB is `(PRIM-ENV)*TEXEL0+ENV`, then
`COMBINED*SHADE`, with `ENV=(40,10,0)` and constant ONE output alpha.
An empty intensity sample should retain the shaded brown material. The
unconditional multi-cycle cutout rule instead discards its geometry. This is
the same composition-contract gap as the one-cycle decal issue above.

The shared policy now preserves single-sample biased RGB-intensity surfaces
followed by pure SHADE modulation and constant ONE output alpha. Secondary
samples, conversion, variable alpha and product-only effects keep the prior
cutout behavior. Sampling, mip selection, combiner arithmetic and RDRAM
rendering are unchanged. `emu.unit.hires_cutout_policy` covers the captured
normalized mux and the dependency exclusions. The matched 4x Reloaded replay
is clean; Community and hi-res-off controls retain their original captures,
and all repro end-state bodies agree. The paired 38-scenario pre-deploy tier
has no changed captures, checkpoint RAM or full end-state bodies. See ADR-0018's
general surface rule, which now replaces both shape exceptions with CPU-side
empty-texel reduction and alpha dependency propagation. The original validation
above applies to the enumerated implementation. Other GPU backends have not
been qualified for this change.

### Full negative analog diagonal loses input

Status: corrected in source October 11, 2026; bounded live candidate qualification passed. Installed-runtime rollout remains separate.

The libretro controller bridge squared two signed 16-bit stick axes as `int`
before passing their sum to `sqrt`. For `(-32768, -32768)`, the sum is
2147483648, overflowing a signed 32-bit integer. The resulting invalid radius
can take the deadzone branch and emit zero N64 axes. Fresh gameplay reproduced
no movement for that full diagonal while cardinal inputs and a smaller negative
diagonal moved the player. This is a controller conversion defect; it does not
classify IL-3's historical load-settle report or establish a renderer fault.

The conversion now widens each product to `double` before adding. Deadzone,
sensitivity, angle snapping, button mapping and valid-axis rounding are unchanged.
`emu.unit.input_analog` links the production controller module, supplies frontend
callbacks, and checks emitted N64 axes for all full-range corners, cardinals,
neutral input, a smaller diagonal and configured deadzone behavior. A standalone
UndefinedBehaviorSanitizer run reproduces the overflow before the change and
passes after it. A matched fresh-process 4x Vulkan replay from the same protected
hammer checkpoint reproduced zero displacement on the original candidate and
movement on the corrected candidate for the same 12-frame full negative
diagonal, followed by normal idle control after release. Actual retained PNGs
and position probes were independently reviewed. This qualifies that bounded
controller behavior, not whole-game or other-backend correctness; the installed
runtime was unchanged.

### IL-19: Complete `load-slot` with `WAIT_LOAD_STATE`

Status: implemented; frontend rollout must pass capability preflight.

`load-slot` now waits for the load command acknowledgement, then sends
`WAIT_LOAD_STATE` and requires a fresh `WAIT_LOAD_STATE DONE` before returning.
It checks this attempt's load record and failure log after the barrier because
DONE only reports task completion, not successful deserialization. The fixed
completion delay is removed. An explicit failed load may retry once after the
barrier and a one-second contention backoff. Acknowledgement or barrier timeout
leaves the outcome unknown and fails without another load.

`check-frontend --retroarch-bin PATH` probes the compiled command table with
`--verbose` and an invalid `--command` operand (no content launch or command
transmission), with a five-second timeout. It prints `FRONTEND_LOAD_BARRIER=ready` and exits zero only when
both load verbs and `WAIT_LOAD_STATE` are advertised. Failures report `missing`,
`unsupported`, `timeout`, or `probe-error` and exit nonzero, without exposing
binary diagnostics or private paths. `start` runs this check before creating a
session; `load-slot` repeats it against the recorded session binary before
sending a load or barrier. An absent recorded binary fails closed.

The display-free `emu.support.interactive_load_contract` test exercises the
actual adapter FIFO/log path with a fake frontend: delayed completion and
failure, explicit retry, missing load record, stale logs, acknowledgement and
barrier timeout, unsupported frontend, and start preflight. It does not qualify
a deployed frontend or resolve IL-3's separate post-load input pathology.

A bounded Linux headless Vulkan check on September 29, 2026 passed real slot-4
restoration, input/frame stepping and capture, explicit missing-slot failure,
successful recovery, and clean shutdown. The separately recorded runtime receipt
pins the frontend and adapter bytes. The capability probe also exposed a
command-only teardown crash fixed in the frontend owner before qualification.
Rollback keeps the preceding adapter and its matching frontend together; do not
substitute this adapter into an unqualified frozen runtime. No renderer/core
behavior or benchmark scoring changed.

### Batch adapter macOS metadata and early-exit cleanup

Status: fixed October 3, 2026.

The batch adapter used GNU-only `sed -i` to update bundle metadata after
launching RetroArch. BSD sed rejected it on macOS, and the adapter's exit trap
removed the FIFO without stopping its child. Metadata now updates the nested
JSON status through Python before launch and on completion. Early exits reap
only the adapter's owned child, with bounded TERM/KILL cleanup, before releasing
the runtime lock. Signal handlers use the same exit path.

The display-free batch lifecycle contract checks portable status updates,
preservation of unrelated metadata, rejection of invalid metadata before
launch, and command-failure child cleanup through the real FIFO. It passed on
Linux and macOS. The macOS title scenario subsequently completed command
execution and clean teardown. Its native sampled-entry failure exposed a stale
fixture requirement, corrected under ADR-0006 as described below.

### Paper Mario fixture identity gates

Status: aligned with ADR-0006 October 3, 2026.

The title, file-select and `kmr_03 ENTRY_5` runtime profiles still required native
sampled entries after that enrichment program was frozen. The active path uses
Rice-compatible draw-time replacement, so a compatibility-only package could
render correctly and still fail the obsolete gate.

These profiles now require compatible draw-hit presence. Loaded entries and
upload hits alone do not satisfy it. The authority wrapper accepts compatible
entries by default, requires actual draw-time activity, and removes its obsolete
native minimum/compat opt-in options. Native counts remain diagnostic evidence.
Provider/source, scene semantics, provenance, feature-off parity and explicit
visual review remain required; no renderer logic or pack identity changed.

Display-free contracts accept compatibility-only evidence and reject missing,
zero or malformed draw activity, including independent wrapper reuse checks.
Dormant converter enrichment input validation remains separate and unchanged.

### Trilinear replacement cutout fringes

Status: alpha-weighted interpolation across mip levels fixed October 11, 2026.

Replacement mip samples contain straight RGB after opacity-weighted bilinear
filtering. Ordinary RGBA interpolation between them darkened cutout edges when
one mip contributed transparent black, or when the two opacities differed.
Trilinear filtering now weights the two RGB samples by their alpha contribution
and keeps interpolated alpha. Fully transparent results return zero RGBA.
Nearest, bilinear and feature-off sampling are unchanged.

`emu.unit.hires_mip_filter` executes the shared production shader arithmetic:
transparent boundaries, unequal opacity, ordinary opaque/equal-alpha filtering,
endpoints and a fractional-LOD cutout. The pinned shader tool regenerates the
same header repeatedly; all four feature-off rasterizer SPIR-V variants remain
byte-identical. These checks establish the sampling correction, not a verdict
on every historical scene or pack.

The earlier isolated rebuilt-core check reported hi-res title and named kmr03
success at 4x. The native RDRAM correction below invalidates its kmr03 scene
claim; the title evidence remains separate. Feature-off before/after title captures are
byte-identical on the same current frontend/configuration; both differ from the older recorded
headless baseline. That baseline mismatch is retained, not reminted by this
correction. Full GPU fractional-LOD cutout and macOS checks remain outstanding.

### CI32 diagnostic palette bounds

Status: out-of-range diagnostic groups rejected October 11, 2026.

The optional CI palette probe can derive groups above entry 255 from 16-bit
texels, while the renderer's TLUT shadow holds only 256 entries. Computing its
palette CRC read beyond that shadow. The probe now returns its existing
unavailable sentinel for an incomplete group rather than reading, wrapping or
hashing only a prefix. Normal replacement identity selection is unchanged.

The CI palette unit test covers the last valid group, first and highest
unavailable groups, and mixed valid/unavailable usage. AddressSanitizer exposed
the prior read and passes the corrected cases.

### Input override cleanup after a failed hold

Status: bounded release on failure/interruption added October 11, 2026.

The interactive adapter previously exited after failed input acknowledgement,
frame-status read or stepping without releasing its persistent input override.
Later stepping or state loads could therefore inherit held buttons or analog
input. An exit handler now attempts a bounded clear of the selected port and
checks its acknowledgement; an unreachable frontend still leaves an explicitly
uncertain outcome. Successful holds retain their existing clear sequence.

The display-free interactive contract exercises successful frame/analog holds,
missing set acknowledgement, failed status reads and interruption during a
stalled frame wait or timed hold through the real FIFO/log path. Timed holds
release promptly on interruption and reap their sleeping child. This does not
reproduce or close IL-3, whose historical fault boundary remains unconfirmed.

### Paper Mario fixture capture and scene admission

Status: invalid captures and wrong named world scenes rejected October 11, 2026;
kmr03 authority retargeted to `kmr_03 ENTRY_2` October 15, 2026, pending its
first runtime remint.

The shared verifier previously accepted a non-image capture and accepted any
world scene for the `kmr_03 ENTRY_5` fixture when world callbacks and replacement
traffic matched. It now requires a decodable capture with positive dimensions.
Fixture profiles may declare typed area/map/entry expectations; the kmr03
profile requires area 0, map `kmr_03`, entry 5. Generic world fixtures remain
unconstrained unless their profile declares a scene.

Focused contracts reject malformed/truncated captures and wrong or missing
scene identities. The later native RDRAM correction below additionally rejects
legacy named-scene metadata and invalidates the retained kmr03 scene claim.
These are evidence admission checks. Correct textures, regions, filtering and
composition still require semantic evidence and explicit visual judgment.

The `paper-mario-kmr-03-entry-5` fixture is retired. Its retained state decoded
as area 6/map 5/entry 2, the nok_12 attract demo, and no kmr_03 ENTRY_5 state
exists in the available corpus, so its runtime lane could only fail. Relabeling
those bytes would have recorded a false scene, so the authority was replaced.
Its manifest, scenario, graph node and title-plus-960-frame bootstrap remain in
Git history with their historical digests (capture `35213195…`, live probe
`4bd3929d…`); the local state was never tracked.

The replacement fixture is `paper-mario-kmr-03-entry-2` (graph node
`kmr_03_entry_2_idle`, capture `kmr_03_entry_2`). Its profile requires
qualified decoding of area 0, map `kmr_03` (area-local map index 2), entry 2.
Lineage is an import of the `landing-control` checkpoint from a qualified
frame-stepped Linux progression recording: first player control in kmr_03 after
the veranda fall. The state was saved at session frame 10230 and decoded there as
kmr_03 entry 2, story progress -122, HP 10, world mode. Its M64+SAVE body sha256
is `e98271b6…757d2d`, and the RetroArch file sha256 is `bff85c1b…478783`. The
savestate carries progression, so no savefile is staged. Remint loads paused,
settles three frames and captures feature-off.

The fixture and graph node stay `pending-remint` with no pinned feature-off
digest until the first runtime remint reports one. The display-free contracts
check the new scene, including rejection of the retired decode. They do not show
that the imported bytes load or render correctly in this core.

### CI4 palette-bank replacement provenance

Status: reproduced and corrected October 11, 2026; cold/arrival art recovery,
Star Rod control and feature-off parity pass; the required gate passes 54/54.

Paper Mario's shaded-sprite pipeline deliberately samples equal-offset CI4
tiles with different palette roles: bank1 is generated lighting, bank0 is sprite
art. Its two-cycle combiner multiplies those samples, then applies shade and
environment. Replacement bindings previously retained no palette-bank provenance;
equal-offset upload propagation and SetTile retention could put a bank0 art
replacement into the bank1 lighting slot. Draw-time bank0 compatibility could
also restore that wrong-role binding.

A protected pre-window-smash checkpoint and its confirm2/neutral20,
confirm2/neutral20, neutral180 suffix reproduce the fault in fresh processes.
The identified Peach back sprite is `2c603189edadae7d`, native 48×72,
replacement 210×315. Actual triangle location, both physical tile identities,
authored/generated TLUT loads and the combiner establish the roles: before the
fix, bank1 serves bank0 replacement art; bank0 changes from native to the same
replacement near the smash. The pack's back-hair art is itself flat yellow;
matching native brown is not the correctness criterion.

Bindings now preserve their lookup-source palette bank across aliases. Draws
reject mismatched CI4 bindings only for sampled tiles, before resolving misses;
the unequal-bank0 fallback is removed. CI8-to-CI4 reinterpretation normalizes
its source provenance to bank0, matching the existing lookup. SetTile's pending
load behavior remains unchanged.

Bank rejection alone visibly lost replacement art at a cold start. Each sampled
slot now resolves independently against its own palette and final texture view.
A missing load origin may be inferred only from peers with matching offset,
stride, format, size and native extent, whose known addresses all agree. This
copies an origin, never a replacement binding or key. Overlapping writes retire
known origins even when a tile has already fallen back to native. This is bounded
inference from existing per-tile tracking, not a complete TMEM generation model.

The final cold replay retains crisp Mario and Peach replacement art while
restoring generated modulation: Peach's hair is muted olive/gold and her dress
purple, rather than the earlier neon-yellow/pink. The rejected guard-only
candidate and its visible native-fallback regression remain separate evidence.
The arrival replay also retains HD actors through Bowser’s entrance, and the
unsplit Star Rod control preserves coherent connected body/cast/glow phases.
Four feature-off captures match the prior native condition exactly. No
scene-specific renderer policy or texture-pack change is involved.

Opt-in diagnostics expose both physical tiles and raw queued triangle/shade
setup. Sampled CRCs explicitly describe host-global TMEM and pending upload
count: those bytes are not a current-draw snapshot while uploads are queued.
Legacy RDRAM/TLUT compatibility keys are recorded separately; the CRC algorithms
are not interchangeable. Probe coverage includes TEXEL1 triangles without
widening sampled-exact replacement admission.

The full isolated build passes, the required owner gate passes 54/54 and closing
static review reports no actionable findings. An independent reviewer inspected
all 22 final captures; the emulator is stopped. Production-policy tests cover
changed/unchanged CI4 banks, aliases without
provenance, CI8 normalization, pending SetTile, unsampled neighbors, coherent
versus ambiguous origins and overlap/wraparound. They do not replace GPU replay
validation. Same-bank TLUT-content changes, other backends, every intermediate
frame and the historical Bowser cause remain unqualified.

An additive fresh-new-file opening through the Bowser tutorial and house wake
also retains coherent shaded actors in the inspected current-core castle poses,
and connected Bowser pieces through the sampled Star Rod cast/recovery. Matched
cold native/replacement confrontation controls show a single shaded Mario;
the older pre-fix control again shows bright unmodulated Peach art at the same
pre-window checkpoint. Its matched confrontation frame also shows dark,
overlaid-looking Mario art and bright Bowser/Peach/Kammy colors resembling the
reported symptom; the current fixed condition retains coherent shaded art.
This does not establish two geometric actor instances. The world profile has lighting flag 1; the conditional
alternate-viewport silhouette flag 2 is inactive, so that source branch does not
explain the reported stationary website duplicate. A separate zero-HP spinning
Mario trail occurs in both native and replacement controls and agrees with the
game's explicit defeat-blur sequence. These bounded observations justify no
additional renderer patch or fixture-authority promotion. The website's original
runtime and exact-frame cause remain unqualified.

### Paper Mario native RDRAM semantic decoding

Status: native word mapping corrected and bounded runtime decoding checked October 11, 2026.

The semantic decoder treated CPU field offsets as direct offsets into the
little-endian native RDRAM returned by `READ_CORE_MEMORY`. Its unaligned
`0x800740aa`/230-byte GameStatus snapshot omitted the native bytes containing
areaID and swapped neighboring halfwords. A battle sample with area 4, map 7
and entry 2 consequently appeared as area 512, map 2 and entry 7. Byte fields
and optional menu/window/transition fields had the same mapping defect.

Maintained producers now capture complete aligned words at `0x800740a8`/232
bytes. The decoder reverses each native word, slices the logical
`0x800740aa`/230-byte GameStatus range and reads CPU big-endian fields. The
current-menu capture widens from one byte to four. Optional byte/halfword
decoding follows the same mapping; aligned pointer/word values retain their
numeric meaning. GameMode flags use CPU offset 0; offset 2 is padding.
Source metadata declares the native format and decoder revision, preserves
raw-window hashes and records the separate logical slice.

The focused memory contract invokes the real decoder on distinct adjacent
fields, optional byte/halfword/word inputs and a captured native battle window.
The fixture contract now decodes raw kmr03 memory before admitting the matching
scene and rejecting wrong area/map/entry. Named scene admission additionally
requires the corrected decoder revision, native format and raw/logical layout;
legacy semantic JSON with matching labels remains unqualified and is rejected.
Callback-only title and generic world contracts do not acquire this scene-only
requirement. Legacy unaligned GameStatus and
single-byte menu snapshots, short ranges and malformed inputs fail closed;
missing area bytes are never guessed. These offline checks pass, but do not
establish current state compatibility or capture freshness.

Historical traces and semantic outputs remain unchanged and unqualified for
these fields unless independently attested. No authority was reminted, and no
renderer, transport, scorer or frozen input changed. Newly decoded runtime
scene evidence remains separate from renderer-authority promotion.

The corrected live kmr03 scenario reports area 6/map 5/entry 2 and fails its
unchanged area 0/kmr_03/entry 5 expectation. Decoder qualification passes; named
scene identity fails. Its prior passing named-scene result was false evidence.
The manifest and graph node are now scene-unqualified, retaining IDs, paths,
expected scene and historical state/capture hashes. The title-plus-960-frame
bootstrap is not a proven route to kmr03 and must not be used as such.
That fixture was retired October 15, 2026 in favor of an imported
`kmr_03 ENTRY_2` authority; see "Paper Mario fixture capture and scene
admission".

The PHRB authority wrapper also requires literal successful decoder qualification
and scene identity when aggregating that named fixture, including `--reuse`.
Its former reliance on a cached `passed:true` verdict could bypass the corrected
consumer. Focused wrapper-policy checks reject legacy/malformed/truthy verdicts
and retain callback-only title/file-select admission.

### Authority remint publication

Status: kmr03 helper verifies staged bytes before atomic publication October 11, 2026;
import staging added October 15, 2026.

The helper previously copied a bootstrap candidate over the authority before
verification. A failing scene or feature-off capture check left that output
overwritten, and a custom output could verify the runtime profile's default
instead. It now verifies an independently staged candidate, checks the canonical
scenario's selected-state hash/mode and pinned capture digest, and atomically
publishes only the verified bytes. Failure preserves the existing output.

Six focused offline CLI checks exercise verifier/digest failures, wrong selected
bytes/mode, changed candidate and successful publication through the real helper.
No actual remint, asset change or authority promotion was performed.

The kmr03 remint helper (retired on 2026-11-16) no longer
bootstrapped. It stages a caller-supplied recorded state, requires its pinned
M64+SAVE body digest (RetroArch containers are unwrapped) and verifies through
the canonical load, settle and capture scenario. It also requires the scene
decoded by that run to equal the tracked profile's pinned area, map and entry.
Source, scene and capture pins come from the tracked runtime env, which a
caller's runtime override cannot relax. With the capture digest still pending,
the helper reports the observed digest and exits 3 without publishing.
`emu.support.kmr03_import_remint_publication_contract` covers source mismatch,
container identity, pending digest, wrong scene, relaxed override pins and the
earlier publication cases through the real helper, shell library and unwrapper.

### LoadTile source layout in compatibility draw keys

Status: corrected and qualified in bounded October 11, 2026 regression checks.

Mario Kart 64's stock-USA title draws its character illustration as 320×2
strips from a 320-wide RGBA16 source. Inclusive command bounds report 321×3,
the masks retain two rows and TMEM aligns rows to 648 bytes. Compatibility
lookup incorrectly hashed that wider view with TMEM stride and the uncropped
image base. The matching pack was present, but the HD title art stayed native.
Copyright strips have the same fault: source width 124 and stride 248 became
width 125 and stride 256.

A protected title checkpoint independently reproduces both prior miss keys
from native RDRAM. Source-width/crop/stride correction produces all 120 default
background strip keys and the two full copyright-strip keys in the selected
pack. Its final copyright row remains an unqualified native fallback; no key
is invented for it. These are identity proofs, not image correctness gates.

Equal-format/size, unsplit LoadTile uploads now retain their source crop,
image width and RDRAM row stride alongside the existing tracked image base.
Aliases copy that context; conflicting contexts cannot establish an inferred
origin, and re-points/overlapping writes retire it. Draw keys clamp width to
the source and retain masked height. A differing source-view extent retries
the exact draw key even when the raw upload had a replacement hit. Alignment
padding no longer counts as extra sampled rows; real extra rows and columns
still reject a binding. Split transfers and format/size reinterpretations
retain the prior compatibility path. LoadBlock/DXT and its legacy odd-CI4
packed-byte guard remain unchanged.

Bindings minted from a qualified source view carry that provenance. A later
same-offset stride or format/size change that loses the qualified view retires
only those bindings before an exact legacy lookup can retry. Pending raw-upload
and LoadBlock bindings retain their existing reshape policy. This closes the
648-to-640 stride transition that otherwise passes the legacy byte guard.

Production-policy tests cover independent CRC goldens for adjacent cropped
strips, unaligned copyright rows, odd unmasked heights, unsupported context,
split-tail qualification, conflicting aliases, exact-view retry and genuine
overruns and source-binding retirement after a stride change. No game-specific
dimension adjustment or pack edit is involved.

The final isolated candidate passed all 57 required tests. Fresh and cold MK64
title inspection supports the HD-art correction; six protected course starts
and a later Thwomp orientation remain coherent. Eight native controls match the
prior binary exactly with identical process/load histories. Independent visual
review found no introduced semantic defect in the 59-sample fresh Paper Mario
demo, its returned-title boundary and three cold starts, or two SM64 Boo phases.
Static closing review reported no actionable finding. Normal MK64 gameplay HUD,
every intervening frame, patched MK64DX and other graphics backends remain
unqualified. Installed runtimes were preserved.

### CI4 LoadTile transport padding drops a valid replacement

Status: corrected in source October 12, 2026; isolated Linux 4x candidate qualified.
Installed-runtime rollout remains separate.

Paper Mario's ordinary speech bubble uses an 8×64 CI4 center between two
32×64 caps. The standard tile macro transports the center as a four-byte-wide
CI8 source, with four-byte RDRAM rows and eight-byte TMEM alignment. The selected
pack contains the authored center. Live diagnostics show a successful CI4
reinterpretation upload followed by a draw-window rejection: padded TMEM bytes
were mistaken for extra sampled image data. The result was a native-gray center
between authored lavender caps, with a discontinuous border.

The qualified source view now admits the CI8-transport-to-CI4 case when both
formats are CI and the captured TMEM stride still matches. (October 15 widened
this to any same-format 8-to-4-bit transport; see the I/IA entry below.) Source width doubles
into CI4 texels; crop addresses and RDRAM strides remain byte units. A live
binding whose admission depends on this padding proof carries source-layout
provenance and retires when a later draw loses it. Aligned raw uploads and
LoadBlock retain their prior policy; reverse and unrelated reinterpretations
remain unsupported. There is no game, key, descriptor or pack override.

The production compatibility-view test covers the real CRC calculation, logical
window admission, genuine overruns, incompatible sizes/formats, raw overwrite
and later stride changes, including the earlier 648-to-640 retirement case.
All 57 required tests passed after the gameplay session stopped. Two independent
fresh candidate replays with debug disabled restore the authored fill and
continuous border, with matched CPU cues and original GPU screenshots inspected
independently. The matched native control is decoded-RGBA identical to the prior
native control. The selected package payload and game source establish the art;
a same-style GLide screenshot is not qualified for this scene. These checks do
not establish every palette, animation frame, game or graphics backend.

### Replacement addressing in native texel space

Status: corrected in source October 15, 2026; isolated Linux 4x candidate qualified.
Installed-runtime rollout remains separate.

Replacement sampling wrapped, mirrored and clamped in native texel space, then
scaled into the replacement and clamped each tap at the image edge. Two visible
defects followed. A wrapping tile clamped its bilinear taps at every native
period boundary instead of continuing through the repeat: SM64's Hazy Maze Cave
attract demo showed the wall backdrop (RGBA16 32×64 → 256×512) split into hard
blocks and the floor (32×32 → 256×256) in stepped diagonal bands, while native
and GLideN64 are continuous and the pack art tiles cleanly. A clamped tile used
the N64 clamp, which pins coordinates to the last native texel's origin, so every
replacement row inside that texel froze: Paper Mario's title logo (point-sampled,
clamped 200×2 RGBA32 strips with 800×8 replacements) repeated four output rows and
then jumped at each strip boundary.

The sampler now takes the tile-relative coordinate before clamp and mask, scales
it into the replacement and addresses each tap in replacement space with the
scaled period (`shaders/hires_addressing.h`; ADR-0010 rule 8). A clamped tile
holds the replacement texels of its first and last native texels, including
tiles that still wrap inside a multi-period clamped range. Point-sampled draws
map a native texel's [i, i + 1) footprint onto its replacement block; bilinear
draws keep the integer-centered convention. The copy pipe is unchanged.

`emu.unit.hires_addressing` covers wrap continuity across the period boundary,
mirror reflection, clamp limits and the strip case. A paired sweep of 35 phases
(Paper Mario field, prologue, attract storybook/demo, title; SM64 Hazy Maze Cave)
on the base and candidate cores shows feature-off output pixel-identical, the
three target defects removed, and point-sampled 2D art (dialogue boxes, title
text) moved about 2 output pixels onto its native silhouette. Independent visual
review flagged one class of change, traced at texture level to pack content: Peach's castle
ledge strips that sample the wall texture at its wrap boundary now blend into the
repaint's top rows instead of holding its dark bottom rows, because the repaint
does not reproduce the native border-row layout. A fresh-boot GLideN64 capture
of the same attract-demo frame (16264, balcony pillar on the same wall art) shows
the candidate's uniform band, not the base's dark streaks. GLideN64's own title
logo keeps a weaker strip seam that the candidate no longer has. The gameplay
castle phases themselves, other games and other backends remain unqualified in
GLideN64.

### 4-bit intensity LoadTile transport drops the first replaced draw

Status: corrected in source October 15, 2026; isolated Linux 4x candidate qualified.
Installed-runtime rollout remains separate.

The October 12 transport correction admitted 8-bit-to-4-bit LoadTile views only
for CI. The standard 4-bit tile macros load I4 and IA4 art the same way. Their
8-bit upload key hit the pack, then the draw-time formatsize guard dropped it
because the tile is 4-bit, so the first draw after each load rendered native and
later draws re-keyed and rendered the replacement. Meshes were therefore part
native, part replaced: Paper Mario's attract-demo Mt. Lavalava smoke and wall
showed hard-edged grey wedges, and entity shadows hit the same path (830 guard
drops in one 110-frame volcano window; 30 for shadows in a Toad Town pause).

The source view now qualifies any same-format 8-bit-to-4-bit transport, so the
draw re-keys at the 4-bit tile identity before the guard. Cross-format
reinterpretations keep the legacy path. The compatibility-view test covers I and
IA transport, the re-key trigger and the transported CRC. The same volcano
window records no guard drops and renders the smoke as continuous replacement
art; Paper Mario's attract "1" star now serves its replacement centered on the
native silhouette. Stencil transitions, pause arrows and other I4/IA4 users are
expected to benefit but were not separately captured.

Adjacent keying note: draw-time compatibility keys add a palette CRC only for
CI. GLideN64 palette-qualifies I/IA draws with TLUT enabled but then falls back to
the texture-only key (ADR-0010 rule 7), the form packs carry for non-CI art, so
both reach the same entries. Only palette-qualified I/IA pack entries would
differ; none is known.

### Interactive stop leaves RetroArch running after a QUIT timeout

Status: corrected in source October 15, 2026; display-free contracts only.

`retroarch_interactive_session.sh start` recorded the setsid leader as the
session process group, but GNU `timeout` called `setpgid` and moved itself and
RetroArch into a new group within that session. When `QUIT` timed out, `stop`
signaled only the leader's group (`flock`), so RetroArch kept running and kept
the runtime lock. The launch chain now uses `timeout --foreground`, which keeps
`timeout` and RetroArch in the recorded group. The group probes used by
`start`, `require_live_session` and the TTL watchdog now include the frontend,
and `stop`'s TERM/KILL reaches it. `stop` also signals every process in the
recorded session ID. This covers sessions launched before the change.

With `--foreground`, the TTL signal goes to RetroArch itself rather than the
group. `--kill-after` (`RETROARCH_TTL_KILL_AFTER_SECONDS`, default 10) now follows
TERM with KILL. Before, a wedged frontend that ignored TERM outlived its TTL.
`doctor --reap` is unchanged. The batch adapter launches RetroArch as a direct
child, so it does not have this group defect. However, after an unanswered
`QUIT` it sent only TERM and then waited without bound. It now follows the TERM
with KILL.

`emu.support.interactive_lifecycle_contract` runs the real
setsid/flock/timeout chain with a fake frontend that ignores `QUIT` and TERM.
It checks that `stop` leaves no frontend, `timeout` or leader process and that
the group TERM reached the frontend. It also checks that TTL expiry delivers TERM
and then kills the frontend. `emu.support.batch_lifecycle_contract` covers the
batch escalation. Against the previous adapters, the frontend survived `stop`
and TTL expiry, and the batch adapter hung. The contracts ran on Linux only; the
`setsid`-less macOS launch path received the same change but was not exercised.

### Interactive commands overlapping a running step

Status: enforced in the interactive adapter October 15, 2026; display-free
contract only.

`STEP_FRAME` clears the frontend's pause flag and acknowledges before its
frames run. A second `STEP_FRAME` overwrites the remaining count. `send` already
waited for the step target, but `input`, `screenshot`, `save-slot` and
`load-slot` did not take the bundle send lock. A step whose waiter was
interrupted or timed out left nothing to stop the next command from landing
mid-step. Each step now records its target frame in `BUNDLE/session.step-target`.
`send`, `input`, `screenshot`, `save-slot` and `load-slot` serialize on the
bundle lock. While a recorded step is still PLAYING below its target, they
refuse input set/clear, memory reads, screenshots, state saves/loads and further
steps. The step ends when the frontend pauses or reaches the target. `SET_PAUSE
ON` abandons it. The failure-path release in `input` is unchanged: it still
clears a held port after a failed or interrupted step wait, even mid-step.

`emu.support.interactive_lifecycle_contract` interrupts a running step and
checks that each guarded `send` command and `input` is refused before reaching
the frontend. After the step finishes, input lands at the target frame. A
concurrent `input --frames` waits for a running step instead of overwriting it.
Against the previous adapter, that overlap stalled the first step's waiter.

### Savestate bridge to mupen64plus-next

Status: tool added October 15, 2026; three Paper Mario states qualified in both
directions on a Linux 4x candidate.

mupen64plus-next segfaulted on this core's states because our writer stores
`ai.last_read` inside the AI section of a version 1.0 state; its 1.0 parser read
every later field four bytes off (PC 0, shifted RDRAM) and over-read a fixed
1024-byte event queue. `tools/savestate_bridge.py to-gliden64` writes next's
version 1.1: the extra word removed, the queue padded, `using_tlb` set from
valid TLB entries, and event 0x800 (CART_INT here, RSP_DMA_EVT there) dropped.
With CP0 Status.FR clear, FPRs are repacked between this core's per-slot layout
and next's packed pairs. `to-parallel` reads next 1.0–1.9, restores `last_read`
from the 1.3+ extra block, rebuilds `next_vi` from the VI event, maps flashram
read/status/ID modes (locating the block past any Transfer Pak cartridge), drops
64DD events and returns SPECIAL_INT to count 0: next saves a half-wrap point
there, which stalled this core about 460 frames after load until normalized.
Both directions refuse states saved with the RSP running, an RSP DMA pending or
a flash erase/program in flight. `gliden64-reference-capture.sh --state`
converts, stages and captures in one command with RetroArch's save-directory
sorting pinned. `emu.support.savestate_bridge_contract` covers both layouts,
FPR repacking, flash mapping and refusals on synthetic states, checked against
both cores' literal sizes.

Toad Town, Goomba Village and an attract-demo state ran 600 frames in GlideN64
with the HD pack and matched this core's scene, poses, idle-HUD timing and title
return at +1/+3/+60/+600 frames; GlideN64's own re-saves converted back ran 600
frames here and matched again. RDRAM after one frame differed only in frame and
depth buffers (GlideN64 does not write them back), HLE-vs-LLE RSP output buffers
and a few timing words. A Super Mario 64 Hazy Maze Cave state (FR=0 with live
FPU values) matched at +101/+401 frames as well; an unrepacked control matched
too, so the FPR repacking rests on the two cores' code rather than a visible
failure at that save point.

Limits: version 1.1 has no field for `last_read` (0 after a round trip) and lets
next apply its own extra-state defaults, including about 1542 VI cycles per
scanline where this core uses 1500. Other games, states saved mid-RSP-task or
mid-flash-operation, and long-run drift are unqualified. Separately, this core's
writer stores the PI domain-1 timing registers in the domain-2 slots; the
bridge carries them unchanged.

### Gamma-dither screenshots differ after a state load

Status: fixed in source, November 21, 2026, for states saved by cores with the
`PRVI` chunk; runtime confirmation of the fix is pending. States saved earlier
keep the gap.

Confirmed on Linux on November 20, 2026 (RADV, 4x, hi-res off): of ten game
scenarios saved mid-program and loaded in a fresh process, the eight whose
VI_CTRL has gamma dither set presented captures that differed by at most 1 per
channel on almost every pixel, while RAM cues and the whole end state were
identical; F-Zero X and Paper Mario, which leave it clear, matched.

Cause: the VI frame counter that seeds the gamma-dither noise counted scanouts
since the renderer started and was not saved. It is now carried in a `PRVI`
chunk with the rest of the VI's frame-to-frame state ([savestate
trailers](SAVESTATE_FORMAT.md)); a load restores it and drops the previous
presented image, which no state carries. A state without the chunk loads with a
fresh renderer's values. Runs that never load present the same pixels as
before; every ParaLLEl-RDP end-state hash grows by the 24 chunk bytes.

Original report (October 29):

On Android arm64 at 1x with VI gamma dithering on (the default), Super Mario 64
reached byte-identical guest state after a state load, but the screenshots
differed. A repeat with two runs of the same older core (`04a52369`) also
differed: 2,540,862 pixels changed, with a maximum channel difference of 11. With gamma dithering off, every endpoint
screenshot in the same matrix matched exactly.

A likely cause is visible in source but untested. With gamma dithering on,
`vi_scale.frag` reseeds its noise from `VideoInterface::frame_count`. That renderer counter is not
part of the saved state and is not reset on load. The dither pattern after a
load would then depend on how many frames the process rendered before it. Linux
was not checked. Exact screenshot comparisons across state loads currently need
gamma dithering off.

Acceptance:

- a reproduction on one platform with gamma dithering on;
- confirmation or rejection of the frame-counter cause;
- if confirmed, deterministic post-load dither with a focused test.
