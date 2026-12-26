# Regression Scenario Runner

`run_scenarios.py` runs a matrix of portable scenarios
([format](SCENARIO_SCHEMA.md)) through
[`retroarch_interactive_session.sh`](../adapters/retroarch_interactive_session.sh)
and gates each run. It is emulator-facing: run it serially on a host with no
other RetroArch process. It needs only Python 3's standard library.

## Usage

```sh
tools/regression/run_scenarios.py \
  --scenarios "$CORPUS/scenarios" --blobs "$CORPUS/blobs" \
  --core "$CORE_PATH" --retroarch-bin "$RETROARCH_BIN" \
  --base-config "$RETROARCH_BASE_CONFIG" \
  --extra-append-config "$CAPTURE_PROFILE" \
  --runtime-class linux-radv-headless-vk-4x --mode off \
  --option-profile enhanced-4x+pinned-defaults \
  --expectations "$CORPUS/expectations" \
  --select tier=pre-merge --select lanes=pre-merge:off --out artifacts/regression/pre-merge-off
```

- `--option-profile NAME[+NAME...]` names what the run sets
  ([option profiles](#option-profiles-and-the-options-gate)); the default is
  `shipped`. `--mode on` needs a profile that enables hi-res (`hires-gating`
  for gating runs, `hires-shipped` for the shipped-config arm).
- `--mode on` takes either `--pack PATH` (one `.phrb` package for every game) or
  `--pack-map JSON` (`{"<rom sha256>": "/path/package.phrb"}`), which gives each
  game its own pack in one run. Scenarios of games without a mapped pack are
  listed and not run. Each record carries the pack it used; when an on-mode
  expectation names another pack, the `pack` gate is `review`.
- A scenario whose `modes` omits the run's mode (for example `["off"]` where
  the game's pack replaces nothing in that section) is listed and not run.
- `--extra-append-config PATH` loads after the adapter's generated settings;
  use it for the capture profile (output size, GPU screenshots). Settings
  placed only in the base config are overridden by the generated ones.
- ROMs resolve from `--rom PATH` (one ROM, sha checked), `--rom-map JSON`
  (`{"<rom sha256>": "/path"}`) or `<blobs>/roms/<sha>.*`.
- State and savefile blobs may be raw or gzip-compressed (`<sha>.state.gz`,
  `<sha>.srm.gz`); a compressed blob is decompressed per scenario into a
  temporary stage directory and must hash to its name
  ([blob store](SCENARIO_SCHEMA.md#blob-store)).
- A pinned `start.savefile_sha256` is validated and passed to the adapter for
  both state and power-on starts. Missing or corrupt savefiles
  fail before launch; a pinned save never falls back to an empty one.
- `--select` takes an id glob or `tag=value[,value]`; repeated filters must
  all match. `--select tier=pre-merge --select lanes=pre-merge:off` selects
  the pre-merge off lane. An empty selection, including one emptied by mode
  or pack filtering, exits 2. A nonempty selection already complete under
  `--resume` still succeeds.
- `--step-chunk N` (default 120) bounds every `STEP_FRAME`; steps also split
  at checkpoint frames.
- `--transport direct` (the default) writes inputs, steps, status queries and
  RAM reads straight to the session FIFO and reads their replies from the
  frontend log, under the adapter's bundle send lock and step-target file. It
  also turns frontend audio sync off and shortens the adapter's remaining
  wait polls (`RETROARCH_SESSION_POLL_SECONDS=0.02`). The frontend receives
  the same program, so results are the same; each record carries its
  `transport`, which is not part of the condition. `--transport adapter`
  starts one adapter process per command, as before. Starts, loads, captures,
  saves and stops go through the adapter in both.
- `--ttl SEC` overrides the per-session TTL, which otherwise scales with the
  program length.
- `--resume` skips scenarios that already have a record for this condition in
  `--out`.
- `--rdp-coverage` has the core count the RDP features each session uses
  into `<bundle>/rdp-coverage.json` (`PARALLEL_RDP_COVERAGE`), with a snapshot
  every `--rdp-coverage-interval` frames (default 600) so a forced stop
  leaves counts. It changes no output and is not part of the condition, so
  `--resume` skips scenarios recorded without it.
  [`rdp_coverage.py`](rdp_coverage.py) turns run directories into
  per-scenario coverage lines and a summary
  ([counters](../../docs/RDP_COVERAGE.md)).
- `--accurate-timing` runs every session with the core's accurate-timing
  option on: it appends the `accurate-timing` option profile, which writes
  `parallel-n64-accurate-timing = "enabled"` into the session's options file
  (naming the profile in `--option-profile` does the same). It moves machine
  state, so it is a condition of its own,
  `<mode>:<runtime class>:accurate-timing`, last in the name, with its own
  goldens and bundles. Its `accurate_timing` gate fails a row whose core log
  lacks the option's line, and the `options` gate checks the core applied
  the option. An inherited `PARALLEL_N64_ACCURATE_TIMING_OVERRIDE` is
  stripped, and `--env` refuses it.
- With a network-mounted `--out`, pass `--local-bundles DIR` on a local
  filesystem. The runner keeps the FIFO, logs and other live artifacts there.
  After each frontend exits, it publishes the bundle to `--out` and appends
  its result. If publishing fails, the runner reports the retained local
  directory and exits 2. Keep runtime inputs such as the ROM, core and any
  hi-res pack local as well if the session must survive a network interruption.
- `--record-expectations` writes observed values to
  `<out>/expectations/<id>.expect.json` for review; it never edits scenario
  files and skips runs that were not clean.
- `RETROARCH_VIDEO_CONTEXT_DRIVER` and other adapter environment variables
  pass through unchanged. Declare a distinct runtime class for each backend,
  presentation mode and host profile.

Output in `--out`:

- `results.jsonl` — one [result record](SCENARIO_SCHEMA.md#result-record) per run;
- `report.md` — summary, failures, review queue with capture paths, log flags
  and stepping FPS;
- `bundles/<id>__<mode>__<runtime-class>/` — the adapter bundle: logs,
  captures, states and `logs/regression.adapter.log` (every adapter call and
  its reply).

Exit status: 0 when no gate failed (review items allowed), 1 when any gate
failed, 2 for invalid scenarios, an empty selection or a busy host.

## Per-scenario sequence

1. `start --start-paused` in a fresh process, with the start state staged as
   `ParaLLEish/<content basename>.state1` and the `.srm` passed as the
   savefile source.
2. State starts: step one bootstrap frame, then `load-slot --paused`, which
   waits for `WAIT_LOAD_STATE DONE` and checks the load log
   ([IL-19](../../docs/ISSUE_LOG.md#il-19-complete-load-slot-with-wait_load_state)).
3. Send the program. Each `STEP_FRAME` is followed by `GET_STATUS` polling
   until the session is `PAUSED` at exactly the expected frame. A step past
   the frame fails the run in either transport.
4. At checkpoints, read RAM cues with `READ_CORE_MEMORY` and capture.
5. Save slot 2 and hash the unwrapped M64+SAVE body
   (`tools/savestate_bridge.unwrap`).
6. `stop`, then find processes whose command line names the bundle. Survivors
   are terminated and recorded as `orphan-reaped`; if one cannot be reaped the
   run stops. The adapter's TTL watchdog, the pid in
   `BUNDLE/session.watchdog.pid`, and its children are terminated quietly and
   not counted, so a wrapper `--adapter` needs no longer `--orphan-grace`.

## Tiers

Tiers and lanes are scenario tags. Select both, for example
`--select tier=pre-merge --select lanes=pre-merge:off`.

| Tier | Intended use |
|---|---|
| `pre-merge` | every core change; conditional renderer add-on lanes |
| `pre-deploy` | rollout qualification |
| `weekly` | full retained suite and rotating determinism repeats |

The corpus owns membership. Investigation lanes have the `investigation:`
prefix, so lane-only suite selection also excludes them. For example,
`investigation:off` selects DKR diagnostics. Successful requalification restores
the policy's suite lanes.

Pre-deploy also requires the two OoT on==off probes in the separate
`investigation:probes_on_invariant` lane. Run this step alongside the regular
pre-deploy and showcase lanes, using the same core and runtime for both modes.
`PACK_MAP` is the existing corpus pack map, not the showcase A126 map. Both runs
select exactly two probes; adding `tier=pre-deploy` would incorrectly exclude
them and exit 2.

```bash
common=(--scenarios "$CORPUS/scenarios" --blobs "$CORPUS/blobs"
  --core "$CORE_PATH" --retroarch-bin "$RETROARCH_BIN"
  --base-config "$RETROARCH_BASE_CONFIG" --extra-append-config "$CAPTURE_PROFILE"
  --runtime-class "$RUNTIME_CLASS" --select lanes=investigation:probes_on_invariant)
tools/regression/run_scenarios.py "${common[@]}" --mode off \
  --out artifacts/regression/pre-deploy-probes-off
tools/regression/run_scenarios.py "${common[@]}" --mode on --pack-map "$PACK_MAP" \
  --out artifacts/regression/pre-deploy-probes-on
tools/regression/compare_modes.py artifacts/regression/pre-deploy-probes-off \
  artifacts/regression/pre-deploy-probes-on --strict-rdram
```

Require clean loads/exits and a passing strict comparison. These investigation
probes have no goldens; the procedure does not record them.

Run each mode as its own invocation and output directory. Every on lane must
be paired with the same core's off run and pass
`compare_modes.py OFF ON --strict-rdram` before being counted as qualified.
Until their first goldens land, new showcase lanes gate only exit, load and
hi-res presence in the runner; their authored cue assertions require the
separate qualification checks. They are not yet pre-deploy golden coverage.

## Gate policy

| Gate | off | on |
|---|---|---|
| `exit` — exit class is `clean` | fail | fail |
| `load` — paused load succeeded | fail | fail |
| `liveness` — no static tail where the reference changes; no newly uniform-black checkpoint | fail | fail |
| `ram@F:name` — RAM cue equals expectation | fail | fail |
| `capture@F` — PNG sha equals expectation | fail ([ADR-0002](../../docs/adr/0002-protected-feature-off-property.md)) | fail; review with `--renderer-change` ([ADR-0004](../../docs/adr/0004-hires-on-validation-methodology.md)) |
| `end_state` — end-state body sha | fail | fail ([ADR-0020](../../docs/adr/0020-replacement-stays-out-of-rdram.md)) |
| `pack` — the run's pack is the one the on-mode expectation was recorded with | — | review |
| `hires.provider` — summary has `provider=on`, no cache load failure | — | fail |
| `hires.entries`, `hires.served` (load-time, draw-time or Jabo hits) — at least one; `served` skips a session with no texture lookups | — | fail |
| `hires.inert` — no `provider=on` summary | fail | — |
| `hires.residency` — computed resident bytes within budget | — | fail |

- End-state and RAM-cue gates follow
  [ADR-0019](../../docs/adr/0019-deterministic-emulation-state-gates.md):
  exact feature-off, and a scenario built from a recording gates only after it
  reproduces that recording on the recording core.
- Missing expectations make a gate `skip`, not `pass`. Liveness compares capture
  hashes in either mode and records `uniform_black` at captured checkpoints.
  Older expectations without that flag cannot gate newly black checkpoints;
  they can still detect a static tail from their capture sequence.
- Corpus on-mode imports omit end-state goldens. Every on lane must instead run
  `compare_modes.py OFF_RUN ON_RUN --strict-rdram` against the same core's off
  lane; RAM cues, liveness and capture review remain in the runner.
- Capture digests gate both modes. A changed hi-res-on capture fails unless
  `--renderer-change` declares expected output changes; presence gates
  are class-level semantics, not counts (ADR-0004,
  [ADR-0016](../../docs/adr/0016-test-surface-trim.md)).
- No image-similarity metric or GlideN64 output enters any gate
  ([ADR-0005](../../docs/adr/0005-gliden64-oracle-policy.md)).
- `hires.served` sums the keying summary's `hits` (texture-load lookups),
  `compat_draw_hits` (recorded as `draw_hits`; draw-time re-key) and the Jabo
  summary's `hits`. Each counts a resident replacement bound to a tile.
  Residency `uploads` count admissions and are not served evidence.
- The hi-res summary is read from the bundle's RetroArch log; the last
  `Hi-res keying summary` line wins. The runner sets
  `PARALLEL_RDP_HIRES_SUMMARY_INTERVAL_FRAMES` in on mode so a core that
  emits periodic summaries leaves evidence even when shutdown is forced; cores
  without it log only at shutdown.
- On-mode runs pin `PARALLEL_RDP_HIRES_GPU_BUDGET_MB=8192`.
  Use `--hires-budget-mb N` for an explicit positive budget in MiB (e.g. 64 or
  256 for pressure runs). The selected budget is recorded as `hires_budget_mb`;
  non-default budgets append `:hires-budget-Nmb` to the condition and
  `__hires-budget-Nmb` to the bundle name, keeping resume and evidence separate.
  The last residency summary is stored in `hires.residency`; timing fields are
  diagnostic only. Frontend notifications are disabled in the appended capture
  config, since Vulkan viewport screenshots can include them.
- Every run, in either mode, pins `PARALLEL_RDP_HIRES_LOAD=sync`: a replacement
  is resident at the draw that first uses it, so a capture does not depend on
  how fast the loader's worker ran
  ([ADR-0029](../../docs/adr/0029-presented-pass-work-never-stalls-the-frame.md)).
  The core's own default is `async`, so the pin is what keeps lanes
  deterministic; an inherited value never reaches the session. Each record
  keeps `hires_load` (`requested`, and `core`: the `mode=` of the core's
  residency summary), and in on mode the `hires.load_policy` gate fails a
  session whose core ran another policy than the one requested (skipped for
  cores that report none).
  `--env PARALLEL_RDP_HIRES_LOAD=async` runs the other wait policy as its own
  condition. Its RAM and state comparisons gate as usual, because replacement
  loading never reaches emulated state. Its captures can legitimately show the
  game's texture where a replacement was still loading, and its hit counts
  include replacements that were, so never record expectations from an async
  run; pass `--renderer-change` to review its capture differences instead of
  failing on them.
- On-mode runs pin `PARALLEL_RDP_FORCE_SYNC_SHADER=1`: every draw waits for
  its specialized rasterizer pipeline. Without the pin a draw uses the generic
  variant until the pipeline worker has compiled the specialized one
  ([ADR-0029](../../docs/adr/0029-presented-pass-work-never-stalls-the-frame.md)
  decision 6), so which variant shaded a replaced draw in an early frame would
  depend on that worker's speed. `--env PARALLEL_RDP_FORCE_SYNC_SHADER=0` runs
  the path a player gets as its own condition; never record expectations from
  it, and pass `--renderer-change` to review its capture differences.
- Sessions stay paused and advance only by explicit frame steps
  ([ADR-0009](../../docs/adr/0009-interactive-adapter-and-deterministic-play.md)).
  Each bundle records its inputs and logs
  ([ADR-0008](../../docs/adr/0008-fixture-and-evidence-authority.md)).
- Log flags (`hires-cache-load-failed`, `state-load-failed`,
  `uniform-black-capture`, `quit-timeout`, `stop-failed`, `ttl-expired`,
  `orphan-reaped`, `hires-summary-missing`, `renderer-failure`) are reported
  for triage; gates decide the outcome.
- A session whose log shows a renderer failure (a pipeline or shader that
  failed to compile, dropped draws or dispatches, a lost device) rendered less
  than its content asked for. Its exit class is `renderer-failure` unless it
  had already failed another way, so its exit gate fails and no expectation is
  recorded from it. The patterns (`RENDERER_FAILURES` in `run_scenarios.py`)
  cite the renderer source lines that print each message; the runner contract
  fails when a cited line no longer prints it.

Expectations are evidence for one runtime class. Re-record them only with a
justification, and keep bundles under the
[retention policy](../../docs/EVIDENCE_RETENTION.md).

## Hi-res presentation-only check

`compare_modes.py OFF_RUN ON_RUN` compares an off-mode and an on-mode run of the
same scenarios. Every savestate byte outside RDRAM and every checkpoint RAM cue
must match; RDRAM differences are listed by address range. The native pass
renders without replacements at every upscale factor
([ADR-0020](../../docs/adr/0020-replacement-stays-out-of-rdram.md); at 1x a
separate presented pass is added while a pack is loaded), so RDRAM should match
too: pass `--strict-rdram` to fail on any RDRAM difference. With a core older
than the 1x presented pass, replacement changes the framebuffer and depth-buffer
contents written back, and those ranges are expected.


An `end_state` or `end_savefile` gate that fails against an expectation
recorded on another core (its `core_sha256` is not the running core) carries
`core_mismatch` in the result and says "expectation recorded on core X, run
on core Y: re-record or justify". When every failing gate is of that kind the
outcome is `other-core`, listed in the report's own section, not under
failures: state bytes are exact only on the recording core (ADR-0019), so the
expectation is stale rather than evidence of a regression. The run still exits
1 until the expectation is re-recorded with `--record-expectations` or
justified.

Runs with no comparison expectations have outcome `no-coverage`. With
`--expectations`, they fail the invocation unless `--allow-missing-expectations`
is given. A clean settle replay with `source.kind` equal to `play-finding`
and no applicable expectation is diagnostic and keeps its `no-coverage`
outcome without failing the invocation. At-flag replays still require coverage.
`--record-expectations` only records runs without failed gates.
Inherited `PARALLEL_RDP_*`, `RDP_*`, and `PARALLEL_N64_CPUCORE_OVERRIDE` variables
are stripped. Repeat `--env NAME=VALUE` for explicit overrides; these are recorded,
declared, and included in the condition identity. Loading is always synchronous:
the runner sets `PARALLEL_RDP_HIRES_LOAD=sync` in every session and declares it
as its own axis, whatever the profile (an explicit `--env` value replaces it and
is its own condition).
`--env PARALLEL_RDP_HIRES_DUMP_OVERRIDE=enabled` turns on the core's texture
dump (ADR-0038) and `--env PARALLEL_RDP_HIRES_DUMP_PATH=DIR` names its
directory; without the path the files land in the bundle's system directory.

The renderer scale is requested explicitly: `--upscaling Nx`, an
`--env PARALLEL_RDP_UPSCALING_OVERRIDE=Nx`, the runtime class's `-Nx` suffix
and the option profile's scale must agree; with none of them the run is 1x,
the shipped default. An inherited `PARALLEL_RDP_UPSCALING_OVERRIDE` that
disagrees refuses the run instead of being dropped. The scale reaches the core
through the session's options file, and the runner records
`upscaling.requested` and `upscaling.core`, the scale in the core's
`Using Nx upscaling!` log line (a log with the renderer's init line and no
scale line is 1x, as cores before that line logged nothing at 1x). The
`upscaling` gate fails the row when the two differ or the core reported none.
The line carries the scale the renderer uses, so a run whose factor the
renderer lowered to fit the device's limits fails the gate.

## Option profiles and the options gate

Lanes run what ships unless they declare otherwise. Two shipped defaults
depend on the machine, the scale (picked by GPU) and hi-res replacement (on
when a pack is installed), so every run writes both: 1x and off unless its
profile or an axis says otherwise. A third depends on the game: Automatic plugs
a pak into the controllers. The scenes are recorded without one, so the scenario
runner writes empty slots unless the profile names a pak.
[`option_profiles.json`](option_profiles.json) names every setting a run may
change, each with its reason: `shipped` (nothing), `enhanced-4x` (4x; native
texture LOD is the shipped default, `native-lod-off` its study arm), `pinned-defaults` (two pins equal to the defaults that
keep today's 4x launch files byte-identical), `hires-gating` (hi-res on with
sync shader compile, sync loads, an 8192 MiB budget and the pack named by
path), `hires-shipped` (hi-res on as users get it: async compile, the budget
from the GPU heap, the pack found in the system directory; it still loads
sync, like every session), the RSP and
engine variants, the filter and budget studies, and the sweep's port-1
Controller Pak. `+` joins profiles; later ones win key by key. The runner adds
its own axes (scale, `--env` adapter overrides, `--hires-budget-mb`, sync
hi-res loading) with their reasons and refuses one that contradicts the profile.

| Lane | Profile |
|------|---------|
| 4x off | `enhanced-4x+pinned-defaults` |
| 4x on | `enhanced-4x+pinned-defaults+hires-gating` |
| 1x (play group) | `shipped`, plus the runner's 1x and hi-res off |
| 1x pack-on | `shipped+hires-gating` |
| shipped-config arm | `enhanced-4x+pinned-defaults+hires-shipped` (condition tag `hires-shipped`) |
| RSP / engine lanes | the lane's profile `+cxd4` / `+engine-<engine>` |

Each bundle holds `option-declaration.json`. The core logs the set it runs with
at load and on every change (`Core options [load i/n]: key=value(frontend)`,
split into parts RetroArch's log buffer can hold). The `options` gate compares
it with the declaration and with the defaults of the core under test
(`tools/sweep/core_info.py`, cached under `OUT/core-defaults/<core sha256>.json`;
`--core-defaults FILE` supplies them) and fails on an undeclared difference, a
declared value that was not applied, a value the frontend did not supply, an
option changed mid-session that is not declared live, an environment switch
the log shows without a declaration (or declared without the log showing it),
a development switch, or a pack found another way than declared. Cores older
than the log line are judged from the options file RetroArch writes back on
exit; with neither the gate is `skip`. The adapter launches RetroArch on a
per-bundle copy of the base config with `config_save_on_exit`, so
`retroarch.effective.cfg` holds the frontend's effective settings afterwards
(report-only; the frontend profiles in the same file say why each capture and
throughput setting is what it is).

[`compare_arms.py`](compare_arms.py) compares two runs on one core that differ
only in profile: captures (pixel counts), end state and RAM cues, effective
options, hi-res evidence and timings. `--kind hires-shipped` classifies the
shipped-config arm against the gating arm; `HIGH generic-fallback-in-replaced-draws`
means captures differ while residency and keying match.
`--require-same-state` and `--require-same-captures` make it a check (the LOD
and scale A/B of a confirmation run).

## Sound

A core started with `PARALLEL_N64_AUDIO_RECORD` set records what the game's
audio interface plays and what the frontend receives, frame by frame
([format](../../mupen64plus-core/src/plugin/audio_libretro/audio_record.h)).
`enabled` writes `audio.n64audio` in the frontend's system directory; a
directory name puts one file per game there. Recording changes no machine
state. A minute of a game is about 20 MB.

`run_scenarios.py --record-audio` records every scenario of a run in its bundle.
It is not part of the condition, so such a run is judged by the same goldens
and pairs with one that recorded nothing. Give `compare_audio.py` the two run
directories.

```sh
# The first difference that matters: other samples, rate, length, timing, output.
tools/regression/compare_audio.py RUN_A RUN_B
# A change that only moves when sound reaches the frontend.
tools/regression/compare_audio.py BEFORE AFTER --allow timing,output
# One recording: steps a player would hear as a click, and sound against frames.
tools/regression/compare_audio.py --check RECORDING
tools/regression/compare_audio.py --wav RECORDING heard.wav
```

`content` compares the samples as the RSP left them in RDRAM, so two RSPs, two
CPU engines or two renderers must agree in it as long as the game takes the
same path. A game that runs at another speed in the two runs plays other
sound for that reason alone: compare arms that share their machine timing.
`--check` finds candidates; whether a step is a fault or the game's own sound
needs a comparison or an ear.

## State ledger and differential

End-state bytes are exact within one build and move with every CPU-visible
accuracy fix, so they are compared as relations, not goldens
([ADR-0025](../../docs/adr/0025-tiered-verification-and-state-relations.md)).
`state_ledger.py` needs no emulator: it reads run directories whose bundles
still hold their end-slot states.

```sh
# After a landing: keep its end states as the one retained generation.
tools/regression/state_ledger.py record --ledger "$LEDGER" --build "$COMMIT" RUN_DIR...

# The next landing, declared state-neutral: every hash must equal the ledger.
tools/regression/state_ledger.py diff "$LEDGER" RUN_DIR --effect neutral

# Declared state-moving: every differing unit must fall in a declared class.
tools/regression/state_ledger.py diff "$LEDGER" RUN_DIR --effect moving \
  --classes classes.json --report differential.json

# A relation inside one build (another RSP, another scale, a repeat).
tools/regression/state_ledger.py diff RUN_A RUN_B --effect neutral --key scenario
```

- A ledger is `index.json` (build, entries by scenario and condition) and
  `bodies/<sha256>.state.gz`. `record` verifies each body against its
  record, writes the new generation beside the old one and then removes the
  old one. It refuses a directory that is not a ledger and a run with no
  clean end state.
- Either side of `diff` is a ledger or a run directory. Entries pair by
  scenario and condition; `--key scenario` pairs lanes whose conditions
  differ. A scenario only in the candidate is `new`; one only in the base was
  not run and is counted, so a short lane can be compared with a full ledger.
  Neither fails, unless `--require-base` makes a `new` scenario a failure so
  that a relation covers its whole lane. A scenario the candidate did run
  without a clean end state fails.
- `diff` compares the whole body: `header`, `registers` (bytes before
  RDRAM), `rdram` (words, by address), `devices` (bytes from RDRAM's end to
  the CPU registers), `llbit`, `gpr`, `cp0`, `mult`, `fpr`, `fcr`, `tlb`
  (bytes, reported as `<entry>.<field>`), `schedule` (PC, next interrupt,
  next VI, VI field), `queue` and `trailers` (by tag). A difference it
  cannot place is `layout`.
- Exit status: 0 with no unexplained difference, 1 with one, 2 for unusable
  inputs or nothing to compare.

A class file is `{"schema": "n64-state-classes/1", "classes": [...]}`. Each
class has a `name`, a `cause` naming the commit, a `kind`, and `section` or
`sections` where the kind does not fix them. Optional `scenarios` globs limit
it. The first matching class takes a difference.

| Kind | Matches | Fields |
|---|---|---|
| `xor` | the two values differ by exactly `xor` | optional `old_set`, `old_clear` (bits of the base value), `index` |
| `bits` | the values differ only inside `mask` | optional `below` (both values are smaller), `index` |
| `value` | exactly `old` became `new` | optional `index` |
| `index` | any change at the listed offsets, addresses or registers | `index` |
| `double_high_word` | an RDRAM word at an 8-aligned address whose next word is unchanged, zero on one side | `present`: `base` or `candidate`, the side that holds a value |
| `hidden_odd_fpr` | an odd FPR slot while Status.FR is clear in both bodies | |
| `tlb_field` | a change inside the named fields of any TLB entry | `fields` |
| `trailer` | a trailer was `added`, `removed` or `changed` | `tags`, `change` |
| `attributed` | every difference in the listed `scenarios` (and `sections`) | residue bisected to `cause` |

A class is a predicate on bits, so it can hide an unrelated change to the same
bits; the observable gates and the residue rule bound that. Keep predicates
narrow: `double_high_word` requires a zero side because two non-zero values
with an equal low word also describe an ordinary change to a packed value.

## Capture policy (2026-11-16)

Hi-res-on captures must match the expectation's reference capture hash by
default. A mismatch fails. Pass `--renderer-change` only when the change is
expected to alter replacement output; mismatches then require visual review.
GLideN64 output and similarity metrics never enter gates.
