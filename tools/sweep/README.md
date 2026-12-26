# Library boot sweep

Boots every ROM in a library list on a libretro N64 core, captures frames at
fixed points, classifies each run mechanically and makes contact sheets that
a person or a model can scan. Run it once per core (ParaLLEish, upstream
parallel-n64, mupen64plus-next or another profile) and compare the result
directories afterwards. Verdicts are mechanical. `pass` does not mean a title
screen, menu or gameplay was reached; the contact sheets show that.

Each run is one fresh frontend session through the regression runner's adapter
session ([`run_scenarios.py`](../regression/run_scenarios.py)). It uses the
same host lock, stepping, capture and teardown, and only one emulator runs per
host. The tool schedules nothing. To split a library across hosts, run it on
each host with part of the list.

## Commands

```sh
# One core, one result directory. Headless hosts also need
# RETROARCH_VIDEO_CONTEXT_DRIVER=headless_vk (see ../adapters/README.md).
python3 tools/sweep/run.py --roms LIBRARY_DIR_OR_LIST --core CORE.so \
  --profile paralleish --retroarch-bin RETROARCH --runtime-class LABEL \
  --out RESULTS/paralleish

# Compare result directories; LABEL=DIR names a column.
python3 tools/sweep/report.py ours=RESULTS/paralleish next=RESULTS/next \
  --out RESULTS/report [--shed]
```

`--roms` takes a directory, searched recursively for `.z64`, `.v64`, `.n64`
and `.zip` files, or a text file with one path per line (relative paths are
resolved from the file's directory; `#` starts a comment). A zip must contain
exactly one ROM. The ROM sha256 is that of the ROM bytes as supplied, i.e. the
zip member. Other `run.py` options:

- `--option KEY=VALUE` sets a core option on top of the profile, for example
  `--option parallel-n64-cpucore=pure_interpreter`.
- The adapter's option variables (`PARALLEL_N64_CPUCORE_OVERRIDE`,
  `PARALLEL_N64_RSPPLUGIN_OVERRIDE`, `PARALLEL_N64_ACCURATE_TIMING_OVERRIDE`,
  `PARALLEL_RDP_UPSCALING_OVERRIDE`, `PARALLEL_RDP_NATIVE_TEXRECT_OVERRIDE`)
  become requested options, between the profile and `--option`, because the
  sweep's own options file replaces the adapter's. Like `--option`, they are
  checked and part of the config hash.
- `--input`, `--input-overrides DIR` (see [Input](#input)).
- `--retry VERDICT` reruns complete runs that have that verdict.
- `--limit N` runs at most N ROMs, for smoke tests.
- `--reference DIR` names the result directory of an earlier sweep. A run
  that would pass is `stalled` when it stops changing scene well before that
  sweep's passing run of the same ROM and input pattern
  ([Verdicts](#verdicts)).
- `--gate` makes the sweep a gate: it exits 1 unless every listed ROM's
  verdict is `pass` or, with `--reference`, the verdict and sub-class that ROM
  had there (a title that waits at a menu is `frozen` in both). A picture that
  stands still more than one capture earlier than in the reference fails too.
  Complete runs that are skipped count with their recorded verdict.
- `--transport direct|adapter` selects the session transport
  ([regression README](../regression/README.md)); the default is `adapter`.
- `--base-config` defaults to a generated `OUT/base.cfg` that turns off
  `config_save_on_exit`.

Before the first session, `run.py` loads the core with `ctypes`
([`core_info.py`](core_info.py)) to read the options it declares. It refuses
to start if a profile option is undeclared or has a value the core does not
offer. `--no-option-check` skips this, and the record's effective options are
then unknown. `run.py` also runs the adapter's `doctor` before each ROM and
stops if the host is not idle. It stops as well if a frontend process
survives teardown.

## Output

`OUT/runs/<rom sha256[:16]>-<core sha256[:12]>-<run config[:12]>/` holds one
run. Captures are the size of the core's output, not of the requested
viewport: on headless Vulkan, ParaLLEish at 1x with its default 640x480 screen
size gave 640x480 PNGs, and the window and viewport settings did not change
that. Cores with different output sizes give captures of different sizes; the
contact sheets scale every capture to the same thumbnail.

- `record.json` holds the verdict and sub-class, the frames planned and
  reached, each capture's frame, sha256 and blank flag, and the exit class,
  error and log flags. It also has the requested and effective core options,
  the core library name and version, the input pattern, timings and the host.
  Its presence marks the run complete.
- `contact.jpg` is one row of capture thumbnails.
- `scenario.json`, `core-options.opt` and `frontend.cfg` are the generated
  inputs.
- `bundles/` is the adapter bundle: captures, logs, savefiles.

The run config hash combines the sweep config hash with the input pattern's
hash. The sweep config hash covers the profile and its options, the shared
frontend settings, the frontend binary's sha256, the base config and the
caller's `RETROARCH_VIDEO_*`/`MVK_*` environment. Paths, the runtime-class
label and the host are recorded but not hashed, so hosts with the same
frontend and settings produce comparable runs. Rerunning with the same core,
ROM and config skips complete runs. A run directory without `record.json` is
moved aside to `<key>.incomplete-<time>` and run again. `OUT/configs/` keeps
each config's full identity and `OUT/rom-index.json` caches ROM hashes.

`report.py` writes:

- `verdicts.csv`: one row per ROM, with each column's verdict, sub-class,
  screen class, frames reached, static-from frame and sheet path.
- `disagreements.csv`: the same rows, for ROMs whose verdicts differ.
- `summary.md`: verdict counts per column and the disagreement table.
- `sheets/<column>/page-NNN.jpg`: overview pages of run rows.
- `sheets/disagreements/<rom>.jpg`: the columns' rows stacked, one under
  another.

A column is one (core sha256, config hash) pair in a result directory. A
directory holding runs of two core builds therefore yields two columns,
labelled `LABEL@<core>.<config>`. Within a column, the latest run of a ROM
counts. A ROM's status is `agree`, `disagree`, `incomplete` (missing from some
column; the rest agree) or `single`.

`--shed` deletes `bundles/` from every run of each `agree` ROM and keeps
`record.json` and `contact.jpg`. It needs at least two columns. Shed only
after every core you mean to compare has run.

## Verdicts

The rules are in [`verdicts.py`](verdicts.py). A run is *complete* when it
reached every planned frame and has every planned capture.

| Verdict | Meaning | Sub-class |
|---|---|---|
| `pass` | Complete, clean exit, not blank, not frozen. | |
| `frozen` | Complete and clean, and either the last `frozen_min_captures` captures (default 5 of 8, so frames 2400–4800) show one unchanging picture (byte-identical, or no channel of any pixel more than one level apart, which is what the VI's dither filter does to a still screen), or every capture shows the last capture's picture apart from local motion (16x12 grayscale thumbnails within a mean difference of 4 levels). `static_from_frame` is where that unchanging tail starts. | `static-from-start` (every capture the same), `advanced-then-static` or `near-static` (one picture throughout, with something small still moving) |
| `stalled` | Only with `--reference`. Complete, clean and otherwise a pass, but the reference run changed scene at least three more times after this run's last scene change. Consecutive captures show different scenes when their thumbnails differ by a mean of more than 6 levels. The record lists `scene_change_frames` and `missed_scene_change_frames`. | `behind-reference` |
| `blank` | Complete and clean, and every capture is blank (at most three colours, or at least 99.5% of pixels with max RGB ≤ 8), or at least `frozen_min_captures` captures are blank and the last one is, or the last one is and the core logged no new picture in the last 300 fields. | none, `mostly-blank` or `stopped-black` |
| `quit-fail` | Complete, but the frontend did not quit cleanly. `screen` keeps the visual class (`pass`, `frozen`, `blank`). | `quit-timeout`, `stop-failed` or `orphan-reaped` |
| `hang` | The session stopped making progress before completing. | `step` (stepping stopped), `unresponsive` (another command timed out while the frontend was alive) or `ttl` (session TTL expired) |
| `crash` | The frontend exited before completing. | |
| `load-fail` | The frontend reported that the content could not be loaded. | |
| `error` | Harness failure: capture, artifact or staging. Not evidence about the core. | the runner's exit class |

`frozen` is purely mechanical: the frames stopped changing. A game waiting at
a menu that ignores the pattern's inputs is frozen, and so is a hard lock-up.
The sheets tell them apart.

`near-static` and `mostly-blank` come from the November 20 hard-title sweep,
where both cases were mechanical passes: Banjo-Tooie stuck on one scene with
moving water for the whole run, and BattleTanx: Global Assault black apart from
an intro card at two captures. In that sweep's 220 runs no other run met
either rule. A run that changes screens and then waits at a menu with
something moving (a cursor, a background swirl) is still a `pass`.

`stopped-black` comes from the December 24 library sweep, where Top Gear Rally 2
and Jangou Simulation Mahjong Dou 64 went black halfway, never showed another
picture and passed. No other of its 409 titles meets the rule. It needs the core's
`Pictures:` line, which releases up to 0.2.0 do not log.

`stalled` exists because a pass says only that pictures kept changing. On
December 11 a Conker's Bad Fur Day intro stopped for good at frame 1,420
behind a scene that kept flickering, and passed. Against the previous sweep
it misses five scene changes. In 226 other comparisons from the same runs the
rule changes no verdict; two runs that both reach play differ by at most two
scene changes. Without a reference there is nothing to compare, so a first
sweep of a title cannot be `stalled`. A reference run that itself did not
pass is ignored.

`check_progress.py --reference REFERENCE_DIR RUN_DIR` applies the same rule
to retained records and starts no session. It exits 1 when a passing run in
`RUN_DIR` stalled and 2 when nothing could be compared.

### Games that stop

A game can stop for good in the middle of play and still pass: the default
pattern has eight captures, and `frozen` needs five alike.
[`check_pictures.py`](check_pictures.py) uses the core's own count instead, the
`Pictures:` line in its log (`vi_controller.h`). A run stands still when 300 fields
pass without a new picture, at its end or before, or when it never makes one. Many
of those games wait at a menu or load, so an earlier release decides. The game has
stopped if that release goes on to the end or for at least 180 fields more, or if its
longest pause is at least 180 fields shorter. Only these games need it to run:

```sh
PARALLEL_N64_ACCURATE_TIMING_OVERRIDE=enabled python3 tools/sweep/run.py ... \
  --input tools/sweep/patterns/play.json --out RESULTS/new
python3 tools/sweep/check_pictures.py RESULTS/new --roms-out still.txt
# The same command with --roms still.txt, the earlier core and --out RESULTS/old, then
python3 tools/sweep/check_pictures.py RESULTS/new --reference RESULTS/old
```

The earlier core must log the line too; releases up to 0.2.0 do not. The count
cannot see a game that draws into the buffer on screen. One that makes no picture
with either core is listed as `cannot tell`; look at its captures.
On December 24 this found Nintama Rantarou 64 stopped at N64 speed from field
2,359, where the core before it went on.

### Games that changed

A `pass` says that a game ran on, not that it shows what it showed before. On
December 25 Waialae Country Club passed with the names missing in its player list.
[`check_changes.py`](check_changes.py) compares a sweep with the last release's and
exits 1 until every changed game has a line that names its cause:

```sh
python3 tools/sweep/check_changes.py RESULTS/new --reference RESULTS/release \
  --causes causes.tsv --sheets RESULTS/changed
```

At full speed any other capture, picture count, verdict or save is a change. At N64
speed (`parallel-n64-accurate-timing`) a change in timing moves every capture, so only
the verdict, the save, a picture count that moved by 5 % and a longest still picture
that lasts 100 fields more count. Games over one of those two limits are listed first, as
`look first`. Of 409 titles at full speed, 0.4.0 changed 57 against 0.3.0 and 9 of them
are `look first`, Waialae among them; at N64 speed, where 0.4.0 also changed the CPU's
timing, it is 168.

A game that held another pak in some controller is listed before all others, as `other
pak`. Its pictures and save may differ for that reason alone. The pak is the option's
value, or on Automatic the one the core logged when the game started (`automatic_paks` in
the record), so a sweep on the default can be held against one with the paks set by hand.

A line in the causes file closes one change. Its five fields are separated by tabs: the
ROM's file name, the digest the check prints beside it, the commit, the run that shows
the commit to be the cause, and what both pictures show, for example `names missing in
the player list`. The digest covers both cores and both results, so another build or
another result needs a new line. One commit may close many games, but each needs its own
look. `--sheets` writes both runs of every open game one above the other.

The check exits 2 when it cannot vouch for a game: one that only one of the two sweeps
ran, an unfinished run or retry, no picture count, a harness error, a pak that one side
does not know, or a record without the save's hash. `--part` allows games left out on purpose and lists them; `--no-saves`
accepts records from before `run.py` kept that hash. A directory with two cores or two
configurations is refused, because runs of one would hide lost runs of the other: use
one `--out` per core and speed.

Paks set by hand that differ between games are different configurations too: give each
choice of paks its own `--out`, with its games in a `--roms` list. Run a sweep on
Automatic that is held against them in the same groups, each with its own `--out`, and
check group by group. A single sweep of all games finds `no reference` for the games of
the other groups and exits 2, with `--part` too.

A game that draws into the buffer on screen counts no pictures. Its captures decide at
N64 speed too. A change that moves every picture by a field, as 0.4.0's presentation
did, marks every game at full speed; align the captures first.

## Input

[`patterns/default.json`](patterns/default.json) runs 4800 frames, with a
capture every 600 frames. Each press is held for 6 frames:

| Frames | Input | Why |
|---|---|---|
| 0–1199 | none | Boot logos and intros run untouched, so early captures compare across cores. |
| 1200, 1800, 2700, 3600 | Start | Skips intros and title screens. |
| 1500, 2100, 3000, 3900, 4500 | A | Confirms the default choice. |
| 2400 → 2430 | Down, then A | Picks the second entry of a vertical menu. |
| 3300 → 3330 | Right, then A | Picks the second entry of a horizontal choice, for example Yes/No. |
| 4200 → 4230 | Down, then A | The same, on the next menu down the path. |

Choices behind the pattern:

- Directions press the D-pad and fully deflect the left stick at once,
  because N64 menus read one or the other.
- A 6-frame hold covers games that poll the controller every third frame and
  stays below typical menu auto-repeat delays.
- The pattern never presses B (cancel), Select, Z, L or R. Mupen-derived
  cores bind Select to a controller-remap callback, and Z, L and R combinations
  can trigger resets or debug modes in some games.

Input names map to RetroPad state through the standard mupen64plus libretro
mapping (A = RetroPad B, B = RetroPad Y, Z = L2, C buttons = right stick). A
core that remaps controls per game can differ.

[`patterns/play.json`](patterns/play.json) is for finding games that stop during
play: two Start and A pairs, then a press every 30 frames from frame 2400, mostly
directions, drawn once at random and the same for every game.

A ROM that needs other input gets a file `<rom sha256>.json` with the same
schema in [`overrides`](overrides), or in the directory `--input-overrides`
names instead. The hash is of the ROM itself, not of an archive around it. The
tracked files are for titles that the default leaves at a prompt or a
name-entry screen; each description names the title and says why. A pattern has `frames`,
`captures` (increasing, at most `frames`), `hold_frames` and
`frozen_min_captures`, plus `presses` of the form
`{"frame": N, "input": "a" | ["down", "a"], "hold": optional}`. Presses must
not overlap. The pattern's behaviour is part of the run key, so changing an
override reruns only that ROM; descriptions and `why` notes are not part of
the key.

## Core profiles

[`profiles.json`](profiles.json) holds the frontend settings shared by every
core (GPU screenshots, a 320x240 window and viewport request, no vsync) and
one entry per core:

```json
"my-core": {
  "description": "What it is and how it was built.",
  "port1_accessory": {"option": "my-core-pak1", "value": "memory"},
  "options": {"my-core-rdp-plugin": "parallel", "my-core-upscaling": "1x"}
}
```

`port1_accessory` is required. Every profile uses a Controller Pak (`memory`),
so no core stops at a "No Controller Pak" prompt that another core never
shows. Find the option names and values with
`python3 tools/sweep/core_info.py CORE.so`. Options a profile does not set stay
at the core's defaults, and the record lists them under
`options.effective`. Each run starts with empty, bundle-local savefiles, so a
new pak is formatted by the core.

## Tests

`./run-tests.sh -R 'emu\.support\.sweep_'` runs the unit tests for patterns,
verdicts, the runner (against a fake adapter) and the report. They need
Python 3 and Pillow, not an emulator.
