# ADR-0026: Device time comes from hardware state and changes in one epoch

- Status: Proposed
- Date: 2026-12-11
- Revised 2026-12-11, before acceptance: decisions 1, 6 and 7 follow decisions
  2, 6 and 3 of [ADR-0028](0028-one-machine-two-outputs.md). The first draft
  kept the event queue in Count, planned two epochs and left the CPU charge
  flat until a measurement.

## Context

The core schedules device completions with constants. A cartridge DMA takes
`length / 8` Count, an SI DMA `0x900` Count, a VI half-line 1,500 Count, and an
RSP task completes 1,000 or 4,000 Count after it starts. Where a constant broke
a title, a per-cartridge table overrides it: CountPerOp, SI delay and duration,
and the VI period.

On hardware these durations are functions of device registers, and public
measurements exist for several of them:

- The PI domain registers (latch, pulse width, page size, release) count RCP
  cycles per bus phase. Every official ROM header sets 64, 18, 7 and 3.
- A console moves 64 KiB from the cartridge in 777,807 RCP cycles (12.4 ms).
  The core charges 8,192 Count, which is 10,923 RCP cycles: 71 times shorter.
- A console's SI DMA to the PIF takes 4,065 RCP cycles. A DMA from the PIF
  takes 15,030 with an empty command block and 97,890 when four controllers
  are polled, because the PIF runs the joybus exchange first. The core charges
  2,304 Count (3,072 RCP cycles) for all of them.

Any change to when an event fires moves the end state of every scenario
([ADR-0019](0019-deterministic-emulation-state-gates.md)). Recorded play is
indexed by frame, so a segment that crosses a load is also replayed against
different frames and stops matching its inputs. Qualifying one candidate core
takes more than a day of serial runs.

## Decision

1. **Timebase.** The event queue is kept in the master unit of ADR-0028
   decision 2: 187.5 MHz, in which a CPU PClock is 2 units, an RCP cycle
   (62.5 MHz) 3 and a Count (46.875 MHz) 4. Count is derived from it. A
   duration counted in RCP cycles or PClocks is a whole number of units, so
   nothing rounds. A source on the video or audio clock converts by that
   clock's ratio to the master unit and carries its remainder as saved state,
   so it does not drift and a loaded state continues as the saving run did.
2. **Durations are functions of emulated state only**: device registers, the
   transfer length, the PIF command block, the attached devices. They never
   depend on host time, on a random value or on the cartridge's identity.
3. **PI.** A DMA of `len` bytes (rounded up to even) in a domain lasts, in RCP
   cycles: `(14 + LAT + 1)` per page touched, `(PWD + 1 + RLS + 1)` per 16-bit
   word, 28 per full 128-byte block and 1 per byte of a partial block. A page
   is `2^(PGS + 2)` bytes. Addresses `0x05000000-0x05FFFFFF` and
   `0x08000000-0x0FFFFFFF` use domain 2; all others use domain 1. A request
   made while the PI is busy sets the error bit and is ignored.
4. **SI.** A DMA to the PIF lasts 4,065 RCP cycles. A DMA from the PIF lasts
   a base plus a cost per command-block entry, fitted to the public console
   measurements. Its joybus exchange runs, and host input is sampled, when the
   DMA starts; RDRAM receives the 64 bytes when it ends. A CPU write to PIF
   RAM is busy for 2,158 RCP cycles and then raises the SI interrupt. An
   overlapping request sets the DMA error bit and is ignored.
5. **No new per-cartridge timing entry.** Each existing entry is a defect with
   a named title. A change that models the behaviour deletes the entries it
   replaces in the same landing. An entry that must survive is recorded with
   the reason it could not go.
6. **One epoch.** Changes that move event times land together as one epoch
   (ADR-0028 decision 6), not one by one and not in stages. It covers the RCP
   devices (PI, SI, AI, VI) and execution time (the CPU charge, RSP time, RDP
   busy time): giving the RSP real time exposed the cartridge DMA duration,
   then RSP stalls, then a PI status bit, so they are one system, and every
   epoch replaces every expectation and desynchronises recorded play. Each
   member is built and unit-tested alone behind a diagnostic switch on the
   integration branch, so one binary can show which member moved a title. The
   switches are deleted before the epoch lands; the landed core has one
   model. Before the epoch the main line takes a timing mechanism only
   switched off and state-identical.
7. **CPU time.** No engine models the pipeline cycle by cycle, and all engines
   share one timing model: a static cost per instruction, an exact model of
   the cache tags, and bus latency (ADR-0028 decision 3). Cache contents are
   not modelled. A diagnostic model, built into the pure interpreter and
   shipped in no build, calibrates and validates the tag model; it does not
   decide whether there is one. The per-cartridge CountPerOp table goes with
   the epoch.
8. **Value-only fixes** (register contents, bus behaviour, exception state)
   are outside epochs and keep landing as they are ready.

## Amendment (2026-12-14): the PI's member brings RSP timing

The diagnostic switch of decision 6 no longer offers PI device time alone.
`PARALLEL_N64_DEVICE_TIME` naming `pi` (alone, in a list, or as `1`/`all`)
also turns on the RSP time slice and its pipeline stall timing, and the core
logs `Device time: pi implies RSP time slice and stalls; enabled.` An
explicit off beside it (`PARALLEL_N64_RSP_TIMESLICE` set to anything but `1`,
or `PARALLEL_N64_RSP_STALLS=0`) is refused with a warning and both stay on.
The `si`, `ai` and `vi` members and the two RSP switches without `pi` keep
their meanings, and with nothing set the core is unchanged.

Why: with the PI alone, IPL3's boot load takes console bus time while the RSP
runs flat, without the stalls that make its wait loop as patient as a
console's. The RSP gives up first. On the integration branch Banjo-Tooie
froze near-static by frame 4,800 with the PI alone and booted with every
switch off. (This paragraph first named Donkey Kong 64 beside it, for a blank
screen. That was another fault, which the PI's timing only moved: see the
amendment of 2026-12-22 on Donkey Kong 64.) A console never has
the one without the other, so the combination shows nothing about a title
and only produces false failures. The other three members have no such
dependency.

Why the PI's member implies the rest instead of a new member meaning "PI and
RSP timing": `pi` keeps the one name it has, `all` needs no special case, and
no spelling of the switches can produce the invalid combination. The rule is
one function (`device_time_switches` in `main/device_time.h`) with its own
unit test. Savestates follow the resolved setting through the existing slice
and stall flags (`PRTS` version 2), as they would had both RSP switches been
set by hand.

## Known issues at landing (2026-12-16)

The members landed as development switches, off by default. With nothing set
the core keeps its flat timing, and none of the titles below fails. Each
issue appears only with a switch set. Each title ran 4,800 frames with the
recompiler. Cruis'n Exotica and Indiana Jones ran on both RSP
implementations (paraLLEl-RSP and CXD4) with the same result; Tetris 64 ran
on paraLLEl-RSP.

- **Cruis'n Exotica runs at the default.** With the RSP time slice switched
  on without `pi` (`PARALLEL_N64_RSP_TIMESLICE=1`, stalls on or off) it
  freezes: the picture advances, then stays static. `pi`, which implies the
  slice and stalls (the 2026-12-14 amendment), fixes it.
- **Under `vi`, Cruis'n Exotica freezes and Indiana Jones and the Infernal
  Machine shows a blank screen.** The VI model is not at fault: the
  device-time field is shorter in Count than the legacy setting gave each
  title (Exotica by 3.4 to 3.8%, Indiana by 32%), and stretching the field
  back to the legacy length cures both. Exotica fits the CPU charge of
  decision 7: halving its instruction cost under `vi` also cures it. Indiana
  already runs at one Count per instruction, so its cause is still open.
- **Tetris 64 (Japan) freezes under `si`.** It boots with nothing set.
- **`pi` costs frame time.** With the stall charge table, paired frame times
  put `pi` at about 1.4 to 1.6 times the default on average, and up to about
  1.7 times in the heaviest scene measured, Conker's Bad Fur Day. The
  measurement of 2026-12-17 (geometric mean over four titles, eight paired
  rounds) read 1.42 times on average: Conker's Bad Fur Day 1.65 times, Super
  Mario 64 1.54 times, Mario Kart 64 1.41 times and Paper Mario 1.13 times.
  These figures come from one host class: a six-core virtual machine on an
  AMD Ryzen 9 7900X with an Intel Arc Pro B50 (Vulkan, Mesa ANV), headless
  at native resolution. Other hosts will differ. Take it as a range, not a
  constant: the ratio moves from one run to the next, and the two halves of
  a single run of one core differ by up to 6%. Measured before the stall
  charge table: 1.745 times, Super Mario 64 2.19 times, in the landing's
  frame-time gate of 2026-12-15 on a different test machine of the same
  hardware class. On the machine of the new figures, the core without the
  table read 1.51 times on 2026-12-16 and 1.69 times (Super Mario 64 1.99
  times) on 2026-12-17, each in a run of its own. PI device time itself
  costs almost nothing. In the earlier measurement at least 98% of the cost
  was host overhead of the RSP time slice and stall timing that `pi`
  switches on, most of it in the RSP stall accounting, which the charge
  table remembers instead of repeating. With the table, stall timing read
  1.20 times the time slice alone in the measurement of 2026-12-17. `pi`
  stays a development switch until that cost is reduced.
- **The charge table takes an entry's bucket from its whole key.** As first
  built it took the bucket from too few bits of the key, so a block and the
  shorter runs cut from it met in one bucket of two entries and pushed each
  other out. A diagnostic build counted this over one long session of each
  of four titles under `pi` (2026-12-17). The table simulated a timing
  again for 2,829,115 charges in Super Mario 64, 3,955,316 in Mario Kart
  64, 7,209,294 in Conker's Bad Fur Day and 1,838,203 in Paper Mario.
  Between 99.3% and 99.97% of the entries it made went into a bucket
  already in use, although in three of the four titles the table was never
  more than a fifth full. With the bucket taken from the whole key, the
  same sessions simulate again for 161,327, 92,909, 137,604 and 53,745
  charges: 17 to 52 times fewer. The table landed in that form, and the
  frame times above are measured with it. No charge differs between the
  two forms; only how often a timing is worked out again.

Under `pi`, the public conformance suites gain 13 subtests (cartridge
write-then-read sequences and "RSP running in parallel to the CPU") in six
of the seven conformance lanes, and lose none in any lane.

## Amendment (2026-12-16): the accurate-timing core option

The `pi` set (PI device time with the RSP time slice and its stall timing) is
offered to users as a core option, `parallel-n64-accurate-timing`, off by
default. It is admitted as an opt-in because its cost has a known cause, not
because the cost is gone; the default is unchanged.

- **What it sets.** Enabled, it adds `ACCURATE_TIMING_MEMBERS` (the PI's
  member) to whatever `PARALLEL_N64_DEVICE_TIME` names and resolves through
  the rule of the 2026-12-14 amendment, so the RSP time slice and stalls are
  on, and an explicit `PARALLEL_N64_RSP_TIMESLICE` or `PARALLEL_N64_RSP_STALLS`
  off is refused as it is beside `pi`. The development switches can add a
  member but cannot take the option's away. Disabled, the result is exactly
  that of the switches alone (`accurate_timing_switches` in
  `main/device_time.h`, tested by `emu.unit.accurate_timing_option`). The core
  logs `Accurate timing (core option): members 0x1, RSP time slice on,
  stalls on.`
- **When.** It is read once at content load; changing it takes a restart.
- **Cost.** That of `pi` (known issues above, "`pi` costs frame time"):
  with the stall charge table, about 1.4 to 1.6 times the default frame time
  on average and up to about 1.7 times in the heaviest scene measured,
  Conker's Bad Fur Day, at native resolution on one host class (a six-core
  virtual machine on an AMD Ryzen 9 7900X with an Intel Arc Pro B50, Vulkan,
  Mesa ANV). The latest paired measurement, of 2026-12-20, read 1.42 times on
  average and 1.63 times in Conker's Bad Fur Day. The figures are a range
  because the same core reads differently from one day to the next. Almost
  all of the cost is host overhead of the RSP time slice and stall
  accounting. The option's label is kept short, since frontends truncate
  long labels: it says only that a restart is needed and "about 1.4-1.7x
  slower". The average, the heaviest scene, the host class and what the
  option covers (PI bus time with the RSP time slice and stalls) are given
  here and in "What it sets" above.
- **What it leaves out.** `si`, `ai` and `vi` each have an open title or no
  evidence yet (known issues above), and the CPU cost model of decision 7 is
  not built. The option must not knowingly break a title, so `vi` joins it
  only once Cruis'n Exotica passes under `vi`, now its one open title: Indiana
  Jones passes under `vi` once the RSP time slice is on (`vi` with the slice,
  `pi,vi` and `all`, CXD4, one 4,800-frame run each, 2026-12-16), so its
  failure belongs to the synchronous RSP path the option already replaces.
  Indiana is a required pass of the option's hard-title check.
  `main/device_time.h` marks where the cost model's switch joins the option.
- **Savestates.** A state made with the option records it in a `PRAT`
  chunk (the members the option adds), written only while the option is on,
  so states made without it are byte for byte what a core without the option
  writes. A state also follows the resolved slice and stall flags, as under
  the switches: one made with the option carries the slice position and the
  stall history (`PRTS` version 2); a state made with the option off loads
  under it, and the RSP resumes with an idle pipeline. A load never changes
  the setting, which was chosen before content loaded. When the state's
  setting is not the running one, the core logs one warning line naming both
  and goes on, or, for a state made with the option and loaded with it off
  while a slice is due, says it refuses and why. This is the machine setting
  ADR-0028's 2026-12-12 amendment asks a state to record.
- **Verification.** Lanes run it as a condition of its own
  (`tools/regression/run_scenarios.py --accurate-timing`, which appends the
  `accurate-timing` option profile; condition
  `<mode>:<runtime class>:accurate-timing`), with its own goldens, a gate
  that fails a row whose core did not log the option, and the options gate. Conformance runs it as
  a condition of its own too (`tools/conformance/run_test_roms.py
  --accurate-timing`, condition `<engine>/<rsp>/accurate-timing`), gated by
  its own expectations: the 13 subtests PI bus time makes pass are expected
  to pass there and gate, and a session whose core did not apply the option
  fails. Those expectations were first recorded from the G3pi records (the
  same switches through `PARALLEL_N64_DEVICE_TIME=pi`); the option's own G3
  run confirms them.

Decision 6 still governs the epoch: the default keeps one flat model until
the epoch lands, and the development switches are still deleted then. This
option is the first part of the accurate option of ADR-0028's 2026-12-12
amendment, and stays when they go.

## Amendment (2026-12-22): the option is presented as a choice of speed

With core options v2 the option is shown as **Game Speed**, "Full speed"
(`disabled`, the default) or "N64 speed" (`enabled`). Its info text carries
the restart cue, the cost range, what is timed (PI bus time, the RSP's run
time and stalls) and what is not yet (CPU memory delays, `si`, `ai`, `vi`).
This replaces the label described under "Cost" above. A frontend without core
options v2 shows raw values, so there the label is "N64 speed (restart, about
twice the CPU work)". The key, the values and the behaviour are unchanged.

The cost stated is a round figure since a measurement with the block JIT, now
the default engine: CPU time per frame, process total, N64 speed over full
speed, on the host class above at native resolution, the best of two rounds
each, was 2.2x for Super Mario 64, 1.8x for Conker's Bad Fur Day and 1.7x for Mario
Kart 64. Rounds of one title differed by up to 1.5x, so the ratios are rough.
The earlier 1.4-1.7x compared frame times under the previous default engine.

## Amendment (2026-12-23): VI time joins the option

`ACCURATE_TIMING_MEMBERS` is now `pi`, `dp` and `vi` (0x19). The condition
above was that Cruis'n Exotica pass under `vi`. It froze with `vi` alone, and
passes once drawing takes time as well (RDP time, ADR-0028's amendment of
2026-12-22). The two known failures under `vi` both came from timing the field
without the work done in it, so that can no longer be asked for: the `vi`
member brings `pi`, with the RSP timing, and `dp`, as `pi` brings the RSP
timing. `si` and `ai` stay out. Tetris 64 freezes under `si` alone and passes
beside these members only by a small margin (docs/ISSUE_LOG.md), and `ai` has
no evidence yet.

## Amendment (2026-12-23): what the option costs in the heaviest scenes

The option's text now adds "Heavy games may drop frames on slower devices."
Measured on 2026-12-23 at native resolution, running freely, 1,500 fields per
scene, one run each. The figure is the time of the slowest 1% of fields; a
60 Hz field lasts 16.7 ms.

| Scene | Ryzen 9 7900X VM, Intel Arc Pro B50: full speed, N64 speed | Ryzen 9 7900X VM, its integrated Radeon: full speed, N64 speed |
|---|---:|---:|
| GoldenEye 007 | 9.5 ms, 12.8 ms | 7.4 ms, 12.1 ms |
| Perfect Dark | 8.6 ms, 12.6 ms | 5.6 ms, 9.1 ms |

With N64 speed GoldenEye 007 had 0.27% and 0.07% of its fields over 16.7 ms,
Perfect Dark none. That a slower device drops frames there is inferred from
how little is left on this processor; no slower device was measured, and N64
speed was not measured at 2x or 4x.

## Amendment (2026-12-23): the option text puts the player first

What is timed and what is not moves from the option's info text to the README's
"Two speeds". RetroArch's XMB menu shows about six short lines of the text at a
time, so it now begins with what the option gives, its cost and the dropped
frames, and only says that not everything is timed yet. A change to
`ACCURATE_TIMING_MEMBERS` edits the README's list in the same commit.

The text no longer says that games run at full speed under "Full speed", only
that most of the console's slowdown is left out: every CPU instruction still
takes a fixed time, so a game with too much to compute can slow down.

## Amendment (2026-12-22): one title's graphics tasks take at least a field

A temporary exception to decision 5. `lut_rdp_field_floor_id` in
`main/rom_luts.c` names Donkey Kong 64, all three retail releases (USA, Europe
and Japan, each with one revision). Its CountPerOp entry is unchanged.

**The fault.** The game's main loop starts a graphics task, waits until the
RDP has drawn it, and then divides by the number of fields since its last
update, with the divide-by-zero exception enabled. The core has no RDP time:
it reports a task drawn 4,000 Count after the RSP finishes it. An update that
does little else, as the first after a scene load does, can then start and end
in one field. The divisor is zero, the exception stops the game's thread, and
the opening story ends at a black screen. On a console drawing takes time, so
the wait is long enough; that is inferred from the game working there, not
measured.

**The rule.** For a title in the table, the RDP's done interrupt comes no
earlier than one video field after the graphics task started. It is a floor: a
task that already takes longer is not delayed. The field is the one the VI is
programmed for, so it follows the region. A task resumed after a yield keeps
its first deadline. The deadline is an entry in the event queue, so a
savestate carries it (`RDP_FLOOR_INT`, `docs/SAVESTATE_FORMAT.md`).

**Why not something smaller.** Donkey Kong 64's opening, on the pure
interpreter with the game's divisor recorded:

| Setting | Zero divisors |
|---------|---------------|
| Today | 5, 4 of them trapped |
| CountPerOp 2 | none at two load offsets; at a third, one update missed zero by 12 Count |
| CountPerOp 2 with accurate timing | 2, 1 of them trapped |
| RDP done 400,000 Count after the RSP | 2 trapped |
| The floor | none in 16 runs: four load offsets, both RSPs, default and `pi` |

The other settings only move the update within the field. The floor makes a
zero impossible as long as the loop waits for its task.

**What removes it.** RDP time worked out from the command stream, together
with the CPU cost of decision 7. RDP time alone is not enough: the game goes on
computing while the RDP draws, so the two overlap instead of adding up. This
was measured with a throwaway estimate of the drawing time (pixels by cycle
type and memory traffic, not calibrated against a console; it averages 0.56
field per picture and never reaches one). In place of the floor, over the same
opening, two load offsets each:

| Drawing time as estimated, with | Zero divisors per run |
|---------------------------------|-----------------------|
| nothing else | 2 and 1 |
| `pi` | 3 and 1 |
| the CPU cost model | 1 and 0 |
| `pi` and the CPU cost model | 0 and 0 |

Twice the estimate gave none either, alone or with both, in one run each. So
the table and `RDP_FLOOR_INT` go when the opening passes this check without
them, not merely when RDP time lands.

**Correction.** The 2026-12-14 amendment gave Donkey Kong 64's blank screen
under the PI alone as an example of the RSP giving up first. With the boot load
exempted from PI time it still went blank, at this divide. The rule of that
amendment stands on Banjo-Tooie.

## Amendment (2026-12-24): the option includes the CPU cost model

`parallel-n64-accurate-timing` now also turns on the CPU cost model of decision 7
([CPU_TIMING_INSTRUMENT.md](../CPU_TIMING_INSTRUMENT.md)), with the values the
core was built with, and with it the waits for the RDRAM bus
([RDP_TIME.md](../RDP_TIME.md), "The CPU on the bus"). With the other devices
timed and the CPU charged a flat rate, a game's own work is too short, and one
game stops for it: FIFA Soccer 64 needs the time its cache fills take.

- **Cost.** The bar is the slowest 1% of fields under 16 ms at 1x, not the 12 ms
  first asked for: the mode exists for accuracy.

- **Engine.** Only the interpreter and the block JIT charge the model. With the
  option on, any other engine is replaced by the block JIT. A build without a
  compiled block JIT (hosts that have one: [ADR-0032](0032-block-jit-is-the-default-cpu-engine.md),
  [ADR-0039](0039-remove-the-x86-64-dynamic-recompiler.md)) keeps its engine and the flat charge, since only
  the interpreter could charge the model there; the variable still turns it on.
- **CountPerOp.** The model drives Count, so the per-cartridge table has no
  effect with the option on.
- **Switches.** `PARALLEL_N64_CPU_TIME` can still name other values. Like the
  other switches, it cannot turn off what the option turns on.
- **Savestates.** A state carries the model in `PRCT`. One without it loads
  with cold caches. `PRAT` is unchanged by the model.

This replaces "the CPU cost model of decision 7 is not built" in the
2026-12-16 amendment.

## Amendment (2026-12-25): drawing takes time at full speed for some titles

A second exception to decision 5. `lut_full_speed_rdp_time_id` in
`main/rom_luts.c` names releases for which the RDP takes the time of its commands
at full speed too, the `dp` member of the N64 speed option and nothing else of
it. At N64 speed the entry changes nothing. An entry carries the region letter,
because one release says nothing about another.

**The rule: the game stops.** All of this has to be shown:

1. The game stops at full speed in every run that reaches the place, and in no
   run at N64 speed.
2. The cause is shown in the game's code.
3. The RDP's time alone cures it.
4. The cure holds with a wide margin when the modelled time is scaled down, so
   it does not rest on the last percent of the model.

A game that only seems to run better does not qualify.

Jangou Simulation Mahjong Dou 64 is the entry of this kind. At each retrace
its drawing thread starts a picture if none is pending, and the end of a picture
sets the flag that lets the game thread go on. After "keep the name" the game
thread switches drawing off, loads, switches it on and waits for that flag. With
drawing that takes no time nothing is pending by then, so the flag does not
come. At the next retrace the drawing thread draws seven objects whose parents
the game thread sets only after its wait, and faults on a null pointer. With the
RDP's time a picture is still in the queue and its end lets the game thread go
first. Without a Controller Pak the game went black in all 6 traced runs without
the RDP's time, 3 of them with the PI's time on, and went on in all 9 with it.
Scaled, the modelled time cures it from 50 % up (15 runs) and not at 40 % or
below (15 runs). No interrupt comes in an order a console could not produce, so
there is no rule for all titles in this. No console run is known.

The price is the picture rate. In the mode menu after the question the game draws
12 pictures a second with the entry, the same as at N64 speed, and 60 without it;
the model takes about 54 ms for one. A very short press can
get lost there: 4 fields long and repeated every 100 fields it left the game in
the menu for 2,000 fields, probably because it fell between two pictures each
time. Held for 12 fields, or repeated every 97, it was taken. N64 speed does the
same: there the short press left the game in the menu for 3,400 fields and the
other two were taken.
With the entry a run without a Controller Pak goes from the menu into a match.

**Before an entry lands,** its microcode is checked for a wait on the drawing. At
full speed an RSP task runs in one go, with no time passing, so a loop that waits
for one of the bits the RDP's time sets in `DPC_STATUS` (START_GCLK, PIPE_BUSY,
CMD_BUSY) would spin until its budget is spent. Without the RDP's time the Sync
Full of a list clears them at once. Jangou's microcode reads the register often,
but tests only XBUS, DMA_BUSY and START_VALID, which the RDP's time does not touch.
The check covers microcode stored uncompressed in the ROM.

**Not the pace of N64 speed.** Drawing is timed from the start of the task and
the RSP's own time is not counted, so a title may show somewhat more pictures
than at N64 speed.

**Savestates.** With the entry a state carries the RDP's work in progress
(`PRDT`), as at N64 speed. States made before the entry have none and load as
with an idle RDP. A state made while the RDP draws has its busy bits set. A core
without the entry clears them on load; 0.3.0 and earlier do not, and have no
drawing time that would. Nor do those raise the interrupt of a second Sync Full
that still waits in the state.

**What removes it.** The epoch of decision 6, when the RDP takes its time by
default. Until then a title leaves the table when a change to the general model
makes it fail its rule.

## Amendment (2026-12-25): some titles play too fast at full speed

A second reason for an entry in `lut_full_speed_rdp_time_id`, beside "the game
stops".

**The fault.** At full speed a finished RSP task is drawn at once. A game that
advances its world by a fixed step for each picture, and relied on the drawing
to hold it to 20 or 30 pictures a second, then plays up to twice too fast. For
the player that is a bug, and nothing in the menu says that N64 speed cures it.

The entry does what it does for the first reason: it switches on the RDP's time and
nothing else.

**The rule.** All of these hold, for the release that is listed:

1. Play itself follows the picture rate. A distance covered with the stick held,
   or the game's own clock, shows it for each video field. A counter that runs
   with the pictures does not.
2. At full speed play runs at least 1.5 times as fast as at N64 speed in at least
   one normal scene.
3. A figure from a console stands beside it where one can be found. Where there
   is none, this record says so.
4. Menus, pause screens and attract scenes alone are no reason.

A title that only shows more pictures at full speed, while its world keeps its
pace, never gets an entry: there the extra pictures are what full speed is for.
GoldenEye 007 and Perfect Dark are such titles.

**What was measured.** From one state of play, the same input for 366 video fields
at each speed. "Pictures" are new pictures at full speed, at full speed with the
RDP's time (the entry), and at N64 speed. "Pace" is full speed against N64 speed
by distance: the fields at which N64 speed shows the same views as full speed, from
the first to the last clear match. In brackets the same from a position in RAM,
over 44 fields, where one was found. N64 speed here is the whole option, with the CPU
cost model and SI time. Neither runs at full speed or comes with the entry. Without
them N64 speed drew up to 23 pictures more in most of these scenes.

| Title and scene | Pictures: full, entry, N64 | Pace |
|---|---|---|
| Knife Edge (USA), first canyon | 365, 285, 255 | 1.42 (1.16) |
| Knife Edge (USA), canyon, later | 365, 213, 187 | 1.96 (1.82) |
| Knife Edge (USA), canyon with enemies | 365, 183, 182 | 2.00 (2.05) |
| Knife Edge (USA), canyon into the boss | 365, 183, 182 | 2.00 (1.92) |
| Knife Edge (Japan), first scene | 365, 251, 238 | 1.93 |
| Knife Edge (Japan), light scene | 365, 324, 308 | 1.12 (1.00) |
| Knife Edge (Japan), canyon | 365, 204, 199 | 1.83 |
| Knife Edge (Europe), first scene | 365, 249, 228 | 1.77 (1.91) |
| Knife Edge (Europe), light scene | 365, 362, 355 | 1.03 (1.00) |
| Knife Edge (Europe), canyon | 365, 284, 252 | 1.90 (1.83) |
| Batman Beyond (USA), first room | 365, 239, 209 | 1.78 (1.68) |
| Batman Beyond (USA), a later room, three states | 181, 181, 181 | 1.0, from pictures |
| Batman of the Future (Europe), first room | 365, 269, 241 | 1.55 (1.46) |
| Batman of the Future (Europe), second room, walking right | 363, 255, 219 | 1.80 (1.46) |
| Batman of the Future (Europe), second room, another way | 364, 259, 222 | 1.33 (1.37) |
| Batman of the Future (Europe), second room, fighting | 365, 255, 213 | 1.50 (1.46) |

- **Knife Edge.** A public recording of a console shows 30 pictures a second in play.
  Two of the three later canyon scenes of the USA release reach that with the entry,
  and all three at N64 speed (30 to 31). Light scenes show up to 53 in the NTSC
  releases, and up to 50 at N64 speed, so if play follows the pictures there they are
  still faster than on that console.
- **Batman Beyond (USA)** meets the rule in one room of two. In the
  later room the game itself holds 30 pictures a second at every speed and the entry
  changes nothing. A public recording of a console shows roughly 25 to 30; it is not
  clear enough for more. The first room shows about 39 with the entry and 34 at N64
  speed, so both are still faster than on a console by that rough figure.
- **Batman of the Future (Europe)** sits at the line of the rule and not clearly past
  it. The first room is over it by views (1.55) and by position over 116 fields (1.57;
  the USA release 1.76), and under it over the first 44 (1.46). The second room, a
  fight, is on both sides: 1.33 to 1.80 by views, from four to nine matches each, and
  1.37 to 1.46 by position over 44 fields. The entry rests on the first room; rule 2
  asks for one scene. Before the CPU cost model and SI time became part of N64 speed
  that room gave 1.45. No console figure was found.
- The microcode of both games tests only XBUS, DMA_BUSY and START_VALID in
  `DPC_STATUS`, so none of it waits on the drawing.
- Looked at and left out, against the same N64 speed: Knockout Kings 2000 (1.28 to
  1.30 in the fight of the USA release, by pictures; up to 1.43 in the European one,
  where only a knockdown and its count were reached), WCW Nitro (1.03 to 1.05), South
  Park Rally (fewer pictures at full speed than at N64 speed; positions keep their
  rate), Madden NFL 2001 and 2002 and Blues Brothers 2000 (more pictures, but play
  keeps its pace).

## Amendment (2026-12-25): Tom and Jerry freezes less often

**Replaced.** The entry is gone; the amendment "Tom and Jerry no longer hangs in a
pause" below has what took its place. The fault and the counts here still hold.

Tom and Jerry in Fists of Furry (USA and Europe) has an entry in
`lut_full_speed_rdp_time_id` as an exception. It meets neither rule above: the
freeze comes in some runs and not in all, and the RDP's time makes it rare but
does not cure it. It has the entry because a frozen fight is lost, and one run of two
minutes in six froze.

**The fault is the game's own.** The pieces of broken objects come from a pool of 50
slots (count at 0x800e7488; taken at 0x8005d598, given back at 0x8005db40). While a
flag (0x800ea4bc) is set, giving back is refused, and the caller at 0x8005d71c to
0x8005d748 tries again for ever: the picture stands still. With the flag clear the
same moment can end in a read through a missing model (0x800055b8, address 0x34). The
pool fills up at every speed, at N64 speed too. No console run is known.

**What was counted.** Runs of 7,204 fields from power-on with random presses. A run
counts as frozen if its last picture came before field 7,180; those that stopped after
field 6,600 were run on to field 10,804 and count only if nothing more was drawn.

| Setting | USA | Europe |
|---|---|---|
| Full speed without the entry | 19 of 120 | 18 of 110 |
| Full speed with the entry | 5 of 240 | 0 of 40 |
| N64 speed | 0 of 120 | 0 of 40 |

0.3.0 froze at the same presses and fields as the core without the entry, so the fault is
not new. At N64 speed 12 more runs of the USA release over 36,004 fields did not freeze
either.

**Why not a higher CPU charge.** The count follows the number of pictures. A charge of 8
half Count ticks an instruction left 7 of 240 and 0 of 110 and shows more pictures in
light scenes. But the game counts at most 0.05 s a picture (0x80066494 to 0x800664dc: the
time since the last one, divided by 0.05 and capped at 1). Below 20 pictures a second it
plays in slow motion. With 8 it drew 12 a second in the heaviest fight found, and the
fight clock ran at 0.50 to 0.65 of real time. Charges of 5 and 6, alone or with the RDP's
time, dipped to 0.88 and 0.75 in some stretch.

**The pace with the entry.** Thirteen fights (8 USA, 5 Europe): ten had the fewest
pictures with the entry, three of the USA ones at a charge of 8. Each ran for 366 fields
with and without presses. The table has the seconds on the fight clock in 60 fields, in the
slowest stretch of each release in which it runs all the time. One picture moves the clock
by up to 0.05.

| Release | Without the entry | With it | N64 speed |
|---|---|---|---|
| USA | 0.99 | 0.96 | 0.95 |
| Europe | 1.19 | 0.98 | 1.00 |

In Europe 60 fields last 1.2 s. The clock keeps that without the entry and falls to about
1.0 in heavy fights with it, as at N64 speed.

**The price** is the picture rate. From the same three states of play the USA release
draws 17 to 26 pictures a second with the entry, 18 to 20 at N64 speed and 48 to 60
without the entry; the European one 25 or 50, 17 to 47 and 50. The microcode of both
releases tests only XBUS, DMA_BUSY and START_VALID in `DPC_STATUS`. States made without
the entry load and play on, also those of 0.3.0, and those made with it do in 0.3.0.

**What removes it:** a change to the general model that makes the freeze as rare
without the entry, or a run on a console that shows it freezes there as often.

## Amendment (2026-12-25): SI time joins the option

`ACCURATE_TIMING_MEMBERS` is now `pi`, `si`, `dp` and `vi` (0x1B). It stayed out
for Tetris 64, which freezes under `si` alone, and because no console showed that
games are slowed by it. Tetris 64 runs with the whole option on (below), and a console
capture now shows what the CPU cost model does without `si`.

**The CPU cost model needs `si`.** Body Harvest (USA) starts the next controller read as soon
as the last one has ended. With an SI that ends almost at once that is about 830
reads a picture, and each wakes the game's controller thread. Beside the CPU cost
model every one of them also drives the game's own code out of the instruction
cache. The landing scene that opens a new game moves by one step a picture, so a
60 Hz capture of a console (a public one, board NUS-CPU-05-1) can be laid beside a
run picture by picture. Fields, all at N64 speed:

| Stretch | Console | Flat CPU charge, no `si` | CPU cost model, no `si` | `si`, flat CPU charge | `si` and the CPU cost model |
|---|---:|---:|---:|---:|---:|
| Start of the scene to the first sight of the player (151 pictures) | 527 | 521 | 780 | 522 | 551 |
| From there to the bubble round the player's head (31 pictures) | 94 | 94 | 146 | 94 | 93 |

The events were matched by eye, so each console figure may be off by about 3 fields.
No duration was changed for it: they are n64-systembench's, as before.

The table shows that the CPU cost model must not be used without `si`. It does not show
that either is right: with the flat charge `si` changes nothing here, and both flat
columns are nearer to the console than the two together, which are 24 fields (4.6%) too
slow in the first stretch. Most of the excess lies in the pictures full of smoke, which
take 4 fields on the console and sometimes 5 here. The likely cause, not proven, is that
the waits for the RDRAM bus come out slightly too long there
([RDP_TIME.md](../RDP_TIME.md)). What speaks for `si` itself is that its durations were
measured on a console; what speaks for the cost model is the next table.

**Scenes of eight games beside a console.** Seven run by themselves from power-on, so a
60 Hz capture of a console can be laid beside a run without input. Body Harvest is the
table above. Perfect Dark (USA, Rev 1) runs here with its high-resolution and widescreen
options written to memory. The console had both on: widescreen by the page of the
capture, high resolution by the pace of its menus. Fields a picture at N64 speed, over
the same number of pictures:

| Scene | Pictures on the console | Console | `si`, flat CPU charge | `si` and the CPU cost model |
|---|---:|---:|---:|---:|
| Conker's Bad Fur Day, N64 logo scene | 599 | 2.72 | 3.17 | 2.66 |
| Conker's Bad Fur Day, the first 213 pictures after it | 213 | 5.29 | 4.93 | 5.13 |
| Diddy Kong Racing (Japan), first race | 497 | 2.97 | 2.28 | 2.95 |
| Diddy Kong Racing (Japan), second race | 148 | 4.01 | 3.14 | 3.76 |
| Banjo-Kazooie, title scene | 631 | 2.49 | 2.29 | 2.64 |
| Banjo-Kazooie, concert | 1,318 | 3.04 | 3.08 | 3.16 |
| Majora's Mask, night scene | 505 | 3.01 | 3.00 | 3.19 |
| Beetle Adventure Racing, five scenes of the intro | 1,597 | 1.79 to 2.23 | 1.68 to 2.02 | 1.72 to 2.17 |
| Banjo-Tooie, twelve scenes of its attract mode | 11,364 | 2.15 to 2.85 | 2.03 to 2.54 | 2.27 to 3.08 |
| Perfect Dark, flight over the city (33 s) | 384 | 5.17 | 4.36 | 5.47 |

**The rule for the CPU cost model.** It is in the option only as long as, over all the
scenes laid beside a console, it comes nearer to the console than the flat charge, both
with `si`. Otherwise `si` stays and the flat charge comes back. Each game counts once,
with the mean distance of its scenes, taken over equal numbers of pictures, so it can
differ a little from the ratio of the figures above. The distance is in fields a picture,
not in speed: a game that measures time keeps its pace when a picture takes longer.

| Distance from the console, fields a picture | `si`, flat CPU charge | `si` and the CPU cost model |
|---|---:|---:|
| Diddy Kong Racing | 22.4% | 3.4% |
| Perfect Dark | 15.6% | 5.8% |
| Conker's Bad Fur Day | 12.3% | 2.5% |
| Beetle Adventure Racing | 7.2% | 3.3% |
| Banjo-Tooie | 6.6% | 6.4% |
| Banjo-Kazooie | 4.6% | 5.0% |
| Body Harvest | 0.7% | 2.7% |
| Majora's Mask | 0.3% | 5.9% |
| **Mean** | **8.7%** | **4.4%** |

The rule is met, and it rests on four scenes: both races of Diddy Kong Racing, Conker's
logo and Perfect Dark. Without them the two are level (4.4% each). In the first race
the console draws a steady 20 pictures a second, and so does the model; with the flat
charge it is 20 to 30.

The way of matching was changed after the results of the first count were known. That
count compared the length of a scene wherever the numbers of pictures differed by more
than 3%. It gives 6.7% and 8.0%, so the flat charge would win by it; without Perfect
Dark it is 5.4% and 8.3%. But the first race and Conker's logo last equally long in
every version, so their length says nothing about the pace. A length is now used only
where the capture has gaps, whichever version it favours. Fields a picture in every
scene, without that choice, give 9.1% and 4.3%.

- **Where the model is further off than the flat charge:** Banjo-Kazooie's concert,
  Majora's night scene, Body Harvest and six of Banjo-Tooie's twelve scenes. It is mostly too slow there, by up to 11%.
- **Perfect Dark needs the console's settings.** Earlier counts here ran it with the wrong
  one: at the default low resolution the flight looked 22% too fast with the model
  ([ISSUE_LOG.md](../ISSUE_LOG.md#perfect-darks-opening-flight-looked-too-fast-at-n64-speed)).
- **Not decided by the CPU:** GoldenEye 007's blood after the gun barrel and Extreme-G,
  the same with and without the model. Ocarina of Time's title keeps 3 fields a picture
  everywhere. WCW Nitro was left out: the CPU draws its opening, which this count does
  not see.
- **Conker's logo scene is faster with the model** because the flat charge is 4 PClock for
  every instruction and the model charges 3.5 on average in that scene.
- **Conker's flat charge was higher until 0.4.0:** a `CountPerOp` of 3 for this cartridge,
  6 PClock for every instruction. The flat column was then 4.81 and 5.05 fields, 40.2% from
  the console, and the mean of the eight games 12.2%. The tables have the default charge
  of 2. The model does not use it: both charges give the same run.
- **Limits:** one capture of one console a game. Scenes were matched by their cuts and
  picture counts, not picture by picture, and a new picture in a capture is a frame in
  which more than 0.2% of the pixels change. In Perfect Dark's dark, slowly changing
  scene it is a peak in the change of brightness; other thresholds give 374 to 394.
- **The consoles' settings:** by two public lists only Banjo-Tooie, besides Perfect Dark,
  has a widescreen option that a save keeps, and its capture shows the normal shape. 4 MB of memory
  instead of 8 MB, four controllers or no Controller Pak move the scenes tried by at most
  2%. The sound setting and the number of controllers are unknown for every capture.
- **Banjo-Kazooie's version** in the capture is not known. The table has the first USA
  version. The second is at 3.09 fields in the concert and 2.65 in the title scene with
  the model, and as the first with the flat charge.
- **Chance:** with a stall of a quarter of a field near the start, the model's figures
  move by at most 0.4% in most scenes and by 0.9% in Conker's logo. Diddy Kong Racing's
  races move by 1.8% and 7.1%, because that game's steps depend on the steps before
  them: its second race takes 2.7 to 9.8% fewer fields a picture in six runs, the usual
  one and five with a stall, and this comparison says little about it. Perfect Dark and Banjo-Tooie were run once.
- **What counts as a picture of ours:** one whose drawing commands or loaded texels differ
  from the picture before it. Swaps that show the same picture again are left out. A
  change in the commands need not be visible.
- **A known error in the model:** a CPU access to RDRAM holds the drawing up for 15 to 19
  RCP cycles here while depth is on. **Measured** in 1-cycle mode: 6.5 to 8.3, and 10.8 to
  13.0 in the colour image's bank, for a halfword read beside drawing with depth and
  colour read (Accu64 test 1510, parameter 1; the length of its drawing is **inferred**);
  9.6, and 13.1 to 14.1 in the banks of the drawing, for a 16-byte line beside drawing
  with depth and no colour read (sm64-lightning's lab ROM). Other modes are not measured
  ([RDP_TIME.md](../RDP_TIME.md)), so any figure there is a **guess**. On a trial branch
  with these figures, a cheaper wait for an open row and a price for triangle lines above
  the picture, six runs a scene and one for Perfect Dark, the slow scenes came closer to
  the console and most of the fast ones went further away. So something else takes too little time in the fast
  ones; what it is is not known. Neither is changed yet, since the one hides the other.
- **Prices of drawing:** the pixels are **measured** in 1-cycle and 2-cycle mode with a
  16-bit colour image, and Fill at one width; a 32-bit image and Copy are **inferred**. The
  fixed part of a line is **measured** in 1-cycle mode only. In 2-cycle mode it is a
  **guess**, and triangles in that mode take 63 to 77% of the drawing time in the five
  scenes counted ([RDP_TIME.md](../RDP_TIME.md)).

**Tetris 64** (Japan) runs with the whole option on: six sequences of presses, 4,800
fields each, with as many pictures as without `si`. Its race between the SI's reply and
a graphics task has a margin of 2 ms now ([ISSUE_LOG.md](../ISSUE_LOG.md)).

`ai` stays out. The EEPROM's own busy time after a write is still not modelled.

## Amendment (2026-12-25): Mario Kart 64 takes two steps a picture at full speed

A third kind of title entry, in `main/title_code.c`: the game's own program is
changed while it runs at full speed.

**The fault.** Mario Kart 64 moves a race on by a fixed number of steps for every
picture, chosen from the number of players and the course. It is the number of fields a
picture took on the console: 2 as a rule, 3 with four players, 3 or 4 on D.K.'s Jungle
Parkway, 3 with three players on Bowser's Castle and Moo Moo Farm. At full speed
nearly every picture takes two fields, so three steps make the race half as fast again,
the clock included. Drawing time does not cure it: with it four players still get
179 pictures in 366 fields instead of 182, and 122 at N64 speed.

**The change.** Five instructions store a 3 or a 4 into that number. At full speed they
store a register that holds 2 at that place, the one the neighbouring branch stores.
The rest of the game is as it was. At N64 speed nothing is changed.

**Where it applies.** For the listed releases, and only if all five words are the
game's own. If one differs, through a cheat code, a tool that writes RDRAM or a ROM hack, the
program is another one: nothing is changed, and what was changed before goes back.

**Why in RDRAM.** The other way was to replace the words as the CPU fetches them.
Each engine reads code in its own way, and the interpreter would pay for a comparison
with every instruction. In RDRAM one place serves them all, and the usual
invalidation drops code that was already compiled.

**Savestates** always hold the game's own words. A save puts them back in its copy; after
a load, and once a field, the change is made again if it belongs there. So states from
before this amendment load as they are, and one made at full speed goes on at N64 speed with
the game's own steps. (The other way, full speed still refuses a state that was saved in
the middle of an RSP task at N64 speed, as before.)

**Measured** with player 1 as Mario, 50cc, throttle held, no steering: the race clock
in seconds a second, over 360 to 660 fields. Distance on the straights agrees: 435 units
a second before, 290 after, 290 with one player.

| Course, players | Full speed before | With the change | N64 speed |
|---|---|---|---|
| Luigi Raceway, 1 to 3 | 1.00 | 1.00 | 1.00 |
| Luigi Raceway, 4 | 1.50 | 1.00 | 1.06 |
| Toad's Turnpike, 4 | 1.46 | 1.00 | 1.00 |
| Rainbow Road, 4 | 1.50 | 1.00 | 1.21 |
| Bowser's Castle, 3 | 1.50 | 1.00 | 1.33 |
| Bowser's Castle, 4 | 1.47 | 1.00 | 0.96 |
| Moo Moo Farm, 3 | 1.45 | 1.00 | 1.16 |
| Moo Moo Farm, 4 | 1.26 | 0.91 | 0.95 |
| D.K.'s Jungle Parkway, 2 (Grand Prix) | 1.49 | 1.00 | 0.91 |
| D.K.'s Jungle Parkway, 3 | 1.44 | 0.99 | 1.09 |
| D.K.'s Jungle Parkway, 4 | 1.62 | 0.95 | 1.09 |
| Battle, Skyscraper, 3 | 1.50 | 1.00 | |
| Battle, Skyscraper, 4 | 1.46 | 0.99 | |
| Battle, Block Fort, 4 | 0.99 | 0.99 | |

- Below 1.00 some pictures take three fields at full speed too, and two steps are then
  too few. In the last seconds of the run on Moo Moo Farm the clock falls to 0.7 (0.9
  at N64 speed). Before the change the same seconds ran at 1.05 to 1.35.
- Where the game already takes two steps nothing changes: the savestates of a Grand Prix
  with one and with two players, a time trial and three players on Luigi Raceway are
  identical byte for byte at six points over 1,800 fields.
- Europe (both revisions) and Japan (both revisions): four players on Luigi Raceway go
  from 1.50 (Europe) and 1.39 (Japan) to 1.00, one player stays the same. Europe's clock
  is counted at 50 fields a second. Other courses were measured in the USA release only.
- A run saved and loaded in every field, as run-ahead and rewind do, ends in the same
  states as one that is not.
- The LodgeNet release has the same code at other addresses. It was not measured and is
  not listed. No console figure was found for any of this.

## Amendment (2026-12-25): Tom and Jerry no longer hangs in a pause

**The word is replaced** by those of the amendment "Tom and Jerry keeps the object it works
on" below. The rules here still hold.

`main/title_code.c` also has a word for Tom and Jerry in Fists of Furry (USA and Europe).
The rules of the amendment above hold: full speed only, all words or none, and states
always hold the game's own words. The entry for drawing time is gone, and with it the lower
picture rate and slower fights.

**One word.** When all 50 slots are taken, the caller at 0x8005d71c frees an old one with
0x8005db40. That function refuses while the game is paused (0x800ea4bc is 1), and the
caller tries again for ever: a pause in a fight with a full pool stands still for good. Its
third argument, 1, frees the slot in a pause too; the loop that moves the pieces passes it
(0x8005fdac). The word at 0x8005d72c (Europe 0x8005d6fc) passes 0 and now passes 1. The
word before it, the call, is only checked.

**Not before the game runs.** After power-on or a reset IPL3 sums the first megabyte of the
program for several fields and does not start one whose sum is wrong. Mario Kart 64's words
are summed in the first field, this one is not. So nothing is changed while VI_V_INTR holds
the 1,023 that the boot ROM leaves there; the game writes its own line when it sets up the
VI.

**Taken out byte by byte.** A cheat code writes one or two bytes of a word. When a word no
longer is the changed one, every byte of ours goes back to the game's, so the code's bytes
stand in the game's own word, as without this file.
Known limit: a code's byte that equals ours cannot be told from ours and goes back too. Here
that is one byte of 0x8005d72c: a code that writes 0000 to its low half, or clears the
word, leaves 0x3000 there.

**Counted** at full speed, from power-on with random presses for two minutes:

| | Without the word | With it | N64 speed |
|---|---|---|---|
| USA: runs that stop | 19 of 120 | 1 of 120 | 0 of 120 |
| Europe | 18 of 110 | 2 of 110 | 0 of 40 |

- The three runs that still stop do so at the same field without the word.
  They are other faults of the game: two read through a model that is no longer in memory
  (0x800055b8, address 0x34), one ends at 0x8003d750. Why was not looked into.
- Against 0.4.0, which has the entry for drawing time, with the same presses: USA 2 of 240
  with the word and 5 of 240 in 0.4.0, Europe 2 of 110 and 2 of 110. Four of 0.4.0's seven
  hang in the pause. None of the four with the word does: two read the missing model, two
  end between 0x8003d750 and 0x8003d7ac. A run counts as stopped when nothing new comes in
  its last 120 of 7,204 fields; runs with a last picture inside those were run on to field
  10,804 in both versions, and one of them, in 0.4.0, had stopped.
- In 48 fights of 90 seconds with a pause every five seconds, 16 stop with neither the word
  nor the entry, 1 in 0.4.0 (the pause) and 1 with the word (the missing model). The word
  gives twice as many pictures there as 0.4.0.
- Europe's fight clock, from nine states with and without presses, 16 seconds each: at the
  right pace in all 251 stretches of 60 fields with the word. In 0.4.0 it ran at 81 to 87%
  of it in 34 of 255, and at 97% on average.
- Five states saved in a frozen fight play on when they are loaded.
- The fight clock and the number of pictures are those without the word, in 14 stretches of
  fights with and without presses.
- States go both ways between 0.3.0, the core without the word, the one with it and N64
  speed. As before, full speed refuses a state saved in the middle of an RSP task.

None of this was checked on a console.

## Amendment (2026-12-25): Ms. Pac-Man's credits no longer run out of room

`main/title_code.c` also has six words for Ms. Pac-Man Maze Madness (USA). The rules of the
two amendments above hold.

**The fault.** The boat ride in the credits makes trail objects per picture and removes them
by time. At full speed there are twice as many pictures as the game had in mind, and it
runs out of two things: 180 drawing records, and 1,024 vertices a picture.

**The words.** For the records, four constants halve how often an object is made
(0x800852e0, 0x80085728, 0x80085e2c, 0x80085eec). For the vertices, the function that gives
them out (0x80007f6c) has no limit, and the pointer to the buffer stands right behind it.
All five callers take four at a time, so the index is masked with 0x3fc and nothing behind
the buffer is overwritten. An instruction that loaded an address half a second time is free
for the mask. A picture with too many draws the first ones wrong: the water behind the scene
is black in it. Stopping at the last four instead would need the instructions at other
places, and a state saved between two of them would go wrong in the game's own program.

**Not before the program is unpacked.** The first megabyte of this game is a loader and a
packed program. The loader fills 0x80000400 to 0x800cd790 and copies from what it has
already unpacked, and four of the six words are sources of such copies. So the wait for the
game's own VI_V_INTR has to last longer here than IPL3's sum. It does: the loader does not
write the VI.

**Counted** at full speed, for the ride from four savestates with 16 sets of presses each,
otherwise from power-on with random presses for two minutes:

- Without the words 24 of 24 rides stopped and with 0.4.0's code all 64, with the words none
  of 64, at N64 speed none of 64.
  In five of the 64 a press of A starts the classic arcade game after the ride, at field
  3,185 or 3,248. It draws its pictures without the RDP; all five went on to the end.
- The 107 runs that do not come to the ride are the same with and without the words, display
  list for display list. Of the 13 that do, 12 stopped without them and none with them.
- Outside the ride no picture used more than 572 of the 1,024 vertices (those 107 runs and 80
  of a minute from 20 places in play). In the ride the index passed the end in 3 of 64; the
  water was black for one to three fields.
- The ride has fewer rings on the water than at N64 speed: 50 trail objects on average
  over its first 20 seconds, 74 at N64 speed, 128 without the words.
- States go both ways between 0.3.0, the core without the words, the one with them and N64
  speed.

None of this was checked on a console.

## Consequences

- The epoch replaces every golden, with a justification naming it.
  Recorded play that crosses a load is re-recorded or retimed. The number of
  scenarios that keep their RAM cues on the candidate is counted and reported
  before the epoch lands.
- Loading takes console time: about 12 ms per 64 KiB and 0.2 s per MiB. Faster
  loading can only return as a labelled, default-off enhancement.
- Savestates gain the remainders of periodic sources. Older states load with a
  zero remainder.
- With the real clocks an NTSC title produces 59.83 fields per second. The
  frontend timing the core reports changes in the same landing.
- Device durations add no host cost: each is one calculation per transfer.
- Per-cartridge entries tuned against instant DMAs may become wrong. Those
  titles are the first to check.

## Amendment (2026-12-25): a cartridge load arrives over its time

With device time a load from ROM no longer puts all its bytes into RDRAM when it is
requested. They land in order over the time decision 3 gives the load, and
PI_DRAM_ADDR and PI_CART_ADDR move with them. The load ends when it did before.

**Why.** Bass Rush (Japan) stopped drawing with `si` in the option. When it leaves one
screen, the function it runs every field asks its Controller Pak thread for something.
That thread is waiting for a controller read, so the function waits too, and the main
thread goes on and loads the next screen's code over it. The read ends 1.15 ms after
the vertical interrupt and the function returns. The load is requested at 1.07 ms and
takes 1.56 ms; the code the function returns to is 3,672 bytes into it, so on the bus it
is replaced only at about 1.77 ms. With all bytes moved at the request it was gone, and the game ran in
a loop for good. Two of eight press sequences left that screen, and both stopped. With
the bytes landing over the load's time, and nothing else changed, both go on. Without
`si` the read ends at once and the function never waits.

**The console's behaviour.** The rate is n64-systembench's, as before. The order, and
that PI_DRAM_ADDR shows how far a load has come, is what libdragon's decompressors are
built on: they run during the load and take every byte more than 16 below the register
as arrived (`src/compress/lz4_dec_fast.S`, `aplib_dec_fast.S`; `src/dma.c` reports a
load's progress the same way). The hardware moves blocks of up to 128 bytes.

**Pieces of 1 KiB.** Eight blocks land together, when the last of them is due. So no byte
is early, and one can be up to 0.2 ms late. A machine that loads without a pause has
about 90 such events a field; with single blocks it would have 700. Bass Rush does the
same with pieces of 1, 8 and 64 blocks.

**Full speed** keeps moving everything at the request. This race needs a wait shorter than
the load. Controller reads take no time there, so the one in Bass Rush cannot happen. A
wait for a graphics or audio task could in principle be such a wait too; no title is
known to do that.

**Not covered.** Loads from save memory and from the 64DD's buffers, and all transfers to
the cartridge, still move at the request.

**Savestates.** The chunk `PRPL` holds what is still to come
([SAVESTATE_FORMAT.md](../SAVESTATE_FORMAT.md)). A state without it has nothing to come:
its bytes were moved at the request. A state from N64 speed loaded at full speed gets
the rest at the next piece's time. A core that does not know the chunk never brings the
rest.

## Evidence

- n64brew wiki, Peripheral Interface, Serial Interface and Audio Interface
  pages: the meaning and units of the domain registers, the header values, the
  PIF read sequence, the SI status bits, and that the AI's interrupt comes when a
  DMA starts, not when it ends.
- `rasky/n64-systembench` (`src/main.c`): console durations for PI DMA (193,
  1,591, 12,168 and 777,807 RCP cycles for 8, 128, 1,024 and 65,536 bytes), PI
  and SI direct access, SI DMA and twelve joybus command blocks.
- ares `ares/n64/pi/dma.cpp` (`dmaDuration`): the PI formula. It gives 179,
  1,579, 11,990 and 777,944 for the four console rows; charging 28 for every
  128-byte block, as decision 3 does, gives 12,158 for the third.
- ares `ares/n64/pif/hle.cpp` and upstream mupen64plus-core
  `src/device/rcp/si/si_controller.c`: both deliver SI read data at completion.
- n64-systemtest timing features: cache-miss and uncached-access costs of 32
  to 103 CPU cycles against 1 for a cached access.

Nothing was run for this record. The SI read fit, the cost of an absent
controller, the behaviour of a PI reset while busy and the survival rate of
recorded play under the epoch are not established.

## Amendment (2026-12-25): the AI runs as on the hardware in every mode

The `ai` member's model is now the only one: a buffer lasts its samples times
the DAC's period, the next one starts where it ends, the interrupt comes when a
buffer starts and not when it ends, and the address carry is applied. What the
member still decides is what a second of sound is. Default play keeps a fixed
number of Counts to a field and shows 60 or 50 fields a second, so there a
second of sound is that many fields, or sound and picture would drift apart.
With the VI on the video clock, or with the member, it is a second of machine
time.

The evidence is in the games whose sound driver queues the next buffer from the
interrupt. In Rogue Squadron, Battle for Naboo, Indiana Jones and Resident Evil
2 (five saved scenes of 15 seconds) the AI fell idle after every one of about
1,600 buffers while the interrupt came at a buffer's end: 10 microseconds each
time, 17 ms a scene. With the interrupt at the start none of these gaps is left.
In 18 more scenes of 15 games neither timing leaves a gap, and none of the 23
has a click under either. Sound goes on after the load in 21; two are silent on
every core. The interrupt's place shifts what the CPU does next, so 16 of the 23
play other samples from some point on; their loudness stays within 0.11 dB,
except in one quiet scene (0.9 dB). These runs start from saved states.

Pictures were compared at full speed in 217 runs of 215 recorded scenes, 199
from saved states and 18 from power-on, on the commit this change was first made
on (95dbb1c17, 69 commits before 0.4.0) without and with it. Of 412 pictures
four differ, in three scenes; no save file does. F-Zero X shows the picture of
one field later.

In a Conker scene the flashes of lightning come at other times, one of them 14
fields earlier; where every field was compared (840 to 960 and 1740 to 1860) the
view at the same field is the same, and the change of shot is one field apart.
The flashes move with timing that has nothing to do with sound too: SI time, or
the end of the graphics task 500 Counts (11 microseconds) later, moves them, and
the pictures by as much (median of every tenth field from 660 to 1900: 2.0 and
1.9 colour steps a pixel, with this change 2.1).

In GoldenEye's flight over the dam none of 331 fields in a row is equal, but
each is closest to the same field without the change: 0.2 colour steps a pixel
apart (median; 1.8 at most), where one field's own movement is 4.2. SI time does
the same there: of every tenth field none is equal, 0.14 steps apart (median;
0.7 at most), with this change 0.19 and 0.7.

## Amendment (2026-12-26): ROM transfers take their bus time in three titles

Another exception to decision 5. At full speed a ROM transfer ends after
`length / 8` Counts, about 71 times sooner than on a console.
`CARTRIDGE_BUS_TIME` in `main/rom.c` names the titles whose transfers take the
bus time of decision 3 there too, and nothing else of the option: the bytes
still move at the request, only the end comes later. Three need it, because the
short transfers bring their threads into an order that breaks the game:

- Rat Attack: the main thread uses a buffer that a loader thread has not
  allocated yet.
- J.League Tactics Soccer: the game asks for its Controller Pak before its pak
  thread has looked.
- Mahjong Hourouki Classic: a retrace comes while the game registers its sound
  player.

**Mahjong Hourouki Classic.** The game registers its sound player and gives it
its first event a few hundred instructions later. A sound thread that runs in
between follows a null pointer and stops, and the game stays silent. In a trace
of every interrupt the retrace came inside that code in each of nine silent
runs, held back until the game let interrupts in again in eight of them, and in
none of 13 runs with sound. After libultra's wait of half a second from power-on
the game makes two SI and about 15 ROM transfers, always the same, so every
start hits the gap.

A small shift is luck: transfers 20 Counts longer give sound, SI transfers 5,000
Counts longer do not. With the bus time the game has sound, and also with 19
scaled values from 10 to 200% of it. Apart from the sound data it streams, its
transfers take 0.28 s in the first minute instead of 0.004, 0.2 s of that at the
boot. A console could hit the gap too, if its retrace came there; whether one
ever does is not known.

**What removes it.** The epoch of decision 6, when every title's transfers take
their bus time. That would gain the console's order of loading and running in
every game, not only in the three where somebody noticed. It would cost loading
time, 12.4 ms for each 64 KiB as on a console, and every end state and many
recorded pictures would move, so all goldens would have to be qualified again.
Three titles so far speak for doing it.

## Amendment (2026-12-26): Tom and Jerry keeps the object it works on

This takes the place of the one word of "Tom and Jerry no longer hangs in a pause". The
rules there about when words go in and out still hold. The words for Tom and Jerry in Fists
of Furry are thirteen now, and they also remove the first of the two stops that were left, the
read through a missing model at 0x800055b8.

**The fault.** Thrown objects and the pieces of broken ones share 50 slots. A thrown object
that hits something breaks into pieces while the loop at 0x8005dd34 still works on it. With
all slots taken, every new piece gives one back (0x8005db40), and the last slot moves into
the gap. A single hit made 39 pieces in one picture. So the object's own slot can be given
back, or it is the last and moves. The game goes on with the old address. If a flat piece is
there now, its model is a null pointer.

It is the game's own fault, and 0.4.0 has it too. There it is rarer, because the drawing
time gave fights about half as many pictures and so fewer pieces at a time. Since that entry
went, a savestate of a fight can meet it more often. It was not checked on a console.

**The words.** A new piece takes the place of an old one, so nothing moves, and the search
leaves out the object that is being worked on.

- 0x8005de54 (Europe 0x8005de24), an empty instruction in the loop, stores the object's
  address in the loop's stack frame at 0x2a8, which the game does not use. The loop has one
  caller, and so has each function above it up to the main loop, so this is always the same
  place: 0x800daef8, in Europe 0x800db338.
- 0x8005d694, 0x8005d69c and 0x8005d6d8 to 0x8005d6e8: the search for a slot that may go
  (bit 18 of its first word) compares with that address. When it meets the object, it takes
  that slot as its end, goes on through all others and stops before it.
- 0x8005d728 to 0x8005d748: the old piece leaves the list at 0x800e3c78, as in 0x8005db40,
  and the function goes on where it fills a slot. There is no wait in a pause any more.

A savestate can be made inside this code and go on in the game's own, or the other way. The
call returns to 0x8005d748, where the game's own word tries again. A state made in the
endless wait of 0.4.0 goes on here.

**When nothing may go**, the game's search ends on any slot, and so does this one, but never
on the object that is being worked on. That happens: 47 puffs of smoke that are not marked
filled the slots in one run. In 8,000 random searches in an interpreter the object was never
taken, 3,190 of them without another marked slot.

Two other rules were tried and dropped. "Only flat pieces go" fails when there is none: in
1,416 looks at 24 fights up to 47 slots were in use without one. "Flat pieces go too" takes
two kinds that are not marked and that the computer player heads for (0x8000f880), probably
things to pick up.

**Counted** at full speed, runs that stop. The last column also has the three words of the next
amendment:

| | 0.4.0 | One word | These words |
|---|---|---|---|
| 24 states of fights, 8 sets of presses each, 2,400 fields | 4 of 192 | 2 of 192 | 0 of 192 |
| One of 0.4.0's fights, 190 sets of presses, 900 fields | 0 of 16 | 8 of 190 | 0 of 190 |
| The 24 states with full slots (the limit lowered to 20, or to what is in use), 4 sets each | 13 of 96 | 0 of 96 | 0 of 96 |
| From power-on, 7,204 fields, USA | 5 of 240 | 2 of 240 | 0 of 240 |
| From power-on, Europe | 2 of 110 | 2 of 110 | 0 of 110 |

- In the 24 fights the two stops of the middle column are the ones the next amendment
  removes. In the single fight all are the missing model.
- With full slots 0.4.0 hangs in the pause. The other two do not stop there, so this test
  says nothing about the missing model.
- Four savestates made in 0.4.0's endless wait go on. 24 states made in fights with these
  words load in 0.4.0 and go on there.
- In RetroArch three fights of 90 seconds with a pause every five seconds went on to the
  end, and their pictures show the same objects as before. Which piece goes is not the same
  as in the game, so a fight can run differently from then on.
- Europe, 24 states of fights, 4 sets of presses each: 1 of 96 in 0.4.0 (the pause), none with
  the one word and none here. With full slots, 2 sets each: 6 of 48 in 0.4.0, none in the
  other two.

## Amendment (2026-12-26): Tom and Jerry: no sparkle without a pose

Three more words for Tom and Jerry in Fists of Furry, for the second of the two stops that
were left, between 0x8003d750 and 0x8003d7ac.

**The fault.** 0x800390d0 puts a character whose attack is countered at frame 18 of an
animation. In two of them (actions 0x0d and 0x0e) character 0 has 14 frames where
the others have 19, so there is no pose for frame 18 and the table gives 0. When the attack
button has been held long enough, 0x8003d61c makes sparkles at the character's hand and
reads pose 0. That is no pose: `mul.s` gets a denormal number, and the thread stops. It is
the game's own mistake and has nothing to do with speed: 0.4.0 stops there too. It was not
checked on a console.

**The words**, 0x8003d770 to 0x8003d778 (Europe 0x8003d700 to 0x8003d708): without a pose
the function ends without sparkles, as it already does for a character without an
animation. The two instructions that were there move down by one, over an empty one.

**Counted** at full speed: two fights stopped here, 330 and 157 fields after loading, with
and without the words of the amendment above. With these three words both go on with the
same presses. The runs in the table above have them too.

## Amendment (2026-12-26): the CPU is charged half as much at full speed

At full speed the RSP, the RDP and the cartridge take almost no time, but the CPU was
charged two Count ticks for every instruction. A game that needs more instructions for a
picture than fit into its fields then drops pictures, although the host has time to
spare. The default is now one tick (`FULL_SPEED_HALF_COUNTS`, 2 half ticks). N64 speed
is unchanged.

**Who gets it.** Every title the core knows, because its cartridge ID has a save chip
row or the database lists the image as a game (its name has none of "(PD)", "(GPL)",
"(Unl)" and " BIOS "), that was charged more and has no entry in
`lut_full_speed_cpop_id`: 281 of the 409 titles tested, 272 of them from two ticks and 9
from three. The other 128 keep what they had: 94 were at one tick or less already, 32
are in the table, and the two Wide-Boy64 cartridges are not known. Homebrew and test
ROMs keep two ticks, also those the database lists, and so do cheat devices and the
menus of copiers. Nobody judged them at one, and at one 13 more of n64-systemtest's
cartridge tests fail: the ROM logs with cartridge writes, a write keeps the PI busy for
134 RCP cycles, and the next access comes before that ends. With the write at 100 cycles
the failures are the same as at two ticks. In all 409 titles, two minutes each with two
sets of presses, no such write was lost.

**Who keeps the old charge.** A title passes when its pictures stay at or under a top
rate that the game itself reaches at the old charge, and no clock, timer or music runs
ahead. The 32 that do not pass, or could not be judged, keep what they had:

- Stop: BattleTanx, BattleTanx - Global Assault, FIFA Soccer 64, Xena. With each set of
  presses tried at the lower charge, and with none at the old one. Why was not looked
  into.
- Conker's Bad Fur Day: its first picture comes after 10 seconds instead of 3. The game
  waits until half a second after power-on with a timer that its own timer code
  stretches, and at two ticks the boot takes longer than that, so it does not wait.
- Too fast: NASCAR 99, NASCAR 2000, NFL Quarterback Club 99, Indy Racing 2000, WCW
  Mayhem and NBA Jam 99 by their clocks; Wetrix, Star Wars - Shadows of the Empire,
  Automobili Lamborghini and Knife Edge by how fast play moves.
- Not decided, because only menus, still scenes or motion without a clock were seen: the
  17 in the table's last group.

**What was measured.** Two minutes from power-on with random presses, and from each run
four places in play with and without input, at the old charge, at the new one and at N64
speed, paks as Automatic plugs them in:

| 281 titles with the new charge, 2,229 stretches of six seconds | Old charge | New charge |
|---|---|---|
| Stretches at least 5 % behind N64 speed's pictures | 265 | 32 |
| Titles with such a stretch | 84 | 13 |

Pictures are buffer changes here. 97 titles show at least a tenth more of them in some
stretch (349 stretches). One shows fewer in play: Blues Brothers 2000, 48 a second
instead of 57 in one stretch, and N64 speed shows 21 there. Pictures a second at the old
charge, the new one and N64 speed: Mario Kart 64 15, 23, 25; Dual Heroes 11, 21, 23;
Mortal Kombat Mythologies 20, 30, 30; NBA Courtside 12, 22, 22.

A last run compared the main branch with this table, 409 titles, two minutes each: no
title stops that does not stop without it, and the 126 titles whose charge is the same
draw exactly the same. Of the titles that take cartridge time, Rat Attack runs, J.League
Tactics Soccer finds its pak and Mahjong Hourouki Classic has sound. Ms. Pac-Man's ride
froze in 0 of 64 runs at either charge. Before its fix Tom and Jerry stopped in 1 of 350
runs of two minutes at the new charge and in 2 of 350 at the old one; with the fix none
of 350 stops at the new charge.

**What it costs.** More instructions for the console mean more for the host. Counted as
host instructions a field:

| | Old charge | New charge |
|---|---|---|
| 281 titles from power-on, without a renderer, median | 10.6 M | 14.4 M |
| Titles of all 409 at 30 M or more | 10 | 28 |
| Titles of all 409 at 40 M or more | 1 | 2 |
| Heaviest scene found, with the renderer (Battlezone) | 59 M | 66 M |

For the 281 titles the ratio is 1.24 in the median; a quarter of them are at 1.61 or
more, 18 at 2 or more, the highest at 4.5. In 36 heavy scenes with the renderer at 2x on
a graphics chip it is 1.42 in the median and 2.07 at most.

Where the extra work goes was counted by instruction address in these scenes (cached
interpreter, 602 fields):

- In 12 scenes the instructions rise by no more than the finished drawings, which rise
  by 39 to 135 %. No loop was found there that grows much faster than the drawings; one
  that waits the same share of the time at both charges would not show.
- In one, The Powerpuff Girls, 9 % more drawings come with 40 % more instructions. A
  sixth of those are in two loops that look like waiting; the rest was not read.
- In 19 it is mostly waiting (65 % or more of the extra instructions), and 10 of these
  gain 5 to 41 % more drawings as well. Six of them read a word of memory until the next
  field changes it; five do so through a function; three wrestling games draw random
  numbers in their idle thread, two Clay Fighters pass messages in a circle, and in NBA
  Jam 2000 and two baseball games the loop was not read.
- In 4 the CPU sleeps for the rest of the field at both charges, and nothing changes.

When this was counted the engines skipped a branch to itself and the yield loop
(`idle_yield.h`), and none of these. The next amendment skips those whose turns leave
everything as it was.

Of the 281 titles 137 show no stretch with 5 % more drawings or buffer changes. In 47 of
them the work rises by a tenth or more in the median stretch. They gain shorter pauses
while loading at most.

**Savestates.** 89 titles, three states each, 0.4.0 against this charge in both
directions, 2,400 fields after loading with two sets of random presses: none was
refused, and none stops because of the charge. In 0.4.0 International Track & Field 2000
shows no new picture after field 1,958 with one set of presses, also from its own state;
at this charge it goes on. Toukon Road 2 can freeze on its wrestler select screen. From
a state just before it and with 200 sets of presses 22 runs stop at the new charge, 20
at the old one and 22 at N64 speed.

**Jangou.** Its drawing-time entry above was measured at two ticks. At one tick, without
a Controller Pak and with "keep the name" answered at nine times, 9 of 9 runs go on;
without the entry 6 of 6 stop, 3 at each charge.

**Not verified.** Play beyond two minutes, sound by ear, field times on a real host, and
how much of Jangou's drawing time is needed at one tick. Of releases outside the 409
only Pokemon Stadium, Pokemon Stadium 2 and Dezaemon 3D (all Japan) ran, two minutes
with three sets of presses: they draw to the end. N64 speed is our model, not a console.

**What removes it.** The epoch of decision 6: with the CPU cost model in every mode
there is no flat charge, and both the default and this table go.

## Amendment (2026-12-26): loops that wait for an interrupt are skipped

A game that is done before the next field often reads one word again and again until an
interrupt changes it. With the lower charge it does so about twice as often for the same
time, and each turn costs the host. The block JIT now skips such turns.

**Exact, not recognised.** The skip is the one of the yield loop (`idle_yield.h`): one real
turn of the loop runs with its memory accesses traced. Only if it read and wrote nothing
but RDRAM and the MI registers, did not read Count or Random, met no event, and left every
register, every word and the cost model as they were, does Count move on by whole turns, to
the last one that ends before the next event. The turn in which the event falls runs as
always. So the clock, the machine and the pictures are the same with and without the skip,
and what the probe has learnt is not in the savestate.

**Which loops are tried** is a hint, `idle_wait_head()`, taken when the JIT compiles a
branch back: no store but to the stack, no loop inside, no register made from its own value
of the turn before. A wrong hint costs time, never correctness. The JIT sends the head of
such a loop through its dispatcher, which tries the skip, and lets blocks jump straight to
it while there is nothing to gain: after several turns that did not qualify, until the next
event, and while a time-sliced RSP task runs. A trace of such a loop ends after 96
instructions, so that it does not follow the game when the wait is over. The interpreters
run these loops in full.

**What stays.** Loops that read Count (two All-Star Baseball games), draw random numbers
(the idle thread of three wrestling games), pass messages in a circle (two Clay Fighters)
or poll a device register. The three wrestling games do 27 to 35 % less work all the same:
their idle loop used to leave the compiled code at every turn.

**Checked**, the lower charge without this change against with it, all the same:

- 36 heavy scenes, 602 fields, at the old charge, the new one and N64 speed: every drawing
  command, and the whole savestate at field 600 byte for byte.
- All 409 titles from power-on with random presses, 3,604 fields, at their own charge and at
  N64 speed: the drawing commands, and the savestates at fields 600, 1500, 2400 and 3600;
  and 604 fields more from the state of field 2400. The drawing commands also over 7,204
  fields with other presses, at their own charge. The host's clock stood still, as Doubutsu
  no Mori reads it through its cartridge.
- Six of the scenes with a save and a load in every field, as run-ahead does.
- Five games in RetroArch (Tsumi to Batsu, Harvest Moon 64, J.League Live 64, NBA Jam 2000,
  WrestleMania 2000), 3,000 fields with presses at full speed and at N64 speed: all 500
  pictures, one every 60 fields.
- 18 runs of the CPU fuzz test and 24,000 more random programs, the block JIT against the
  pure interpreter, at both flat charges and with the cost model.
- The unit test runs loops of these shapes, and some that must not be skipped, with the skip
  on and off on each engine and charge, and loads a state in the middle of the wait.

**What it saves**, in host instructions a field without a renderer:

| | Without | With |
|---|---|---|
| Battlezone, heaviest scene at the old charge: old charge | 58.6 M | 54.7 M |
| The same at the new charge | 64.9 M | 54.8 M |
| Heaviest of the 36 scenes, new charge | 64.9 M | 55.9 M |
| Scenes at 40 M or more, new charge | 14 | 9 |
| 36 scenes, new charge over the old one without the skip, median | 1.42 | 1.25 |
| 281 titles with the new charge from power-on, two minutes, median | 14.4 M | 12.8 M |
| The same as a ratio to the old charge without the skip, median | 1.24 | 1.13 |
| Of these at twice the work or more | 18 | 16 |
| Titles of all 409 at 30 M or more | 28 | 22 |

In these two minutes 49 of the 281 titles save 5 % or more, and 34 a quarter or more. Of
the 128 whose charge stays it is 16 and 5: Nushi Zuri 64 and Harvest Moon 64 save half. The
worst of all titles costs 1.3 % more. At N64 speed, in the first minute, 79 of the 409 save
5 % or more and 38 a quarter or more. With the new charge and the skip no measured scene
needs more than the heaviest did at the old charge.

**Not verified.** Field times on a real host. new_dynarec does not take the skip.
