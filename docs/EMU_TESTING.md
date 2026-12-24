# Emulator Test Profiles

Use `./run-tests.sh --profile <name>`. The script configures and
incrementally builds `build/ctest` unless another build directory is
provided.

## Prerequisites

- CMake 3.16 or newer and `make`.
- A C and C++ compiler.
- zlib development libraries; the Vulkan core and texture-replacement
  provider test link `z`. No OpenGL development library is required.
- `python3` on `PATH` with Pillow. `tools/hires_pack_materialize_package.py`
  imports `PIL`, and the `hts2phrb` support tests in `emu-required` fail
  without it.

## Profiles

- `emu-harness`: fake-frontend adapter load, lifecycle and configuration tests.
  These exercise harness behavior separately from the required product gate.
- `emu-required`: display-free unit, support, and static conformance checks.
  This is the required change gate.
- `emu-runtime-conformance`: lavapipe smoke. It enables runtime opt-in and rebuilds the live core.
- `emu-conformance-roms`: public CPU, COP0, COP1, exception and RSP test
  ROMs on each CPU engine ([Conformance Test ROMs](#conformance-test-roms)).
  It enables runtime opt-in and rebuilds the live core.
- `emu-conformance`: every conformance test, including opt-in lanes.
- `emu-tsan`: ThreadSanitizer coverage for the command ring and worker
  thread. It leaves with status 77 where ThreadSanitizer does not work.
- `emu-heavy`: the heavy tier alone ([Heavy Tier](#heavy-tier)).
- `all`: the full registry; runtime tests skip unless explicitly
  enabled.

ctest counts a test that skips itself, for example without a Vulkan driver, as
passed. `--no-skips` makes the run fail instead; CI uses it everywhere.

Useful forms:

```sh
./run-tests.sh -R 'emu.unit.<name>'
./run-tests.sh --clean --profile emu-required
./run-tests.sh --list --profile emu-required
```

## Required Gate

The required profile covers:

- renderer-policy and data-structure unit tests;
- converter and scenario runner contracts;
- GlideN64 oracle guardrails;
- static VI and RDP conformance checks;
- conformance-ROM decoder, manifest and runner contracts.

It does not launch an emulator or prove runtime rendering.

## Heavy Tier

Tests labelled `heavy` (ctest `LABELS heavy`) need more memory than the
4 GB the default suite runs under: today the 8x cases of the lavapipe
renderer tests, where one 8x renderer holds several GB of tile buffers.
Every profile except `emu-heavy` leaves them out and names each one on a
`[tests] heavy-skipped=N: NAME...` line, before the run and again under
ctest's summary, so a skip never reads as a pass. `emu-heavy` runs only the
heavy tier, in a job of its own under a larger memory cap; CI has one. Register a test in
the tier only when it cannot fit the default cap, and give it a test entry
of its own so the rest of its coverage stays in the default suite.

## Runtime Qualification

Use the [scenario runner pre-merge lanes](../tools/regression/README.md).
Hi-res qualification requires loaded entries and served replacement hits.
The optional `emu-runtime-conformance` profile retains only the lavapipe smoke.
Runtime tests require explicit local inputs and exclusive host runtime access.

## Conformance Test ROMs

`emu.conformance.test_roms_krom`, `_krom_text`, `_dillon` and `_systemtest` run pinned public
test ROMs ([tools/conformance](../tools/conformance/README.md)) in every
condition, a CPU engine (block JIT, cached or pure
interpreter) times an RSP (`cxd4` and `parallel`; `cxd4` only in a `HAVE_PARALLEL_RSP=0` or
non-x86-64 build, which lacks paraLLEl-RSP), and read each
verdict from the saved end state: PASS/FAIL cells in the framebuffer, a result
register, or the suite's printed output. ROMs are fetched or built by sha256
into `assets/conformance-roms/`; none is tracked. Every record states its
engine and RSP. Whole-ROM failures the manifest lists for a condition, with a
diagnosis, are reported without gating; anything else fails, including a
crash, a hang or a session on the wrong engine or RSP.

n64-systemtest is gated per sub-test against
`tools/conformance/expectations/<test>.json`: the sub-tests expected to fail
in each condition, with a digest of their messages. A sub-test that starts
failing, appears or vanishes, or a run that does not reach the summary, fails
and is reported as `systemtest.base [<engine>/<rsp>]: REGRESSED '<sub-test>':
<message>`. An expected failure that passes or fails differently is stale: the
run exits 4 and the wrapper fails until the expectation is re-recorded with
`tools/conformance/expectations.py update --reason "<why, naming commits>"
<results.jsonl>...`, which stores the reason, date and core commit.

```sh
tools/conformance/fetch_test_roms.py
EMU_CONFORMANCE_RUNTIME_CLASS=<class> RETROARCH_BIN=... RETROARCH_BASE_CONFIG=... \
  ./run-tests.sh --profile emu-conformance-roms
```

## Runtime Constraints

- Run at 4x internal scale.
- Run one emulator-facing test at a time.
- Do not launch while another RetroArch process owns the runtime path.
- Keep save data and evidence bundle-local.
- Prefer hi-res-on for normal renderer validation; use feature-off for the
  protected baseline and explicit controls.

## Triage

1. Re-run the narrow failing test with `./run-tests.sh -R '<name>'`.
2. For runtime failures, inspect the validation summary, RetroArch log, and
   hi-res evidence before re-running.
3. Reproduce fuzz failures with the logged `EMU_FUZZ_SEED`.
