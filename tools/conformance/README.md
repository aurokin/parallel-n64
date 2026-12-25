# Conformance Test ROMs

Public N64 test ROMs that check CPU, COP0, COP1, exception and RSP behavior
against hardware results. They complement the game scenarios in
[`tools/regression`](../regression/README.md): a CP0 or interpreter regression
shows up here as a named failing test instead of a changed game end state.

`run_test_roms.py` runs each ROM in a fresh paused frontend session through the
regression runner's adapter path (power on, step a fixed number of frames,
capture, save the end state) and reads the verdict from the saved state with a
suite decoder. No screenshot comparison enters a gate. It is emulator-facing:
run it serially on a host with no other RetroArch process.

## Suites

| Suite | Source and pin | License | In this repository |
|---|---|---|---|
| `krom` | [PeterLemon/N64](https://github.com/PeterLemon/N64) `7085543e` | Unlicense; each ROM embeds Nintendo's CIC-6102 IPL3 | fetched by sha256, not committed |
| `krom_text` | [PeterLemon/N64](https://github.com/PeterLemon/N64) `7085543e`, the `CPUTest/` ROMs that only print values | as `krom` | ROMs and reference PNGs fetched by sha256, not committed; every test gating |
| `dillon` | [Dillonb/n64-tests](https://github.com/Dillonb/n64-tests) release `latest` (2024-10-13) | none declared; ROMs embed Nintendo's IPL3 | fetched by sha256, not committed |
| `systemtest` | [thelemmy/nemu64-test](https://github.com/thelemmy/nemu64-test) `9a8b9f7d` (n64-systemtest 3.0.0, base features) | MIT; libdragon's open-source IPL3 | built reproducibly from source, not committed |
| `systemtest_timing` | the same source, built once per feature set: `timing`, `cycle`, `cop0hazard` | as `systemtest` | built reproducibly from source, not committed; not gating |
| `krom_rdp` | [PeterLemon/N64](https://github.com/PeterLemon/N64) `7085543e` (44 ROMs from `f231f59f`), the `RDP/` tests with a reference picture | as `krom` | ROMs and reference PNGs fetched by sha256, not committed; 81 tests gating, the rest report only |
| `repeater64` | [HailToDodongo/repeater64](https://github.com/HailToDodongo/repeater64) release `v2` (`repeat64.z64`) | none declared for the repository (sources carry an MIT header); libdragon's open-source IPL3 | fetched by sha256, never redistributed; not gating |

[`test_roms.json`](test_roms.json) pins every ROM by sha256 and records each
suite's source, license and redistribution decision. ROMs stay local inputs,
like every ROM this repository uses.

How each suite reports, and what the decoder reads
([`decoders.py`](decoders.py)):

- `krom` draws 8x8 `PASS` (white on green) and `FAIL` (white on red) cells
  into a 32bpp framebuffer with the CPU. The decoder finds the cells in RDRAM
  at the VI origin and width, pixel-exact, and compares the PASS and FAIL
  counts with `reference_cells`: the cells decoded from the screenshot
  committed next to each ROM upstream. Counts rather than positions, because
  some screenshots sit a pixel or two off the framebuffer grid. Fewer PASS
  cells than the reference is an unfinished test, which fails.
- `krom_text` ROMs (`FPUCompare` for each compare condition, `COP1FullMode`,
  `LL_LLD_SC_SCD`) print register values with the CPU and judge few or none of
  them. The `krom_image` decoder (see `krom_rdp`) compares the whole screen
  with the reference picture.
- `dillon` leaves `r30 = -1` when every case passed and the 1-based failing
  case number otherwise; the decoder reads the saved GPR.
- `thar0` holds, for 30 instructions, a few thousand random operands and the
  results a console wrote, all 64 bits of each register. Upstream publishes
  data files; `build_thar0_roms.py` wraps each in a ROM that compares the
  results itself and answers in `r30` as Dillon's do. Those ROMs do not set up
  RDRAM, so they are for emulators only.
- `systemtest` prints `Running <test>...` before every test, a
  `Test '<test>' ... failed` message per failure and a final
  `Finished in ...s. Base: Failed F of N tests` through its debug output
  channel; a feature build names its own levels instead of `Base`
  (`Timing:`, `Cycle:`, `CP0-hazards:`, one line each). The suite's
  manifest entry sets `PARALLEL_N64_ISVIEWER=1`, which
  maps the IS-Viewer debug device (`mupen64plus-core/src/pi/is_viewer.h`) and
  logs each printed line as `isviewer: <line>`. The decoder reads the session
  log into a per-test pass/fail list; a run without the summary is incomplete
  and names the test it stopped in. Without IS-Viewer lines it falls back to
  scanning RDRAM for the summary and the failure messages left in heap memory
  (the on-screen console keeps only its first 10,000 characters).

- `krom_rdp` ROMs draw a picture with the RDP and check nothing themselves.
  The `krom_image` decoder reads the colour image the VI shows (origin,
  width, 16 or 32 bpp from `VI_STATUS`, rows from `VI_Y_SCALE` over a
  240-line NTSC field) out of RDRAM and compares every pixel exactly with the
  `.png` committed next to the ROM upstream. A 16-bit pixel is compared after
  expanding each 5-bit channel by bit replication, the form every 16-bit
  reference uses; alpha and coverage are not displayed and not compared. A
  reference that is a larger picture of the screen (640x480 or 2:1) is reduced
  only when each block is one colour; otherwise the run is an error. The
  references committed in 2014-2015 (`"duplicated_scanlines": true`) were
  taken with a screen grabber that repeats a few scanlines (upstream commit
  `e53fc60f` re-shot krom's CPU and RSP pictures for this reason, not the RDP
  ones), so for them the decoder first finds which framebuffer row each
  reference row shows (rows may repeat, never skip, at most 8 in all) and
  then compares pixels exactly. Those references cannot check a primitive's
  vertical extent to the row. Some of them also predate a later change to
  their ROM. For the 44 `Cycle1Texture…` ROMs that is the commit "Fix Combine
  Mode" (July 2017), so the manifest takes those ROMs from the commit before it
  (`commit` in the test's entry), to which their pictures belong. These 44 are
  also the only evidence, with the software reference, for what LOD_FRACTION is
  in 1-cycle mode: no document says it, and a console check would settle it
  ([issue log](../../docs/ISSUE_LOG.md#lod_fraction-in-1-cycle-mode-without-a-console-reference)).
  There is
  no tolerance: "never gate on image similarity" holds, and the suite reports
  only, because nobody has established whether those pictures come from a
  console or an emulator. It stays report-only until a hardware replay of the
  same RDP commands confirms each picture. `InternalPalette` is left out: its
  reference shows the decoded 8-bit palette image, not the 16-bit view the VI
  displays.
- `repeater64` is one ROM with a menu of demos, so each demo is its own test:
  the runner waits for the menu, presses D-Down until the cursor reaches the
  test's `menu_index` (the menu as booted is captured too, to confirm the
  order), presses A and runs the demo. "RDP Fill-Mode Triangles", "RDP 1-Cycle
  No-Sync" and "RDP Undefined Shade" compare their own framebuffer with
  reference dumps stored in the ROM (`src/rdpDumpTest.cpp`) and keep one
  mismatch count per test case; the decoder finds those 20 counts in RDRAM by
  the demo's case list and test region. After the last case the demo redraws
  case `testIdx` every frame and counts it again, so the end state can hold a
  partial count for that one case: the decoder names it `recounting_case`,
  and a recorded expectation must leave it out. "RDP Fill-Mode Syncs" and "RDP
  Test-Mode" show their result only on screen: their outcome is `captured`,
  the capture is kept for comparison with the release's hardware footage, and
  both are listed as known failures by design (a fill-colour sync hazard and
  span-buffer readback, neither of which the core models).

Not included: the krom `DMAAlignment` ROMs, `RDRAMTest` and `RSPXBUSRDP`,
which have no PASS/FAIL cells, and the two NTSC timing ROMs, which have no reference screenshot.

## Staging

```sh
tools/conformance/fetch_test_roms.py                 # krom and dillon, about 190 MB
tools/conformance/build_n64_systemtest.sh            # needs rustup; add --install-toolchain
tools/conformance/build_n64_systemtest.sh --variant systemtest.timing \
  --variant systemtest.cycle --variant systemtest.cop0hazard
tools/conformance/build_thar0_roms.py --dest assets/conformance-roms/thar0
```

The first two write to `assets/conformance-roms/<suite>/` (ignored by git);
pass `--dest DIR` to stage elsewhere. `krom_rdp` reference pictures are staged next
to their ROMs; a test whose ROM or reference is missing counts as not staged. A download or build whose sha256 differs from
the manifest is an error. The systemtest build pins its nightly toolchain and
nust64 version and remaps embedded source paths, so the ROM is identical on
any host. `--variant` builds another manifest entry, whose `build_features`
replace the default feature set.

`systemtest_timing` holds the tests n64-systemtest leaves out of its default
build because they need hardware-exact time: instruction and exception cycle
counts, cache-miss latencies, Count and Random stepping, RSP/RDP clocks
(`timing`), mid-instruction effects (`cycle`) and COP0 hazards
(`cop0hazard`). The core does not model these, so the suite is marked
`"gating": false`: its runs are measurements and never fail the gate, though
each is still compared with its sub-test expectation and reported (recorded
for every condition the files list; a condition a file does not list reports
"does not cover"). It is not part of
`--profile emu-conformance-roms`; run it with
`run_test_roms.py --rsp <rsp> --select suite=systemtest_timing`.

`krom_rdp` is in the profile but runs one condition by default
(`cached_interpreter`, and `parallel` RSP when the core has it): RDP output does
not depend on the CPU engine or the RSP. Who made its reference pictures is
not known, so the suite is report-only, except for the 81 tests marked
`"gating": true` in the manifest. Our renderer already matches those pictures
exactly (37 of them on RADV at 1x and anv at 1x and 4x, the 44 `Cycle1Texture…`
ones on RADV, anv and lavapipe at 1x), so they gate as a regression baseline. A
test's own `"gating"` flag overrides its suite's, and may only promote a test
out of a report-only suite. The other 8 report and never gate. Seven of them
are listed as known failures with a reason: three whose picture cannot be right
for the ROM, and four where a software reference renderer agrees with this core.
The eighth, `RDPTex0And1`, matches its picture. `repeater64` is not
part of the profile; run it with `--select suite=repeater64`. The `timing` build gets
45,000 frames (about 10 minutes headless): on this core "Compare (signalling
2)" sets Compare behind Count for its small offsets and waits a full Count
wrap, about 5,400 frames, for each.

## Running

```sh
EMU_CONFORMANCE_ROMS=assets/conformance-roms \
RETROARCH_BIN=... RETROARCH_BASE_CONFIG=... RETROARCH_EXTRA_APPEND_CONFIG=... \
EMU_CONFORMANCE_RUNTIME_CLASS=linux-radv-headless-vk-1x \
  ./run-tests.sh --profile emu-conformance-roms
```

The profile rebuilds the live core and runs `emu.conformance.test_roms_krom`,
`_krom_text`, `_dillon` and `_systemtest`, each in every condition (and `_krom_rdp` in one, see above): the three CPU engines
(`cached_interpreter`, `pure_interpreter`, `block_jit`, each named, never the core's
default; `dynamic_recompiler` exists only in AArch64 builds and must be asked for) times the RSPs the core contains (`cxd4` always, and `parallel` in the default
x86-64 Linux build; a `HAVE_PARALLEL_RSP=0` build runs the `cxd4` conditions
only). `EMU_CONFORMANCE_CPUCORES` and
`EMU_CONFORMANCE_RSPS` narrow them, and `EMU_CONFORMANCE_PART=1/3` runs every
third ROM, so that three hosts share a suite; `EMU_CONFORMANCE_GATING_ONLY=1`
leaves out the ROMs whose failure is only reported. A suite with no staged ROM skips; a
partially staged suite fails after running what is staged. When the block JIT
and the pure interpreter both ran, the suite also fails on any unexplained
difference between them (see [Engine parity](#engine-parity)). Reports go to
`artifacts/conformance-roms/<suite>-<time>/<rsp>/<engine>/`.

One condition directly:

```sh
tools/conformance/run_test_roms.py --roms assets/conformance-roms \
  --core paralleish_libretro.so --retroarch-bin "$RETROARCH_BIN" \
  --base-config "$RETROARCH_BASE_CONFIG" --runtime-class linux-radv-headless-vk-1x \
  --cpucore cached_interpreter --rsp cxd4 --select suite=krom --out artifacts/conformance-roms/krom-cached
```

`--select` takes an id glob or `suite=a,b`. `--cpucore` is required: a run
names its engine and never follows the core's default. A condition is written
`<engine>/<rsp>` (`cached_interpreter/cxd4`). Each session sets
`PARALLEL_N64_CPUCORE_OVERRIDE` and `PARALLEL_N64_RSPPLUGIN_OVERRIDE`; the
runner declares them on top of the option profile (`--option-profile`,
default `shipped`: every other option at the core's default, so 1x; see
`tools/regression/option_profiles.json`) and writes that set into the
session's core options. Every record states `cpucore`, `rsp`, `condition` and
`option_profile`, and a session whose core log shows other options than
declared fails as `wrong-options` (the `options` gate,
`tools/regression/option_profiles.py`). Before option profiles the adapter
pinned 4x and native texture rectangles for every session whatever the
runtime class said; `--option-profile enhanced-4x+pinned-defaults` reproduces
that. The engine is checked against the core
log's `Starting R4300 emulator:` line. The RSP is checked four ways: `--rsp`
is required; a session whose core log's `Starting RSP:` line names another RSP
(`CXD4` or `paraLLEl-RSP`) fails as `wrong-rsp` (cores older than that line log
nothing, and then only the other checks apply); the runner refuses an RSP whose entry
points the core binary lacks (a core without paraLLEl-RSP would otherwise run
CXD4 silently) and an `--extra-append-config` whose `core_options_path`
selects another RSP; and a session whose launch-time core options name another
RSP fails as `wrong-rsp`. Records also carry the core's embedded version and
build commit (`core_version`, `core_build_commit`).

`--accurate-timing` (N64 speed) runs every session with the core option
`parallel-n64-accurate-timing` on (PI, SI and VI device time with the RSP time slice and
its stall timing, ADR-0026's 2026-12-16 amendment, RDP time,
[RDP_TIME.md](../../docs/RDP_TIME.md), and the CPU cost model,
[CPU_TIMING_INSTRUMENT.md](../../docs/CPU_TIMING_INSTRUMENT.md)). That is a condition of
its own, `<engine>/<rsp>/accurate-timing`, with its own expectations; the
default-timing condition keeps the two-part form. Records state
`accurate_timing`, and the timing is checked like the RSP: a session whose
core log lacks the option's `Accurate timing (core option): members` line
under `--accurate-timing`, or has it without, fails as `wrong-timing`, as
does one whose launch-time core options disagree, and the runner refuses an
`--extra-append-config` whose `core_options_path` sets the option otherwise.
The cached interpreter does not charge the CPU cost model, so the core runs the
block JIT in its place there: that condition fails as `wrong-engine`.
An inherited `PARALLEL_N64_ACCURATE_TIMING_OVERRIDE` never reaches a session.

## Without a frontend

For work on the CPU, `headless_roms.py` runs the `krom`, `krom_text`, `dillon`,
`systemtest` and `systemtest_timing` ROMs on the unit tests' CPU harness: the
core's CPU, RSPs and devices, with the renderer's command ingest and nothing
behind it. n64-systemtest takes a few seconds per engine there.

```sh
cmake --build build/ctest --target emu_run_test_rom
tools/conformance/headless_roms.py --roms assets/conformance-roms --out artifacts/headless-roms
```

It runs the three engines with CXD4 at both timings, the cached interpreter at
the default one only (`--conditions` takes other `<engine>/<rsp>/<timing>`
patterns), compares every record with the
manifest and the sub-test expectations, and lists where an engine differs from
the pure interpreter. `krom.RDPTestCPU` and `krom.RDPTestRSP` need drawn pixels
and are left out. It is a tool, not a gate: it runs neither the shipped core nor
the frontend, so expectations are recorded from `run_test_roms.py`.

## Engine parity

The pure interpreter is the exactness reference. The block JIT is held to it:
in every condition its result must equal the pure interpreter's in the same RSP
and timing (the same verdict and decoded evidence; for a sub-test ROM, the same status and
failure messages for every sub-test). The dynamic recompiler and the cached
interpreter are not held to it: where the pure interpreter and the block JIT
agree and the recompiler does not, that is the recompiler's inexactness.

```sh
tools/conformance/engine_parity.py check artifacts/conformance-roms/systemtest-*/*/*/results.jsonl
```

compares the records of one core and names every difference:

```
systemtest.base [block_jit/cxd4 vs pure_interpreter/cxd4]: 'COP1: SQRT.D': fail, reference pass (2 x '...')
```

A difference blocks until it is explained in
[`engine_parity.json`](engine_parity.json): an entry names the test, the
block JIT conditions it covers, optionally the sub-tests, and a diagnosis.
The rule applies to recorded expectations too: `expectations.py update`
refuses to record a block JIT condition whose expected failures differ from
the pure interpreter's in the same RSP and timing, unless explained.

## Outcomes

| Outcome | Meaning | Exit |
|---|---|---|
| `pass` | the suite's pass evidence was found | 0 |
| `fail` | failing evidence, an unfinished test, a crash or hang, the wrong engine, RSP or timing, or a gating sub-test difference | 1 |
| `known-fail` | a failure `known_failures` lists for this condition, or exactly the expected sub-test failures | 0 |
| `fixed` | a listed known failure now passes; remove its entry | 4 (stale) |
| `improved` | an expected sub-test failure now passes; update the expectation | 4 (stale) |
| `message-changed` | expected sub-test failures fail with other messages; update the expectation | 4 (stale) |
| `reported` | a test or suite marked `"gating": false` ran to its end with a result that is not the expected one; a crash, an unfinished test or a wrong engine, RSP, timing or option is a `fail` there too | 0 |
| `captured` | the ROM shows its result only on screen; the bundle and its capture are kept for a person to judge | 0 |
| skipped | the ROM is not staged | 77 if nothing ran; never a pass |

Exit 4 means nothing gating failed but a gating suite's expectation no longer
matches; the ctest wrapper fails with "stale" until it is updated, so
expectations cannot rot. A `"gating": false` suite gets the same comparison
and report; its results do not change the exit status, only a run that has none does.

A `known_failures` entry is a whole-ROM waiver. It names the test, the
conditions it covers as `<engine>/<rsp>` patterns (`"*"` for all,
`"*/parallel"`, `"cached_interpreter/*"`), which match on either timing, or
`<engine>/<rsp>/<timing>` patterns (`"*/*/accurate-timing"`, `"*/*/default"`)
for one, and a diagnosis. `cause` says what
is at fault when the repository's evidence establishes it: `reference` (the
ROM's reference is wrong and the ROM is never expected to pass, e.g. krom's
EverDrive64 Status value) or `emulator` (a core defect expected to be fixed);
without `cause` the fault is not established. `cells` lists the positions of
the FAIL cells a krom ROM is known to draw: any other set, or a cell of the
reference that was not drawn, is a new failure, which a waiver for the whole ROM would hide. `observed`
does the same for a ROM compared as a picture: values of the record (`differing_pixels`,
`difference_box`) that must be the listed ones. Sub-test ROMs never take a
whole-ROM waiver. Passing and known-failing bundles are deleted; failing
bundles keep the capture, end state and logs.

## Sub-test expectations

A ROM whose decoder lists every sub-test it ran (`systemtest` with the
IS-Viewer log; `decoders.SUBTEST_DECODERS`) is gated per sub-test against
[`expectations/<test id>.json`](expectations/), managed by
[`expectations.py`](expectations.py). A file holds the conditions it covers,
an update history (date, reason, core commit, the runs it came from) and one
line per sub-test, sorted by name; a name the ROM runs twice gets ` #2`. A
sub-test expected to fail carries `fail` groups: the conditions it fails in
(`"*"` for all the file covers), the number of failure messages, a digest of
their full text and an excerpt. Conditions with the same result share a
group, so the 284 failures shared by all six conditions are written once and
only the differences (e.g. `Wired OOB/Random`, which fails on both
interpreters with paraLLEl-RSP only) name conditions.

The files also cover accurate-timing conditions. `systemtest.base` has them for
every engine but the cached interpreter: there `RSP running in parallel to the CPU` passes, which fails on
the default timing, and so gates. The cartridge write-then-read sequences and
`cart: Read8`, `Read16` and `Read32` pass on either timing. The recompiler, which
only AArch64 builds have, has not been recorded since: its default conditions
still list these 15 as failures, its accurate ones three of them. The
timing, cycle and cop0hazard files have
`dynamic_recompiler/parallel/accurate-timing`, where three Random sub-tests
that fail on either timing fail with other values. Nothing that passes on the
default timing fails there.

Each run is compared with its condition's expectation, and every difference
is named with the sub-test, the condition and the message:

```
systemtest.base [pure_interpreter/cxd4]: REGRESSED 'Wired OOB/Random': failed: If WIRED>31, RANDOM can be [0..63]. ...
systemtest.base [pure_interpreter/parallel]: IMPROVED 'Wired OOB/Random' now passes (expected: failed: ...)
systemtest.base [dynamic_recompiler/cxd4]: MESSAGE CHANGED 'COP1: SQRT.D': was 29 x '...', now 27 x '...'
systemtest.base [dynamic_recompiler/cxd4]: VANISHED 'MULT'
systemtest.base [dynamic_recompiler/cxd4]: summary not reached (incomplete: stopped in 'RSP BREAK' ...)
```

`REGRESSED` (fails, not expected to), `APPEARED` and `VANISHED` (the sub-test
list changed), a summary not reached, a record without engine or RSP, and a
condition the file does not cover all fail the run. `IMPROVED` and
`MESSAGE CHANGED` are stale (exit 4). The same comparison runs offline over
stored records: `tools/conformance/expectations.py check OUT/*/*/results.jsonl`.

Updating rewrites expectations from complete run records (one per condition)
and refuses without a reason that names the commit(s) justifying it:

```sh
tools/conformance/expectations.py update \
  --reason "Wired OOB/Random passes on the interpreters after 0123abcd (Random countdown phase)" \
  artifacts/conformance-roms/systemtest-*/*/*/results.jsonl
```

The reason, the date and the core's build commit (from the records, or
`--core-commit` for records that predate it) are appended to the file's
history. Conditions the records do not cover are kept while the sub-test list
is unchanged; review the diff, one line per changed sub-test, before
committing.

## Updating a pin

Change the commit or URL in the suite's `fetch` entry, stage the new files,
and replace each test's `sha256`. For `krom`, regenerate `reference_cells`
by running `decoders.find_krom_cells` over the reference screenshot's RGBA
bytes. Re-run every condition, update `known_failures` with diagnoses and
re-record the sub-test expectations with a reason.

Waivers may include `"counts": {"pass": N, "fail": M}` to pin observed
framebuffer cell counts. Different counts fail; session errors, hangs, and
wrong engines or RSPs always fail. `--record-waiver-counts` writes observed counts for
waived ROMs to `OUT/waiver-counts.json` for review, without editing the manifest.
